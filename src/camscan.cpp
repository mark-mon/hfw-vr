// HFWVR dev tool: find the game's camera in memory and the code that writes it (Crimson Desert, BlackSpace engine -
// the renderer has no RTTI). Trigger: <game>\hfwvr_camscan.trigger, first line "<label> [watch]".
//
// Camera block found in test 004 (two copies per frame, private heap):
//   -0x40  view matrix, row-vector (world -> camera; columns = camera axes; row 3 = -pos . axes)
//   +0x00  projection, row-vector, reversed-Z infinite: [sx 0 0 0 | 0 sy 0 0 | 0 0 0 1 | 0 0 near 0], near 0.2
//   +0x40  camera world position (metres, +Y up)
//   +0xD8  fovY (radians), near
// Scan: every committed private read-write region is read with ReadProcessMemory in 1 MB chunks (never touches a
// page directly: the copy protection kills the process on any access violation). A hit = projection as above AND an
// orthonormal 3x3 at -0x40 with w column (0,0,0,1). Logged as "CAMSCAN"; 0x400 bytes around each written to
// <game>\hfwvr_scan\<label>_NN_<addr>.bin.
// "watch": hardware write watchpoints (debug registers, all threads) on each block's view translation x (-0x10) for
// 3 s per group of 4: logs every writing instruction with an unwound call stack ("CAMSCAN writer").
// <game>\hfwvr_scan\<label>_done.txt when finished.
#include "camscan.h"

#include <windows.h>
#include <tlhelp32.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "config.h"
#include "log.h"

