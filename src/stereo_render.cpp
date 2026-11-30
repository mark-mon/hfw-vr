// HFWVR stereo state. Forked from CDVR (Crimson Desert).
// HFW (2026-11-26): synchronized native stereo WITHOUT a game frame-timer hook. The main thread updates the camera
// once per frame and reads its clock through a plain QPC wrapper (exe+0x16CB9EC); Present runs on ANOTHER thread
// (test 006). So the eye flips at each camera update (NextEye), and from the left frame's camera update to the right
// frame's, the main thread's QueryPerformanceCounter reads are shifted back by one frame interval (qpcprobe
// BeginShift): the right frame sees ~the left frame's time (dt ~0), the next left frame the full elapsed time (no
// half-speed animation, CD build 14 lesson). TimeSync bit 4 shifts every thread instead. The CD-specific frame-timer
// and scene-frame hooks below are no longer installed.
// Stage 3a "alternate eye" (VRMode AltEye = 3): the camera hook (camhook.cpp) gives each game frame one eye,
// alternating left / right; xr_screen submits every present as its own OpenXR frame with the other eye's last image
// (frame-warp path without a rebuild = alternate eye rendering). Stepping stone to native stereo (VRMode Native = 2:
// both eyes in the same game tick, game clock held for the second) - the frame / clock hooks are not found yet, so
// Native runs as AltEye for now.
// VRMode Native = 2 (synchronized stereo, test 022+): game frames alternate left / right eye; the frame timer
// (UpdateFrameTime exe+0xC16A00: timer = [game+0x68], +0x60 last QPC, +0x6C dt ...) is held on every right-eye frame
// (its QueryPerformanceCounter reads return the timer's last counter -> dt = 0, nothing lost), so both eyes show the
// same game moment. One OpenXR frame spans the two presents (xr_screen NativePresent).
// Dev trigger hfwvr_vrmode.trigger: "0".."3" switches VRMode at run time.
#include "stereo_render.h"
#include "jittersync.h"

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <string>

#include "config.h"
#include "render_features.h"
#include "log.h"
#include "vr_shared.h"
#include "camhook.h"
#include "qpcprobe.h"
#include <cstring>
#include <vector>
#include "xr_screen.h"
#include "MinHook.h"

