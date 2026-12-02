# Changelog

## 1.0rc2 (2026-12-02)
- The stereo mode is named for what it is: **Synced Sequential** (menu, config `VRMode = SyncedSequential`, log).
  The old value `Native` is still accepted.
- Synced Sequential is now the default: without a config file (or without a VRMode line) the mod used to start in
  Flat mode, so testers who copied only the DLLs got no stereo.

## 1.0rc1 (2026-11-30)
First release candidate. Contents of the development builds below, plus: no developer paths in the defaults.
Known issue: first person + native stereo can make a plant right next to the camera throw spikes (eye offset in the
game camera; Mono is fine).

## Development builds (2026-11-26 - 2026-11-29)

- **0.36** Debug page: stereo test switches (clock hold, eye distance, camera copy, motion vector fix), "Save menu
  screenshots + settings" (every page + settings.md).
- **0.35** Menu reorganised: VR / Performance (DLSS, Foveation) / Game / HUD (Game, Mod Menu) / Controls / Controls
  (shift) / Controller / Debug; group headings; always the Horizon-styled menu.
- **0.34** Controller page: grip / trackpad force thresholds and click vibration in an "Index controller only" group,
  shown only with Index controllers.
- **0.33** Debug page: one "Record 30 seconds video" (H.264, 30 s); recording in Mono too.
- **0.32** Camera: first / third person + "Shift + button" toggle (Natural mode removed); Debug page with the video
  recorder and frame capture.
- **0.31** First-person camera (from the Nexus "True FirstPerson" table logic, plus an always-run hook so it switches
  on while standing still).
- **0.30** Crosshair placed on the game's real aim-ray hit (depth probe); menu honours the Index grip thresholds.
- **0.29 / 0.28** Bow aim accuracy: closed-loop camera offset, aim directions converted through the aiming camera's
  pitch, crosshair parallax match.
- **0.27** Focus can be steered with the head or the right controller, chosen separately from the bow.
- **0.26** In-headset menu styled after the game (fonts, panel, tabs).
- **0.25 / 0.24** Controller aim without camera sway / jerk (measured offset undo, orbit position undo).
- **0.23** Motion controllers as a gamepad (remappable), controller aim, Index grips / haptics.
- **0.22** Headset-rate submission thread (smooth head motion), stereo pair rate limiter, VRS centre fix.
- **0.21 / 0.20** Exact pose pairing for each stereo pair, DLSS model selection that really recreates the feature.
- **0.19** Stereo motion-vector rebuild, dynamic resolution off, DLSS presets, foveated rendering + DLSS, head aim.
- **0.18** HUD on its own layer.
- **0.13** Headset-resolution rendering (windowed client-size spoof), motion blur off.
- **0.11** First native stereo build (synchronized: game clock held for the right eye, camera state shared).
- **0.10** Flat screen in the headset, proxy, signature scan.
