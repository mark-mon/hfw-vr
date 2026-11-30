// HFWVR dev: where does the game's TAA / DLSS jitter come from? (test 061: in synchronized stereo the left eye only
// ever gets jitter x in [0, 0.5) and the right eye in [-0.5, 0) - the Halton index advances per frame.)
// Hooks the game's Streamline constants builder (calls slSetConstants; jitter = [[this+0x48]+0x8C / +0x90]) and, on
// hfwvr_jitprobe.trigger, dumps that struct and the object for 16 calls so the jitter index can be found.
#include "jitprobe.h"
#include "jittersync.h"

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <string>
#include <tlhelp32.h>
#include <map>
#include <vector>
#include <cmath>
#include <cstring>

#include "MinHook.h"
#include "camhook.h"
#include "config.h"
#include "log.h"
#include "stereo_render.h"
#include "sl_hooks.h"
#include "render_features.h"

namespace jitprobe {
namespace {
using Fn_t = void*(__fastcall*)(void*, void*, void*, void*);
Fn_t o_Fn = nullptr;
std::atomic<int> g_burst{0};
uintptr_t g_base = 0;

bool Rd(const void* p, void* out, size_t n) {
    SIZE_T got = 0;
    return p && ReadProcessMemory(GetCurrentProcess(), p, out, n, &got) && got == n;
}

void Dump(const char* tag, const uint8_t* p, int bytes) {
    uint32_t v[96] = {};
    if (bytes > (int)sizeof(v)) bytes = sizeof(v);
    if (!Rd(p, v, bytes)) { LOG("JIT %s %p unreadable", tag, p); return; }
    char line[2048];
    int n = 0;
    for (int i = 0; i < bytes / 4 && n < (int)sizeof(line) - 16; ++i) n += snprintf(line + n, sizeof(line) - n, "%s%08X", (i % 8) ? " " : (i ? " | " : ""), v[i]);
    LOG("JIT %s %p: %s", tag, p, line);
}

// Counter hunt (hfwvr_jitprobe.trigger "scan"): snapshots of the committed memory around S / self / a2 / a3 at builder
// calls 0, 8 and 16; dwords that grow by exactly 8 per 8 calls are frame counters; each is checked against the jitter
// of call 0 (x = Halton2(i) - 0.5, y = Halton3(i) - 0.5 for i = v + d, d in -3..3).
struct Snap { uintptr_t base = 0; std::vector<uint32_t> v; };
std::vector<Snap> g_snaps[3];
float g_jit0[2] = {};
std::atomic<int> g_scanCall{-1};
float Halton(uint32_t i, uint32_t b) { float f = 1, r = 0; while (i) { f /= b; r += f * (i % b); i /= b; } return r; }
void TakeSnap(std::vector<Snap>& out, const uintptr_t* centers, int n) {
    out.clear();
    for (int c = 0; c < n; ++c) {
        if (!centers[c]) continue;
        const uintptr_t lo = (centers[c] & ~0xFFFFull) - (8ull << 20), hi = lo + (16ull << 20);
        uintptr_t a = lo;
        while (a < hi) {
            MEMORY_BASIC_INFORMATION mbi{};
            if (!VirtualQuery((void*)a, &mbi, sizeof(mbi))) break;
            const uintptr_t rb = (uintptr_t)mbi.BaseAddress, re = rb + mbi.RegionSize;
            const uintptr_t s0 = rb < lo ? lo : rb, s1 = re > hi ? hi : re;
            if (mbi.State == MEM_COMMIT && (mbi.Protect & (PAGE_READWRITE)) && !(mbi.Protect & PAGE_GUARD) && s1 > s0) {
                Snap sn; sn.base = s0; sn.v.resize((s1 - s0) / 4);
                SIZE_T got = 0;
                if (ReadProcessMemory(GetCurrentProcess(), (void*)s0, sn.v.data(), s1 - s0, &got) && got == s1 - s0) out.push_back(std::move(sn));
            }
            a = re;
        }
    }
}
void Analyse() {
    int cands = 0, logged = 0;
    for (size_t r = 0; r < g_snaps[0].size(); ++r) {
        const Snap& s0 = g_snaps[0][r];
        const Snap* s1 = nullptr; const Snap* s2 = nullptr;
        for (auto& x : g_snaps[1]) if (x.base == s0.base && x.v.size() == s0.v.size()) s1 = &x;
        for (auto& x : g_snaps[2]) if (x.base == s0.base && x.v.size() == s0.v.size()) s2 = &x;
        if (!s1 || !s2) continue;
        for (size_t i = 0; i < s0.v.size(); ++i) {
            const uint32_t a = s0.v[i], b = s1->v[i], c = s2->v[i];
            const uint32_t d1 = b - a, d2 = c - b;
            if (d1 < 6 || d1 > 10 || d2 < 6 || d2 > 10) continue;
            ++cands;
            int match = 99;
            for (int d = -3; d <= 3 && match == 99; ++d)
                for (uint32_t mod : {0u, 8u, 16u, 32u, 64u, 128u, 256u, 1024u}) {
                    const uint32_t idx = mod ? (a + d) % mod : a + d;
                    if (fabsf(Halton(idx, 2) - 0.5f - g_jit0[0]) < 1e-3f && fabsf(Halton(idx, 3) - 0.5f - g_jit0[1]) < 1e-3f) { match = d; break; }
                }
            if ((match != 99 || cands < 40) && logged < 80) {
                ++logged;
                LOG("JIT counter %p: %u -> %u -> %u (+%u +%u)%s", (void*)(s0.base + i * 4), a, b, c, d1, d2,
                    match != 99 ? " HALTON MATCH" : "");
                if (match != 99) LOG("JIT   halton match with index offset %d (jitter %.4f %.4f)", match, g_jit0[0], g_jit0[1]);
            }
        }
    }
    LOG("JIT counter hunt: %zu regions, %d counters growing 6..10 per 8 calls", g_snaps[0].size(), cands);
    for (auto& v : g_snaps) v.clear();
}

std::atomic<bool> g_wOn{false};
std::atomic<uintptr_t> g_wS{0};
std::atomic<bool> g_wArm{false};
const uint32_t kMarker = 0x7FC0DEAD;

void* __fastcall Hk_Fn(void* self, void* a2, void* a3, void* a4) {
    {  // JitterSync needs the render size (S +0 / +4)
        void* sp = nullptr;
        uint32_t wh[2] = {};
        if (Rd((uint8_t*)self + 0x48, &sp, 8) && Rd(sp, wh, 8)) jittersync::SetRenderSize(wh[0], wh[1]);
    }
    if (g_burst.load(std::memory_order_relaxed) > 0) {
        --g_burst;
        void* s = nullptr;
        Rd((uint8_t*)self + 0x48, &s, 8);
        float j[2] = {};
        Rd((uint8_t*)s + 0x8C, j, 8);
        LOG("JIT call thread %lu frame-eye %d self %p S %p a2 %p a3 %p jitter %.4f %.4f", GetCurrentThreadId(), stereo_render::FrameEye(), self, s, a2, a3, j[0], j[1]);
        Dump("S", (const uint8_t*)s, 0xC0);
        Dump("self", (const uint8_t*)self, 0x180);
    }
    const int sc = g_scanCall.load(std::memory_order_relaxed);
    if (sc >= 0) {
        if (sc == 0 || sc == 8 || sc == 16) {
            void* sp = nullptr;
            Rd((uint8_t*)self + 0x48, &sp, 8);
            if (sc == 0) Rd((uint8_t*)sp + 0x8C, g_jit0, 8);
            const uintptr_t centers[4] = {(uintptr_t)sp, (uintptr_t)self, (uintptr_t)a2, (uintptr_t)a3};
            const ULONGLONG t0 = GetTickCount64();
            TakeSnap(g_snaps[sc / 8], centers, 4);
            LOG("JIT snapshot %d: %zu regions in %llu ms", sc / 8, g_snaps[sc / 8].size(), GetTickCount64() - t0);
        }
        if (sc == 16) { Analyse(); g_scanCall = -1; } else g_scanCall = sc + 1;
    }
    void* r = o_Fn(self, a2, a3, a4);
    if (g_wOn.load(std::memory_order_relaxed)) {  // writer hunt: mark S+0x8C as consumed
        void* sp = nullptr;
        Rd((uint8_t*)self + 0x48, &sp, 8);
        if (sp) {
            SIZE_T put = 0;
            WriteProcessMemory(GetCurrentProcess(), (uint8_t*)sp + 0x8C, &kMarker, 4, &put);
            g_wS = (uintptr_t)sp;
            g_wArm = true;
        }
    }
    return r;
}

// Table hunt (hfwvr_jitprobe.trigger "table"): search all committed read-write memory for a Halton(2,3) float2
// sequence (i = 0.. or 1.., stored as h - 0.5, h, or 2h - 1).
void TableHunt() {
    struct Pat { const char* name; float v[6]; };
    std::vector<Pat> pats;
    for (int start = 0; start <= 1; ++start)
        for (int form = 0; form < 3; ++form) {
            Pat p{};
            p.name = form == 0 ? (start ? "h-0.5 from 1" : "h-0.5 from 0") : form == 1 ? (start ? "h from 1" : "h from 0") : (start ? "2h-1 from 1" : "2h-1 from 0");
            for (int k = 0; k < 3; ++k) {
                float hx = Halton(start + k, 2), hy = Halton(start + k, 3);
                if (form == 0) { hx -= 0.5f; hy -= 0.5f; } else if (form == 2) { hx = 2 * hx - 1; hy = 2 * hy - 1; }
                p.v[2 * k] = hx; p.v[2 * k + 1] = hy;
            }
            pats.push_back(p);
        }
    const ULONGLONG t0 = GetTickCount64();
    uintptr_t a = 0x10000;
    size_t scanned = 0;
    int hits = 0;
    std::vector<uint8_t> buf;
    MEMORY_BASIC_INFORMATION mbi{};
    while (VirtualQuery((void*)a, &mbi, sizeof(mbi)) && a < 0x7FFFFFFF0000ull) {
        const uintptr_t rb = (uintptr_t)mbi.BaseAddress, rs = mbi.RegionSize;
        if (mbi.State == MEM_COMMIT && (mbi.Protect & (PAGE_READWRITE | PAGE_WRITECOPY)) && !(mbi.Protect & PAGE_GUARD) && rs <= (128ull << 20)) {
            buf.resize(rs);
            SIZE_T got = 0;
            if (ReadProcessMemory(GetCurrentProcess(), (void*)rb, buf.data(), rs, &got) && got == rs) {
                scanned += rs;
                const float* f = (const float*)buf.data();
                const size_t n = rs / 4;
                for (const Pat& p : pats)
                    for (size_t i = 0; i + 6 <= n; ++i) {
                        if (f[i] != p.v[0] || f[i + 1] != p.v[1]) continue;
                        bool ok = true;
                        for (int k = 2; k < 6; ++k) if (!(fabsf(f[i + k] - p.v[k]) <= 1e-6f)) { ok = false; break; }
                        if (!ok) continue;
                        if (++hits <= 60) {
                            const uintptr_t at = rb + i * 4;
                            HMODULE m = nullptr; char mod[MAX_PATH] = "heap";
                            if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)at, &m) && m) GetModuleFileNameA(m, mod, MAX_PATH);
                            LOG("JIT table %s at %p (%s, region %p size 0x%llX)", p.name, (void*)at, mod, (void*)rb, (unsigned long long)rs);
                            Dump("table", (const uint8_t*)at - 16, 0x80);
                        }
                    }
            }
        }
        a = rb + rs;
    }
    LOG("JIT table hunt: %d hits in %zu MB, %llu ms", hits, scanned >> 20, GetTickCount64() - t0);
}

