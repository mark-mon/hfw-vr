#include "vrpad_map.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>

namespace vrpad {

const char* kDefaultMapFile = R"(# vrpad controller map: VR motion controllers -> the gamepad the game sees.
# Edit here or in the in-headset menu (Controls pages). Saved changes are picked up while the game runs.
#
#   [profile:][shift.]hand.input = OUTPUT        e.g.  right.a = A     left.grip = LB     touch:left.menu = START
#
# profile (optional): index touch vive wmr simple. If this file has rules for the controller in use, only those
#   are used; otherwise the rules without a prefix.
# shift.: only while an input mapped to SHIFT is held; that stick / pad / button then uses only its shift rules.
# Inputs (left. / right.):
#   thumbstick  thumbstick.x .y  thumbstick.up .down .left .right  thumbstick.click
#   trackpad    trackpad.x .y    trackpad.up .down .left .right (while touched)  trackpad.click  trackpad.touch
#   a (lower face button: Index A, Touch A / X)   b (upper: Index B, Touch B / Y)   menu
#   trigger   grip (Index: pull force, not finger touch)   thumbrest.touch
# Outputs: A B X Y LB RB LT RT L3 R3 START BACK DPAD_UP DPAD_DOWN DPAD_LEFT DPAD_RIGHT
#          LS RS (whole stick)  LS.x LS.y RS.x RS.y (one axis)  SHIFT  NONE

# ---- all controllers (Valve Index layout)
left.thumbstick        = LS
left.thumbstick.click  = L3
left.a                 = B
left.b                 = Y
left.trigger           = LT
left.grip              = LB
left.trackpad.click    = BACK
left.trackpad.touch    = SHIFT
right.thumbstick.x     = RS.x
right.thumbstick.up    = Y
right.thumbstick.down  = B
right.thumbstick.click = R3
right.a                = A
right.b                = X
right.trackpad.click   = START
right.grip             = RB
right.trigger          = RT
shift.right.thumbstick.up    = DPAD_UP
shift.right.thumbstick.down  = DPAD_DOWN
shift.right.thumbstick.left  = DPAD_LEFT
shift.right.thumbstick.right = DPAD_RIGHT

# ---- Oculus / Meta Touch (no trackpads): menu = START, shift + menu = BACK, thumb rest touch = SHIFT
touch:left.thumbstick        = LS
touch:left.thumbstick.click  = L3
touch:left.a                 = B
touch:left.b                 = Y
touch:left.trigger           = LT
touch:left.grip              = LB
touch:left.menu              = START
touch:shift.left.menu        = BACK
touch:left.thumbrest.touch   = SHIFT
touch:right.thumbstick.x     = RS.x
touch:right.thumbstick.up    = Y
touch:right.thumbstick.down  = B
touch:right.thumbstick.click = R3
touch:right.a                = A
touch:right.b                = X
touch:right.grip             = RB
touch:right.trigger          = RT
touch:shift.right.thumbstick.up    = DPAD_UP
touch:shift.right.thumbstick.down  = DPAD_DOWN
touch:shift.right.thumbstick.left  = DPAD_LEFT
touch:shift.right.thumbstick.right = DPAD_RIGHT

# ---- settings (0..1; "on" engages, below "off" releases)
grip_on          = 0.30
grip_off         = 0.15
trackpad_on      = 0.45
trackpad_off     = 0.25
trigger_on       = 0.50
trigger_off      = 0.40
stick_dir_on     = 0.60
stick_dir_off    = 0.40
deadzone         = 0.00
haptic_grip      = 1
haptic_trackpad  = 1
haptic_strength  = 0.25
haptic_ms        = 12
)";

