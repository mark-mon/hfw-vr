#include "qpcprobe.h"

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <string>
#include <intrin.h>

#include "MinHook.h"
#include "config.h"
#include "log.h"

namespace qpcprobe {
namespace {
using Qpc_t = BOOL(WINAPI*)(LARGE_INTEGER*);
Qpc_t o_Qpc = nullptr;
std::atomic<bool> g_on{false};
std::atomic<unsigned long> g_main{0};
struct Rec { uintptr_t ret; unsigned long tid; long n; };
Rec g_recs[64];
int g_n = 0;
SRWLOCK g_lock = SRWLOCK_INIT;

thread_local bool t_override = false;
thread_local long long t_value = 0;
thread_local bool t_shiftOn = false;   // HFWVR: this thread's clock runs shifted back (right-eye frame replays the left's times)
thread_local long long t_shift = 0;
std::atomic<long> g_shiftReads{0};
std::atomic<long long> g_globalShift{0};  // HFWVR TimeSync bit 4: every thread's clock runs shifted back (0 = off)
using Tgt_t = DWORD(WINAPI*)();
Tgt_t o_Tgt = nullptr;
using Gst_t = void(WINAPI*)(LPFILETIME);
Gst_t o_Gst = nullptr;
long long g_qpf = 10000000;
DWORD WINAPI Hk_Tgt() {
    const DWORD r = o_Tgt();
    const long long g = g_globalShift.load(std::memory_order_relaxed);
    if (g > 0) { g_shiftReads.fetch_add(1, std::memory_order_relaxed); return r - (DWORD)(g * 1000 / g_qpf); }
    return r;
}
void WINAPI Hk_Gst(LPFILETIME f) {
    o_Gst(f);
    const long long g = g_globalShift.load(std::memory_order_relaxed);
    if (g > 0 && f) {
        ULARGE_INTEGER u; u.LowPart = f->dwLowDateTime; u.HighPart = f->dwHighDateTime;
        u.QuadPart -= (unsigned long long)(g * 10000000 / g_qpf);
        f->dwLowDateTime = u.LowPart; f->dwHighDateTime = u.HighPart;
        g_shiftReads.fetch_add(1, std::memory_order_relaxed);
    }
}

uintptr_t g_exeLo = 0, g_exeHi = 0;
inline bool FromExe(uintptr_t ra) { return ra >= g_exeLo && ra < g_exeHi; }
BOOL WINAPI Hk_Qpc(LARGE_INTEGER* c) {
    if (t_override && c) {  // clock hold (stereo_render): this thread's frame timer reads the held counter
        c->QuadPart = t_value;
        return TRUE;
    }
    const BOOL r = o_Qpc(c);
    if (t_shiftOn && c && r && FromExe((uintptr_t)_ReturnAddress())) {  // HFW: only the game's own reads (the driver
        c->QuadPart -= t_shift;                                           // spin-waits on this thread too, test 008)
        g_shiftReads.fetch_add(1, std::memory_order_relaxed);
    } else if (c && r) {
        const long long g = g_globalShift.load(std::memory_order_relaxed);
        if (g > 0) { c->QuadPart -= g; g_shiftReads.fetch_add(1, std::memory_order_relaxed); }
    }
    if (g_on.load(std::memory_order_relaxed)) {
        const uintptr_t ra = (uintptr_t)_ReturnAddress();
        const unsigned long tid = GetCurrentThreadId();
        AcquireSRWLockExclusive(&g_lock);
        int i = 0;
        while (i < g_n && !(g_recs[i].ret == ra && g_recs[i].tid == tid)) ++i;
        if (i == g_n && g_n < 64) g_recs[g_n++] = Rec{ra, tid, 0};
        if (i < 64) ++g_recs[i].n;
        ReleaseSRWLockExclusive(&g_lock);
    }
    return r;
}

void Describe(uintptr_t a, char* out, size_t n) {
    HMODULE m = nullptr;
    char name[MAX_PATH] = "?";
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)a, &m) && m) {
        GetModuleFileNameA(m, name, MAX_PATH);
        const char* b = strrchr(name, '\\');
        if (b) memmove(name, b + 1, strlen(b));
    }
    snprintf(out, n, "%s+0x%llX", name, (unsigned long long)(a - (uintptr_t)m));
}