// Writer hunt (hfwvr_jitprobe.trigger "writer"): after each builder call S+0x8C gets a NaN marker; a watcher polls it and
// when the game overwrites it, suspends every other thread of the process and unwinds it; chains are aggregated.
std::string Mod(uintptr_t a) {
    const uintptr_t base = g_base;
    char b[48];
    if (a >= base && a < base + 0x10000000) snprintf(b, sizeof(b), "exe+%llX", (unsigned long long)(a - base));
    else snprintf(b, sizeof(b), "%llX", (unsigned long long)a);
    return b;
}
void WriterHunt() {
    // let the builder record S and arm
    for (int i = 0; i < 100 && !g_wS.load(); ++i) Sleep(10);
    const uintptr_t S = g_wS.load();
    if (!S) { LOG("JIT writer: no S"); return; }
    std::vector<DWORD> tids;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    THREADENTRY32 te{sizeof(te)};
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te))
        if (te.th32OwnerProcessID == GetCurrentProcessId() && te.th32ThreadID != GetCurrentThreadId()) tids.push_back(te.th32ThreadID);
    CloseHandle(snap);
    std::vector<HANDLE> hs;
    for (DWORD t : tids) if (HANDLE h = OpenThread(THREAD_GET_CONTEXT | THREAD_SUSPEND_RESUME, FALSE, t)) hs.push_back(h);
    std::map<std::string, int> agg;
    static uintptr_t chains[256][11];
    int events = 0, polls = 0;
    const ULONGLONG t0 = GetTickCount64();
    while (events < 30 && GetTickCount64() - t0 < 15000) {
        uint32_t v = 0;
        if (!Rd((void*)(S + 0x8C), &v, 4)) break;
        ++polls;
        if (v == kMarker || !g_wArm.load()) { YieldProcessor(); continue; }
        // overwritten: freeze everyone, unwind into preallocated arrays (no heap use while others are suspended)
        for (HANDLE h : hs) SuspendThread(h);
        for (size_t k = 0; k < hs.size() && k < 256; ++k) {
            chains[k][0] = 0;
            CONTEXT c{};
            c.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
            if (!GetThreadContext(hs[k], &c)) continue;
            for (int d = 0; d < 10; ++d) {
                chains[k][d] = c.Rip;
                chains[k][d + 1] = 0;
                if (c.Rip < g_base || c.Rip >= g_base + 0x20000000) { if (d == 0) { chains[k][0] = 0; } break; }  // only exe-leaf threads, stop outside the exe
                DWORD64 ib = 0;
                PRUNTIME_FUNCTION fe = RtlLookupFunctionEntry(c.Rip, &ib, nullptr);
                if (!fe) break;
                const uintptr_t before = c.Rsp;
                PVOID hd = nullptr; DWORD64 ef = 0;
                RtlVirtualUnwind(UNW_FLAG_NHANDLER, ib, c.Rip, fe, &c, &hd, &ef, nullptr);
                if (!c.Rip || c.Rsp <= before) break;
            }
        }
        for (HANDLE h : hs) ResumeThread(h);
        for (size_t k = 0; k < hs.size() && k < 256; ++k) {
            if (!chains[k][0]) continue;
            std::string st;
            for (int d = 0; d < 10 && chains[k][d]; ++d) st += (d ? " <- " : "") + Mod(chains[k][d]);
            agg["t" + std::to_string(tids[k]) + ": " + st]++;
        }
        ++events;
        g_wArm = false;  // re-armed by the next builder call
    }
    for (HANDLE h : hs) CloseHandle(h);
    LOG("JIT writer: %d events, %d polls, %zu threads", events, polls, tids.size());
    int n = 0;
    for (auto& e : agg) if (e.second >= 3 && n++ < 60) LOG("JIT writer x%d %s", e.second, e.first.c_str());
}

