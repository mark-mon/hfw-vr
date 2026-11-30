# vrpad - VR motion controllers as a gamepad, configurable by file and in the headset

Shared module. Started 2026-11-17 from the Starfield VR shim's controller
remap (starfieldvrfix 1.3); sfvrfix 1.4 is the first user.

vrpad reads the VR controllers through OpenXR, maps them to one XInput gamepad with a text file
(`input = output` lines, a shift layer, per-controller sections) and hands that pad to the game wherever it calls
`XInputGetState`. The vrkit menu gets three pages to change the mapping in the headset, including "press the input
you want". Each game keeps its own map file; edits in a text editor or the menu apply live.

```
controllers --OpenXR--> vrpad_xr (own action set) --> vrpad_map (Mapper) --> pad --> game's XInputGetState
                                                                  ^
                              map file  <--save/reload-->  vrpad.cpp  <-->  vrpad_vrkit (menu pages)
```

## Files

| file | what |
|---|---|
| `vrpad_map.h/.cpp` | mapping engine + file format + serialisation. Pure C++, no Windows: unit-tested natively |
| `vrpad.h/.cpp` | state, map file (load / live reload / save of menu edits), XInput output, menu pad, press-to-assign |
| `vrpad_xr.h/.cpp` | OpenXR: action set, binding tables (Index, Touch, Vive, WMR, simple), merged suggestions, per-frame read, haptic clicks; mode B loader hooks |
| `vrpad_vrkit.h/.cpp` | vrkit pages "Controls", "Controls (shift)", "Controller" |
| `vrpad_internal.h` | shared by vrpad.cpp / vrpad_xr.cpp |
| `tests/vrpad_map_test.cpp` | native unit test: `g++ -std=c++20 -I.. ../vrpad_map.cpp vrpad_map_test.cpp && ./a.out` |
| `tests/menu_test.cpp` + `build_win_tests.sh` | Windows test: the real vrkit menu driven by simulated controller input, rendered to BMPs |

