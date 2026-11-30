# Horizon Forbidden West VR - FINDINGS

Everything learned about the game (addresses as rva in HorizonForbiddenWest.exe 1.5.80.0, PE timestamp 0x667B1777,
SizeOfImage 0x949F000, Steam build 14835813, md5 C3751C6F9B66A1F3510CA238DF4DA179). The mod finds everything by
signature at run time (src/hfw_sigs.cpp); rvas here are for orientation only.

## Exe / protection / loading (2026-11-26, recon 001 + static analysis)
- 64-bit, sections .text .rdata .data .pdata _RDATA .rsrc .reloc - **no Denuvo / packer** (.text entropy 6.58, code
  readable on disk, R.E.A.L. VR's patterns match the file directly).
- No static d3d12 / dxgi / XInput imports. Static imports include WINMM (timeGetTime), steam_api64, kernel32
  QueryPerformanceCounter (53 call sites), GetProcAddress.
- Exports: D3D12SDKVersion / D3D12SDKPath (Agility SDK), NvOptimusEnablement, AmdPowerXpress, and the
  NVSDK_NGX_D3D12_* / NVSDK_NGX_Parameter_* functions (NGX shim inside the exe).
- **D3D12 and DXGI come from Streamline**: `GetProcAddress(sl.interposer.dll, "CreateDXGIFactory2" /
  "D3D12CreateDevice")` (exe+0x75C74 / +0x4CB45 / +0x62DE4). slIsFeatureSupported / slGetFeatureFunction /
  slSetD3DDevice also resolved by GetProcAddress -> per-eye DLSS hooks go through a GetProcAddress hook (CD's
  sl_hooks::Install path), not an IAT.
- Game folder DLLs: sl.* 2.2.1, nvngx_dlss / dlssg 3.5.10, FSR (amd_fidelityfx_dx12 1.0.0.36329), XeSS 1.3.0.28,
  DirectStorage 1.2.2305, bink2w64. LocalCacheWinGame\fullgame.dll (276 MB, not yet examined - data package?).
- **Proxy = dxgi.dll** (loaded by name at run time; confirmed test 002: our DllMain runs at process start, 0.0 s).
- Saves / settings: Documents\Horizon Forbidden West Complete Edition\<steam id>\
  (autosave0-2.dat from 2024-04-03, profile.dat). No registry keys under Guerrilla / Nixxes.

## Start-up flow (tests 002 / 003)
- Nixxes launcher window first (PLAY / SETTINGS / DIGITAL EXTRAS / QUIT, "Show launcher" checkbox): Enter = PLAY.
- Game swap chain 2048 x 1152 fmt 28 (R8G8B8A8_UNORM) created ~5 s after PLAY (first ever start: ~90 s).
- Title menu: NEW GAME / CONTINUE (preselected) / LOAD GAME / ... Enter = Continue.
- Test PC save = start of the game (jungle, Aloy + Varl). First load shows "Waiting for shader compilation..."
  for minutes.
- Window title "Horizon Forbidden West(TM) Complete Edition v1.5.80.0". Closing via CloseMainWindow -> ExitProcess(1).

## R.E.A.L. VR sites on this exe (all unique, test 002 log)
| name | rva | notes |
|---|---|---|
| PatchCamera | 0xA90DBC | camera blend result stores, see Camera |
| LocateHeadPitch | 0x1195538 | |
| HeadPitch | 0x1194723 | |
| Aiming | 0x144EDF8 | function prologue, [rcx+0x90] = aim state |
| Focus | 0x106C5BF | |
| CloseCam | 0x119582C | camera distance |
| Gamepad | 0x89BA0 | game pad read function |
| g_MenuFlag | 0x89832CB | byte |
| g_StatePtr | 0x89832B0 | pointer |
| g_GameState | 0x26C70E8 | (target of `inc dword [rip+X]` - check meaning) |
| g_StateByte | 0x1F3AC20 | byte |
| g_CreateDevicePath | 0x23437A0 | |

## Camera (static analysis 2026-11-26)
- `CameraManager::Update(this, renderCam, r8, r9)` at rva 0xA90A20 (one caller 0x142364F). this+0x430 = count,
  this+0x438 = array of 0x80-byte camera stack entries (+0 = camera object pointer, +8 = camera state). The loop
  blends the entries; the result is written into the TOP entry's state (r12 = array + count * 0x80, state at
  r12 - 0x78). The PatchCamera site is the last three stores of that.
