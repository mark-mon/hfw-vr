// HFWVR: the game camera hook (Crimson Desert, found in tests 008 / 009).
// The per-frame function exe+0x4150980 (build 26776744) calls the main view getter
//   GetMainViewProj(rcx = scene/renderer, rdx = float view[16] out, r8 = float proj[16] out, r9 = camera object)
// (exe+0x3C4B490) with two identity matrices on its stack; the results are the game camera seen in memory:
// view = row-vector world->camera (columns = camera axes), proj = reversed-Z infinite, near 0.2.
// Found by signature (no fixed offsets): the getter's prologue, else its call site in the per-frame function.
// Stage 2 test: hfwvr_camyaw.trigger (degrees) rotates the returned view matrix by that yaw - does the picture turn?
#include "camhook.h"
#include "jitprobe.h"
#include "jittersync.h"

#include <windows.h>

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include "aim.h"
#include <vector>

#include "MinHook.h"
#include "config.h"
#include "log.h"
#include "vr_shared.h"
#include "stereo_render.h"
#include "render_features.h"
#include "stackdump.h"
#include <intrin.h>

namespace camhook {
namespace {

using GetViewProj_t = void*(__fastcall*)(void*, float*, float*, void*);
GetViewProj_t o_GetViewProj = nullptr;
uintptr_t g_target = 0;
uintptr_t g_mainRet = 0;   // return address of the main view's call (per-frame function): only that view follows the head
std::atomic<long> g_mainCalls{0}, g_hmdApplied{0};
std::atomic<long> g_calls{0};
std::atomic<float> g_yawDeg{0.f};
uintptr_t g_cullSites[8] = {};
std::atomic<int> g_nCull{0};
float g_lastView[16], g_lastProj[16];
std::atomic<bool> g_haveLast{false};
std::atomic<bool> g_loggedStereo{false};
std::atomic<int> g_flashReq{0};            // frames left to flash
std::atomic<bool> g_sitesOn{false};         // dev: hfwvr_camsites.trigger -> per-call-site histogram for 2 s
struct SiteRec { uintptr_t ret; long n; float fwd[3], pos[3], sx, sy; };
SiteRec g_sites[32];
int g_nSites = 0;
SRWLOCK g_siteLock = SRWLOCK_INIT;            // dev: hfwvr_flash.trigger -> next main update turned 180 deg (one frame)
std::atomic<long long> g_flashPresent{-1};
int g_flashN = 1;
int g_flashStride = 1;
uintptr_t g_flashSite = 0;  // dev: flash calls returning here (0 = the main call)
std::atomic<bool> g_noProj{false};  // dev: hfwvr_noproj.trigger "1" -> keep the game projection  // present count when the flashed camera was built

// "48 8B C4 ?? ..." with "??" wildcards -> bytes + mask
bool ParsePattern(const char* s, std::vector<uint8_t>& b, std::vector<bool>& m) {
    while (*s) {
        while (*s == ' ') ++s;
        if (!*s) break;
        if (s[0] == '?') { b.push_back(0); m.push_back(false); s += (s[1] == '?') ? 2 : 1; continue; }
        unsigned v = 0;
        if (sscanf_s(s, "%2x", &v) != 1) return false;
        b.push_back((uint8_t)v);
        m.push_back(true);
        s += 2;
    }
    return !b.empty();
}

// All matches of a pattern in the exe's executable sections (read with ReadProcessMemory: the copy protection
// kills the process on any access violation).
std::vector<uintptr_t> FindAll(const char* pattern, size_t maxHits = 4) {
    std::vector<uint8_t> pb;
    std::vector<bool> pm;
    std::vector<uintptr_t> out;
    if (!ParsePattern(pattern, pb, pm)) return out;
    auto* base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
    auto* sec = IMAGE_FIRST_SECTION(nt);
    const size_t chunk = 1 << 20, n = pb.size();
    std::vector<uint8_t> buf(chunk + n);
    for (int s = 0; s < nt->FileHeader.NumberOfSections; ++s) {
        if (!(sec[s].Characteristics & IMAGE_SCN_MEM_EXECUTE)) continue;
        uint8_t* p0 = base + sec[s].VirtualAddress;
        const size_t size = sec[s].Misc.VirtualSize;
        for (size_t off = 0; off < size; off += chunk) {
            const size_t len = (size - off < chunk + n) ? size - off : chunk + n;
            SIZE_T got = 0;
            if (!ReadProcessMemory(GetCurrentProcess(), p0 + off, buf.data(), len, &got) || got != len) continue;
            for (size_t i = 0; i + n <= len && i < chunk; ++i) {
                if (buf[i] != pb[0]) continue;
                size_t k = 1;
                while (k < n && (!pm[k] || buf[i + k] == pb[k])) ++k;
                if (k == n) {
                    out.push_back((uintptr_t)(p0 + off + i));
                    if (out.size() >= maxHits) return out;
                }
            }
        }
    }
    return out;
}

void Mul(const float* a, const float* b, float* o) {  // row-major 4x4, o = a * b
    float t[16];
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c)
            t[r * 4 + c] = a[r * 4 + 0] * b[0 * 4 + c] + a[r * 4 + 1] * b[1 * 4 + c] + a[r * 4 + 2] * b[2 * 4 + c] +
                           a[r * 4 + 3] * b[3 * 4 + c];
    memcpy(o, t, sizeof(t));
}

// VRMode Mono / Native: the main view follows the headset.
// Game camera space is LEFT-handed (x right, y up, +z forward: projection [2][3] = +1); OpenXR is right-handed with
// -z forward, so the head pose is mirrored in z: Mg = S M S, tg = S p (S = diag(1, 1, -1)).
// Row-vector view V (world -> camera); head H in camera space: V' = V * T(-tg) * Mg  (rows a -> a Mg, row 3 - tg Mg).
// Projection: symmetric, covering the headset's field of view (union of both eyes in Mono).
thread_local float t_posOff[3] = {0, 0, 0};
thread_local bool t_posPending = false;
inline float tg0(const float* t, const float* v, int r) { return t[0] * v[r * 4 + 0] + t[1] * v[r * 4 + 1] + t[2] * v[r * 4 + 2]; }

// Camera world position (transform struct: +0x1C float x, y, z local to the sector at +0x28 / +0x2A int16).
using CamPos_t = void*(__fastcall*)(void*, uint8_t*);
CamPos_t o_CamPos = nullptr;
uintptr_t g_posRet = 0;
std::atomic<long> g_posApplied{0};
std::atomic<long> g_nodeCalls{0}, g_nodeApplied{0};
// User Nov 24: the title -> game "dream tunnel" sequence was head-locked: its render camera is not the gameplay
// camera node (a scripted camera), so the head we put into the node never reached the picture and the render view
// added only the eye offsets. The render camera's position is compared with the node's (Hk_CamPos); when they differ
// the render view applies the full head itself.
float g_nodePos[3] = {};
int16_t g_nodeSec[2] = {};
std::atomic<bool> g_nodeRendered{true};
int g_nodeMatchRun = 0, g_nodeMissRun = 0;

// User Nov 25: in cinematics the ground was at the wrong depth again (the same as before EyeInNode). In gameplay the
// terrain reads the camera node's position, which now carries the eye offset; a scripted / cutscene camera is not the
// node, so only the render view's own read (g_posRet) got the eye offset and every other read of that camera
// (terrain, ...) got the centre. While the camera is scripted, every GetCamTransform of the rendered camera object gets
// the current eye's offset too (ScriptedEyeFix; dev hfwvr_aim.trigger "nc0|nc1|nc-").
std::atomic<void*> g_renderCamObj{nullptr};
std::atomic<bool> g_srcActive{false};  // cutscene head at the source carries head + eye this frame (no render-view head, no ScriptedEyeFix)
float g_offByEye[2][3] = {};
thread_local int t_posEye = -1;
std::atomic<int> g_scriptFixDev{-1};
struct ExtraSite { uintptr_t ret; long n; bool mainThread; };
ExtraSite g_extra[16] = {};
SRWLOCK g_extraLock = SRWLOCK_INIT;
std::atomic<long> g_extraTotal{0};
DWORD g_mainTid = 0;
bool ScriptFixWanted() { const int d = g_scriptFixDev.load(); return d >= 0 ? d == 1 : vr::g_config.scriptedEyeFix; }

void* __fastcall Hk_CamPos(void* cam, uint8_t* out) {
    void* r = o_CamPos(cam, out);
    if (out && cam && !(t_posPending && (uintptr_t)_ReturnAddress() == g_posRet) && cam == g_renderCamObj.load(std::memory_order_relaxed) &&
        !g_nodeRendered.load(std::memory_order_relaxed) && ScriptFixWanted() && !g_srcActive.load(std::memory_order_relaxed)) {
        const int e = stereo_render::SyncPass();
        if (e == 0 || e == 1) {
            float* p = reinterpret_cast<float*>(out + 0x1C);
            for (int i = 0; i < 3; ++i) p[i] += g_offByEye[e][i];
            g_extraTotal.fetch_add(1, std::memory_order_relaxed);
            const uintptr_t ra = (uintptr_t)_ReturnAddress();
            AcquireSRWLockExclusive(&g_extraLock);
            int k = 0;
            while (k < 16 && g_extra[k].ret && g_extra[k].ret != ra) ++k;
            if (k < 16) { if (!g_extra[k].ret) g_extra[k] = {ra, 0, GetCurrentThreadId() == g_mainTid}; ++g_extra[k].n; }
            ReleaseSRWLockExclusive(&g_extraLock);
        }
    }
    if (t_posPending && (uintptr_t)_ReturnAddress() == g_posRet && out) {
        t_posPending = false;
        g_renderCamObj = cam;
        g_mainTid = GetCurrentThreadId();
        if (t_posEye == 0 || t_posEye == 1) memcpy(g_offByEye[t_posEye], t_posOff, sizeof(t_posOff));
        float* p = reinterpret_cast<float*>(out + 0x1C);
        if (g_nodeApplied.load(std::memory_order_relaxed) > 0) {  // is the rendered camera the node we put the head into?
            int16_t sec[2];
            memcpy(sec, out + 0x28, 4);
            const float dx = p[0] - g_nodePos[0], dy = p[1] - g_nodePos[1], dz = p[2] - g_nodePos[2];
            const bool match = sec[0] == g_nodeSec[0] && sec[1] == g_nodeSec[1] && dx * dx + dy * dy + dz * dz < 4.0f;
            if (match) { g_nodeMissRun = 0; if (++g_nodeMatchRun == 3 && !g_nodeRendered.exchange(true))
                    LOG("camhook: the render camera is the game camera again -> head via the camera node"); }
            else { g_nodeMatchRun = 0; if (++g_nodeMissRun == 3 && g_nodeRendered.exchange(false))
                    LOG("camhook: the render camera is not the game camera (scripted / cutscene camera, %.1f m away) -> head applied in the render view",
                        sqrtf(dx * dx + dy * dy + dz * dz)); }
        }
        for (int i = 0; i < 3; ++i) p[i] += t_posOff[i];
        if (g_posApplied.fetch_add(1) == 0)
            LOG("camhook: eye / head offset applied to the render camera position (%.3f %.3f %.3f m)", t_posOff[0], t_posOff[1], t_posOff[2]);
    }
    return r;
}

// The game's own camera for this update (before the head pose): yaw / pitch of its forward axis, vertical FOV.
// Head aim (aim.cpp) steers the game camera towards the head with these; the log shows FOV changes (aim zoom?).
std::atomic<float> g_gYaw{0}, g_gPitch{0}, g_gFovY{0};
std::atomic<uint64_t> g_gSerial{0};
void NoteGameCamera(const float* v, const float* p) {
    const float fx = v[2], fy = v[6], fz = v[10];  // view columns = camera axes in world; column 2 = forward (+z)
    const float yaw = atan2f(fx, fz) * 57.29578f, pitch = asinf(fy < -1 ? -1 : fy > 1 ? 1 : fy) * 57.29578f;
    const float fov = p[5] > 1e-4f ? 2.f * atanf(1.f / p[5]) * 57.29578f : 0.f;
    const float old = g_gFovY.exchange(fov);
    g_gYaw = yaw;
    g_gPitch = pitch;
    ++g_gSerial;
    {   // dev: hfwvr_camlog.trigger "N" -> game camera every 100 ms for N seconds
        static ULONGLONG s_poll = 0, s_until = 0, s_next = 0;
        const ULONGLONG now = GetTickCount64();
        if (now - s_poll > 500) {
            s_poll = now;
            const std::wstring trig = vr::g_gameDir + L"\\hfwvr_camlog.trigger";
            if (GetFileAttributesW(trig.c_str()) != INVALID_FILE_ATTRIBUTES) {
                int secs = 10;
                if (FILE* f = _wfopen(trig.c_str(), L"r")) { if (fscanf(f, "%d", &secs) != 1) secs = 10; fclose(f); }
                DeleteFileW(trig.c_str());
                s_until = now + (ULONGLONG)secs * 1000;
            }
        }
        if (now < s_until && now >= s_next) {
            s_next = now + 100;
            const float px = -(v[12] * v[0] + v[13] * v[1] + v[14] * v[2]), py = -(v[12] * v[4] + v[13] * v[5] + v[14] * v[6]),
                        pz = -(v[12] * v[8] + v[13] * v[9] + v[14] * v[10]);
            LOG("GAMECAM yaw %.2f pitch %.2f fov %.2f pos %.2f %.2f %.2f", yaw, pitch, fov, px, py, pz);
        }
    }
    static int s_logs = 0;
    if (old > 0 && fabsf(fov - old) > 0.02f * old && s_logs < 400) {
        ++s_logs;
        LOG("camhook: game camera FOV %.1f -> %.1f deg (yaw %.1f pitch %.1f)", old, fov, yaw, pitch);
    }
}

// ---- Head in the game camera (HeadInCamera, the R.E.A.L. VR method - user Nov 22 pointed us at it)
// exe+0xD93210 (build 26776744) = CameraApply(controller, state, ...): builds the camera node transform from the
// controller's state (state+0x20 local position, +0x2C / +0x2E int16 sector, +0x30 orientation quaternion x y z w,
// +0x44 FOV) and writes it with SetCamTransform (exe+0x3C14420). The head pose is put into the state only for that
// call (restored after), so the camera NODE carries the head - aiming, crosshair ray, culling, compass and the render
// view all follow the head - while the controller's own yaw / pitch never sees it (no feedback).
using CamApply_t = void(__fastcall*)(void*, uint8_t*, uint8_t, uint8_t);
CamApply_t o_CamApply = nullptr;
std::atomic<bool> g_nodeInstalled{false};
std::atomic<int> g_nodeDev{-1};               // dev: -1 config, 0 off, 1 on
std::atomic<float> g_nodeTestYaw{0}, g_nodeTestPitch{0};
vrs::HeadSample g_nodeHead;                   // the head pose the node got (main thread)

// ---- Cutscene head at the source (R.E.A.L. VR's CutsceneCamera method, user Nov 25) ----------------------------------
// The camera getter (exe+0x3C4B490, GetViewProj) blends a stack of camera objects: scene+0x1C0 = count, [scene+0x1B8]
// = array of entries, entry[0] = component pointer (camera object = component - 0x28), entry+8 = blend data. Each camera
// object keeps its local transform at +0x50 (0x2C bytes, the GetCamTransform layout: +0x0C quat xyzw, +0x1C pos, +0x28
// sector) - R.E.A.L. VR's stub (on the FOV blend `vmulss xmm2,xmm1,xmm9; vaddss xmm3,xmm2,xmm3; vmovss [rbx+9Ch],xmm3`,
// exe+0x3C4BD15 now; its pattern had [rdi+9Ch]) writes the head there (component + 0x34 = object + 0x5C).
// While the rendered camera is scripted, every stack camera that is not the gameplay node gets q = q * q_head and
// pos += q * head + q_new * eye (as CameraApply does for the node) before each getter call. Keep scheme: the game's own
// value is remembered and put back first whenever the object still holds what we wrote (no accumulation); a new value
// from the game replaces it. Objects that leave the stack are forgotten without writing (they may be freed).
bool NodeWanted();
std::atomic<int> g_srcDev{-1};
bool SrcWanted() { const int d = g_srcDev.load(); return d >= 0 ? d == 1 : vr::g_config.scriptedAtSource; }
struct SrcCam { uint8_t* obj = nullptr; uint8_t orig[0x2C]; uint8_t wr[0x2C]; bool seen = false; };
SrcCam g_srcCams[8];
vrs::HeadSample g_srcHead;   // head pose written this frame (ApplyHead records it as the used pose)
long long g_srcKey = -1;     // present * 2 + pass of g_srcHead
long g_srcN = 0, g_srcFresh = 0, g_srcKept = 0;
ULONGLONG g_srcLogAt = 0;
bool g_srcWas = false;

static void SourceHead(uint8_t* scene) {
    const bool want = SrcWanted() && NodeWanted() && !g_nodeRendered.load(std::memory_order_relaxed);
    int n = 0;
    uint8_t** arr = nullptr;
    if (scene) { n = *reinterpret_cast<int*>(scene + 0x1C0); arr = *reinterpret_cast<uint8_t***>(scene + 0x1B8); }
    if (n < 0 || n > 16 || !arr) n = 0;
    for (auto& c : g_srcCams) c.seen = false;
    int applied = 0;
    const int pass = stereo_render::SyncPass();
    if (want) {
        const long long key = (long long)vrs::PresentCount() * 2 + (pass < 0 ? 0 : pass);
        if (key != g_srcKey) { g_srcHead = vrs::LatestHead(); g_srcKey = key; }
    }
    const vrs::HeadSample& h = g_srcHead;
    for (int i = 0; i < n; ++i) {
        uint8_t* e = arr[i];
        if (!e) continue;
        uint8_t* comp = *reinterpret_cast<uint8_t**>(e);
        if (!comp) continue;
        uint8_t* obj = comp - 0x28;
        uint8_t* tr = obj + 0x50;
        SrcCam* sc = nullptr;
        for (auto& c : g_srcCams) if (c.obj == obj) { sc = &c; break; }
        if (sc) sc->seen = true;
        const bool ours = sc && memcmp(tr, sc->wr, 0x2C) == 0;
        if (!want || !h.valid) {  // off: give the game back its own value if it still holds ours
            if (ours) memcpy(tr, sc->orig, 0x2C);
            if (sc) sc->obj = nullptr;
            continue;
        }
        uint8_t base[0x2C];
        memcpy(base, ours ? sc->orig : tr, 0x2C);
        // the gameplay node (what CameraApply wrote) is left alone - it already carries the head
        float bp[3];
        int16_t bs[2];
        memcpy(bp, base + 0x1C, 12);
        memcpy(bs, base + 0x28, 4);
        const float dx = bp[0] - g_nodePos[0], dy = bp[1] - g_nodePos[1], dz = bp[2] - g_nodePos[2];
        if (bs[0] == g_nodeSec[0] && bs[1] == g_nodeSec[1] && dx * dx + dy * dy + dz * dz < 0.25f) {
            if (ours) memcpy(tr, sc->orig, 0x2C);
            if (sc) sc->obj = nullptr;
            continue;
        }
        if (!sc) {
            for (auto& c : g_srcCams) if (!c.obj) { sc = &c; break; }
            if (!sc) continue;
            sc->obj = obj;
            sc->seen = true;
        }
        if (ours) ++g_srcKept; else ++g_srcFresh;
        memcpy(sc->orig, base, 0x2C);
        float q[4], qh[4] = {-h.rel.q[0], -h.rel.q[1], h.rel.q[2], h.rel.q[3]}, qn[4];
        memcpy(q, base + 0x0C, 16);
        const float ty = g_nodeTestYaw.load(), tp = g_nodeTestPitch.load();
        if (ty != 0.f || tp != 0.f) {  // dev: the same fixed turn as the node test
            const float hy = ty * 0.5f * 0.01745329f, hp = tp * 0.5f * 0.01745329f;
            const float qy[4] = {0, sinf(hy), 0, cosf(hy)}, qp[4] = {-sinf(hp), 0, 0, cosf(hp)};
            vrs::QuatMul(qy, qp, qh);
        }
        vrs::QuatMul(q, qh, qn);
        float t[3] = {0, 0, 0}, w[3], pn[3];
        if (vr::g_config.positionTracking && ty == 0.f && tp == 0.f)
            for (int k = 0; k < 3; ++k) t[k] = (k == 2 ? -h.rel.p[k] : h.rel.p[k]) * vr::g_config.worldScale;
        vrs::QuatRotate(q, t, w);
        for (int k = 0; k < 3; ++k) pn[k] = bp[k] + w[k];
        if (pass == 0 || pass == 1) {
            float te[3], we[3];
            for (int k = 0; k < 3; ++k)
                te[k] = (k == 2 ? -h.eye[pass].p[k] : h.eye[pass].p[k]) * vr::g_config.ipdScale * vr::g_config.worldScale;
            vrs::QuatRotate(qn, te, we);
            for (int k = 0; k < 3; ++k) pn[k] += we[k];
        }
        memcpy(tr + 0x0C, qn, 16);
        memcpy(tr + 0x1C, pn, 12);
        memcpy(sc->wr, tr, 0x2C);
        ++applied;
        if (g_srcN++ == 0)
            LOG("camhook: cutscene head at the source: camera object %p (stack entry %d of %d, %.1f m from the game camera)",
                obj, i, n, sqrtf(dx * dx + dy * dy + dz * dz));
    }
    for (auto& c : g_srcCams) if (c.obj && !c.seen) c.obj = nullptr;  // left the stack: forget, never write
    if (scene && n > 0) {  // only calls that walked a stack decide the frame's state
        const bool on = applied > 0;
        g_srcActive.store(on, std::memory_order_relaxed);
        if (on != g_srcWas) {
            g_srcWas = on;
            LOG("camhook: cutscene head at the source %s", on ? "ON (the scripted camera carries head + eye)" : "off");
        }
    }
    if (g_srcN && GetTickCount64() - g_srcLogAt > 10000) {
        g_srcLogAt = GetTickCount64();
        LOG("camhook: cutscene head at the source: %ld writes (%ld new game values, %ld kept)", g_srcN, g_srcFresh, g_srcKept);
    }
}
bool g_nodeFresh = false;                     // set by CameraApply, consumed by the next main-view ApplyHead


bool NodeWanted() {
    const int d = g_nodeDev.load(std::memory_order_relaxed);
    const bool on = d >= 0 ? d == 1 : vr::g_config.headInCamera;
    // user 2026-11-23: with head aim off, the game camera (and so the bow) must not follow the head
    return on && vr::g_config.headAim && g_nodeInstalled.load(std::memory_order_relaxed) && vr::g_config.vrMode >= 1 &&
           vr::g_config.vrOutput;
}

// R.E.A.L. VR's way (its CD module, rva 18b5e0): the head-turned camera STAYS in the controller's state until the
// next call, so everything that reads the state later in the frame (crosshair, arrow direction, aim IK) sees the
// head. When the game hands our own value back unchanged (|q . q_written| >= 0.999999 and the same position), it is
// swapped for the controller's original first - no feedback. HFWVR 0.9 / 0.10 restored right after the call: the bow
// followed the head but the crosshair and the shots stayed on the body direction (user, 2026-11-23).
struct NodeKeep { float origQ[4], origP[3], wrQ[4], wrP[3]; bool have; };
NodeKeep g_keep{};
std::atomic<long> g_keepSwaps{0}, g_keepFresh{0};
bool IsOurs(const float* q, const float* p) {
    if (!g_keep.have) return false;
    const float d = q[0] * g_keep.wrQ[0] + q[1] * g_keep.wrQ[1] + q[2] * g_keep.wrQ[2] + q[3] * g_keep.wrQ[3];
    if (fabsf(d) < 0.999999f) return false;
    for (int i = 0; i < 3; ++i) if (fabsf(p[i] - g_keep.wrP[i]) > 1e-3f) return false;
    return true;
}

// CameraSync (user Nov 23: spinning the camera with the right stick, the character sometimes looks small - "like AER"):
// the camera controller keeps turning on the right-eye frame although its clock is held, so the two eyes were drawn
// from cameras up to several degrees / centimetres apart (extra or negative baseline). The right-eye frame now gets
// the left frame's camera state (+0x20..+0x48: position, sector, orientation, FOV) for the CameraApply call; the
// controller's own state is restored afterwards, so its motion shows up on the next left frame.
constexpr size_t kCamOff = 0x20, kCamLen = 0x28;
uint8_t g_leftCam[kCamLen];
ULONGLONG g_leftCamAt = 0;
std::atomic<long> g_syncHeld{0}, g_syncMissed{0};
double g_syncDiffDeg = 0, g_syncDiffMax = 0;
long g_syncDiffN = 0;
std::atomic<int> g_camSyncDev{-1};
// User Nov 24 (overhead shot, test 105 era): the ground (terrain, some boards) had ZERO disparity while rocks / plants
// beside it had ~10 px - the terrain is placed from the camera node's position, not from the render camera position
// we offset per eye, so it rode with each eye and looked infinitely far ("standing on glass, the ground 50 ft below").
// EyeInNode: the eye-in-head offset goes into the camera node too (per stereo pass); the render view then adds none.
std::atomic<int> g_eyeNodeDev{-1};
bool EyeNodeWanted() { const int d = g_eyeNodeDev.load(); return d >= 0 ? d == 1 : vr::g_config.eyeInNode; }
bool g_nodeEyeIn = false;  // this frame's node carries the eye offset (consumed with g_nodeFresh)
std::atomic<long> g_eyeNodeN{0};
bool CamSyncWanted() { const int d = g_camSyncDev.load(); return d >= 0 ? d == 1 : vr::g_config.cameraSync; }

void Hk_CamApplyInner(void* ctrl, uint8_t* state, uint8_t a, uint8_t b);
void __fastcall Hk_CamApply(void* ctrl, uint8_t* state, uint8_t a, uint8_t b) {
    g_nodeCalls.fetch_add(1, std::memory_order_relaxed);
    if (!state) return o_CamApply(ctrl, state, a, b);
    const int pass = stereo_render::SyncPass();
    if (pass == 0) {
        memcpy(g_leftCam, state + kCamOff, kCamLen);
        g_leftCamAt = GetTickCount64();
    } else if (pass == 1 && g_leftCamAt && GetTickCount64() - g_leftCamAt < 200) {
        // how far the controller moved since the left frame (orientation angle), logged as a statistic
        float ql[4], qr[4];
        memcpy(ql, g_leftCam + 0x10, 16);
        memcpy(qr, state + 0x30, 16);
        const double dot = std::fabs((double)ql[0] * qr[0] + (double)ql[1] * qr[1] + (double)ql[2] * qr[2] + (double)ql[3] * qr[3]);
        const double deg = 2.0 * std::acos(std::min(1.0, dot)) * 57.29578;
        g_syncDiffDeg += deg;
        g_syncDiffN++;
        if (deg > g_syncDiffMax) g_syncDiffMax = deg;
        if (g_syncDiffN >= 300) {
            LOG("CameraSync %s: game camera turned %.3f deg on average (max %.2f) between the left and right frame; %ld held, %ld missed",
                CamSyncWanted() ? "on" : "off", g_syncDiffDeg / g_syncDiffN, g_syncDiffMax, g_syncHeld.load(), g_syncMissed.load());
            g_syncDiffDeg = g_syncDiffMax = 0;
            g_syncDiffN = 0;
        }
        if (CamSyncWanted() && !vr::g_config.headInCameraKeep) {
            uint8_t real[kCamLen];
            memcpy(real, state + kCamOff, kCamLen);
            memcpy(state + kCamOff, g_leftCam, kCamLen);
            Hk_CamApplyInner(ctrl, state, a, b);
            memcpy(state + kCamOff, real, kCamLen);
            g_syncHeld.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    } else if (pass == 1) {
        g_syncMissed.fetch_add(1, std::memory_order_relaxed);
    }
    Hk_CamApplyInner(ctrl, state, a, b);
}

void Hk_CamApplyInner(void* ctrl, uint8_t* state, uint8_t a, uint8_t b) {
    float pos[3], q[4];
    memcpy(pos, state + 0x20, 12);
    memcpy(q, state + 0x30, 16);
    if (IsOurs(q, pos)) {  // our head-turned value came back: the controller's own camera is the saved original
        memcpy(q, g_keep.origQ, 16);
        memcpy(pos, g_keep.origP, 12);
        memcpy(state + 0x20, pos, 12);
        memcpy(state + 0x30, q, 16);
        g_keepSwaps.fetch_add(1, std::memory_order_relaxed);
    } else if (g_keep.have) {
        g_keepFresh.fetch_add(1, std::memory_order_relaxed);
    }
    const vrs::HeadSample h = vrs::LatestHead();
    if (!NodeWanted() || !h.valid) { g_keep.have = false; return o_CamApply(ctrl, state, a, b); }
    // head rotation in the game camera's axes: S = diag(1, 1, -1) conjugation of the OpenXR quaternion
    float qh[4] = {-h.rel.q[0], -h.rel.q[1], h.rel.q[2], h.rel.q[3]};
    const float ty = g_nodeTestYaw.load(), tp = g_nodeTestPitch.load();
    if (ty != 0.f || tp != 0.f) {  // dev: a fixed camera-local turn instead of the head (sign / feedback check)
        const float hy = ty * 0.5f * 0.01745329f, hp = tp * 0.5f * 0.01745329f;
        const float qy[4] = {0, sinf(hy), 0, cosf(hy)}, qp[4] = {-sinf(hp), 0, 0, cosf(hp)};  // pitch up = -x
        vrs::QuatMul(qy, qp, qh);
    }
    float qn[4];
    vrs::QuatMul(q, qh, qn);
    float t[3] = {0, 0, 0}, w[3];
    if (vr::g_config.positionTracking && ty == 0.f && tp == 0.f)
        for (int i = 0; i < 3; ++i) t[i] = (i == 2 ? -h.rel.p[i] : h.rel.p[i]) * vr::g_config.worldScale;
    vrs::QuatRotate(q, t, w);
    float pn[3] = {pos[0] + w[0], pos[1] + w[1], pos[2] + w[2]};
    g_nodeEyeIn = false;
    if (const int pass = stereo_render::SyncPass(); (pass == 0 || pass == 1) && EyeNodeWanted() && ty == 0.f && tp == 0.f) {
        float te[3], we[3];  // eye-in-head offset (OpenXR view space) in the head-turned camera's axes
        for (int i = 0; i < 3; ++i)
            te[i] = (i == 2 ? -h.eye[pass].p[i] : h.eye[pass].p[i]) * vr::g_config.ipdScale * vr::g_config.worldScale;
        vrs::QuatRotate(qn, te, we);
        for (int i = 0; i < 3; ++i) pn[i] += we[i];
        g_nodeEyeIn = true;
        if (g_eyeNodeN.fetch_add(1) == 0)
            LOG("camhook: eye offset put into the camera node (eye %d: %.3f %.3f %.3f m)", pass, we[0], we[1], we[2]);
    }
    memcpy(state + 0x20, pn, 12);
    memcpy(state + 0x30, qn, 16);
    memcpy(g_nodePos, pn, 12);
    memcpy(g_nodeSec, state + 0x2C, 4);
    o_CamApply(ctrl, state, a, b);
    if (vr::g_config.headInCameraKeep) {
        memcpy(g_keep.origQ, q, 16);
        memcpy(g_keep.origP, pos, 12);
        memcpy(g_keep.wrQ, qn, 16);
        memcpy(g_keep.wrP, pn, 12);
        g_keep.have = true;
    } else {
        memcpy(state + 0x20, pos, 12);
        memcpy(state + 0x30, q, 16);
        g_keep.have = false;
    }
    g_nodeHead = h;
    g_nodeFresh = true;
    g_nodeApplied.fetch_add(1, std::memory_order_relaxed);
}

void InstallCamApply() {
    // vmovups xmm0,[rdi+30h]; vmovups [rbp+x],xmm0; mov r14,[rbx+88h]; lea rcx,[rdi+10h]; lea rdx,[rdi+20h]; call
    auto hits = FindAll("C5 F8 10 47 30 C5 F8 11 45 ?? 4C 8B B3 88 00 00 00 48 8D 4F 10 48 8D 57 20 E8");
    const uintptr_t base = (uintptr_t)GetModuleHandleW(nullptr);
    if (hits.size() != 1) {
        LOG("camhook: camera apply NOT FOUND (%zu matches) - head stays render-only (HeadInCamera off)", hits.size());
        return;
    }
    // function start: the prologue within 0x200 bytes before the site
    static const uint8_t kPro[] = {0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10, 0x48, 0x89, 0x7C, 0x24, 0x20};
    uint8_t buf[0x200];
    SIZE_T got = 0;
    uintptr_t fn = 0;
    if (ReadProcessMemory(GetCurrentProcess(), (void*)(hits[0] - 0x200), buf, sizeof(buf), &got))
        for (int i = 0x200 - (int)sizeof(kPro); i >= 0; --i)
            if (!memcmp(buf + i, kPro, sizeof(kPro)) && (i == 0 || buf[i - 1] == 0xCC)) { fn = hits[0] - 0x200 + i; break; }
    if (!fn) {
        LOG("camhook: camera apply prologue NOT FOUND - HeadInCamera off");
        return;
    }
    MH_STATUS a = MH_CreateHook((void*)fn, (void*)&Hk_CamApply, (void**)&o_CamApply);
    MH_STATUS b = a == MH_OK ? MH_EnableHook((void*)fn) : a;
    g_nodeInstalled = b == MH_OK;
    LOG("camhook: camera apply exe+0x%llX hooked (%d / %d): the head goes into the game camera (HeadInCamera %d)",
        (unsigned long long)(fn - base), (int)a, (int)b, (int)vr::g_config.headInCamera);
}

void ApplyHead(float* v, float* p, int eye) {
    // HeadInCamera: the camera node already carries this frame's head pose -> only the eye-in-head pose here
    const bool src = g_srcActive.load(std::memory_order_relaxed) && !g_nodeRendered.load(std::memory_order_relaxed);
    const bool node = (g_nodeFresh && NodeWanted() && g_nodeRendered.load(std::memory_order_relaxed)) || src;
    g_nodeFresh = false;
    const vrs::HeadSample h = src ? g_srcHead : node ? g_nodeHead : vrs::LatestHead();
    if (!h.valid) return;
    vrs::Pose rel = h.rel, abs = h.abs;
    if (eye >= 0) {  // eye pose = head pose * eye-in-head pose (xrLocateViews in VIEW space)
        vrs::PoseMul(h.rel, h.eye[eye], &rel);
        vrs::PoseMul(h.abs, h.eye[eye], &abs);
    }
    const bool eyeIn = g_nodeEyeIn || src;  // the scripted camera already has the eye offset too
    g_nodeEyeIn = false;
    if (node) {  // render = node (game camera * head) * eye-in-head
        rel = eye >= 0 ? h.eye[eye] : vrs::Pose{};
        for (int i = 0; i < 3; ++i) rel.p[i] = eyeIn ? 0.f : rel.p[i] * vr::g_config.ipdScale;  // EyeInNode: the node has it
    }
    float M[3][3];
    vrs::QuatToMat3(rel.q, M);
    const float sgn[3] = {1, 1, -1};
    float Mg[3][3];
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) Mg[i][j] = sgn[i] * sgn[j] * M[i][j];
    float t[3] = {0, 0, 0};
    for (int i = 0; i < 3; ++i) {
        const float head = vr::g_config.positionTracking ? h.rel.p[i] : 0.f;
        t[i] = node ? sgn[i] * rel.p[i] * vr::g_config.worldScale  // eye-in-head offset (the node has the head)
                    : sgn[i] * (head + (rel.p[i] - h.rel.p[i])) * vr::g_config.worldScale;  // eye offset always applied
    }
    if (!node) {   // head aim (aim.cpp): render camera = game camera * D * head (D undoes the turn head aim gave the game camera)
        float D[3][3];
        aim::RenderOffset(D);
        float T[3][3], tt[3];
        for (int i = 0; i < 3; ++i) {
            for (int j = 0; j < 3; ++j) T[i][j] = D[i][0] * Mg[0][j] + D[i][1] * Mg[1][j] + D[i][2] * Mg[2][j];
            tt[i] = D[i][0] * t[0] + D[i][1] * t[1] + D[i][2] * t[2];
        }
        memcpy(Mg, T, sizeof(T));
        memcpy(t, tt, sizeof(tt));
    }
    // The renderer places the camera from its world position (sector + local floats, camera-relative rendering), not
    // from the view's translation (test 018: eye offsets in the view had no effect). The head / eye offset in world
    // axes (w = tg * V3^T, original view) is added to that position by Hk_CamPos right after this call.
    for (int r = 0; r < 3; ++r) t_posOff[r] = tg0(t, v, r);
    t_posPending = true;
    t_posEye = eye;
    for (int row = 0; row < 4; ++row) {
        float* r = v + row * 4;
        const float a[3] = {r[0], r[1], r[2]};
        for (int j = 0; j < 3; ++j) r[j] = a[0] * Mg[0][j] + a[1] * Mg[1][j] + a[2] * Mg[2][j];
    }
    for (int j = 0; j < 3; ++j) v[12 + j] -= t[0] * Mg[0][j] + t[1] * Mg[1][j] + t[2] * Mg[2][j];
    const float s = vr::g_config.fovScale;
    float tanV = (h.tanUp > h.tanDown ? h.tanUp : h.tanDown) * s;
    float tanH = (h.tanLeft > h.tanRight ? h.tanLeft : h.tanRight) * s;
    if (eye >= 0) {
        tanV = (h.eyeTan[eye][0] > h.eyeTan[eye][1] ? h.eyeTan[eye][0] : h.eyeTan[eye][1]) * s;
        tanH = (h.eyeTan[eye][2] > h.eyeTan[eye][3] ? h.eyeTan[eye][2] : h.eyeTan[eye][3]) * s;
    }
    if (!g_noProj.load(std::memory_order_relaxed)) {
        p[0] = 1.f / tanH;
        p[5] = 1.f / tanV;
    }
    // HFWVR dev (jitter research): extra projection offset on the right eye, NDC units (config JitterTestNdc x / y)
    if (eye == 1) { p[8] += vr::g_config.jitterTestNdc[0]; p[9] += vr::g_config.jitterTestNdc[1]; }
    {  // JitterSync: same jitter for both eyes of a tick, one Halton phase per tick
        float jx = 0, jy = 0;
        if (jittersync::ProjOffset(eye, &jx, &jy)) { p[8] += jx; p[9] += jy; }
    }
    vrs::UsedSample u;
    u.valid = true;
    u.abs = abs;
    u.eye = eye;
    u.tanHalfV = tanV;
    u.tanHalfH = tanH;
    u.presentTag = vrs::PresentCount();
    vrs::RecordUsed(u);
    const long n = g_hmdApplied.fetch_add(1);
    if (n == 0 || (eye >= 0 && !g_loggedStereo.exchange(true)))
        LOG("camhook: head tracking active on the main view (%s, FOV %.1f x %.1f deg, position %s, world scale %.2f)",
            eye >= 0 ? "alternate eyes" : "mono", 2 * atanf(tanH) * 57.29578f, 2 * atanf(tanV) * 57.29578f,
            vr::g_config.positionTracking ? "on" : "off", vr::g_config.worldScale);
}

void* __fastcall Hk_GetViewProj(void* self, float* view, float* proj, void* cam) {
    SourceHead(static_cast<uint8_t*>(self));  // cutscene head at the source (before the getter blends the stack)
    void* r = o_GetViewProj(self, view, proj, cam);
    g_calls.fetch_add(1, std::memory_order_relaxed);
    const bool main = g_mainRet && (uintptr_t)_ReturnAddress() == g_mainRet;
    if (g_sitesOn.load(std::memory_order_relaxed) && view && proj) {
        AcquireSRWLockExclusive(&g_siteLock);
        const uintptr_t ra = (uintptr_t)_ReturnAddress();
        int i = 0;
        while (i < g_nSites && g_sites[i].ret != ra) ++i;
        if (i == g_nSites && g_nSites < 32) {
            SiteRec& r = g_sites[g_nSites++];
            r = SiteRec{ra, 0};
            for (int k = 0; k < 3; ++k) {
                r.fwd[k] = view[k * 4 + 2];
                r.pos[k] = -(view[12] * view[k * 4] + view[13] * view[k * 4 + 1] + view[14] * view[k * 4 + 2]);
            }
            r.sx = proj[0];
            r.sy = proj[5];
        }
        if (i < 32) ++g_sites[i].n;
        ReleaseSRWLockExclusive(&g_siteLock);
    }
    if (main) g_mainCalls.fetch_add(1, std::memory_order_relaxed);
    if (g_flashSite && (uintptr_t)_ReturnAddress() == g_flashSite && view && g_flashReq.load(std::memory_order_relaxed) > 0) {
        const float R[16] = {-1, 0, 0, 0, 0, 1, 0, 0, 0, 0, -1, 0, 0, 0, 0, 1};
        Mul(view, R, view);
        if (g_flashReq.fetch_sub(1) == g_flashN) {
            g_flashPresent = (long long)vrs::PresentCount();
            LOG("camhook: FLASH (180 deg, %d calls) on site exe+0x%llX at present %lld", g_flashN,
                (unsigned long long)(g_flashSite - (uintptr_t)GetModuleHandleW(nullptr)), g_flashPresent.load());
        }
    }
    if (main) {
        const int eye = stereo_render::NextEye();
        if (view && proj) {
            NoteGameCamera(view, proj);
            aim::OnGameCamera(g_gYaw.load(), g_gPitch.load(), g_gFovY.load());
        }
        if (view && proj && vr::g_config.vrMode >= 1 && vr::g_config.vrOutput) ApplyHead(view, proj, eye);
        LogScriptFixSites();
        static long s_stackLogs = 0;
        if (g_mainCalls.load(std::memory_order_relaxed) % 1500 == 0 && s_stackLogs < 3) {
            ++s_stackLogs;
            stackdump::Log("main view");
        }
        if (!g_flashSite && view && g_flashReq.load(std::memory_order_relaxed) > 0) {
            const float R[16] = {-1, 0, 0, 0, 0, 1, 0, 0, 0, 0, -1, 0, 0, 0, 0, 1};
            Mul(view, R, view);
            if (g_flashReq.fetch_sub(1) == g_flashN) {
                g_flashPresent = (long long)vrs::PresentCount();
                LOG("camhook: FLASH (180 deg, %d updates) from main update %ld at present %lld, eye %d", g_flashN, g_mainCalls.load(),
                    g_flashPresent.load(), eye);
            }
        }
    }
    if (!main && view && g_nCull.load(std::memory_order_relaxed)) {  // dev (culling hunt): the test yaw on chosen other calls
        const uintptr_t ra = (uintptr_t)_ReturnAddress();
        const int nc = g_nCull.load(std::memory_order_relaxed);
        for (int i = 0; i < nc; ++i)
            if (g_cullSites[i] == ra) {
                const float yaw = g_yawDeg.load(std::memory_order_relaxed);
                if (yaw != 0.f) {
                    const float a = yaw * 0.01745329f, c = cosf(a), s = sinf(a);
                    const float R[16] = {c, 0, -s, 0, 0, 1, 0, 0, s, 0, c, 0, 0, 0, 0, 1};
                    Mul(view, R, view);
                }
                break;
            }
    }
    if (main && view && proj) {
        const float yaw = g_yawDeg.load(std::memory_order_relaxed);
        if (yaw != 0.f) {
            // turn the camera about its own up axis: v_cam' = v_cam * R (row vectors)
            const float a = yaw * 0.01745329f, c = cosf(a), s = sinf(a);
            const float R[16] = {c, 0, -s, 0, 0, 1, 0, 0, s, 0, c, 0, 0, 0, 0, 1};
            Mul(view, R, view);
        }
        memcpy(g_lastView, view, 64);
        memcpy(g_lastProj, proj, 64);
        g_haveLast = true;
    }
    return r;
}

DWORD WINAPI Thread(LPVOID) {
    // signatures (build 26776744): the getter's prologue (frame size, +0x1C0 view count kept, rel32 wildcarded),
    // then its call site in the per-frame function (lea r8,[rbp-0x40]; lea rdx,[rbp-0x80]; call rel32)
    const char* kFn = "48 8B C4 4C 89 40 18 48 89 50 10 48 89 48 08 55 53 57 41 56 48 8D A8 B8 FD FF FF 48 81 EC 28 03 00 00 "
                      "4C 8B F2 49 8B D9 8B 91 C0 01 00 00 49 8B F8 89 54 24 60 85 D2 0F 84";
    const char* kSite = "4C 8D 45 C0 48 8D 55 80 E8 ?? ?? ?? ?? 48 8B 46 60 48 8B 90 A0 02 00 00";
    for (int attempt = 0; attempt < 60 && !g_target; ++attempt) {
        Sleep(attempt ? 1000 : 3000);
        auto fn = FindAll(kFn);
        if (fn.size() == 1) {
            g_target = fn[0];
            LOG("camhook: view getter found by prologue signature at exe+0x%llX", (unsigned long long)(g_target - (uintptr_t)GetModuleHandleW(nullptr)));
            break;
        }
        auto site = FindAll(kSite);
        if (site.size() == 1) {
            int32_t rel = 0;
            SIZE_T got = 0;
            if (ReadProcessMemory(GetCurrentProcess(), (void*)(site[0] + 9), &rel, 4, &got)) {
                g_target = site[0] + 13 + rel;
                LOG("camhook: view getter found through its call site exe+0x%llX -> exe+0x%llX",
                    (unsigned long long)(site[0] - (uintptr_t)GetModuleHandleW(nullptr)),
                    (unsigned long long)(g_target - (uintptr_t)GetModuleHandleW(nullptr)));
                break;
            }
        }
        if (attempt == 0) LOG("camhook: signatures not found yet (prologue %zu matches, call site %zu) - retrying", fn.size(), site.size());
    }
    if (!g_target) { LOG("camhook: view getter NOT FOUND - unsupported game version, head tracking off"); return 0; }
    {
        // The view the scene renders with: SceneView::updateCamera (exe+0x3C4B220 in build 26776744) calls the getter
        // with its own two identity matrices and hands them to the scene (vtable +0x270). Found in test 017 by
        // flashing each caller: only this one turns the picture. (The per-frame call at kSite feeds other systems.)
        const char* kRender = "C5 F8 11 4D C0 C5 F8 11 45 D0 E8 ?? ?? ?? ?? 40 38 3D ?? ?? ?? ?? 74 24";
        auto site = FindAll(kRender);
        int32_t rel = 0;
        SIZE_T got = 0;
        const uintptr_t base = (uintptr_t)GetModuleHandleW(nullptr);
        if (site.size() == 1 && ReadProcessMemory(GetCurrentProcess(), (void*)(site[0] + 11), &rel, 4, &got) &&
            site[0] + 15 + rel == g_target) {
            g_mainRet = site[0] + 15;
            LOG("camhook: render view call site exe+0x%llX (only this view follows the head)", (unsigned long long)(g_mainRet - base));
        } else {
            LOG("camhook: render view call site NOT FOUND (%zu matches) - head tracking off", site.size());
        }
        // camera position call in the same function: lea rdx,[rsp+70h] ... call CamPos ; mov eax,[rbp-6Ch]
        auto ps = FindAll("48 8D 54 24 70 48 85 C0 48 8D 48 D8 48 0F 44 CF E8 ?? ?? ?? ?? 8B 45 94");
        int32_t prel = 0;
        if (ps.size() == 1 && ReadProcessMemory(GetCurrentProcess(), (void*)(ps[0] + 17), &prel, 4, &got)) {
            g_posRet = ps[0] + 21;
            void* fn = (void*)(g_posRet + prel);
            MH_STATUS a = MH_CreateHook(fn, (void*)&Hk_CamPos, (void**)&o_CamPos);
            MH_STATUS b = a == MH_OK ? MH_EnableHook(fn) : a;
            LOG("camhook: camera position call exe+0x%llX -> exe+0x%llX, hook %d / %d", (unsigned long long)(ps[0] + 16 - base),
                (unsigned long long)((uintptr_t)fn - base), (int)a, (int)b);
        } else {
            LOG("camhook: camera position call NOT FOUND (%zu matches) - no stereo separation / head position", ps.size());
        }
        InstallCamApply();
        jitprobe::Install();
        render_features::Install();
        auto old = FindAll(kSite);
        if (old.size() == 1) LOG("camhook: (per-frame view call at exe+0x%llX - not modified)", (unsigned long long)(old[0] - base));
    }
    MH_STATUS s1 = MH_CreateHook((void*)g_target, (void*)&Hk_GetViewProj, (void**)&o_GetViewProj);
    MH_STATUS s2 = s1 == MH_OK ? MH_EnableHook((void*)g_target) : s1;
    LOG("camhook: hook on the view getter: create %d enable %d", (int)s1, (int)s2);
    if (s2 != MH_OK) return 0;
    const std::wstring trig = vr::g_gameDir + L"\\hfwvr_camyaw.trigger";
    long lastCalls = 0;
    DWORD lastLog = GetTickCount();
    for (;;) {
        Sleep(200);
        if (GetFileAttributesW(trig.c_str()) != INVALID_FILE_ATTRIBUTES) {
            float v = 0;
            if (FILE* f = _wfopen(trig.c_str(), L"r")) { if (fscanf_s(f, "%f", &v) != 1) v = 0; fclose(f); }
            DeleteFileW(trig.c_str());
            g_yawDeg = v;
            LOG("camhook: test yaw %.1f deg", v);
        }
        static const std::wstring ftrig = vr::g_gameDir + L"\\hfwvr_flash.trigger";
        if (GetFileAttributesW(ftrig.c_str()) != INVALID_FILE_ATTRIBUTES) {
            int n = 1, st = 1;
            unsigned long long site = 0;
            if (FILE* f = _wfopen(ftrig.c_str(), L"r")) { if (fscanf_s(f, "%d %d %llx", &n, &st, &site) < 1) n = 1; fclose(f); }
            g_flashSite = site ? (uintptr_t)GetModuleHandleW(nullptr) + (uintptr_t)site : 0;
            g_flashStride = st < 1 ? 1 : st > 16 ? 16 : st;
            DeleteFileW(ftrig.c_str());
            g_flashN = n < 1 ? 1 : n > 600 ? 600 : n;
            g_flashPresent = -1;
            g_flashReq = g_flashN;
        }
        static const std::wstring ctrig = vr::g_gameDir + L"\\hfwvr_cullsite.trigger";
        if (GetFileAttributesW(ctrig.c_str()) != INVALID_FILE_ATTRIBUTES) {
            int n = 0;
            if (FILE* f = _wfopen(ctrig.c_str(), L"r")) {
                unsigned long long off;
                g_nCull = 0;
                while (n < 8 && fscanf_s(f, "%llx", &off) == 1)
                    if (off) g_cullSites[n++] = (uintptr_t)GetModuleHandleW(nullptr) + (uintptr_t)off;
                fclose(f);
            }
            DeleteFileW(ctrig.c_str());
            g_nCull = n;
            LOG("camhook: dev: test yaw also on %d other call site(s)", n);
        }
        static const std::wstring ntrig = vr::g_gameDir + L"\\hfwvr_noproj.trigger";
        if (GetFileAttributesW(ntrig.c_str()) != INVALID_FILE_ATTRIBUTES) {
            int v = 1;
            if (FILE* f = _wfopen(ntrig.c_str(), L"r")) { if (fscanf_s(f, "%d", &v) != 1) v = 1; fclose(f); }
            DeleteFileW(ntrig.c_str());
            g_noProj = v != 0;
            LOG("camhook: dev: projection %s", v ? "left as the game made it" : "set to the headset FOV");
        }
        static const std::wstring strig = vr::g_gameDir + L"\\hfwvr_camsites.trigger";
        if (GetFileAttributesW(strig.c_str()) != INVALID_FILE_ATTRIBUTES) {
            DeleteFileW(strig.c_str());
            AcquireSRWLockExclusive(&g_siteLock);
            g_nSites = 0;
            ReleaseSRWLockExclusive(&g_siteLock);
            const long m0 = g_mainCalls.load();
            g_sitesOn = true;
            Sleep(2000);
            g_sitesOn = false;
            const long m1 = g_mainCalls.load();
            AcquireSRWLockExclusive(&g_siteLock);
            const uintptr_t base = (uintptr_t)GetModuleHandleW(nullptr);
            LOG("camhook: call sites over 2 s (%ld main updates):", m1 - m0);
            for (int i = 0; i < g_nSites; ++i) {
                const SiteRec& r = g_sites[i];
                LOG("camhook:   exe+0x%llX %ld calls (%.2f per main) fwd (%.3f %.3f %.3f) pos (%.2f %.2f %.2f) sx %.3f sy %.3f%s",
                    (unsigned long long)(r.ret - base), r.n, m1 > m0 ? (double)r.n / (m1 - m0) : 0.0, r.fwd[0], r.fwd[1], r.fwd[2],
                    r.pos[0], r.pos[1], r.pos[2], r.sx, r.sy, r.ret == g_mainRet ? "  <- main" : "");
            }
            ReleaseSRWLockExclusive(&g_siteLock);
        }
        if (GetTickCount() - lastLog >= 5000) {
            const long c = g_calls.load();
            if (g_haveLast) {
                const float* v = g_lastView;
                float pos[3];
                for (int k = 0; k < 3; ++k) pos[k] = -(v[12] * v[k * 4] + v[13] * v[k * 4 + 1] + v[14] * v[k * 4 + 2]);
                LOG("camhook: %.1f calls/s (main %ld), yaw %.1f, view fwd (%.3f %.3f %.3f) pos (%.2f %.2f %.2f), proj sx %.4f sy %.4f near %.3f",
                    (c - lastCalls) * 1000.0 / (GetTickCount() - lastLog), g_mainCalls.load(), g_yawDeg.load(), v[2], v[6], v[10], pos[0], pos[1],
                    pos[2], g_lastProj[0], g_lastProj[5], g_lastProj[14]);
            } else {
                LOG("camhook: %ld calls so far", c);
            }
            lastCalls = c;
            lastLog = GetTickCount();
        }
    }
}

}  // namespace

