// vrpad - core state, map file, XInput output, menu pad, press-to-assign.
#include "vrpad.h"
#include "vrpad_internal.h"

#include <windows.h>
#include <xinput.h>

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <mutex>

#include "MinHook.h"

namespace vrpad {
namespace {

Config g_cfg;
bool g_enabled = false;

std::mutex g_mu;  // mapper, pad, inputs, listen state
Mapper g_map;
bool g_mapOk = false;
PadOut g_pad;
PhysIn g_in;
Profile g_prof = Profile::Unknown;
bool g_valid = false;
ULONGLONG g_tick = 0;
uint32_t g_changes = 0;
std::string g_live, g_lastLogged;

FILETIME g_fileTime{}, g_ownWrite{};
bool g_dirty = false;
ULONGLONG g_dirtyAt = 0;

// press-to-assign
struct Listen {
    bool on = false, released = false, done = false, timedOut = false;
    OutputInfo out{};
    ULONGLONG deadline = 0;
    std::string token;
} g_listen;

std::atomic<bool> g_blocked{false}, g_untilRelease{false};
std::atomic<uint64_t> s_keys{0};

// ---- keyboard outputs (KEY_...): SendInput scan codes, only while this process's window is in front
std::mutex g_keyMu;
PadOut g_keysSent;  // only .keys used
bool OurWindowInFront() {
    DWORD pid = 0;
    HWND w = GetForegroundWindow();
    return w && GetWindowThreadProcessId(w, &pid) && pid == GetCurrentProcessId();
}
void SendKey(int vk, bool down) {
    INPUT in{};
    in.type = INPUT_KEYBOARD;
    const UINT sc = MapVirtualKeyW((UINT)vk, MAPVK_VK_TO_VSC_EX);
    if (sc & 0xFF) {
        in.ki.wScan = (WORD)(sc & 0xFF);
        in.ki.dwFlags = KEYEVENTF_SCANCODE | ((sc & 0xFF00) ? KEYEVENTF_EXTENDEDKEY : 0);
    } else {
        in.ki.wVk = (WORD)vk;  // no scan code for it: send the virtual key
    }
    if (!down) in.ki.dwFlags |= KEYEVENTF_KEYUP;
    SendInput(1, &in, sizeof(in));
    if (down) ++s_keys;
}
// Make the held keys match `want` (an empty PadOut releases everything we hold).
bool IsModifier(int vk) { return (vk >= 0x10 && vk <= 0x12) || (vk >= 0xA0 && vk <= 0xA5) || vk == 0x5B || vk == 0x5C; }
void SyncKeys(const PadOut& want) {
    std::lock_guard<std::mutex> l(g_keyMu);
    // releases: other keys first, then Ctrl / Shift / Alt; presses: Ctrl / Shift / Alt first (KEY_LCTRL, KEY_S = Ctrl+S)
    for (int pass = 0; pass < 4; ++pass)
        for (int vk = 1; vk < 256; ++vk) {
            const bool w = want.Key(vk), h = g_keysSent.Key(vk);
            if (w == h) continue;
            const bool release = h, mod = IsModifier(vk);
            const int myPass = release ? (mod ? 1 : 0) : (mod ? 2 : 3);
            if (pass != myPass) continue;
            SendKey(vk, w);
            g_keysSent.keys[vk >> 6] ^= 1ull << (vk & 63);
        }
}
bool HoldingKeys() {
    std::lock_guard<std::mutex> l(g_keyMu);
    return g_keysSent.AnyKey();
}
std::atomic<uint64_t> s_published{0}, s_invalid{0}, s_iat{0}, s_inline{0}, s_overridden{0}, s_notConnected{0}, s_blocked{0}, s_host{0};

void LogV(const char* fmt, va_list ap) {
    char buf[1024];
    vsnprintf(buf, sizeof(buf), fmt, ap);
    if (g_cfg.log) g_cfg.log(buf);
    else { OutputDebugStringA(buf); OutputDebugStringA("\n"); }
}

bool ReadText(const std::wstring& p, std::string& out, FILETIME* t) {
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    if (!GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &fa)) return false;
    HANDLE f = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    out.resize((size_t)std::min<DWORD>(fa.nFileSizeLow, 1u << 20));
    DWORD r = 0;
    ReadFile(f, out.data(), (DWORD)out.size(), &r, nullptr);
    out.resize(r);
    CloseHandle(f);
    if (t) *t = fa.ftLastWriteTime;
    return true;
}

bool WriteText(const std::wstring& p, const std::string& text) {
    std::string crlf;
    crlf.reserve(text.size() + 128);
    for (char c : text) {
        if (c == '\n') crlf += '\r';
        crlf += c;
    }
    const std::wstring tmp = p + L".tmp";
    HANDLE f = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD w = 0;
    const bool ok = WriteFile(f, crlf.data(), (DWORD)crlf.size(), &w, nullptr) && w == crlf.size();
    CloseHandle(f);
    if (!ok || !MoveFileExW(tmp.c_str(), p.c_str(), MOVEFILE_REPLACE_EXISTING)) { DeleteFileW(tmp.c_str()); return false; }
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    if (GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &fa)) g_fileTime = g_ownWrite = fa.ftLastWriteTime;
    return true;
}