namespace {

std::string Lower(std::string s) {
    for (char& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}
std::string Trim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
    return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
}

const std::vector<OutputInfo> kOutputs = {
    {"A", "A", O_BUTTON, 0x1000},          {"B", "B", O_BUTTON, 0x2000},
    {"X", "X", O_BUTTON, 0x4000},          {"Y", "Y", O_BUTTON, 0x8000},
    {"LB", "LB (left bumper)", O_BUTTON, 0x0100}, {"RB", "RB (right bumper)", O_BUTTON, 0x0200},
    {"LT", "LT (left trigger)", O_LT, 0},  {"RT", "RT (right trigger)", O_RT, 0},
    {"L3", "L3 (left stick click)", O_BUTTON, 0x0040}, {"R3", "R3 (right stick click)", O_BUTTON, 0x0080},
    {"START", "Start / Menu", O_BUTTON, 0x0010}, {"BACK", "Back / View", O_BUTTON, 0x0020},
    {"DPAD_UP", "D-pad up", O_BUTTON, 0x0001}, {"DPAD_DOWN", "D-pad down", O_BUTTON, 0x0002},
    {"DPAD_LEFT", "D-pad left", O_BUTTON, 0x0004}, {"DPAD_RIGHT", "D-pad right", O_BUTTON, 0x0008},
    {"LS", "Left stick", O_LS, 0},         {"RS", "Right stick", O_RS, 0},
    {"LS.x", "Left stick X only", O_LSX, 0}, {"LS.y", "Left stick Y only", O_LSY, 0},
    {"RS.x", "Right stick X only", O_RSX, 0}, {"RS.y", "Right stick Y only", O_RSY, 0},
    {"SHIFT", "Shift layer (hold)", O_SHIFT, 0},
};
struct OutAlias { const char* name; const char* canon; };
const OutAlias kOutAliases[] = {{"ls_click", "L3"}, {"rs_click", "R3"}, {"menu", "START"}, {"view", "BACK"}, {"select", "BACK"}, {"none", "NONE"}};
const char* kBtnNames[16] = {"DPAD_UP", "DPAD_DOWN", "DPAD_LEFT", "DPAD_RIGHT", "START", "BACK", "L3", "R3",
                             "LB",      "RB",        "?",         "?",          "A",     "B",    "X",  "Y"};

const char* kCtlNames[CTL_COUNT] = {
    "thumbstick", "thumbstick.x", "thumbstick.y", "thumbstick.up", "thumbstick.down", "thumbstick.left", "thumbstick.right",
    "thumbstick.click", "trackpad", "trackpad.x", "trackpad.y", "trackpad.up", "trackpad.down", "trackpad.left", "trackpad.right",
    "trackpad.click", "trackpad.touch", "a", "b", "menu", "trigger", "grip", "thumbrest.touch"};
struct CtlAlias { const char* name; Ctl ctl; };
const CtlAlias kCtlAliases[] = {
    {"stick", STICK}, {"stick.x", STICK_X}, {"stick.y", STICK_Y}, {"stick.up", STICK_UP}, {"stick.down", STICK_DOWN},
    {"stick.left", STICK_LEFT}, {"stick.right", STICK_RIGHT}, {"stick.click", STICK_CLICK}, {"touchpad", PAD},
    {"touchpad.x", PAD_X}, {"touchpad.y", PAD_Y}, {"touchpad.up", PAD_UP}, {"touchpad.down", PAD_DOWN}, {"touchpad.left", PAD_LEFT},
    {"touchpad.right", PAD_RIGHT}, {"touchpad.click", PAD_CLICK}, {"touchpad.touch", PAD_TOUCH}, {"squeeze", GRIP},
    {"x", BTN_A}, {"y", BTN_B}, {"thumbrest", THUMBREST}};

const char* kProfiles[] = {"", "index", "touch", "vive", "wmr", "simple"};

bool IsVector(Ctl c) { return c == STICK || c == PAD; }
bool IsAxis(Ctl c) { return c == STICK_X || c == STICK_Y || c == PAD_X || c == PAD_Y; }
bool IsAnalog(Ctl c) { return c == TRIGGER || c == GRIP; }
// Shift takes over a whole stick (movement), a whole pad (movement) or a single button.
int Group(Ctl c) {
    if (c <= STICK_RIGHT) return 0;
    if (c >= PAD && c <= PAD_RIGHT) return 1;
    return 2 + (int)c;
}
bool AxisOut(OutKind k) { return k == O_LSX || k == O_LSY || k == O_RSX || k == O_RSY; }

bool ParseFloat(const std::string& v, float& out) {
    char* e = nullptr;
    const float f = std::strtof(v.c_str(), &e);
    if (!e || *e || v.empty() || !std::isfinite(f)) return false;
    out = f;
    return true;
}
float Dead(float v, float dz) {
    if (dz <= 0) return v;
    const float a = std::fabs(v);
    if (a <= dz) return 0;
    return std::copysign((a - dz) / (1 - dz), v);
}
int16_t ToShort(float v) { return (int16_t)std::lround(std::clamp(v, -1.0f, 1.0f) * 32767.0f); }

// Parses "[shift.]hand.ctl" (after an optional profile prefix was removed).
bool ParseInput(std::string in, bool& shift, uint8_t& hand, Ctl& ctl) {
    shift = false;
    if (in.rfind("shift.", 0) == 0) { shift = true; in = in.substr(6); }
    if (in.rfind("left.", 0) == 0) { hand = 0; in = in.substr(5); }
    else if (in.rfind("right.", 0) == 0) { hand = 1; in = in.substr(6); }
    else return false;
    for (int c = 0; c < CTL_COUNT; ++c)
        if (in == kCtlNames[c]) { ctl = (Ctl)c; return true; }
    for (auto& a : kCtlAliases)
        if (in == a.name) { ctl = a.ctl; return true; }
    return false;
}
struct KeyEntry { const char* name; uint8_t vk; };
const KeyEntry kKeys[] = {
    {"ESC", 0x1B}, {"ESCAPE", 0x1B}, {"TAB", 0x09}, {"ENTER", 0x0D}, {"RETURN", 0x0D}, {"SPACE", 0x20},
    {"BACKSPACE", 0x08}, {"CAPSLOCK", 0x14}, {"LSHIFT", 0xA0}, {"RSHIFT", 0xA1}, {"LCTRL", 0xA2}, {"RCTRL", 0xA3},
    {"LALT", 0xA4}, {"RALT", 0xA5}, {"UP", 0x26}, {"DOWN", 0x28}, {"LEFT", 0x25}, {"RIGHT", 0x27},
    {"INSERT", 0x2D}, {"DELETE", 0x2E}, {"HOME", 0x24}, {"END", 0x23}, {"PGUP", 0x21}, {"PAGEUP", 0x21},
    {"PGDN", 0x22}, {"PAGEDOWN", 0x22}, {"PRINTSCREEN", 0x2C}, {"PAUSE", 0x13}, {"NUMLOCK", 0x90},
    {"SCROLLLOCK", 0x91}, {"NUMPLUS", 0x6B}, {"NUMMINUS", 0x6D}, {"NUMMULTIPLY", 0x6A}, {"NUMDIVIDE", 0x6F},
    {"NUMDECIMAL", 0x6E}, {"MINUS", 0xBD}, {"EQUALS", 0xBB}, {"LBRACKET", 0xDB}, {"RBRACKET", 0xDD},
    {"SEMICOLON", 0xBA}, {"QUOTE", 0xDE}, {"COMMA", 0xBC}, {"PERIOD", 0xBE}, {"SLASH", 0xBF},
    {"BACKSLASH", 0xDC}, {"GRAVE", 0xC0}, {"TILDE", 0xC0},
};
int ParseKey(const std::string& lowerName) {  // "f5", "m", "num1", "0x7a" (without "key_")
    std::string n;
    for (char ch : lowerName) n += (char)toupper((unsigned char)ch);
    if (n.size() == 1 && ((n[0] >= 'A' && n[0] <= 'Z') || (n[0] >= '0' && n[0] <= '9'))) return n[0];
    if (n.size() >= 2 && n[0] == 'F' && isdigit((unsigned char)n[1])) {
        const int f = atoi(n.c_str() + 1);
        if (f >= 1 && f <= 24 && n.size() <= 3) return 0x70 + f - 1;
    }
    if (n.size() == 4 && n.rfind("NUM", 0) == 0 && isdigit((unsigned char)n[3])) return 0x60 + (n[3] - '0');
    if (n.size() > 2 && n.rfind("0X", 0) == 0) {
        char* e = nullptr;
        const long v = strtol(n.c_str() + 2, &e, 16);
        if (e && !*e && v > 0 && v < 256) return (int)v;
        return -1;
    }
    for (auto& k : kKeys)
        if (n == k.name) return k.vk;
    return -1;
}

const OutputInfo* FindOut(std::string o) {
    if (o.rfind("key_", 0) == 0) {
        const int vk = ParseKey(o.substr(4));
        if (vk < 0) return nullptr;
        thread_local OutputInfo key{"KEY", "keyboard key", O_KEY, 0};
        key.bit = (uint16_t)vk;
        return &key;
    }
    for (auto& a : kOutAliases)
        if (o == a.name) o = Lower(a.canon);
    if (o == "none") { static const OutputInfo none{"NONE", "none", O_NONE, 0}; return &none; }
    for (auto& k : kOutputs)
        if (o == Lower(k.name)) return &k;
    return nullptr;
}
bool Matches(const Rule& r, const OutputInfo& o) { return r.kind == o.kind && (o.kind != O_BUTTON || r.bit == o.bit); }
std::string OutName(const Rule& r) {
    if (r.kind == O_KEY) return "KEY_" + KeyName(r.bit);
    for (auto& k : kOutputs)
        if (Matches(r, k)) return k.name;
    return "NONE";
}

}  // namespace