float GameFovY() { return g_gFovY.load(std::memory_order_relaxed); }
bool HeadInCameraActive() { return NodeWanted() && g_nodeApplied.load() > 0; }
bool ScriptedCamera() { return NodeWanted() && g_nodeApplied.load() > 0 && !g_nodeRendered.load(); }
void ScriptFixDev(int on) { g_scriptFixDev = on; LOG("ScriptedEyeFix: dev %d", on); }
void SourceHeadDev(int on) { g_srcDev = on; LOG("camhook: dev: cutscene head at the source %d", on); }
void LogScriptFixSites() {
    static ULONGLONG s_next = 0;
    const ULONGLONG now = GetTickCount64();
    if (now < s_next || !g_extraTotal.load()) return;
    s_next = now + 10000;
    char buf[640]; int o = 0;
    const uintptr_t base = (uintptr_t)GetModuleHandleW(nullptr);
    AcquireSRWLockShared(&g_extraLock);
    for (int k = 0; k < 16 && g_extra[k].ret; ++k)
        o += snprintf(buf + o, sizeof(buf) - o > 0 ? sizeof(buf) - o : 0, " exe+0x%llX x%ld%s", (unsigned long long)(g_extra[k].ret - base),
                      g_extra[k].n, g_extra[k].mainThread ? "" : "(other thread)");
    ReleaseSRWLockShared(&g_extraLock);
    LOG("camhook: scripted camera - eye offset also on %ld other reads of its position:%s", g_extraTotal.load(), o ? buf : "");
}
void EyeNodeDev(int on) { g_eyeNodeDev = on; LOG("EyeInNode: dev %d", on); }
void CamSyncDev(int on) { g_camSyncDev = on; LOG("CameraSync: dev %d", on); }

