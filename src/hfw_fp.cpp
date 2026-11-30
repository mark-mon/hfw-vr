// HFWVR 0.31: first-person camera (user request), after the Nexus Cheat Engine table "HFW True FirstPerson 1.7.2".
//
// The table patches two instructions in the player camera controller (the same object as the orbit distances the aim
// code reads: +0x740 / +0x744 / +0x748 / +0x74C, see hfw_aim OrbitDistance):
//   FpExplore  exe+0x119620A  vmovss [rdi+74Ch], xmm6      (camera distance update, function exe+0x1196040)
//   FpAim      exe+0x1195FA6  vmovss xmm0, [rbx+748h]      (distance blend in the caller, same object in rbx)
// and forces, every update: +0x748 (current distance) ~ 0, +0x744 (target distance) 0, +0x74C -0.22 (Natural), a
// 4-byte zero at +0x73E (as in the table), and the camera height +0xC9C / +0xCA4 = 1.23 (Natural) or +0xCA4 = +0xC9C
// (Immersive, which also feeds [+0x73E] * 1.65 into +0x744).
//
// Here both sites jump (5-byte jmp + 3 nops -> near trampoline -> our stub) to stubs that run the ORIGINAL
// instruction unchanged while g_hfwFpMode == 0, so FirstPerson = Off behaves exactly like before. The mode can change
// at any time (menu); when it goes back to Off the saved camera height is written back.
#include "hfw_fp.h"
#include <windows.h>
#include <cstdint>
#include <cstring>
#include "hfw_sigs.h"
#include "config.h"
#include "log.h"
#include <cmath>
#include <cstdio>
extern "C" uint8_t* volatile g_hfwLocated;
static uint8_t* hfw_aim_located_obj() { uint8_t* l = g_hfwLocated; return l ? l - 0x4D0 : nullptr; }

extern "C" volatile int g_hfwFpMode = 0;            // 0 off (original code), 1 Natural, 2 Immersive
extern "C" uint8_t* volatile g_hfwFpObj = nullptr;  // the camera controller (rbx at FpAim)
extern "C" volatile uint8_t g_hfwFpSaved = 0;       // camera height saved before the first first-person write
extern "C" volatile uint32_t g_hfwFpSavC9C = 0, g_hfwFpSavCA4 = 0;
extern "C" volatile long long g_hfwFpCalls = 0;
extern "C" uintptr_t g_hfwFpExploreBack = 0, g_hfwFpAimBack = 0;
extern "C" const float g_hfwFpRoll = 1.65f;
extern "C" void HfwFpExploreStub();
extern "C" void HfwFpAimStub();
extern "C" void HfwFpTargetStub();
extern "C" uintptr_t g_hfwFpTargetBack = 0;

// HFW 0.31b (test 059: the table's two sites only run on some paths - switching on while standing still did nothing
// until something moved the camera): FpTarget exe+0x1196136 `vmovss [rdi+744h], xmm0` runs on EVERY camera update and
// stores the target distance the game just computed (xmm0 is also its working value afterwards). In first person the
// target becomes 0, so the game's own smoothing brings the camera in (and back out at Off). Flags are dead here.
__attribute__((naked)) void HfwFpTargetStub() {
    __asm__ volatile(
        "cmpl $0, g_hfwFpMode(%rip)\n"
        "je 1f\n"
        "vxorps %xmm0, %xmm0, %xmm0\n"
        "1:\n"
        ".byte 0xC5,0xFA,0x11,0x87,0x44,0x07,0x00,0x00\n"   // vmovss [rdi+744h], xmm0 (original)
        "jmp *g_hfwFpTargetBack(%rip)\n");
}

// FpExplore: original `vmovss [rdi+74Ch], xmm6`. Flags are dead here (next instruction: jmp).
__attribute__((naked)) void HfwFpExploreStub() {
    __asm__ volatile(
        ".byte 0xC5,0xFA,0x11,0xB7,0x4C,0x07,0x00,0x00\n"   // vmovss [rdi+74Ch], xmm6 (original)
        "cmpl $0, g_hfwFpMode(%rip)\n"
        "je 9f\n"
        "cmpl $1, g_hfwFpMode(%rip)\n"
        "jne 1f\n"
        "movl $0xBE6147AE, 0x74c(%rdi)\n"                    // Natural: +0x74C = -0.22
        "1:\n"
        "movl $0x3A83126F, 0x748(%rdi)\n"                    // +0x748 = 0.001
        "movl $0, 0x744(%rdi)\n"                             // +0x744 = 0
        "movl $0, 0x73e(%rdi)\n"                             // +0x73E = 0 (4 bytes, as in the table)
        "9:\n"
        "jmp *g_hfwFpExploreBack(%rip)\n");
}

