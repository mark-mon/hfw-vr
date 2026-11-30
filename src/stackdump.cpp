#include "stackdump.h"

#include <windows.h>

#include <cstdio>
#include <cstring>

#include "log.h"

namespace stackdump {
void Log(const char* what) {
    void* fr[40] = {};
    const USHORT n = RtlCaptureStackBackTrace(1, 40, fr, nullptr);
    char line[2048];
    int len = snprintf(line, sizeof(line), "STACK %s: thread %lu:", what, GetCurrentThreadId());
    for (USHORT i = 0; i < n && len < (int)sizeof(line) - 64; ++i) {
        HMODULE m = nullptr;
        char name[MAX_PATH] = "?";
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               (LPCSTR)fr[i], &m) && m) {
            GetModuleFileNameA(m, name, MAX_PATH);
            const char* b = strrchr(name, '\\');
            if (b) memmove(name, b + 1, strlen(b));
            if (char* dot = strrchr(name, '.')) *dot = 0;
        }
        len += snprintf(line + len, sizeof(line) - len, " %s+0x%llX", m ? name : "?",
                        (unsigned long long)((uintptr_t)fr[i] - (uintptr_t)m));
    }
    LOG("%s", line);
}
}  // namespace stackdump