// Loads (or reloads) the map file. Caller holds g_mu.
void LoadLocked(bool first) {
    std::string text;
    FILETIME t{};
    if (!ReadText(g_cfg.mapPath, text, &t)) {
        if (!first && g_mapOk) Log("vrpad: map file is gone: the game gets its own pad");
        g_mapOk = false;
        return;
    }
    g_fileTime = t;
    Mapper m;
    std::vector<std::string> msgs;
    const bool ok = m.Load(text, msgs);
    for (size_t i = 0; i < msgs.size() && i < 20; ++i) Log("vrpad: map %s", msgs[i].c_str());
    if (!ok) {
        Log("vrpad: map file has no usable lines%s", g_mapOk ? "; keeping the previous map" : "");
        return;
    }
    m.SetProfile(g_prof);
    g_map = std::move(m);
    g_mapOk = true;
    const Settings& s = g_map.settings();
    Log("vrpad: map %s: %zu rules (%zu for %s), %zu problem line(s); grip %.2f/%.2f pad %.2f/%.2f, haptics %d/%d %.2f %d ms",
        first ? "loaded" : "reloaded", g_map.RuleCount(), g_map.ActiveRuleCount(), ProfileName(g_map.ruleSet()), msgs.size(), s.gripOn,
        s.gripOff, s.padOn, s.padOff, s.hapticGrip, s.hapticPad, s.hapticStrength, s.hapticMs);
}

void MarkDirtyLocked() {
    g_dirty = true;
    g_dirtyAt = GetTickCount64();
}

// ------------------------------------------------------------------------------------------- XInput output
using PFN_XIGS = DWORD(WINAPI*)(DWORD, XINPUT_STATE*);
PFN_XIGS g_iatNext[2] = {};
PFN_XIGS g_inlineNext[2] = {};
bool g_wantHooks = false, g_iatTried = false, g_inlineDone = false;
ULONGLONG g_iatTime = 0;
thread_local int t_depth = 0;

bool ChordDown(const PhysIn& in) {  // the menu's open chord (both stick clicks, or pad clicks without sticks)
    const bool l = in.h[0].sclick || in.h[0].padClick >= 0.5f, r = in.h[1].sclick || in.h[1].padClick >= 0.5f;
    return l && r;
}

