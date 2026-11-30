#include "vrpad_vrkit.h"
#include "vrpad.h"

#include <windows.h>
#include <xinput.h>

#include <cstdlib>
#include <deque>
#include <string>
#include <vector>

#include "vrkit_input.h"
#include "vrkit_menu_core.h"
#include "vrkit_options.h"

namespace vrpad { namespace menu {
namespace {

struct Row {
    const OutputInfo* out;
    bool shift;
    size_t optIndex;      // into vrkit::Options::All()
    std::string* value;   // the choice string vrkit shows / edits
};
std::deque<std::string> g_values;  // stable addresses for the choice rows
std::vector<Row> g_rows;
Settings g_ui;
int g_hapticMs = 12;
size_t g_liveIndex = (size_t)-1, g_setIndex = (size_t)-1;
int g_listenRow = -1;
bool g_holdUntilRelease = false;  // after a press-to-assign: the menu ignores input until everything is let go
bool g_registered = false;
std::string g_lastResult;

bool PadSource(_XINPUT_STATE* st) { return MenuPad(st); }

void ApplySettings() {
    g_ui.hapticMs = g_hapticMs;
    if (g_ui.gripOff > g_ui.gripOn) g_ui.gripOff = g_ui.gripOn;
    if (g_ui.padOff > g_ui.padOn) g_ui.padOff = g_ui.padOn;
    if (g_ui.trigOff > g_ui.trigOn) g_ui.trigOff = g_ui.trigOn;
    if (g_ui.dirOff > g_ui.dirOn) g_ui.dirOff = g_ui.dirOn;
    SetSettings(g_ui);
}

void AddRows(const char* page, bool shift) {
    auto& opts = vrkit::Options::Get();
    for (const OutputInfo& o : Outputs()) {
        if (shift && o.kind == O_SHIFT) continue;
        g_values.push_back(GetBinding(o, shift));
        std::string* v = &g_values.back();
        const int rowIdx = (int)g_rows.size();
        auto& opt = opts.AddChoice(page, "", o.label, v, InputsFor(o),
                                   "Left / right: choose the controller input.  A: press the input you want (6 s).");
        opt.onChange = [rowIdx] {
            Row& r = g_rows[rowIdx];
            SetBinding(*r.out, r.shift, *r.value);
        };
        opt.onActivate = [rowIdx] {
            Row& r = g_rows[rowIdx];
            StartListen(*r.out);
            g_listenRow = rowIdx;
            *r.value = "press the input now ...";
        };
        g_rows.push_back(Row{&o, shift, opts.All().size() - 1, v});
    }
}

}  // namespace

void Register() {
    if (g_registered || !Enabled()) return;
    g_registered = true;
    AddRows("Controls", false);
    AddRows("Controls (shift)", true);
    auto& o = vrkit::Options::Get();
    g_ui = GetSettings();
    g_hapticMs = g_ui.hapticMs;
    o.AddAction("Controller", "Live: (no input)", nullptr, "What the controllers do right now, and what the game gets.");
    g_liveIndex = o.All().size() - 1;
    o.AddAction("Controller", "Rules in use: generic", nullptr,
                "The map file can have sections per controller (index: touch: vive: wmr: simple:). Edits go to the set in use.");
    g_setIndex = o.All().size() - 1;
    // HFW 0.34 (user): the grip-force / trackpad-force thresholds and the click vibration are Valve Index settings:
    // shown under an "Index controller" heading, and only while Index controllers are in use.
    auto isIndex = [] { return ActiveProfile() == Profile::Index; };
    o.AddFloat("Controller", "", "Trigger as button at", &g_ui.trigOn, 0.05f, 1.f, 0.05f, 2, "", ApplySettings);
    o.AddFloat("Controller", "", "Stick direction at", &g_ui.dirOn, 0.2f, 1.f, 0.05f, 2, "Stick / pad pushed this far counts as up / down / left / right.", ApplySettings);
    o.AddFloat("Controller", "", "Stick deadzone", &g_ui.deadzone, 0.f, 0.5f, 0.01f, 2, "0 = leave it to the game.", ApplySettings);
    o.AddAction("Controller", "Reset controls to the default", [] {
        ResetToDefault();
        g_ui = GetSettings();
        g_hapticMs = g_ui.hapticMs;
    }, "Replaces the map with the default layout (saved to the map file).");
    o.AddAction("Controller", "Reload the map file", [] {
        ReloadFile();
        g_ui = GetSettings();
        g_hapticMs = g_ui.hapticMs;
    }, "Reads the map file again (edits made in a text editor).");
    // HFW 0.34 (user): Index-only group at the bottom of the page, shown only while Index controllers are in use.
    o.AddAction("Controller", "INDEX CONTROLLER ONLY", nullptr,
                "Valve Index settings: grip squeeze force and trackpad press force thresholds, click vibration.")
        .visible = isIndex;
    o.AddFloat("Controller", "", "  Grip press at (squeeze force)", &g_ui.gripOn, 0.05f, 1.f, 0.05f, 2,
               "The grip counts as pressed when you squeeze harder than this.", ApplySettings).visible = isIndex;
    o.AddFloat("Controller", "", "  Grip release below", &g_ui.gripOff, 0.f, 1.f, 0.05f, 2, "", ApplySettings).visible = isIndex;
    o.AddFloat("Controller", "", "  Trackpad click at (press force)", &g_ui.padOn, 0.05f, 1.f, 0.05f, 2, "", ApplySettings).visible = isIndex;
    o.AddFloat("Controller", "", "  Trackpad release below", &g_ui.padOff, 0.f, 1.f, 0.05f, 2, "", ApplySettings).visible = isIndex;
    o.AddBool("Controller", "", "  Click vibration: grip", &g_ui.hapticGrip, "A short vibration when the grip engages / releases.", ApplySettings)
        .visible = isIndex;
    o.AddBool("Controller", "", "  Click vibration: trackpad", &g_ui.hapticPad, "", ApplySettings).visible = isIndex;
    o.AddFloat("Controller", "", "  Vibration strength", &g_ui.hapticStrength, 0.f, 1.f, 0.05f, 2, "", ApplySettings).visible = isIndex;
    o.AddInt("Controller", "", "  Vibration length (ms)", &g_hapticMs, 1, 100, 1, "", ApplySettings).visible = isIndex;
    vrkit::input::SetPadSource(PadSource);
    vrkit::menu::core::SetInputCapture([] { return Listening() || g_holdUntilRelease; });
}

void Frame() {
    if (!g_registered) return;
    auto& all = vrkit::Options::Get().All();
    const bool open = vrkit::menu::core::IsOpen();
    xinput::SetBlocked(open);
    if (g_listenRow >= 0) {
        std::string tok;
        const int r = PollListen(tok);
        if (r != 0) {
            Row& row = g_rows[g_listenRow];
            if (r > 0) SetBinding(*row.out, row.shift, tok);
            g_listenRow = -1;
            g_holdUntilRelease = true;  // the press that was assigned must not also act in the menu
        }
    }
    if (g_holdUntilRelease) {
        XINPUT_STATE st{};
        const bool any = MenuPad((_XINPUT_STATE*)&st) &&
                         (st.Gamepad.wButtons || st.Gamepad.bLeftTrigger > 40 || st.Gamepad.bRightTrigger > 40 || abs(st.Gamepad.sThumbLX) > 12000 ||
                          abs(st.Gamepad.sThumbLY) > 12000 || abs(st.Gamepad.sThumbRX) > 12000 || abs(st.Gamepad.sThumbRY) > 12000);
        if (!any) g_holdUntilRelease = false;
    }
    if (!open) return;
    // Refresh the rows from vrpad (file reloads, the other controller section, a finished press-to-assign).
    for (size_t i = 0; i < g_rows.size(); ++i)
        if ((int)i != g_listenRow) *g_rows[i].value = GetBinding(*g_rows[i].out, g_rows[i].shift);
    if (g_listenRow >= 0) *g_rows[g_listenRow].value = "press the input now ...";
    if (g_liveIndex < all.size()) all[g_liveIndex].label = "Live: " + LiveText();
    if (g_setIndex < all.size()) all[g_setIndex].label = "Rules in use: " + ActiveSetName();
}

} }  // namespace vrpad::menu