std::string KeyName(int vk) {
    if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9')) return std::string(1, (char)vk);
    if (vk >= 0x70 && vk <= 0x87) return "F" + std::to_string(vk - 0x6F);
    if (vk >= 0x60 && vk <= 0x69) return "NUM" + std::to_string(vk - 0x60);
    for (auto& k : kKeys)
        if (k.vk == vk) return k.name;
    char b[8];
    snprintf(b, sizeof(b), "0x%02X", vk & 0xFF);
    return b;
}

const char* ProfileName(Profile p) { return (int)p < 6 && (int)p > 0 ? kProfiles[(int)p] : "generic"; }
Profile ProfileFromPath(const char* p) {
    if (!p) return Profile::Unknown;
    if (strstr(p, "valve/index_controller")) return Profile::Index;
    if (strstr(p, "oculus/touch_controller") || strstr(p, "meta/touch")) return Profile::Touch;
    if (strstr(p, "htc/vive_controller")) return Profile::Vive;
    if (strstr(p, "microsoft/motion_controller") || strstr(p, "hp/mixed_reality")) return Profile::WMR;
    if (strstr(p, "khr/simple_controller")) return Profile::Simple;
    return Profile::Unknown;
}
const std::vector<OutputInfo>& Outputs() { return kOutputs; }
std::string InputToken(uint8_t hand, Ctl c) { return std::string(hand ? "right." : "left.") + kCtlNames[c]; }

