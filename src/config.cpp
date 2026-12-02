#include "config.h"
#include "vrkit_record.h"
#include "fovdlss.h"
#include "log.h"

#include <windows.h>
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>

namespace vr {
vrkit::record::Settings g_recordSettings;   // HFW 0.32: Record* keys (vrkit recorder)

Config g_config;
std::wstring g_gameDir;

static const char* kDefaultConfig =
    "# HFWVR configuration\n"
    "# Lines starting with # or ; are comments. Edit and restart the game to apply.\n"
    "\n"
    "# Master switch (1 = on, 0 = mod loads but does nothing)\n"
    "Enabled = 1\n"
    "\n"
    "# VR output (0 = game patches only, no OpenXR; use this for RenderDoc captures)\n"
    "VROutput = 1\n"
    "\n"
    "# Flat   = the game on a virtual screen in front of you\n"
    "# Mono   = head-tracked: the game camera follows the headset and fills your view (same image in both eyes)\n"
    "# SyncedSequential = stereo: each eye rendered from its own position on two consecutive game frames, the game\n"
    "#   clock held for the second, both sent together (about twice the GPU cost). Native is accepted as the old name.\n"
    "# F8 recenters.\n"
    "VRMode = SyncedSequential\n"
    "# Head position moves the camera too (1) or rotation only (0)\n"
    "PositionTracking = 1\n"
    "# Game units per meter of head movement\n"
    "WorldScale = 1.0\n"
    "# Frames between the game's camera update and the frame shown (raise if the image wobbles when turning)\n"
    "PoseLatencyFrames = 2\n"
    "# Render a slightly wider field of view than the headset (e.g. 1.1) to hide edges during reprojection\n"
    "FovScale = 1.0\n"
    "# Render resolution per eye in Mono / Synced Sequential, relative to the headset's recommended size (1.0 = 100 %;\n"
    "# lower = faster, higher = sharper). The game window is resized to that (the desktop view is cropped).\n"
    "# 0 = leave the game's own resolution. RenderWidth / RenderHeight > 0 set the per-eye size directly.\n"
    "RenderScale = 1.0\n"
    "RenderWidth = 0\n"
    "RenderHeight = 0\n"
    "# Synced Sequential: ghosting fix for DLSS and FSR 3 (per-eye upscaler history, per-eye camera history and motion vectors,\n"
    "# same jitter for both eyes, motion vectors rebuilt by the mod). Removes the halo around characters and the\n"
    "# one-eye noise when moving the head. 1 = on (default since 0.9.2; the old DlssGhostingFix key is ignored).\n"
    "DlssGhostingFixV2 = 1\n"
    "# Keep the render resolution fixed even if the game's dynamic resolution is on (DLSS). Resolution changes while\n"
    "# frames are in flight have been linked to driver crashes (bluescreens) in VR; also turn dynamic resolution off\n"
    "# in the game's graphics settings. 1 = on (default).\n"
    "DisableDynamicResolution = 1\n"
    "# DLSS model (preset): Default (the game's / driver's choice); C, D, E, F (CNN models of the game's DLSS 3.5 DLL);\n"
    "# J, K (transformer), L, M (DLSS 4.5) need a newer nvngx_dlss.dll (310+, e.g. the NVIDIA app's DLSS override)\n"
    "DlssPreset = Default\n"
    "# Stereo motion vector fix for DLSS in Synced Sequential stereo: Wind (default: everything that moves per frame), Full, Basic, Off\n"
    "MotionRebuild = Wind\n"
    "# Frame pacing in Synced Sequential stereo. XrPacing: Headset (default: every headset refresh gets the newest stereo pair with\n"
    "# the head pose it was drawn with - smooth head motion) or Game (one OpenXR frame per stereo pair, old behaviour).\n"
    "XrPacing = Headset\n"
    "# StereoPairRate: steady pacing of the game. Half = one stereo pair every 2 headset refreshes (45 pairs/s on a 90 Hz\n"
    "# headset; the game then needs 90 fps), Third = every 3 (30 pairs/s, game at 60 fps), Off = as fast as the game runs.\n"
    "StereoPairRate = Off\n"
    "# Head pose pairing: Latency (default) or Queue (experimental)\n"
    "PosePairing = Latency\n"
    "# Motion controllers as the game's gamepad (1 = on). Button layout: hfwvr_controller_map.txt or the menu's Controls pages\n"
    "MotionControllers = 1\n"
    "# Aim with: Head (where you look) or Controller (where the right controller points) while the bow is drawn\n"
    "HeadAimSource = Head\n"
    "# Head aim: while the bow is drawn the game aims where you look (1 = on)\n"
    "HeadAim = 1\n"
    "# Sharpening (LumaSharpen) of the image in the headset: 0 = off, higher = sharper (never blurs); 0.65 is the\n"
    "# shader's original default, 1 to 1.5 suits DLSS Performance, max 5\n"
    "LumaSharpen = 0\n"
    "# Texture sharpness: extra mip LOD bias on the game's textures (negative = sharper, e.g. -0.5; too low shimmers)\n"
    "TextureLodBias = 0\n"
    "# Foveated DLSS: DLSS only on the centre of each eye (follows eye tracking with FoveatedGaze), the rest is the\n"
    "# game's image with a light TAA. Big performance gain with DLSS. Size = centre as a fraction of the eye image.\n"
    "FoveatedDlss = 0\n"
    "FoveatedDlssSize = 0.6\n"
    "# Foveated DLSS periphery: 1 = smoothed by a light TAA, 0 = plain upscale of the render image (cheaper)\n"
    "FoveatedDlssTaa = 1\n"
    "# Fixed foveated rendering (variable rate shading) in Mono / Synced Sequential: full detail in the middle, coarser shading\n"
    "# towards the edges. Radii as a fraction of the half height; outer rate 2x2 or 4x4. Off by default: in Crimson Desert\n"
    "# it gains only ~3 % (most of the frame is compute work, which VRS does not touch).\n"
    "FoveatedRendering = 0\n"
    "FoveatedInner = 0.5\n"
    "FoveatedMiddle = 0.8\n"
    "FoveatedOuterRate = 2x2\n"
    "# Move the full-detail centre with your eyes when the headset has eye tracking (otherwise fixed in the middle)\n"
    "FoveatedGaze = 0\n"
    "\n"
    "# Virtual screen placement, in meters, relative to your head when recentered\n"
    "ScreenDistance = 2.5\n"
    "ScreenWidth = 3.2\n"
    "ScreenVerticalOffset = 0.0\n"
    "\n"
    "# HUD on its own layer (1) or baked into the 3D image (0). In Mono / Synced Sequential the HUD floats on a panel in front of\n"
    "# you (distance / width / height offset in meters); in Flat and in menus it is drawn on the screen as before.\n"
    "HudLayer = 1\n"
    "HudDistance = 1.5\n"
    "HudWidth = 1.6\n"
    "HudHeight = 0.0\n"
    "# While aiming a bow (head aim) the HUD is head-locked and centred on the aim; it moves out to HudAimDistance (m)\n"
    "# so the crosshair sits near the depth of what you aim at; HudAimSize scales it (1 = same apparent size as normal)\n"
    "HudAimDistance = 10.0\n"
    "HudAimSize = 1.0\n"
    "# HUD panel: Head = follows your view, World = stays in place in the room (placed in front of you at recenter)\n"
    "HudAnchor = World\n"
    "\n"
    "# In-headset settings menu: Insert key, or hold L3 + R3 (both stick clicks). Distance and width in meters.\n"
    "MenuDistance = 1.0\n"
    "MenuWidth = 0.9\n"
    "# Menu height offset (m) and anchor: World = stays where it opened (turn your head to read it), Head = follows\n"
    "MenuOffsetY = -0.05\n"
    "MenuAnchor = World\n"
    "\n"
    "# Keyboard key to recenter the screen in front of you (hex virtual-key code, 0x77 = F8)\n"
    "RecenterKey = 0x77\n"
    "\n"
    "# ---- Game patches (1 = on, 0 = off) ----\n"
    "# Remove the 30 fps cap in real-time cutscenes and photo mode\n"
    "UncapCutsceneFPS = 1\n"
    "# Turn off depth of field everywhere (blur is uncomfortable in VR)\n"
    "DisableDepthOfField = 1\n"
    "# Keep motion blur off: after loads the game turns its motion blur back on (the eye offset then smears the VR image);\n"
    "# the mod keeps the game's blur strength at its Off value\n"
    "DisableMotionBlur = 1\n"
    "# Turn the game's TAA off (anti-aliasing setting TAA only; DLSS / FSR / XeSS are not affected). Sharper, but aliased\n"
    "DisableTAA = 0\n"
    "# Turn off cutscene / photo mode vignette, film grain and chromatic aberration\n"
    "DisableCinematicEffects = 1\n"
    "\n"
    "# Load *.asi plugins from the game folder. Not needed any more for the patches above;\n"
    "# if you turn this on together with (another mod), disable the same features in one of them.\n"
    "LoadAsiPlugins = 0\n"
    "\n"
    "# Extra DLLs to load, separated by ';' (relative to the game folder)\n"
    "ChainLoad =\n"
    "\n"
    "# Extra logging to hfwvr.log\n"
    "VerboseLog = 0\n"
    "\n"
    "# ---- Development ----\n"
    "# Load RenderDoc into the game for frame captures (use with VROutput = 0)\n"
    "RenderDoc = 0\n"
    "# When to load RenderDoc: -1 = when the game creates its D3D12 device (bypasses Streamline/DLSS; recommended),\n"
    "# 0 = at start (the game quits), N = after N ms\n"
    "RenderDocDelayMs = -1\n"
    "# Let the game's NVAPI calls through RenderDoc (without it the game picks AMD wave-64 shaders and quits)\n"
    "RenderDocNvAPI = 1\n"
    "# Guard pipeline creation (always on under RenderDoc; 1 = also log pipeline failures without RenderDoc)\n"
    "PsoGuard = 0\n";

static std::string Trim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return {};
    size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

static std::string Lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return (char)std::tolower(c); });
    return s;
}

