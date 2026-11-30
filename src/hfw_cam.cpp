// HFWVR: Horizon Forbidden West game camera hook.
//
// Site: CameraManager::Update (rva 0xA90A20 on 1.5.80.0, one caller) blends the camera stack (0x80-byte entries at
// [this+0x438], count [this+0x430]) and writes the result into the top entry; its last stores are
//   vmovss [r12-0Ch],xmm0 ; vmovss [r12-10h],xmm1 ; mov [r12-4],edx      (19 bytes, sig "PatchCamera")
// = the place R.E.A.L. VR hooks. The camera struct is at r12-0x78:
//   +0x00 / +0x08 / +0x10  position x, y, z (DOUBLES, world, Z up)
//   +0x18 v0 (3 floats)    camera right   (matrix column 0, world)
//   +0x24 v1               camera forward (column 1)
//   +0x30 v2               camera up      (column 2)
//   +0x40..               lens fields (logged; FOV / aspect TBD)
// Derived from R.E.A.L. VR's conversion to its own frame (x, z, -y) - see README 3.1 / FINDINGS.
//
// The patch: 14-byte absolute jmp at the site to a naked stub that runs the 3 original instructions (they are not
// RIP-relative), saves the volatile registers, calls OnCamera(r12) and jumps back to site + 19.
#include "hfw_cam.h"
#include <windows.h>
#include <cmath>
#include <cstring>
#include <cstdio>
#include <string>
#include "hfw_sigs.h"
#include "config.h"
#include "log.h"
#include "vr_shared.h"
#include "qpcprobe.h"
#include "stereo_render.h"
#include "render_size.h"
#include "hfw_aim.h"
#include "aim_probe.h"

