#include "aim.h"

#include <windows.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <string>
#include <cstring>

#include "config.h"
#include "log.h"
#include "stereo_render.h"
#include "vr_shared.h"
#include "vrkit_input.h"
#include "xr_screen.h"
#include "camhook.h"

namespace aim {
namespace {

constexpr float kDeg = 0.01745329252f;

float Wrap(float a) {
    while (a > 180.f) a -= 360.f;
    while (a < -180.f) a += 360.f;
    return a;
}
// game camera axes (left-handed, +y up, +z forward), column vectors: yaw about +y (positive = to the right, +x),
// pitch about the camera's right axis (positive = up)
void Ry(float deg, float m[3][3]) {
    const float c = cosf(deg * kDeg), s = sinf(deg * kDeg);
    const float r[3][3] = {{c, 0, s}, {0, 1, 0}, {-s, 0, c}};
    memcpy(m, r, sizeof(r));
}
void Rx(float deg, float m[3][3]) {
    const float c = cosf(deg * kDeg), s = sinf(deg * kDeg);
    const float r[3][3] = {{1, 0, 0}, {0, c, s}, {0, -s, c}};  // (0,0,1) -> (0, sin, cos) (user Nov 22: was inverted)
    memcpy(m, r, sizeof(r));
}
void Mul(const float a[3][3], const float b[3][3], float o[3][3]) {
    float t[3][3];
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) t[i][j] = a[i][0] * b[0][j] + a[i][1] * b[1][j] + a[i][2] * b[2][j];
    memcpy(o, t, sizeof(t));
}
void Cam(float yaw, float pitch, float m[3][3]) {
    float y[3][3], p[3][3];
    Ry(yaw, y);
    Rx(pitch, p);
    Mul(y, p, m);
}

enum State { kIdle, kAim, kReturn };
State g_state = kIdle;
float g_dyFixed = 0.f;              // yaw the game camera was turned by earlier aiming (kept)
float g_refYaw = 0, g_refPitch = 0; // render reference while aiming / returning
float g_gy = 0, g_gp = 0;           // last measured game camera
bool g_haveCam = false;
ULONGLONG g_returnStart = 0;
float g_D[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
std::atomic<int> g_force{-1};       // dev: -1 auto, 0 off, 1 on
std::atomic<float> g_testYaw{0}, g_testPitch{0};  // dev: a virtual head turn (the null HMD's head does not move)
float g_fovBase = 0.f;
int g_fovLow = 0, g_fovHigh = 0;
bool g_fovAim = false;
bool g_keyAim = false;
bool g_yawFolded = true;  // return phase: the yaw offset has been taken over
float g_iy = 0, g_ip = 0;  // integral of the error (deg * s): beats the game's stick dead zone at small errors
std::atomic<long> g_aims{0};
char g_status[160] = "off";
float g_lastErrY = 0, g_lastErrP = 0;
short g_lastRx = 0, g_lastRy = 0;

short Stick(float errDeg, float integ, float sign) {
    const auto& c = vr::g_config;
    if (fabsf(errDeg) < c.headAimDeadzoneDeg) return 0;
    float v = c.headAimGain * errDeg + c.headAimGainI * integ;  // stick units per degree (+ per degree-second)
    v += (errDeg > 0 ? 1.f : -1.f) * c.headAimStickMin;   // over the game's stick dead zone
    v *= sign;
    if (v > c.headAimStickMax) v = c.headAimStickMax;
    if (v < -c.headAimStickMax) v = -c.headAimStickMax;
    return (short)v;
}

// Head forward in the game camera's frame (OpenXR head pose -> game axes: z flipped)
bool HeadForward(float f[3]) {
    const vrs::HeadSample h = vrs::LatestHead();
    if (!h.valid) return false;
    float M[3][3];
    vrs::QuatToMat3(h.rel.q, M);
    // Mg = S M S, S = diag(1, 1, -1); forward = Mg * (0, 0, 1) = column 2 of Mg
    f[0] = -M[0][2];
    f[1] = -M[1][2];
    f[2] = M[2][2];
    if (g_testYaw.load() != 0.f || g_testPitch.load() != 0.f) {
        float t[3][3], v[3];
        Cam(g_testYaw.load(), g_testPitch.load(), t);
        for (int i = 0; i < 3; ++i) v[i] = t[i][0] * f[0] + t[i][1] * f[1] + t[i][2] * f[2];
        memcpy(f, v, sizeof(v));
    }
    return true;
}

std::atomic<bool> g_aimingNow{false};  // HeadInCamera path: DetectAim result of this frame

bool DetectAim(float fov) {
    const auto& c = vr::g_config;
    const int force = g_force.load();
    if (force >= 0) return force == 1;
    if (c.headAimTrigger == 1) {  // key: Q toggles the bow (user, Nov 22), or LT held on the pad; Esc / Tab clear
        static bool s_q = false;
        const bool q = (GetAsyncKeyState('Q') & 0x8000) != 0;
        DWORD fgPid = 0;
        GetWindowThreadProcessId(GetForegroundWindow(), &fgPid);
        if (q && !s_q && fgPid == GetCurrentProcessId()) g_keyAim = !g_keyAim;
        s_q = q;
        if ((GetAsyncKeyState(VK_ESCAPE) & 0x8000) || (GetAsyncKeyState(VK_TAB) & 0x8000)) g_keyAim = false;
        // user Nov 25: gamepad too - head aim while the real pad's LT is held (released -> off)
        const bool lt = vrkit::input::LeftTriggerHeld();
        static bool s_lt = false;
        if (lt != s_lt) LOG("Head aim: LT %s", lt ? "held -> on" : "released -> off");
        s_lt = lt;
        return g_keyAim || lt;
    }
    // Crosshair (default): the bow's X crosshair at the HUD centre (test 051: the FOV does not change with the bow).
    // Always (3, user Nov 25: pick objects with the head): the HUD is aim-locked all the time (HudAimLock), the
    // precision-aim press still follows the bow's crosshair.
    if (c.headAimTrigger == 0 || c.headAimTrigger == 3) return xr::CrosshairVisible();
    // FOV zoom (headAimTrigger 2, kept for other cases): below the running base by >= 4 %
    if (fov <= 1.f) return false;
    if (g_fovBase <= 0.f) g_fovBase = fov;
    if (!g_fovAim) g_fovBase += (fov - g_fovBase) * 0.02f;  // slow base while not aiming
    const bool low = fov < g_fovBase * (1.f - c.headAimFovDrop);
    g_fovLow = low ? g_fovLow + 1 : 0;
    g_fovHigh = low ? 0 : g_fovHigh + 1;
    if (!g_fovAim && g_fovLow >= 3) g_fovAim = true;
    if (g_fovAim && g_fovHigh >= 6) g_fovAim = false;
    return g_fovAim;
}

void UpdateD() {
    // render camera reference: idle (game yaw - kept offset, game pitch), aiming (fixed reference), returning
    // (game yaw - kept offset, reference pitch while the game pitch is steered back)
    float ry = Wrap(g_gy - g_dyFixed), rp = g_gp;
    if (g_state == kAim) ry = g_refYaw, rp = g_refPitch;
    else if (g_state == kReturn) ry = g_yawFolded ? ry : g_refYaw, rp = g_refPitch;
    float g[3][3], r[3][3], gt[3][3];
    Cam(g_gy, g_gp, g);
    Cam(ry, rp, r);
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) gt[i][j] = g[j][i];
    Mul(gt, r, g_D);
}

// Precision aim (user: Ctrl while the bow is drawn turns the aim assist off): one Ctrl press shortly after aiming starts
ULONGLONG g_ctrlAt = 0;
void SendCtrl() {
    INPUT in[2] = {};
    in[0].type = in[1].type = INPUT_KEYBOARD;
    in[0].ki.wScan = in[1].ki.wScan = 0x1D;  // left Ctrl (scan code, like the test agent's keys)
    in[0].ki.dwFlags = KEYEVENTF_SCANCODE;
    in[1].ki.dwFlags = KEYEVENTF_SCANCODE | KEYEVENTF_KEYUP;
    SendInput(1, &in[0], sizeof(INPUT));
    Sleep(120);
    SendInput(1, &in[1], sizeof(INPUT));
}

}  // namespace