// FpAim: original `vmovss xmm0, [rbx+748h]`. Flags dead (vcomiss follows); xmm1 is overwritten right after.
__attribute__((naked)) void HfwFpAimStub() {
    __asm__ volatile(
        "mov %rbx, g_hfwFpObj(%rip)\n"
        "lock incq g_hfwFpCalls(%rip)\n"
        "cmpl $0, g_hfwFpMode(%rip)\n"
        "je 9f\n"
        "cmpb $0, g_hfwFpSaved(%rip)\n"                      // save the camera height once (restored at Off)
        "jne 2f\n"
        "push %rax\n"
        "mov 0xc9c(%rbx), %eax\n mov %eax, g_hfwFpSavC9C(%rip)\n"
        "mov 0xca4(%rbx), %eax\n mov %eax, g_hfwFpSavCA4(%rip)\n"
        "movb $1, g_hfwFpSaved(%rip)\n"
        "pop %rax\n"
        "2:\n"
        "cmpl $1, g_hfwFpMode(%rip)\n"
        "jne 3f\n"
        // Natural
        "movl $0xBE6147AE, 0x74c(%rbx)\n"                    // -0.22
        "movl $0, 0x744(%rbx)\n"
        "movl $0x3A83126F, 0x748(%rbx)\n"                    // 0.001
        "movl $0x3F9D70A4, 0xc9c(%rbx)\n"                    // 1.23
        "movl $0x3F9D70A4, 0xca4(%rbx)\n"                    // 1.23 (aiming)
        "jmp 9f\n"
        "3:\n"
        // Immersive
        ".byte 0xC5,0xFA,0x10,0x8B,0x3E,0x07,0x00,0x00\n"   // vmovss xmm1, [rbx+73Eh]
        "vmulss g_hfwFpRoll(%rip), %xmm1, %xmm1\n"
        ".byte 0xC5,0xFA,0x11,0x8B,0x44,0x07,0x00,0x00\n"   // vmovss [rbx+744h], xmm1
        "movl $0x38D1B717, 0x748(%rbx)\n"                    // 0.0001
        ".byte 0xC5,0xFA,0x10,0x8B,0x9C,0x0C,0x00,0x00\n"   // vmovss xmm1, [rbx+C9Ch]
        ".byte 0xC5,0xFA,0x11,0x8B,0xA4,0x0C,0x00,0x00\n"   // vmovss [rbx+CA4h], xmm1
        "9:\n"
        ".byte 0xC5,0xFA,0x10,0x83,0x48,0x07,0x00,0x00\n"   // vmovss xmm0, [rbx+748h] (original)
        "jmp *g_hfwFpAimBack(%rip)\n");
}

