// HFWVR: Horizon Forbidden West code sites and globals, found by signature at start-up (no hard-coded offsets).
// Initial set = the sites R.E.A.L. VR hooks in HFW (README section 3.1), verified unique on exe 1.5.80.0
// (PE timestamp 0x667B1777, SizeOfImage 0x949F000, Steam build 14835813) on 2026-11-26.
// Build 01 only resolves and logs them; nothing is hooked yet.
#include "hfw_sigs.h"
#include "log.h"
#define SIGSCAN_HDE64_HEADER "../third_party/minhook/src/hde/hde64.h"
#include "sigscan.h"

namespace hfw_sigs {
uintptr_t g_addr[kCount] = {};
bool g_resolved = false;

static const sigscan::Entry kTab[kCount] = {
    // name                rva       code  req   pattern (dispOff < 0: the match itself)
    { "PatchCamera",       0xA90DBC, true, false, { { "C4 C1 7A 11 44 24 F4 C4 C1 7A 11 4C 24 F0 41 89 54 24 FC", -1, 0 } } },
    { "LocateHeadPitch",   0x1195538, true, false, { { "C5 F8 10 46 60 C5 F8 11 83 D0 04 00 00", -1, 0 } } },
    { "HeadPitch",         0x1194723, true, false, { { "48 8B CE C5 F8 10 00 C5 F8 11 43 60 C5 FA 10 4B 68", -1, 0 } } },
    { "Aiming",            0x144EDF8, true, false, { { "48 83 EC 58 83 B9 90 00 00 00 00 48 8B D9", -1, 0 } } },
    { "Focus",             0x106C5BF, true, false, { { "48 89 43 30 48 89 4B 38 C6 83 B0 02 00 00 01", -1, 0 } } },
    { "CloseCam",          0x119582C, true, false, { { "76 0A C5 FA 11 47 20 C5 FA 11 47 28 40 84 F6", -1, 0 } } },
    { "Gamepad",           0x89BA0,   true, false, { { "40 53 48 83 EC 60 48 8B D9 84 D2", -1, 0 } } },
    // HFW 0.31: first-person camera sites (Nexus CE table "HFW True FirstPerson 1.7.2"; unique on 1.5.80.0)
    { "FpExplore",         0x119620A, true, false, { { "C5 FA 11 B7 4C 07 00 00", -1, 0 } } },
    { "FpAim",             0x1195FA6, true, false, { { "C5 FA 10 83 48 07 00 00", -1, 0 } } },
    { "FpTarget",          0x1196136, true, false, { { "C5 FA 11 87 44 07 00 00 C5 F8 28 F0", -1, 0 } } },
    // globals (RIP-relative operand of the instruction ending at instrEnd)
    { "g_MenuFlag",        0, false, false, { { "48 8B 05 ?? ?? ?? ?? 88 0D ?? ?? ?? ?? 48 85 C0", 9, 13 } } },
    { "g_StatePtr",        0, false, false, { { "48 0F 44 FD 48 89 3D ?? ?? ?? ??", 7, 11 } } },
    { "g_GameState",       0, false, false, { { "44 89 63 18 FF 05 ?? ?? ?? ??", 6, 10 } } },
    { "g_StateByte",       0, false, false, { { "48 8D 0D ?? ?? ?? ?? 44 88 35 ?? ?? ?? ?? FF 15", 10, 14 } } },
    { "g_CreateDevicePath",0, false, false, { { "8B 95 E0 05 00 00 FF 50 20 48 8B 0D ?? ?? ?? ??", 12, 16 } } },
};

static void LogLine(const char* s) { LOG("sig: %s", s); }

void Resolve() {
    const sigscan::Result r = sigscan::Resolve(kTab, kCount, g_addr, 0x949F000, &LogLine);
    const uintptr_t base = (uintptr_t)GetModuleHandleW(nullptr);
    for (int i = 0; i < kCount; ++i)
        LOG("sig %-20s %s rva 0x%llX", kTab[i].name, g_addr[i] ? "found" : "MISSING",
            g_addr[i] ? (unsigned long long)(g_addr[i] - base) : 0ull);
    LOG("sigs: %d of %d found (known build: %s)", r.found, kCount, r.knownBuild ? "yes" : "no");
    g_resolved = true;
}
}  // namespace hfw_sigs
