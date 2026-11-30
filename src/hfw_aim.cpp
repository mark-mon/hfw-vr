// HFWVR: aiming state and the player camera's input struct (R.E.A.L. VR's Aiming / HeadPitch sites).
//
// Aiming: function prologue `sub rsp,58h; cmp dword [rcx+90h],0` (sig "Aiming"); [rcx+0x90] = aim state
// (R.E.A.L. VR: != 0 and != 2 -> aiming with the bow; 2 = Focus?). A naked detour stores it and jumps on.
// HeadPitch: `mov rcx,rsi; vmovups xmm0,[rax]; vmovups [rbx+60h],xmm0; vmovss xmm1,[rbx+68h]` (17 bytes) - the
// game copies the player camera's 16-byte orientation input into [rbx+0x60]; R.E.A.L. VR: +0 int mode, +8 / +0xC
// pitch, +0x20 yaw rate. The stub replays the copy, calls OnInput(rbx+0x60) (log / head aim), then the other two.
#include "hfw_aim.h"
#include <windows.h>
#include <atomic>
#include <cmath>
#include <cstring>
#include <cstdio>
#include <string>
#include "MinHook.h"
#include "hfw_sigs.h"
#include "config.h"
#include "log.h"
#include "vr_shared.h"
#include "sl_hooks.h"
#include "vrkit_input.h"
#include "aim_probe.h"
#include "hfw_fp.h"

extern "C" void HfwAimStub();
extern "C" void HfwInputStub();
extern "C" void __cdecl HfwInputHandler(uint8_t* s);
extern "C" uintptr_t g_hfwAimOrig = 0;
extern "C" uintptr_t g_hfwInputBack = 0;
extern "C" volatile int g_hfwAimState = 0;
extern "C" volatile long long g_hfwAimCalls = 0;
extern "C" uint8_t* volatile g_hfwLocated = nullptr;
extern "C" uint8_t* volatile g_hfwFocusObj = nullptr;   // HFW 0.27: the object whose +0x2B0 byte the Focus site sets to 1   // the player camera's input struct (LocateHeadPitch: rbx + 0x4D0)

// Aiming detour: record [rcx+0x90] and continue in the original function (trampoline).
__attribute__((naked)) void HfwAimStub() {
    __asm__ volatile(
        "push %rax\n"
        "mov 0x90(%rcx), %eax\n"
        "mov %eax, g_hfwAimState(%rip)\n"
        "lock incq g_hfwAimCalls(%rip)\n"
        "pop %rax\n"
        "jmp *g_hfwAimOrig(%rip)\n");
}

__attribute__((naked)) void HfwInputStub() {
    __asm__ volatile(
        ".byte 0xC5,0xF8,0x10,0x00\n"              // vmovups xmm0, [rax]
        ".byte 0xC5,0xF8,0x11,0x43,0x60\n"         // vmovups [rbx+60h], xmm0
        "pushfq\n"
        "push %rax\n push %rcx\n push %rdx\n push %r8\n push %r9\n push %r10\n push %r11\n push %rbp\n"
        "mov %rsp, %rbp\n"
        "and $-16, %rsp\n"
        "sub $0x80, %rsp\n"
        "movups %xmm0, 0x20(%rsp)\n movups %xmm1, 0x30(%rsp)\n movups %xmm2, 0x40(%rsp)\n"
        "movups %xmm3, 0x50(%rsp)\n movups %xmm4, 0x60(%rsp)\n movups %xmm5, 0x70(%rsp)\n"
        "lea 0x60(%rbx), %rcx\n"
        "call HfwInputHandler\n"
        "movups 0x20(%rsp), %xmm0\n movups 0x30(%rsp), %xmm1\n movups 0x40(%rsp), %xmm2\n"
        "movups 0x50(%rsp), %xmm3\n movups 0x60(%rsp), %xmm4\n movups 0x70(%rsp), %xmm5\n"
        "mov %rbp, %rsp\n"
        "pop %rbp\n pop %r11\n pop %r10\n pop %r9\n pop %r8\n pop %rdx\n pop %rcx\n pop %rax\n"
        "popfq\n"
        "mov %rsi, %rcx\n"
        ".byte 0xC5,0xFA,0x10,0x4B,0x68\n"         // vmovss xmm1, [rbx+68h]
        "jmp *g_hfwInputBack(%rip)\n");
}