namespace camscan {
namespace {

bool ReadSafe(const void* p, void* out, size_t n) {
    SIZE_T got = 0;
    return ReadProcessMemory(GetCurrentProcess(), p, out, n, &got) && got == n;
}

bool Scale(float v) { return std::isfinite(v) && v > 0.25f && v < 8.f; }

bool IsProj(const float* m) {
    if (!Scale(m[0]) || !Scale(m[5])) return false;
    const float r = m[0] / m[5];
    if (r < 0.3f || r > 1.2f) return false;
    return m[1] == 0 && m[2] == 0 && m[3] == 0 && m[4] == 0 && m[6] == 0 && m[7] == 0 && std::fabs(m[8]) < 0.02f &&
           std::fabs(m[9]) < 0.02f && m[10] == 0 && m[11] == 1.f && m[12] == 0 && m[13] == 0 && m[14] > 0.f &&
           m[14] < 10.f && m[15] == 0;
}

bool IsView(const float* v) {  // row-vector 4x4: 3x3 orthonormal, column 3 = (0,0,0,1)
    if (v[3] != 0 || v[7] != 0 || v[11] != 0 || v[15] != 1.f) return false;
    for (int i = 0; i < 16; ++i)
        if (!std::isfinite(v[i])) return false;
    for (int r = 0; r < 3; ++r) {
        float l = v[r * 4] * v[r * 4] + v[r * 4 + 1] * v[r * 4 + 1] + v[r * 4 + 2] * v[r * 4 + 2];
        if (std::fabs(l - 1.f) > 2e-3f) return false;
    }
    for (int a = 0; a < 3; ++a)
        for (int b = a + 1; b < 3; ++b) {
            float d = v[a * 4] * v[b * 4] + v[a * 4 + 1] * v[b * 4 + 1] + v[a * 4 + 2] * v[b * 4 + 2];
            if (std::fabs(d) > 2e-3f) return false;
        }
    return true;
}

struct Block {
    uintptr_t proj;
    float view[16], p[16];
    MEMORY_BASIC_INFORMATION mbi;
};

std::vector<Block> Scan(const std::string& label, size_t maxBlocks) {
    std::vector<Block> out;
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    uintptr_t a = (uintptr_t)si.lpMinimumApplicationAddress, end = (uintptr_t)si.lpMaximumApplicationAddress;
    const size_t chunk = 1 << 20, over = 0x100;
    std::vector<uint8_t> buf(chunk + over);
    size_t regions = 0, bytes = 0;
    const DWORD t0 = GetTickCount();
    while (a < end && out.size() < maxBlocks) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery((void*)a, &mbi, sizeof(mbi))) break;
        const uintptr_t next = (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
        const DWORD prot = mbi.Protect & 0xFF;
        if (mbi.State == MEM_COMMIT && mbi.Type == MEM_PRIVATE && (prot == PAGE_READWRITE) &&
            !(mbi.Protect & (PAGE_GUARD | PAGE_NOCACHE | PAGE_WRITECOMBINE)) && mbi.RegionSize <= (1ull << 30)) {
            ++regions;
            for (uintptr_t p = (uintptr_t)mbi.BaseAddress; p < next && out.size() < maxBlocks; p += chunk) {
                const size_t n = (size_t)std::min<uintptr_t>(chunk + over, next - p);
                if (n < 0x80 || !ReadSafe((void*)p, buf.data(), n)) continue;
                bytes += n;
                for (size_t off = 0x40; off + 64 <= n && off < chunk; off += 4) {
                    const float* m = reinterpret_cast<const float*>(&buf[off]);
                    if (m[11] != 1.f || !IsProj(m)) continue;
                    const float* v = reinterpret_cast<const float*>(&buf[off - 0x40]);
                    if (!IsView(v)) continue;
                    Block b{};
                    b.proj = p + off;
                    memcpy(b.view, v, 64);
                    memcpy(b.p, m, 64);
                    b.mbi = mbi;
                    out.push_back(b);
                    if (out.size() >= maxBlocks) break;
                }
            }
        }
        a = next;
    }
    LOG("CAMSCAN %s: %zu camera blocks in %zu regions (%zu MB) in %lu ms", label.c_str(), out.size(), regions,
        bytes >> 20, GetTickCount() - t0);
    return out;
}

void DescribeAndDump(const std::string& label, const std::vector<Block>& bs) {
    const std::wstring dir = vr::g_gameDir + L"\\hfwvr_scan";
    CreateDirectoryW(dir.c_str(), nullptr);
    std::wstring wl(label.begin(), label.end());
    for (size_t i = 0; i < bs.size(); ++i) {
        const Block& b = bs[i];
        const float* v = b.view;
        // camera position = -(t . axes) with axes = columns of the 3x3
        float pos[3];
        for (int k = 0; k < 3; ++k) pos[k] = -(v[12] * v[k * 4 + 0] + v[13] * v[k * 4 + 1] + v[14] * v[k * 4 + 2]);
        LOG("CAMSCAN %s block %zu: proj %p (region %p size 0x%zX) fovY %.2f aspect %.3f near %.3g jitter %.3g %.3g | "
            "pos (%.2f %.2f %.2f) fwd col2 (%.3f %.3f %.3f)",
            label.c_str(), i, (void*)b.proj, b.mbi.BaseAddress, (size_t)b.mbi.RegionSize,
            2 * atan(1.0 / b.p[5]) * 57.29578, b.p[5] / b.p[0], b.p[14], b.p[8], b.p[9], pos[0], pos[1], pos[2], v[2],
            v[6], v[10]);
        uint8_t dump[0x800];
        const uintptr_t from = std::max<uintptr_t>((uintptr_t)b.mbi.BaseAddress, b.proj - 0x400);
        const uintptr_t to = std::min<uintptr_t>((uintptr_t)b.mbi.BaseAddress + b.mbi.RegionSize, b.proj + 0x400);
        if (!ReadSafe((void*)from, dump, to - from)) continue;
        wchar_t name[MAX_PATH];
        swprintf_s(name, L"%s\\%s_%02zu_%p_%llx.bin", dir.c_str(), wl.c_str(), i, (void*)b.proj,
                   (unsigned long long)(b.proj - from));
        if (FILE* f = _wfopen(name, L"wb")) {
            fwrite(dump, 1, to - from, f);
            fclose(f);
        }
    }
}

// ---- hardware write watchpoints (from FF16VR cam_probe.cpp) -----------------------------------------------------
std::string ModOff(uintptr_t a) {
    HMODULE m = nullptr;
    char name[MAX_PATH] = "?";
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCSTR)a, &m) && m) {
        GetModuleFileNameA(m, name, MAX_PATH);
        const char* s = strrchr(name, '\\');
        char o[MAX_PATH + 32];
        snprintf(o, sizeof(o), "%s+0x%llX", s ? s + 1 : name, (unsigned long long)(a - (uintptr_t)m));
        return o;
    }
    char o[32];
    snprintf(o, sizeof(o), "%p", (void*)a);
    return o;
}

