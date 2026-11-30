// vrkit recorder - "Record" rows for the vrkit settings menu. Compile this only in mods that use vrkit's menu
// (vrkit_options). Call once after record::Init and before menu::Init (any page; the convention is "Debug"):
//     vrkit::record::RegisterMenuPage("Debug");
// and add record::StatusText() to the menu's status line if you like.
//
// Main use (all games): "Record 30 seconds video" [run] -> the menu closes, the headset view is recorded for
// RecordClipSec seconds into <recordings>\rec_<time>.mp4 (+ .csv / .json), then the menu opens again.
#include "vrkit_record.h"
#include "vrkit_options.h"
#include "vrkit_menu_core.h"
#include <string>

namespace vrkit { namespace record {

static std::string g_clipLabel;

void RegisterMenuPage(const char* page) {
    auto& o = Options::Get();
    Settings& s = Config();
    g_clipLabel = "Record " + std::to_string(s.clipSec) + " seconds video";
    o.AddAction(page, g_clipLabel.c_str(), [] {
            if (IsRecording()) return;
            menu::core::SetOpen(false);                                  // record the game, not the menu
            RecordClip(Config().clipSec, [] { menu::core::SetOpen(true); });
        },
        "Closes this menu, records what the headset shows (both eyes) for RecordClipSec seconds into the recordings\n"
        "folder (MP4 + .csv + .json), then opens the menu again. Use it to show a problem that happens in motion.")
        .visible = [] { return !IsRecording(); };
    o.AddAction(page, "Stop recording", [] { Stop(); }, "Stops and saves the running recording. Ctrl+F12.")
        .visible = [] { return IsRecording(); };
    o.AddAction(page, "Save instant replay", [] { SaveReplay(); },
                "Saves the last seconds you just saw (RecordReplaySec) to replay_<time>.mp4. Ctrl+F11.")
        .visible = [] { return Config().replaySec > 0; };
    o.AddInt(page, "RecordClipSec", "Video length (s)", &s.clipSec, 5, 300, 5,
             "Length of 'Record ... seconds video' (the row's name updates after a restart).");
    o.AddBool(page, "RecordEnable", "Recorder", &s.enable, "Master switch for recording.", [] { SettingsChanged(); });
    o.AddInt(page, "RecordReplaySec", "Instant replay (s)", &s.replaySec, 0, 120, 5,
             "Optional: keep the last seconds in memory for 'Save instant replay' (Ctrl+F11). 0 = off: the encoder only\n"
             "runs while recording (no cost the rest of the time).", [] { SettingsChanged(); });
    auto& c = o.AddChoice(page, "RecordCodec", "Codec", &s.codec, {"hevc", "h264"},
                          "HEVC: smaller files, plays in VLC / most players. H.264: plays everywhere, width limit 4096.", [] { SettingsChanged(); });
    c.choiceLabels = {"HEVC", "H.264"};
    o.AddInt(page, "RecordEyeHeight", "Eye height (px)", &s.eyeHeight, 480, 4096, 80,
             "Each eye is scaled to this height in the video (aspect kept).", [] { SettingsChanged(); });
    o.AddInt(page, "RecordBitrateMbps", "Bitrate (Mbit/s)", &s.bitrateMbps, 5, 150, 5,
             "Video bitrate. 25 is plenty at 1600 px per eye.", [] { SettingsChanged(); });
    o.AddBool(page, "RecordHud", "Include HUD / menu", &s.hud, "Draw the HUD and menu panels into the video (approximate placement).");
}

} } // namespace vrkit::record