namespace hfw_aim {
namespace {
// HFW 0.28 (user: shots land toward the centre of the crosshair, more the further off centre): the game camera turns
// LESS than written (and its aim ray comes from the orbited camera through the pivot = parallax). Closed loop: the
// camera thread publishes the offset the camera really has (g_measB / P, deg); the input thread adds a slow correction
// so the real offset reaches the wanted one. The crosshair also gets the parallax of the orbit (CrosshairOffsets).
std::atomic<float> g_measB{0}, g_measP{0};
std::atomic<ULONGLONG> g_measTick{0};
std::atomic<float> g_corrB{0}, g_corrP{0};
std::atomic<float> g_gameB{0}, g_gameP{0};   // HFW 0.29: wanted offset in the game's yaw / pitch terms
std::atomic<float> g_orbitD{-1};
std::atomic<bool> g_devHead{false};            // dev: fixed head direction (trigger "devhead b p" / "devhead off")
std::atomic<float> g_devHeadB{0}, g_devHeadP{0};
std::atomic<int> g_probeLeft{0};   // input updates still to log (dev trigger "probe N")
std::atomic<long long> g_inputCalls{0};
uint8_t* g_seen[8] = {};
int g_nSeen = 0;
ULONGLONG g_nextTrig = 0;
int g_lastState = -1;
float g_camYaw = 0, g_camPitch = 0;  // the game's own camera (before the head), degrees
}  // namespace

void SetGameCamera(float yawDeg, float pitchDeg) { g_camYaw = yawDeg; g_camPitch = pitchDeg; }

// HFW 0.24: the third-person camera ORBITS its pivot (Aloy's shoulder) when its yaw / pitch change, so aiming offsets
// also move the camera position. The orbit distance lives in the same camera controller object: the LocateHeadPitch
// site writes [this+0x4D0] (= g_hfwLocated), the CloseCam code at exe+0x11957C6 uses this+0x720 as the distance
// component, current distance at +0x24 (also +0x20 / +0x28 targets). Read through ReadProcessMemory (no AV risk).
float OrbitDistance(float* raw4) {
    uint8_t* loc = g_hfwLocated;
    float v[4] = {0, 0, 0, 0};
    SIZE_T got = 0;
    if (!loc || !ReadProcessMemory(GetCurrentProcess(), loc - 0x4D0 + 0x720 + 0x20, v, sizeof(v), &got) || got != sizeof(v)) return -1;
    if (raw4) memcpy(raw4, v, sizeof(v));
    if (hfw_fp::Active()) { g_orbitD = 0.f; return 0.f; }   // HFW 0.31: first person - the camera sits at the pivot
    const float d = v[1];
    if (d > 0.2f && d < 20.f) { g_orbitD = d; return d; }
    return -1;
}
int State() { return g_hfwAimState; }
// HFW 0.27: Focus byte (+0x2B0 of the object the Focus site writes); -1 = object not seen yet / unreadable
int FocusByte() {
    uint8_t* o = g_hfwFocusObj;
    uint8_t v = 0; SIZE_T got = 0;
    if (!o || !ReadProcessMemory(GetCurrentProcess(), o + 0x2B0, &v, 1, &got) || got != 1) return -1;
    return v;
}
bool Aiming() { const int s = g_hfwAimState; return s != 0 && s != 2; }

void Poll() {
    hfw_fp::Tick();   // HFW 0.31
    const ULONGLONG now = GetTickCount64();
    const int s = g_hfwAimState;
    if (s != g_lastState) {
        LOG("aim: aiming state %d -> %d (calls %lld)", g_lastState, s, (long long)g_hfwAimCalls);
        g_lastState = s;
    }
    static int s_lastFocus = -2;
    if (const int fb = FocusByte(); fb != s_lastFocus) {
        LOG("aim: focus byte %d -> %d (obj %p, aim state %d)", s_lastFocus, fb, (void*)g_hfwFocusObj, s);
        s_lastFocus = fb;
    }
    static ULONGLONG s_nextDist = 0;
    if (now >= s_nextDist && g_hfwLocated) {
        s_nextDist = now + (Aiming() ? 1000 : 5000);
        float raw[4] = {0, 0, 0, 0}, ob = 0, op = 0;
        const float d = OrbitDistance(raw);
        AppliedOffsets(&ob, &op);
        LOG("aim: orbit distance %.2f (raw %.2f %.2f %.2f %.2f), aiming %d, offsets %.1f / %.1f deg", d, raw[0], raw[1], raw[2], raw[3],
            Aiming() ? 1 : 0, ob, op);
    }
    if (now < g_nextTrig) return;
    g_nextTrig = now + 250;
    const std::wstring p = vr::g_gameDir + L"\\hfwvr_aim.trigger";
    FILE* f = _wfopen(p.c_str(), L"r");
    if (!f) return;
    char buf[64] = {};
    fgets(buf, sizeof(buf), f);
    fclose(f);
    DeleteFileW(p.c_str());
    int n = 0;
    if (sscanf_s(buf, "probe %d", &n) == 1) { g_probeLeft = n; LOG("aim: dev: logging %d camera input updates", n); }
    else if (unsigned bt = 0, ms = 0; sscanf_s(buf, "pad %x %u", &bt, &ms) == 2) {   // dev: hold gamepad buttons (hex)
        vrkit::input::Inject((unsigned short)bt, (int)ms);
        LOG("aim: dev: pad 0x%04X for %u ms", bt, ms);
    } else if (int lt = 0, rt = 0; sscanf_s(buf, "trig %d %d %u", &lt, &rt, &ms) == 3) {   // dev: analog LT / RT
        vrkit::input::InjectTriggers(lt, rt, (int)ms);
        LOG("aim: dev: triggers LT %d RT %d for %u ms", lt, rt, ms);
    } else if (float db = 0, dpp = 0; sscanf_s(buf, "devhead %f %f", &db, &dpp) == 2) {         // dev: fixed head aim
        g_devHeadB = db; g_devHeadP = dpp; g_devHead = true;
        LOG("aim: dev: head direction fixed at %.1f / %.1f deg (while aiming with the head)", db, dpp);
    } else if (!strncmp(buf, "devhead off", 11)) {
        g_devHead = false;
        LOG("aim: dev: head direction from the headset again");
    } else if (int rx = 0, ry = 0; sscanf_s(buf, "rstick %d %d %u", &rx, &ry, &ms) == 3) {
        vrkit::input::InjectSticks(0, 0, (short)rx, (short)ry, (int)ms);
        LOG("aim: dev: right stick %d %d for %u ms", rx, ry, ms);
    }
    else if (int lx = 0, ly = 0; sscanf_s(buf, "lstick %d %d %u", &lx, &ly, &ms) == 3) {   // dev: walk (0.36)
        vrkit::input::InjectSticks((short)lx, (short)ly, 0, 0, (int)ms);
        LOG("aim: dev: left stick %d %d for %u ms", lx, ly, ms);
    }
    else if (!strncmp(buf, "fpdump", 6)) {   // dev: camera controller floats 0x700..0xD00 (first-person research)
        buf[strcspn(buf, "\r\n")] = 0;
        hfw_fp::Dump(buf + 6);
    }
    else if (float hy = 0; sscanf_s(buf, "hyaw %f", &hy) == 1) {   // dev: fixed simulated head yaw
        vr::g_config.devHeadYawDeg = hy;
        LOG("aim: dev: head yaw %.1f", hy);
    }
    else if (sscanf_s(buf, "fp %d", &n) == 1) {   // dev: FirstPerson 0 off / 1 Natural / 2 Immersive
        vr::g_config.firstPerson = n;
        LOG("aim: dev: first person %d", n);
    }
    else if (sscanf_s(buf, "preset %d", &n) == 1) {  // dev: DLSS model change as from the menu
        vr::g_config.dlssPreset = n;
        vr::ApplyFoveatedDlss();
        sl_hooks::ReapplyDlssOptions();
        LOG("aim: dev: DLSS preset %d", n);
    }
}

}  // namespace hfw_aim