Dependencies: MinHook (host calls `MH_Initialize()`), OpenXR headers (`openxr/openxr.h`; no loader needed: functions
come from the host's `xrGetInstanceProcAddr`), vrkit (only for `vrpad_vrkit.cpp`). Windows libs: kernel32 only
(plus what vrkit needs).

## Map file

The full format is at the top of `vrpad_map.h` and in the default file (`kDefaultMapFile`, written as a commented
example). Short version:

```
[profile:][shift.]left|right.input = OUTPUT[, OUTPUT]       setting = value
inputs:  thumbstick[.x|.y|.up|.down|.left|.right|.click]  trackpad[.x|.y|.up|.down|.left|.right|.click|.touch]
         a  b  menu  trigger  grip  thumbrest.touch
outputs: A B X Y LB RB LT RT L3 R3 START BACK DPAD_UP DPAD_DOWN DPAD_LEFT DPAD_RIGHT  LS RS  LS.x LS.y RS.x RS.y  SHIFT  NONE
profiles: index touch vive wmr simple   (if the file has rules for the controller in use, only those are used)
settings: grip_on/off trackpad_on/off trigger_on/off stick_dir_on/off deadzone haptic_grip haptic_trackpad haptic_strength haptic_ms
```

* Grip on the Index is the pull **force** (`squeeze/force`), not the finger curl; Touch uses `squeeze/value`; Vive / WMR
  the click. Trackpad click on the Index is the pad **force** (it has no click).
* `shift.` rules apply while an input mapped to `SHIFT` is held; a stick / pad / button with shift rules then uses only
  its shift rules (Starfield default: left pad touch + right stick = D-pad).
* Haptic click on each controller when its grip or trackpad click engages (settings).

## Integration A: one of our mods (we own the OpenXR session)

```cpp
#include "vrpad.h"
#include "vrpad_xr.h"
vrpad::Config c;
c.mapPath = modDir + L"controller_map.txt";
c.createIfMissing = true;            // write the default map the first time (or false: no file = vrpad off)
c.log = [](const char* s) { MyLog("%s", s); };
vrpad::Init(c);
// after xrCreateInstance:
vrpad::xr::CreateActions(instance, xrGetInstanceProcAddr);
// for each interaction profile you suggest: instead of xrSuggestInteractionProfileBindings(instance, &sb):
vrpad::xr::SuggestMerged(xrSuggestInteractionProfileBindings, instance, &sb);
// optional, for controllers your own actions do not need (careful: a new profile can change which one the runtime picks):
//   XrPath p[8]; int n = vrpad::xr::SupportedProfiles(p, 8); ... SuggestMerged(fn, instance, nullptr, p[i]);
// xrAttachSessionActionSets: add vrpad::xr::ActionSet() to the array (if not XR_NULL_HANDLE)
// every frame: add { vrpad::xr::ActionSet(), XR_NULL_PATH } to xrSyncActions; after XR_SUCCESS:
vrpad::xr::AfterSync(session);       // XR_SESSION_NOT_FOCUSED etc.: skip it (the game gets its own pad)
// session destroyed: vrpad::xr::OnSessionEnd();
// the game's pad:
vrpad::xinput::InstallGameHooks();   // main exe's XInputGetState import, inline fallback after 10 s without calls
//   or, if the mod already hooks XInput:  r = orig(i, st); r = vrpad::xinput::Apply(i, st, r);
// ~10x a second (any thread):
vrpad::Tick();
```

## Integration B: someone else's OpenXR session (third-party VR mod)

Before that mod starts OpenXR:
```cpp
vrpad::Init(c);                                  // createIfMissing = false: no file, nothing hooked
vrpad::xr::WatchModules();                       // needs MH_Initialize()
vrpad::xinput::InstallGameHooks();
// worker: vrpad::Tick();
```
`WatchModules` hooks every `openxr_loader*.dll` when it is loaded (full path in the log) AND the OpenXR runtime's
`xrNegotiateLoaderRuntimeInterface` (SteamVR: vrclient_x64.dll), which every loader goes through - also a loader built
into the mod. A call that passes both is handled once (the outer wrapper). Lesson from Starfield (2026-11-17):
preloading `<game>\openxr_loader.dll` and hooking that copy (`HookLoader`) caught nothing in the real game - the VR
mod never called through it. Prefer `WatchModules`.
Their suggestions are re-suggested merged with vrpad's (only profiles they suggested), vrpad's set is appended at
attach and to every sync. If anything in vrpad's part fails their calls go through unchanged. Example:
the Starfield VR shim (sfvrfix 1.4).

## Integration: vrkit menu pages

```cpp
#include "vrpad_vrkit.h"
vrpad::menu::Register();             // after vrpad::Init, before vrkit::menu::Init (pages in registration order)
// each frame, before vrkit::menu::Update():
vrpad::menu::Frame();
```
* **Controls** / **Controls (shift)**: one row per gamepad output. Left / right cycles the controller input; **A
  listens**: release everything, then press the input you want (6 s). Y = undo to the value when the menu started.
* **Controller**: live row ("L.padtouch R.stick.up SHIFT | out: DPAD_UP"), the rule set in use, thresholds,
  haptics, "Reset controls to the default", "Reload the map file".
* Edits are saved to the map file ~0.4 s after the change (comments at the top of the file are kept; the rest is
  rewritten in a fixed order).
* The motion controllers drive the menu (fixed layout, independent of the map: sticks, A = right a / trigger,
  B = right b, Y = left b, LB / RB = grips, L3 + R3 = stick clicks or pad clicks: the open chord). The game gets a
  neutral pad while the menu is open (vrpad::xinput::SetBlocked) and until everything is released.

vrkit changes this needs (in sharedtools\vrkit since 2026-11-17, backward compatible):
`input::SetPadSource()`, `menu::core::SetInputCapture()`, `Option::onActivate`, and action rows without a function
are drawn as information (no "[ run ]").

## Build notes

* clang-cl from zig 0.15 (clang 22): build ImGui with `/DIMGUI_DISABLE_SSE` (else `_mm_*` undefined at link) and
  MinHook 1.3.4 with `/DMINHOOK_DISABLE_INTRINSICS` (`__movsb`). See `tests/build_win_tests.sh`.

## Status (2026-11-17)

* Unit tests: mapping (Index baseline, Touch section, Vive pad directions, shift layer, hysteresis, haptic edges,
  bad lines, editing + save round trip): all pass.
* menu_test on the test PC (GPU, no VR; agent run 010): pages, press-to-assign (the assigned press does not also act
  in the menu), page change by grip, live row, neutral game pad while the menu is open and until released, map saved
  ("left.b = A"); BMPs in starfieldvrfix\x\009.zip / 010 run.
* WatchModules (agent run 011, sfvrfix 1.5): loader + runtime hooked, instance seen at the loader; runtime-only
  (loader hooks off) also works: instance seen at the runtime, merged bindings, attach, mapped game states.
* Mode B on the SteamVR null driver (no controllers; scripted input): sfvrfix 1.4 harness (agent run 007, test\v14):
  merged Index + simple suggestions, attach, 718 syncs, the game read exactly the mapped states; passthrough without
  controllers; no map file = nothing hooked. Same results as the pre-vrpad 1.3 code (run 005).
* Press-to-assign (and left / right) replaces the input of that output; other outputs that already use the same input
  keep it (both rows show it in the Controls page): one input may feed several outputs.
* NOT yet verified with real controllers (first: Mark's Index in Starfield), mode A in one of our own mods, Touch /
  Vive / WMR bindings on real hardware.

## Ideas / next

* XInput proxy DLL (`xinput1_3.dll` / `xinput1_4.dll` / `xinput9_1_0.dll` exports, forwarding to the system DLL) for
  games where vrpad is not inside a mod we load.
* Forward the game's rumble (`XInputSetState`) to the controllers' haptics.
* Per-row "add a second input" in the menu (the file already allows several inputs per output).