constexpr int kMaxWriters = 64, kFrames = 12;
struct Writer {
    std::atomic<uintptr_t> rip{0};
    std::atomic<int> count{0};
    int slot = 0;
    uintptr_t frames[kFrames] = {};
    uintptr_t regs[6] = {};  // rcx rdx r8 r9 rbx rdi at the write
};
Writer g_w[kMaxWriters];
std::atomic<int> g_nw{0};
std::atomic<bool> g_armed{false};
PVOID g_veh = nullptr;

void Unwind(CONTEXT c, uintptr_t* frames) {
    for (int i = 0; i < kFrames; ++i) {
        DWORD64 imageBase = 0;
        PRUNTIME_FUNCTION fe = RtlLookupFunctionEntry(c.Rip, &imageBase, nullptr);
        if (fe) {
            PVOID hd = nullptr;
            DWORD64 ef = 0;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, c.Rip, fe, &c, &hd, &ef, nullptr);
        } else {
            DWORD64 ret = 0;
            if (!ReadSafe((void*)c.Rsp, &ret, 8)) break;
            c.Rip = ret;
            c.Rsp += 8;
        }
        if (!c.Rip) break;
        frames[i] = (uintptr_t)c.Rip;
    }
}

LONG CALLBACK Veh(PEXCEPTION_POINTERS ep) {
    if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP || !g_armed) return EXCEPTION_CONTINUE_SEARCH;
    CONTEXT* c = ep->ContextRecord;
    const DWORD64 dr6 = c->Dr6;
    if (!(dr6 & 0xF)) return EXCEPTION_CONTINUE_SEARCH;
    const int slot = (dr6 & 1) ? 0 : (dr6 & 2) ? 1 : (dr6 & 4) ? 2 : 3;
    const uintptr_t rip = (uintptr_t)c->Rip;
    int n = std::min(g_nw.load(), kMaxWriters), found = -1;
    for (int i = 0; i < n; ++i)
        if (g_w[i].rip.load() == rip && g_w[i].slot == slot) { found = i; break; }
    if (found < 0) {
        const int idx = g_nw.fetch_add(1);
        if (idx < kMaxWriters) {
            g_w[idx].slot = slot;
            g_w[idx].regs[0] = c->Rcx, g_w[idx].regs[1] = c->Rdx, g_w[idx].regs[2] = c->R8, g_w[idx].regs[3] = c->R9;
            g_w[idx].regs[4] = c->Rbx, g_w[idx].regs[5] = c->Rdi;
            Unwind(*c, g_w[idx].frames);
            g_w[idx].rip.store(rip);
            found = idx;
        }
    }
    if (found >= 0) g_w[found].count.fetch_add(1);
    c->Dr6 = 0;
    return EXCEPTION_CONTINUE_EXECUTION;
}