bool ParseInputToken(const std::string& token, uint8_t& hand, Ctl& c) {
    bool sh;
    return ParseInput(Lower(Trim(token)), sh, hand, c) && !sh;
}

bool InputPressed(const PhysIn& in, uint8_t h, Ctl c, const Settings& s) {
    const HandIn& x = in.h[h];
    const bool padOn = x.padTouch || x.padClick > 0;
    switch (c) {
        case STICK_UP: return x.sy >= s.dirOn && x.sy >= std::fabs(x.sx);
        case STICK_DOWN: return -x.sy >= s.dirOn && -x.sy >= std::fabs(x.sx);
        case STICK_LEFT: return -x.sx >= s.dirOn && -x.sx >= std::fabs(x.sy);
        case STICK_RIGHT: return x.sx >= s.dirOn && x.sx >= std::fabs(x.sy);
        case STICK_CLICK: return x.sclick;
        case PAD_UP: return padOn && x.py >= s.dirOn && x.py >= std::fabs(x.px);
        case PAD_DOWN: return padOn && -x.py >= s.dirOn && -x.py >= std::fabs(x.px);
        case PAD_LEFT: return padOn && -x.px >= s.dirOn && -x.px >= std::fabs(x.py);
        case PAD_RIGHT: return padOn && x.px >= s.dirOn && x.px >= std::fabs(x.py);
        case PAD_CLICK: return x.padClick >= s.padOn;
        case PAD_TOUCH: return x.padTouch;
        case BTN_A: return x.a;
        case BTN_B: return x.b;
        case BTN_MENU: return x.menu;
        case TRIGGER: return x.trigger >= s.trigOn;
        case GRIP: return x.grip >= s.gripOn;
        case THUMBREST: return x.thumbrest;
        default: return false;
    }
}
float InputMagnitude(const PhysIn& in, uint8_t h, Ctl c) {
    const HandIn& x = in.h[h];
    switch (c) {
        case STICK: return std::sqrt(x.sx * x.sx + x.sy * x.sy);
        case STICK_X: return std::fabs(x.sx);
        case STICK_Y: return std::fabs(x.sy);
        case PAD: return (x.padTouch || x.padClick > 0) ? std::sqrt(x.px * x.px + x.py * x.py) : 0.f;
        case PAD_X: return (x.padTouch || x.padClick > 0) ? std::fabs(x.px) : 0.f;
        case PAD_Y: return (x.padTouch || x.padClick > 0) ? std::fabs(x.py) : 0.f;
        default: return 0.f;
    }
}