static bool ParseBool(const std::string& v) {
    std::string l = Lower(v);
    return l == "1" || l == "true" || l == "yes" || l == "on";
}

static std::wstring Widen(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), w.data(), n);
    return w;
}

void ApplyDlssGhostingFix() {
    const bool on = g_config.dlssGhostingFix;
    // HFWVR: PerEyeDlss (one DLSS viewport per eye) is independent of the (not yet ported) rest of the ghosting fix
    g_config.perEyeHistory = g_config.perEyeObjectMotion = g_config.stereoJitterSync =
        g_config.perEyeMotionVectors = g_config.perEyeEffectHistory = g_config.perEyeFsr = g_config.stereoNoiseSync = on;
}

void ApplyFoveatedDlss() {
    fovdlss::Config c;
    c.enabled = g_config.foveatedDlss;
    c.width = c.height = g_config.foveatedDlssSize;
    c.periphDlss = false;  // a 2nd DLSS pass for the periphery costs as much as it saves (DLSS 310)
    c.periphTaa = g_config.foveatedDlssTaa;
    c.gamePreset = (unsigned)g_config.dlssPreset;
    // the centre (foveated) feature uses the same model (user 0.19: centre stayed on the default model)
    c.centrePreset = c.gamePreset && fovdlss::PresetSupported(c.gamePreset) ? c.gamePreset : 0;
    fovdlss::SetConfig(c);
}