int SetBreakpoints(const uintptr_t* addrs, int n) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    THREADENTRY32 te{sizeof(te)};
    const DWORD pid = GetCurrentProcessId(), self = GetCurrentThreadId();
    int threads = 0;
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != pid || te.th32ThreadID == self) continue;
        HANDLE t = OpenThread(THREAD_GET_CONTEXT | THREAD_SET_CONTEXT | THREAD_SUSPEND_RESUME, FALSE, te.th32ThreadID);
        if (!t) continue;
        if (SuspendThread(t) != (DWORD)-1) {
            CONTEXT c{};
            c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
            if (GetThreadContext(t, &c)) {
                DWORD64 dr7 = 0;
                DWORD64* dr[4] = {&c.Dr0, &c.Dr1, &c.Dr2, &c.Dr3};
                for (int i = 0; i < 4; ++i) {
                    *dr[i] = i < n ? addrs[i] : 0;
                    if (i < n) dr7 |= (1ull << (i * 2)) | (1ull << (16 + i * 4)) | (3ull << (18 + i * 4));  // write, 4 bytes
                }
                c.Dr7 = dr7;
                c.Dr6 = 0;
                if (SetThreadContext(t, &c)) ++threads;
            }
            ResumeThread(t);
        }
        CloseHandle(t);
    }
    CloseHandle(snap);
    return threads;
}

void Watch(const std::vector<Block>& bs, DWORD ms) {
    if (!g_veh) g_veh = AddVectoredExceptionHandler(1, Veh);
    for (size_t base = 0; base < bs.size(); base += 4) {
        const int n = (int)std::min<size_t>(4, bs.size() - base);
        uintptr_t addrs[4] = {};
        for (int i = 0; i < n; ++i) addrs[i] = bs[base + i].proj - 0x10;  // view row 3 x (translation)
        for (auto& w : g_w) { w.rip = 0; w.count = 0; memset(w.frames, 0, sizeof(w.frames)); }
        g_nw = 0;
        g_armed = true;
        const int th = SetBreakpoints(addrs, n);
        LOG("CAMSCAN watch: blocks %zu..%zu, breakpoints set in %d threads for %lu ms", base, base + n - 1, th, ms);
        Sleep(ms);
        SetBreakpoints(addrs, 0);
        Sleep(50);
        g_armed = false;
        const int nw = std::min(g_nw.load(), kMaxWriters);
        for (int i = 0; i < n; ++i) {
            int writes = 0;
            for (int w = 0; w < nw; ++w) if (g_w[w].slot == i) writes += g_w[w].count;
            LOG("CAMSCAN block %zu (%p): %d writes", base + i, (void*)addrs[i], writes);
            for (int w = 0; w < nw; ++w) {
                if (g_w[w].slot != i) continue;
                std::string st;
                for (int f = 0; f < kFrames && g_w[w].frames[f]; ++f) st += " <- " + ModOff(g_w[w].frames[f]);
                LOG("CAMSCAN   writer %s x%d  rcx %p rdx %p r8 %p r9 %p rbx %p rdi %p  stack:%s", ModOff(g_w[w].rip).c_str(),
                    g_w[w].count.load(), (void*)g_w[w].regs[0], (void*)g_w[w].regs[1], (void*)g_w[w].regs[2],
                    (void*)g_w[w].regs[3], (void*)g_w[w].regs[4], (void*)g_w[w].regs[5], st.c_str());
            }
        }
    }
}