namespace hfw_fp {
namespace {
bool g_installed[3] = {};
int g_lastMode = 0;
ULONGLONG g_offSince = 0, g_nextLog = 0;

uint8_t* NearAlloc(uintptr_t site) {
    SYSTEM_INFO si; GetSystemInfo(&si);
    const uintptr_t gran = si.dwAllocationGranularity;
    uint8_t* tr = nullptr;
    for (uintptr_t a = (site & ~(gran - 1)) - gran; a > site - 0x7FF00000ull && !tr; a -= gran)
        tr = (uint8_t*)VirtualAlloc((void*)a, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
    return tr;
}
// 8-byte site -> jmp rel32 to a near trampoline (jmp [rip] -> stub) + 3 nops
bool Patch(const char* name, uintptr_t site, const uint8_t orig[8], void* stub, uintptr_t* back) {
    if (!site || memcmp((void*)site, orig, 8)) { LOG("fp: %s site not found / differs - first person unavailable", name); return false; }
    uint8_t* tr = NearAlloc(site);
    if (!tr) { LOG("fp: %s: no memory near the site", name); return false; }
    *back = site + 8;
    const uint8_t j[6] = {0xFF, 0x25, 0, 0, 0, 0};
    memcpy(tr, j, 6);
    const uint64_t t = (uint64_t)stub; memcpy(tr + 6, &t, 8);
    FlushInstructionCache(GetCurrentProcess(), tr, 14);
    uint8_t p[8] = {0xE9, 0, 0, 0, 0, 0x90, 0x90, 0x90};
    const int32_t rel = (int32_t)((intptr_t)tr - (intptr_t)(site + 5));
    memcpy(p + 1, &rel, 4);
    DWORD old;
    if (!VirtualProtect((void*)site, 8, PAGE_EXECUTE_READWRITE, &old)) return false;
    memcpy((void*)site, p, 8);
    VirtualProtect((void*)site, 8, old, &old);
    FlushInstructionCache(GetCurrentProcess(), (void*)site, 8);
    LOG("fp: %s hook installed at exe+0x%llX (trampoline %p)", name,
        (unsigned long long)(site - (uintptr_t)GetModuleHandleW(nullptr)), tr);
    return true;
}
}  // namespace

bool Install() {
    static const uint8_t kExplore[8] = {0xC5, 0xFA, 0x11, 0xB7, 0x4C, 0x07, 0x00, 0x00};
    static const uint8_t kAim[8] = {0xC5, 0xFA, 0x10, 0x83, 0x48, 0x07, 0x00, 0x00};
    // both or neither (half of the table would leave the camera between modes)
    const uintptr_t e = hfw_sigs::Addr(hfw_sigs::FpExplore), a = hfw_sigs::Addr(hfw_sigs::FpAim);
    if (!e || !a || memcmp((void*)e, kExplore, 8) || memcmp((void*)a, kAim, 8)) {
        LOG("fp: first-person sites not found / differ (explore %p, aim %p) - FirstPerson unavailable", (void*)e, (void*)a);
        return false;
    }
    g_installed[0] = Patch("explore", e, kExplore, (void*)&HfwFpExploreStub, &g_hfwFpExploreBack);
    g_installed[1] = g_installed[0] && Patch("aim", a, kAim, (void*)&HfwFpAimStub, &g_hfwFpAimBack);
    static const uint8_t kTarget[8] = {0xC5, 0xFA, 0x11, 0x87, 0x44, 0x07, 0x00, 0x00};
    g_installed[2] = g_installed[1] && Patch("target", hfw_sigs::Addr(hfw_sigs::FpTarget), kTarget, (void*)&HfwFpTargetStub, &g_hfwFpTargetBack);
    Tick();
    return g_installed[0] && g_installed[1] && g_installed[2];
}

void Dump(const char* tag) {
    uint8_t* o = g_hfwFpObj;
    if (!o) o = hfw_aim_located_obj();
    static float v[0x180];
    SIZE_T got = 0;
    if (!o || !ReadProcessMemory(GetCurrentProcess(), o + 0x700, v, sizeof(v), &got)) { LOG("fp: dump: no controller"); return; }
    for (int r = 0; r < 0x180; r += 16) {
        char line[512]; int k = snprintf(line, sizeof(line), "fp: dump%s +%03X:", tag, 0x700 + r * 4);
        for (int i = 0; i < 16; ++i) {
            const float f = v[r + i];
            k += (std::isfinite(f) && std::fabs(f) < 1e5f && (std::fabs(f) > 1e-4f || f == 0.f)) ? snprintf(line + k, sizeof(line) - k, " %.3f", f)
                                                                                                : snprintf(line + k, sizeof(line) - k, " ~");
        }
        LOG("%s", line);
    }
}

bool Available() { return g_installed[0] && g_installed[1] && g_installed[2]; }
bool Active() { return Available() && g_hfwFpMode != 0; }

void Tick() {
    if (!Available()) return;
    const int want = vr::g_config.firstPerson < 0 ? 0 : vr::g_config.firstPerson > 2 ? 2 : vr::g_config.firstPerson;
    const ULONGLONG now = GetTickCount64();
    if (want != g_lastMode) {
        LOG("fp: first person %s -> %s", g_lastMode == 1 ? "Natural" : g_lastMode == 2 ? "Immersive" : "off",
            want == 1 ? "Natural" : want == 2 ? "Immersive" : "off");
        g_hfwFpMode = want;
        if (want == 0) g_offSince = now;
        g_lastMode = want;
    }
    // back to Off: once the game has surely left the stub (a few frames), write the saved camera height back
    if (want == 0 && g_hfwFpSaved && now - g_offSince > 300) {
        uint8_t* o = g_hfwFpObj;
        const uint32_t c9c = g_hfwFpSavC9C, ca4 = g_hfwFpSavCA4;
        SIZE_T w = 0;
        const bool ok = o && WriteProcessMemory(GetCurrentProcess(), o + 0xC9C, (const void*)&c9c, 4, &w) &&
                        WriteProcessMemory(GetCurrentProcess(), o + 0xCA4, (const void*)&ca4, 4, &w);
        float f1, f2; memcpy(&f1, &c9c, 4); memcpy(&f2, &ca4, 4);
        LOG("fp: camera height restored (%.3f / %.3f)%s", f1, f2, ok ? "" : " - FAILED");
        g_hfwFpSaved = 0;
    }
    if (now >= g_nextLog && g_hfwFpObj) {
        g_nextLog = now + (g_hfwFpMode ? 5000 : 30000);
        float v[4] = {}, h[3] = {};
        SIZE_T got = 0;
        uint8_t* o = g_hfwFpObj;
        if (ReadProcessMemory(GetCurrentProcess(), o + 0x740, v, 16, &got) &&
            ReadProcessMemory(GetCurrentProcess(), o + 0xC9C, h, 12, &got))
            LOG("fp: mode %d, controller %p, dist %.3f %.3f %.3f %.3f, height %.3f / %.3f, calls %lld", (int)g_hfwFpMode,
                (void*)o, v[0], v[1], v[2], v[3], h[0], h[2], (long long)g_hfwFpCalls);
    }
}
}  // namespace hfw_fp