DWORD WINAPI Poll(LPVOID) {
    const std::wstring trig = vr::g_gameDir + L"\\hfwvr_jitprobe.trigger";
    const std::wstring trig2 = vr::g_gameDir + L"\\hfwvr_jitsync.trigger";
    for (;;) {
        Sleep(250);
        if (GetFileAttributesW(trig2.c_str()) != INVALID_FILE_ATTRIBUTES) {  // dev: "0" / "1" / "1 sx sy"
            char b2[64] = {};
            if (FILE* f = _wfopen(trig2.c_str(), L"r")) { fgets(b2, sizeof(b2), f); fclose(f); }
            DeleteFileW(trig2.c_str());
            if (b2[0] == 'L') { jittersync::DebugFrames(atoi(b2 + 1)); continue; }
            if (b2[0] == 'F') { render_features::Request(atoi(b2 + 1)); LOG("JitterSync: dev: feature toggle %d requested", atoi(b2 + 1)); continue; }
            if (b2[0] == 'R') { sl_hooks::DevResetEvery(atoi(b2 + 1)); LOG("JitterSync: dev: DLSS reset every frame %d", atoi(b2 + 1)); continue; }
            if (b2[0] == 'S') {
                auto& c = vr::g_config;
                sscanf_s(b2 + 1, "%f %f %f", &c.devHeadSwayM, &c.devHeadSwayDeg, &c.devHeadSwayPeriod);
                LOG("JitterSync: dev: head sway %.3f m %.1f deg period %.1f s", c.devHeadSwayM, c.devHeadSwayDeg, c.devHeadSwayPeriod);
                continue;
            }
            if (b2[0] == 'G') { vr::g_config.jitterSyncLag = atoi(b2 + 1); LOG("JitterSync: dev: lag %d", vr::g_config.jitterSyncLag); continue; }
            int on = 1; float sx = vr::g_config.jitterSyncSign[0], sy = vr::g_config.jitterSyncSign[1];
            sscanf_s(b2, "%d %f %f", &on, &sx, &sy);
            vr::g_config.jitterSync = on != 0;
            vr::g_config.jitterSyncSign[0] = sx;
            vr::g_config.jitterSyncSign[1] = sy;
            LOG("JitterSync: dev: %d, signs %.0f %.0f", on, sx, sy);
            jittersync::LogStats();
        }
        if (GetFileAttributesW(trig.c_str()) == INVALID_FILE_ATTRIBUTES) continue;
        char buf[16] = {};
        if (FILE* f = _wfopen(trig.c_str(), L"r")) { fgets(buf, sizeof(buf), f); fclose(f); }
        DeleteFileW(trig.c_str());
        if (!strncmp(buf, "scan", 4)) g_scanCall = 0; else if (!strncmp(buf, "table", 5)) TableHunt(); else if (!strncmp(buf, "writer", 6)) { g_wS = 0; g_wOn = true; WriterHunt(); g_wOn = false; } else g_burst = 16;
    }
}
}  // namespace

