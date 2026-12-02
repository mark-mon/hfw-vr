#pragma once
#include <string>
#include <vector>

#include "vrkit_record.h"
namespace vr {
extern vrkit::record::Settings g_recordSettings;   // HFW 0.32

struct Config {
    bool enabled = true;

    // 0 = keep the game patches but don't hook rendering or start OpenXR
    // (use for RenderDoc / PIX captures of the plain game).
    bool vrOutput = true;

    // VRMode: 0 = Flat (game on a virtual screen, quad layer); 1 = Mono (head-tracked: the game camera follows the
    // headset and renders its field of view; both eyes see the same image on a projection layer); 2 = Native
    // (per-eye stereo rendering in gameplay). config.txt accepts the names or numbers. Default: Native.
    int vrMode = 2;   // 1.0rc2: Synced Sequential stereo by default (was Flat: a missing config gave no stereo)
    bool positionTracking = true;
    bool jitterSync = true;              // HFWVR: both eyes of a tick get the same TAA / DLSS jitter, one phase per tick (jittersync)
    float jitterSyncSign[2] = {1, -1};   // pixel -> NDC signs of the projection offset (test 083; 0 = that axis not synced)
    int jitterSyncLag = 0;               // dev: token serial -> view serial offset
    float jitterTestNdc[2] = {0, 0};  // HFWVR dev: right-eye projection offset (jitter research)
    float ipdScale = 1.0f;         // HFWVR dev: eye separation scale (0 = both eyes at the head centre, for sync checks)
    float worldScale = 1.0f;       // game units per meter of head movement
    int poseLatencyFrames = 2;  // HFW test 008 (one-frame flash): 2     // frames between the game's camera update and the Present that shows it
    float fovScale = 1.0f;         // >1 renders a wider field of view than the headset (reprojection margin)

    // Render resolution in Mono / Native (the game renders at its window's client size, so the mod sizes the window):
    // per-eye size = headset's recommended eye image (re-shaped to the rendered field of view) x renderScale.
    // renderWidth / renderHeight > 0 set the size directly. renderScale = 0: leave the window alone.
    float renderScale = 1.0f;  // HFW: > 0 -> the game is started windowed (hfw_settings) so window resizes apply
    int renderWidth = 0;
    int renderHeight = 0;

