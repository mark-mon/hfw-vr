// HFWVR: in-memory overrides of HFW's graphics settings (registry HKCU\Software\Guerrilla Games\Horizon Forbidden West
// Complete Edition\Graphics, DWORDs; floats stored x1000). The game reads them with RegGetValueA / RegQueryValueExA
// and saves with RegSetValueExA (exe imports). The mod hands it different values for a few names and drops the game's
// writes of exactly those names, so the user's own saved settings stay untouched.
//   - VR render size (RenderScale > 0 or RenderWidth / RenderHeight): Fullscreen 0 (windowed), WindowMaximized 0
//     -> the game honours window resizes (borderless kept 2048 x 1152 whatever the window size, test 011); render_size
//     then sizes the window to the headset's eye size during gameplay.
//   - DisableMotionBlur: MotionBlurScale 0 (test 014: the left eye smeared while turning).
// Settings struct layout (descriptor table in exe+0xB4F60): Fullscreen +0x0, WindowWidth +0x10, MotionBlurScale +0x6C ...
#include "hfw_settings.h"
#include <windows.h>
#include <atomic>
#include <cstring>
#include "config.h"
#include "log.h"
#include <string>
#include <cstdlib>

namespace hfw_settings {
namespace {
struct Ov { const char* name; DWORD value; bool on; bool writeOnly; std::atomic<long> reads{0}, writesDropped{0}; };
Ov g_ov[] = {
    {"Fullscreen", 0, false, false}, {"ExclusiveFullscreen", 0, false, false}, {"WindowMaximized", 0, false, false},
    {"MotionBlurScale", 0, false, false},
    {"LetterboxCinematics", 0, false, false},   // HFW: no black bars over the cutscenes in the headset
    {"DynamicResolutionTargetFPS", 0, false, false},  // HFW (test 032): dynamic resolution off -> fixed DLSS input size
    // write-protected only (test 016: the game saved the maximized VR window's size as the user's window size)
    {"WindowWidth", 0, false, true}, {"WindowHeight", 0, false, true}, {"WindowLeft", 0, false, true},
    {"WindowTop", 0, false, true}, {"UserWindowWidth", 0, false, true}, {"UserWindowHeight", 0, false, true},
    // dev (config RegOverride = Name=Value;Name=Value): any other setting, read override + write protection
    {"", 0, false, false}, {"", 0, false, false}, {"", 0, false, false}, {"", 0, false, false},
};
char g_devNames[4][48];
bool g_active = false;
bool g_vrSize = false;

Ov* Find(const char* name, bool write = false) {
    if (!name || !HIWORD((ULONG_PTR)name)) return nullptr;
    for (Ov& o : g_ov) if (o.on && (write || !o.writeOnly) && _stricmp(o.name, name) == 0) return &o;
    return nullptr;
}

using RegGetValueA_t = LSTATUS(WINAPI*)(HKEY, LPCSTR, LPCSTR, DWORD, LPDWORD, PVOID, LPDWORD);
using RegQueryValueExA_t = LSTATUS(WINAPI*)(HKEY, LPCSTR, LPDWORD, LPDWORD, LPBYTE, LPDWORD);
using RegSetValueExA_t = LSTATUS(WINAPI*)(HKEY, LPCSTR, DWORD, DWORD, const BYTE*, DWORD);
RegGetValueA_t o_RegGetValueA = nullptr;
RegQueryValueExA_t o_RegQueryValueExA = nullptr;
RegSetValueExA_t o_RegSetValueExA = nullptr;

void Note(Ov* o) {
    if (o->reads.fetch_add(1) < 3) LOG("settings: game reads %s -> %lu (mod override)", o->name, o->value);
}

LSTATUS WINAPI Hk_RegGetValueA(HKEY k, LPCSTR sub, LPCSTR value, DWORD flags, LPDWORD type, PVOID data, LPDWORD cb) {
    if (Ov* o = Find(value)) {
        if (cb && data && *cb < sizeof(DWORD)) { *cb = sizeof(DWORD); return ERROR_MORE_DATA; }
        if (data) *(DWORD*)data = o->value;
        if (cb) *cb = sizeof(DWORD);
        if (type) *type = REG_DWORD;
        Note(o);
        return ERROR_SUCCESS;
    }
    return o_RegGetValueA(k, sub, value, flags, type, data, cb);
}
LSTATUS WINAPI Hk_RegQueryValueExA(HKEY k, LPCSTR value, LPDWORD res, LPDWORD type, LPBYTE data, LPDWORD cb) {
    if (Ov* o = Find(value)) {
        if (cb && data && *cb < sizeof(DWORD)) { *cb = sizeof(DWORD); return ERROR_MORE_DATA; }
        if (data) *(DWORD*)data = o->value;
        if (cb) *cb = sizeof(DWORD);
        if (type) *type = REG_DWORD;
        Note(o);
        return ERROR_SUCCESS;
    }
    return o_RegQueryValueExA(k, value, res, type, data, cb);
}
LSTATUS WINAPI Hk_RegSetValueExA(HKEY k, LPCSTR value, DWORD res, DWORD type, const BYTE* data, DWORD cb) {
    if (Ov* o = Find(value, true)) {
        if (o->writesDropped.fetch_add(1) < 3)
            LOG("settings: game saves %s = %lu - not written (mod override; your saved value stays)", o->name,
                data && cb >= 4 ? *(const DWORD*)data : 0ul);
        return ERROR_SUCCESS;
    }
    return o_RegSetValueExA(k, value, res, type, data, cb);
}

void* PatchImport(const char* dll, const char* fn, void* hook) {
    auto* base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
    const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    for (auto* imp = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress); imp->Name; ++imp) {
        if (_stricmp(reinterpret_cast<const char*>(base + imp->Name), dll) != 0) continue;
        auto* names = reinterpret_cast<IMAGE_THUNK_DATA*>(base + imp->OriginalFirstThunk);
        auto* addrs = reinterpret_cast<IMAGE_THUNK_DATA*>(base + imp->FirstThunk);
        for (; names->u1.AddressOfData; ++names, ++addrs) {
            if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)) continue;
            if (strcmp(reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + names->u1.AddressOfData)->Name, fn)) continue;
            DWORD old;
            if (!VirtualProtect(&addrs->u1.Function, sizeof(void*), PAGE_READWRITE, &old)) return nullptr;
            void* orig = reinterpret_cast<void*>(addrs->u1.Function);
            addrs->u1.Function = reinterpret_cast<ULONG_PTR>(hook);
            VirtualProtect(&addrs->u1.Function, sizeof(void*), old, &old);
            return orig;
        }
    }
    return nullptr;
}
}  // namespace