void OnGameCamera(float yawDeg, float pitchDeg, float fovYDeg) {
    const auto& c = vr::g_config;
    g_gy = yawDeg;
    g_gp = pitchDeg;
    g_haveCam = true;
    // HeadInCamera: the game camera itself follows the head (camhook) - no stick steering, no render offset; only the
    // precision-aim press when the crosshair appears is kept.
    const bool node = camhook::HeadInCameraActive();
    const bool enabled = c.headAim && stereo_render::NativeActive();
    if (node) {
        // Precision aim (test 055): L3 TOGGLES it and the state persists between draws (first draw -> FOV 35,
        // second draw with another press -> back to the normal 45). So press only when the drawn bow is NOT already
        // in precision aim: 0.5 s after the crosshair appears, game FOV above 40 -> press once; check again 0.6 s later.
        // user 2026-11-23: the pad L3 press did not engage it and the aim dropped ~0.45 s later (the game switches to
        // gamepad input when a pad press arrives while aiming with the keyboard). So the key follows the input device
        // the player uses: a real pad used within the last 10 s and more recently than the keyboard / mouse -> L3,
        // otherwise left Ctrl as a scan-code key (raw input). The check 0.6 s later no longer needs the crosshair.
        static bool s_was = false;
        static ULONGLONG s_check = 0;
        static int s_step = 0, s_tries = 0;
        static ULONGLONG s_settleUntil = 0;
        const bool aiming = enabled && DetectAim(fovYDeg);
        g_aimingNow.store(aiming, std::memory_order_relaxed);
        if (aiming && !s_was && c.headAimPrecision && !s_step) s_check = GetTickCount64() + 500, s_step = 1, s_tries = 0, g_state = kAim, s_settleUntil = GetTickCount64() + 2000;
        if (!aiming && s_step != 2) g_state = kIdle, s_step = 0;
        s_was = aiming;
        if (s_step && GetTickCount64() >= s_check) {
            // user log Nov 23 (build 15): presses at aim FOV 44.5 (the zoom still coming in) were ignored; test 095:
            // a press at 44.5 failed, at 45.0 it worked -> wait until the aim zoom has settled (>= 44.8) or 1.5 s
            if (s_step == 1 && aiming && fovYDeg > 40.f && fovYDeg < 44.8f && GetTickCount64() < s_settleUntil) {
                s_check = GetTickCount64() + 100;
            } else if (s_step == 1 && aiming && fovYDeg > 40.f) {
                s_settleUntil = 0;
                LASTINPUTINFO li{sizeof(li)};
                const DWORD now = GetTickCount(), kbm = GetLastInputInfo(&li) ? li.dwTime : 0, pad = vrkit::input::LastPadActivity();
                // user log Nov 23: "keyboard/mouse 0 ms ago" while playing on the pad (something else feeds Windows input) -> the
                // pad wins whenever it was used in the last 10 s, unless the keyboard / mouse was used more than 2 s later
                const bool usePad = pad && now - pad < 10000 && (int)(kbm - pad) < 2000;
                const bool pressPad = s_tries < 2 ? usePad : !usePad;  // two tries with the device in use, then the other one
                if (pressPad) vrkit::input::Inject(0x0040 /* XINPUT_GAMEPAD_LEFT_THUMB */, 120);
                else if (HANDLE th = CreateThread(nullptr, 0, [](void*) -> DWORD { SendCtrl(); return 0; }, nullptr, 0, nullptr)) CloseHandle(th);  // not on the game thread (120 ms hold)
                LOG("Head aim: aim FOV %.1f -> %s pressed for precision aim (pad last used %ld ms ago, keyboard/mouse %ld ms ago)", fovYDeg,
                    pressPad ? "pad L3" : "Ctrl", pad ? (long)(now - pad) : -1L, kbm ? (long)(now - kbm) : -1L);
                ++s_tries;
                s_step = 2;
                s_check = GetTickCount64() + 900;  // a late-registered press must not be followed by a second one too soon
            } else if (s_step == 2) {
                const bool on = fovYDeg <= 40.f;
                LOG("Head aim: precision aim %s (aim FOV %.1f%s)", on ? "on" : "did not engage", fovYDeg, aiming ? "" : ", crosshair not seen now");
                s_step = (!on && aiming && s_tries < 3) ? 1 : 0;  // retries: same device, then the other device
                s_check = GetTickCount64() + 300;
            } else {
                if (s_step == 1 && aiming) LOG("Head aim: precision aim already on (aim FOV %.1f)", fovYDeg);
                s_step = 0;
                s_settleUntil = 0;
            }
        }
        if (g_lastRx || g_lastRy) vrkit::input::AddRightStick(0, 0), g_lastRx = g_lastRy = 0;
        g_dyFixed = 0;
        const float I[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
        memcpy(g_D, I, sizeof(I));
        return;
    }
    const bool want = enabled && DetectAim(fovYDeg);
    if (want && g_state != kAim) {
        g_refYaw = (g_state == kReturn && !g_yawFolded) ? g_refYaw : Wrap(g_gy - g_dyFixed);
        g_refPitch = (g_state == kReturn) ? g_refPitch : g_gp;
        g_yawFolded = true;
        g_state = kAim;
        g_iy = g_ip = 0;
        ++g_aims;
        LOG("Head aim: on (game camera yaw %.1f pitch %.1f fov %.1f, base fov %.1f)", g_gy, g_gp, fovYDeg, g_fovBase);
        if (c.headAimPrecision && g_force.load() < 0) g_ctrlAt = GetTickCount64() + 200;
    } else if (!want && g_state == kAim) {
        g_state = kReturn;
        g_yawFolded = false;
        g_returnStart = GetTickCount64();
        LOG("Head aim: off (game camera %.1f deg yaw, %.1f pitch from the view; waiting for it to settle)", Wrap(g_gy - g_refYaw), Wrap(g_gp - g_refPitch));
    }
    if (g_ctrlAt && GetTickCount64() >= g_ctrlAt) {
        g_ctrlAt = 0;
        if (g_state == kAim) {
            // user Nov 22: the Ctrl key from SendInput did nothing; the pad's left stick press (L3) does the same
            vrkit::input::Inject(0x0040 /* XINPUT_GAMEPAD_LEFT_THUMB */, 120);
            LOG("Head aim: L3 pressed on the pad (precision aim, no aim assist)");
        }
    }
    short rx = 0, ry = 0;
    if (g_state == kAim) {
        float hf[3];
        if (HeadForward(hf)) {
            float rm[3][3], w[3];
            Cam(g_refYaw, g_refPitch, rm);
            for (int i = 0; i < 3; ++i) w[i] = rm[i][0] * hf[0] + rm[i][1] * hf[1] + rm[i][2] * hf[2];
            const float ty = atan2f(w[0], w[2]) / kDeg, tp = asinf(w[1] < -1 ? -1 : w[1] > 1 ? 1 : w[1]) / kDeg;
            g_lastErrY = Wrap(ty - g_gy);
            g_lastErrP = tp - g_gp;
            static ULONGLONG s_t = 0;
            const ULONGLONG now = GetTickCount64();
            const float dt = s_t ? (float)(now - s_t) * 0.001f : 0.f;
            s_t = now;
            auto integ = [&](float& i, float e) {
                if (fabsf(e) < c.headAimDeadzoneDeg || dt > 0.1f) i = 0;
                else i = std::fmax(-20.f, std::fmin(20.f, i + e * dt));
            };
            integ(g_iy, g_lastErrY);
            integ(g_ip, g_lastErrP);
            rx = Stick(g_lastErrY, g_iy, c.headAimSignX);
            ry = Stick(g_lastErrP, g_ip, c.headAimSignY);
        }
    } else if (g_state == kReturn) {
        // test 053: when the bow goes down the game itself swings its camera back to where it was before aiming.
        // The render reference stays fixed while that happens (no view jump); after 0.8 s the yaw difference left
        // is kept (dYaw), then the pitch is steered back if the game did not do it.
        const ULONGLONG t = GetTickCount64() - g_returnStart;
        g_lastErrY = 0;
        g_lastErrP = g_refPitch - g_gp;
        if (t >= 800 && !g_yawFolded) {
            g_dyFixed = Wrap(g_gy - g_refYaw);
            g_yawFolded = true;
            LOG("Head aim: settled after aiming (game camera %.1f deg from the view in yaw, %.1f in pitch)", g_dyFixed, -g_lastErrP);
        }
        if (g_yawFolded) ry = Stick(g_lastErrP, 0.f, c.headAimSignY);
        if ((g_yawFolded && fabsf(g_lastErrP) < 0.5f) || t > 2000 || !enabled) {
            if (!g_yawFolded) g_dyFixed = Wrap(g_gy - g_refYaw);
            g_yawFolded = true;
            g_state = kIdle;
            ry = 0;
        }
    }
    if (!enabled && g_state != kIdle) g_state = kIdle;
    if (rx != g_lastRx || ry != g_lastRy) vrkit::input::AddRightStick(rx, ry);
    g_lastRx = rx, g_lastRy = ry;
    if (!c.headAim) g_dyFixed = 0;
    UpdateD();
    static ULONGLONG s_log = 0;
    if (g_state == kAim && GetTickCount64() - s_log > 500) {
        s_log = GetTickCount64();
        LOG("Head aim: error yaw %.2f pitch %.2f -> stick %d %d (game %.1f %.1f)", g_lastErrY, g_lastErrP, rx, ry, g_gy, g_gp);
    }
}

void RenderOffset(float D[3][3]) { memcpy(D, g_D, sizeof(g_D)); }

bool Active() { return g_state == kAim && !camhook::HeadInCameraActive(); }

bool HudAimLock() {
    const int t = vr::g_config.headAimTrigger;
    if (t == 3) return true;
    if (t == 1) return g_aimingNow.load(std::memory_order_relaxed);
    return xr::CrosshairVisible();
}

const char* Status() {
    snprintf(g_status, sizeof(g_status), "%s%s, %ld aims, yaw kept %.1f", !vr::g_config.headAim ? "off" : g_state == kAim ? "AIMING" : g_state == kReturn ? "returning" : "ready",
             g_force.load() >= 0 ? " (forced)" : "", g_aims.load(), g_dyFixed);
    return g_status;
}

void Install() {
    HANDLE t = CreateThread(nullptr, 0, [](void*) -> DWORD {
        const std::wstring trig = vr::g_gameDir + L"\\hfwvr_aim.trigger";
        for (;;) {
            Sleep(250);
            if (GetFileAttributesW(trig.c_str()) == INVALID_FILE_ATTRIBUTES) continue;
            char buf[32] = {};
            if (FILE* f = _wfopen(trig.c_str(), L"r")) { fgets(buf, sizeof(buf), f); fclose(f); }
            DeleteFileW(trig.c_str());
            float ty = 0, tp = 0;
            if (buf[0] == 'l' && buf[1] == 't') {  // "lt1" / "lt0": simulate the pad's LT held (test PC, no pad)
                vrkit::input::DevLeftTrigger(buf[2] == '1');
                LOG("Head aim: dev LT %s", buf[2] == '1' ? "held" : "released");
                continue;
            }
            if (buf[0] == 'n') {  // "n0" / "n1" / "n-" (config) / "nt yaw pitch" (fixed camera-node turn)
                if (buf[1] == 't') {
                    sscanf(buf + 2, "%f %f", &ty, &tp);
                    camhook::NodeDev(-2, ty, tp);
                } else if (buf[1] == 'd') {  // "nd<microseconds>": held frame dt
                    vr::g_config.heldFrameDt = (float)atof(buf + 2) * 1e-6f;
                    LOG("STEREO: dev: held frame dt %.6f s", vr::g_config.heldFrameDt);
                } else if (buf[1] == 'h') {  // "nh0" / "nh1": timer field hold on held frames
                    vr::g_config.holdTimerFields = buf[2] == '1';
                    LOG("STEREO: dev: timer field hold %d", (int)vr::g_config.holdTimerFields);
                } else if (buf[1] == 'a') {  // "na0" / "na1" / "na-": cutscene head at the source
                    camhook::SourceHeadDev(buf[2] == '-' ? -1 : buf[2] == '1' ? 1 : 0);
                } else if (buf[1] == 'c') {  // "nc0" / "nc1" / "nc-": ScriptedEyeFix
                    camhook::ScriptFixDev(buf[2] == '-' ? -1 : buf[2] == '1' ? 1 : 0);
                } else if (buf[1] == 'e') {  // "ne0" / "ne1" / "ne-": EyeInNode
                    camhook::EyeNodeDev(buf[2] == '-' ? -1 : buf[2] == '1' ? 1 : 0);
                } else if (buf[1] == 's') {  // "ns0" / "ns1" / "ns-": CameraSync
                    camhook::CamSyncDev(buf[2] == '-' ? -1 : buf[2] == '1' ? 1 : 0);
                } else if (buf[1] == 'k') {  // "nk0" / "nk1": restore right after the call / keep until it comes back
                    vr::g_config.headInCameraKeep = buf[2] == '1';
                    camhook::NodeDev(-2, 0, 0);
                } else {
                    camhook::NodeDev(buf[1] == '1' ? 1 : buf[1] == '0' ? 0 : -1, 0, 0);
                }
                continue;
            }
            if (sscanf(buf, "t %f %f", &ty, &tp) >= 1) {
                g_testYaw = ty, g_testPitch = tp;
                LOG("Head aim: dev virtual head turn yaw %.1f pitch %.1f", ty, tp);
                continue;
            }
            g_force = buf[0] == '1' ? 1 : buf[0] == '0' ? 0 : -1;
            LOG("Head aim: dev trigger -> %s", g_force.load() == 1 ? "forced on" : g_force.load() == 0 ? "forced off" : "auto");
        }
    }, nullptr, 0, nullptr);
    if (t) CloseHandle(t);
}

}  // namespace aim
