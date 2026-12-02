#include "vrpad_vrkit.h"
#include "menu_options.h"

#include <windows.h>

#include <cstdio>
#include <string>

#include "version.h"
#include <algorithm>
#include "config.h"
#include "hfw_aim.h"
#include "render_features.h"
#include "log.h"
#include "lod_bias.h"
#include "render_size.h"
#include "sl_hooks.h"
#include "vrs.h"
#include "aim.h"
#include "stereo_render.h"
#include "vrkit_menu_d3d12.h"
#include "vrkit_options.h"
#include "xr_screen.h"
#include "hfw_fonts.h"
#include "hfw_cam.h"
#include "vrkit_record.h"
#include "vrkit_menu_core.h"
namespace vrkit { namespace record { void RegisterMenuPage(const char* page); } }

namespace menu_options {
static std::string s_fp;   // HFW 0.32: the "Camera" row (also set by the Shift + button toggle)
void SyncFirstPerson() { s_fp = vr::g_config.firstPerson ? "On" : "Off"; }
namespace {

vrkit::menu::Placement g_place;  // where the menu panel appears (World / Head anchor)
std::string g_vrMode;  // "Flat" / "Mono" / "SyncedSequential", mirrors g_config.vrMode

// 1.0rc2: mode 2 is SYNCED SEQUENTIAL stereo (eyes on consecutive game frames, clock held for the second), not
// single-frame native stereo - named so in the menu, config and log (sharedtools getting_started "Stereo methods").
const char* ModeName(int m) { return m == 3 ? "AltEye" : m == 2 ? "SyncedSequential" : m == 1 ? "Mono" : "Flat"; }

void ApplyMode() {
    int m = g_vrMode == "AltEye" ? 3 : (g_vrMode == "SyncedSequential" || g_vrMode == "Native") ? 2 : g_vrMode == "Mono" ? 1 : 0;
    vr::g_config.vrMode = m;
    stereo_render::SetStereoMode(m);
    LOG("Menu: VRMode -> %s", ModeName(m));
}

void LogToMod(const char* m) { LOG("%s", m); }

void Register() {
    using vrkit::Options;
    Options& o = Options::Get();
    if (!o.All().empty()) return;
    auto& c = vr::g_config;
    g_vrMode = ModeName(c.vrMode);

    // ---- VR (HFWVR: only what works in Crimson Desert so far; DLSS / foveation / game patches come back when implemented)
    o.AddAction("VR", "Recenter view", [] { xr::RequestRecenter(); },
                "Make the current head position the centre (same as F8).");
    auto& mode = o.AddChoice("VR", "VRMode", "VR mode", &g_vrMode, {"Flat", "Mono", "SyncedSequential"},
                             "Flat: the game on a screen. Mono: head-tracked, same image in both eyes.\n"
                             "Synced Sequential: stereo - each eye rendered by the game with its own camera on two "
                             "consecutive game frames, the game clock held for the second, both sent together (both eyes "
                             "show the same moment; stereo pairs = game fps / 2).",
                             [] { ApplyMode(); });
    mode.choiceLabels = {"Flat screen", "Mono (head-tracked)", "Synced Sequential stereo"};
    o.AddFloat("VR", "RenderScale", "Render resolution", &c.renderScale, 0.f, 2.f, 0.05f, 2,
               "Per-eye resolution in Mono / Synced Sequential, relative to the headset's recommended size (1.00 = 100 %). "
               "Lower = faster, higher = sharper. 0 = keep the game's own resolution. Applied within a second.");
    o.AddFloat("VR", "WorldScale", "World scale", &c.worldScale, 0.1f, 10.f, 0.05f, 2,
               "Meters of game world per meter of head movement and eye separation. Bigger = you feel smaller.");
    o.AddFloat("VR", "FovScale", "Field of view scale", &c.fovScale, 0.5f, 1.5f, 0.05f, 2,
               "Render a wider (or narrower) view than the headset's.");
    o.AddBool("VR", "PositionTracking", "Head position tracking", &c.positionTracking,
              "Off: only head rotation moves the camera (eye separation stays).");

    // ---- Foveated rendering (VRS)
    o.AddBool("Foveation", "FoveatedRendering", "Foveated rendering", &c.foveatedRendering,
              "Shades the edges of each eye image at a lower rate (variable rate shading): faster, the centre stays "
              "sharp. Mono / Synced Sequential only.");
    o.AddFloat("Foveation", "FoveatedInner", "Foveated: full-detail radius", &c.foveatedInner, 0.05f, 2.f, 0.05f, 2,
               "Radius of the full-detail centre, as a fraction of the half height of the eye image.");
    o.AddFloat("Foveation", "FoveatedMiddle", "Foveated: half-rate radius", &c.foveatedMiddle, 0.05f, 3.f, 0.05f, 2,
               "Out to this radius shading is at half rate (2x2); beyond it the outer rate below.");
    static std::string s_outer;
    s_outer = c.foveatedOuterRate ? "4x4" : "2x2";
    auto& orate = o.AddChoice("Foveation", "FoveatedOuterRate", "Foveated: outer rate", &s_outer, {"2x2", "4x4"},
                              "Shading rate at the edges: 2x2 (one shade per 4 pixels) or 4x4 (one per 16, fastest).",
                              [] { vr::g_config.foveatedOuterRate = s_outer == "4x4" ? 1 : 0; });
    orate.choiceLabels = {"2x2 (softer)", "4x4 (fastest)"};

    // ---- DLSS and image sharpness
    // User Nov 25: no DLSS quality choice here - the game's own DLSS setting is used (a stale one overrode it).
    static std::string s_preset;
    {
        static const int kVals[] = {0, 3, 4, 5, 6, 10, 11, 12, 13};
        static const char* kNames[] = {"Default", "C", "D", "E", "F", "J", "K", "L", "M"};
        s_preset = "Default";
        for (int i = 0; i < 9; ++i) if (c.dlssPreset == kVals[i]) s_preset = kNames[i];
    }
    auto& dp = o.AddChoice("DLSS", "DlssPreset", "DLSS model", &s_preset, {"Default", "C", "D", "E", "F", "J", "K", "L", "M"},
                           "DLSS model (preset). Default = the game's / driver's choice. The game ships DLSS 3.5 (C, D, F); "
                           "E needs DLSS 3.7+, J / K (transformer) 310.1+, L / M 310.4+ (e.g. the NVIDIA app's DLSS "
                           "override). A model the loaded DLL does not have is ignored (see hfwvr.log). Applied immediately.",
                           [] {
                               static const int kVals[] = {0, 3, 4, 5, 6, 10, 11, 12, 13};
                               static const char* kNames[] = {"Default", "C", "D", "E", "F", "J", "K", "L", "M"};
                               vr::g_config.dlssPreset = 0;
                               for (int i = 0; i < 9; ++i) if (s_preset == kNames[i]) vr::g_config.dlssPreset = kVals[i];
                               vr::ApplyFoveatedDlss();
                               sl_hooks::ReapplyDlssOptions();
                           });
    dp.choiceLabels = {"Default", "C", "D", "E (DLSS 3.7+)", "F", "J (310+)", "K (310+)", "L (DLSS 4.5)", "M (DLSS 4.5)"};
    static std::string s_mv;
    s_mv = c.motionRebuild >= 4 ? "Wind" : c.motionRebuild == 3 ? "Full" : c.motionRebuild == 2 ? "Basic" : "Off";
    auto& mvc = o.AddChoice("DLSS", "MotionRebuild", "Stereo motion vector fix", &s_mv, {"Wind", "Full", "Basic", "Off"},
                            "Synced Sequential stereo renders left and right on consecutive game frames, so the game's motion vectors "
                            "point to the other eye. The fix rebuilds them per eye so DLSS blends each eye with its own "
                            "previous frame (sharper, less ghosting). Full also keeps moving characters right in the "
                            "second eye. Full + wind also adds the motion of things the game animates every rendered frame (grass and leaves in the wind) from both eyes' frames. Off: the game's vectors (for comparison).",
                            [] { vr::g_config.motionRebuild = s_mv == "Wind" ? 4 : s_mv == "Full" ? 3 : s_mv == "Basic" ? 2 : 0; });
    mvc.choiceLabels = {"Full + wind (recommended)", "Full", "Basic", "Off (game vectors)"};
    o.AddBool("Foveation", "FoveatedDlss", "Foveated DLSS", &c.foveatedDlss,
              "DLSS only on the centre of each eye; the edges get the game's render image (smoothed by a light TAA). "
              "Faster, the centre stays as sharp as before. Needs DLSS on in the game.",
              [] { vr::ApplyFoveatedDlss(); });
    o.AddFloat("Foveation", "FoveatedDlssSize", "Foveated DLSS: centre size", &c.foveatedDlssSize, 0.2f, 1.f, 0.05f, 2,
               "Size of the DLSS centre as a fraction of the eye image (0.60 = 60 % wide and high).",
               [] { vr::ApplyFoveatedDlss(); });
    o.AddBool("Foveation", "FoveatedDlssTaa", "Foveated DLSS: smooth the edges", &c.foveatedDlssTaa,
              "On: the edges are stabilised with a light TAA (less shimmer). Off: plain upscale (cheaper).",
              [] { vr::ApplyFoveatedDlss(); });
    o.AddFloat("DLSS", "LumaSharpen", "Sharpening (LumaSharpen)", &c.lumaSharpen, 0.f, 3.f, 0.05f, 2,
               "Sharpens the image sent to the headset (luma only, like ReShade's LumaSharpen). 0 = off; 0.3 - 0.8 is a "
               "good range. Works with or without DLSS.");

    // ---- Frame pacing (HFW 0.22, user: judder moving the head)
    static std::string s_pacing, s_pairRate;
    s_pacing = c.xrPacing ? "Headset" : "Game";
    s_pairRate = c.stereoPairRate == 2 ? "Half" : c.stereoPairRate == 3 ? "Third" : "Off";
    auto& pc = o.AddChoice("VR", "XrPacing", "Headset pacing", &s_pacing, {"Headset", "Game"},
                           "Headset: every headset refresh shows the newest stereo pair with the head pose it was drawn "
                           "with (smooth head motion). Game: one headset frame per stereo pair (old behaviour).",
                           [] { vr::g_config.xrPacing = s_pacing == "Game" ? 0 : 1; });
    pc.choiceLabels = {"Headset rate (recommended)", "Game rate"};
    auto& prc = o.AddChoice("VR", "StereoPairRate", "Stereo pair rate", &s_pairRate, {"Off", "Half", "Third"},
                            "Steady pacing: Half = one stereo pair every 2 headset refreshes (45/s at 90 Hz, the game "
                            "must reach 90 fps - lower the render scale if it doesn't), Third = every 3 (30/s, game at "
                            "60 fps). Moving characters judder less at a steady rate. Off: as fast as the game runs.",
                            [] { vr::g_config.stereoPairRate = s_pairRate == "Half" ? 2 : s_pairRate == "Third" ? 3 : 0; });
    prc.choiceLabels = {"Off (unlimited)", "Half refresh (45 at 90 Hz)", "Third refresh (30 at 90 Hz)"};

    // ---- HFW 0.31: first-person camera (Nexus "True FirstPerson" table logic)
    // HFW 0.32 (user): only first person (the table's "Immersive") and third person; Natural removed.
    s_fp = c.firstPerson ? "On" : "Off";
    auto& fpo = o.AddChoice("VR", "FirstPerson", "Camera", &s_fp, {"Off", "On"},
                            "First person: the camera inside Aloy's head; its height follows her animation (crouching "
                            "lowers it). Third person: the game's normal camera, exactly as before. Switches at once.",
                            [] { vr::g_config.firstPerson = s_fp == "On" ? 2 : 0; });
    fpo.choiceLabels = {"Third person", "First person"};
    static std::string s_fpKey;
    static const char* const kFpKeys[] = {"None", "R3", "L3", "RightA", "RightB", "LeftA", "LeftB"};
    s_fpKey = kFpKeys[std::clamp(c.firstPersonHotkey, 0, 6)];
    auto& fpk = o.AddChoice("VR", "FirstPersonHotkey", "Camera toggle: Shift +", &s_fpKey,
                            {"None", "R3", "L3", "RightA", "RightB", "LeftA", "LeftB"},
                            "Motion controllers: hold Shift (Index: touch the left trackpad; Touch: thumb on the left thumb "
                            "rest) and press this button to switch between first and third person. The button press is "
                            "not passed to the game while you do that.",
                            [] {
                                for (int i = 0; i < 7; ++i)
                                    if (s_fpKey == kFpKeys[i]) vr::g_config.firstPersonHotkey = i;
                            });
    fpk.choiceLabels = {"None", "Right stick click (R3)", "Left stick click (L3)", "Right A button", "Right B button",
                        "Left A button", "Left B button"};

    // ---- Head aim
    // HFW 0.27: one choice per mode (user: aim and Focus picked separately): Right stick / Head / Right controller
    static std::string s_aimWith, s_focusWith;
    auto withText = [](int v) { return std::string(v == 2 ? "Controller" : v == 1 ? "Head" : "Stick"); };
    auto withVal = [](const std::string& t) { return t == "Controller" ? 2 : t == "Head" ? 1 : 0; };
    s_aimWith = withText(c.headAim ? c.headAimSource + 1 : 0);
    s_focusWith = withText(c.focusWith);
    auto& aw = o.AddChoice("VR", "AimWith", "Bow aim with", &s_aimWith, {"Stick", "Head", "Controller"},
                           "What points the bow while it is drawn. Right stick: the game's own aiming. Head: where you look. "
                           "Right controller: where the RIGHT motion controller points. With Head / Controller the view stays "
                           "on your head and the crosshair follows; the right stick still turns on top.",
                           [withVal] { const int v = withVal(s_aimWith); vr::g_config.headAim = v != 0; if (v) vr::g_config.headAimSource = v - 1; });
    aw.choiceLabels = {"Right stick", "Head", "Right controller"};
    auto& fw = o.AddChoice("VR", "FocusWith", "Focus look with", &s_focusWith, {"Stick", "Head", "Controller"},
                           "What moves the Focus scanner's view (holding R3): Right stick = the game's own; Head = where you "
                           "look; Right controller = where the RIGHT motion controller points.",
                           [withVal] { vr::g_config.focusWith = withVal(s_focusWith); });
    fw.choiceLabels = {"Right stick", "Head", "Right controller"};
    o.AddFloat("VR", "AimConvergeDistance", "Crosshair distance match (m)", &c.aimConvergeDistance, 0.f, 60.f, 2.5f, 1,
               "The game shoots from its camera behind Aloy, your view stays put, so far off centre the shots land a bit "
               "toward the middle. The crosshair is moved to where the shots land for targets this far away. 0 = off.");
    o.AddBool("VR", "MotionControllers", "Motion controllers as gamepad", &c.motionControllers,
              "Use the VR controllers as the game's gamepad (button layout: pages Controls / Controls (shift) / Controller, "
              "or hfwvr_controller_map.txt). Takes effect after restarting the game.");



    o.AddFloat("Screen", "ScreenDistance", "Screen distance (m)", &c.screenDistance, 0.5f, 20.f, 0.1f, 1,
               "How far away the virtual screen is (applied at the next recenter).", [] { xr::RequestRecenter(); });
    o.AddFloat("Screen", "ScreenWidth", "Screen width (m)", &c.screenWidth, 0.5f, 30.f, 0.1f, 1,
               "Width of the virtual screen.");
    o.AddFloat("Screen", "ScreenVerticalOffset", "Screen height offset (m)", &c.screenVerticalOffset, -3.f, 3.f, 0.05f, 2,
               "Moves the screen up or down (applied at the next recenter).", [] { xr::RequestRecenter(); });
    o.AddBool("Screen", "HudLayer", "HUD on its own panel", &c.hudLayer,
              "The game's HUD (and its menus) float on a panel in front of you instead of being painted into the 3D view.");
    o.AddFloat("Screen", "HudDistance", "HUD distance (m)", &c.hudDistance, 0.3f, 10.f, 0.1f, 1,
               "How far away the HUD panel floats.");
    o.AddFloat("Screen", "HudWidth", "HUD width (m)", &c.hudWidth, 0.2f, 10.f, 0.05f, 2, "Width of the HUD panel.");
    o.AddFloat("Screen", "HudHeight", "HUD height offset (m)", &c.hudHeight, -3.f, 3.f, 0.05f, 2,
               "Moves the HUD panel up or down.");
    o.AddFloat("Screen", "HudAimDistance", "HUD distance while aiming (m)", &c.hudAimDistance, 0.3f, 100.f, 0.5f, 1,
               "While aiming a bow with head aim, the HUD follows your view, centred on the aim, at this distance - far "
               "away so the crosshair is not seen double when you aim at something distant.");
    o.AddFloat("Screen", "HudAimSize", "HUD size while aiming", &c.hudAimSize, 0.2f, 5.f, 0.05f, 2,
               "Size of the HUD while aiming, relative to its normal apparent size (1 = looks as large as normally; "
               "it is scaled up with the distance).");
    static std::string s_hudAnchor;
    s_hudAnchor = c.hudAnchor ? "World" : "Head";
    auto& ha = o.AddChoice("Screen", "HudAnchor", "HUD anchor", &s_hudAnchor, {"Head", "World"},
                           "Head: the HUD panel follows your view. World: it stays in place in the room, in front of where "
                           "you faced at the last recenter (F8 / Recenter view moves it in front of you again).",
                           [] { vr::g_config.hudAnchor = s_hudAnchor == "World" ? 1 : 0; });
    ha.choiceLabels = {"Follows head", "Fixed in room"};

    // ---- Menu panel placement (vrkit): MenuDistance / MenuWidth / MenuOffsetY / MenuAnchor
    vrkit::menu::AddPlacementOptions(o, g_place, "Menu");

    // HFW 0.35 (user): tabs VR / Performance (DLSS + Foveation groups) / Game (camera, aiming, controllers) /
    // HUD (Game + Mod Menu groups). The rows above are moved here into that order, with group headings.
    {
        auto& v = o.All();
        auto group = [](const vrkit::Option& x) -> std::pair<std::string, std::string> {   // page, group heading
            static const char* kGameKeys[] = {"FirstPerson", "FirstPersonHotkey", "AimWith", "FocusWith",
                                              "AimConvergeDistance", "MotionControllers"};
            if (x.page == "VR") {
                for (const char* k : kGameKeys) if (x.key == k) return {"Game", ""};
                return {"VR", ""};
            }
            if (x.page == "DLSS") return {"Performance", "DLSS"};
            if (x.page == "Foveation") return {"Performance", "FOVEATION"};
            if (x.page == "Screen") return {"HUD", "GAME"};
            if (x.page == "Menu") return {"HUD", "MOD MENU"};
            return {x.page, ""};
        };
        const std::pair<std::string, std::string> order[] = {
            {"VR", ""}, {"Performance", "DLSS"}, {"Performance", "FOVEATION"}, {"Game", ""},
            {"HUD", "GAME"}, {"HUD", "MOD MENU"}};
        static const char* kHelp[] = {"", "DLSS model, motion vector fix and sharpening.",
                                      "Lower shading / upscaling quality at the edges of each eye for speed.", "",
                                      "The game's HUD panel and the virtual screen (menus, cutscenes on screen).",
                                      "Where this menu appears."};
        std::vector<vrkit::Option> out;
        for (int gi = 0; gi < 6; ++gi) {
            bool any = false;
            for (auto& x : v)
                if (group(x) == order[gi]) {
                    if (!any && !order[gi].second.empty()) {
                        vrkit::Option h;
                        h.page = order[gi].first;
                        h.label = order[gi].second;
                        h.help = kHelp[gi];
                        h.type = vrkit::OptType::Action;
                        out.push_back(h);
                    }
                    any = true;
                    vrkit::Option y = x;
                    y.page = order[gi].first;
                    out.push_back(y);
                }
        }
        for (auto& x : v) {   // anything not covered (none expected)
            bool covered = false;
            for (auto& g : order) if (group(x) == g) covered = true;
            if (!covered) out.push_back(x);
        }
        v = std::move(out);
    }

}

// HFW 0.36 (user): all pages / rows / current values / help as text, next to the menu screenshots
void DumpSettingsText() {
    const std::wstring dir = vr::g_gameDir + L"\\hfwvr_menu_dump";
    CreateDirectoryW(dir.c_str(), nullptr);
    FILE* f = _wfopen((dir + L"\\settings.md").c_str(), L"wb");
    if (!f) { LOG("menu dump: cannot write settings.md"); return; }
    auto& o = vrkit::Options::Get();
    SYSTEMTIME t; GetLocalTime(&t);
    fprintf(f, "# Horizon Forbidden West VR %s - menu settings (%04d-%02d-%02d %02d:%02d)\n", HFWVR_VERSION, t.wYear, t.wMonth,
            t.wDay, t.wHour, t.wMinute);
    for (const std::string& page : o.Pages()) {
        fprintf(f, "\n## %s\n\n| Setting | Value | Config key | Help |\n|---|---|---|---|\n", page.c_str());
        for (auto& x : o.All()) {
            if (x.page != page) continue;
            const bool shown = !x.visible || x.visible();
            std::string help = x.help;
            for (char& ch : help) if (ch == '\n' || ch == '|') ch = ' ';
            std::string label = x.label + (shown ? "" : " (hidden now)");
            const bool heading = x.type == vrkit::OptType::Action && !(x.onChange || x.onActivate);
            if (heading) { fprintf(f, "| **%s** | | | %s |\n", label.c_str(), help.c_str()); continue; }
            const std::string v = x.type == vrkit::OptType::Action ? "(action)" : o.DisplayText(x);
            fprintf(f, "| %s | %s | %s | %s |\n", label.c_str(), v.c_str(), x.key.c_str(), help.c_str());
        }
    }
    fclose(f);
    LOG("menu dump: settings.md written");
}

// HFW 0.32 (user): Debug page = the vrkit recorder ("Record 30 seconds video" ...) + frame capture + verbose log.
// Registered after the controller pages so it is the last tab.
void RegisterDebug() {
    auto& o = vrkit::Options::Get();
    // HFW 0.33 (user): only the one row - fixed H.264, 30 s, no recorder settings in the menu.
    o.AddAction("Debug", "Record 30 seconds video", [] {
            if (vrkit::record::IsRecording()) return;
            vrkit::menu::core::SetOpen(false);   // record the game, not the menu
            vrkit::record::RecordClip(30, [] { vrkit::menu::core::SetOpen(true); });
        },
        "Closes this menu, records what the headset shows (both eyes) for 30 seconds, then opens the menu again.\n"
        "Files: <game folder>\\hfwvr_recordings\\rec_<date>_<time>.mp4 + .csv + .json. Send all three with the log.")
        .visible = [] { return !vrkit::record::IsRecording(); };
    o.AddAction("Debug", "Stop recording", [] { vrkit::record::Stop(); }, "Stops and saves the running recording.")
        .visible = [] { return vrkit::record::IsRecording(); };
    o.AddAction("Debug", "Capture 4 frames (in 5 s)", [] { xr::RequestShotBurst(5000); },
                "Saves the next 4 frames sent to the headset as xrshot_N.bmp in the game folder, 5 seconds after you "
                "press it: close the menu and hold still. For bug reports.");
    o.AddBool("Debug", "VerboseLog", "Verbose log", &vr::g_config.verboseLog, "More detail in hfwvr.log.");
    o.AddAction("Debug", "Save menu screenshots + settings", [] { DumpSettingsText(); xr::StartMenuDump(); },
                "Saves a picture of every menu page (long pages twice: top and end) and a text list of all settings with\n"
                "their current values to <game folder>\\hfwvr_menu_dump\\. Keep the menu open for a few seconds.");

    // HFW 0.36 (user, plant spikes in first person, Native only): switch the four things that differ between the eyes,
    // one at a time. Not saved - every start is back to normal.
    o.AddAction("Debug", "STEREO TESTS (NOT SAVED)", nullptr,
                "For the plant spikes: stand where they happen, then turn ONE of these off at a time and look again.\n"
                "They reset when the game restarts.");
    static bool s_hold = true, s_ipd = true, s_camSync = true, s_mv = true;
    static int s_mvSaved = 4;
    o.AddBool("Debug", "", "Right eye: game clock held", &s_hold,
              "On (normal): the right-eye frame shows the same moment as the left (game time does not advance).\n"
              "Off: the right-eye frame gets its own game time step.",
              [] { stereo_render::SetClockHold(s_hold); });
    o.AddBool("Debug", "", "Eye distance", &s_ipd,
              "On (normal): each eye has its own position. Off: both eyes at the head centre (flat 3D, test only).",
              [] { vr::g_config.ipdScale = s_ipd ? 1.f : 0.f; LOG("cam: stereo test: eye distance %d", (int)s_ipd); });
    o.AddBool("Debug", "", "Right eye: copy left camera", &s_camSync,
              "On (normal): the right-eye frame starts from the left frame's game camera.\n"
              "Off: the game updates its camera again for the right-eye frame.",
              [] { hfw_cam::SetCameraSync(s_camSync); });
    o.AddBool("Debug", "", "Stereo motion vector fix", &s_mv,
              "On: as set on the Performance page. Off: the game's own motion vectors (test only).",
              [] {
                  if (!s_mv) { s_mvSaved = vr::g_config.motionRebuild ? vr::g_config.motionRebuild : 4; vr::g_config.motionRebuild = 0; }
                  else vr::g_config.motionRebuild = s_mvSaved;
                  LOG("sl: stereo test: motion vector fix %d", vr::g_config.motionRebuild);
              });
}

}  // namespace

bool Init(ID3D12Device* dev, int framesInFlight) {
    vrkit::SetLog(&LogToMod);
    g_place.distance = vr::g_config.menuDistance;
    g_place.width = vr::g_config.menuWidth;
    g_place.offsetY = vr::g_config.menuOffsetY;
    g_place.anchor = vr::g_config.menuAnchor;
    Register();
    vrpad::menu::Register();  // HFW 0.23: Controls / Controls (shift) / Controller pages (motion controllers)
    RegisterDebug();          // HFW 0.32
    vrkit::menu::Settings s;
    s.title = "Horizon Forbidden West VR " HFWVR_VERSION;
    if (vr::g_config.menuStyle) {   // HFW 0.26: styled after the game's UI (dark glass, warm text, amber highlight)
        vrkit::menu::Theme& t = s.theme;
        t.enabled = true;
        t.bodyTtf = hfw_fonts::kBody; t.bodyTtfSize = hfw_fonts::kBodySize;
        t.boldTtf = hfw_fonts::kBold; t.boldTtfSize = hfw_fonts::kBoldSize;
        t.headTtf = hfw_fonts::kHead; t.headTtfSize = hfw_fonts::kHeadSize;
        t.titleMain = "HORIZON FORBIDDEN WEST"; t.titleAccent = "VR"; t.titleSub = HFWVR_VERSION;
    }
    s.configPath = vr::g_gameDir + L"\\hfwvr_config.txt";
    s.statusLine = [] {
        char b[320];
        snprintf(b, sizeof(b), "%s   %u fps   %s   HUD %s   head aim %s", ModeName(vr::g_config.vrMode), xr::VrFramesPerSecond(),
                 render_size::Status(), vr::g_config.hudLayer ? "panel" : "in view", hfw_aim::Status());
        std::string s(b);
        if (vrkit::record::IsRecording()) s += "   " + vrkit::record::StatusText();
        return s;
    };
    return vrkit::menu12::Init(dev, framesInFlight, s);
}

const vrkit::menu::Placement& Placement() { return g_place; }

}  // namespace menu_options
