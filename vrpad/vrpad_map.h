// vrpad - VR motion controllers -> one XInput gamepad, configured by a text file (and the vrkit menu).
// vrpad_map: the mapping engine. Pure C++ (no Windows / OpenXR), unit-tested natively.
//
// File format (one rule per line, '#' comments):
//     [profile:][shift.]hand.input = OUTPUT[, OUTPUT...]
//     setting = value
//   profile  index | touch | vive | wmr | simple   (optional; if the file has any rule for the active controller
//            profile, ONLY that profile's rules are used, otherwise the rules without a prefix)
//   shift.   rule only active while an input mapped to SHIFT is held; a stick / pad / button with shift rules
//            then uses only its shift rules
//   hand     left | right
//   input    thumbstick (whole) | thumbstick.x | .y | .up | .down | .left | .right | thumbstick.click
//            trackpad (whole)   | trackpad.x | .y | .up | .down | .left | .right (while touched)
//            trackpad.click (force / click) | trackpad.touch
//            a (lower face button: Index A, Touch A / X) | b (upper: Index B, Touch B / Y) | menu
//            trigger | grip | thumbrest.touch
//   OUTPUT   A B X Y LB RB LT RT L3 R3 START BACK DPAD_UP DPAD_DOWN DPAD_LEFT DPAD_RIGHT
//            LS RS (whole stick) | LS.x LS.y RS.x RS.y (one axis) | SHIFT | NONE
//            KEY_<name>: a keyboard key, held while the input is (KEY_F5 KEY_M KEY_ESC KEY_LCTRL KEY_NUM1 ...,
//            or any Windows virtual-key code: KEY_0x7A). Buttons / directions / trigger / grip only.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace vrpad {

enum class Profile : uint8_t { Unknown, Index, Touch, Vive, WMR, Simple };
const char* ProfileName(Profile p);                 // "index", "touch", ...
Profile ProfileFromPath(const char* interactionProfilePath);   // "/interaction_profiles/valve/index_controller" -> Index

// Physical inputs of one hand (what the controller has; missing ones stay 0 / false).
struct HandIn {
    float sx = 0, sy = 0;        // thumbstick -1..1 (y up)
    bool sclick = false;
    float px = 0, py = 0;        // trackpad position -1..1
    float padClick = 0;          // trackpad force (Index) or click 0/1 (Vive, WMR)
    bool padTouch = false;
    bool a = false, b = false, menu = false;
    float trigger = 0;           // 0..1
    float grip = 0;              // 0..1: Index squeeze force, Touch squeeze value, Vive / WMR click
    bool thumbrest = false;
};
struct PhysIn {
    HandIn h[2];  // 0 = left, 1 = right
};

// XInput gamepad (same bits / ranges as XINPUT_GAMEPAD).
struct PadOut {
    uint16_t buttons = 0;
    uint8_t lt = 0, rt = 0;
    int16_t lx = 0, ly = 0, rx = 0, ry = 0;
    uint64_t keys[4] = {0, 0, 0, 0};  // keyboard keys held (bit = virtual-key code 0..255)
    bool Key(int vk) const { return (keys[(vk >> 6) & 3] >> (vk & 63)) & 1; }
    void SetKey(int vk) { keys[(vk >> 6) & 3] |= 1ull << (vk & 63); }
    bool AnyKey() const { return keys[0] | keys[1] | keys[2] | keys[3]; }
    bool operator==(const PadOut& o) const {
        return buttons == o.buttons && lt == o.lt && rt == o.rt && lx == o.lx && ly == o.ly && rx == o.rx && ry == o.ry &&
               keys[0] == o.keys[0] && keys[1] == o.keys[1] && keys[2] == o.keys[2] && keys[3] == o.keys[3];
    }
    bool operator!=(const PadOut& o) const { return !(*this == o); }
};

struct Settings {
    float gripOn = 0.30f, gripOff = 0.15f;  // grip as a button
    float padOn = 0.45f, padOff = 0.25f;    // trackpad click (force; a real click is 0 / 1)
    float trigOn = 0.50f, trigOff = 0.40f;  // trigger as a button
    float dirOn = 0.60f, dirOff = 0.40f;    // stick / pad direction as a button
    float deadzone = 0.0f;                  // stick / pad passthrough deadzone (0 = the game's own)
    bool hapticGrip = true, hapticPad = true;
    float hapticStrength = 0.25f;           // 0..1
    int hapticMs = 12;
};

