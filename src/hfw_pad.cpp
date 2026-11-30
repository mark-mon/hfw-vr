// HFW 0.23: VR motion controllers -> the game's gamepad (vrpad, sharedtools\vrpad).
// The game loads xinput1_4.dll itself and finds XInputGetState with GetProcAddress (GamepadXInput); vrkit_input hooks
// that export inline and calls Filter() on every game read: vrpad's mapped pad replaces the state of user 0, and with
// no physical pad user 0 is reported connected (XInputGetCapabilities too) while the controllers are live.
// Map file: <game>\hfwvr_controller_map.txt (written with the HFW default on first start; menu pages Controls,
// Controls (shift), Controller edit it live).
#include "hang_watch.h"
#include "hfw_pad.h"

#include <windows.h>
#include <xinput.h>
#include <cstdio>
#include <cstring>
#include <cstdint>

#include "config.h"
#include "log.h"
#include "vrkit_input.h"
#include "vrpad.h"
#include "patches.h"
#include "menu_options.h"

namespace hfw_pad {
namespace {

const char* kHfwMap = R"(# HFWVR controller map: VR motion controllers -> the gamepad Horizon Forbidden West sees (Xbox layout).
# Edit here or in the in-headset menu (pages Controls / Controls (shift) / Controller). Changes apply while the game runs.
#
#   [profile:][shift.]hand.input = OUTPUT        e.g.  right.a = A     left.grip = LB     touch:left.menu = START
#
# profile (optional): index touch vive wmr simple. If this file has rules for the controller in use, only those
#   are used; otherwise the rules without a prefix.
# shift.: only while an input mapped to SHIFT is held; that stick / pad / button then uses only its shift rules.
# Inputs (left. / right.):
#   thumbstick  thumbstick.x .y  thumbstick.up .down .left .right  thumbstick.click
#   trackpad    trackpad.x .y    trackpad.up .down .left .right (while touched)  trackpad.click  trackpad.touch
#   a (lower face button: Index A, Touch A / X)   b (upper: Index B, Touch B / Y)   menu
#   trigger   grip (Index: pull force, not finger touch)   thumbrest.touch
# Outputs: A B X Y LB RB LT RT L3 R3 START BACK DPAD_UP DPAD_DOWN DPAD_LEFT DPAD_RIGHT
#          LS RS (whole stick)  LS.x LS.y RS.x RS.y (one axis)  SHIFT  NONE  KEY_<name>
# Game (its default Xbox layout): A jump, B dodge, X shieldwing / swap target, Y use / interact / tag part,
#   LB weapon wheel, LT aim, RB light melee (aiming: weapon technique), RT heavy melee / pry (aiming: fire),
#   L3 sprint, R3 Focus, D-pad up heal / left-right tools / down use tool, START pause, BACK menu.
#   So with this file: right A / B = A jump / X shieldwing, left A / B = B dodge / Y use, right grip = light melee,
#   right trigger = heavy melee / fire, left grip = weapon wheel. Every row can be changed in the menu (Controls page).
# The mod's menu: hold both stick clicks (L3 + R3).

# ---- all controllers (Valve Index layout)
left.thumbstick        = LS
left.thumbstick.click  = L3
left.a                 = B
left.b                 = Y
left.trigger           = LT
left.grip              = LB
left.trackpad.click    = BACK
left.trackpad.touch    = SHIFT
right.thumbstick       = RS
right.thumbstick.click = R3
right.a                = A
right.b                = X
right.trackpad.click   = START
right.grip             = RB
right.trigger          = RT
shift.right.thumbstick.up    = DPAD_UP
shift.right.thumbstick.down  = DPAD_DOWN
shift.right.thumbstick.left  = DPAD_LEFT
shift.right.thumbstick.right = DPAD_RIGHT

# ---- Oculus / Meta Touch (no trackpads): menu = START, shift + menu = BACK, thumb rest touch = SHIFT
touch:left.thumbstick        = LS
touch:left.thumbstick.click  = L3
touch:left.a                 = B
touch:left.b                 = Y
touch:left.trigger           = LT
touch:left.grip              = LB
touch:left.menu              = START
touch:shift.left.menu        = BACK
touch:left.thumbrest.touch   = SHIFT
touch:right.thumbstick       = RS
touch:right.thumbstick.click = R3
touch:right.a                = A
touch:right.b                = X
touch:right.grip             = RB
touch:right.trigger          = RT
touch:shift.right.thumbstick.up    = DPAD_UP
touch:shift.right.thumbstick.down  = DPAD_DOWN
touch:shift.right.thumbstick.left  = DPAD_LEFT
touch:shift.right.thumbstick.right = DPAD_RIGHT

# ---- settings (0..1; "on" engages, below "off" releases)
# Index grips use the squeeze FORCE (just holding the controller is ~0; the finger-curl value is ~1 when held),
# with Mass Effect Andromeda's thresholds 0.60 / 0.35. Touch uses the squeeze value, Vive / WMR the click.
# Haptic click (as in Mass Effect Andromeda) when a grip or a trackpad click engages (haptic_strength / haptic_ms)
# and a lighter, shorter tick when it releases; haptic_grip / haptic_trackpad = 0 turns them off.
grip_on          = 0.60
grip_off         = 0.35
trackpad_on      = 0.45
trackpad_off     = 0.25
trigger_on       = 0.50
trigger_off      = 0.40
stick_dir_on     = 0.60
stick_dir_off    = 0.40
deadzone         = 0.00
haptic_grip      = 1
haptic_trackpad  = 1
haptic_strength  = 0.35
haptic_ms        = 20
)";

bool g_on = false;
volatile long g_faked = 0;

bool Live() {
    vrpad::PadOut p;
    return g_on && vrpad::CurrentPad(p);
}
bool Enabled() { return g_on; }

// HFW 0.32 (user): "Shift + <controller button>" toggles first / third person. Shift = the input mapped to SHIFT
// (Index: left trackpad touch; Touch: left thumb rest). The button is read from the controller itself (the shift layer
// may give it no output, e.g. the right stick click while the right stick has shift rules); whatever the game would
// get from it while the combo is held is removed until it is released.
bool PhysButton(const vrpad::PhysIn& in, int k) {
    switch (k) {
        case 1: return in.h[1].sclick;   // R3
        case 2: return in.h[0].sclick;   // L3
        case 3: return in.h[1].a;        // right A
        case 4: return in.h[1].b;        // right B
        case 5: return in.h[0].a;        // left A (X)
        case 6: return in.h[0].b;        // left B (Y)
        default: return false;
    }
}
void FirstPersonHotkey(XINPUT_STATE* st) {
    static bool s_latched = false;
    static WORD s_strip = 0, s_prevButtons = 0;
    const WORD buttons = st->Gamepad.wButtons;
    const int k = vr::g_config.firstPersonHotkey;
    bool down = false;
    if (k > 0) {
        vrpad::PhysIn in;
        vrpad::Profile prof;
        if (vrpad::CurrentInputs(in, prof)) down = PhysButton(in, k);
    }
    if (!s_latched && down && vrpad::ShiftHeld()) {
        s_latched = true;
        s_strip = buttons & ~s_prevButtons;   // what the press added for the game
        vr::g_config.firstPerson = vr::g_config.firstPerson ? 0 : 2;
        menu_options::SyncFirstPerson();
        LOG("pad: first-person hotkey -> %s", vr::g_config.firstPerson ? "first person" : "third person");
    }
    if (s_latched) {
        if (!down) { s_latched = false; s_strip = 0; }
        else st->Gamepad.wButtons &= ~s_strip;
    }
    s_prevButtons = buttons;
}

unsigned long FilterImpl(unsigned long user, _XINPUT_STATE* st, unsigned long r);
unsigned long Filter(unsigned long user, _XINPUT_STATE* st, unsigned long r) {
    hang_watch::RegisterThisThread("game XInput thread");
    hang_watch::Enter(0);
    r = FilterImpl(user, st, r);
    hang_watch::Leave(0);
    return r;
}
unsigned long FilterImpl(unsigned long user, _XINPUT_STATE* st, unsigned long r) {
    if (!g_on || !st) return r;
    // No physical pad: pad 0 is reported connected from the start (neutral until the controllers are live). The game
    // checks its four XInput slots once at start-up and afterwards only polls slots it found connected (test 041: with
    // the pad faked only once the controllers were live, the game never read XInput again).
    if (r != ERROR_SUCCESS && user == 0) {
        static DWORD s_packet = 0x100000;
        ZeroMemory(st, sizeof(XINPUT_STATE));
        reinterpret_cast<XINPUT_STATE*>(st)->dwPacketNumber = ++s_packet;
        r = ERROR_SUCCESS;
        InterlockedIncrement(&g_faked);
    }
    if (user != 0) return r;
    r = vrpad::xinput::Apply(user, st, r);
    if (r == ERROR_SUCCESS) FirstPersonHotkey(reinterpret_cast<XINPUT_STATE*>(st));
    return r;
}

// GamepadXInput::Poll (exe+0xCFC00 in 1.5.80): `cmp byte [xinputLoaded],0; je; cmp byte [noOtherPad],0; je skip`.
// The game stops polling XInput while it sees a pad through another API (Windows.Gaming.Input / GameInput / HID -
// test 042: 35 XInput reads at start-up, then none). The VR controllers only exist as XInput pad 0, so the second
// check is removed: XInput is always polled.
void PatchXInputGate() {
    int count = 0;
    uint8_t* fn = patches::FindCode("40 53 48 83 EC 40 80 3D ?? ?? ?? ?? 00 48 8B D9 0F 84 ?? ?? ?? ?? 80 3D ?? ?? ?? ?? 00 0F 84", &count);
    if (!fn || count != 1) { LOG("pad: XInput poll gate not found (%d matches) - the game may ignore the controllers while it sees another pad", count); return; }
    uint8_t* j = fn + 0x1D;
    DWORD old;
    if (j[0] == 0x0F && j[1] == 0x84 && VirtualProtect(j, 6, PAGE_EXECUTE_READWRITE, &old)) {
        memset(j, 0x90, 6);
        VirtualProtect(j, 6, old, &old);
        FlushInstructionCache(GetCurrentProcess(), j, 6);
        LOG("pad: XInput poll gate removed at exe+0x%llX (XInput pad 0 always read)", (unsigned long long)(j - reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr))));
    }
}