std::vector<std::string> InputsFor(const OutputInfo& o) {
    std::vector<std::string> v{"none"};
    for (uint8_t h = 0; h < 2; ++h)
        for (int c = 0; c < CTL_COUNT; ++c) {
            const Ctl k = (Ctl)c;
            const bool ok = (o.kind == O_LS || o.kind == O_RS) ? IsVector(k) : AxisOut(o.kind) ? IsAxis(k) : (!IsVector(k) && !IsAxis(k));
            if (ok) v.push_back(InputToken(h, k));
        }
    return v;
}

bool Mapper::Load(const std::string& text, std::vector<std::string>& msgs) {
    rules_.clear();
    st_ = Settings{};
    header_.clear();
    std::istringstream is(text);
    std::string raw;
    int ln = 0;
    bool inHeader = true;
    auto warn = [&](const std::string& m) { msgs.push_back("line " + std::to_string(ln) + ": " + m); };
    while (std::getline(is, raw)) {
        ++ln;
        if (!raw.empty() && raw.back() == '\r') raw.pop_back();
        std::string s = raw;
        if (size_t h = s.find('#'); h != std::string::npos) s.resize(h);
        s = Trim(s);
        if (s.empty()) {
            // Leading comment block (up to the first blank line after a comment) is kept for Serialize.
            if (inHeader) {
                if (Trim(raw).empty() && !header_.empty()) inHeader = false;
                else header_ += raw + "\n";
            }
            continue;
        }
        inHeader = false;
        const size_t eq = s.find('=');
        if (eq == std::string::npos) { warn("no '=': " + s); continue; }
        std::string key = Lower(Trim(s.substr(0, eq))), val = Lower(Trim(s.substr(eq + 1)));
        if (key.empty() || val.empty()) { warn("empty side: " + s); continue; }

        struct FS { const char* k; float* p; } fs[] = {
            {"grip_on", &st_.gripOn}, {"grip_off", &st_.gripOff}, {"trackpad_on", &st_.padOn}, {"trackpad_off", &st_.padOff},
            {"trigger_on", &st_.trigOn}, {"trigger_off", &st_.trigOff}, {"stick_dir_on", &st_.dirOn},
            {"stick_dir_off", &st_.dirOff}, {"deadzone", &st_.deadzone}, {"haptic_strength", &st_.hapticStrength}};
        bool isSetting = false;
        for (auto& f : fs)
            if (key == f.k) {
                isSetting = true;
                float v;
                if (!ParseFloat(val, v) || v < 0 || v > 1) warn(key + ": needs a number 0..1");
                else *f.p = v;
            }
        if (key == "haptic_grip" || key == "haptic_trackpad" || key == "haptic_ms") {
            isSetting = true;
            float v;
            if (!ParseFloat(val, v) || v < 0 || v > 1000) warn(key + ": needs a number");
            else if (key == "haptic_grip") st_.hapticGrip = v != 0;
            else if (key == "haptic_trackpad") st_.hapticPad = v != 0;
            else st_.hapticMs = (int)v;
        }
        if (isSetting) continue;

        Profile prof = Profile::Unknown;
        if (size_t c = key.find(':'); c != std::string::npos) {
            const std::string p = Trim(key.substr(0, c));
            key = Trim(key.substr(c + 1));
            for (int i = 1; i < 6; ++i)
                if (p == kProfiles[i]) prof = (Profile)i;
            if (prof == Profile::Unknown) { warn("unknown controller profile: " + p + " (index touch vive wmr simple)"); continue; }
        }
        bool shift;
        uint8_t hand;
        Ctl c;
        if (!ParseInput(key, shift, hand, c)) { warn("unknown input: " + key); continue; }
        std::stringstream outs(val);
        std::string o;
        while (std::getline(outs, o, ',')) {
            o = Trim(o);
            if (o.empty()) continue;
            const OutputInfo* on = FindOut(o);
            if (!on) { warn("unknown output: " + o); continue; }
            if ((on->kind == O_LS || on->kind == O_RS) && !IsVector(c)) { warn(o + " needs a whole thumbstick / trackpad as input"); continue; }
            if (AxisOut(on->kind) && !IsAxis(c)) { warn(o + " needs a .x or .y input"); continue; }
            if ((IsVector(c) || IsAxis(c)) && !(on->kind == O_LS || on->kind == O_RS || AxisOut(on->kind) || on->kind == O_NONE)) {
                warn(std::string(kCtlNames[c]) + " is an axis: use .up/.down/.left/.right for buttons");
                continue;
            }
            if (shift && on->kind == O_SHIFT) { warn("SHIFT cannot be inside the shift layer"); continue; }
            if (on->kind == O_NONE) continue;
            rules_.push_back(Rule{prof, shift, hand, c, on->kind, on->bit});
        }
    }
    if (st_.gripOff > st_.gripOn) st_.gripOff = st_.gripOn;
    if (st_.padOff > st_.padOn) st_.padOff = st_.padOn;
    if (st_.trigOff > st_.trigOn) st_.trigOff = st_.trigOn;
    if (st_.dirOff > st_.dirOn) st_.dirOff = st_.dirOn;
    for (int h = 0; h < 2; ++h) {
        gripD_[h] = padD_[h] = trigD_[h] = false;
        for (int d = 0; d < 4; ++d) dir_[h][d] = pdir_[h][d] = false;
    }
    shift_ = false;
    ChooseSet();
    return !rules_.empty();
}