namespace hfw_aim {
namespace {
// Head aim state (input thread writes, camera thread reads the applied offsets)
std::atomic<float> g_appB{0}, g_appP{0};   // bearing / pitch offsets (deg) currently in the controller
float g_prevWrittenY = 0, g_prevWrittenP = 0, g_prevGameY = 0, g_prevGameP = 0;
bool g_havePrev = false;
int g_votePersist = 0, g_voteFresh = 0;     // does the game keep our written value (source updated) or not?
ULONGLONG g_lastInput = 0;
float g_headB = 0, g_headP = 0;             // head direction relative to recenter (deg; bearing right +, pitch up +)
std::atomic<int> g_srcUsed{0};
// HFW 0.25: what the camera thread needs to measure the offset the game camera really has
std::atomic<bool> g_ownA{false};
std::atomic<float> g_baseYdA{0}, g_basePdA{0};   // owned base (deg, struct yaw / pitch)
std::atomic<float> g_wYdA{0}, g_wPdA{0};         // last value in the struct (deg)
std::atomic<bool> g_haveW{false};
  // 0 head, 1 right controller (what the current offsets come from)
void HeadDir(int src, float* b, float* p) {   // src: 1 head, 2 right controller
    const vrs::HeadSample h = vrs::LatestHead();
    if (!h.valid) { *b = *p = 0; return; }
    if (g_devHead.load() && src == 1) { *b = g_devHeadB.load(); *p = g_devHeadP.load(); g_srcUsed = 0; return; }
    const float f0[3] = {0, 0, -1};
    float f[3];
    // HFW 0.23: Aim with = Controller -> the right controller's aim direction (relative to the recenter pose, like the head)
    const bool ctrl = src == 2 && h.ctrlValid[1];
    g_srcUsed = ctrl ? 1 : 0;
    vrs::QuatRotate(ctrl ? h.ctrlRel[1].q : h.rel.q, f0, f);
    if (ctrl) {
        // HFW 0.24 (user: jerky): one-euro filter on the controller direction (hand tremor vs quick flicks)
        const float hb = std::atan2(f[0], -f[2]) * 57.29578f, hp = std::asin(std::fmax(-1.f, std::fmin(1.f, f[1]))) * 57.29578f;
        static float s_b = 0, s_p = 0, s_db = 0, s_dp = 0;
        static LARGE_INTEGER s_t{}, qf{};
        if (!qf.QuadPart) QueryPerformanceFrequency(&qf);
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        const float dt = s_t.QuadPart ? (float)(now.QuadPart - s_t.QuadPart) / (float)qf.QuadPart : 0.f;
        s_t = now;
        const float mc = vr::g_config.aimSmoothing > 0 ? 3.0f / vr::g_config.aimSmoothing : 1000.f;  // min cutoff Hz
        auto alpha = [](float cutoff, float t) { const float tau = 1.f / (6.2831853f * cutoff); return 1.f / (1.f + tau / t); };
        if (dt <= 0.f || dt > 0.2f) { s_b = hb; s_p = hp; s_db = s_dp = 0; }
        else if (dt < 1e-4f) { /* called twice in a row: keep */ }
        else {
            float db = hb - s_b;
            while (db > 180) db -= 360;
            while (db < -180) db += 360;
            const float dp = hp - s_p;
            const float ad = alpha(1.0f, dt);
            s_db += ad * (db / dt - s_db);
            s_dp += ad * (dp / dt - s_dp);
            const float speed = std::sqrt(s_db * s_db + s_dp * s_dp);  // deg/s
            const float a = alpha(mc + 0.02f * speed, dt);
            s_b += a * db;
            s_p += a * dp;
        }
        const float br = s_b / 57.29578f, pr = s_p / 57.29578f;
        f[0] = std::sin(br) * std::cos(pr);
        f[1] = std::sin(pr);
        f[2] = -std::cos(br) * std::cos(pr);
    }
    *b = std::atan2(f[0], -f[2]) * 57.2957795f;
    *p = std::asin(f[1] > 1 ? 1 : f[1] < -1 ? -1 : f[1]) * 57.2957795f;
}
}  // namespace
void AppliedOffsets(float* bearingDeg, float* pitchDeg) { *bearingDeg = g_appB.load(); *pitchDeg = g_appP.load(); }
// HFW 0.25 (user on 0.24: moving the controller left, the view jerks left and back - "fighting"): the game camera
// does not take the written yaw / pitch at once (other thread, its own smoothing, it partly keeps the value), so
// undoing the WRITTEN offset over-corrected for a few frames on every move. Now: offset = how far the camera really is
// from where the owned base alone would put it (camera bearing = K - struct yaw, pitch = Kp + struct pitch; K / Kp
// learnt while the mod does not own the value), minus a small constant (eps, learnt only while the aim is still) so
// the crosshair stays where the arrows go if the aim camera has its own fixed turn.
void UndoOffsets(float camB, float camP, float* ob, float* op) {
    *ob = g_appB.load(); *op = g_appP.load();
    auto wrap = [](float a) { while (a > 180) a -= 360; while (a < -180) a += 360; return a; };
    static bool s_haveK = false;
    static float s_K = 15.f, s_Kp = 0.f, s_lastB = 0, s_lastP = 0, s_epsB = 0, s_epsP = 0, s_lastNb = 0, s_lastNp = 0;
    static LARGE_INTEGER s_t{}, qf{};
    static ULONGLONG s_nextLog = 0;
    if (!qf.QuadPart) QueryPerformanceFrequency(&qf);
    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    float dt = s_t.QuadPart ? (float)(now.QuadPart - s_t.QuadPart) / (float)qf.QuadPart : 0.f;
    s_t = now;
    if (dt <= 0 || dt > 0.2f) dt = 0.f;
    const float camRate = dt > 0 ? std::fabs(wrap(camB - s_lastB)) / dt + std::fabs(camP - s_lastP) / dt : 1e9f;
    s_lastB = camB; s_lastP = camP;
    if (!g_haveW.load()) return;
    if (!g_ownA.load()) {
        // learn the camera / struct relation while the game owns its value and the camera is (nearly) still
        const float k = wrap(camB + g_wYdA.load()), kp = camP - g_wPdA.load();
        if (!s_haveK) { s_K = k; s_Kp = kp; s_haveK = true; }
        else if (camRate < 5.f && dt > 0) {
            const float a = dt / 0.5f > 1 ? 1 : dt / 0.5f;
            s_K = wrap(s_K + a * wrap(k - s_K)); s_Kp += a * (kp - s_Kp);
        }
        s_epsB = s_epsP = 0;
        return;
    }
    if (!vr::g_config.aimUndoMeasured || !s_haveK) return;
    const float nb = *ob, np = *op;
    const float mb = wrap(camB - (s_K - g_baseYdA.load())), mp = camP - (s_Kp + g_basePdA.load());
    g_measB = mb; g_measP = mp; g_measTick = GetTickCount64();
    const bool loop = vr::g_config.aimCloseLoop;
    // eps: the measured - written difference while the aim is still (aim camera's own fixed turn); with the closed loop
    // (0.28) the camera is driven to the wanted offset instead and the render undoes exactly what it has (no eps)
    if (loop) s_epsB = s_epsP = 0;
    else if (dt > 0) {
        const float tRate = std::fabs(wrap(nb - s_lastNb)) / dt + std::fabs(np - s_lastNp) / dt;
        if (tRate < 8.f && camRate < 8.f) {
            const float a = dt / 0.3f > 1 ? 1 : dt / 0.3f;
            s_epsB += a * (wrap(mb - nb) - s_epsB); s_epsP += a * ((mp - np) - s_epsP);
        }
    }
    s_lastNb = nb; s_lastNp = np;
    float ub = mb - s_epsB, up = mp - s_epsP;
    const float wnb = g_gameB.load() + (loop ? g_corrB.load() : 0.f), wnp = g_gameP.load() + (loop ? g_corrP.load() : 0.f);   // really written
    const bool sane = std::fabs(wrap(ub - wnb)) < 30.f && std::fabs(up - wnp) < 30.f;
    const ULONGLONG t = GetTickCount64();
    if (t >= s_nextLog) {
        s_nextLog = t + 1000;
        LOG("aim: undo measured %.1f / %.1f (game wanted %.1f / %.1f, view %.1f / %.1f, loop correction %.1f / %.1f, eps %.1f / %.1f, K %.1f / %.1f, orbit %.2f)%s",
            ub, up, g_gameB.load(), g_gameP.load(), nb, np, g_corrB.load(), g_corrP.load(), s_epsB, s_epsP, s_K, s_Kp, g_orbitD.load(), sane ? "" : " - not sane, using the written offset");
    }
    if (!sane) { *ob = wnb; *op = wnp; return; }
    *ob = ub; *op = up;
}
// HFW 0.27: Focus view active = the Focus object's +0x2B0 byte (test 053: R3 toggles it 0 / 1; the aim state stays 0 in
// Focus, so R.E.A.L. VR's "state 2" does not apply to this build). The object is recorded by the Focus site hook.
bool FocusActive() { return FocusByte() == 1; }
// HFW 0.27: which direction source drives the camera now: 0 none (the game's own), 1 head, 2 right controller.
// Bow drawn -> AimWith (headAim / headAimSource); Focus active (and the bow not drawn) -> FocusWith.
int ActiveSource() {
    const vr::Config& c = vr::g_config;
    if (c.vrMode < 1 || !vrs::LatestHead().valid) return 0;
    if (Aiming()) return c.headAim ? c.headAimSource + 1 : 0;
    if (FocusActive()) return c.focusWith;
    return 0;
}
bool HudAimLock() { return ActiveSource() != 0; }
float LastOrbitDistance() { return g_orbitD.load(); }
// HFW 0.30: distance from the eyes to the game ray's hit point (VR metres) for the HUD while aiming, -1 = not measured
float CrosshairDistance() {
    const float D = aim_probe::HitPastPivot(), d = g_orbitD.load();
    if (D <= 0 || d < 0 || !vr::g_config.aimHoldView) return -1.f;
    const float br = g_appB.load() * 0.0174532925f, pr = g_appP.load() * 0.0174532925f;
    const float v[3] = {std::sin(br) * std::cos(pr) * D, std::sin(pr) * D, std::cos(br) * std::cos(pr) * D + d};
    const float s = vr::g_config.worldScale > 0.05f ? vr::g_config.worldScale : 1.f;
    float dist = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]) / s;
    return dist < 1.f ? 1.f : dist > 300.f ? 300.f : dist;
}
// HFW 0.28: where the game's aim ray hits, seen from the (un-orbited) view, for a target AimConvergeDistance metres past
// the pivot: the game's ray runs from its orbited camera through the pivot along the wanted direction f1; our eye sits
// at pivot - f0 * d (f0 = base direction) -> direction f1 * D + f0 * d (pulled toward the centre by ~ d sin(a) / D).
void CrosshairOffsets(float* b, float* p) {
    const float nb = g_appB.load(), np = g_appP.load();
    *b = nb; *p = np;
    float D = vr::g_config.aimConvergeDistance;
    const float d = g_orbitD.load();
    if (const float m = aim_probe::HitPastPivot(); m > 0) D = m;   // 0.30: the ray's measured hit (depth buffer)
    if (D <= 0.f || d <= 0.f || !vr::g_config.aimHoldView) return;
    const float br = nb * 0.0174532925f, pr = np * 0.0174532925f;
    const float v[3] = {std::sin(br) * std::cos(pr) * D, std::sin(pr) * D, std::cos(br) * std::cos(pr) * D + d};
    *b = std::atan2(v[0], v[2]) * 57.2957795f;
    *p = std::atan2(v[1], std::sqrt(v[0] * v[0] + v[2] * v[2])) * 57.2957795f;
}
bool ControllerAim() { return HudAimLock() && g_srcUsed.load() == 1; }
const char* Status() {
    static char b[160];
    snprintf(b, sizeof(b), "%s%s, focus %s, aim state %d, offset %.1f / %.1f deg", vr::g_config.headAim ? "bow aim" : "bow aim stick",
             vr::g_config.headAim ? (vr::g_config.headAimSource ? " controller" : " head") : "", vr::g_config.focusWith == 2 ? "controller" : vr::g_config.focusWith == 1 ? "head" : "stick", State(),
             g_appB.load(), g_appP.load());
    return b;
}
}  // namespace hfw_aim