    // Native: DLSS keeps a separate history for each eye (right eye on its own Streamline viewport)
    bool perEyeDlss = true;
    // DLSS model preset forced on all quality modes: 0 = game / driver default, else sl::DLSSPreset (10 J, 11 K, 12 L, 13 M)
    int dlssPreset = 0;
    int posePairing = 0;   // HFW: 0 = latency rule (PoseLatencyFrames, default: user 0.21), 1 = rendered-frame queue (wrong on the user's PC)
    int menuStyle = 1;     // HFW 0.26: 1 = Horizon-styled menu, 0 = plain vrkit menu
    int xrPacing = 1;      // HFW 0.22: 1 = headset rate (submit thread re-submits the newest pair every refresh), 0 = game rate
    int stereoPairRate = 0; // HFW 0.22: refreshes per stereo pair (2 = 45 pairs/s on 90 Hz, 3 = 30), 0 = unlimited
    std::string regOverride;  // dev: HFW registry setting overrides "Name=Value;Name=Value" (hfw_settings)
    int dlssQuality = 0;
    bool perEyePrevCamera = true;
    int timeSync = 0;  // HFWVR: 1 = the right-eye frame's main-thread clock replays the left frame's (stereo_render)
    // HFWVR head aim (aim.cpp): while the bow is drawn the game camera follows the head (right-stick injection)
    bool headInCamera = true;  // HFWVR: head pose in the game camera node (R.E.A.L. VR method); aim follows the head
    bool headAim = true;
    float aimSmoothing = 1.0f;    // HFW 0.24: controller aim smoothing (0 off, 1 default, 2 strong)
    bool aimHoldView = true;      // HFW 0.24: undo the camera's orbit move too (only the crosshair moves)
    bool aimUndoMeasured = true;
    bool aimCloseLoop = true;
    bool aimDepthProbe = true;        // HFW 0.30: crosshair on the game aim ray's real hit point (depth buffer)         // HFW 0.28: drive the game camera until its REAL offset = the wanted one
    float aimConvergeDistance = 15.f; // HFW 0.28: crosshair parallax correction for targets this far (m); 0 = off  // HFW 0.25: undo the offset the game camera REALLY has (measured), not the written one
    float devHeadYawDeg = 0;      // dev (0.33): fixed simulated head yaw (hfwvr_aim.trigger "hyaw X")
    int firstPersonHotkey = 0;    // HFW 0.32: Shift + 0 none / 1 R3 / 2 L3 / 3 right A / 4 right B / 5 left A / 6 left B
    int firstPerson = 0;          // HFW 0.31: 0 off (third person), 1 Natural (fixed height), 2 Immersive
    int focusWith = 0;            // HFW 0.27: Focus look direction: 0 = right stick (game), 1 = head, 2 = right controller
    int headAimSource = 0;        // HFW 0.23: 0 = head, 1 = right controller (3DoF: the game camera follows the controller while aiming)
    bool motionControllers = true;  // HFW 0.23: VR controllers as the game's pad (vrpad, hfwvr_controller_map.txt)
    bool devPadSimulate = false;
    bool devNoInputSync = false;    // dev / diagnosis: no xrSyncActions at all (no controllers, no gaze)    // dev: vrpad scripted input without controllers (test PC)
    bool holdTimerFields = true;  // HFWVR: held (right-eye) frame: timer dt fields forced to 0, last counter restored (test 093)
    float heldFrameDt = 0.0f;  // HFWVR: dt (s) the held frame gets (dev; test 095: dt 0 does not drop presses)
    bool scriptedOnScreen = false;  // HFWVR: scenes from a scripted camera (intro tunnel, cutscenes) on the theater screen
    bool cameraSync = true;  // HFWVR: the right-eye (held) frame gets the left frame's game camera (no camera motion between the eyes)
    bool eyeInNode = true;
    bool scriptedAtSource = false;  // HFWVR: cutscene cameras - head + eye written into the camera object itself (R.E.A.L. VR method)
    bool scriptedEyeFix = true;  // HFWVR: cutscene cameras - eye offset on every read of the camera position  // HFWVR: per-eye offset also in the game camera node (terrain stereo)
    bool headInCameraKeep = false;  // HFWVR dev: keep the head-turned camera in the game state (R.E.A.L. VR); off: no benefit shown (tests 085-089)
    int headAimTrigger = 0;          // 0 = crosshair on the HUD, 1 = Q / LT, 2 = game FOV zoom, 3 = always (HUD always aim-locked)
    float headAimGain = 1500.f;      // stick units per degree of error
    float headAimGainI = 3000.f;     // stick units per degree-second (integral)
    float headAimStickMin = 8800.f;  // added over the game's stick dead zone (test 051: 7600 moved nothing, 8500 slowly)
    float headAimStickMax = 30000.f;
    float headAimDeadzoneDeg = 0.4f;
    float headAimSignX = 1.f, headAimSignY = 1.f;
    float headAimFovDrop = 0.04f;
    bool headAimPrecision = true;    // press Ctrl when aiming starts (precision aim: no aim assist)  // HFWVR: Streamline constants get this eye's own previous camera (native stereo)  // HFWVR: 0 = the game's choice, else Streamline DLSSMode (1 Performance, 2 Balanced, 3 Quality, 4 Ultra Performance, 6 DLAA)
    float lumaSharpen = 0.f;
    float textureLodBias = 0.f;
    bool taaDebug = false;
    bool foveatedDlss = false;      // DLSS only on a centre rectangle of each eye (sharedtools foveated_dlss)
    float foveatedDlssSize = 0.6f;  // centre size, fraction of the eye image
    bool foveatedDlssTaa = true;    // periphery stabilised by the module's TAA (off: plain upscale of the render image)
    bool stereoNoiseSync = false;  // both eyes of a tick use the same noise pattern index (part of DlssGhostingFix)
    // shared upscaler history: no history at edges the other eye couldn't see (halo). 1 on; dev: 2 smear the mask,
    // 3 no history anywhere
    int stereoEdgeFix = 0;
    // per-eye upscaler history: the motion vectors DLSS gets are rebuilt (mvfix.cpp): 0 off, 1 camera motion only,
    // 2 + each eye's own object motion, 3 + the first pass's object motion for the second pass (default)
    int motionRebuild = 4;  // HFW: Wind - own + the other pass's object motion (everything animates per rendered frame)
    int motionRebuildOld_ = 3;   // HFWVR: per-eye motion vectors (tests 049-050): 0 off, 2 camera + object, 3 + right-eye object motion
    // dev (frame warp, warp.cpp): in Native stereo, 1 = the right eye shows its rebuild from the left eye (with the
    // real right camera), to check the rebuild against what the game draws
    int warpLab = 0;
    // dev (test PC, fixed headset): simulated head motion added to the tracked pose, so paths that only matter when
    // the head moves between frames get exercised. Amplitude in metres and degrees, period in seconds.
    float devHeadSwayM = 0, devHeadSwayDeg = 0, devHeadSwayPeriod = 4;
    bool disableDynamicResolution = true;   // DLSS: pin the render size (Streamline min = max = optimal): dynamic resolution
                                            // made the mod rebuild GPU objects constantly (0x139 bluescreens, 2026-11)
    bool devNoDlss = false;   // dev (test PC): report DLSS as unsupported to the game, so it falls back to FSR 3 (the
                              // game's config.xml does not switch the upscaler by itself, run 312)
    bool devCapture = false;  // dev: capture depth / motion vectors / camera per eye in plain Native (dumps with shots)
    bool cinematicTheater = true;  // in-engine cinematics on the theater screen (cinematic.cpp)
    // frame warp: around anything that moved, take the freshly drawn eye within this many depth-map texels (0 = off).
    // The rebuilt eye's own image keeps a faint old outline there otherwise (DLSS softens edges).
    int warpBand = 4;
    int warpBackSign = 1;    // dev: camera column 2 is back (+1) or forward (-1)
    bool warpMotion = false; // frame warp: move the other eye's held image by its own motion vectors (moving objects)
    bool warpObjects = true; // frame warp: things that move (object part of the drawn eye's rebuilt motion vectors) come from
                             // the drawn eye, not the rebuilt eye's tick-old own image (double characters, Nov 9)