void Mapper::ChooseSet() {
    set_ = Profile::Unknown;
    if (profile_ != Profile::Unknown)
        for (const Rule& r : rules_)
            if (r.profile == profile_) { set_ = profile_; break; }
}
void Mapper::SetProfile(Profile p) {
    if (p == profile_) return;
    profile_ = p;
    ChooseSet();
}
size_t Mapper::ActiveRuleCount() const {
    return (size_t)std::count_if(rules_.begin(), rules_.end(), [&](const Rule& r) { return r.profile == set_; });
}

void Mapper::UpdateHysteresis(const PhysIn& in, Events& ev) {
    auto hyst = [](bool& st, float v, float on, float off) {
        const bool was = st;
        if (!st && v >= on) st = true;
        else if (st && v < off) st = false;
        return !was && st;
    };
    auto fell = [](bool before, bool now) { return before && !now; };
    auto dirs = [&](bool* d, float x, float y, bool enabled) {
        const float v[4] = {y, -y, -x, x};  // up, down, left, right
        const float other[4] = {std::fabs(x), std::fabs(x), std::fabs(y), std::fabs(y)};
        for (int k = 0; k < 4; ++k) {
            if (!enabled) d[k] = false;
            else if (!d[k] && v[k] >= st_.dirOn && v[k] >= other[k]) d[k] = true;  // engage only when dominant
            else if (d[k] && v[k] < st_.dirOff) d[k] = false;
        }
    };
    for (int h = 0; h < 2; ++h) {
        const HandIn& x = in.h[h];
        const bool g0 = gripD_[h], p0 = padD_[h];
        ev.gripOn[h] = hyst(gripD_[h], x.grip, st_.gripOn, st_.gripOff);
        ev.padOn[h] = hyst(padD_[h], x.padClick, st_.padOn, st_.padOff);
        ev.gripOff[h] = fell(g0, gripD_[h]);
        ev.padOff[h] = fell(p0, padD_[h]);
        hyst(trigD_[h], x.trigger, st_.trigOn, st_.trigOff);
        dirs(dir_[h], x.sx, x.sy, true);
        dirs(pdir_[h], x.px, x.py, x.padTouch || x.padClick > 0);
    }
}

bool Mapper::Digital(const PhysIn& in, uint8_t h, Ctl c) const {
    const HandIn& x = in.h[h];
    switch (c) {
        case STICK_UP: return dir_[h][0];
        case STICK_DOWN: return dir_[h][1];
        case STICK_LEFT: return dir_[h][2];
        case STICK_RIGHT: return dir_[h][3];
        case STICK_CLICK: return x.sclick;
        case PAD_UP: return pdir_[h][0];
        case PAD_DOWN: return pdir_[h][1];
        case PAD_LEFT: return pdir_[h][2];
        case PAD_RIGHT: return pdir_[h][3];
        case PAD_CLICK: return padD_[h];
        case PAD_TOUCH: return x.padTouch;
        case BTN_A: return x.a;
        case BTN_B: return x.b;
        case BTN_MENU: return x.menu;
        case TRIGGER: return trigD_[h];
        case GRIP: return gripD_[h];
        case THUMBREST: return x.thumbrest;
        default: return false;
    }
}