DWORD ApplyImpl(DWORD idx, XINPUT_STATE* st, DWORD r, bool* applied = nullptr) {
    if (applied) *applied = false;
    if (!st || t_depth > 1) return r;
    std::lock_guard<std::mutex> l(g_mu);
    if (!g_valid || !g_mapOk || GetTickCount64() - g_tick > 250) return r;
    if (r != ERROR_SUCCESS) { ++s_notConnected; return r; }
    (void)idx;
    PadOut p = g_pad;
    bool neutral = g_blocked.load() || ChordDown(g_in);
    if (!neutral && g_untilRelease.load()) {
        if (p == PadOut{}) g_untilRelease = false;
        else neutral = true;
    }
    if (neutral) { p = PadOut{}; ++s_blocked; }
    const WORD guide = neutral ? 0 : (WORD)(st->Gamepad.wButtons & 0x0400);  // keep a guide bit (XInputGetStateEx) if any
    st->Gamepad.wButtons = (WORD)(p.buttons | guide);
    st->Gamepad.bLeftTrigger = p.lt;
    st->Gamepad.bRightTrigger = p.rt;
    st->Gamepad.sThumbLX = p.lx;
    st->Gamepad.sThumbLY = p.ly;
    st->Gamepad.sThumbRX = p.rx;
    st->Gamepad.sThumbRY = p.ry;
    st->dwPacketNumber += g_changes;
    ++s_overridden;
    if (applied) *applied = true;
    return r;
}
DWORD WINAPI Hk_IatGS(DWORD i, XINPUT_STATE* s) { ++s_iat; ++t_depth; DWORD r = g_iatNext[0](i, s); r = ApplyImpl(i, s, r); --t_depth; return r; }
DWORD WINAPI Hk_IatGSEx(DWORD i, XINPUT_STATE* s) { ++s_iat; ++t_depth; DWORD r = g_iatNext[1](i, s); r = ApplyImpl(i, s, r); --t_depth; return r; }
DWORD WINAPI Hk_InlGS(DWORD i, XINPUT_STATE* s) { ++s_inline; ++t_depth; DWORD r = g_inlineNext[0](i, s); r = ApplyImpl(i, s, r); --t_depth; return r; }
DWORD WINAPI Hk_InlGSEx(DWORD i, XINPUT_STATE* s) { ++s_inline; ++t_depth; DWORD r = g_inlineNext[1](i, s); r = ApplyImpl(i, s, r); --t_depth; return r; }

int PatchIat(bool first) {
    HMODULE exe = GetModuleHandleW(nullptr);
    auto* nt = (IMAGE_NT_HEADERS*)((BYTE*)exe + ((IMAGE_DOS_HEADER*)exe)->e_lfanew);
    const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return 0;
    int patched = 0;
    for (auto* d = (IMAGE_IMPORT_DESCRIPTOR*)((BYTE*)exe + dir.VirtualAddress); d->Name; ++d) {
        const char* dll = (const char*)exe + d->Name;
        if (_strnicmp(dll, "xinput", 6) != 0) continue;
        auto* thunk = (IMAGE_THUNK_DATA*)((BYTE*)exe + d->FirstThunk);
        auto* orig = (IMAGE_THUNK_DATA*)((BYTE*)exe + (d->OriginalFirstThunk ? d->OriginalFirstThunk : d->FirstThunk));
        for (; orig->u1.AddressOfData; ++orig, ++thunk) {
            int which = -1;
            if (IMAGE_SNAP_BY_ORDINAL(orig->u1.Ordinal)) {
                const WORD o = (WORD)IMAGE_ORDINAL(orig->u1.Ordinal);
                which = o == 2 ? 0 : o == 100 ? 1 : -1;
            } else if (!strcmp((const char*)((IMAGE_IMPORT_BY_NAME*)((BYTE*)exe + orig->u1.AddressOfData))->Name, "XInputGetState")) {
                which = 0;
            }
            if (which < 0) continue;
            void** slot = (void**)&thunk->u1.Function;
            void* mine = which ? (void*)Hk_IatGSEx : (void*)Hk_IatGS;
            if (*slot == mine) continue;
            if (!first) Log("vrpad: the game's XInput import was changed by someone (%p); taking it back", *slot);
            DWORD old;
            if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old)) continue;
            g_iatNext[which] = (PFN_XIGS)*slot;
            *slot = mine;
            VirtualProtect(slot, sizeof(void*), old, &old);
            ++patched;
            if (first) Log("vrpad: game import %s!%s -> vrpad", dll, which ? "#100 (XInputGetStateEx)" : "XInputGetState");
        }
    }
    return patched;
}

