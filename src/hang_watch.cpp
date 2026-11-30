#include "hang_watch.h"

#include <windows.h>
#include <atomic>
#include <cstdio>
#include <cstring>

#include "log.h"

namespace hang_watch {
namespace {
std::atomic<int> g_stage{0};
std::atomic<long long> g_presents{0};
std::atomic<int> g_inflight[4];
struct Th { const char* name; DWORD id; HANDLE h; };
Th g_th[6];
std::atomic<int> g_nth{0};
CRITICAL_SECTION g_cs;

void Describe(DWORD64 pc, char* out, size_t n) {
    HMODULE m = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)pc, &m) && m) {
        char path[MAX_PATH] = {};
        GetModuleFileNameA(m, path, sizeof(path));
        const char* name = strrchr(path, '\\');
        name = name ? name + 1 : path;
        snprintf(out, n, "%s+0x%llX", name, (unsigned long long)(pc - (DWORD64)m));
    } else snprintf(out, n, "0x%llX", (unsigned long long)pc);
}

void DumpThread(const Th& t) {
    if (SuspendThread(t.h) == (DWORD)-1) { LOG("hang: %s (T%lu): cannot suspend", t.name, t.id); return; }
    CONTEXT c{};
    c.ContextFlags = CONTEXT_FULL;
    char line[2048];
    size_t len = 0;
    if (GetThreadContext(t.h, &c)) {
        for (int i = 0; i < 28 && c.Rip; ++i) {
            char d[160];
            Describe(c.Rip, d, sizeof(d));
            len += snprintf(line + len, sizeof(line) - len, "%s%s", i ? " < " : "", d);
            if (len >= sizeof(line) - 200) break;
            DWORD64 imageBase = 0;
            PRUNTIME_FUNCTION f = RtlLookupFunctionEntry(c.Rip, &imageBase, nullptr);
            if (!f) {  // leaf function
                c.Rip = *(DWORD64*)c.Rsp;
                c.Rsp += 8;
            } else {
                void* hd = nullptr;
                DWORD64 est = 0;
                RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, c.Rip, f, &c, &hd, &est, nullptr);
            }
        }
    } else snprintf(line, sizeof(line), "(no context)");
    ResumeThread(t.h);
    LOG("hang: %s (T%lu) stack: %s", t.name, t.id, line);
}

DWORD WINAPI Watch(void*) {
    long long last = -1;
    ULONGLONG since = GetTickCount64();
    bool dumped = false;
    for (;;) {
        Sleep(500);
        const long long p = g_presents.load();
        const ULONGLONG now = GetTickCount64();
        if (p != last) { last = p; since = now; dumped = false; continue; }
        if (dumped || p < 30 || now - since < 4000) continue;
        dumped = true;
        LOG("hang: NO PRESENT for %.1f s (after %lld presents); present stage %d, in flight: XInput hook %d, xrSyncActions %d",
            (now - since) / 1000.0, p, g_stage.load(), g_inflight[0].load(), g_inflight[1].load());
        const int n = g_nth.load();
        for (int i = 0; i < n; ++i) DumpThread(g_th[i]);
    }
}
}  // namespace

void Start() {
    static bool s = false;
    if (s) return;
    s = true;
    InitializeCriticalSection(&g_cs);
    if (HANDLE t = CreateThread(nullptr, 0, Watch, nullptr, 0, nullptr)) CloseHandle(t);
}
void Stage(int s) { g_stage = s; }
void NotePresent() { ++g_presents; }
void RegisterThisThread(const char* name) {
    const int n = g_nth.load();
    for (int i = 0; i < n; ++i) if (!strcmp(g_th[i].name, name)) return;
    EnterCriticalSection(&g_cs);
    const int k = g_nth.load();
    bool have = false;
    for (int i = 0; i < k; ++i) if (!strcmp(g_th[i].name, name)) have = true;
    if (!have && k < 6) {
        HANDLE h = nullptr;
        DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &h,
                        THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, 0);
        g_th[k] = {name, GetCurrentThreadId(), h};
        g_nth = k + 1;
    }
    LeaveCriticalSection(&g_cs);
}
void Enter(int w) { ++g_inflight[w & 3]; }
void Leave(int w) { --g_inflight[w & 3]; }
}  // namespace hang_watch