// "ptr": every qword in committed read-write memory (private heaps AND the exe's / DLLs' data sections) whose value
// lies in [lo, hi) - who points at the camera object. Logs the location, its module offset when in an image, and the
// pointed-to offset.
void PtrScan(const std::string& label, uintptr_t lo, uintptr_t hi) {
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    uintptr_t a = (uintptr_t)si.lpMinimumApplicationAddress, end = (uintptr_t)si.lpMaximumApplicationAddress;
    const size_t chunk = 1 << 20;
    std::vector<uint8_t> buf(chunk);
    int hits = 0;
    const DWORD t0 = GetTickCount();
    LOG("CAMSCAN %s ptr: pointers into [%p, %p)", label.c_str(), (void*)lo, (void*)hi);
    while (a < end && hits < 300) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery((void*)a, &mbi, sizeof(mbi))) break;
        const uintptr_t next = (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
        const DWORD prot = mbi.Protect & 0xFF;
        const bool rw = prot == PAGE_READWRITE || prot == PAGE_WRITECOPY;
        if (mbi.State == MEM_COMMIT && rw && (mbi.Type == MEM_PRIVATE || mbi.Type == MEM_IMAGE) &&
            !(mbi.Protect & (PAGE_GUARD | PAGE_NOCACHE | PAGE_WRITECOMBINE)) && mbi.RegionSize <= (1ull << 30)) {
            for (uintptr_t p = (uintptr_t)mbi.BaseAddress; p < next && hits < 300; p += chunk) {
                const size_t n = (size_t)std::min<uintptr_t>(chunk, next - p);
                if (!ReadSafe((void*)p, buf.data(), n)) continue;
                const uint64_t* q = reinterpret_cast<const uint64_t*>(buf.data());
                for (size_t i = 0; i < n / 8; ++i) {
                    if (q[i] < lo || q[i] >= hi) continue;
                    const uintptr_t at = p + i * 8;
                    LOG("CAMSCAN %s ptr hit %d: at %p (%s, region %p) -> %p (+0x%llX from lo)", label.c_str(), hits,
                        (void*)at, mbi.Type == MEM_IMAGE ? ModOff(at).c_str() : "heap", mbi.BaseAddress, (void*)q[i],
                        (unsigned long long)(q[i] - lo));
                    if (++hits >= 300) break;
                }
            }
        }
        a = next;
    }
    LOG("CAMSCAN %s ptr: %d hits in %lu ms", label.c_str(), hits, GetTickCount() - t0);
}

void BigDump(const std::string& label, uintptr_t at, size_t before, size_t after) {
    const std::wstring dir = vr::g_gameDir + L"\\hfwvr_scan";
    CreateDirectoryW(dir.c_str(), nullptr);
    std::vector<uint8_t> b(before + after);
    size_t ok = 0;
    for (size_t o = 0; o < b.size(); o += 0x1000) {  // page by page: unreadable pages stay zero
        const uintptr_t p = at - before + o;
        if (ReadSafe((void*)p, &b[o], std::min<size_t>(0x1000, b.size() - o))) ok += 0x1000;
    }
    std::wstring wl(label.begin(), label.end());
    wchar_t name[MAX_PATH];
    swprintf_s(name, L"%s\\%s_big_%p_%llx.bin", dir.c_str(), wl.c_str(), (void*)at, (unsigned long long)before);
    if (FILE* f = _wfopen(name, L"wb")) {
        fwrite(b.data(), 1, b.size(), f);
        fclose(f);
    }
    LOG("CAMSCAN %s big dump %p -0x%zX +0x%zX (%zu KB readable)", label.c_str(), (void*)at, before, after, ok >> 10);
}

// "stack": which function's frame holds the live camera struct (it lives on the main thread's stack).
// 1) the thread whose stack (TEB StackLimit..StackBase) contains the block; 2) ONE suspend / GetThreadContext /
// resume, logged, then 2 s pause (does the copy protection tolerate it? debug registers were not tolerated);
// 3) 300 samples 5 ms apart: suspend, unwind with RtlVirtualUnwind (exe .pdata), resume; the frame whose stack range
// contains the block = owner. Logs a histogram of owners with their caller chains.
typedef LONG(NTAPI* NtQIT_t)(HANDLE, int, PVOID, ULONG, PULONG);
struct ThreadBasic { LONG ExitStatus; PVOID Teb; PVOID Pid; PVOID Tid; ULONG_PTR Affinity; LONG Pri, BasePri; };