void InlineFallback() {
    g_inlineDone = true;
    for (const wchar_t* n : {L"xinput1_4.dll", L"xinput1_3.dll", L"xinput9_1_0.dll"}) {
        HMODULE m = GetModuleHandleW(n);
        if (!m) continue;
        void* gs = (void*)GetProcAddress(m, "XInputGetState");
        void* ex = (void*)GetProcAddress(m, (LPCSTR)100);
        if (gs && MH_CreateHook(gs, (void*)Hk_InlGS, (void**)&g_inlineNext[0]) == MH_OK && MH_EnableHook(gs) == MH_OK)
            Log("vrpad: %ls!XInputGetState hooked directly (no calls came through the game's import table)", n);
        if (ex && ex != gs && MH_CreateHook(ex, (void*)Hk_InlGSEx, (void**)&g_inlineNext[1]) == MH_OK && MH_EnableHook(ex) == MH_OK)
            Log("vrpad: %ls!#100 hooked directly", n);
        return;
    }
}

void XInputUpkeep() {
    if (!g_wantHooks) return;
    bool valid;
    {
        std::lock_guard<std::mutex> l(g_mu);
        valid = g_valid;
    }
    const ULONGLONG now = GetTickCount64();
    if (valid && !g_iatTried) {
        g_iatTried = true;
        g_iatTime = now;
        if (!PatchIat(true)) Log("vrpad: the game imports no XInputGetState; using the direct hook");
    } else if (g_iatTried) {
        PatchIat(false);
    }
    if (g_iatTried && !g_inlineDone && now - g_iatTime > 10000 && s_iat == 0) InlineFallback();
}

// Press-to-assign, on every published frame. Caller holds g_mu.
void ListenStepLocked(const PhysIn& in) {
    if (!g_listen.on || g_listen.done) return;
    if (GetTickCount64() > g_listen.deadline) { g_listen.done = g_listen.timedOut = true; return; }
    const auto cands = InputsFor(g_listen.out);
    const bool vec = g_listen.out.kind == O_LS || g_listen.out.kind == O_RS || g_listen.out.kind == O_LSX || g_listen.out.kind == O_LSY ||
                     g_listen.out.kind == O_RSX || g_listen.out.kind == O_RSY;
    const Settings& st = g_map.settings();
    bool anyActive = false;
    std::string first;
    float best = 0;
    for (size_t i = 1; i < cands.size(); ++i) {
        uint8_t h;
        Ctl c;
        if (!ParseInputToken(cands[i], h, c)) continue;
        bool active;
        if (vec) {
            const float m = InputMagnitude(in, h, c);
            active = m >= (g_listen.released ? 0.7f : 0.3f);
            if (active && m > best) { best = m; first = cands[i]; }
        } else {
            active = InputPressed(in, h, c, st);
            if (active && first.empty()) first = cands[i];
        }
        anyActive |= active;
    }
    if (!g_listen.released) {
        if (!anyActive) g_listen.released = true;  // wait until the A press that started listening is let go
        return;
    }
    if (!first.empty()) {
        g_listen.token = first;
        g_listen.done = true;
    }
}

}  // namespace

void Log(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    LogV(fmt, ap);
    va_end(ap);
}

bool Init(const Config& cfg) {
    g_cfg = cfg;
    if (GetFileAttributesW(cfg.mapPath.c_str()) == INVALID_FILE_ATTRIBUTES) {
        if (!cfg.createIfMissing) {
            Log("vrpad: no map file (%ls): controller remap off", cfg.mapPath.c_str());
            return g_enabled = false;
        }
        if (!WriteText(cfg.mapPath, cfg.defaultMap ? cfg.defaultMap : kDefaultMapFile)) {
            Log("vrpad: cannot write the default map file %ls", cfg.mapPath.c_str());
            return g_enabled = false;
        }
        Log("vrpad: wrote the default map file %ls", cfg.mapPath.c_str());
    }
    {
        std::lock_guard<std::mutex> l(g_mu);
        LoadLocked(true);
    }
    if (cfg.simulate) Log("vrpad: TEST AID simulate=1: scripted inputs whenever no controller is bound");
    return g_enabled = true;
}

bool Enabled() { return g_enabled; }