- Camera state (r12 - 0x78): +0x00 / +0x08 / +0x10 = position x y z as **doubles**; +0x18 / +0x24 / +0x30 = three
  float vectors = rotation matrix COLUMNS: **right, forward, up**, world **Z up** (derived from R.E.A.L. VR's
  conversion to (x, z, -y)).
- Lens: +0x40 = **horizontal FOV in degrees**, +0x44 = divisor (zoom). After the site the game computes the render
  camera's vertical FOV = 2 atan(tan(hfov/2) / min(16/9, aspect)) -> renderCam+0x6C (only when a global at
  [rip -> 0x2982DA0-ish] is non-null), renderCam+0x64 / +0x68 from state +0x44 / +0x48 (near / far?), +0x70 aspect?
- Mid-function hook (hfw_cam.cpp): 14-byte `jmp [rip]` over the 19 bytes, naked stub replays the 3 stores, saves
  volatiles, calls the handler with r12, jumps back.

## Threads / clock (tests 005-008)
- Camera update (CameraManager::Update) runs once per frame on the game's MAIN thread. **Present runs on another
  thread** (render / submit thread). Streamline slSetConstants / slEvaluateFeature (DLSS) are called on the MAIN thread.
- Main-thread clock reads: exe+0x16CB9EC = bare QPC wrapper (`GetTicks`), ~6 reads / frame; exe+0x93C60 = now in ns
  (uses it); exe+0xD3DA0 a smoothing timer (30/s). No single "frame timer" function like CD's -> clock hold by a
  per-thread QPC shift (qpcprobe BeginShift) between the left and right camera updates, only for return addresses
  inside the exe (the NVIDIA driver spin-waits with ~3.5 M QPC reads / s on the main thread).
- Main-thread stack at the camera update (raw scan, test 007): ... 0xD9999 <- 0x42CE9 <- 0x429E2 <- 0xD32094 <-
  0xD32BA7 <- 0xD33187 <- 0x1500052 <- 0x14FF52D <- 0xD64E8A <- 0xD635FC <- 0x3F2426 <- 0xD68FE3 <- 0x6B00C5 <-
  0x14314CC <- 0x16283CA <- 0x162756C <- 0x1423BAF <- ... <- 0x1423654 (CameraManager::Update call). Candidate main loop
  / frame function for a cleaner frame boundary later.
- **Present lag = 2** (test 008: right eye pitched 30 deg on exactly one camera update; with PoseLatencyFrames 2 the
  image paired with that update shows it, with 0 it appears one pair later, with 1 the eyes are swapped half the time).

## Native stereo (tests 006-009)
- Synchronized stereo works: frames alternate left / right (eye flips at the camera update), ~30 stereo pairs / s on
  the test PC (60 Hz null driver), eye-order mismatches ~1 %. CameraSync: the right frame's camera state = the left
  frame's (before head / eye) - copy is exactly 0x78 bytes (the next stack entry follows!).
- Head / eye written into the camera state (the "node", CD EyeInNode lesson) -> culling, terrain etc. follow.
- Render size switched to the headset recommendation (2880 x 2880 per eye on the null driver) by CD's render_size
  (window resize) once stereo started; DLSS optimal settings follow (mode 2 = quality at 1188 x 668 for 2048 x 1152).