DWORD WINAPI Thread(LPVOID) {
    const std::wstring trig = vr::g_gameDir + L"\\hfwvr_qpc.trigger";
    for (;;) {
        Sleep(250);
        if (GetFileAttributesW(trig.c_str()) == INVALID_FILE_ATTRIBUTES) continue;
        DeleteFileW(trig.c_str());
        AcquireSRWLockExclusive(&g_lock);
        g_n = 0;
        ReleaseSRWLockExclusive(&g_lock);
        g_on = true;
        Sleep(2000);
        g_on = false;
        AcquireSRWLockExclusive(&g_lock);
        LOG("QPC probe: %d call sites over 2 s (main thread %lu):", g_n, g_main.load());
        for (int i = 0; i < g_n; ++i) {
            char d[160];
            Describe(g_recs[i].ret, d, sizeof(d));
            LOG("QPC probe:   %-34s thread %6lu%s  %6ld calls (%.1f/s)", d, g_recs[i].tid, g_recs[i].tid == g_main.load() ? " MAIN" : "     ",
                g_recs[i].n, g_recs[i].n / 2.0);
        }
        ReleaseSRWLockExclusive(&g_lock);
    }
}
}  // namespace

void SetMainThread(unsigned long tid) { g_main = tid; }
bool Hooked() { return o_Qpc != nullptr; }
void BeginOverride(long long value) { t_value = value; t_override = true; }
void EndOverride() { t_override = false; }
void BeginShift(long long ticks) { t_shift = ticks; t_shiftOn = ticks > 0; }
void EndShift() { t_shiftOn = false; }
long long Freq() { LARGE_INTEGER f{}; static long long s = (QueryPerformanceFrequency(&f) && f.QuadPart > 0) ? f.QuadPart : 10000000; return s; }
long long RealNow() { LARGE_INTEGER v{}; if (o_Qpc) o_Qpc(&v); else QueryPerformanceCounter(&v); return v.QuadPart; }
long ShiftReads() { return g_shiftReads.load(); }
void SetGlobalShift(long long ticks) { g_globalShift = ticks > 0 ? ticks : 0; }

void Install() {
    {
        auto* b = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
        auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(b + reinterpret_cast<IMAGE_DOS_HEADER*>(b)->e_lfanew);
        g_exeLo = (uintptr_t)b; g_exeHi = g_exeLo + nt->OptionalHeader.SizeOfImage;
    }
    void* fn = (void*)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "QueryPerformanceCounter");
    MH_STATUS a = fn ? MH_CreateHook(fn, (void*)&Hk_Qpc, (void**)&o_Qpc) : MH_ERROR_FUNCTION_NOT_FOUND;
    MH_STATUS b = a == MH_OK ? MH_EnableHook(fn) : a;
    { LARGE_INTEGER f{}; if (QueryPerformanceFrequency(&f) && f.QuadPart > 0) g_qpf = f.QuadPart; }
    if (HMODULE w = LoadLibraryW(L"winmm.dll")) {
        void* t = (void*)GetProcAddress(w, "timeGetTime");
        if (t && MH_CreateHook(t, (void*)&Hk_Tgt, (void**)&o_Tgt) == MH_OK) MH_EnableHook(t);
    }
    {
        void* t = (void*)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "GetSystemTimeAsFileTime");
        if (t && MH_CreateHook(t, (void*)&Hk_Gst, (void**)&o_Gst) == MH_OK) MH_EnableHook(t);
    }
    LOG("QPC probe: timeGetTime %s, GetSystemTimeAsFileTime %s", o_Tgt ? "hooked" : "-", o_Gst ? "hooked" : "-");
    LOG("QPC probe: hook %d / %d (hfwvr_qpc.trigger = 2 s call-site histogram)", (int)a, (int)b);
    if (b == MH_OK) {
        HANDLE t = CreateThread(nullptr, 0, Thread, nullptr, 0, nullptr);
        if (t) CloseHandle(t);
    }
}
}  // namespace qpcprobe