void Tick() {
    if (!g_enabled) return;
    static ULONGLONG last = 0;
    const ULONGLONG now = GetTickCount64();
    if (now - last < 100) return;
    last = now;
    {
        std::lock_guard<std::mutex> l(g_mu);
        if (g_dirty && now - g_dirtyAt >= 400) {
            g_dirty = false;
            if (WriteText(g_cfg.mapPath, g_map.Serialize())) Log("vrpad: map saved (%zu rules)", g_map.RuleCount());
            else Log("vrpad: could not save the map file");
        }
        static ULONGLONG lastFile = 0;
        if (now - lastFile >= 1000) {
            lastFile = now;
            WIN32_FILE_ATTRIBUTE_DATA fa{};
            const bool exists = GetFileAttributesExW(g_cfg.mapPath.c_str(), GetFileExInfoStandard, &fa) != 0;
            if (!g_dirty && (!exists || (CompareFileTime(&fa.ftLastWriteTime, &g_fileTime) != 0 && CompareFileTime(&fa.ftLastWriteTime, &g_ownWrite) != 0)))
                LoadLocked(false);
        }
    }
    XInputUpkeep();
    // controllers stopped updating (session paused / ended, game hung on the VR side): let go of held keys
    if (HoldingKeys()) {
        bool stale;
        {
            std::lock_guard<std::mutex> l(g_mu);
            stale = !g_valid || now - g_tick > 250;
        }
        if (stale || !OurWindowInFront()) SyncKeys(PadOut{});
    }
}

std::string StatusLine() {
    char b[512];
    std::lock_guard<std::mutex> l(g_mu);
    snprintf(b, sizeof(b),
             "vrpad: map %s, controller %s (rules: %s), frames %llu (no input %llu), game XInput calls via import %llu / direct %llu / host hook %llu, "
             "overridden %llu (neutral %llu), not connected %llu, key presses %llu",
             g_mapOk ? "ok" : "MISSING", ProfileName(g_prof), ProfileName(g_map.ruleSet()), (unsigned long long)s_published.load(),
             (unsigned long long)s_invalid.load(), (unsigned long long)s_iat.load(), (unsigned long long)s_inline.load(), (unsigned long long)s_host.load(),
             (unsigned long long)s_overridden.load(), (unsigned long long)s_blocked.load(), (unsigned long long)s_notConnected.load(),
             (unsigned long long)s_keys.load());
    return b;
}

bool CurrentPad(PadOut& out) {
    std::lock_guard<std::mutex> l(g_mu);
    out = g_pad;
    return g_valid && GetTickCount64() - g_tick <= 250;
}
bool CurrentInputs(PhysIn& in, Profile& p) {
    std::lock_guard<std::mutex> l(g_mu);
    in = g_in;
    p = g_prof;
    return g_valid && GetTickCount64() - g_tick <= 250;
}