    // Fixed foveated rendering (VRS Tier 2) in Mono / Native: full rate inside foveatedInner, 2x2 to foveatedMiddle,
    // foveatedOuterRate beyond (0 = 2x2, 1 = 4x4). Radii as a fraction of the image half height.
    bool foveatedRendering = false;  // off by default since 0.9.1: Foveated DLSS gains more and the two do not add up
    float foveatedInner = 0.5f;
    float foveatedMiddle = 0.8f;
    int foveatedOuterRate = 0;  // HFWVR: 2x2 (4x4 is visibly blocky for ~3 % in test 047)
    bool foveatedGaze = false;  // follow the eyes when the headset has eye tracking (XR_EXT_eye_gaze_interaction)

    // Virtual screen (meters, relative to the head pose at recenter time)
    float screenDistance = 2.5f;
    float screenWidth = 3.2f;
    float screenVerticalOffset = 0.0f;

    // HUD on its own layer (HudLayer = 1): head-locked panel in Mono / Native, on top of the screen in Flat / menus
    bool hudLayer = true;   // HFW: the game's UI targets (a pool of 2, found by clear + draw count) go to the HUD layer
    float hudDistance = 1.5f;      // meters
    float hudWidth = 1.6f;         // meters
    float hudHeight = 0.0f;        // vertical offset, meters
    float hudAimDistance = 10.0f;  // HFWVR: HUD distance while aiming (head-locked, centred): the crosshair near the target depth
    float hudAimSize = 1.0f;       // HFWVR: HUD size while aiming, relative to its normal apparent size
    int hudAnchor = 1;             // 0 = follows the head, 1 = fixed in the room (placed at recenter); default World