float Mapper::Analog(const PhysIn& in, uint8_t h, Ctl c) const {
    const HandIn& x = in.h[h];
    switch (c) {
        case TRIGGER: return std::clamp(x.trigger, 0.0f, 1.0f);
        case GRIP: return std::clamp(x.grip, 0.0f, 1.0f);
        case STICK_X: return Dead(x.sx, st_.deadzone);
        case STICK_Y: return Dead(x.sy, st_.deadzone);
        case PAD_X: return Dead(x.px, st_.deadzone);
        case PAD_Y: return Dead(x.py, st_.deadzone);
        default: return Digital(in, h, c) ? 1.0f : 0.0f;
    }
}

void Mapper::Update(const PhysIn& in, PadOut& out, Events& ev) {
    out = PadOut{};
    ev = Events{};
    UpdateHysteresis(in, ev);
    bool shift = false;
    for (const Rule& r : rules_)
        if (r.profile == set_ && !r.shift && r.kind == O_SHIFT && Digital(in, r.hand, r.ctl)) shift = true;
    shift_ = shift;
    bool taken[2][2 + CTL_COUNT] = {};
    if (shift)
        for (const Rule& r : rules_)
            if (r.profile == set_ && r.shift) taken[r.hand][Group(r.ctl)] = true;

    float lt = 0, rt = 0, ax[4] = {0, 0, 0, 0};  // lx ly rx ry
    auto axis = [&](int i, float v) { if (std::fabs(v) > std::fabs(ax[i])) ax[i] = v; };
    for (const Rule& r : rules_) {
        if (r.profile != set_) continue;
        if (r.shift ? !shift : (shift && taken[r.hand][Group(r.ctl)])) continue;
        const HandIn& x = in.h[r.hand];
        switch (r.kind) {
            case O_BUTTON: if (Digital(in, r.hand, r.ctl)) out.buttons |= r.bit; break;
            case O_KEY: if (Digital(in, r.hand, r.ctl)) out.SetKey(r.bit); break;
            case O_LT: lt = std::max(lt, IsAnalog(r.ctl) ? Analog(in, r.hand, r.ctl) : (Digital(in, r.hand, r.ctl) ? 1.f : 0.f)); break;
            case O_RT: rt = std::max(rt, IsAnalog(r.ctl) ? Analog(in, r.hand, r.ctl) : (Digital(in, r.hand, r.ctl) ? 1.f : 0.f)); break;
            case O_LS:
            case O_RS: {
                const int b = r.kind == O_LS ? 0 : 2;
                const float vx = r.ctl == STICK ? x.sx : x.px, vy = r.ctl == STICK ? x.sy : x.py;
                axis(b, Dead(vx, st_.deadzone));
                axis(b + 1, Dead(vy, st_.deadzone));
                break;
            }
            case O_LSX: axis(0, Analog(in, r.hand, r.ctl)); break;
            case O_LSY: axis(1, Analog(in, r.hand, r.ctl)); break;
            case O_RSX: axis(2, Analog(in, r.hand, r.ctl)); break;
            case O_RSY: axis(3, Analog(in, r.hand, r.ctl)); break;
            default: break;
        }
    }
    out.lt = (uint8_t)std::lround(std::clamp(lt, 0.f, 1.f) * 255.f);
    out.rt = (uint8_t)std::lround(std::clamp(rt, 0.f, 1.f) * 255.f);
    out.lx = ToShort(ax[0]);
    out.ly = ToShort(ax[1]);
    out.rx = ToShort(ax[2]);
    out.ry = ToShort(ax[3]);
    if (!st_.hapticGrip) ev.gripOn[0] = ev.gripOn[1] = ev.gripOff[0] = ev.gripOff[1] = false;
    if (!st_.hapticPad) ev.padOn[0] = ev.padOn[1] = ev.padOff[0] = ev.padOff[1] = false;
}