bool MenuPad(_XINPUT_STATE* st) {
    PhysIn in;
    Profile p;
    if (!st || !CurrentInputs(in, p)) return false;
    memset(st, 0, sizeof(*st));
    const HandIn &L = in.h[0], &R = in.h[1];
    auto ax = [](float v) { return (SHORT)std::clamp((int)(v * 32767.f), -32767, 32767); };
    XINPUT_GAMEPAD& g = st->Gamepad;
    const bool lStick = L.sx != 0 || L.sy != 0;
    g.sThumbLX = ax(lStick ? L.sx : (L.padTouch ? L.px : 0.f));
    g.sThumbLY = ax(lStick ? L.sy : (L.padTouch ? L.py : 0.f));
    g.sThumbRX = ax(R.sx);
    g.sThumbRY = ax(R.sy);
    // HFW 0.30 (user: in the menu the Index grips needed a much harder squeeze than in the game): the menu uses the
    // same press / release thresholds (with hysteresis) as the game mapping (Controller page), not fixed 0.5 / 0.6.
    Settings cs;
    { std::lock_guard<std::mutex> l(g_mu); cs = g_map.settings(); }
    static bool s_grip[2] = {}, s_pad[2] = {}, s_trig = false;
    auto hyst = [](bool& st, float v, float on, float off) { st = st ? v > off : v >= on; return st; };
    const bool lGrip = hyst(s_grip[0], L.grip, cs.gripOn, cs.gripOff), rGrip = hyst(s_grip[1], R.grip, cs.gripOn, cs.gripOff);
    const bool lPad = hyst(s_pad[0], L.padClick, cs.padOn, cs.padOff), rPad = hyst(s_pad[1], R.padClick, cs.padOn, cs.padOff);
    const bool rTrig = hyst(s_trig, R.trigger, cs.trigOn, cs.trigOff);
    if (R.a || rTrig) g.wButtons |= XINPUT_GAMEPAD_A;
    if (R.b) g.wButtons |= XINPUT_GAMEPAD_B;
    if (L.a) g.wButtons |= XINPUT_GAMEPAD_X;
    if (L.b) g.wButtons |= XINPUT_GAMEPAD_Y;
    if (lGrip) g.wButtons |= XINPUT_GAMEPAD_LEFT_SHOULDER;
    if (rGrip) g.wButtons |= XINPUT_GAMEPAD_RIGHT_SHOULDER;
    if (L.sclick || lPad) g.wButtons |= XINPUT_GAMEPAD_LEFT_THUMB;
    if (R.sclick || rPad) g.wButtons |= XINPUT_GAMEPAD_RIGHT_THUMB;
    if (L.menu || R.menu) g.wButtons |= XINPUT_GAMEPAD_START;
    g.bLeftTrigger = (BYTE)(std::clamp(L.trigger, 0.f, 1.f) * 255);
    g.bRightTrigger = (BYTE)(std::clamp(R.trigger, 0.f, 1.f) * 255);
    static DWORD pkt = 0;
    st->dwPacketNumber = ++pkt;
    return true;
}

Profile ActiveProfile() {
    std::lock_guard<std::mutex> l(g_mu);
    return g_prof;
}
bool ShiftHeld() {
    std::lock_guard<std::mutex> l(g_mu);
    return g_map.shiftActive();
}
std::string GetBinding(const OutputInfo& o, bool shift) {
    std::lock_guard<std::mutex> l(g_mu);
    return g_map.Binding(o, shift);
}
void SetBinding(const OutputInfo& o, bool shift, const std::string& token) {
    std::lock_guard<std::mutex> l(g_mu);
    if (g_map.Binding(o, shift) == token) return;
    g_map.SetBinding(o, shift, token);
    g_mapOk = true;
    MarkDirtyLocked();
    Log("vrpad: menu: %s%s = %s (%s rules)", shift ? "shift " : "", o.name, token.c_str(), ProfileName(g_map.ruleSet()));
}
Settings GetSettings() {
    std::lock_guard<std::mutex> l(g_mu);
    return g_map.settings();
}
void SetSettings(const Settings& s) {
    std::lock_guard<std::mutex> l(g_mu);
    g_map.settings() = s;
    MarkDirtyLocked();
}
void ResetToDefault() {
    std::lock_guard<std::mutex> l(g_mu);
    Mapper m;
    std::vector<std::string> msgs;
    m.Load(g_cfg.defaultMap ? g_cfg.defaultMap : kDefaultMapFile, msgs);
    m.SetProfile(g_prof);
    g_map = std::move(m);
    g_mapOk = true;
    MarkDirtyLocked();
    Log("vrpad: menu: map reset to the default");
}
void ReloadFile() {
    std::lock_guard<std::mutex> l(g_mu);
    g_dirty = false;
    LoadLocked(false);
}
std::string ActiveSetName() {
    std::lock_guard<std::mutex> l(g_mu);
    return ProfileName(g_map.ruleSet());
}
std::string LiveText() {
    std::lock_guard<std::mutex> l(g_mu);
    if (!g_valid || GetTickCount64() - g_tick > 250) return "(no controller input)";
    return g_live;
}

