#include "vrkit_input.h"
#include "vrkit_options.h"
#include <windows.h>
#include <xinput.h>
#include "MinHook.h"

namespace vrkit { namespace input {

namespace {
Settings g_set;
using GetStateFn = DWORD(WINAPI*)(DWORD, XINPUT_STATE*);
using CapsFn = DWORD(WINAPI*)(DWORD, DWORD, XINPUT_CAPABILITIES*);
struct Hooked { const wchar_t* dll; void* target; GetStateFn orig; GetStateFn origEx; void* targetEx; void* targetCaps = nullptr; CapsFn origCaps = nullptr; };
Hooked g_mods[3] = { { L"xinput1_4.dll" }, { L"xinput1_3.dll" }, { L"xinput9_1_0.dll" } };
GetStateFn g_read = nullptr;                // an original XInputGetState for our own polling
bool (*g_source)(XINPUT_STATE*) = nullptr;  // optional pad source (VR controllers)
bool (*g_virtualPad)() = nullptr;           // HFW: a virtual pad 0 is live (report it connected)
DWORD (*g_gameFilter)(DWORD, XINPUT_STATE*, DWORD) = nullptr;  // HFW: vrpad (motion controllers -> the game's pad)
volatile bool g_block = false, g_chordHeld = false;
DWORD g_fakePacket[4] = {};

volatile bool g_untilRelease = false;   // after closing: keep blocking until the pad is released
volatile unsigned short g_injButtons = 0;
volatile short g_injStick[4] = {0, 0, 0, 0};  // LX LY RX RY while injecting
volatile bool g_injSticks = false;
volatile DWORD g_injUntil = 0;
volatile BYTE g_injLT = 0, g_injRT = 0;   // HFW dev: analog triggers held until g_trigUntil
volatile DWORD g_trigUntil = 0;
DWORD g_injPacket = 0x40000000;
volatile short g_addRX = 0, g_addRY = 0;  // head aim: added to the right stick (persists until set back to 0)
volatile DWORD g_addUntil = 0;           // fake pad 0 kept connected this long after the last non-zero value
volatile long g_gameCalls = 0;   // XInputGetState calls by the game (diagnostics)
volatile long g_gameOk = 0;      // ... that found a pad connected
volatile DWORD g_lastPadActive = 0;
volatile DWORD g_lastLtHeld = 0;  // GetTickCount when the real pad's left trigger was last seen pressed (> 60)
DWORD Filter(DWORD r, DWORD user, XINPUT_STATE* st) {
    if (g_gameFilter) r = g_gameFilter(user, st, r);
    InterlockedIncrement(&g_gameCalls);
    static volatile DWORD s_lastRealPad = 0;
    if (r == ERROR_SUCCESS) { InterlockedIncrement(&g_gameOk); s_lastRealPad = GetTickCount(); }
    if (r == ERROR_SUCCESS && st) {  // the player's own pad use (before anything of ours is added)
        const XINPUT_GAMEPAD& g = st->Gamepad;
        if (g.bLeftTrigger > 60) g_lastLtHeld = GetTickCount();
        if (g.wButtons || g.bLeftTrigger > 30 || g.bRightTrigger > 30 || abs(g.sThumbLX) > 9000 || abs(g.sThumbLY) > 9000 ||
            abs(g.sThumbRX) > 9000 || abs(g.sThumbRY) > 9000)
            g_lastPadActive = GetTickCount();
    }
    // Injected presses go to every connected pad (the game may read a real pad in any slot). Only when no real pad
    // has been seen for 2 s is slot 0 faked as connected: a virtual pad appearing and vanishing next to a real one
    // looks like a controller connect / disconnect to the game.
    const bool noRealPad = !s_lastRealPad || GetTickCount() - s_lastRealPad > 2000;
    const bool trigOn = (g_injLT || g_injRT) && (int)(g_trigUntil - GetTickCount()) > 0;
    if (st && user < 4 && (g_injButtons || g_injSticks || trigOn) && !g_block && (r == ERROR_SUCCESS || (user == 0 && noRealPad))) {
        if ((int)(g_injUntil - GetTickCount()) > 0 || trigOn) {
            if (r != ERROR_SUCCESS) { ZeroMemory(st, sizeof(*st)); r = ERROR_SUCCESS; }
            if (trigOn) {
                if (g_injLT > st->Gamepad.bLeftTrigger) st->Gamepad.bLeftTrigger = g_injLT;
                if (g_injRT > st->Gamepad.bRightTrigger) st->Gamepad.bRightTrigger = g_injRT;
            }
            if ((int)(g_injUntil - GetTickCount()) > 0) st->Gamepad.wButtons |= g_injButtons;
            if (g_injSticks && (int)(g_injUntil - GetTickCount()) > 0) {
                st->Gamepad.sThumbLX = g_injStick[0];
                st->Gamepad.sThumbLY = g_injStick[1];
                st->Gamepad.sThumbRX = g_injStick[2];
                st->Gamepad.sThumbRY = g_injStick[3];
            }
            st->dwPacketNumber = st->dwPacketNumber + 0x10000 + (++g_injPacket);
            return r;
        }
    }
    if ((g_injButtons || g_injSticks) && (int)(g_injUntil - GetTickCount()) <= 0) g_injButtons = 0, g_injSticks = false;
    if (st && user < 4 && !g_block && (int)(g_addUntil - GetTickCount()) > 0 && (r == ERROR_SUCCESS || (user == 0 && noRealPad))) {
        if (r != ERROR_SUCCESS) { ZeroMemory(st, sizeof(*st)); r = ERROR_SUCCESS; }
        const int rx = st->Gamepad.sThumbRX + g_addRX, ry = st->Gamepad.sThumbRY + g_addRY;
        st->Gamepad.sThumbRX = (SHORT)(rx > 32767 ? 32767 : rx < -32768 ? -32768 : rx);
        st->Gamepad.sThumbRY = (SHORT)(ry > 32767 ? 32767 : ry < -32768 ? -32768 : ry);
        static DWORD s_pk = 0x20000000;
        st->dwPacketNumber = st->dwPacketNumber + 0x10000 + (++s_pk);
        return r;
    }
    if (r == ERROR_SUCCESS && st && g_untilRelease && !g_block) {
        const XINPUT_GAMEPAD& p = st->Gamepad;
        if (!p.wButtons && p.bLeftTrigger < 30 && p.bRightTrigger < 30) g_untilRelease = false;
    }
    // while all chord buttons are down together, the game doesn't see them (no stray L3 / R3 actions)
    if (r == ERROR_SUCCESS && st && g_set.chordButtons && (st->Gamepad.wButtons & g_set.chordButtons) == g_set.chordButtons)
        st->Gamepad.wButtons &= ~g_set.chordButtons;
    if (r == ERROR_SUCCESS && st && (g_block || g_chordHeld || g_untilRelease)) {
        DWORD pkt = ++g_fakePacket[user & 3];
        ZeroMemory(st, sizeof(*st));
        st->dwPacketNumber = pkt;
    }
    return r;
}
// One hook function per DLL (each needs its own trampoline).
template <int N> DWORD WINAPI HkGet(DWORD u, XINPUT_STATE* s) { return Filter(g_mods[N].orig(u, s), u, s); }
template <int N> DWORD WINAPI HkGetEx(DWORD u, XINPUT_STATE* s) { return Filter(g_mods[N].origEx(u, s), u, s); }
template <int N> DWORD WINAPI HkCaps(DWORD u, DWORD fl, XINPUT_CAPABILITIES* c) {
    DWORD r = g_mods[N].origCaps(u, fl, c);
    if (r != ERROR_SUCCESS && u == 0 && c && g_virtualPad && g_virtualPad()) {  // VR controllers as pad 0
        ZeroMemory(c, sizeof(*c));
        c->Type = XINPUT_DEVTYPE_GAMEPAD;
        c->SubType = XINPUT_DEVSUBTYPE_GAMEPAD;
        c->Gamepad.wButtons = 0xF3FF;
        c->Gamepad.bLeftTrigger = c->Gamepad.bRightTrigger = 255;
        c->Gamepad.sThumbLX = c->Gamepad.sThumbLY = c->Gamepad.sThumbRX = c->Gamepad.sThumbRY = (SHORT)0xFFC0;
        r = ERROR_SUCCESS;
    }
    return r;
}
void* const kHkCaps[3] = { (void*)HkCaps<0>, (void*)HkCaps<1>, (void*)HkCaps<2> };
void* const kHk[3] = { (void*)HkGet<0>, (void*)HkGet<1>, (void*)HkGet<2> };
void* const kHkEx[3] = { (void*)HkGetEx<0>, (void*)HkGetEx<1>, (void*)HkGetEx<2> };

// polling state
WORD g_prevButtons = 0; bool g_prevKeys[256] = {};
DWORD g_chordStart = 0; bool g_chordFired = false;
DWORD g_repeatAt[4] = {}; uint32_t g_repeatDir = 0;
} // namespace

void Configure(const Settings& s) { g_set = s; }
void SetPadSource(bool (*s)(_XINPUT_STATE*)) { g_source = s; }
void SetGameFilter(unsigned long (*f)(unsigned long, _XINPUT_STATE*, unsigned long)) { g_gameFilter = (DWORD(*)(DWORD, XINPUT_STATE*, DWORD))f; }
void SetVirtualPad(bool (*live)()) { g_virtualPad = live; }

#ifdef VRKIT_IAT_HOOKS
// Import-table variant (no MinHook): patch the main executable's imports of XInputGetState (and of ordinal 100,
// XInputGetStateEx) from any xinput DLL. Covers games that link XInput statically (e.g. FF XVI: xinput9_1_0).
namespace {
bool PatchImports() {
    auto* base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return false;
    bool any = false;
    for (auto* imp = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress); imp->Name; ++imp) {
        const char* dll = reinterpret_cast<const char*>(base + imp->Name);
        if (_strnicmp(dll, "xinput", 6) != 0) continue;
        int slot = !_stricmp(dll, "xinput1_4.dll") ? 0 : !_stricmp(dll, "xinput1_3.dll") ? 1 : 2;
        Hooked& h = g_mods[slot];
        auto* names = reinterpret_cast<IMAGE_THUNK_DATA*>(base + (imp->OriginalFirstThunk ? imp->OriginalFirstThunk : imp->FirstThunk));
        auto* addrs = reinterpret_cast<IMAGE_THUNK_DATA*>(base + imp->FirstThunk);
        for (; names->u1.AddressOfData; ++names, ++addrs) {
            bool getState = false, getStateEx = false;
            if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)) { getStateEx = IMAGE_ORDINAL(names->u1.Ordinal) == 100; getState = IMAGE_ORDINAL(names->u1.Ordinal) == 2; }  // XInputGetState is ordinal 2 (Crimson Desert imports it by ordinal)
            else getState = !strcmp(reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + names->u1.AddressOfData)->Name, "XInputGetState");
            if (!getState && !getStateEx) continue;
            void* cur = reinterpret_cast<void*>(addrs->u1.Function);
            void* mine = getState ? kHk[slot] : kHkEx[slot];
            if (cur == mine) { any = true; continue; }
            DWORD old;
            if (!VirtualProtect(&addrs->u1.Function, sizeof(void*), PAGE_READWRITE, &old)) continue;
            if (getState) { h.orig = (GetStateFn)cur; h.target = cur; } else { h.origEx = (GetStateFn)cur; h.targetEx = cur; }
            addrs->u1.Function = reinterpret_cast<ULONG_PTR>(mine);
            VirtualProtect(&addrs->u1.Function, sizeof(void*), old, &old);
            Log("vrkit: import of %s from %s redirected", getState ? "XInputGetState" : "XInputGetStateEx", dll);
            any = true;
        }
    }
    return any;
}
} // namespace