void Install() {
    const auto& c = vr::g_config;
    const bool vrSize = c.vrOutput && c.vrMode != 0 && (c.renderScale > 0.f || (c.renderWidth > 0 && c.renderHeight > 0));
    for (Ov& o : g_ov) {
        if (!o.name[0]) continue;
        if (!strcmp(o.name, "MotionBlurScale")) o.on = c.vrOutput && c.vrMode != 0 && c.disableMotionBlur;
        else if (!strcmp(o.name, "DynamicResolutionTargetFPS")) o.on = c.vrOutput && c.vrMode != 0 && c.disableDynamicResolution;
        else o.on = vrSize;
    }
    {   // dev overrides
        const size_t first = sizeof(g_ov) / sizeof(g_ov[0]) - 4;
        std::string spec = c.regOverride;
        int k = 0;
        for (size_t pos = 0; pos < spec.size() && k < 4;) {
            size_t end = spec.find(';', pos);
            if (end == std::string::npos) end = spec.size();
            const std::string item = spec.substr(pos, end - pos);
            const size_t eq = item.find('=');
            if (eq != std::string::npos && eq > 0 && eq < 47) {
                strncpy_s(g_devNames[k], item.substr(0, eq).c_str(), 47);
                g_ov[first + k].name = g_devNames[k];
                g_ov[first + k].value = (DWORD)atol(item.substr(eq + 1).c_str());
                g_ov[first + k].on = true;
                LOG("settings: dev override %s = %lu", g_devNames[k], g_ov[first + k].value);
                g_active = true;
                ++k;
            }
            pos = end + 1;
        }
    }
    o_RegGetValueA = (RegGetValueA_t)PatchImport("ADVAPI32.dll", "RegGetValueA", (void*)&Hk_RegGetValueA);
    o_RegQueryValueExA = (RegQueryValueExA_t)PatchImport("ADVAPI32.dll", "RegQueryValueExA", (void*)&Hk_RegQueryValueExA);
    o_RegSetValueExA = (RegSetValueExA_t)PatchImport("ADVAPI32.dll", "RegSetValueExA", (void*)&Hk_RegSetValueExA);
    g_active = g_active || vrSize;
    g_vrSize = vrSize;
    LOG("settings: registry hooks Get %d Query %d Set %d; overrides: windowed %d (VR render size), motion blur off %d",
        o_RegGetValueA != nullptr, o_RegQueryValueExA != nullptr, o_RegSetValueExA != nullptr, (int)vrSize,
        (int)g_ov[3].on);
}
bool WindowedForVr() { return g_vrSize; }
}  // namespace hfw_settings