std::string Mapper::Describe(const PhysIn& in, const PadOut& out) const {
    std::string s;
    static const char* dn[4] = {"up", "down", "left", "right"};
    for (int h = 0; h < 2; ++h) {
        const std::string hn = h ? "R." : "L.";
        const HandIn& x = in.h[h];
        if (x.a) s += hn + "a ";
        if (x.b) s += hn + "b ";
        if (x.menu) s += hn + "menu ";
        if (x.sclick) s += hn + "stick.click ";
        if (x.padTouch) s += hn + "padtouch ";
        if (x.thumbrest) s += hn + "thumbrest ";
        if (gripD_[h]) s += hn + "grip ";
        if (padD_[h]) s += hn + "padclick ";
        if (trigD_[h]) s += hn + "trigger ";
        for (int d = 0; d < 4; ++d) {
            if (dir_[h][d]) s += hn + "stick." + dn[d] + " ";
            if (pdir_[h][d]) s += hn + "pad." + dn[d] + " ";
        }
    }
    if (shift_) s += "SHIFT ";
    s += "| out:";
    for (int b = 0; b < 16; ++b)
        if (out.buttons & (1u << b)) s += std::string(" ") + kBtnNames[b];
    if (out.lt) s += " LT" + std::to_string(out.lt);
    if (out.rt) s += " RT" + std::to_string(out.rt);
    for (int k = 1; k < 256; ++k)
        if (out.Key(k)) s += " KEY_" + KeyName(k);
    return s;
}

std::string Mapper::Binding(const OutputInfo& o, bool shift) const {
    for (const Rule& r : rules_)
        if (r.profile == set_ && r.shift == shift && Matches(r, o)) return InputToken(r.hand, r.ctl);
    return "none";
}

void Mapper::SetBinding(const OutputInfo& o, bool shift, const std::string& token) {
    rules_.erase(std::remove_if(rules_.begin(), rules_.end(), [&](const Rule& r) { return r.profile == set_ && r.shift == shift && Matches(r, o); }),
                 rules_.end());
    bool sh;
    uint8_t hand;
    Ctl c;
    if (token == "none" || !ParseInput(Lower(token), sh, hand, c)) return;
    if (shift && o.kind == O_SHIFT) return;
    rules_.push_back(Rule{set_, shift, hand, c, o.kind, o.bit});
}

std::string Mapper::Serialize() const {
    std::string s = header_.empty() ? std::string("# vrpad controller map (see the vrpad README for the format)\n") : header_;
    s += "\n";
    auto section = [&](Profile p) {
        bool any = false;
        for (int pass = 0; pass < 2; ++pass)  // normal rules, then the shift layer
            for (const Rule& r : rules_) {
                if (r.profile != p || r.shift != (pass == 1)) continue;
                if (!any) {
                    s += p == Profile::Unknown ? "# ---- all controllers\n" : std::string("# ---- ") + ProfileName(p) + " controllers\n";
                    any = true;
                }
                std::string in = (p == Profile::Unknown ? "" : std::string(ProfileName(p)) + ":") + (r.shift ? "shift." : "") +
                                 InputToken(r.hand, r.ctl);
                if (in.size() < 30) in.resize(30, ' ');
                s += in + " = " + OutName(r) + "\n";
            }
        if (any) s += "\n";
    };
    for (int p = 0; p < 6; ++p) section((Profile)p);
    char buf[512];
    snprintf(buf, sizeof(buf),
             "# ---- settings (0..1; \"on\" engages, below \"off\" releases)\n"
             "grip_on          = %.2f\ngrip_off         = %.2f\ntrackpad_on      = %.2f\ntrackpad_off     = %.2f\n"
             "trigger_on       = %.2f\ntrigger_off      = %.2f\nstick_dir_on     = %.2f\nstick_dir_off    = %.2f\n"
             "deadzone         = %.2f\nhaptic_grip      = %d\nhaptic_trackpad  = %d\nhaptic_strength  = %.2f\nhaptic_ms        = %d\n",
             st_.gripOn, st_.gripOff, st_.padOn, st_.padOff, st_.trigOn, st_.trigOff, st_.dirOn, st_.dirOff, st_.deadzone,
             st_.hapticGrip ? 1 : 0, st_.hapticPad ? 1 : 0, st_.hapticStrength, st_.hapticMs);
    s += buf;
    return s;
}

}  // namespace vrpad