namespace stereo_render {
namespace {

std::atomic<int> g_mode{0};               // 0 off, 2 native (synchronized), 4 alternate eye
std::atomic<int> g_eye{0};                // eye of the main-view camera update now being rendered
std::atomic<uint64_t> g_presents{0};      // Present calls (game)
std::atomic<uint64_t> g_lastMainPresent{0};  // present count at the last main-view update (+1, 0 = never)
std::atomic<uint64_t> g_mainRun{0};       // consecutive presents with a main-view update
std::atomic<ULONGLONG> g_runStart{0};
std::atomic<bool> g_active{false};
std::atomic<bool> g_gameplaySeen{false};
std::atomic<long> g_switches{0};
std::atomic<unsigned long> g_gameThread{0};
constexpr uint64_t kWindow = 3;           // main view updated within this many presents
constexpr uint64_t kStableUpdates = 120;  // ...in a row, and for kStableMs, before stereo starts
constexpr ULONGLONG kStableMs = 1000;

void Evaluate() {
    const uint64_t p = g_presents.load(std::memory_order_relaxed);
    const uint64_t last = g_lastMainPresent.load(std::memory_order_relaxed);
    const bool live = last && p + 1 - last <= kWindow;
    if (!live) g_mainRun = 0;
    const bool stable = live && g_mainRun.load(std::memory_order_relaxed) >= kStableUpdates &&
                        GetTickCount64() - g_runStart.load(std::memory_order_relaxed) >= kStableMs;
    if (stable && !g_gameplaySeen.exchange(true)) LOG("STEREO: gameplay camera stable (first gameplay)");
    const bool want = g_mode.load(std::memory_order_relaxed) != 0 && (g_active.load() ? live : stable) && !xr::HudMovieMode();
    if (want != g_active.load()) {
        g_active = want;
        const long n = ++g_switches;
        if (n <= 50 || n % 100 == 0)
            LOG("STEREO: %s (switch %ld)", want ? "gameplay camera active: stereo" : "no gameplay camera: single image", n);
    }
}

// --- Frame timer (synchronized stereo)
using FrameTime_t = void(__fastcall*)(void*);
FrameTime_t o_FrameTime = nullptr;
std::atomic<int> g_syncPass{0};      // pass of the current game frame: 0 left (clock runs), 1 right (clock held)
std::atomic<long> g_held{0};
// HFWVR time sync (TimeSync, user Nov 22: vegetation out of sync between the eyes; test 053: the right eye's frame
// still has ~8 % moving pixels, the same as the left -> wind etc. advance by a clock other than the frame timer):
// 1 = for the whole right-eye frame the main thread's clock replays the left frame's times (real - (right start - left start)).
std::atomic<long long> g_leftStart{0};
std::atomic<long long> g_lastCamTime{0};
std::atomic<long> g_presentFlips{0}, g_shiftSkipped{0};
std::atomic<int> g_timeSyncDev{-1};
float g_heldDt[3] = {};
bool g_heldDtPending = false;
std::atomic<long> g_dtCarried{0}, g_dtNotCarried{0};

void __fastcall Hk_FrameTime(void* game) {
    render_features::OnMainThreadFrame();  // Effects menu toggles (game main thread)
    qpcprobe::EndShift();
    jittersync::OnFrameStart();
    const bool sync = g_mode.load(std::memory_order_relaxed) == 2 && g_active.load(std::memory_order_relaxed);
    if (!sync) {
        qpcprobe::SetGlobalShift(0);
        g_syncPass = 1;  // the first synchronized frame is a left eye
        o_FrameTime(game);
        return;
    }
    const int pass = g_syncPass.load(std::memory_order_relaxed) ^ 1;
    g_syncPass = pass;
    g_eye = pass;
    const long long now = qpcprobe::RealNow();
    if (pass == 0) {
        qpcprobe::SetGlobalShift(0);
        const long long prevLeft = g_leftStart.load();
        g_leftStart = now;
        o_FrameTime(game);
        // User Nov 24 (builds 14+): all animation at half speed. Their log: left dt 0.0065-0.0087 s at ~100 game
        // frames/s = ONE frame interval, held frame 0 -> game time advanced half as fast as real time (restoring the
        // timer's last counter on the held frame does not make the next left frame cover both frames). The held
        // frame's own dt (measured by the game, time scale and clamp included) is now added to the next left frame.
        if (vr::g_config.holdTimerFields && g_heldDtPending) {
            g_heldDtPending = false;
            void* tm = nullptr; SIZE_T g2 = 0;
            float f[3] = {};  // +0x6C dt, +0x70 / +0x74 raw dt
            if (ReadProcessMemory(GetCurrentProcess(), (uint8_t*)game + 0x68, &tm, 8, &g2) && tm &&
                ReadProcessMemory(GetCurrentProcess(), (uint8_t*)tm + 0x6C, f, 12, &g2)) {
                const double real = prevLeft > 0 ? (double)(now - prevLeft) / (double)qpcprobe::Freq() : 0.0;
                // only when the left dt is clearly short of the real time since the previous left frame
                if (real > 0 && real < 0.25 && f[1] < 0.75 * real) {
                    f[0] += g_heldDt[0]; f[1] += g_heldDt[1]; f[2] += g_heldDt[2];
                    SIZE_T put = 0;
                    WriteProcessMemory(GetCurrentProcess(), (uint8_t*)tm + 0x6C, f, 12, &put);
                    g_dtCarried.fetch_add(1, std::memory_order_relaxed);
                } else {
                    g_dtNotCarried.fetch_add(1, std::memory_order_relaxed);
                }
                static long s_c = 0;
                if ((s_c++ % 4000) == 10)
                    LOG("STEREO: left frame dt %.5f (held frame's %.5f carried over, real %.5f since the last left frame); %ld carried, %ld not",
                        f[0], g_heldDt[0], real, g_dtCarried.load(), g_dtNotCarried.load());
            }
        }
        {
            static long s_n = 0;
            void* tm = nullptr; SIZE_T g2 = 0;
            if ((s_n++ % 4000) == 10 && ReadProcessMemory(GetCurrentProcess(), (uint8_t*)game + 0x68, &tm, 8, &g2) && tm) {
                float f[4] = {};
                ReadProcessMemory(GetCurrentProcess(), (uint8_t*)tm + 0x68, f, 16, &g2);
                LOG("STEREO: left frame timer: prev dt %.5f dt %.5f raw %.5f %.5f", f[0], f[1], f[2], f[3]);
            }
        }
        return;
    }
    const int ts = g_timeSyncDev.load() >= 0 ? g_timeSyncDev.load() : vr::g_config.timeSync;
    // right eye: the timer reads its own last counter (dt 0, last unchanged)
    long long last = 0;
    SIZE_T got = 0;
    void* timer = nullptr;
    if (ReadProcessMemory(GetCurrentProcess(), (uint8_t*)game + 0x68, &timer, 8, &got) && timer &&
        ReadProcessMemory(GetCurrentProcess(), (uint8_t*)timer + 0x60, &last, 8, &got) && last > 0) {
        // test 093: the QPC override alone did NOT hold the clock (held frames had dt 0.005-0.012 s: the game time,
        // cloth, wind and animation advanced between the eyes). The timer's fields are now restored directly:
        // last counter as before, dt / raw dt 0, previous dt unchanged -> the next left frame gets the full elapsed time.
        uint8_t saved[0x18] = {};  // +0x60 last QPC (8), +0x68 prev dt, +0x6C dt, +0x70 / +0x74 raw dt
        const bool haveSaved = ReadProcessMemory(GetCurrentProcess(), (uint8_t*)timer + 0x60, saved, sizeof(saved), &got) != 0;
        qpcprobe::BeginOverride(last);
        o_FrameTime(game);
        qpcprobe::EndOverride();
        if (haveSaved && vr::g_config.holdTimerFields) {
            SIZE_T g3 = 0;  // the time the game measured for this frame: carried over to the next left frame
            if (ReadProcessMemory(GetCurrentProcess(), (uint8_t*)timer + 0x6C, g_heldDt, 12, &g3)) g_heldDtPending = true;
            uint8_t fix[0x18];
            memcpy(fix, saved, sizeof(fix));
            // dt, raw dt x2 = HeldFrameDt (prev dt +0x08 and last +0x00 as before the call). User Nov 23: with dt 0
            // exactly the game dropped button presses that landed on the held frame (precision aim L3 / Ctrl never
            // engaged) -> a tiny non-zero dt by default.
            const float hd = vr::g_config.heldFrameDt;
            memcpy(fix + 0x0C, &hd, 4);
            memcpy(fix + 0x10, &hd, 4);
            memcpy(fix + 0x14, &hd, 4);
            SIZE_T put = 0;
            WriteProcessMemory(GetCurrentProcess(), (uint8_t*)timer + 0x60, fix, sizeof(fix), &put);
        }
        {   // HFWVR diag: what the timer holds on a held frame (dt fields +0x68..+0x74)
            static long s_n = 0;
            if ((s_n++ % 4000) == 10) {
                float f[4] = {};
                ReadProcessMemory(GetCurrentProcess(), (uint8_t*)timer + 0x68, f, 16, &got);
                LOG("STEREO: held frame timer: prev dt %.5f dt %.5f raw %.5f %.5f", f[0], f[1], f[2], f[3]);
            }
        }
        if ((ts & 1) && g_leftStart.load() > 0 && now > g_leftStart.load()) qpcprobe::BeginShift(now - g_leftStart.load());
        // bit 4: every thread (jobs, render, audio...) replays the left frame's times until the next left frame
        if ((ts & 4) && g_leftStart.load() > 0 && now > g_leftStart.load() && now - g_leftStart.load() < 1000000000LL)
            qpcprobe::SetGlobalShift(now - g_leftStart.load());
        if (g_held.fetch_add(1) == 0) LOG("STEREO: synchronized stereo: first held frame (timer %p)", timer);
    } else {
        o_FrameTime(game);
    }
}

bool InstallFrameTime(bool logMiss) {
    // mov rdi,rcx; mov rdx,[rcx+68h]; mov eax,[rdx+6Ch]; mov [rdx+68h],eax; cmp byte [rip+x],0; je +17h  (function = match - 0x43)
    auto hits = camhook::FindPattern("48 8B F9 48 8B 51 68 8B 42 6C 89 42 68 80 3D ?? ?? ?? ?? 00 74 17");
    if (hits.size() != 1) {
        if (logMiss) LOG("STEREO: frame timer NOT FOUND (%zu matches) - no synchronized stereo", hits.size());
        return false;
    }
    void* fn = (void*)(hits[0] - 0x43);
    uint8_t head[4] = {};
    SIZE_T got = 0;
    const uint8_t kHead[4] = {0x48, 0x8B, 0xC4, 0x48};
    if (!ReadProcessMemory(GetCurrentProcess(), fn, head, 4, &got) || memcmp(head, kHead, 4) != 0 || !qpcprobe::Hooked()) {
        LOG("STEREO: frame timer prologue mismatch / no QPC hook - no synchronized stereo");
        return true;
    }
    MH_STATUS a = MH_CreateHook(fn, (void*)&Hk_FrameTime, (void**)&o_FrameTime);
    MH_STATUS b = a == MH_OK ? MH_EnableHook(fn) : a;
    LOG("STEREO: frame timer exe+0x%llX hooked (%d / %d)", (unsigned long long)((uintptr_t)fn - (uintptr_t)GetModuleHandleW(nullptr)), (int)a, (int)b);
    return true;
}

// --- Scene frame (exe+0x4150980 in build 26776744): per-frame scene / render submission on the main thread, called
// from the game frame (exe+0xB4AA09) as SceneFrame(obj, float a, float b, float c, void* p) with a, b, c read from
// [[obj']+0x6C..0x74] (delta times?). Dev: hfwvr_render2.trigger "0" normal, "1" twice with the same args,
// "2" twice with a, b, c = 0 for the second call.
using SceneFrame_t = void(__fastcall*)(void*, float, float, float, void*);
SceneFrame_t o_SceneFrame = nullptr;
std::atomic<int> g_twiceDev{0};
std::atomic<long> g_sceneCalls{0};
double g_qpfMs = 0;
double g_sumMs[2] = {0, 0};
long g_nSum = 0;
float g_lastArgs[3] = {0, 0, 0};
thread_local int t_scenePass = 0;

double QpcMs() {
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart / g_qpfMs;
}

void __fastcall Hk_SceneFrame(void* obj, float a, float b, float c, void* p) {
    g_sceneCalls.fetch_add(1, std::memory_order_relaxed);
    g_lastArgs[0] = a, g_lastArgs[1] = b, g_lastArgs[2] = c;
    const int dev = g_twiceDev.load(std::memory_order_relaxed);
    const double t0 = QpcMs();
    t_scenePass = 0;
    o_SceneFrame(obj, a, b, c, p);
    const double t1 = QpcMs();
    g_sumMs[0] += t1 - t0;
    if (dev) {
        t_scenePass = 1;
        if (dev == 2) o_SceneFrame(obj, 0.f, 0.f, 0.f, p);
        else o_SceneFrame(obj, a, b, c, p);
        t_scenePass = 0;
        g_sumMs[1] += QpcMs() - t1;
    }
    ++g_nSum;
}

bool InstallSceneFrame(bool logMiss) {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    g_qpfMs = (double)f.QuadPart / 1000.0;
    // body bytes after the prologue (vmovaps xmm9,xmm3 / xmm10,xmm2 / xmm6,xmm1; mov rsi,rcx; ...); function = match - 0x40
    const char* kBody = "C5 78 28 CB C5 78 28 D2 C5 F8 28 F1 48 8B F1 45 33 F6 48 8B 49 60 48 8B 89 ?? ?? ?? ?? E8";
    const uint8_t kHead[] = {0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x18};
    auto hits = camhook::FindPattern(kBody);
    if (hits.size() != 1) {
        if (logMiss) LOG("STEREO: scene frame function NOT FOUND (%zu matches)", hits.size());
        return false;
    }
    uint8_t head[7] = {};
    SIZE_T got = 0;
    void* fn = (void*)(hits[0] - 0x40);
    if (!ReadProcessMemory(GetCurrentProcess(), fn, head, 7, &got) || memcmp(head, kHead, 7) != 0) {
        LOG("STEREO: scene frame function prologue mismatch at exe+0x%llX", (unsigned long long)((uintptr_t)fn - (uintptr_t)GetModuleHandleW(nullptr)));
        return true;
    }
    MH_STATUS a = MH_CreateHook(fn, (void*)&Hk_SceneFrame, (void**)&o_SceneFrame);
    MH_STATUS b = a == MH_OK ? MH_EnableHook(fn) : a;
    LOG("STEREO: scene frame function exe+0x%llX hooked (%d / %d); hfwvr_render2.trigger 0/1/2",
        (unsigned long long)((uintptr_t)fn - (uintptr_t)GetModuleHandleW(nullptr)), (int)a, (int)b);
    return true;
}

DWORD WINAPI ControlThread(LPVOID) {
    const std::wstring trigger = vr::g_gameDir + L"\\hfwvr_vrmode.trigger";
    const std::wstring trig2 = vr::g_gameDir + L"\\hfwvr_render2.trigger";
    // HFW: no CD frame-timer / scene-frame hooks (InstallFrameTime / InstallSceneFrame are CD signatures).
    ULONGLONG lastLog = GetTickCount64();
    long lastCalls = 0;
    for (;;) {
        Sleep(200);
        if (GetFileAttributesW(trig2.c_str()) != INVALID_FILE_ATTRIBUTES) {
            char b2[8] = {};
            if (FILE* f = _wfopen(trig2.c_str(), L"r")) { fgets(b2, sizeof(b2), f); fclose(f); }
            DeleteFileW(trig2.c_str());
            g_twiceDev = (b2[0] >= '0' && b2[0] <= '2') ? b2[0] - '0' : 0;
            LOG("STEREO: dev: scene frame %s", g_twiceDev == 0 ? "once" : g_twiceDev == 1 ? "twice (same args)" : "twice (2nd with 0 args)");
        }
        if (o_SceneFrame && GetTickCount64() - lastLog >= 5000) {
            const long n = g_sceneCalls.load();
            const ULONGLONG now = GetTickCount64();
            LOG("STEREO: scene frame %.1f/s, args %.5f %.5f %.5f, held frames %ld, CPU per call %.2f ms + second %.2f ms",
                (n - lastCalls) * 1000.0 / (now - lastLog), g_lastArgs[0], g_lastArgs[1], g_lastArgs[2], g_held.load(),
                g_nSum ? g_sumMs[0] / g_nSum : 0.0, g_nSum ? g_sumMs[1] / g_nSum : 0.0);
            g_sumMs[0] = g_sumMs[1] = 0;
            g_nSum = 0;
            lastCalls = n;
            lastLog = now;
        }
        {   // dev: hfwvr_timesync.trigger "0" / "1" / "auto"
            static const std::wstring trig3 = vr::g_gameDir + L"\\hfwvr_timesync.trigger";
            if (GetFileAttributesW(trig3.c_str()) != INVALID_FILE_ATTRIBUTES) {
                char b3[8] = {};
                if (FILE* f = _wfopen(trig3.c_str(), L"r")) { fgets(b3, sizeof(b3), f); fclose(f); }
                DeleteFileW(trig3.c_str());
                g_timeSyncDev = (b3[0] >= '0' && b3[0] <= '9') ? b3[0] - '0' : -1;
                LOG("STEREO: dev: time sync %d (shifted clock reads so far %ld)", g_timeSyncDev.load(), qpcprobe::ShiftReads());
            }
        }
        if (GetFileAttributesW(trigger.c_str()) == INVALID_FILE_ATTRIBUTES) continue;
        char buf[16] = {};
        if (FILE* f = _wfopen(trigger.c_str(), L"r")) { fgets(buf, sizeof(buf), f); fclose(f); }
        DeleteFileW(trigger.c_str());
        const int m = buf[0] >= '0' && buf[0] <= '3' ? buf[0] - '0' : 1;
        vr::g_config.vrMode = m;
        SetStereoMode(m);
        LOG("STEREO: dev trigger: VRMode %d", m);
    }
}

}  // namespace

int CurrentPass() { return g_active.load(std::memory_order_relaxed) ? g_eye.load(std::memory_order_relaxed) : 0; }
long HeldFrames() { return g_held.load(); }
int ViewCount() { return g_active.load(std::memory_order_relaxed) && g_mode.load(std::memory_order_relaxed) == 2 ? 2 : 1; }
int FrameEye() { return g_active.load(std::memory_order_relaxed) ? g_eye.load(std::memory_order_relaxed) : -1; }
int PassIndex() { return 0; }
int SyncPass() {
    return g_active.load(std::memory_order_relaxed) && g_mode.load(std::memory_order_relaxed) == 2 ? g_syncPass.load(std::memory_order_relaxed) : -1;
}
bool NativeActive() { return g_active.load(std::memory_order_relaxed); }
bool WarpActive() { return g_active.load(std::memory_order_relaxed) && g_mode.load(std::memory_order_relaxed) == 4; }  // AltEye: every present is its own frame
void SetStereoMode(int vrMode) {
    g_mode = vrMode == 2 ? 2 : vrMode == 3 ? 4 : 0;
    LOG("STEREO: VRMode %d -> %s", vrMode, g_mode == 2 ? "synchronized native stereo (clock held for the right eye)" : g_mode ? "alternate eye per frame" : "stereo off");
}
void SetNativeMode(bool on) { SetStereoMode(on ? 2 : 0); }

// camhook: a main-view camera update is about to be modified. Returns the eye for it (-1 = mono).
int NextEye() {
    g_gameThread.store(GetCurrentThreadId(), std::memory_order_relaxed);
    qpcprobe::SetMainThread(GetCurrentThreadId());
    const uint64_t p = g_presents.load(std::memory_order_relaxed);
    const uint64_t last = g_lastMainPresent.exchange(p + 1);
    if (last && p + 1 - last <= kWindow) {
        if (g_mainRun.fetch_add(1) == 0) g_runStart = GetTickCount64();
    } else {
        g_mainRun = 1;
        g_runStart = GetTickCount64();
    }
    if (!g_active.load(std::memory_order_relaxed) || g_mode.load(std::memory_order_relaxed) != 2) {
        qpcprobe::EndShift();
        qpcprobe::SetGlobalShift(0);
        g_syncPass = 1;  // the first synchronized frame is a left eye
        if (!g_active.load(std::memory_order_relaxed)) return -1;
    }
    if (g_mode.load(std::memory_order_relaxed) == 2) {
        // HFW: the camera update is once per main-thread frame and the game PRESENTS ON ANOTHER THREAD (test 006),
        // so the eye flips here. Clock hold: from the left frame's camera update until the right frame's, this
        // thread's clock runs one frame interval (the last camera-to-camera time) behind, so the right frame's
        // start-of-frame time read lands ~on the left frame's and the next left frame gets the full elapsed time.
        const long long now = qpcprobe::RealNow();
        const int pass = g_syncPass.load(std::memory_order_relaxed) ^ 1;
        g_syncPass = pass;
        g_eye = pass;
        g_presentFlips.fetch_add(1, std::memory_order_relaxed);
        const int ts = g_timeSyncDev.load() >= 0 ? g_timeSyncDev.load() : (vr::g_config.timeSync ? vr::g_config.timeSync : 1);
        const long long prev = g_lastCamTime.exchange(now);
        if (pass == 0) {
            const long long d = now - prev;
            if (prev > 0 && d > 0 && d < qpcprobe::Freq() / 4) {
                if (ts & 1) qpcprobe::BeginShift(d);
                if (ts & 4) qpcprobe::SetGlobalShift(d);
                if (g_held.fetch_add(1) == 0)
                    LOG("STEREO: synchronized stereo: first held frame, clock shift %.2f ms (TimeSync %d)", d * 1000.0 / qpcprobe::Freq(), ts);
                if ((g_held.load() % 3000) == 0)
                    LOG("STEREO: %ld held frames, %ld eye flips, %ld shifts skipped, shifted clock reads %ld, last shift %.2f ms",
                        g_held.load(), g_presentFlips.load(), g_shiftSkipped.load(), qpcprobe::ShiftReads(), d * 1000.0 / qpcprobe::Freq());
            } else {
                g_shiftSkipped.fetch_add(1);
            }
        } else {
            qpcprobe::EndShift();
            qpcprobe::SetGlobalShift(0);
        }
        return pass;
    }
    const int e = g_eye.load(std::memory_order_relaxed) ^ 1;
    g_eye = e;
    return e;
}

void NoteMainView() { NextEye(); }
long ModeSwitches() { return g_switches.load(); }
bool GameplayReached() { return g_gameplaySeen.load(); }
bool SkipThisPresent() { return false; }
void OnPresentBegin() { Evaluate(); }
// TimeSync bit 2: the render thread's clock replays the left frame's times while it works on a right-eye frame (the
// frame after a presented left image), like bit 1 does for the main thread.
std::atomic<long long> g_renderLeftStart{0};
std::atomic<unsigned long> g_presentThread{0};
void OnPresentEnd() {
    g_presents.fetch_add(1, std::memory_order_relaxed);
    const unsigned long t = GetCurrentThreadId();
    if (g_presentThread.exchange(t) != t) LOG("STEREO: game presents on thread %lu (game thread %lu)", t, g_gameThread.load());
}
void* FrameFnAddr() { return nullptr; }
unsigned long GameThreadId() { return g_gameThread.load(std::memory_order_relaxed); }
PassTotals TakePassTotals() { return PassTotals{}; }

void Install() {
    if ((vr::g_config.vrMode == 2 || vr::g_config.vrMode == 3) && vr::g_config.vrOutput) {
        SetStereoMode(vr::g_config.vrMode);
    }
    HANDLE t = CreateThread(nullptr, 0, ControlThread, nullptr, 0, nullptr);
    if (t) CloseHandle(t);
}

void SetClockHold(bool on) { g_timeSyncDev = on ? -1 : 0; LOG("STEREO: stereo test: right-eye clock hold %d", (int)on); }
}  // namespace stereo_render