bool InstallInline();
bool InstallHooks() {
    static bool done = false;
    bool any = done || PatchImports();
    done = any;
    any = InstallInline() || any;  // HFW: the game loads xinput1_4 itself and resolves it with GetProcAddress
    for (auto& h : g_mods) if (h.orig && !g_read) g_read = h.orig;
    if (!g_read) {
        HMODULE m = LoadLibraryW(L"xinput1_4.dll");
        if (!m) m = LoadLibraryW(L"xinput9_1_0.dll");
        if (m) g_read = (GetStateFn)GetProcAddress(m, "XInputGetState");
    }
    return any;
}
#endif
// Inline hooks on the xinput DLLs' exports (games that load XInput with LoadLibrary / GetProcAddress).
#ifdef VRKIT_IAT_HOOKS
bool InstallInline() {
#else
bool InstallHooks() {
#endif
    bool any = false;
    for (int k = 0; k < 3; ++k) {
        Hooked& h = g_mods[k];
        HMODULE m = GetModuleHandleW(h.dll);
        if (!m) continue;
        if (!h.target) {
            void* p = (void*)GetProcAddress(m, "XInputGetState");
            if (p && MH_CreateHook(p, kHk[k], (void**)&h.orig) == MH_OK && MH_EnableHook(p) == MH_OK) { h.target = p; Log("vrkit: hooked XInputGetState in %ls", h.dll); }
            void* px = (void*)GetProcAddress(m, (LPCSTR)100);   // XInputGetStateEx (ordinal 100, includes the guide button)
            if (px && px != p && !h.targetEx && MH_CreateHook(px, kHkEx[k], (void**)&h.origEx) == MH_OK && MH_EnableHook(px) == MH_OK) h.targetEx = px;
        }
        if (!h.targetCaps) {
            void* pc = (void*)GetProcAddress(m, "XInputGetCapabilities");
            if (pc && MH_CreateHook(pc, kHkCaps[k], (void**)&h.origCaps) == MH_OK && MH_EnableHook(pc) == MH_OK) h.targetCaps = pc;
        }
        if (h.orig && (!g_read || (void*)g_read == h.target)) g_read = h.orig;  // own polling: never through our hook
        any = any || h.target;
    }
    if (!g_read) {   // the game hasn't loaded XInput (yet): read the pad ourselves
        HMODULE m = LoadLibraryW(L"xinput1_4.dll");
        if (!m) m = LoadLibraryW(L"xinput1_3.dll");
        if (m) g_read = (GetStateFn)GetProcAddress(m, "XInputGetState");
    }
    return any;
}

void GameCallCounts(long* calls, long* connected) { *calls = g_gameCalls; *connected = g_gameOk; }
void InjectTriggers(int lt, int rt, int holdMs) {   // HFW dev: hold analog LT / RT (0..255) for holdMs
    g_injLT = (BYTE)(lt < 0 ? 0 : lt > 255 ? 255 : lt); g_injRT = (BYTE)(rt < 0 ? 0 : rt > 255 ? 255 : rt);
    g_trigUntil = GetTickCount() + (DWORD)holdMs;
}
void Inject(unsigned short buttons, int holdMs) { g_injUntil = GetTickCount() + (DWORD)holdMs; g_injButtons = buttons; }
void InjectSticks(short lx, short ly, short rx, short ry, int holdMs) {
    g_injStick[0] = lx, g_injStick[1] = ly, g_injStick[2] = rx, g_injStick[3] = ry;
    g_injUntil = GetTickCount() + (DWORD)holdMs;
    g_injSticks = true;
}

unsigned long LastPadActivity() { return g_lastPadActive; }
volatile bool g_devLt = false;  // dev (hfwvr_aim.trigger "lt1" / "lt0"): LT held without a real pad
void DevLeftTrigger(bool held) { g_devLt = held; }
bool LeftTriggerHeld() { return g_devLt || (g_lastLtHeld && GetTickCount() - g_lastLtHeld < 250); }
void AddRightStick(short rx, short ry) {
    g_addRX = rx, g_addRY = ry;
    if (rx || ry) g_addUntil = GetTickCount() + 3000;
}

void SetBlocking(bool b) { if (g_block && !b) g_untilRelease = true; g_block = b; }

uint32_t Poll() {
    uint32_t out = 0;
    // --- gamepad (first connected)
    XINPUT_STATE st = {}; bool pad = false;
    if (g_source) pad = g_source(&st);
    if (g_read && !pad) for (DWORD u = 0; u < 4 && !pad; ++u) { ZeroMemory(&st, sizeof(st)); pad = g_read(u, &st) == ERROR_SUCCESS; }
    WORD b = pad ? st.Gamepad.wButtons : 0;
    float lt = pad ? st.Gamepad.bLeftTrigger / 255.f : 0.f, rt = pad ? st.Gamepad.bRightTrigger / 255.f : 0.f;
    // stick as d-pad
    if (pad) {
        const SHORT dz = 16000;
        if (st.Gamepad.sThumbLY > dz) b |= XINPUT_GAMEPAD_DPAD_UP;
        if (st.Gamepad.sThumbLY < -dz) b |= XINPUT_GAMEPAD_DPAD_DOWN;
        if (st.Gamepad.sThumbLX > dz) b |= XINPUT_GAMEPAD_DPAD_RIGHT;
        if (st.Gamepad.sThumbLX < -dz) b |= XINPUT_GAMEPAD_DPAD_LEFT;
    }
    WORD pressed = b & ~g_prevButtons;
    g_prevButtons = b;
    // --- open / close chord (default L3 + R3)
    DWORD now = GetTickCount();
    bool chord = pad && (g_set.chordButtons || g_set.chordTriggers);
    if (g_set.chordButtons) chord = chord && (st.Gamepad.wButtons & g_set.chordButtons) == g_set.chordButtons;
    if (g_set.chordTriggers) chord = chord && lt > g_set.triggerThreshold && rt > g_set.triggerThreshold;
    if (chord) {
        if (!g_chordStart) g_chordStart = now;
        if (!g_chordFired && now - g_chordStart >= (DWORD)g_set.chordHoldMs) { g_chordFired = true; out |= Toggle; }
        g_chordHeld = g_chordFired;   // after it fired, keep the game from seeing the triggers until released
    } else { g_chordStart = 0; g_chordFired = false; g_chordHeld = false; }
    // --- keyboard (every key is queried each frame so its edge state stays right). Esc is not used: the
    // game would see it too (keyboard input is not blocked) and most games open their own menu on it.
    auto key = [&](int vk) { bool d = (GetAsyncKeyState(vk) & 0x8000) != 0; bool p = d && !g_prevKeys[vk]; g_prevKeys[vk] = d; return p; };
    auto held = [&](int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; };
    bool kTog = g_set.keyboardToggleVk ? key(g_set.keyboardToggleVk) : false;
    bool kRet = key(VK_RETURN), kBack = key(VK_BACK), kPgUp = key(VK_PRIOR), kPgDn = key(VK_NEXT), kDel = key(VK_DELETE);
    if (kTog) out |= Toggle;
    if ((pressed & XINPUT_GAMEPAD_A) || kRet) out |= Accept;
    if ((pressed & XINPUT_GAMEPAD_B) || kBack) out |= Back;
    if ((pressed & XINPUT_GAMEPAD_LEFT_SHOULDER) || kPgUp) out |= PagePrev;
    if ((pressed & XINPUT_GAMEPAD_RIGHT_SHOULDER) || kPgDn) out |= PageNext;
    if ((pressed & XINPUT_GAMEPAD_Y) || kDel) out |= Reset;
    // directions with auto-repeat (first repeat after 400 ms, then every 90 ms)
    uint32_t dirs = 0;
    if (b & XINPUT_GAMEPAD_DPAD_UP || held(VK_UP)) dirs |= Up;
    if (b & XINPUT_GAMEPAD_DPAD_DOWN || held(VK_DOWN)) dirs |= Down;
    if (b & XINPUT_GAMEPAD_DPAD_LEFT || held(VK_LEFT)) dirs |= Left;
    if (b & XINPUT_GAMEPAD_DPAD_RIGHT || held(VK_RIGHT)) dirs |= Right;
    const uint32_t bits[4] = { Up, Down, Left, Right };
    for (int k = 0; k < 4; ++k) {
        if (!(dirs & bits[k])) { g_repeatAt[k] = 0; continue; }
        if (!g_repeatAt[k]) { out |= bits[k]; g_repeatAt[k] = now + 400; }
        else if ((int)(now - g_repeatAt[k]) >= 0) { out |= bits[k]; g_repeatAt[k] = now + 90; }
    }
    return out;
}

} } // namespace vrkit::input