void LoadConfig() {
    if (g_config.captureDir.empty()) g_config.captureDir = g_gameDir + L"\\hfwvr_captures";   // dev captures
    std::wstring path = g_gameDir + L"\\hfwvr_config.txt";
    std::ifstream in(path);
    if (!in) {
        LOG("config.txt not found, writing defaults");
        std::ofstream out(path);
        if (out) out << kDefaultConfig;
        ApplyDlssGhostingFix();  // the five per-eye fixes follow DlssGhostingFix (default off)
        return;
    }

    std::string line;
    int lineNo = 0;
    int devEffectHistory = -1, devFsr = -1, devNoise = -1, devObjMotion = -1;
    while (std::getline(in, line)) {
        ++lineNo;
        line = Trim(line);
        if (line.empty() || line[0] == '#' || line[0] == ';') continue;
        size_t eq = line.find('=');
        if (eq == std::string::npos) {
            LOG("config.txt:%d: ignored (no '=')", lineNo);
            continue;
        }
        std::string key = Lower(Trim(line.substr(0, eq)));
        std::string val = Trim(line.substr(eq + 1));

        Config& c = g_config;
        if (vrkit::record::ApplyConfigKey(g_recordSettings, key.c_str(), val.c_str())) continue;   // HFW 0.32 recorder
        if (key == "enabled") c.enabled = ParseBool(val);
        else if (key == "vroutput") c.vrOutput = ParseBool(val);
        else if (key == "screendistance") c.screenDistance = std::clamp((float)atof(val.c_str()), 0.3f, 50.0f);
        else if (key == "screenwidth") c.screenWidth = std::clamp((float)atof(val.c_str()), 0.2f, 100.0f);
        else if (key == "screenverticaloffset") c.screenVerticalOffset = (float)atof(val.c_str());
        else if (key == "recenterkey") c.recenterKey = (int)strtol(val.c_str(), nullptr, 0);
        else if (key == "loadasiplugins") c.loadAsiPlugins = ParseBool(val);
        else if (key == "uncapcutscenefps") c.uncapCutsceneFps = ParseBool(val);
        else if (key == "disabledepthoffield") c.disableDepthOfField = ParseBool(val);
        else if (key == "disablemotionblur" || key == "blurrendermenufix") c.disableMotionBlur = ParseBool(val);
        else if (key == "blurmenufixholdms") c.blurMenuFixHoldMs = std::clamp(atoi(val.c_str()) / 10 * 10, 10, 1000);
        else if (key == "disabletaa") c.disableTaa = ParseBool(val);
        else if (key == "taadebug") c.taaDebug = ParseBool(val);
        else if (key == "foveateddlss") c.foveatedDlss = ParseBool(val);
        else if (key == "foveateddlsstaa") c.foveatedDlssTaa = ParseBool(val);
        else if (key == "foveateddlsssize") c.foveatedDlssSize = std::clamp((float)atof(val.c_str()), 0.2f, 1.0f);
        else if (key == "stereoedgefix") {
            std::string l = val;
            for (auto& ch : l) ch = (char)tolower((unsigned char)ch);
            c.stereoEdgeFix = l == "on" ? 1 : l == "test" ? 4 : l == "test2" ? 3 : l == "off" ? 0 : atoi(val.c_str());
        }
        else if (key == "warplab") c.warpLab = atoi(val.c_str());
        else if (key == "motionrebuild") {
            const std::string l = Lower(val);
            c.motionRebuild = l == "wind" ? 4 : (l == "on" || l == "full") ? 3 : l == "basic" ? 2 : l == "off" ? 0 : std::clamp(atoi(val.c_str()), 0, 4);
        }
        else if (key == "devcapture") c.devCapture = ParseBool(val);
        else if (key == "devnodlss") c.devNoDlss = ParseBool(val);
        else if (key == "disabledynamicresolution") c.disableDynamicResolution = ParseBool(val);
        else if (key == "devheadsway") sscanf_s(val.c_str(), "%f,%f,%f", &c.devHeadSwayM, &c.devHeadSwayDeg, &c.devHeadSwayPeriod);
        else if (key == "cinematictheater") c.cinematicTheater = ParseBool(val);
        else if (key == "warpobjects") c.warpObjects = ParseBool(val);
        else if (key == "warpedgeband") c.warpBand = std::clamp(atoi(val.c_str()), 0, 16);
        else if (key == "warpbacksign") c.warpBackSign = atoi(val.c_str()) < 0 ? -1 : 1;
        else if (key == "warpmotion") c.warpMotion = ParseBool(val);
        else if (key == "dlssghostingfixv2") c.dlssGhostingFix = ParseBool(val);
        else if (key == "dlssghostingfix") LOG("config.txt:%d: DlssGhostingFix (0.9.0) is ignored; the fix is on by default, DlssGhostingFixV2 = 0 turns it off", lineNo);
        else if (key == "timesync") c.timeSync = atoi(val.c_str());
        else if (key == "pereyeprevcamera") c.perEyePrevCamera = ParseBool(val);
        else if (key == "headaim") c.headAim = ParseBool(val);
        else if (key == "headincamera") c.headInCamera = ParseBool(val);
        else if (key == "holdtimerfields") c.holdTimerFields = ParseBool(val);
        else if (key == "heldframedt") c.heldFrameDt = std::clamp((float)atof(val.c_str()), 0.0f, 0.01f);
        else if (key == "scriptedonscreen") c.scriptedOnScreen = ParseBool(val);
        else if (key == "camerasync") c.cameraSync = ParseBool(val);
        else if (key == "scriptedeyefix") c.scriptedEyeFix = ParseBool(val);
        else if (key == "cutsceneheadatsource") c.scriptedAtSource = ParseBool(val);
        else if (key == "eyeinnode") c.eyeInNode = ParseBool(val);
        else if (key == "headincamerakeep") c.headInCameraKeep = ParseBool(val);
        else if (key == "headaimtrigger") { std::string m = Lower(val); c.headAimTrigger = (m == "key" || m == "1") ? 1 : (m == "zoom" || m == "fov" || m == "2") ? 2 : (m == "always" || m == "3") ? 3 : 0; }
        else if (key == "headaimgaini") c.headAimGainI = (float)atof(val.c_str());
        else if (key == "headaimgain") c.headAimGain = (float)atof(val.c_str());
        else if (key == "headaimstickmin") c.headAimStickMin = (float)atof(val.c_str());
        else if (key == "headaimstickmax") c.headAimStickMax = (float)atof(val.c_str());
        else if (key == "headaimdeadzone") c.headAimDeadzoneDeg = (float)atof(val.c_str());
        else if (key == "headaimsignx") c.headAimSignX = atof(val.c_str()) < 0 ? -1.f : 1.f;
        else if (key == "headaimsigny") c.headAimSignY = atof(val.c_str()) < 0 ? -1.f : 1.f;
        else if (key == "headaimprecision") c.headAimPrecision = ParseBool(val);
        else if (key == "headaimfovdrop") c.headAimFovDrop = (float)atof(val.c_str());
        else if (key == "dlssquality") {}  // user Nov 25: removed (the game's DLSS setting is used); old files ignored
        else if (key == "regoverride") c.regOverride = val;
        else if (key == "posepairing") { const std::string l = Lower(val); c.posePairing = (l == "queue" || l == "1") ? 1 : 0; }
        else if (key == "aimwith" || key == "focuswith") {   // HFW 0.27: Stick | Head | Controller
            const std::string l = Lower(val);
            const int v = (l == "controller" || l == "right" || l == "2") ? 2 : (l == "head" || l == "1") ? 1 : 0;
            if (key == "aimwith") { c.headAim = v != 0; if (v) c.headAimSource = v - 1; }
            else c.focusWith = v;
        }
        else if (key == "headaimsource") { const std::string l = Lower(val); c.headAimSource = (l == "controller" || l == "right" || l == "1") ? 1 : 0; }
        else if (key == "aimsmoothing") c.aimSmoothing = std::clamp((float)atof(val.c_str()), 0.f, 4.f);
        else if (key == "aimholdview") c.aimHoldView = ParseBool(val);
        else if (key == "firstperson") {   // HFW 0.31: Off | Immersive | Natural
            const std::string l = Lower(val);
            // HFW 0.32: Off | On (Natural removed; old Natural / Immersive values mean On)
            c.firstPerson = (l == "on" || l == "immersive" || l == "natural" || l == "1" || l == "2" || l == "first") ? 2 : 0;
        }
        else if (key == "firstpersonhotkey") {   // HFW 0.32: Shift + None | R3 | L3 | RightA | RightB | LeftA | LeftB
            const std::string l = Lower(val);
            const char* k[] = {"none", "r3", "l3", "righta", "rightb", "lefta", "leftb"};
            c.firstPersonHotkey = 0;
            for (int i = 0; i < 7; ++i) if (l == k[i]) c.firstPersonHotkey = i;
        }
        else if (key == "aimdepthprobe") c.aimDepthProbe = ParseBool(val);
        else if (key == "aimcloseloop") c.aimCloseLoop = ParseBool(val);
        else if (key == "aimconvergedistance") c.aimConvergeDistance = (float)atof(val.c_str());
        else if (key == "aimundomeasured") c.aimUndoMeasured = ParseBool(val);
        else if (key == "motioncontrollers") c.motionControllers = ParseBool(val);
        else if (key == "devpadsimulate") c.devPadSimulate = ParseBool(val);
        else if (key == "inputsync") c.devNoInputSync = !ParseBool(val);
        else if (key == "menustyle") c.menuStyle = 1;   // HFW 0.35 (user): always the Horizon menu
        else if (key == "xrpacing") { const std::string l = Lower(val); c.xrPacing = (l == "game" || l == "0") ? 0 : 1; }
        else if (key == "stereopairrate") {
            const std::string l = Lower(val);
            c.stereoPairRate = l == "half" ? 2 : l == "third" ? 3 : (l == "off" || l == "unlimited") ? 0 : std::clamp(atoi(val.c_str()), 0, 4);
            if (c.stereoPairRate == 1) c.stereoPairRate = 0;
        }
        else if (key == "dlsspreset") {
            const std::string l = Lower(val);
            c.dlssPreset = l == "c" ? 3 : l == "d" ? 4 : l == "e" ? 5 : l == "f" ? 6 : l == "j" ? 10 : l == "k" ? 11 : l == "l" ? 12 : l == "m" ? 13 : 0;
        }
        // the five parts of DlssGhostingFix (older config files): accepted, set from DlssGhostingFix
        else if (key == "pereyeeffecthistory") devEffectHistory = ParseBool(val);  // dev: overrides DlssGhostingFix
        else if (key == "pereyefsr") devFsr = ParseBool(val);
        else if (key == "stereonoisesync") devNoise = ParseBool(val);  // dev: overrides DlssGhostingFix                      // dev: overrides DlssGhostingFix
        else if (key == "pereyeobjectmotion") devObjMotion = ParseBool(val);  // dev: overrides DlssGhostingFix
        else if (key == "pereyehistory" || key == "stereojittersync" || key == "pereyemotionvectors" || key == "pereyedlss") {}
        else if (key == "disablecinematiceffects") c.disableCinematicEffects = ParseBool(val);
        else if (key == "disablegraphicsdebuggercheck") c.disableGraphicsDebuggerCheck = ParseBool(val);
        else if (key == "verboselog") c.verboseLog = ParseBool(val);
        else if (key == "renderdoc") c.renderDoc = ParseBool(val);
        else if (key == "renderdocdir") c.renderDocDir = Widen(val);
        else if (key == "renderdocnvapi") c.renderDocNvApi = ParseBool(val);
        else if (key == "psoguard") c.psoGuard = ParseBool(val);
        else if (key == "frameprobe") c.frameProbe = ParseBool(val);
        else if (key == "vrmode") {
            std::string m = Lower(val);
            if (m == "flat" || m == "0") c.vrMode = 0;
            else if (m == "mono" || m == "1") c.vrMode = 1;
            else if (m == "syncedsequential" || m == "synced" || m == "native" || m == "2") c.vrMode = 2;   // 1.0rc2 name
            else if (m == "devwarp" || m == "alteye" || m == "aer") c.vrMode = 3;  // HFWVR: alternate eye per frame  // frame warp: development only (ghosts moving characters, Nov 10)
            else if (m == "warp" || m == "3") { c.vrMode = 2; LOG("config.txt:%d: VRMode Warp is not available in this release; using SyncedSequential", lineNo); }
            else { c.vrMode = 2; LOG("config.txt:%d: VRMode '%s' unknown (Flat, Mono, SyncedSequential); using SyncedSequential", lineNo, val.c_str()); }
        }
        else if (key == "positiontracking") c.positionTracking = ParseBool(val);
        else if (key == "jittersync") c.jitterSync = atoi(val.c_str()) != 0;
        else if (key == "jittersyncsignx") c.jitterSyncSign[0] = (float)atof(val.c_str());
        else if (key == "jittersyncsigny") c.jitterSyncSign[1] = (float)atof(val.c_str());
        else if (key == "jittertestx") c.jitterTestNdc[0] = (float)atof(val.c_str());
        else if (key == "jittertesty") c.jitterTestNdc[1] = (float)atof(val.c_str());
        else if (key == "ipdscale") c.ipdScale = std::clamp((float)atof(val.c_str()), 0.0f, 4.0f);
        else if (key == "worldscale") c.worldScale = std::clamp((float)atof(val.c_str()), 0.01f, 100.0f);
        else if (key == "poselatencyframes") c.poseLatencyFrames = std::clamp(atoi(val.c_str()), 0, 4);
        else if (key == "fovscale") c.fovScale = std::clamp((float)atof(val.c_str()), 0.5f, 1.5f);
        else if (key == "texturelodbias") c.textureLodBias = std::clamp((float)atof(val.c_str()), -3.0f, 1.0f);
        else if (key == "lumasharpen") c.lumaSharpen = std::clamp((float)atof(val.c_str()), 0.0f, 5.0f);
        else if (key == "renderscale") c.renderScale = std::clamp((float)atof(val.c_str()), 0.0f, 3.0f);
        else if (key == "renderwidth") c.renderWidth = std::clamp(atoi(val.c_str()), 0, 8192);
        else if (key == "foveatedrendering") c.foveatedRendering = ParseBool(val);
        else if (key == "foveatedgaze") c.foveatedGaze = ParseBool(val);
        else if (key == "foveatedinner") c.foveatedInner = std::clamp((float)atof(val.c_str()), 0.05f, 2.0f);
        else if (key == "foveatedmiddle") c.foveatedMiddle = std::clamp((float)atof(val.c_str()), 0.05f, 3.0f);
        else if (key == "foveatedouterrate") { std::string m = Lower(val); c.foveatedOuterRate = (m == "4x4" || m == "1") ? 1 : 0; }
        else if (key == "renderheight") c.renderHeight = std::clamp(atoi(val.c_str()), 0, 8192);
        else if (key == "hudlayer") c.hudLayer = ParseBool(val);
        else if (key == "huddistance") c.hudDistance = std::clamp((float)atof(val.c_str()), 0.3f, 10.0f);
        else if (key == "hudwidth") c.hudWidth = std::clamp((float)atof(val.c_str()), 0.2f, 10.0f);
        else if (key == "hudaimdistance") c.hudAimDistance = std::clamp((float)atof(val.c_str()), 0.3f, 100.0f);
        else if (key == "hudaimsize") c.hudAimSize = std::clamp((float)atof(val.c_str()), 0.2f, 5.0f);
        else if (key == "hudheight") c.hudHeight = std::clamp((float)atof(val.c_str()), -3.0f, 3.0f);
        else if (key == "hudanchor") c.hudAnchor = (val == "World" || val == "world" || val == "1") ? 1 : 0;
        else if (key == "menudistance") c.menuDistance = std::clamp((float)atof(val.c_str()), 0.3f, 5.0f);
        else if (key == "menuwidth") c.menuWidth = std::clamp((float)atof(val.c_str()), 0.2f, 5.0f);
        else if (key == "menuoffsety") c.menuOffsetY = std::clamp((float)atof(val.c_str()), -1.0f, 1.0f);
        else if (key == "menuanchor") { std::string m = Lower(val); c.menuAnchor = (m == "head" || m == "1") ? 1 : 0; }
        else if (key == "renderdocdelayms") c.renderDocDelayMs = atoi(val.c_str());
        else if (key == "capturedir") c.captureDir = Widen(val);
        else if (key == "chainload") {
            std::stringstream ss(val);
            std::string item;
            while (std::getline(ss, item, ';')) {
                item = Trim(item);
                if (!item.empty()) c.chainLoad.push_back(Widen(item));
            }
        } else {
            LOG("config.txt:%d: unknown key '%s'", lineNo, key.c_str());
        }
    }

    ApplyDlssGhostingFix();
    if (devEffectHistory >= 0) g_config.perEyeEffectHistory = devEffectHistory != 0;
    if (devFsr >= 0) g_config.perEyeFsr = devFsr != 0;
    if (devNoise >= 0) g_config.stereoNoiseSync = devNoise != 0;
    if (devObjMotion >= 0) g_config.perEyeObjectMotion = devObjMotion != 0;
    LOG("Config: DlssGhostingFix=%d (per-eye effect history %d, per-eye FSR %d)", g_config.dlssGhostingFix,
        g_config.perEyeEffectHistory, g_config.perEyeFsr);
    LOG("Config: Enabled=%d ScreenDistance=%.2f ScreenWidth=%.2f ScreenVerticalOffset=%.2f RecenterKey=0x%X "
        "LoadAsiPlugins=%d ChainLoad=%zu VerboseLog=%d",
        g_config.enabled, g_config.screenDistance, g_config.screenWidth, g_config.screenVerticalOffset,
        g_config.recenterKey, g_config.loadAsiPlugins, g_config.chainLoad.size(), g_config.verboseLog);
    static const char* kModes[] = {"Flat", "Mono", "SyncedSequential", "AltEye"};
    LOG("Config: VROutput=%d VRMode=%s PositionTracking=%d WorldScale=%.2f PoseLatencyFrames=%d FovScale=%.2f",
        g_config.vrOutput, kModes[g_config.vrMode], g_config.positionTracking, g_config.worldScale, g_config.poseLatencyFrames,
        g_config.fovScale);
    LOG("Config: LumaSharpen=%.2f TextureLodBias=%.2f FoveatedDlss=%d FoveatedDlssSize=%.2f", g_config.lumaSharpen,
        g_config.textureLodBias, g_config.foveatedDlss, g_config.foveatedDlssSize);
    LOG("Config: RenderScale=%.2f RenderWidth=%d RenderHeight=%d PerEyeDlss=%d", g_config.renderScale, g_config.renderWidth,
        g_config.renderHeight, g_config.perEyeDlss);
    LOG("Config: FoveatedRendering=%d FoveatedInner=%.2f FoveatedMiddle=%.2f FoveatedOuterRate=%s FoveatedGaze=%d",
        g_config.foveatedRendering, g_config.foveatedInner, g_config.foveatedMiddle, g_config.foveatedOuterRate ? "4x4" : "2x2",
        g_config.foveatedGaze);
    LOG("Config: DisableMotionBlur=%d BlurMenuFixHoldMs=%d DisableTAA=%d PerEyeHistory=%d PerEyeObjectMotion=%d StereoJitterSync=%d PerEyeMotionVectors=%d", g_config.disableMotionBlur,
        g_config.blurMenuFixHoldMs, g_config.disableTaa, g_config.perEyeHistory, g_config.perEyeObjectMotion, g_config.stereoJitterSync,
        g_config.perEyeMotionVectors);
    LOG("Config: UncapCutsceneFPS=%d DisableDepthOfField=%d DisableCinematicEffects=%d DisableGraphicsDebuggerCheck=%d",
        g_config.uncapCutsceneFps, g_config.disableDepthOfField, g_config.disableCinematicEffects,
        g_config.disableGraphicsDebuggerCheck);
}

}  // namespace vr