    // In-headset settings menu (Insert, or hold L3 + R3): head-locked panel distance and width in meters
    float menuDistance = 1.0f;
    float menuWidth = 0.9f;
    float menuOffsetY = -0.05f;  // meters up (+) / down (-) from eye level
    int menuAnchor = 0;          // 0 = World (stays where it opened), 1 = Head (follows the headset)

    // Keyboard virtual-key code used to recenter the screen (default F8 = 0x77)
    int recenterKey = 0x77;

    // Game patches (replace the equivalent (another mod) options)
    bool uncapCutsceneFps = true;
    bool disableDepthOfField = true;
    bool disableMotionBlur = true;
    int blurMenuFixHoldMs = 1000;    // live: how long the fix keeps the pause menu open (10..1000 ms)
    bool disableTaa = false;
    bool perEyeHistory = true;       // live: each eye's previous camera comes from its own last frame (motion vectors)         // live: replace the game's TAA pass with a plain copy (no effect with DLSS/FSR/XeSS)   // live: keep the game's motion blur off (also after loads)
    // Characters / animated objects: remove the other eye\'s offset from their motion vectors (taa.cpp, GPU pass).
    bool perEyeObjectMotion = true;
    // Both eyes of a tick use the same TAA / DLSS / FSR jitter sample (camera_hook.cpp).
    bool stereoJitterSync = true;
    // Per-eye DLSS: each eye\'s motion vectors against its own previous camera (cam_prev.cpp).
    bool perEyeMotionVectors = true;
    // Per-eye history for the game's temporal effects: TAA, fog, half-res effects (eye_history.cpp).
    bool perEyeEffectHistory = true;
    // Per-eye FSR 3 history: the right eye gets its own FidelityFX upscale context (ffx_hooks.cpp).
    bool perEyeFsr = true;
    // DlssGhostingFix: the one config / menu switch for the five per-eye fixes above (PerEyeDlss, PerEyeHistory,
    // PerEyeObjectMotion, StereoJitterSync, PerEyeMotionVectors); see ApplyDlssGhostingFix.
    bool dlssGhostingFix = false;  // HFWVR: only per-eye DLSS viewports so far (PerEyeDlss); the rest not ported  // default on since the rebuilt motion vectors (Nov 9); off was sharper before (Oct 29)
    bool disableCinematicEffects = true;
    bool disableGraphicsDebuggerCheck = false;  // development only (RenderDoc / PIX); off for players

    // Load *.asi plugins (e.g. (another mod)) from the game folder, since this DLL
    // replaces the dinput8.dll that ASI loaders normally use.
    bool loadAsiPlugins = false;

    // Extra DLLs to load, separated by ';' (relative to the game folder)
    std::vector<std::wstring> chainLoad;

    bool verboseLog = false;

    // Development: load RenderDoc in-process for frame captures (see rdoc.h)
    bool renderDoc = false;
    // Pipeline-creation guard: always on under RenderDoc; PsoGuard = 1 also installs it (log only) without RenderDoc
    bool psoGuard = false;
    // Development: log frame flow (stacks, threads, per-second counts) for native stereo work
    bool frameProbe = false;
    // Let the game's NVAPI calls through RenderDoc (RenderDoc option AllowUnsupportedVendorExtensions = 0x10DE).
    // Without it the game doesn't recognise the NVIDIA GPU and picks wave-64 shaders the driver rejects.
    bool renderDocNvApi = true;
    int renderDocDelayMs = -1;  // <0: load at D3D12 device creation (Streamline bypassed); 0: at start; >0: after N ms
    std::wstring renderDocDir;   // dev: RenderDoc install folder (RenderDocDir)
    std::wstring captureDir;     // dev: capture output folder (empty = the game folder)
};

extern Config g_config;
void ApplyDlssGhostingFix();  // copy dlssGhostingFix to the five per-eye fields
void ApplyFoveatedDlss();     // pass FoveatedDlss / FoveatedDlssSize to the foveated DLSS module
extern std::wstring g_gameDir;

// Loads <gameDir>\config.txt, writing a commented default file if missing.
void LoadConfig();

}  // namespace vr