void StackSample(const std::string& label, uintptr_t block) {
    auto ntqit = (NtQIT_t)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationThread");
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    THREADENTRY32 te{sizeof(te)};
    DWORD tid = 0;
    uintptr_t sBase = 0, sLimit = 0;
    for (BOOL ok = Thread32First(snap, &te); ok && !tid; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != GetCurrentProcessId()) continue;
        HANDLE t = OpenThread(THREAD_QUERY_INFORMATION, FALSE, te.th32ThreadID);
        if (!t) continue;
        ThreadBasic tb{};
        if (ntqit && ntqit(t, 0, &tb, sizeof(tb), nullptr) == 0 && tb.Teb) {
            uintptr_t nt[3] = {};  // NT_TIB: ExceptionList, StackBase, StackLimit
            if (ReadSafe(tb.Teb, nt, sizeof(nt)) && block >= nt[2] && block < nt[1]) { tid = te.th32ThreadID; sBase = nt[1]; sLimit = nt[2]; }
        }
        CloseHandle(t);
    }
    CloseHandle(snap);
    LOG("CAMSCAN %s stack: block %p is on thread %lu (stack %p..%p)", label.c_str(), (void*)block, tid, (void*)sLimit, (void*)sBase);
    if (!tid) return;
    HANDLE t = OpenThread(THREAD_GET_CONTEXT | THREAD_SUSPEND_RESUME | THREAD_QUERY_INFORMATION, FALSE, tid);
    if (!t) return;
    {
        SuspendThread(t);
        CONTEXT c{};
        c.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
        BOOL g = GetThreadContext(t, &c);
        ResumeThread(t);
        LOG("CAMSCAN %s stack: single suspend test: context %d rip %s rsp %p - waiting 2 s", label.c_str(), g, ModOff(c.Rip).c_str(), (void*)c.Rsp);
        Sleep(2000);
        LOG("CAMSCAN %s stack: still alive after the suspend test", label.c_str());
    }
    struct Owner { uintptr_t fn; uintptr_t chain[8]; int n; };
    std::vector<Owner> owners;
    int samples = 0, inFrame = 0;
    for (int i = 0; i < 300; ++i) {
        Sleep(5);
        if (SuspendThread(t) == (DWORD)-1) break;
        CONTEXT c{};
        c.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
        Owner o{};
        bool found = false;
        if (GetThreadContext(t, &c) && c.Rsp < block) {
            ++samples;
            uintptr_t chain[24] = {};
            int depth = 0, ownerAt = -1;
            for (; depth < 24; ++depth) {
                DWORD64 ib = 0;
                const uintptr_t rspBefore = c.Rsp, rip = c.Rip;
                PRUNTIME_FUNCTION fe = RtlLookupFunctionEntry(c.Rip, &ib, nullptr);
                if (!fe) break;
                chain[depth] = ib + fe->BeginAddress;
                PVOID hd = nullptr;
                DWORD64 ef = 0;
                RtlVirtualUnwind(UNW_FLAG_NHANDLER, ib, c.Rip, fe, &c, &hd, &ef, nullptr);
                (void)rip;
                if (ownerAt < 0 && block >= rspBefore && block < c.Rsp) ownerAt = depth;
                if (!c.Rip || c.Rsp <= rspBefore || c.Rsp > sBase) break;
                if (ownerAt >= 0 && depth >= ownerAt + 7) break;
            }
            if (ownerAt >= 0) {
                found = true;
                o.fn = chain[ownerAt];
                for (int k = 0; k < 8 && ownerAt + k < 24; ++k) o.chain[k] = chain[ownerAt + k];
            }
        }
        ResumeThread(t);
        if (!found) continue;
        ++inFrame;
        bool merged = false;
        for (auto& e : owners)
            if (e.fn == o.fn && e.chain[1] == o.chain[1]) { ++e.n; merged = true; break; }
        if (!merged) { o.n = 1; owners.push_back(o); }
    }
    CloseHandle(t);
    LOG("CAMSCAN %s stack: %d samples below the block, %d with an owner frame found", label.c_str(), samples, inFrame);
    for (auto& e : owners) {
        std::string st;
        for (int k = 0; k < 8 && e.chain[k]; ++k) st += (k ? " <- " : "") + ModOff(e.chain[k]);
        LOG("CAMSCAN %s stack: owner x%d: %s", label.c_str(), e.n, st.c_str());
    }
}

