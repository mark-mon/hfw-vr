// HFWVR: log hard faults (first chance: access violation, illegal instruction, stack overflow, ...) with module
// offsets, so a crash that the game's own handler turns into a quiet ExitProcess (test 009) leaves a trace.
// Logs at most 8; never handles anything (EXCEPTION_CONTINUE_SEARCH).
#include <windows.h>
#include <atomic>
#include <cstdio>
#include "log.h"

namespace fault_log {
namespace {
std::atomic<int> g_n{0};
void Where(uintptr_t a, char* out, size_t n) {
    HMODULE m = nullptr;
    char name[MAX_PATH] = "?";
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)a, &m) && m) {
        GetModuleFileNameA(m, name, MAX_PATH);
        const char* b = strrchr(name, '\\');
        if (b) memmove(name, b + 1, strlen(b));
        snprintf(out, n, "%s+0x%llX", name, (unsigned long long)(a - (uintptr_t)m));
    } else {
        snprintf(out, n, "%p", (void*)a);
    }
}
LONG CALLBACK Veh(EXCEPTION_POINTERS* e) {
    const DWORD c = e->ExceptionRecord->ExceptionCode;
    if (c != EXCEPTION_ACCESS_VIOLATION && c != EXCEPTION_ILLEGAL_INSTRUCTION && c != EXCEPTION_STACK_OVERFLOW &&
        c != EXCEPTION_PRIV_INSTRUCTION && c != EXCEPTION_INT_DIVIDE_BY_ZERO && c != 0xC0000409 /*stack buffer overrun*/)
        return EXCEPTION_CONTINUE_SEARCH;
    if (g_n.fetch_add(1) >= 8) return EXCEPTION_CONTINUE_SEARCH;
    char at[160];
    Where((uintptr_t)e->ExceptionRecord->ExceptionAddress, at, sizeof(at));
    const CONTEXT* x = e->ContextRecord;
    LOG("FAULT 0x%08lX at %s (thread %lu) info %llX %llX", c, at, GetCurrentThreadId(),
        (unsigned long long)e->ExceptionRecord->ExceptionInformation[0], (unsigned long long)e->ExceptionRecord->ExceptionInformation[1]);
    LOG("FAULT   rax %llX rbx %llX rcx %llX rdx %llX rsi %llX rdi %llX r8 %llX r9 %llX r12 %llX rsp %llX",
        x->Rax, x->Rbx, x->Rcx, x->Rdx, x->Rsi, x->Rdi, x->R8, x->R9, x->R12, x->Rsp);
    // return addresses on the stack (first 12 that point into modules)
    const uintptr_t* sp = (const uintptr_t*)x->Rsp;
    int shown = 0;
    for (int i = 0; i < 512 && shown < 12; ++i) {
        uintptr_t v = 0;
        SIZE_T got = 0;
        if (!ReadProcessMemory(GetCurrentProcess(), sp + i, &v, sizeof(v), &got)) break;
        HMODULE m = nullptr;
        if (v < 0x10000 || !GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)v, &m)) continue;
        char w[160];
        Where(v, w, sizeof(w));
        LOG("FAULT   stack+0x%X %s", i * 8, w);
        ++shown;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}
}  // namespace
void Install() { AddVectoredExceptionHandler(1, Veh); LOG("Fault log installed (first-chance hard faults, max 8)"); }
}  // namespace fault_log