namespace hfw_cam {

extern "C" void HfwCamStub();
extern "C" void __cdecl HfwCamHandler(uint8_t* r12);
extern "C" uintptr_t g_hfwCamBack = 0;

// Naked stub. Original instructions first (the stores the game was about to do), then our handler, then back.
__attribute__((naked)) void HfwCamStub() {
    __asm__ volatile(
        ".byte 0xC4,0xC1,0x7A,0x11,0x44,0x24,0xF4\n"   // vmovss [r12-0Ch], xmm0
        ".byte 0xC4,0xC1,0x7A,0x11,0x4C,0x24,0xF0\n"   // vmovss [r12-10h], xmm1
        ".byte 0x41,0x89,0x54,0x24,0xFC\n"             // mov [r12-4], edx
        "pushfq\n"
        "push %rax\n push %rcx\n push %rdx\n push %r8\n push %r9\n push %r10\n push %r11\n push %rbp\n"
        "mov %rsp, %rbp\n"
        "and $-16, %rsp\n"
        "sub $0x80, %rsp\n"
        "movups %xmm0, 0x20(%rsp)\n movups %xmm1, 0x30(%rsp)\n movups %xmm2, 0x40(%rsp)\n"
        "movups %xmm3, 0x50(%rsp)\n movups %xmm4, 0x60(%rsp)\n movups %xmm5, 0x70(%rsp)\n"
        "mov %r12, %rcx\n"
        "call HfwCamHandler\n"
        "movups 0x20(%rsp), %xmm0\n movups 0x30(%rsp), %xmm1\n movups 0x40(%rsp), %xmm2\n"
        "movups 0x50(%rsp), %xmm3\n movups 0x60(%rsp), %xmm4\n movups 0x70(%rsp), %xmm5\n"
        "mov %rbp, %rsp\n"
        "pop %rbp\n pop %r11\n pop %r10\n pop %r9\n pop %r8\n pop %rdx\n pop %rcx\n pop %rax\n"
        "popfq\n"
        "jmp *g_hfwCamBack(%rip)\n");
}

namespace {
struct CamStruct {
    double pos[3];
    float m[3][3];   // m[j] = column j: 0 right, 1 forward, 2 up (world, Z up)
    float lens[15];  // +0x3C..+0x77 (logged); the state is 0x78 bytes - never larger (next entry follows)
};
static_assert(offsetof(CamStruct, m) == 0x18, "layout");
static_assert(sizeof(CamStruct) == 0x78, "camera state size");

volatile long long g_calls = 0;
uint8_t* g_lastR12 = nullptr;
int g_distinct = 0;
uint8_t* g_seen[8] = {};
ULONGLONG g_nextLog = 0;
ULONGLONG g_nextTrig = 0;
float g_testYaw = 0, g_testPitch = 0;   // dev trigger (degrees)
float g_eyeTestYaw = 0;                 // dev: extra yaw on the right eye only (find the present lag)
int g_flashCountdown = 0;               // dev: camera updates until the one-frame flash
bool g_marker = false;                  // dev: right eye yaw = (its camera update serial % 4) * 6 deg
bool g_headsetFov = true;               // game FOV = headset FOV (dev "hf0|hf1")
bool g_camSync = true;                  // right-eye frame starts from the left frame's camera (CD CameraSync)
CamStruct g_leftCam;                    // left frame's camera before head / eye
bool g_haveLeftCam = false;
vrs::HeadSample g_pairHead;
double g_aimRayO[3] = {};   // HFW 0.30: the game's camera (aim ray) of the left eye update, before the undo
float g_aimRayD[3] = {};
bool g_aimRayEye0 = false;             // head pose of the current stereo pair (taken on the left frame)
long long g_eyeFrames[2] = {0, 0};
bool g_installed = false;
long long g_applied = 0;

// Decima world (Z up, Y forward) <-> OpenXR-style (x right, y up, -z forward): xr = (x, z, -y).
inline void DecToXr(const float d[3], float x[3]) { x[0] = d[0]; x[1] = d[2]; x[2] = -d[1]; }
inline void XrToDec(const float x[3], float d[3]) { d[0] = x[0]; d[1] = -x[2]; d[2] = x[1]; }

void CheckTrigger() {
    const ULONGLONG now = GetTickCount64();
    if (now < g_nextTrig) return;
    g_nextTrig = now + 500;
    const std::wstring path = vr::g_gameDir + L"\\hfwvr_cam.trigger";
    FILE* f = _wfopen(path.c_str(), L"rb");
    if (!f) return;
    char buf[128] = {};
    fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    DeleteFileW(path.c_str());
    float y = 0, p = 0;
    int n = 0;
    if (buf[0] == 'f') {  // flash: XR shot burst of 8 now, right eye pitched 30 deg on one update ~5 pairs later
        g_flashCountdown = 10;
        if (FILE* t = _wfopen((vr::g_gameDir + L"\\hfwvr_xrshot.trigger").c_str(), L"wb")) { fputs("8", t); fclose(t); }
        LOG("cam: dev: flash armed (XR shot burst of 8 requested)");
        return;
    }
    if (sscanf(buf, "m %d", &n) == 1) { g_marker = n != 0; LOG("cam: dev: lag marker %d (right eye yaw = (serial %% 4) * 6 deg)", n); return; }
    if (sscanf(buf, "e %f", &y) == 1) { g_eyeTestYaw = y; LOG("cam: dev: right eye extra yaw %.1f deg", y); return; }
    if (sscanf(buf, "hf%d", &n) == 1) { g_headsetFov = n != 0; LOG("cam: dev: HeadsetFov %d", n); return; }
    if (sscanf(buf, "ipd %f", &y) == 1) { vr::g_config.ipdScale = y; LOG("cam: dev: IpdScale %.2f", y); return; }
    if (sscanf(buf, "lag %d", &n) == 1) { vr::g_config.poseLatencyFrames = n; LOG("cam: dev: PoseLatencyFrames %d", n); return; }
    if (sscanf(buf, "ns%d", &n) == 1) { g_camSync = n != 0; LOG("cam: dev: CameraSync %d", n); return; }
    if (sscanf(buf, "t %f %f", &y, &p) >= 1) {
        g_testYaw = y; g_testPitch = p;
        LOG("cam: test rotation yaw %.1f pitch %.1f deg", y, p);
    } else {
        LOG("cam: trigger '%s' not understood (t yaw pitch)", buf);
    }
}

void LogStruct(const CamStruct* c, uint8_t* r12) {
    LOG("cam: %lld calls, top entry %p (%d distinct), pos (%.2f, %.2f, %.2f)", (long long)g_calls, r12 - 0x80, g_distinct,
        c->pos[0], c->pos[1], c->pos[2]);
    LOG("cam:   right (%.3f %.3f %.3f) fwd (%.3f %.3f %.3f) up (%.3f %.3f %.3f)", c->m[0][0], c->m[0][1], c->m[0][2],
        c->m[1][0], c->m[1][1], c->m[1][2], c->m[2][0], c->m[2][1], c->m[2][2]);
    const uint32_t* u = reinterpret_cast<const uint32_t*>(c->lens);
    LOG("cam:   lens +3C: %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f | %08X %08X %08X %08X | +6C %.4f +70 %08X +74 %.4f",
        c->lens[0], c->lens[1], c->lens[2], c->lens[3], c->lens[4], c->lens[5], c->lens[6], c->lens[7],
        u[8], u[9], u[10], u[11], c->lens[12], u[13], c->lens[14]);
    const uintptr_t gs = hfw_sigs::Addr(hfw_sigs::GameState), sb = hfw_sigs::Addr(hfw_sigs::StateByte),
                    mf = hfw_sigs::Addr(hfw_sigs::MenuFlag), sp = hfw_sigs::Addr(hfw_sigs::StatePtr);
    LOG("cam:   globals: GameState %08X StateByte %02X MenuFlag %02X StatePtr %p", gs ? *(volatile uint32_t*)gs : 0u,
        sb ? *(volatile uint8_t*)sb : 0u, mf ? *(volatile uint8_t*)mf : 0u, sp ? *(void* volatile*)sp : nullptr);
}

// Rotate the camera by the head (xr frame, camera-local) and offset the position. qHead: x y z w.
void ApplyRotation(CamStruct* c, const float qHead[4], const float posXr[3]) {
    // camera axes in xr world frame: right, up, back (= -forward)
    float R[3], U[3], F[3], B[3];
    DecToXr(c->m[0], R); DecToXr(c->m[2], U); DecToXr(c->m[1], F);
    B[0] = -F[0]; B[1] = -F[1]; B[2] = -F[2];
    float H[3][3];
    vrs::QuatToMat3(qHead, H);  // column-vector matrix: H[row][col]
    // new axis_k = sum_j H[j][k] * axis_j  (axis_0 = R, axis_1 = U, axis_2 = B)
    const float* ax[3] = {R, U, B};
    float nAx[3][3];
    for (int k = 0; k < 3; ++k)
        for (int i = 0; i < 3; ++i) nAx[k][i] = H[0][k] * ax[0][i] + H[1][k] * ax[1][i] + H[2][k] * ax[2][i];
    float nF[3] = {-nAx[2][0], -nAx[2][1], -nAx[2][2]};
    XrToDec(nAx[0], c->m[0]);
    XrToDec(nF, c->m[1]);
    XrToDec(nAx[1], c->m[2]);
    // position: head offset in camera-local xr axes (meters) -> world
    const float s = vr::g_config.worldScale;
    float w[3];
    for (int i = 0; i < 3; ++i) w[i] = (posXr[0] * R[i] + posXr[1] * U[i] + posXr[2] * B[i]) * s;
    float d[3];
    XrToDec(w, d);
    c->pos[0] += d[0]; c->pos[1] += d[1]; c->pos[2] += d[2];
}

// HFW head aim: undo the controller offset the head aim put into the game camera (bearing dB right +, pitch dP up +),
// so the rendered view = un-aimed game camera * head (= the aimed game camera's axis for yaw / pitch).
void RotAxis(float v[3], const float k[3], float ang) {  // Rodrigues, k unit
    const float c = std::cos(ang), s = std::sin(ang);
    const float d = k[0] * v[0] + k[1] * v[1] + k[2] * v[2];
    const float x[3] = {k[1] * v[2] - k[2] * v[1], k[2] * v[0] - k[0] * v[2], k[0] * v[1] - k[1] * v[0]};
    for (int i = 0; i < 3; ++i) v[i] = v[i] * c + x[i] * s + k[i] * d * (1 - c);
}
void UndoAim(CamStruct* c, float dB, float dP) {
    if (std::fabs(dB) < 0.01f && std::fabs(dP) < 0.01f) return;
    const float fw[3] = {c->m[1][0], c->m[1][1], c->m[1][2]};  // forward with the aim offset
    float r[3] = {c->m[0][0], c->m[0][1], c->m[0][2]};
    const float rl = std::sqrt(r[0] * r[0] + r[1] * r[1] + r[2] * r[2]);
    if (rl < 1e-4f) return;
    for (float& x : r) x /= rl;
    for (int j = 0; j < 3; ++j) RotAxis(c->m[j], r, -dP * 0.0174532925f);   // pitch down by dP about the camera right
    const float z[3] = {0, 0, 1};
    for (int j = 0; j < 3; ++j) RotAxis(c->m[j], z, dB * 0.0174532925f);    // bearing back by dB (CCW about world up)
    // HFW 0.24 (user: aiming with the controller moved the whole view): the game's third-person camera orbits its
    // pivot, so the offset also moved its POSITION. Pivot = pos + fwd_offset * d; the camera without the offset sits at
    // pivot - fwd * d. Only the crosshair / arrow direction keep the offset.
    if (vr::g_config.aimHoldView) {
        float d = hfw_aim::OrbitDistance();
        static float s_d = 2.0f;
        if (d >= 0) s_d = d; else d = s_d;   // 0.31: 0 in first person
        for (int i = 0; i < 3; ++i) c->pos[i] += (double)((fw[i] - c->m[1][i]) * d);
    }
}

void YawPitchQuat(float yawDeg, float pitchDeg, float q[4]) {
    const float y = yawDeg * 0.0174532925f * 0.5f, p = pitchDeg * 0.0174532925f * 0.5f;
    const float qy[4] = {0, std::sin(y), 0, std::cos(y)};
    const float qp[4] = {std::sin(p), 0, 0, std::cos(p)};
    vrs::QuatMul(qy, qp, q);
}
// Headset FOV through the game's own lens (so the game projects AND culls for it). The game derives its vertical
// FOV as tanV = tan(hfov / 2) / min(16:9, aspect) (render camera, disassembly after the site) and the horizontal one
// from tanV * aspect. Pick tanV so that both the headset's vertical and horizontal half-angles are covered at the
// render aspect, write hfov * zoom into +0x40 (+0x40 / +0x44 = hfov), and record exactly that for the submission.
// h == nullptr or HeadsetFov off: the game's own FOV is recorded unchanged.
void RecordUse(CamStruct* c, const vrs::Pose& abs, int eye, const vrs::HeadSample* h) {
    vrs::UsedSample u;
    u.valid = true;
    u.abs = abs;
    float aspect = render_size::BackbufferAspect();  // test 011: the game kept 2048 x 1152 although the window was resized
    if (!(aspect > 0.2f && aspect < 5.f)) aspect = 16.0f / 9.0f;
    const float zoom = c->lens[2] > 0.01f ? c->lens[2] : 1.0f;
    const float k = aspect < 16.0f / 9.0f ? aspect : 16.0f / 9.0f;
    if (h && g_headsetFov) {
        const float s = vr::g_config.fovScale > 0.5f ? vr::g_config.fovScale : 1.0f;
        float tv, th;
        if (eye >= 0) {
            tv = (h->eyeTan[eye][0] > h->eyeTan[eye][1] ? h->eyeTan[eye][0] : h->eyeTan[eye][1]) * s;
            th = (h->eyeTan[eye][2] > h->eyeTan[eye][3] ? h->eyeTan[eye][2] : h->eyeTan[eye][3]) * s;
        } else {
            tv = (h->tanUp > h->tanDown ? h->tanUp : h->tanDown) * s;
            th = (h->tanLeft > h->tanRight ? h->tanLeft : h->tanRight) * s;
        }
        float tanV = tv > th / aspect ? tv : th / aspect;
        if (tanV > 5.f) tanV = 5.f;
        const float hfov = 2.f * std::atan(tanV * k) * 57.2957795f;
        c->lens[1] = hfov * zoom;
        u.tanHalfV = tanV;
        u.tanHalfH = tanV * aspect;
        static ULONGLONG s_next = 0;
        if (GetTickCount64() >= s_next) {
            s_next = GetTickCount64() + 30000;
            LOG("cam: headset FOV: eye %d tan V %.3f H %.3f, render aspect %.3f -> game hfov %.1f deg (zoom %.3f), submitted %.1f x %.1f deg",
                eye, tv, th, aspect, hfov, zoom, 2 * std::atan(u.tanHalfH) * 57.2958f, 2 * std::atan(u.tanHalfV) * 57.2958f);
        }
    } else {
        float hfov = c->lens[1] / zoom;
        if (!(hfov > 10 && hfov < 170)) hfov = 70;
        u.tanHalfV = std::tan(hfov * 0.5f * 0.0174532925f) / k;
        u.tanHalfH = u.tanHalfV * aspect;
    }
    u.presentTag = vrs::PresentCount();
    u.eye = eye;
    for (int i = 0; i < 3; ++i) { u.camFwd[i] = c->m[1][i]; u.camPos[i] = c->pos[i]; }
    vrs::RecordUsed(u);
}
}  // namespace

extern "C" void __cdecl HfwCamHandler(uint8_t* r12) {
    auto* c = reinterpret_cast<CamStruct*>(r12 - 0x78);
    if (++g_calls == 1) {
        qpcprobe::SetMainThread(GetCurrentThreadId());
        LOG("cam: first camera update on thread %lu; call stack (find the main loop):", GetCurrentThreadId());
        // raw stack scan: words that point just after a CALL in the exe's .text (the stub has no unwind data)
        const uintptr_t base = (uintptr_t)GetModuleHandleW(nullptr);
        volatile uintptr_t marker = 0;
        const uintptr_t* sp = (const uintptr_t*)&marker;
        NT_TIB* tib = (NT_TIB*)NtCurrentTeb();
        const uintptr_t* top = (const uintptr_t*)tib->StackBase;
        int shown = 0;
        for (const uintptr_t* w = sp; w < top && shown < 28; ++w) {
            const uintptr_t a = *w;
            if (a < base + 0x1000 || a >= base + 0x174A000) continue;
            const uint8_t* q = (const uint8_t*)a;
            const bool call = q[-5] == 0xE8 || (q[-6] == 0xFF && (q[-5] & 0x38) == 0x10) || (q[-2] == 0xFF && (q[-1] & 0xF8) == 0xD0) ||
                              (q[-3] == 0xFF && (q[-2] & 0x38) == 0x10) || (q[-7] == 0xFF && (q[-6] & 0x38) == 0x10);
            if (!call) continue;
            LOG("cam:   stack+0x%llX exe+0x%llX", (unsigned long long)((uintptr_t)w - (uintptr_t)sp), (unsigned long long)(a - base));
            ++shown;
        }
    }
    if (r12 != g_lastR12) {
        g_lastR12 = r12;
        bool known = false;
        for (int i = 0; i < g_distinct && i < 8; ++i) known |= g_seen[i] == r12;
        if (!known && g_distinct < 8) { g_seen[g_distinct] = r12; LOG("cam: new camera stack top %p (#%d)", r12 - 0x80, ++g_distinct); }
    }
    CheckTrigger();
    {   // the game's own camera direction (before the head): forward = column 1, world Z up
        const float* fw = c->m[1];
        hfw_aim::SetGameCamera(std::atan2(fw[0], fw[1]) * 57.2957795f, std::asin(fw[2] > 1 ? 1 : fw[2] < -1 ? -1 : fw[2]) * 57.2957795f);
        hfw_aim::Poll();
    }
    const ULONGLONG now = GetTickCount64();
    if (now >= g_nextLog) { g_nextLog = now + 10000; LogStruct(c, r12); }

    if (g_testYaw != 0 || g_testPitch != 0) {
        float q[4]; YawPitchQuat(g_testYaw, g_testPitch, q);
        const float z[3] = {0, 0, 0};
        ApplyRotation(c, q, z);
    }
    const int eye = stereo_render::NextEye();  // -1 mono / not stereo yet, 0 left, 1 right (synchronized)
    if (eye >= 0 && vr::g_config.vrMode == 2) {
        static float s_aimB = 0, s_aimP = 0;
        if (eye == 0) {
            g_leftCam = *c; g_haveLeftCam = true;
            g_pairHead = vrs::LatestHead();
            {
                const float* fw = c->m[1];
                hfw_aim::UndoOffsets(std::atan2(fw[0], fw[1]) * 57.2957795f, std::asin(fw[2] > 1 ? 1 : fw[2] < -1 ? -1 : fw[2]) * 57.2957795f,
                                     &s_aimB, &s_aimP);
            }
        } else if (g_camSync && g_haveLeftCam) {
            *c = g_leftCam;  // same camera state for both eyes of the pair (turning / follow camera between frames)
        }
        {
            float fw0[3] = {c->m[1][0], c->m[1][1], c->m[1][2]};   // the game's aim axis (before the undo)
            const double pos0[3] = {c->pos[0], c->pos[1], c->pos[2]};
            if (eye == 0) { memcpy(g_aimRayD, fw0, sizeof(fw0)); memcpy(g_aimRayO, pos0, sizeof(pos0)); g_aimRayEye0 = true; }
            UndoAim(c, s_aimB, s_aimP);
            // HFW 0.29 check: the game's aim axis seen in the view frame (= the undone camera) vs the crosshair
            static ULONGLONG s_next = 0;
            if (eye == 0 && (s_aimB != 0 || s_aimP != 0) && GetTickCount64() >= s_next) {
                s_next = GetTickCount64() + 1000;
                const float* R = c->m[0]; const float* F = c->m[1]; const float* U = c->m[2];
                const float x = fw0[0] * R[0] + fw0[1] * R[1] + fw0[2] * R[2], y = fw0[0] * F[0] + fw0[1] * F[1] + fw0[2] * F[2],
                            z = fw0[0] * U[0] + fw0[1] * U[1] + fw0[2] * U[2];
                float cb = 0, cp = 0, ab = 0, ap = 0;
                hfw_aim::AppliedOffsets(&ab, &ap);
                hfw_aim::CrosshairOffsets(&cb, &cp);
                LOG("aim: check: game aim axis in the view %.1f / %.1f deg, wanted %.1f / %.1f, crosshair %.1f / %.1f (base pitch %.1f), "
                    "ray hit %.1f m past the pivot, HUD at %.1f m",
                    std::atan2(x, y) * 57.2957795f, std::asin(z > 1 ? 1 : z < -1 ? -1 : z) * 57.2957795f, ab, ap, cb, cp,
                    std::asin(F[2] > 1 ? 1 : F[2] < -1 ? -1 : F[2]) * 57.2957795f, aim_probe::HitPastPivot(), hfw_aim::CrosshairDistance());
            }
        }
        ++g_eyeFrames[eye];
        const vrs::HeadSample& h = g_pairHead;
        if (h.valid) {
            vrs::Pose rel, abs;
            vrs::PoseMul(h.rel, h.eye[eye], &rel);
            vrs::PoseMul(h.abs, h.eye[eye], &abs);
            const float ipd = vr::g_config.ipdScale;
            if (ipd != 1.0f) {  // dev: scale the eye offset (0 = both eyes at the head centre)
                vrs::Pose e = h.eye[eye];
                for (float& v : e.p) v *= ipd;
                vrs::PoseMul(h.rel, e, &rel);
            }
            const float extra = g_marker ? (float)((vrs::LatestSerial(1) + 1) % 4) * 6.0f : g_eyeTestYaw;  // serial this update gets
            float flashPitch = 0;
            if (g_flashCountdown > 0 && --g_flashCountdown == 0) {
                if (eye == 1) { flashPitch = 30; LOG("cam: dev: FLASH on right-eye camera update #%u (present %llu)", vrs::LatestSerial(1) + 1, (unsigned long long)vrs::PresentCount()); }
                else g_flashCountdown = 1;  // next update (right eye)
            }
            if (eye == 1 && (extra != 0 || flashPitch != 0)) {
                float q[4]; YawPitchQuat(extra, flashPitch, q);
                float qn[4]; vrs::QuatMul(rel.q, q, qn); memcpy(rel.q, qn, sizeof(qn));
            }
            ApplyRotation(c, rel.q, rel.p);
            ++g_applied;
            if (eye == 0 && g_aimRayEye0) {   // HFW 0.30: aim probe (the game ray vs this eye's rendered camera)
                g_aimRayEye0 = false;
                aim_probe::NoteCamera(c->pos, c->m[0], c->m[2], c->m[1], g_aimRayO, g_aimRayD, hfw_aim::LastOrbitDistance());
            }
            RecordUse(c, abs, eye, &h);
        }
    } else if (vr::g_config.vrMode == 1 || vr::g_config.vrMode == 2) {
        const vrs::HeadSample h = vrs::LatestHead();
        if (h.valid) {
            float aB = 0, aP = 0;
            {
                const float* fw = c->m[1];
                hfw_aim::UndoOffsets(std::atan2(fw[0], fw[1]) * 57.2957795f, std::asin(fw[2] > 1 ? 1 : fw[2] < -1 ? -1 : fw[2]) * 57.2957795f,
                                     &aB, &aP);
            }
            UndoAim(c, aB, aP);
            ApplyRotation(c, h.rel.q, h.rel.p);
            ++g_applied;
            RecordUse(c, h.abs, -1, &h);
        }
    }
    static ULONGLONG s_next = 0;
    if (now >= s_next && (g_eyeFrames[0] | g_eyeFrames[1])) {
        s_next = now + 10000;
        LOG("cam: stereo frames left %lld right %lld (CameraSync %d, extra right yaw %.1f)", g_eyeFrames[0], g_eyeFrames[1],
            (int)g_camSync, g_eyeTestYaw);
    }
}

bool Install() {
    const uintptr_t site = hfw_sigs::Addr(hfw_sigs::PatchCamera);
    if (!site) { LOG("cam: PatchCamera site not found - no camera hook"); return false; }
    static const uint8_t kOrig[19] = {0xC4, 0xC1, 0x7A, 0x11, 0x44, 0x24, 0xF4, 0xC4, 0xC1, 0x7A,
                                      0x11, 0x4C, 0x24, 0xF0, 0x41, 0x89, 0x54, 0x24, 0xFC};
    if (memcmp((void*)site, kOrig, sizeof(kOrig))) { LOG("cam: site bytes differ - not patched"); return false; }
    g_hfwCamBack = site + sizeof(kOrig);
    uint8_t patch[19];
    memset(patch, 0x90, sizeof(patch));
    patch[0] = 0xFF; patch[1] = 0x25; memset(patch + 2, 0, 4);  // jmp [rip+0]
    const uint64_t target = (uint64_t)&HfwCamStub;
    memcpy(patch + 6, &target, 8);
    DWORD old;
    if (!VirtualProtect((void*)site, sizeof(patch), PAGE_EXECUTE_READWRITE, &old)) { LOG("cam: VirtualProtect failed"); return false; }
    memcpy((void*)site, patch, sizeof(patch));
    VirtualProtect((void*)site, sizeof(patch), old, &old);
    FlushInstructionCache(GetCurrentProcess(), (void*)site, sizeof(patch));
    g_installed = true;
    LOG("cam: camera hook installed at exe+0x%llX -> stub %p (trigger hfwvr_cam.trigger \"t yaw pitch\")",
        (unsigned long long)(site - (uintptr_t)GetModuleHandleW(nullptr)), (void*)&HfwCamStub);
    return true;
}

bool Installed() { return g_installed; }
long long Calls() { return g_calls; }
long long Applied() { return g_applied; }

void SetCameraSync(bool on) { g_camSync = on; LOG("cam: stereo test: right eye copies the left camera %d", (int)on); }
}  // namespace hfw_cam