void Install() {
    g_base = (uintptr_t)GetModuleHandleW(nullptr);
    // lea rcx,[r8+4E0h]; lea rdx,[rsp+20h]; vmovss xmm1,[r9+90h]; vmovss xmm0,[r9+8Ch]  (function = match - 0x60)
    auto hits = camhook::FindPattern("49 8D 88 E0 04 00 00 48 8D 54 24 20 C4 C1 7A 10 89 90 00 00 00 C4 C1 7A 10 81 8C 00 00 00");
    if (hits.size() != 1) { LOG("jitprobe: SL constants builder NOT FOUND (%zu)", hits.size()); return; }
    const uintptr_t fn = hits[0] - 0x60;
    uint8_t pro[7] = {};
    static const uint8_t kPro[7] = {0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x08};
    if (!Rd((void*)fn, pro, 7) || memcmp(pro, kPro, 7)) { LOG("jitprobe: prologue mismatch at exe+0x%llX", (unsigned long long)(fn - g_base)); return; }
    MH_STATUS a = MH_CreateHook((void*)fn, (void*)&Hk_Fn, (void**)&o_Fn);
    MH_STATUS b = a == MH_OK ? MH_EnableHook((void*)fn) : a;
    LOG("jitprobe: SL constants builder exe+0x%llX hooked (%d / %d), hfwvr_jitprobe.trigger = dump 16 calls", (unsigned long long)(fn - g_base), (int)a, (int)b);
    HANDLE t = CreateThread(nullptr, 0, Poll, nullptr, 0, nullptr);
    if (t) CloseHandle(t);
}
}  // namespace jitprobe
