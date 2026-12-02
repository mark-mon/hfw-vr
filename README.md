# Horizon Forbidden West VR (HFWVR)

A VR mod for **Horizon Forbidden West Complete Edition** (PC, Steam). It runs as a `dxgi.dll` proxy next to the game's
exe and talks to your headset through OpenXR (SteamVR).

**Version 1.0rc1 (release candidate)**: please report problems on the issue tracker, with the log
(`hfwvr.log` in the game folder) and, if possible, a 30 s recording (menu Debug page).

## Features

- **Synced Sequential stereo** (praydog's "synchronized sequential"): each eye is rendered by the game with its own
  camera on two consecutive game frames; the game clock is held for the second frame and the camera state shared, so
  both eyes show exactly the same moment, and both images go to the headset together as one stereo frame. Not
  alternate-eye rendering (no eye shows an older moment, nothing is reprojected); the cost is one stereo pair per two
  game frames (90 game fps = 45 pairs).
- **Per-eye DLSS** with a stereo motion-vector fix, DLSS model (preset) selection, optional sharpening.
- **Foveated rendering** (variable rate shading) and **foveated DLSS** for performance.
- **HUD on its own panel**, placed in the room or following your head; while aiming it moves onto your aim.
- **Head or motion-controller aiming** for the bow and for Focus, chosen separately. The crosshair is placed on the
  surface the game's aim ray actually hits (depth probe), so arrows land where the crosshair sits.
- **First-person camera** (switchable live, with an optional *Shift + button* toggle on the controllers). Based on the
  logic of the Nexus Cheat Engine table "HFW True FirstPerson"; no Cheat Engine needed.
- **Motion controllers as a gamepad** (remappable: Controls / Controls (shift) / Controller pages), with Valve Index
  grip-force and trackpad thresholds and click vibration.
- **In-headset menu** styled after the game's UI, all settings saved to `hfwvr_config.txt`.
- **Debug tools**: record a 30 s video of both eyes, capture frames, save screenshots of every menu page plus a list
  of all settings.

## Requirements

- Horizon Forbidden West Complete Edition (Steam, game version 1.5.80.0). Everything is found by signature scan at
  start-up, so small game updates may still work; the log lists which signatures matched.
- A PC VR headset with SteamVR (OpenXR runtime set to SteamVR).
- An NVIDIA RTX GPU is recommended (DLSS); the mod is heavy: the game renders twice per stereo pair.

## Install

1. Copy `dxgi.dll` and `openxr_loader.dll` (and optionally `dxgi.pdb`, for readable crash logs) next to
   `HorizonForbiddenWest.exe`.
2. Optional: copy the included `hfwvr_config.txt` there too (VR mode Synced Sequential, render scale 1.0, HUD panel;
   without it the mod writes a default one, also in Synced Sequential stereo).
3. Start SteamVR, then the game.

To uninstall, delete `dxgi.dll`, `openxr_loader.dll`, `dxgi.pdb` and the `hfwvr_*` files / folders from the game
folder.

## Controls

| | |
|---|---|
| Open / close the VR menu | **Insert** on the keyboard, or **L3 + R3** (click both sticks) |
| Recenter | **F8**, or VR page -> Recenter view |
| First / third person | Game page -> Camera, or *Shift + the button you choose* on the controllers |
| Start / stop a recording | Debug page -> Record 30 seconds video, or **Ctrl+F12** |

Menu navigation: stick / D-pad up and down to pick a row, left / right or A to change it, Y to reset it to the
default, LB / RB (keyboard PageUp / PageDown) to change pages, B to close.

## Menu pages

- **VR**: recenter, VR mode (Flat / Mono / Synced Sequential), render resolution, world scale, field of view, head position
  tracking, headset pacing, stereo pair rate.
- **Performance**: DLSS (model, stereo motion vector fix, sharpening) and Foveation (foveated rendering, foveated DLSS).
- **Game**: camera (first / third person) and its Shift + button toggle, bow aim with, Focus look with, crosshair
  distance match, motion controllers as gamepad.
- **HUD**: Game (virtual screen and HUD panel: distance, size, height, anchor, size and distance while aiming) and
  Mod Menu (this menu's distance, size, height, anchor).
- **Controls / Controls (shift) / Controller**: controller mapping and thresholds (Index-only settings are shown only
  with Index controllers).
- **Debug**: 30 s recording, frame capture, verbose log, menu screenshots + settings, stereo test switches.

## Known issues

- **First person, Synced Sequential stereo**: a plant very close to the camera can sometimes throw long spikes ("glitchy
  streaks") for a moment. It is caused by the eye offset in the game camera (the second frame of a pair moves the camera by the eye distance
  in zero time); Mono does not show it. Not fixed yet.
- Cutscenes and conversations use the game's own cameras; they are shown in the headset like gameplay.
- Bow and Focus aiming with head / controller was tuned on Valve Index controllers; other controllers should work but
  are less tested.

## Reporting problems

Please include `hfwvr.log` (game folder; written on every start), your `hfwvr_config.txt`, and if it is visual a
recording from the Debug page (`hfwvr_recordings\rec_*.mp4 + .csv + .json`).

## Building

See [docs/BUILDING.md](docs/BUILDING.md). Notes on the game's internals found while making the mod are in
[docs/FINDINGS.md](docs/FINDINGS.md); the change history is in [docs/CHANGELOG.md](docs/CHANGELOG.md).

## License

HFWVR is free software, licensed under the **GNU General Public License v3.0 or later** (see [LICENSE](LICENSE)).
If you use or adapt this code in a project you distribute, that project must be released under the GPL as well, with
its source code.

The third-party components below keep their own licences (all compatible with GPLv3).

## Third-party code

- [MinHook](third_party/minhook/LICENSE.txt) (BSD 2-clause)
- [OpenXR SDK headers / loader](third_party/openxr/LICENSE) (Apache 2.0)
- [Dear ImGui](vrkit/third_party/imgui/LICENSE.txt) (MIT)
- RenderDoc in-application API header (MIT, `third_party/renderdoc`)
- Fonts Titillium Web and Rajdhani (SIL Open Font License, `vrkit/fonts`)

Thanks to the Nexus "HFW True FirstPerson" table for the first-person camera values, and to Luke Ross' R.E.A.L. VR,
whose published hook locations helped find the game's camera and aiming code.