void StartListen(const OutputInfo& o, int timeoutMs) {
    std::lock_guard<std::mutex> l(g_mu);
    g_listen = {};
    g_listen.on = true;
    g_listen.out = o;
    g_listen.deadline = GetTickCount64() + (ULONGLONG)timeoutMs;
}
bool Listening() {
    std::lock_guard<std::mutex> l(g_mu);
    return g_listen.on && !g_listen.done;
}
int PollListen(std::string& token) {
    std::lock_guard<std::mutex> l(g_mu);
    if (!g_listen.on) return -1;
    if (!g_listen.done) {
        if (GetTickCount64() > g_listen.deadline) { g_listen.on = false; return -1; }
        return 0;
    }
    g_listen.on = false;
    if (g_listen.timedOut) return -1;
    token = g_listen.token;
    return 1;
}
void CancelListen() {
    std::lock_guard<std::mutex> l(g_mu);
    g_listen = {};
}

namespace xinput {
void InstallGameHooks() { g_wantHooks = true; }
unsigned long Apply(unsigned long idx, _XINPUT_STATE* st, unsigned long r) { return ApplyImpl(idx, st, r); }
bool Override(_XINPUT_STATE* st) {
    ++s_host;
    bool applied = false;
    ApplyImpl(0, st, ERROR_SUCCESS, &applied);
    return applied;
}
void SetBlocked(bool b) {
    if (g_blocked.exchange(b) && !b) g_untilRelease = true;
}
}  // namespace xinput

namespace internal {
void Publish(const PhysIn& in, Profile profile, Events& ev, Settings& st) {
    std::string desc;
    PadOut keysWant;
    {
        std::lock_guard<std::mutex> l(g_mu);
        if (profile != g_prof) {
            g_prof = profile;
            g_map.SetProfile(profile);
            Log("vrpad: controller profile %s -> rules: %s (%zu)", ProfileName(profile), ProfileName(g_map.ruleSet()), g_map.ActiveRuleCount());
        }
        PadOut out;
        g_map.Update(in, out, ev);
        st = g_map.settings();
        if (out != g_pad) ++g_changes;
        // after the menu closed: the game gets the pad again once everything was let go (checked every frame,
        // not only when the game polls)
        if (g_untilRelease.load() && !g_blocked.load() && out == PadOut{} && !ChordDown(in)) g_untilRelease = false;
        g_pad = out;
        g_in = in;
        g_valid = true;
        g_tick = GetTickCount64();
        g_live = g_map.Describe(in, out);
        ListenStepLocked(in);
        keysWant = out;
        if (g_blocked.load() || g_untilRelease.load() || ChordDown(in) || g_listen.on) keysWant = PadOut{};
        if (g_cfg.logInput >= 1 && g_live != g_lastLogged) desc = g_live;
        g_lastLogged = g_live;
    }
    ++s_published;
    if (keysWant.AnyKey() && !OurWindowInFront()) keysWant = PadOut{};
    if (keysWant.AnyKey() || HoldingKeys()) SyncKeys(keysWant);
    if (!desc.empty()) {
        static ULONGLONG win = 0;
        static int n = 0;
        const ULONGLONG now = GetTickCount64();
        if (now - win >= 1000) { win = now; n = 0; }
        if (++n <= 20) Log("vrpad: %s", desc.c_str());
    }
}
void Invalidate() {
    ++s_invalid;
    {
        std::lock_guard<std::mutex> l(g_mu);
        g_valid = false;
    }
    if (HoldingKeys()) SyncKeys(PadOut{});
}
bool Simulate() { return g_cfg.simulate; }
int LogInputLevel() { return g_cfg.logInput; }
void SimulatedInput(PhysIn& in) {
    static ULONGLONG t0 = GetTickCount64();
    const int step = (int)(((GetTickCount64() - t0) / 400) % 10);
    in = {};
    switch (step) {
        case 1: in.h[1].a = true; break;
        case 2: in.h[0].a = true; break;
        case 3: in.h[1].trigger = 1.f; break;
        case 4: in.h[0].grip = 0.8f; break;
        case 5: in.h[1].padClick = 0.9f; break;
        case 6: in.h[1].sy = 0.9f; break;
        case 7: in.h[0].padTouch = true; in.h[1].sy = 0.9f; break;
        case 8: in.h[1].sx = 0.8f; break;
        default: break;
    }
}
}  // namespace internal

}  // namespace vrpad