void NodeDev(int mode, float testYaw, float testPitch) {
    if (mode >= -1) g_nodeDev = mode;
    g_nodeTestYaw = testYaw;
    g_nodeTestPitch = testPitch;
    LOG("camhook: dev: HeadInCamera %d keep %d, test turn yaw %.1f pitch %.1f (camera apply calls %ld, applied %ld, own value back %ld, fresh %ld)",
        g_nodeDev.load(), (int)vr::g_config.headInCameraKeep, testYaw, testPitch, g_nodeCalls.load(), g_nodeApplied.load(),
        g_keepSwaps.load(), g_keepFresh.load());
}

bool GameCamera(float* yawDeg, float* pitchDeg, float* fovYDeg, uint64_t* serial) {
    if (!g_gSerial.load()) return false;
    *yawDeg = g_gYaw.load();
    *pitchDeg = g_gPitch.load();
    if (fovYDeg) *fovYDeg = g_gFovY.load();
    if (serial) *serial = g_gSerial.load();
    return true;
}

std::vector<uintptr_t> FindPattern(const char* pattern) { return FindAll(pattern); }
long long FlashPresent() { return g_flashPresent.load(); }
int FlashStride() { return g_flashStride; }

void Install() {
    HANDLE t = CreateThread(nullptr, 0, Thread, nullptr, 0, nullptr);
    if (t) CloseHandle(t);
}

}  // namespace camhook