DWORD WINAPI TickThread(void*) {
    int n = 0;
    for (;;) {
        Sleep(100);
        vrpad::Tick();
        if (++n % 10 == 0) vrkit::input::InstallHooks();  // the game loads XInput after start-up
        if (n % 300 == 0) {
            long calls = 0, ok = 0;
            vrkit::input::GameCallCounts(&calls, &ok);
            LOG("pad: %s; game XInputGetState %ld (%ld connected), pad 0 faked connected %ld times", vrpad::StatusLine().c_str(), calls, ok, g_faked);
        }
    }
}

}  // namespace

void Install() {
    if (!vr::g_config.motionControllers) { LOG("pad: motion controllers off (MotionControllers = 0)"); return; }
    vrpad::Config c;
    c.mapPath = vr::g_gameDir + L"\\hfwvr_controller_map.txt";
    c.createIfMissing = true;
    c.defaultMap = kHfwMap;
    c.log = [](const char* s) { LOG("%s", s); };
    c.logInput = vr::g_config.verboseLog ? 1 : 0;
    c.simulate = vr::g_config.devPadSimulate;
    g_on = vrpad::Init(c);
    if (!g_on) { LOG("pad: vrpad not started (map file?)"); return; }
    PatchXInputGate();
    vrkit::input::SetGameFilter(&Filter);
    vrkit::input::SetVirtualPad(&Enabled);
    vrkit::input::InstallHooks();
    if (HANDLE t = CreateThread(nullptr, 0, TickThread, nullptr, 0, nullptr)) CloseHandle(t);
    LOG("pad: motion controllers -> game pad (vrpad), map %ls", c.mapPath.c_str());
}

const char* Status() {
    static char b[160];
    snprintf(b, sizeof(b), "%s", g_on ? (Live() ? "controllers live" : "controllers idle") : "off");
    return b;
}

}  // namespace hfw_pad
