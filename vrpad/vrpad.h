// vrpad - VR motion controllers -> one XInput gamepad for the game, from a text file / the vrkit menu.
//
//   controllers --OpenXR--> vrpad_xr (our action set) --> Mapper (vrpad_map) --> pad --> the game's XInputGetState
//
// Typical host (one of our VR mods, it owns the OpenXR session):
//   vrpad::Init(cfg)                                  // loads the map file (or not: Enabled() == false)
//   vrpad::xr::CreateActions(instance, gipa)          // before suggesting bindings
//   vrpad::xr::SuggestMerged(next, &hostSuggestion)   // instead of xrSuggestInteractionProfileBindings, per profile
//   attach + every xrSyncActions: also vrpad::xr::ActionSet()
//   vrpad::xr::AfterSync(session)                     // right after a successful xrSyncActions
//   vrpad::xinput::InstallGameHooks()                 // or call vrpad::xinput::Apply() in your own XInput hook
//   vrpad::Tick()                                     // ~10x a second from any thread
// Someone else's OpenXR session (e.g. the Starfield VR mod): vrpad::xr::HookLoader(their openxr_loader.dll) does
// the steps above inside their calls. See README.md.
#pragma once
#include <cstdint>
#include <string>
#include "vrpad_map.h"

struct _XINPUT_STATE;

namespace vrpad {

struct Config {
    std::wstring mapPath;            // the map file (key = value text)
    bool createIfMissing = false;    // write kDefaultMapFile when the file does not exist (else: vrpad stays off)
    const char* defaultMap = nullptr;  // used with createIfMissing (nullptr = kDefaultMapFile)
    void (*log)(const char* line) = nullptr;
    int logInput = 1;                // 1 = log each change of pressed inputs / output ("vrpad: R.a | out: A")
    bool simulate = false;           // TEST AID: scripted inputs when no controller is bound
};

bool Init(const Config& cfg);        // false = no map file: nothing should be hooked
bool Enabled();
void Tick();                          // file reload, saving menu edits, keeping the XInput hook
std::string StatusLine();             // one line for logs / the menu
void Log(const char* fmt, ...);

// The current pad and the raw inputs (for hosts / the menu). Valid = controllers bound and data < 250 ms old.
bool CurrentPad(PadOut& out);
bool CurrentInputs(PhysIn& in, Profile& profile);
// HFW 0.32: true while an input mapped to SHIFT is held (host hotkeys "shift + button").
bool ShiftHeld();
// HFW 0.34: the controller type in use (from the OpenXR interaction profile; Unknown until controllers were seen).
Profile ActiveProfile();

// Fixed navigation pad for menus (vrkit), independent of the user's map: sticks, A = right a / trigger,
// B = right b, Y = left b, X = left a, LB / RB = grips, L3 / R3 = stick clicks (trackpad clicks without sticks).
bool MenuPad(_XINPUT_STATE* out);

// ---- editing (the vrkit pages use these; thread-safe). Changes are saved to the map file by Tick().
std::string GetBinding(const OutputInfo& o, bool shift);
void SetBinding(const OutputInfo& o, bool shift, const std::string& inputToken);
Settings GetSettings();
void SetSettings(const Settings& s);
void ResetToDefault();
void ReloadFile();
std::string ActiveSetName();          // "generic" or the controller section in use ("touch")
std::string LiveText();               // pressed inputs -> output, as in the log
// Press-to-assign: after StartListen(o), the next input that fits `o` (pressed after everything was released)
// is returned by PollListen; it gives up after `timeoutMs`.
void StartListen(const OutputInfo& o, int timeoutMs = 6000);
bool Listening();
// 0 = still listening, 1 = got `token`, -1 = timed out / cancelled
int PollListen(std::string& token);
void CancelListen();

namespace xinput {
// Point the main exe's imports of XInputGetState / #100 (any xinput*.dll) at vrpad, once a pad is live, and
// keep them there (Tick); inline hook on the exports if nothing ever comes through the imports.
void InstallGameHooks();
// For hosts that already hook XInput themselves: call with the original's result.
unsigned long Apply(unsigned long userIndex, _XINPUT_STATE* st, unsigned long result);
// For hosts whose game reads the pad some other way (e.g. Windows.Gaming.Input): pass the game's state converted to
// XInput; true = vrpad wrote its pad (or a neutral one while blocked) into it, false = leave the game's state alone.
bool Override(_XINPUT_STATE* st);
// The game sees a neutral pad while blocked (menu open) and until every vrpad output is released afterwards.
void SetBlocked(bool blocked);
}  // namespace xinput

}  // namespace vrpad