extern "C" void __cdecl HfwInputHandler(uint8_t* s) {
    using namespace hfw_aim;
    ++g_inputCalls;
    bool known = false;
    int idx = -1;
    for (int i = 0; i < g_nSeen; ++i) if (g_seen[i] == s) { known = true; idx = i; }
    if (!known && g_nSeen < 8) {
        idx = g_nSeen;
        g_seen[g_nSeen++] = s;
        LOG("aim: camera input struct #%d at %p (thread %lu)%s", idx, s, GetCurrentThreadId(), s == g_hfwLocated ? " = the player camera" : "");
    }
    float* f = reinterpret_cast<float*>(s);
    if (g_probeLeft.load() > 0) {
        --g_probeLeft;
        LOG("aim: input #%d%s pitch %.4f +4 %.4f yaw %.4f %.4f | +10 %.4f +14 %.4f +18 %.4f +1C %.4f dyaw %.4f dpitch %.4f +28 %.4f +2C %.4f | cam yaw %.2f pitch %.2f aim %d applied %.2f %.2f",
            idx, s == g_hfwLocated ? "*" : "", f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7], f[8], f[9], f[10], f[11], g_camYaw,
            g_camPitch, (int)g_hfwAimState, g_appB.load(), g_appP.load());
    }
    if (s != g_hfwLocated || !g_hfwLocated) return;
    // ---- head aim: the controller (pitch +0, yaw +8 / +C, radians; bearing = const - yaw) follows the head while aiming.
    // While head aim is in effect the mod OWNS the value (like R.E.A.L. VR): base = the game's value when it started,
    // plus the player's own input deltas of every update since (+0x20 yaw, +0x24 pitch; test 030: the game's value
    // already includes them); written = base + head offset. Test 031: the game partly keeps what we write, so the
    // game's value cannot serve as the base while we write.
    const float gy = f[2], gp = f[0];
    const float dy = f[8], dp = f[9];
    static bool s_own = false;
    static float s_cB = 0, s_cP = 0;   // HFW 0.28 closed-loop correction (deg)
    static float s_baseY = 0, s_baseP = 0;
    float tb = 0, tp = 0;
    const int src = ActiveSource();
    const bool want = src != 0;
    if (want) HeadDir(src, &tb, &tp);
    const ULONGLONG now = GetTickCount64();
    const float dt = g_lastInput ? (float)(now - g_lastInput) * 0.001f : 0.016f;
    g_lastInput = now;
    float nb = g_appB.load(), np = g_appP.load();
    if (want) { nb = tb; np = tp; }
    else {
        const float step = 120.f * (dt > 0.1f ? 0.1f : dt);
        nb = std::fabs(nb) <= step ? 0 : nb - (nb > 0 ? step : -step);
        np = std::fabs(np) <= step ? 0 : np - (np > 0 ? step : -step);
    }
    static bool s_was = false;
    if (want != s_was) { s_was = want; LOG("aim: head aim %s (%s, aim state %d, focus %d, %s %.1f / %.1f deg)", want ? "ON" : "off", FocusActive() && !Aiming() ? "focus" : "bow", State(), FocusByte(), g_srcUsed.load() ? "controller" : "head", tb, tp); }
    if (!s_own && (want || nb != 0 || np != 0 || s_cB != 0 || s_cP != 0)) { s_own = true; s_baseY = gy; s_baseP = gp; }
    else if (s_own) {
        s_baseY += dy; s_baseP += dp;
        // the game moved its camera by itself (respawn, cutscene, menu): start again from its value
        auto wrapd = [](float a) { while (a > 3.14159265f) a -= 6.2831853f; while (a < -3.14159265f) a += 6.2831853f; return a; };
        // (user 0.19: the yaw wraps at +-pi - compare angles modulo 2 pi, and follow the wrap)
        if (std::fabs(wrapd(gy - (g_prevWrittenY + dy))) > 0.6f && std::fabs(wrapd(gy - (g_prevGameY + dy))) > 0.6f) {
            LOG("aim: head aim: the game set its camera (yaw %.3f -> %.3f): base reset", g_prevWrittenY, gy);
            s_baseY = gy; s_baseP = gp;
        }
        s_baseY = wrapd(s_baseY);
        if (s_baseP > 1.45f) s_baseP = 1.45f;
        if (s_baseP < -1.45f) s_baseP = -1.45f;
    }
    // HFW 0.29 (user log 0.28: way off vertically): the VR view is the base camera frame, which is PITCHED (base pitch
    // -6..-10 deg while aiming), and the wanted direction (nb right / np up) is in that frame. The game's camera takes an
    // absolute yaw / pitch, so convert through the base pitch instead of adding angles (far to the side the tilt went
    // into the vertical: up to ~5 deg at 70 deg off centre).
    float gb = nb, gpo = np;
    if (s_own || want) {
        const float bp = (s_own ? s_baseP : gp);
        const float br = nb * 0.0174532925f, pr = np * 0.0174532925f;
        const float vx = std::sin(br) * std::cos(pr), vy = std::cos(br) * std::cos(pr), vz = std::sin(pr);
        const float cb = std::cos(bp), sb = std::sin(bp);
        const float wy = vy * cb - vz * sb, wz = vy * sb + vz * cb;   // pitch the base frame up by bp (x stays)
        gb = std::atan2(vx, wy) * 57.2957795f;
        gpo = std::asin(wz > 1 ? 1 : wz < -1 ? -1 : wz) * 57.2957795f - bp * 57.2957795f;
    }
    g_gameB = gb; g_gameP = gpo;
    // HFW 0.28 closed loop: correction so the camera's REAL offset (measured by the camera thread) reaches the wanted
    // one; adapted only while the aim is nearly still (the camera lags during motion), eased out with the offset.
    static float s_lastNb = 0, s_lastNp = 0;
    {
        const float rate = dt > 0 ? (std::fabs(nb - s_lastNb) + std::fabs(np - s_lastNp)) / dt : 0.f;
        s_lastNb = nb; s_lastNp = np;
        const ULONGLONG mt = g_measTick.load();
        if (vr::g_config.aimCloseLoop && want && s_own && mt && now - mt < 200 && rate < 12.f && dt > 0) {
            float eb = gb - g_measB.load(), ep = gpo - g_measP.load();
            while (eb > 180) eb -= 360;
            while (eb < -180) eb += 360;
            const float a = dt / 0.35f > 0.5f ? 0.5f : dt / 0.35f;
            s_cB += a * eb; s_cP += a * ep;
            auto clampf = [](float v, float l) { return v > l ? l : v < -l ? -l : v; };
            s_cB = clampf(s_cB, 20.f); s_cP = clampf(s_cP, 15.f);
        } else if (!want || !vr::g_config.aimCloseLoop) {
            const float step = 120.f * (dt > 0.1f ? 0.1f : dt);
            s_cB = std::fabs(s_cB) <= step ? 0 : s_cB - (s_cB > 0 ? step : -step);
            s_cP = std::fabs(s_cP) <= step ? 0 : s_cP - (s_cP > 0 ? step : -step);
        }
        g_corrB = s_cB; g_corrP = s_cP;
    }
    if (s_own) {
        float wp = s_baseP + (gpo + s_cP) / 57.2957795f;
        if (wp > 1.45f) wp = 1.45f;
        if (wp < -1.45f) wp = -1.45f;
        f[2] = f[3] = s_baseY - (gb + s_cB) / 57.2957795f;
        f[0] = wp;
        if (!want && nb == 0 && np == 0 && s_cB == 0 && s_cP == 0) s_own = false;   // back to the game's own value (= our base)
    }
    g_appB = nb; g_appP = np;
    g_ownA = s_own; g_baseYdA = s_baseY * 57.2957795f; g_basePdA = s_baseP * 57.2957795f;
    g_wYdA = f[2] * 57.2957795f; g_wPdA = f[0] * 57.2957795f; g_haveW = true;
    g_prevWrittenY = f[2]; g_prevWrittenP = f[0]; g_prevGameY = gy; g_prevGameP = gp; g_havePrev = true;
}