// "poison": finds the code that fills the camera struct on the main thread's stack. While the main thread is
// suspended with its RSP above the block (block = dead stack memory), a NaN marker is written into projection [2][3]
// (normally exactly 1.0). Sampling continues (~1 ms); when the marker is found replaced by a valid camera
// (projection + view) while the thread is suspended, the unwound chain at that moment is recorded: the writer or its
// caller is on it. Up to 40 events, 30 s. Only suspend / context reads / WriteProcessMemory into dead stack memory.
bool WriteSafe(void* p, const void* in, size_t n) {
    SIZE_T put = 0;
    return WriteProcessMemory(GetCurrentProcess(), p, in, n, &put) && put == n;
}

void Poison(const std::string& label, uintptr_t view) {
    const uintptr_t proj = view + 0x40, slot = proj + 0x2C;
    auto ntqit = (NtQIT_t)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationThread");
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    THREADENTRY32 te{sizeof(te)};
    DWORD tid = 0;
    uintptr_t sBase = 0;
    for (BOOL ok = Thread32First(snap, &te); ok && !tid; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != GetCurrentProcessId()) continue;
        HANDLE t = OpenThread(THREAD_QUERY_INFORMATION, FALSE, te.th32ThreadID);
        if (!t) continue;
        ThreadBasic tb{};
        if (ntqit && ntqit(t, 0, &tb, sizeof(tb), nullptr) == 0 && tb.Teb) {
            uintptr_t nt[3] = {};
            if (ReadSafe(tb.Teb, nt, sizeof(nt)) && view >= nt[2] && view < nt[1]) { tid = te.th32ThreadID; sBase = nt[1]; }
        }
        CloseHandle(t);
    }
    CloseHandle(snap);
    if (!tid) { LOG("CAMSCAN %s poison: no thread owns %p", label.c_str(), (void*)view); return; }
    HANDLE t = OpenThread(THREAD_GET_CONTEXT | THREAD_SUSPEND_RESUME, FALSE, tid);
    if (!t) return;
    const uint32_t marker = 0x7FC0DEAD;
    struct Ev { uintptr_t leaf; uintptr_t chain[12]; int owner; int n; };
    std::vector<Ev> evs;
    int armed = 0, events = 0, samples = 0, foreign = 0;
    bool poisoned = false;
    const DWORD t0 = GetTickCount();
    while (GetTickCount() - t0 < 30000 && events < 40) {
        if (SuspendThread(t) == (DWORD)-1) break;
        CONTEXT c{};
        c.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
        if (GetThreadContext(t, &c)) {
            ++samples;
            if (c.Rsp > proj + 0x40) {  // block is dead stack memory: arm / re-arm the marker
                if (!poisoned) { if (WriteSafe((void*)slot, &marker, 4)) { poisoned = true; ++armed; } }
            } else if (poisoned) {
                uint32_t cur = 0;
                float m[16], v[16];
                if (ReadSafe((void*)slot, &cur, 4) && cur != marker) {
                    if (ReadSafe((void*)proj, m, 64) && ReadSafe((void*)view, v, 64) && IsProj(m) && IsView(v)) {
                        Ev e{};
                        e.leaf = c.Rip;
                        e.owner = -1;
                        CONTEXT u = c;
                        for (int d = 0; d < 12; ++d) {
                            DWORD64 ib = 0;
                            const uintptr_t before = u.Rsp;
                            PRUNTIME_FUNCTION fe = RtlLookupFunctionEntry(u.Rip, &ib, nullptr);
                            if (!fe) break;
                            e.chain[d] = ib + fe->BeginAddress;
                            PVOID hd = nullptr;
                            DWORD64 ef = 0;
                            RtlVirtualUnwind(UNW_FLAG_NHANDLER, ib, u.Rip, fe, &u, &hd, &ef, nullptr);
                            if (e.owner < 0 && view >= before && view < u.Rsp) e.owner = d;
                            if (!u.Rip || u.Rsp <= before || u.Rsp > sBase) break;
                        }
                        ++events;
                        bool merged = false;
                        for (auto& x : evs)
                            if (x.chain[0] == e.chain[0] && x.chain[1] == e.chain[1] && x.chain[2] == e.chain[2]) { ++x.n; merged = true; break; }
                        if (!merged) { e.n = 1; evs.push_back(e); }
                    } else {
                        ++foreign;  // something else used that stack slot
                    }
                    poisoned = false;
                }
            }
        }
        ResumeThread(t);
        Sleep(1);
    }
    CloseHandle(t);
    LOG("CAMSCAN %s poison: %d samples, %d armed, %d camera writes caught, %d foreign overwrites", label.c_str(), samples,
        armed, events, foreign);
    for (auto& e : evs) {
        std::string st;
        for (int k = 0; k < 12 && e.chain[k]; ++k) st += (k ? " <- " : "") + ModOff(e.chain[k]) + (k == e.owner ? "[OWNER]" : "");
        LOG("CAMSCAN %s poison: x%d leaf %s chain %s", label.c_str(), e.n, ModOff(e.leaf).c_str(), st.c_str());
    }
}