- DLSS per eye (test 008): Streamline wrapped via GetProcAddress (slSetTag, slSetConstants, slEvaluateFeature,
  slGetNewFrameToken, slGetFeatureFunction -> slDLSSSetOptions / GetOptimalSettings); right eye on viewport 0 + 256,
  options mirrored, evaluations left 900 / right 900, per-eye previous camera substituted (game c2p shear -0.47 ->
  own -0.004). Token/frame eye "disagreements" are logged constantly (tokens are taken before the camera update -
  the token eye is the previous frame's): check which one is right when validating mvfix / jitter sync.

## Tests
- 001 recon (no game). 002 build 01: proxy + OpenXR flat screen OK (FOCUSED, 60 fps VR, title on the screen).
- 003 build 01: launcher -> title -> Continue measured; loading screen with shader compilation.
- 004 build 02: camera hook: 60 calls / s on the main thread, test yaw +-30 / pitch 20 turn the view correctly.
- 005 build 03: Mono + DevHeadSway: camera follows; projection layer 70 x 43 deg (game FOV). QPC histogram.
- 006 build 04: Native with eye flip at Present: never flipped (Present is not on the camera thread).
- 007 build 05: eye flip at the camera update: stereo alternates; right-eye-only yaw: lag 0 / 2 pair correctly, 1 not.
- 008 build 06: Streamline hooks (per-eye DLSS active), one-frame flash -> lag 2.
- 009 build 07: crashed at start-up (8.3 s, before the swap chain; game crash handler -> ExitProcess(0)); not reproduced.
- 010 build 08 (+ fault log): IPD x0 identical eyes, x1 -3..-4 px, x4 -13..-17 px -> stereo correct.
- 011 build 09: headset FOV 90 x 90 but aspect assumed 1.0 (window resize ignored by the game) -> wrong.
- 012 build 09: UI probe / bind trace / UI dump / copy census (see Native stereo / HUD).
- 013 build 10: real backbuffer aspect: game hfov 121.3, submitted 121.3 x 90 at 16:9. Correct.
- 014 build 11: HudLayer 0, title flat OK, gameplay stereo OK; LEFT EYE MOTION-BLURRED while turning (game motion
  blur, left frame = 2 frames of camera motion).

## HUD / render path (test 012)
- CD's HUD redirect (first swap chain bind = scene output, rest UI) does not fit: it captured the whole final frame.
- 246k "unknown RTV" binds per 2 frames: HFW's RTV descriptors are not created through the hooked CreateRenderTargetView
  (another device object / CopyDescriptors) -> the probe cannot name most targets.
- Per frame: one full-screen draw into a 2048 x 1152 fmt 28 target allocated next to the swap chain buffers (main
  thread list) - candidate final composite; BC texture uploads 420x232, 1012x280, 84x84 (x2 / frame, UI atlases?).
- Render size: the game keeps its swap chain at its own resolution when the window is resized (borderless) - the
  resolution has to be set through the game's settings path.

## Settings (static analysis + tests 015-017, 2026-11-26)
- Registry HKCU\Software\Guerrilla Games\Horizon Forbidden West Complete Edition\{Graphics, Audio, Accessibility,
  Input}; root: ShowLauncher, FirstRun, DLL_Rename. Graphics DWORDs, floats x1000 (MotionBlurScale 1000 = 1.0).
- Exe imports RegGetValueA, RegQueryValueExA, RegSetValueExA, RegCreateKeyExA, RegOpenKeyExA/W.
- Settings descriptor table built in exe+0xB4F60 ({type 0 bool / 1 int / 2 uint / 3 float, name, offset}):
  Fullscreen +0x0, ExclusiveFullscreen +0x1, Monitor +0x4, WindowLeft +0x8, WindowTop +0xC, WindowWidth +0x10,
  WindowHeight +0x14, UserWindowWidth +0x18, UserWindowHeight +0x1C, WindowMaximized +0x20, MultiMonitorEnabled +0x21,
  AspectRatio +0x24 (f), ForcedAspectRatio +0x28, FullscreenWidth +0x2C, FullscreenHeight +0x30, RefreshRate +0x34,
  VSync +0x38, FOVCorrection +0x40 (f), Brightness +0x48, Contrast +0x4C, DynamicResolutionTargetFPS +0x50,
  LetterboxCinematics +0x54, TextureQuality +0x58, TextureFiltering +0x5C, ShadowQuality +0x60, DOFQuality +0x64,
  AmbientOcclusionQuality +0x68, MotionBlurScale +0x6C (f), Sharpness +0x74 (f), Bloom +0x78, Vignette +0x79,
  ChromaticAberration +0x7A, LevelOfDetail +0x7C, CinematicLOD +0x80, CrowdDetail +0x84, HairQuality +0x88,
  LensFlares +0x8D, ScreenEffects +0x8E, ScreenSpaceReflections +0x90, AA +0x94, ScreenSpaceShadows +0x98,
  TranslucencyQuality +0xA0, ProcessWorkingSetSize +0xA8, TerrainQuality +0xAC, WaterQuality +0xB0, CloudsQuality +0xB4,
  ParallaxOcclusion +0xB8, AsyncCompute +0xBB, UpscaleMethod +0xC0, UpscaleQuality +0xC4, HDR +0xE1, HDRMaxNits +0xE4,
  HDRPaperWhite +0xE8, HDRShadowBoost +0xEC, HDRHighlightBoost +0xF0, ReflexMode +0xF8, DLSSG +0x158, FrameGen +0x15C.
- Test PC values: Fullscreen 1 (borderless), 2048 x 1152, windowed 1536 x 864 at 256,144, UpscaleMethod 2, UpscaleQuality 3,
  MotionBlurScale 1000, AA 2.
- Borderless ignores window resizes; WINDOWED honours WM_SIZE / client size: test 017 ResizeBuffers(2880 x 2880) after
  a posted WM_SIZE with GetClientRect spoofed (the real window stays clamped to the screen).
- The exe still has NVIDIA 3D Vision code (StereoscopicEnabled, StereoscopicDepthMultiplier, NvAPI_Stereo_*), unused.

## HUD layer (tests 019-027, build 04)
- No RTV bind of the swap chain buffer: the final composite is one full-screen draw into a separate fmt 28 target.
- UI: game-cleared (0,0,0,0) R8G8B8A8_UNORM_SRGB target of backbuffer size, composited in the final pass. The game keeps
  a pool of TWO and alternates which one holds the HUD (every few seconds; pause menu: the menu goes into one, the other
  gets 1 full-screen draw per frame - background dim, alpha ~10). Same resources until a resize.
- Title / main menu: the whole title image goes through that target (with HudLayer 1 the title is all in the HUD texture
  and the eye image black) - title is on the flat screen anyway.
- Redirect: binds + clears of every confirmed candidate -> HUD texture via sRGB RTV; first clear per frame wins.
- RenderDoc 1.7 crashes the game at start-up (AV in D3D12Core) - not usable. Runtime CreateRenderTargetView must be
  hooked with MinHook on a device made from System32 d3d12 (Streamline proxy hides the game's RTV creations).
- Rare blue-tinted partial newer frame in one eye (see STATUS); not understood yet.

## DLSS inputs / motion vectors (tests 028-035)
- Tags come with slEvaluateFeature as inputs (ResourceTag {4C6A5AAD-B445-496C-87FF-1AF3845BE653}, 64 bytes): type 3 input
  colour (2880 tex, extent = render size), 4 output (2880), 0 depth (D24S8, fmt 45, reversed Z), 1 motion vectors
  (R16G16_FLOAT fmt 34, 2880 tex, extent = render size). slSetTag is only called at init with null resources.
- Motion vectors: mvecScale (-0.5, 0.5) -> vector = ndc - prevNdc over the rendered extent (y up); reproduced by the
  game's own clipToPrevClip to 0.03 px (dump 029). In native stereo the game's clipToPrevClip = to the OTHER eye
  (row 2 x ~ +-0.33 at the null HMD's IPD); ~80 % of pixels static, the rest moving (Aloy, foliage - foliage moves in
  the time-frozen right-eye frame too).
- Jitter: per frame, Halton-like with an odd period (~23) - eyes alternate through all phases.
- Dynamic resolution on by default in the game (extent 1664 / 1672 at "Quality" 2880): DynamicResolutionTargetFPS = 0
  gives a fixed 1920 x 1920.
- DLSS DLL 3.5.10; game asks preset 3 (C). Preset E (5) forced on 3.5.10 -> black output.

## Aiming / camera input (tests 030-032)
- Aiming function (sig Aiming): [rcx+0x90] = 0 normally, 1 with the bow drawn (RMB). (2 = Focus per R.E.A.L. VR, not seen.)
- Player camera input struct: LocateHeadPitch stores rbx+0x4D0 (= the struct); HeadPitch copies 16 bytes into
  [rbx+0x60] (same address). +0 pitch (rad, equals the camera pitch), +8 / +C yaw (rad; camera bearing atan2(fx, fy) =
  15 deg - yaw), +0x20 yaw delta / +0x24 pitch delta of this update (already added). Other structs at the site are
  job-thread stack copies. The game partly keeps values written into the struct (feedback) -> own the value while aiming.

## Frame / pose pairing (tests 036-037, build 06)
- Streamline slSetConstants cameraPos / cameraFwd (+376 / +412) are the final camera of the frame (head + eye included),
  identical to the newest camera update at the time of the evaluate (main thread: camera update, then that frame's
  evaluate). The SL frame-token eye disagrees with the camera eye (known) - use the camera update's eye.
- Presents are FIFO with evaluates; queue depth ~2 on the test PC. Latency rule (lag 2) was one stereo pair off in
  test 037 (flash), so the count rule is not reliable; the queue is exact.
- Streamline 2.2.1 keeps the DLSS feature when only the preset changes; slFreeResources(0, viewport) after a queue
  idle wait makes it recreate with the new preset. DLSS 310.5 file version = 310.5.0.0.
- On the user's PC the game never calls GetProcAddress("slSetTag").
- (0.21) The rendered-frame queue must be consumed on every present (all view paths): frames evaluated in Mono / screen
  mode otherwise stay queued and shift every later pose (user 0.20: 4 pairs stale after a Mono -> Native switch).

## Pacing (0.22, test 039, user log 2026-11-27 05:31)
- User PC (5090, 90 Hz lighthouse HMD, 4808 x 3992 per eye): 86-106 game presents/s -> 41-52 stereo pairs/s; with one
  OpenXR frame per pair the headset got an uneven frame cadence (jitter on head motion).
- Rendered-frame queue (0.20 FIFO) is NOT reliable on the user's PC (every present one off vs the latency rule; eyes
  visibly wrong); the latency rule (lag 2) is right there. Default back to Latency.
- Headset-rate submit thread (0.22): test PC null driver reports an 11.11 ms period but xrWaitFrame paces at ~16 ms
  (60 Hz): 600 submits / 10 s, half of them repeats at 30 pairs/s.

## VRS / render extent (0.22b, test 040)
- The game renders the scene into the top-left DLSS input extent of full-size targets (test PC 1920 of 2880, user 3205 x
  2661 of 4808 x 3992) with a FULL-SIZE viewport (shading-rate image keys show viewport tiles 0,0-180,180 at 2880): the
  view centre in those passes is at extent / 2, not target / 2. Half / quarter-size targets the same way.
- VRS rate image now has full rate around both centres. Test 040 sharpness ratio on / off: centre ~1.0, edges 0.5-0.7.

## Gamepad input (0.23, tests 041-043)
- XInput: loaded at start-up by exe+0x89412 (LoadLibraryW xinput1_4, fallback xinput9_1_0), XInputGetState /
  SetState / GetCapabilities by GetProcAddress into globals (exe+0x8975E60 / +0x8975E70? / +0x8975E80). No imports.
- GamepadXInput (vtable exe+0x1790070): slot 1 exe+0xCFB30 = connect check (one GetState, +0x79 = connected, +0x13C
  user index), slot 3 exe+0xCFBA0 = rumble, slot 5 exe+0xCFC00 = Poll. Objects for the slots made once at start-up;
  a slot not connected then is not polled later.
- Poll is gated by byte exe+0x1CA953A = 1 only while no device of type 7..9 (other pad APIs) is connected (exe+0x8A400);
  the game also has Windows.Gaming.Input (Gamepad, RawGameController), libScePad (DualSense) and HID paths.
- The mod: inline hook on xinput1_4!XInputGetState / GetCapabilities, pad 0 reported connected from the start, the gate's
  `je` at exe+0xCFC1D NOPed -> XInput always polled; vrpad's pad replaces user 0's state.

## Third-person camera orbit (0.24, test 045)
- Player camera controller object: `this` of the LocateHeadPitch site (input struct at this+0x4D0). Distance component at
  this+0x720 (CloseCam code exe+0x11957C6..0x1195843): +0x24 current distance (written every update), +0x20 / +0x28
  written when settled, +0x2C target. Exploring: 3.85 m (test PC). The camera orbits its pivot at that distance when
  its yaw / pitch input changes -> aim offsets move the camera position; the mod undoes that in the render camera.
- Aiming (user log, build 11): orbit distance 1.60 m (all four values). The camera takes written yaw / pitch with a
  few frames of lag -> undoing the written offset jerks; undo the offset measured from the camera itself (0.25).

## Focus (0.27, tests 053-054)
- Focus site exe+0x106C5BF (R.E.A.L. VR "Focus"): init code of the Focus object; `mov byte [rbx+2B0h],1` runs when Focus
  turns on. [obj+0x2B0] = 1 while the Focus view is on, 0 after; R3 toggles it (a first 250 ms tap did nothing, 400 ms
  presses toggle). No branch target inside the 15 patched bytes.
- Aim state ([rcx+0x90] of the Aiming function) stays 0 in Focus on this build.
- The Focus view uses the same player camera input struct (+0 pitch, +8 / +C yaw): writing it turns the Focus camera;
  the Focus camera follows more slowly / less than the written value (measured undo eps ~ -8 deg at a 20 deg sway).
- Test PC: "Waiting for shader compilation" can last > 15 min after the driver cache is rebuilt; a no-mod run cleared it.

## Aim accuracy (0.28, test 055)
- In Focus the game rewrites the player camera struct yaw by -15 deg when Focus starts and the camera keeps its
  direction: camera bearing = -yaw in Focus vs 15 - yaw normally (K changes by 15 deg).
- A closed loop on the measured camera offset makes the camera's real direction match the wanted one (within 0.2 deg).
- Parallax: the third-person aim ray runs from the orbited camera through the pivot (orbit distance 1.60 m when aiming /
  in Focus); seen from the un-orbited view it meets a target at D past the pivot at f1 * D + f0 * d.
- (0.29, user log + test 056) Base camera pitch while aiming -6..-10 deg (Focus -3); the head is applied in the base camera
  frame, so aim directions must be converted through that pitch into the game's absolute yaw / pitch, not added.

## Aim ray hit (0.30, test 057)
- R.E.A.L. VR's gaze aiming: head pitch + its integrated yaw into the input struct; its camera patch rotates the yaw back
  but keeps the orbited camera position (eyes on the game's aim ray).
- The game's aim ray (camera before the mod's undo) projected into the left eye with Streamline's cameraViewToClip
  (row-vector, view = rendered camera axes R / U / F) lands in the rendered extent; the DLSS depth input (D24S8, reversed
  Z) along it gives the hit: test 057 jungle 2.4-120 m, sky ~28 %.

## First person (0.31, tests 058-060; Nexus CE table "HFW True FirstPerson 1.7.2" in the project root)
- The table hooks two sites in the player camera controller (same object as the orbit distances, this = LocateHeadPitch
  rbx): exe+0x119620A `vmovss [rdi+74Ch],xmm6` (in the distance update exe+0x1196040) and exe+0x1195FA6
  `vmovss xmm0,[rbx+748h]` (distance blend in its caller). Natural: +0x74C -0.22, +0x748 0.001, +0x744 0, 4 zero bytes at
  +0x73E, height +0xC9C / +0xCA4 = 1.23 (fixed -> crouch has no effect: Nexus users' complaint). Immersive: +0x748 0.0001,
  +0x744 = [+0x73E] * 1.65, +0xCA4 = +0xC9C (height from the animation -> crouch works).
- Controller fields (dumps 059): +0x740..+0x74C distances (3.85 exploring, 1.60 aiming), +0xC9C / +0xCA0 / +0xCA4 camera
  height 1.40, +0x8F8 FOV 70 (60 aiming), +0x754 1.0 / 0.8 aiming, +0xCA8..+0xCB0 movement tracker (sqrt of the
  position delta of the doubles at +0x3A0 / +0x470 / +0x478), not a shoulder offset.
- Both table sites only run on some paths (|+0x74C - +0x748| small / |+0x744 - +0x740| large): switched on while standing
  still nothing happened until the camera moved (059 dump C). Added FpTarget exe+0x1196136 `vmovss [rdi+744h],xmm0`
  (every update, the game's freshly computed target distance; xmm0 is its working value afterwards): target 0 in first
  person -> the game's own smoothing moves the camera in (and out at Off). Test 060: first person 2 s after switching
  on standing still; crouch lowers the view (Immersive); the bow drawn shows the bow, no Aloy; Off -> third person.
- Aiming in first person: no parallax (orbit 0) - hfw_aim OrbitDistance returns 0, crosshair = wanted, probe from 1.2 m.
- Cutscenes / dialogue: not handled by the table; they use scripted cameras (not checked on the test PC).

## Recorder in HFW (0.32, test 061)
- vrkit recorder on the eye swapchain image (D3D12 texture array, slices 0 / 1, RENDER_TARGET after our copies) on the
  game's queue: RTX 5070 NVIDIA HEVC Encoder MFT, 3200 x 1600 (two 1600 px eyes), 1 of 284 frames skipped.
- vrpad shift layer: a stick with shift rules (default: right stick directions -> D-pad) gives its click NO output while
  shift is held, so host hotkeys on "shift + stick click" must read the physical input.