namespace hfw_aim {
bool Install() {
    bool ok = true;
    if (const uintptr_t a = hfw_sigs::Addr(hfw_sigs::Aiming)) {
        void* tramp = nullptr;
        MH_STATUS st = MH_CreateHook((void*)a, (void*)&HfwAimStub, &tramp);
        if (st == MH_OK) { g_hfwAimOrig = (uintptr_t)tramp; st = MH_EnableHook((void*)a); }
        LOG("aim: Aiming function hook %s", st == MH_OK ? "installed" : "FAILED");
        ok &= st == MH_OK;
    }
    // LocateHeadPitch (13 bytes: vmovups xmm0,[rsi+60h]; vmovups [rbx+4D0h],xmm0): a 5-byte jmp to a trampoline in
    // memory within 2 GB that replays them, stores rbx+0x4D0 (the player camera's input struct) and jumps back.
    if (const uintptr_t loc = hfw_sigs::Addr(hfw_sigs::LocateHeadPitch)) {
        static const uint8_t kLoc[13] = {0xC5, 0xF8, 0x10, 0x46, 0x60, 0xC5, 0xF8, 0x11, 0x83, 0xD0, 0x04, 0x00, 0x00};
        uint8_t* tr = nullptr;
        if (!memcmp((void*)loc, kLoc, 13)) {
            SYSTEM_INFO si; GetSystemInfo(&si);
            const uintptr_t gran = si.dwAllocationGranularity;
            for (uintptr_t a = (loc & ~(gran - 1)) - gran; a > loc - 0x7FF00000ull && !tr; a -= gran)
                tr = (uint8_t*)VirtualAlloc((void*)a, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
        }
        if (tr) {
            uint8_t* q = tr;
            memcpy(q, kLoc, 13); q += 13;                                     // the two original instructions
            const uint8_t pushRax[] = {0x50}; memcpy(q, pushRax, 1); q += 1;  // push rax
            const uint8_t lea[] = {0x48, 0x8D, 0x83, 0xD0, 0x04, 0x00, 0x00}; memcpy(q, lea, 7); q += 7;  // lea rax,[rbx+4D0h]
            const uint8_t movabs[] = {0x48, 0xA3}; memcpy(q, movabs, 2); q += 2;  // mov [imm64], rax
            const uint64_t gaddr = (uint64_t)&g_hfwLocated; memcpy(q, &gaddr, 8); q += 8;
            const uint8_t popRax[] = {0x58}; memcpy(q, popRax, 1); q += 1;    // pop rax
            const uint8_t jmp[] = {0xFF, 0x25, 0, 0, 0, 0}; memcpy(q, jmp, 6); q += 6;  // jmp [rip]
            const uint64_t back = loc + 13; memcpy(q, &back, 8); q += 8;
            FlushInstructionCache(GetCurrentProcess(), tr, (SIZE_T)(q - tr));
            uint8_t patch[13];
            memset(patch, 0x90, sizeof(patch));
            patch[0] = 0xE9;
            const int32_t rel = (int32_t)((intptr_t)tr - (intptr_t)(loc + 5));
            memcpy(patch + 1, &rel, 4);
            DWORD old;
            if (VirtualProtect((void*)loc, 13, PAGE_EXECUTE_READWRITE, &old)) {
                memcpy((void*)loc, patch, 13);
                VirtualProtect((void*)loc, 13, old, &old);
                FlushInstructionCache(GetCurrentProcess(), (void*)loc, 13);
                LOG("aim: player camera locator installed (trampoline %p)", tr);
            }
        } else LOG("aim: LocateHeadPitch site differs / no memory near it - head aim unavailable");
    }
    // HFW 0.27: Focus site (R.E.A.L. VR "Focus": mov [rbx+30h],rax; mov [rbx+38h],rcx; mov byte [rbx+2B0h],1 - 15
    // bytes): a 5-byte jmp to a near trampoline that replays them and stores rbx (the Focus object) - Focus active is
    // then read from [obj+0x2B0] (FocusActive()).
    if (const uintptr_t fs = hfw_sigs::Addr(hfw_sigs::Focus)) {
        static const uint8_t kFoc[15] = {0x48, 0x89, 0x43, 0x30, 0x48, 0x89, 0x4B, 0x38, 0xC6, 0x83, 0xB0, 0x02, 0x00, 0x00, 0x01};
        uint8_t* tr = nullptr;
        if (!memcmp((void*)fs, kFoc, 15)) {
            SYSTEM_INFO si; GetSystemInfo(&si);
            const uintptr_t gran = si.dwAllocationGranularity;
            for (uintptr_t a = (fs & ~(gran - 1)) - gran; a > fs - 0x7FF00000ull && !tr; a -= gran)
                tr = (uint8_t*)VirtualAlloc((void*)a, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
        }
        if (tr) {
            uint8_t* q = tr;
            memcpy(q, kFoc, 15); q += 15;
            const uint8_t a1[] = {0x50, 0x48, 0x89, 0xD8, 0x48, 0xA3}; memcpy(q, a1, 6); q += 6;   // push rax; mov rax,rbx; mov [imm64],rax
            const uint64_t gaddr = (uint64_t)&g_hfwFocusObj; memcpy(q, &gaddr, 8); q += 8;
            const uint8_t a2[] = {0x58, 0xFF, 0x25, 0, 0, 0, 0}; memcpy(q, a2, 7); q += 7;          // pop rax; jmp [rip]
            const uint64_t back = fs + 15; memcpy(q, &back, 8); q += 8;
            FlushInstructionCache(GetCurrentProcess(), tr, (SIZE_T)(q - tr));
            uint8_t patch[15];
            memset(patch, 0x90, sizeof(patch));
            patch[0] = 0xE9;
            const int32_t rel = (int32_t)((intptr_t)tr - (intptr_t)(fs + 5));
            memcpy(patch + 1, &rel, 4);
            DWORD old;
            if (VirtualProtect((void*)fs, 15, PAGE_EXECUTE_READWRITE, &old)) {
                memcpy((void*)fs, patch, 15);
                VirtualProtect((void*)fs, 15, old, &old);
                FlushInstructionCache(GetCurrentProcess(), (void*)fs, 15);
                LOG("aim: Focus locator installed at exe+0x%llX (trampoline %p)", (unsigned long long)(fs - (uintptr_t)GetModuleHandleW(nullptr)), tr);
            }
        } else LOG("aim: Focus site differs / no memory near it - focus detection unavailable");
    }
    const uintptr_t site = hfw_sigs::Addr(hfw_sigs::HeadPitch);
    static const uint8_t kOrig[17] = {0x48, 0x8B, 0xCE, 0xC5, 0xF8, 0x10, 0x00, 0xC5, 0xF8, 0x11, 0x43, 0x60, 0xC5, 0xFA, 0x10, 0x4B, 0x68};
    if (!site || memcmp((void*)site, kOrig, sizeof(kOrig))) { LOG("aim: HeadPitch site not found / differs - no input hook"); return false; }
    g_hfwInputBack = site + sizeof(kOrig);
    uint8_t patch[17];
    memset(patch, 0x90, sizeof(patch));
    patch[0] = 0xFF; patch[1] = 0x25; memset(patch + 2, 0, 4);
    const uint64_t target = (uint64_t)&HfwInputStub;
    memcpy(patch + 6, &target, 8);
    DWORD old;
    if (!VirtualProtect((void*)site, sizeof(patch), PAGE_EXECUTE_READWRITE, &old)) return false;
    memcpy((void*)site, patch, sizeof(patch));
    VirtualProtect((void*)site, sizeof(patch), old, &old);
    FlushInstructionCache(GetCurrentProcess(), (void*)site, sizeof(patch));
    LOG("aim: camera input hook installed at exe+0x%llX (dev: hfwvr_aim.trigger \"probe N\")",
        (unsigned long long)(site - (uintptr_t)GetModuleHandleW(nullptr)));
    return ok;
}
}  // namespace hfw_aim