DWORD WINAPI Thread(LPVOID) {
    const std::wstring trig = vr::g_gameDir + L"\\hfwvr_camscan.trigger";
    for (;;) {
        Sleep(250);
        if (GetFileAttributesW(trig.c_str()) == INVALID_FILE_ATTRIBUTES) continue;
        char line[64] = "";
        if (FILE* f = _wfopen(trig.c_str(), L"r")) {
            if (!fgets(line, sizeof(line), f)) line[0] = 0;
            fclose(f);
        }
        DeleteFileW(trig.c_str());
        char label[32] = "scan", mode[32] = "";
        sscanf_s(line, "%31s %31s", label, (unsigned)sizeof(label), mode, (unsigned)sizeof(mode));
        std::vector<Block> bs = Scan(label, 32);
        DescribeAndDump(label, bs);
        if (!strcmp(mode, "watch") && !bs.empty()) Watch(bs, 3000);
        if (!strcmp(mode, "stack") && !bs.empty()) {
            uintptr_t low = 0;
            for (auto& b : bs)
                if (b.p[8] == 0 && b.p[9] == 0 && (b.view[12] != 0 || b.view[14] != 0) && (!low || b.proj < low)) low = b.proj;
            if (low) StackSample(label, low - 0x40);
        }
        if (!strcmp(mode, "poison") && !bs.empty()) {
            uintptr_t low = 0;
            for (auto& b : bs)
                if (b.p[8] == 0 && b.p[9] == 0 && (b.view[12] != 0 || b.view[14] != 0) && (!low || b.proj < low)) low = b.proj;
            if (low) Poison(label, low - 0x40);
        }
        if (!strcmp(mode, "ptr") && !bs.empty()) {
            // the lowest-address block is the long-lived one (same address in tests 004 and 005)
            // the live game camera: world-space (translation != 0), no jitter; the lowest such address is the
            // long-lived object (0x13FF690 in tests 004 / 005 / 006)
            uintptr_t low = 0;
            for (auto& b : bs)
                if (b.p[8] == 0 && b.p[9] == 0 && (b.view[12] != 0 || b.view[14] != 0) && (!low || b.proj < low)) low = b.proj;
            if (!low) low = bs[0].proj;
            BigDump(label, low, 0x8000, 0x2000);
            PtrScan(label, low - 0x8000, low + 0x400);
        }
        const std::wstring dir = vr::g_gameDir + L"\\hfwvr_scan";
        CreateDirectoryW(dir.c_str(), nullptr);
        std::wstring wl(label, label + strlen(label));
        if (FILE* f = _wfopen((dir + L"\\" + wl + L"_done.txt").c_str(), L"w")) {
            fprintf(f, "%zu blocks\n", bs.size());
            fclose(f);
        }
    }
    return 0;
}

}  // namespace

void Init() {
    HANDLE t = CreateThread(nullptr, 0, Thread, nullptr, 0, nullptr);
    if (t) CloseHandle(t);
}

}  // namespace camscan