struct Events {  // edges this update (haptic clicks: press = on, release = off, as in Mass Effect Andromeda's vrpad)
    bool gripOn[2] = {false, false};
    bool padOn[2] = {false, false};
    bool gripOff[2] = {false, false};
    bool padOff[2] = {false, false};
};

// Controls (per hand).
enum Ctl : uint8_t {
    STICK, STICK_X, STICK_Y, STICK_UP, STICK_DOWN, STICK_LEFT, STICK_RIGHT, STICK_CLICK,
    PAD, PAD_X, PAD_Y, PAD_UP, PAD_DOWN, PAD_LEFT, PAD_RIGHT, PAD_CLICK, PAD_TOUCH,
    BTN_A, BTN_B, BTN_MENU, TRIGGER, GRIP, THUMBREST, CTL_COUNT
};
enum OutKind : uint8_t { O_BUTTON, O_LT, O_RT, O_LS, O_RS, O_LSX, O_LSY, O_RSX, O_RSY, O_SHIFT, O_NONE, O_KEY };

struct Rule {
    Profile profile;  // Unknown = no prefix (generic)
    bool shift;
    uint8_t hand;     // 0 left, 1 right
    Ctl ctl;
    OutKind kind;
    uint16_t bit;     // O_BUTTON: XInput bit; O_KEY: virtual-key code
};

// The outputs the menu shows, in order (one row each, normal and shift layer).
struct OutputInfo {
    const char* name;   // as in the file ("A", "LS.x", "SHIFT")
    const char* label;  // as in the menu ("A", "Left stick X")
    OutKind kind;
    uint16_t bit;
};
const std::vector<OutputInfo>& Outputs();
// Inputs that fit an output, as file tokens ("right.a", "left.thumbstick.up"...), first entry "none".
std::vector<std::string> InputsFor(const OutputInfo& o);
std::string KeyName(int vk);                    // 0x74 -> "F5", unnamed -> "0x.."
std::string InputToken(uint8_t hand, Ctl c);    // "right.a"
bool ParseInputToken(const std::string& token, uint8_t& hand, Ctl& c);   // "right.a" -> hand 1, BTN_A
// Raw state of one input without hysteresis (press-to-assign): digital inputs by the "on" thresholds,
// vectors / axes by magnitude 0..1.
bool InputPressed(const PhysIn& in, uint8_t hand, Ctl c, const Settings& s);
float InputMagnitude(const PhysIn& in, uint8_t hand, Ctl c);

class Mapper {
public:
    // Parses the file. Returns false only if no usable rule was found; problems go to `messages` ("line N: ...").
    bool Load(const std::string& text, std::vector<std::string>& messages);
    void SetProfile(Profile p);               // active controller profile (chooses the rule set)
    Profile profile() const { return profile_; }
    Profile ruleSet() const { return set_; }  // Unknown = the generic rules are in use
    void Update(const PhysIn& in, PadOut& out, Events& ev);
    size_t RuleCount() const { return rules_.size(); }
    size_t ActiveRuleCount() const;
    const Settings& settings() const { return st_; }
    Settings& settings() { return st_; }
    bool shiftActive() const { return shift_; }
    std::string Describe(const PhysIn& in, const PadOut& out) const;   // "R.a L.grip | out: A LB"

    // Menu editing (on the active rule set). Binding = the first input bound to that output ("none" if none).
    std::string Binding(const OutputInfo& o, bool shift) const;
    void SetBinding(const OutputInfo& o, bool shift, const std::string& inputToken);   // replaces all inputs of it
    // The whole file: `headerComments` first (kept from the loaded file), then rules grouped per set, then settings.
    std::string Serialize() const;

    const std::vector<Rule>& rules() const { return rules_; }

private:
    std::vector<Rule> rules_;
    Settings st_;
    std::string header_;
    Profile profile_ = Profile::Unknown, set_ = Profile::Unknown;
    bool gripD_[2] = {}, padD_[2] = {}, trigD_[2] = {}, dir_[2][4] = {}, pdir_[2][4] = {};
    bool shift_ = false;
    void ChooseSet();
    bool Digital(const PhysIn& in, uint8_t hand, Ctl c) const;
    float Analog(const PhysIn& in, uint8_t hand, Ctl c) const;
    void UpdateHysteresis(const PhysIn& in, Events& ev);
};

// A default file for new games (the Starfield / Index layout of 2026-11-16, plus a Touch section).
extern const char* kDefaultMapFile;

}  // namespace vrpad
