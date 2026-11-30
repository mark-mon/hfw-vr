#include "sl_hooks.h"
#include "jittersync.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>

#include <d3d12.h>

#include "config.h"
#include "xr_screen.h"
#include "vr_shared.h"
#include "log.h"
#include "fovdlss.h"
#include "stereo_edge.h"
#include "mvfix.h"
#include "aim_probe.h"
#include "eye_history.h"
#include "warp.h"
#include "vrs.h"
#include "stereo_render.h"

namespace sl_hooks {
namespace {

// ---- minimal Streamline ABI (sl_struct.h / sl_core_types.h, SL 2.x)
struct SlBase {
    SlBase* next;
    GUID type;
    size_t version;
};
struct SlViewport : SlBase {
    uint32_t value;
};
// {171B6435-9B3C-4FC8-9994-FBE52569AAA4}
const GUID kViewportType = {0x171b6435, 0x9b3c, 0x4fc8, {0x99, 0x94, 0xfb, 0xe5, 0x25, 0x69, 0xaa, 0xa4}};
constexpr uint32_t kFeatureDLSS = 0;
using SlResult = int;
using Feature = uint32_t;

using GetNewFrameToken_t = SlResult (*)(void*& token, const uint32_t* frameIndex);
using SetConstants_t = SlResult (*)(const void* values, const void* frame, const SlViewport& vp);
using SetTag_t = SlResult (*)(const SlViewport& vp, const void* tags, uint32_t n, void* cmd);
using Evaluate_t = SlResult (*)(Feature f, const void* frame, const SlBase** inputs, uint32_t n, void* cmd);
using Allocate_t = SlResult (*)(void* cmd, Feature f, const SlViewport& vp);
using Free_t = SlResult (*)(Feature f, const SlViewport& vp);
using GetFeatureFunction_t = SlResult (*)(Feature f, const char* name, void*& fn);
using DLSSSetOptions_t = SlResult (*)(const SlViewport& vp, const void* options);
using IsFeatureSupported_t = SlResult (*)(Feature f, const void* adapterInfo);
using Init_t = SlResult (*)(const void* pref, uint64_t sdkVersion);
using IsFeatureLoaded_t = SlResult (*)(Feature f, bool& loaded);
using SetFeatureLoaded_t = SlResult (*)(Feature f, bool loaded);
using GetFeatureVersion_t = SlResult (*)(Feature f, void* version);
using GetFeatureRequirements_t = SlResult (*)(Feature f, void* req);

GetNewFrameToken_t o_GetNewFrameToken = nullptr;
SetConstants_t o_SetConstants = nullptr;
SetTag_t o_SetTag = nullptr;
Evaluate_t o_Evaluate = nullptr;
Allocate_t o_Allocate = nullptr;
Free_t o_Free = nullptr;
GetFeatureFunction_t o_GetFeatureFunction = nullptr;
IsFeatureSupported_t o_IsFeatureSupported = nullptr;
Init_t o_Init = nullptr;
IsFeatureLoaded_t o_IsFeatureLoaded = nullptr;
SetFeatureLoaded_t o_SetFeatureLoaded = nullptr;
GetFeatureVersion_t o_GetFeatureVersion = nullptr;
GetFeatureRequirements_t o_GetFeatureRequirements = nullptr;
DLSSSetOptions_t o_DLSSSetOptions = nullptr;

using GetProcAddress_t = FARPROC(WINAPI*)(HMODULE, LPCSTR);
GetProcAddress_t o_GetProcAddress = nullptr;

// frame token -> eye (tokens are obtained at the start of each rendered frame)
struct TokenEye { const void* token; uint32_t index; int eye; };
TokenEye g_tokens[16] = {};
int g_tokenPos = 0;
std::mutex g_mutex;
std::atomic<long> g_logs{0}, g_evals[2] = {}, g_eyeDisagree{0};

bool Enabled() { return vr::g_config.perEyeDlss; }
std::atomic<ULONGLONG> g_lastEval{0};

void MaybeRecreate(const SlViewport& vp);
// HFW (user 0.19 judder; DAV fix 9): which camera update this evaluate's frame was rendered with. Candidates: the newest
// camera updates recorded on the main thread (back 0..3); with Streamline's camera forward matching one of them (head in
// the camera), that one; else the newest (main thread: camera update, then the frame's render + DLSS evaluate).
std::atomic<long> g_pairMatch[5];  // back 0..3 matched, 4 = no match (newest used)
thread_local float t_slFwd[3], t_slPos[3];
thread_local bool t_slCamValid = false;
void QueueRenderedFrame(int eye) {
    vrs::UsedSample cand[4];
    int nc = 0;
    for (int b = 0; b < 4 && vrs::LatestUsed(&cand[nc], b); ++b) ++nc;
    if (!nc) return;
    int pick = 0;
    float bestDot = -2, second = -2;
    int bestB = -1;
    if (t_slCamValid) {
        for (int b = 0; b < nc; ++b) {
            const float* f = cand[b].camFwd;
            const float d = f[0] * t_slFwd[0] + f[1] * t_slFwd[1] + f[2] * t_slFwd[2];
            if (d > bestDot) { second = bestDot; bestDot = d; bestB = b; } else if (d > second) second = d;
        }
        if (bestB >= 0 && bestDot > 0.999995f && bestDot - second > 1e-7f) pick = bestB;
    }
    const bool matched = bestB >= 0 && pick == bestB && bestDot > 0.999995f;
    ++g_pairMatch[matched ? pick : 4];
    static std::atomic<int> s_logs{0};
    if (s_logs.fetch_add(1) < 24 && stereo_render::NativeActive()) {
        char buf[600]; int o = 0;
        o += snprintf(buf + o, sizeof(buf) - o, "SL pairing: eval eye %d, SL fwd %.5f %.5f %.5f pos %.2f %.2f %.2f |", eye, t_slFwd[0], t_slFwd[1],
                      t_slFwd[2], t_slPos[0], t_slPos[1], t_slPos[2]);
        for (int b = 0; b < nc; ++b)
            o += snprintf(buf + o, sizeof(buf) - o, " b%d: eye %d #%u fwd %.5f %.5f %.5f pos %.2f %.2f %.2f |", b, cand[b].eye, cand[b].serial,
                          cand[b].camFwd[0], cand[b].camFwd[1], cand[b].camFwd[2], cand[b].camPos[0], cand[b].camPos[1], cand[b].camPos[2]);
        LOG("%s pick %d", buf, pick);
    }
    vrs::PushRendered(cand[pick]);
}

void Log1(const char* what, int eye, uint32_t vp, uint32_t mapped) {
    if (g_logs.fetch_add(1) < 40)
        LOG("SL: %s eye %d viewport %u -> %u (thread %lu)", what, eye, vp, mapped, GetCurrentThreadId());
}

// game call sites (ffxvi.exe offsets) of the current call, for finding what re-applies the upscaler settings
std::string GameStack() {
    static uint8_t* base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
    static size_t size = reinterpret_cast<IMAGE_NT_HEADERS*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew)
                             ->OptionalHeader.SizeOfImage;
    void* frames[24];
    const USHORT n = RtlCaptureStackBackTrace(1, 24, frames, nullptr);
    std::string out;
    int shown = 0;
    for (USHORT i = 0; i < n && shown < 8; ++i) {
        auto* p = static_cast<uint8_t*>(frames[i]);
        if (p < base || p >= base + size) continue;
        char b[24];
        snprintf(b, sizeof(b), " +0x%zX", (size_t)(p - base));
        out += b;
        ++shown;
    }
    return out;
}

int EyeOfToken(const void* token) {
    std::lock_guard<std::mutex> lock(g_mutex);
    for (int n = 1; n <= 16; ++n) {  // newest first: the game recycles its tokens
        const auto& t = g_tokens[(g_tokenPos + 16 - n) % 16];
        if (t.token == token) return t.eye;
    }
    return -2;  // unknown
}

// Eye of the frame being rendered (set by the frame hook before each pass). The eye recorded with the frame token is
// only compared for the log: if the game took one token per tick for both passes, the token's eye would be wrong.
int EyeFor(const void* frame) {
    // HFWVR: the render thread evaluates a frame after the main thread built it - the token's eye (recorded when the
    // main thread took the token for that frame) is the right one; FrameEye() is already the next frame's.
    const int now = stereo_render::FrameEye();
    const int tok = frame ? EyeOfToken(frame) : -2;
    if (tok != -2 && tok != now) ++g_eyeDisagree;
    return tok != -2 ? tok : now;
}

SlViewport Mapped(const SlViewport& vp, int eye) {
    SlViewport m = vp;
    m.next = nullptr;
    if (eye >= 1 && eye <= 3) m.value = vp.value + kRightEyeViewportOffset * (uint32_t)eye;  // view v: + v * 0x100
    return m;
}

SlResult Hk_GetNewFrameToken(void*& token, const uint32_t* frameIndex) {
    SlResult r = o_GetNewFrameToken(token, frameIndex);
    if (r == 0 && token) {
        const int eye = stereo_render::FrameEye();
        std::lock_guard<std::mutex> lock(g_mutex);
        // HFWVR: the game passes no frame index (null) - our own serial per token (one token per frame, test 072)
        static uint32_t s_serial = 0;
        const uint32_t serial = ++s_serial;
        g_tokens[g_tokenPos] = {token, serial, eye};
        jittersync::OnToken(serial);
        static std::atomic<int> s_tl{0};
        if (vr::g_config.verboseLog && s_tl.fetch_add(1) < 40)
            LOG("SLDBG token %p fi %u (ptr %p) eye %d thread %lu", token, frameIndex ? *frameIndex : 0u, (const void*)frameIndex, eye, GetCurrentThreadId());
        g_tokenPos = (g_tokenPos + 1) % 16;
    }
    return r;
}

// Extra DLSS viewports mirrored from the game's: view 1 (right eye).
int ExtraViews() { return 1; }

// Constants (sl_consts.h, version 2): base 32, cameraViewToClip 32, clipToCameraView 96, clipToLensClip 160,
// clipToPrevClip 224, prevClipToClip 288, jitterOffset 352, mvecScale 360, cameraPinholeOffset 368, cameraPos 376,
// up 388, right 400, fwd 412, near 424, far 428, fov 432, aspect 436, mvInvalid 440, depthInverted 444,
// cameraMotionIncluded 445, motionVectors3D 446, reset 447, ortho 448, mvDilated 449, mvJittered 450.
// VerboseLog: one line per eye every ~2 s (DLSS sharpness investigation).
// HFWVR dev: hfwvr_slconst.trigger -> the next 12 slSetConstants in full (camera per eye, clipToPrevClip)
std::atomic<int> g_constBurst{0};
void ConstBurst(const void* values, int eye, uint32_t vp) {
    static ULONGLONG s_poll = 0;
    const ULONGLONG now = GetTickCount64();
    if (now - s_poll > 1000) {
        s_poll = now;
        const std::wstring trig = vr::g_gameDir + L"\\hfwvr_slconst.trigger";
        if (GetFileAttributesW(trig.c_str()) != INVALID_FILE_ATTRIBUTES) { DeleteFileW(trig.c_str()); g_constBurst = 12; }
    }
    if (g_constBurst.load() <= 0 || !values) return;
    --g_constBurst;
    const auto* b = static_cast<const uint8_t*>(values);
    auto f = [&](int off) { return *reinterpret_cast<const float*>(b + off); };
    LOG("SLC eye %d vp %u frame-eye %d: pos %.4f %.4f %.4f fwd %.4f %.4f %.4f right %.4f %.4f %.4f up %.4f %.4f %.4f jit %.4f %.4f "
        "mvScale %.4f %.4f | v2c %.4f %.4f %.4f %.4f / %.4f %.4f %.4f %.4f / %.4f %.4f %.4f %.4f / %.4f %.4f %.4f %.4f",
        eye, vp, stereo_render::FrameEye(), f(376), f(380), f(384), f(412), f(416), f(420), f(400), f(404), f(408), f(388), f(392), f(396),
        f(352), f(356), f(360), f(364), f(32), f(36), f(40), f(44), f(48), f(52), f(56), f(60), f(64), f(68), f(72), f(76), f(80), f(84), f(88), f(92));
    LOG("SLC   c2p %.5f %.5f %.5f %.5f / %.5f %.5f %.5f %.5f / %.5f %.5f %.5f %.5f / %.5f %.5f %.5f %.5f | flags %d %d %d %d dil %d jit %d",
        f(224), f(228), f(232), f(236), f(240), f(244), f(248), f(252), f(256), f(260), f(264), f(268), f(272), f(276), f(280), f(284),
        b[444], b[445], b[446], b[447], b[449], b[450]);
}

void LogConstants(const void* values, int eye, uint32_t vp) {
    ConstBurst(values, eye, vp);
    if (values && stereo_render::NativeActive()) {  // HFW: the jitter sequence per eye (40 evaluates, once, ~20 s into stereo)
        static int s_n = 0;
        static char s_buf[1400];
        static int s_o = 0;
        const int k = s_n++;
        if (k >= 1200 && k < 1240) {
            const float* jf = reinterpret_cast<const float*>(static_cast<const uint8_t*>(values) + 352);
            s_o += snprintf(s_buf + s_o, sizeof(s_buf) - s_o, " %d:%.3f,%.3f", eye, jf[0], jf[1]);
            if (k % 10 == 9) { LOG("SL jitter sequence (eye:x,y):%s", s_buf); s_o = 0; }
        }
    }
    if (!vr::g_config.verboseLog || !values) return;
    static ULONGLONG s_next[2] = {};
    const int e = eye == 1 ? 1 : 0;
    const ULONGLONG now = GetTickCount64();
    if (now < s_next[e]) return;
    s_next[e] = now + 2000;
    const auto* b = static_cast<const uint8_t*>(values);
    auto f = [&](int off) { return *reinterpret_cast<const float*>(b + off); };
    LOG("SL constants eye %d vp %u: jitter %.4f %.4f mvecScale %.5f %.5f pos %.3f %.3f %.3f near %.3f far %.1f fov %.4f "
        "aspect %.4f | depthInv %d camMotion %d mv3D %d reset %d dilated %d jittered %d | clipToPrevClip row3 %.5f %.5f %.5f "
        "%.5f diag %.5f %.5f",
        eye, vp, f(352), f(356), f(360), f(364), f(376), f(380), f(384), f(424), f(428), f(432), f(436), b[444], b[445],
        b[446], b[447], b[449], b[450], f(224 + 48), f(224 + 52), f(224 + 56), f(224 + 60), f(224), f(224 + 20));
}

// StereoEdgeFix inputs of the game's viewport (shared history: the game's own viewport only)
struct EdgeRec {
    float mvScale[2] = {};
    bool depthInverted = true;
    bool haveConst = false;
    uint8_t mvTag[64] = {};
    uint8_t mvRes[128] = {};
    ID3D12Resource* depth = nullptr;
    uint32_t depthState = 0;
    uint32_t extent[4] = {};  // top, left, width, height (motion vectors)
    bool haveMv = false;
};
EdgeRec g_edge;
std::mutex g_edgeMutex;

// The sl::Constants of recent slSetConstants calls, by frame token: the game may set them on another thread than the
// one that evaluates (job threads), so they are not kept per thread. The evaluate takes the newest entry with its frame
// token (both eyes may share one), else the newest of all.
struct ConstRec {
    const void* frame = nullptr;
    unsigned long long seq = 0;
    uint8_t sl[464] = {};
    float gameC2P[16] = {};
    bool haveGameC2P = false;
};
ConstRec g_const[8];
unsigned long long g_constSeq = 0;
std::mutex g_constMutex;
std::atomic<long> g_setConstCalls{0}, g_setConstThread{0}, g_constOtherThread{0}, g_constTokenMiss{0};
void StoreConstants(const uint8_t* b, const void* frame, const float* gameC2P = nullptr) {
    std::lock_guard<std::mutex> lock(g_constMutex);
    ConstRec& r = g_const[g_constSeq % 8];
    r.frame = frame;
    r.seq = ++g_constSeq;
    memcpy(r.sl, b, sizeof(r.sl));
    r.haveGameC2P = gameC2P != nullptr;
    if (gameC2P) memcpy(r.gameC2P, gameC2P, 64);
}
bool LoadGameC2P(const void* frame, float out[16]) {
    std::lock_guard<std::mutex> lock(g_constMutex);
    const ConstRec* best = nullptr;
    for (const ConstRec& r : g_const)
        if (r.seq && r.frame == frame && (!best || r.seq > best->seq)) best = &r;
    if (!best || !best->haveGameC2P) return false;
    memcpy(out, best->gameC2P, 64);
    return true;
}

// ---- HFWVR: per-eye previous camera (PerEyePrevCamera)
// Synchronized stereo alternates left / right game frames, so the game's "previous camera" (clipToPrevClip, and the
// camera part of its motion vectors) is the OTHER eye's. Each eye's DLSS history is that eye's previous frame: the
// constants get this eye's own previous camera (built from sl::Constants' camera fields), the game's original is
// kept for the motion vector rebuild (mvfix: game vector - game camera part + this eye's camera part).
struct EyeCam {
    bool valid = false;
    double pos[3] = {};
    double ax[3][3] = {};  // right, up, forward (world)
    double v2c[16] = {};   // cameraViewToClip (row-vector)
};
EyeCam g_eyeCam[2];
std::atomic<long> g_prevCamSubs{0}, g_prevCamResets{0};

bool Inv4d(const double m[16], double out[16]) {
    double a[4][8];
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c) a[r][c] = m[r * 4 + c], a[r][c + 4] = r == c ? 1.0 : 0.0;
    for (int c = 0; c < 4; ++c) {
        int piv = c;
        for (int r = c + 1; r < 4; ++r)
            if (fabs(a[r][c]) > fabs(a[piv][c])) piv = r;
        if (fabs(a[piv][c]) < 1e-15) return false;
        if (piv != c)
            for (int k = 0; k < 8; ++k) std::swap(a[piv][k], a[c][k]);
        const double d = a[c][c];
        for (int k = 0; k < 8; ++k) a[c][k] /= d;
        for (int r = 0; r < 4; ++r)
            if (r != c) {
                const double f = a[r][c];
                for (int k = 0; k < 8; ++k) a[r][k] -= f * a[c][k];
            }
    }
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c) out[r * 4 + c] = a[r][c + 4];
    return true;
}
void Mul4d(const double a[16], const double b[16], double out[16]) {
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c) {
            double s = 0;
            for (int k = 0; k < 4; ++k) s += a[r * 4 + k] * b[k * 4 + c];
            out[r * 4 + c] = s;
        }
}
EyeCam CamOf(const uint8_t* b) {
    auto f = [&](int off) { return (double)*reinterpret_cast<const float*>(b + off); };
    EyeCam c;
    for (int i = 0; i < 3; ++i) {
        c.pos[i] = f(376 + 4 * i);
        c.ax[1][i] = f(388 + 4 * i);  // up
        c.ax[0][i] = f(400 + 4 * i);  // right
        c.ax[2][i] = f(412 + 4 * i);  // forward
    }
    for (int i = 0; i < 16; ++i) c.v2c[i] = f(32 + 4 * i);
    c.valid = true;
    return c;
}
// clipToPrevClip (row vectors: prevClip = clip * M) from the current and the previous camera of the same eye
bool ClipToPrev(const EyeCam& cur, const EyeCam& prev, float out[16]) {
    double ic[16], rc[16] = {}, t[16] = {}, rp[16] = {}, a[16], b2[16], c2[16], m[16];
    if (!Inv4d(cur.v2c, ic)) return false;
    // view -> world rotation: rows = axes (v * Rc^T... row vector: world = view.x * right + view.y * up + view.z * fwd)
    for (int r = 0; r < 3; ++r)
        for (int k = 0; k < 3; ++k) rc[r * 4 + k] = cur.ax[r][k];
    rc[15] = 1;
    // translation by (cur.pos - prev.pos) (world, relative to the previous camera)
    for (int i = 0; i < 4; ++i) t[i * 5] = 1;
    for (int k = 0; k < 3; ++k) t[12 + k] = cur.pos[k] - prev.pos[k];
    // world -> previous view: columns = previous axes
    for (int r = 0; r < 3; ++r)
        for (int k = 0; k < 3; ++k) rp[k * 4 + r] = prev.ax[r][k];
    rp[15] = 1;
    Mul4d(ic, rc, a);
    Mul4d(a, t, b2);
    Mul4d(b2, rp, c2);
    Mul4d(c2, prev.v2c, m);
    for (int i = 0; i < 16; ++i) out[i] = (float)m[i];
    return true;
}
bool LoadConstants(const void* frame, uint8_t out[464]) {
    std::lock_guard<std::mutex> lock(g_constMutex);
    const ConstRec* best = nullptr;
    for (const ConstRec& r : g_const)
        if (r.seq && r.frame == frame && (!best || r.seq > best->seq)) best = &r;
    if (!best) {
        for (const ConstRec& r : g_const)
            if (r.seq && (!best || r.seq > best->seq)) best = &r;
        if (best && frame) ++g_constTokenMiss;
    }
    if (!best) return false;
    memcpy(out, best->sl, 464);
    return true;
}
thread_local const void* t_evalFrame = nullptr;  // the frame token of the evaluate running on this thread
uint32_t FiOfToken(const void* token, bool* ok) {
    std::lock_guard<std::mutex> lock(g_mutex);
    for (int n = 1; n <= 16; ++n) {  // newest first: the game recycles its tokens
        const auto& t = g_tokens[(g_tokenPos + 16 - n) % 16];
        if (t.token == token) { *ok = true; return t.index; }
    }
    *ok = false;
    return 0;
}
SlResult Hk_SetConstantsInner(const void* values, const void* frame, const SlViewport& vp);
thread_local float t_rawC2P[16];
std::atomic<int> g_devResetEvery{0};
thread_local bool t_rawC2PValid = false;
// JitterSync: report the jitter that was actually rendered (game jitter + our projection offset)
SlResult Hk_SetConstants(const void* values, const void* frame, const SlViewport& vp) {
    static uint8_t s_j[464];
    if (values && vp.value < kRightEyeViewportOffset) {  // HFW: the camera this frame renders (frame / pose pairing)
        memcpy(t_slPos, static_cast<const uint8_t*>(values) + 376, 12);
        memcpy(t_slFwd, static_cast<const uint8_t*>(values) + 412, 12);
        t_slCamValid = true;
    }
    if (values && vp.value < kRightEyeViewportOffset && vr::g_config.jitterSync) {
        bool ok = false;
        const uint32_t fi = FiOfToken(frame, &ok);
        float j[2];
        memcpy(j, static_cast<const uint8_t*>(values) + 352, 8);
        static std::atomic<int> s_cl{0};
        if (vr::g_config.verboseLog && s_cl.fetch_add(1) < 40)
            LOG("SLDBG consts token %p fi %u (%d) jitter %.4f %.4f eye %d thread %lu", frame, fi, (int)ok, j[0], j[1], EyeFor(frame), GetCurrentThreadId());
        if (ok && jittersync::AdjustJitter(fi, j)) {
            memcpy(s_j, values, sizeof(s_j));
            memcpy(s_j + 352, j, 8);
            float c2p[16], p2c[16];
            memcpy(c2p, s_j + 224, 64);
            memcpy(p2c, s_j + 288, 64);
            memcpy(t_rawC2P, c2p, 64);  // the game's vectors were made with it: mvfix's camera-part check needs it
            if (jittersync::FixClipToPrev(fi, c2p, p2c)) { memcpy(s_j + 224, c2p, 64); memcpy(s_j + 288, p2c, 64); t_rawC2PValid = true; }
            values = s_j;
        }
    }
    static uint8_t s_r[464];
    if (values && vp.value < kRightEyeViewportOffset && g_devResetEvery.load()) {  // dev: no DLSS history (reference image)
        if (values != s_r) memcpy(s_r, values, sizeof(s_r));
        s_r[447] = 1;
        values = s_r;
    }
    const SlResult r = Hk_SetConstantsInner(values, frame, vp);
    t_rawC2PValid = false;
    return r;
}
SlResult Hk_SetConstantsInner(const void* values, const void* frame, const SlViewport& vp) {
    static uint8_t s_sub[464];
    if (values && vp.value < kRightEyeViewportOffset && Enabled() && vr::g_config.perEyePrevCamera && stereo_render::NativeActive()) {
        const int e = EyeFor(frame);
        if (e == 0 || e == 1) {
            const auto* b = static_cast<const uint8_t*>(values);
            // Test 048: Streamline's camera fields are the camera node's (same for both eyes, no head pose), but the
            // game's clipToPrevClip is exact (it maps to the previous frame = the other eye: x shear +-sep/near).
            // This eye's previous frame is two frames back: clip(t) -> clip(t-1) -> clip(t-2) = c2p(t) * c2p(t-1).
            float gameC2P[16];
            memcpy(gameC2P, b + 224, 64);
            static float s_lastC2P[16];
            static int s_lastEye = -1;
            static bool s_lastReset = true;
            float c2p[16];
            bool ok = false;
            if (s_lastEye == (e ^ 1) && !b[447] && !s_lastReset) {
                for (int r = 0; r < 4; ++r)
                    for (int cc = 0; cc < 4; ++cc) {
                        double sum = 0;
                        for (int k = 0; k < 4; ++k) sum += (double)gameC2P[r * 4 + k] * s_lastC2P[k * 4 + cc];
                        c2p[r * 4 + cc] = (float)sum;
                    }
                ok = true;
            } else {
                ++g_prevCamResets;
            }
            memcpy(s_lastC2P, gameC2P, 64);
            s_lastEye = e;
            s_lastReset = b[447] != 0;
            {
                static long s_n = 0;
                if (ok && (s_n++ % 1800) == 0)
                    LOG("SL: per-eye previous camera: eye %d, game c2p shear %.5f -> this eye's %.5f (%ld substituted, %ld resets)", e,
                        gameC2P[8], c2p[8], g_prevCamSubs.load(), g_prevCamResets.load());
            }
            if (ok) {
                memcpy(s_sub, b, sizeof(s_sub));
                memcpy(s_sub + 224, c2p, 64);
                double m[16], inv[16];
                for (int i = 0; i < 16; ++i) m[i] = c2p[i];
                if (Inv4d(m, inv))
                    for (int i = 0; i < 16; ++i) reinterpret_cast<float*>(s_sub + 288)[i] = (float)inv[i];
                values = s_sub;
                ++g_prevCamSubs;
                std::lock_guard<std::mutex> lock(g_edgeMutex);
                memcpy(g_edge.mvScale, s_sub + 360, 8);
                g_edge.depthInverted = s_sub[444] != 0;
                g_edge.haveConst = true;
                StoreConstants(s_sub, frame, t_rawC2PValid ? t_rawC2P : gameC2P);
                ++g_setConstCalls;
                g_setConstThread = (long)GetCurrentThreadId();
                const int eye = EyeFor(frame);
                LogConstants(values, eye, vp.value);
                if (eye < 1 || eye > 3) return o_SetConstants(values, frame, vp);
                SlViewport mm = Mapped(vp, eye);
                Log1("constants", eye, vp.value, mm.value);
                return o_SetConstants(values, frame, mm);
            }
        }
    }
    if (values && vp.value < kRightEyeViewportOffset) {
        const auto* b = static_cast<const uint8_t*>(values);
        std::lock_guard<std::mutex> lock(g_edgeMutex);
        memcpy(g_edge.mvScale, b + 360, 8);
        g_edge.depthInverted = b[444] != 0;
        g_edge.haveConst = true;
        StoreConstants(b, frame);
        ++g_setConstCalls;
        g_setConstThread = (long)GetCurrentThreadId();
    }
    const int eye = Enabled() ? EyeFor(frame) : -1;
    LogConstants(values, Enabled() ? eye : stereo_render::FrameEye(), vp.value);
    if (eye < 1 || eye > 3) return o_SetConstants(values, frame, vp);
    SlViewport m = Mapped(vp, eye);
    Log1("constants", eye, vp.value, m.value);
    return o_SetConstants(values, frame, m);
}

// The eyes share the game's render targets: tag them on both viewports.
// ResourceTag (64 bytes): base 32, Resource* 32, type 40, lifecycle 44, extent {top,left,width,height} 48.
// Resource: base 32, type 32, native (ID3D12Resource*) 40.
std::atomic<uint32_t> g_extentFrac{0};  // DLSS input extent / texture, permille x (low 16) and y (high 16)
void LogTagSizes(const SlViewport& vp, const void* tags, uint32_t n) {
    static uint32_t s_last[2][4] = {};
    const auto* t = static_cast<const uint8_t*>(tags);
    for (uint32_t i = 0; t && i < n && i < 16; ++i, t += 64) {
        const uint32_t type = *reinterpret_cast<const uint32_t*>(t + 40);
        if (type != 3 && type != 4) continue;  // scaling input / output colour
        const uint8_t* res = *reinterpret_cast<uint8_t* const*>(t + 32);
        auto* native = res ? *reinterpret_cast<ID3D12Resource* const*>(res + 40) : nullptr;
        const uint32_t* ext = reinterpret_cast<const uint32_t*>(t + 48);
        uint32_t w = 0, h = 0;
        if (native) {
            D3D12_RESOURCE_DESC d = native->GetDesc();
            w = (uint32_t)d.Width;
            h = d.Height;
        }
        if (type == 3 && w && h && ext[2] && ext[3])  // HFW 0.22 VRS: the scene fills only this part of its targets
            g_extentFrac = std::min(1000u, ext[2] * 1000 / w) | (std::min(1000u, ext[3] * 1000 / h) << 16);
        uint32_t* last = s_last[type - 3];
        if (last[0] != w || last[1] != h || last[2] != ext[2] || last[3] != ext[3]) {
            last[0] = w; last[1] = h; last[2] = ext[2]; last[3] = ext[3];
            LOG("SL: %s colour for viewport %u: texture %u x %u, extent %u x %u at %u,%u%s", type == 3 ? "DLSS input" : "DLSS output",
                vp.value, w, h, ext[2], ext[3], ext[1], ext[0], (type == 3 ? GameStack() : std::string()).c_str());
        }
    }
}

void NoteEdgeTags(const SlViewport& vp, const void* tags, uint32_t n) {
    if (vp.value >= kRightEyeViewportOffset || !tags) return;
    const auto* t = static_cast<const uint8_t*>(tags);
    std::lock_guard<std::mutex> lock(g_edgeMutex);
    for (uint32_t i = 0; i < n && i < 32; ++i, t += 64) {
        const uint32_t type = *reinterpret_cast<const uint32_t*>(t + 40);
        const uint8_t* res = *reinterpret_cast<uint8_t* const*>(t + 32);
        if (!res) continue;
        if (type == 0) {  // depth
            g_edge.depth = *reinterpret_cast<ID3D12Resource* const*>(res + 40);
            g_edge.depthState = *reinterpret_cast<const uint32_t*>(res + 64);
        } else if (type == 1) {  // motion vectors
            memcpy(g_edge.mvTag, t, 64);
            memcpy(g_edge.mvRes, res, 128);
            memcpy(g_edge.extent, t + 48, 16);
            g_edge.haveMv = true;
            static int s_logs = 0;
            if (s_logs++ < 2) {
                auto* native = *reinterpret_cast<ID3D12Resource* const*>(res + 40);
                const D3D12_RESOURCE_DESC d = native ? native->GetDesc() : D3D12_RESOURCE_DESC{};
                LOG("SL: motion vector tag: texture %llu x %u format %d flags 0x%X state 0x%X, extent %u,%u %u x %u, lifecycle %u",
                    (unsigned long long)d.Width, d.Height, (int)d.Format, (unsigned)d.Flags,
                    *reinterpret_cast<const uint32_t*>(res + 64), g_edge.extent[1], g_edge.extent[0], g_edge.extent[2],
                    g_edge.extent[3], *reinterpret_cast<const uint32_t*>(t + 44));
            }
        }
    }
}

// The depth and motion vectors of the evaluate about to run (from the tags and constants of the left viewport).
bool EdgeInputs(stereo_edge::Inputs* out, uint8_t tag[64], uint8_t res[128]) {
    stereo_edge::Inputs in;
    {
        std::lock_guard<std::mutex> lock(g_edgeMutex);
        if (!g_edge.haveMv || !g_edge.haveConst || !g_edge.depth) return false;
        in.depth = g_edge.depth;
        in.depthState = (D3D12_RESOURCE_STATES)g_edge.depthState;
        in.mv = *reinterpret_cast<ID3D12Resource* const*>(g_edge.mvRes + 40);
        in.mvState = (D3D12_RESOURCE_STATES)*reinterpret_cast<const uint32_t*>(g_edge.mvRes + 64);
        in.x = (int)g_edge.extent[1];
        in.y = (int)g_edge.extent[0];
        in.w = (int)g_edge.extent[2];
        in.h = (int)g_edge.extent[3];
        if (!in.w || !in.h) {
            const D3D12_RESOURCE_DESC d = in.mv->GetDesc();
            in.w = (int)d.Width;
            in.h = (int)d.Height;
        }
        in.pixPerMvX = g_edge.mvScale[0] * in.w;
        in.pixPerMvY = g_edge.mvScale[1] * in.h;
        in.depthInverted = g_edge.depthInverted;
        memcpy(tag, g_edge.mvTag, 64);
        memcpy(res, g_edge.mvRes, 128);
    }
    {   // HFWVR: the eye of the evaluate (its frame token), not FrameEye() (already the next frame's at the evaluate)
        const int e = EyeFor(t_evalFrame);
        in.eye = e >= 0 ? (e & 1) : (stereo_render::FrameEye() & 1);
    }
    in.haveSl = in.haveCamPos = LoadConstants(t_evalFrame, in.sl);
    in.haveGameC2P = LoadGameC2P(t_evalFrame, in.gameC2P);
    if (in.haveSl) {
        memcpy(in.jitter, in.sl + 352, 8);  // sl::Constants jitterOffset (pixels)
        in.haveJitter = true;
    }
    memcpy(in.camPos, in.sl + 376, sizeof(in.camPos));
    *out = in;
    return true;
}

// Frame warp (warp.cpp): keep this eye's depth and motion vectors (the rebuilt ones when MotionRebuild made some).
thread_local ID3D12Resource* t_rebuiltMv = nullptr;
void WarpCapture(void* cmd) {
    ID3D12Resource* rebuilt = t_rebuiltMv;
    t_rebuiltMv = nullptr;
    if (!warp::Wanted() || !cmd || stereo_render::FrameEye() < 0) return;
    stereo_edge::Inputs in;
    uint8_t tag[64], res[128];
    if (!EdgeInputs(&in, tag, res)) return;
    if (rebuilt) {
        in.mv = rebuilt;
        in.mvState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    }
    warp::OnUpscalerInputs(static_cast<ID3D12GraphicsCommandList*>(cmd), in, in.eye);
}

// StereoEdgeFix with shared DLSS history: the fixed motion vectors replace the game's for this evaluation.
void EdgeBeforeEvaluate(const SlViewport& vp, void* cmd) {
    if (!stereo_edge::Wanted() || Enabled() || !stereo_render::NativeActive() || !cmd || !o_SetTag) return;
    stereo_edge::Inputs in;
    uint8_t tag[64], res[128];
    if (!EdgeInputs(&in, tag, res)) return;
    ID3D12Resource* out = stereo_edge::Run(static_cast<ID3D12GraphicsCommandList*>(cmd), in);
    if (!out) return;
    *reinterpret_cast<ID3D12Resource**>(res + 40) = out;
    *reinterpret_cast<uint32_t*>(res + 64) = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    *reinterpret_cast<void**>(tag + 0) = nullptr;   // next
    *reinterpret_cast<uint8_t**>(tag + 32) = res;
    *reinterpret_cast<uint32_t*>(tag + 44) = 0;     // eOnlyValidNow: Streamline copies it at once
    SlResult r;
    {
        eye_history::Suspend noHistory;
        r = o_SetTag ? o_SetTag(vp, tag, 1, cmd) : 0;
    }
    static int s_logs = 0;
    if (s_logs++ < 3) LOG("SL: stereo edge fix motion vectors tagged on viewport %u (result %d)", vp.value, r);
}

// HFW 0.30: the aim probe (depth along the game's aim ray) on the left eye's evaluate
void AimProbe(void* cmd) {
    if (!cmd || !vr::g_config.aimDepthProbe || stereo_render::FrameEye() < 0) return;
    stereo_edge::Inputs in;
    uint8_t tag[64], res[128];
    if (!EdgeInputs(&in, tag, res)) return;
    aim_probe::OnEvaluate(static_cast<ID3D12GraphicsCommandList*>(cmd), in);
}

// MotionRebuild with per-eye DLSS history: this eye's rebuilt motion vectors replace the game's on its viewport.
thread_local uint8_t t_evalMvTag[64], t_evalMvRes[128];
thread_local bool t_evalMvTagValid = false;
bool RebuildBeforeEvaluate(const SlViewport& vp, void* cmd) {
    t_evalMvTagValid = false;
    if (!mvfix::Wanted() || !cmd) return false;  // (user 0.19: the game never resolved slSetTag -> o_SetTag null, rebuild off)
    stereo_edge::Inputs in;
    uint8_t tag[64], res[128];
    if (!EdgeInputs(&in, tag, res)) {
        static int s_n = 0;
        if (s_n++ < 3) LOG("SL: motion rebuild: no depth / motion vector tags yet");
        return false;
    }
    ID3D12Resource* out = mvfix::Run(static_cast<ID3D12GraphicsCommandList*>(cmd), in);
    if (!out) return false;
    t_rebuiltMv = out;
    *reinterpret_cast<ID3D12Resource**>(res + 40) = out;
    *reinterpret_cast<uint32_t*>(res + 64) = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    *reinterpret_cast<void**>(tag + 0) = nullptr;   // next
    *reinterpret_cast<uint8_t**>(tag + 32) = res;
    *reinterpret_cast<uint32_t*>(tag + 44) = 0;     // eOnlyValidNow: Streamline copies it at once
    SlResult r;
    {
        eye_history::Suspend noHistory;  // Streamline copies the tag into its pool: not a history copy of the game
        r = o_SetTag ? o_SetTag(vp, tag, 1, cmd) : 0;  // (HFW: the evaluate input swap below is what counts)
    }
    static int s_logs = 0;
    if (s_logs++ < 6) LOG("SL: rebuilt motion vectors tagged on viewport %u, eye %d (result %d): game %p -> rebuilt %p", vp.value, in.eye, r, (void*)in.mv, (void*)out);
    // HFW: the game passes its tags with the evaluate (inputs), which win over slSetTag: replace the evaluate's own tag
    memcpy(t_evalMvRes, res, 128);
    memcpy(t_evalMvTag, tag, 64);
    *reinterpret_cast<uint8_t**>(t_evalMvTag + 32) = t_evalMvRes;
    t_evalMvTagValid = true;
    return true;
}

// HFW: Streamline 2.x games may pass the resource tags as evaluate inputs instead of slSetTag. Recognised by shape
// (the ResourceTag GUID is logged once): base 32, Resource* +32, type +40 (< 64), lifecycle +44 (< 4); Resource: native +40.
bool LooksLikeTag(const SlBase* b) {
    __try {
        const auto* t = reinterpret_cast<const uint8_t*>(b);
        const uint32_t type = *reinterpret_cast<const uint32_t*>(t + 40), life = *reinterpret_cast<const uint32_t*>(t + 44);
        const uint8_t* res = *reinterpret_cast<uint8_t* const*>(t + 32);
        if (type >= 64 || life >= 4 || !res) return false;
        auto* native = *reinterpret_cast<ID3D12Resource* const*>(res + 40);
        if (!native) return false;
        const D3D12_RESOURCE_DESC d = native->GetDesc();
        return d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && d.Width > 0 && d.Width < 65536;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
GUID g_tagGuid{};
bool g_haveTagGuid = false;
const uint8_t* g_inTagPtr[16];
void NoteEvalTags(const SlViewport& gameVp, const SlBase** inputs, uint32_t n) {
    uint8_t buf[16 * 64];
    uint32_t k = 0;
    static int s_logs = 0;
    for (uint32_t i = 0; i < n && i < 16; ++i) {
        g_inTagPtr[i] = nullptr;
        const SlBase* b = inputs[i];
        if (!b || IsEqualGUID(b->type, kViewportType)) continue;
        bool tag = g_haveTagGuid ? IsEqualGUID(b->type, g_tagGuid) : LooksLikeTag(b);
        if (s_logs < 12) {
            ++s_logs;
            const GUID& g = b->type;
            LOG("SL: evaluate input %u: {%08lX-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X} version %zu%s%s", i, g.Data1, g.Data2, g.Data3,
                g.Data4[0], g.Data4[1], g.Data4[2], g.Data4[3], g.Data4[4], g.Data4[5], g.Data4[6], g.Data4[7], b->version,
                tag ? " -> resource tag type " : "", tag ? std::to_string(*reinterpret_cast<const uint32_t*>(reinterpret_cast<const uint8_t*>(b) + 40)).c_str() : "");
        }
        if (!tag) continue;
        if (!g_haveTagGuid && *reinterpret_cast<const uint32_t*>(reinterpret_cast<const uint8_t*>(b) + 40) == 1) { g_tagGuid = b->type; g_haveTagGuid = true; }
        memcpy(buf + 64 * k++, b, 64);
        g_inTagPtr[i] = reinterpret_cast<const uint8_t*>(b);
    }
    if (k) { LogTagSizes(gameVp, buf, k); NoteEdgeTags(gameVp, buf, k); }
}

SlResult Hk_SetTag(const SlViewport& vp, const void* tags, uint32_t n, void* cmd) {
    {   // HFWVR: which buffer types the game tags (once per new type)
        static uint64_t s_seen = 0;
        const auto* t = static_cast<const uint8_t*>(tags);
        for (uint32_t i = 0; t && i < n && i < 16; ++i, t += 64) {
            const uint32_t type = *reinterpret_cast<const uint32_t*>(t + 40);
            if (type < 64 && !(s_seen & (1ull << type))) {
                s_seen |= 1ull << type;
                const uint8_t* res = *reinterpret_cast<uint8_t* const*>(t + 32);
                auto* native = res ? *reinterpret_cast<ID3D12Resource* const*>(res + 40) : nullptr;
                D3D12_RESOURCE_DESC d{};
                if (native) d = native->GetDesc();
                LOG("SL: game tags buffer type %u: %llu x %u format %d, lifecycle %u", type, (unsigned long long)d.Width, d.Height,
                    (int)d.Format, *reinterpret_cast<const uint32_t*>(t + 44));
            }
        }
    }
    LogTagSizes(vp, tags, n);
    NoteEdgeTags(vp, tags, n);
    SlResult r = o_SetTag(vp, tags, n, cmd);
    if (Enabled() && vp.value < kRightEyeViewportOffset)
        for (int v = 1; v <= ExtraViews(); ++v) {
            SlViewport m = Mapped(vp, v);
            o_SetTag(m, tags, n, cmd);
        }
    return r;
}

// Foveated DLSS (fovdlss.cpp): the eye of the evaluate about to run on this thread, and its gaze centre.
void FoveatedDlssEye() {
    // HFWVR: the evaluate's eye comes from its frame token (FrameEye() is already the next frame's here)
    const int tok = t_evalFrame ? EyeFor(t_evalFrame) : -1;
    const int view = tok >= 0 ? tok : stereo_render::FrameEye();
    const int eye = stereo_render::NativeActive() && view >= 0 ? (view & 1) : 0;
    fovdlss::SetThreadEye(eye);
    if (!vr::g_config.foveatedDlss) return;
    unsigned w = 0, h = 0;
    float gx = 0.f, gy = 0.f;
    if (fovdlss::LastRenderSize(w, h) && vrs::GazeForCurrentEye((float)w / (float)h, &gx, &gy))
        fovdlss::SetEyeCenter(eye, 0.5f + 0.5f * gx, 0.5f - 0.5f * gy);
    else
        fovdlss::SetEyeCenter(eye, 0.5f, 0.5f);
}

SlResult Hk_Evaluate(Feature f, const void* frame, const SlBase** inputs, uint32_t n, void* cmd) {
    if (f != kFeatureDLSS) return o_Evaluate(f, frame, inputs, n, cmd);
    eye_history::Suspend noHistory;  // copies inside the DLSS evaluate (Streamline, NGX, fovdlss) are not the game's history
    t_evalFrame = frame;
    if ((DWORD)g_setConstThread.load() != GetCurrentThreadId()) ++g_constOtherThread;
    FoveatedDlssEye();
    const SlViewport* vp = nullptr;
    if (inputs && n && n <= 16)
        for (uint32_t i = 0; i < n && !vp; ++i)
            if (inputs[i] && IsEqualGUID(inputs[i]->type, kViewportType)) vp = static_cast<const SlViewport*>(inputs[i]);
    if (vp && n <= 16) NoteEvalTags(*vp, inputs, n);
    if (!Enabled() || !vp) {
        WarpCapture(cmd);  // (the game's motion vectors)
        if (vp && !Enabled()) EdgeBeforeEvaluate(*vp, cmd);
        return o_Evaluate(f, frame, inputs, n, cmd);
    }
    const int eye = EyeFor(frame);
    g_lastEval = GetTickCount64();
    QueueRenderedFrame(eye);
    if (eye >= 0) ++g_evals[eye & 1];
    const SlBase* copy[16];
    auto swapMv = [&] {  // HFW: the rebuilt vectors replace the motion vector tag passed with the evaluate
        if (!t_evalMvTagValid) return;
        for (uint32_t i = 0; i < n && i < 16; ++i)
            if (g_inTagPtr[i] && *reinterpret_cast<const uint32_t*>(g_inTagPtr[i] + 40) == 1) {
                uint8_t* t = t_evalMvTag;
                memcpy(t, g_inTagPtr[i], 32);  // the game's header (GUID, version)
                *reinterpret_cast<void**>(t) = nullptr;
                copy[i] = reinterpret_cast<const SlBase*>(t);
                static std::atomic<int> s_l{0};
                if (s_l.fetch_add(1) < 4) LOG("SL: evaluate input %u (motion vectors) replaced by the rebuilt ones", i);
            }
    };
    if (eye < 1 || eye > 3) {
        MaybeRecreate(*vp);
        for (uint32_t i = 0; i < n; ++i) copy[i] = inputs[i];
        RebuildBeforeEvaluate(*vp, cmd);
        swapMv();
        WarpCapture(cmd);  // after the rebuild: the dev dumps hold the vectors DLSS gets
        AimProbe(cmd);
        return o_Evaluate(f, frame, n ? copy : inputs, n, cmd);
    }
    SlViewport m = Mapped(*vp, eye);
    MaybeRecreate(m);
    for (uint32_t i = 0; i < n; ++i) copy[i] = inputs[i] == vp ? &m : inputs[i];
    Log1("evaluate DLSS", eye, vp->value, m.value);
    RebuildBeforeEvaluate(m, cmd);
    swapMv();
    WarpCapture(cmd);
    const long a = g_evals[0], b = g_evals[1];
    if ((a + b) % 1800 == 0)
        LOG("SL: frame pairing (camera update per evaluate): newest %ld, 1 back %ld, 2 back %ld, 3 back %ld, no camera match %ld",
            g_pairMatch[0].load(), g_pairMatch[1].load(), g_pairMatch[2].load(), g_pairMatch[3].load(), g_pairMatch[4].load());
        LOG("SL: DLSS evaluations left %ld right %ld, token/frame eye disagreements %ld; slSetConstants calls %ld (thread %ld, evaluate thread %lu; "
            "%ld evaluates after constants from another thread, %ld frame token misses)",
            a, b, (long)g_eyeDisagree, g_setConstCalls.load(), g_setConstThread.load(), GetCurrentThreadId(), g_constOtherThread.load(),
            g_constTokenMiss.load());
    return o_Evaluate(f, frame, copy, n, cmd);
}

SlResult Hk_Allocate(void* cmd, Feature f, const SlViewport& vp) {
    SlResult r = o_Allocate(cmd, f, vp);
    if (f == kFeatureDLSS && Enabled() && vp.value < kRightEyeViewportOffset)
        for (int v = 1; v <= ExtraViews(); ++v) {
            SlViewport m = Mapped(vp, v);
            SlResult r2 = o_Allocate(cmd, f, m);
            LOG("SL: allocate DLSS viewport %u (result %d) and view %d viewport %u (result %d)", vp.value, r, v, m.value, r2);
        }
    return r;
}

SlResult Hk_Free(Feature f, const SlViewport& vp) {
    SlResult r = o_Free(f, vp);
    if (f == kFeatureDLSS && vp.value < kRightEyeViewportOffset) {
        for (int v = 1; v <= 3; ++v) {
            SlViewport m = Mapped(vp, v);
            o_Free(f, m);  // fine if it was never allocated
        }
        LOG("SL: free DLSS viewport %u and its view viewports", vp.value);
    }
    return r;
}

// DLSSOptions: base 32, mode 32, outputWidth 36, outputHeight 40
// DLSSOptions (sl_dlss.h, struct version 3): base 32, mode 32, outputWidth 36, outputHeight 40, sharpness 44,
// preExposure 48, exposureScale 52, 3 Booleans 56..58, presets dlaa 60 / quality 64 / balanced 68 / performance 72 /
// ultraPerformance 76 / ultraQuality 80, useAutoExposure 84, alphaUpscalingEnabled 85 (size 88).
// DlssPreset != Default: a copy with every preset field set is passed on (both eye viewports).
uint8_t g_optCopy[128];
const void* WithPreset(const void* options) {
    int preset = vr::g_config.dlssPreset;
    const int quality = 0;  // DlssQuality removed (user Nov 25): the game's mode
    if (preset && !fovdlss::PresetSupported((unsigned)preset)) preset = 0;  // HFW test 034: E on DLSS 3.5 = black
    if (!options || (!preset && !quality)) return options;
    const size_t ver = *reinterpret_cast<const size_t*>(static_cast<const uint8_t*>(options) + 24);
    static size_t s_loggedVer = ~0ull;
    static int s_loggedP = -1, s_loggedQ = -1;
    if (ver != s_loggedVer || preset != s_loggedP || quality != s_loggedQ) {
        s_loggedVer = ver, s_loggedP = preset, s_loggedQ = quality;
        LOG("SL: DLSSOptions struct version %zu; preset %d, quality mode %d forced %s", ver, preset, quality, ver >= 1 ? "" : "(too old: not applied)");
    }
    if (ver < 1) return options;
    memcpy(g_optCopy, options, 88);
    if (preset)
        for (int off = 60; off <= 80; off += 4) memcpy(g_optCopy + off, &preset, 4);
    if (quality && *reinterpret_cast<const uint32_t*>(g_optCopy + 32) != 0)  // (mode 0 = off: left alone)
        memcpy(g_optCopy + 32, &quality, 4);
    reinterpret_cast<SlBase*>(g_optCopy)->next = nullptr;  // our copy carries no chained structs
    return g_optCopy;
}

// last options the game set (game viewport), to re-apply when DlssPreset changes in the menu
uint8_t g_lastOpt[128];
bool g_haveLastOpt = false;
SlViewport g_lastOptVp{};
std::mutex g_optMutex;

SlResult Hk_DLSSSetOptions(const SlViewport& vp, const void* options_) {
    if (options_ && vp.value < kRightEyeViewportOffset) {
        std::lock_guard<std::mutex> lock(g_optMutex);
        memcpy(g_lastOpt, options_, 88);
        reinterpret_cast<SlBase*>(g_lastOpt)->next = nullptr;
        g_lastOptVp = vp;
        g_lastOptVp.next = nullptr;
        g_haveLastOpt = true;
    }
    const void* options = WithPreset(options_);
    if (options && vp.value < kRightEyeViewportOffset) {
        const auto* o = static_cast<const uint8_t*>(options);
        const uint32_t mode = *reinterpret_cast<const uint32_t*>(o + 32), ow = *reinterpret_cast<const uint32_t*>(o + 36),
                       oh = *reinterpret_cast<const uint32_t*>(o + 40);
        static uint32_t s_m = ~0u, s_w = 0, s_h = 0;
        if (mode != s_m || ow != s_w || oh != s_h) {
            s_m = mode; s_w = ow; s_h = oh;
            LOG("SL: DLSS options viewport %u: mode %u, output %u x %u; from%s", vp.value, mode, ow, oh, GameStack().c_str());
        }
    }
    SlResult r = o_DLSSSetOptions(vp, options);
    if (vp.value < kRightEyeViewportOffset) {  // mirror always (cheap), so switching PerEyeDlss on works live
        for (int v = 1; v <= ExtraViews(); ++v) {
            SlViewport m = Mapped(vp, v);
            SlResult r2 = o_DLSSSetOptions(m, options);
            static std::atomic<int> s_n{0};
            if (s_n.fetch_add(1) < 6)
                LOG("SL: DLSS options for viewport %u (result %d) mirrored to %u (result %d)", vp.value, r, m.value, r2);
        }
    }
    return r;
}

using DLSSGetOptimal_t = SlResult (*)(const void* options, void* settings);
DLSSGetOptimal_t o_DLSSGetOptimal = nullptr;
// DLSSOptimalSettings (sl_dlss.h): base 32, optimalRenderWidth 32, optimalRenderHeight 36, optimalSharpness 40,
// renderWidthMin 44, renderHeightMin 48, renderWidthMax 52, renderHeightMax 56 - the dynamic-resolution range.
SlResult Hk_DLSSGetOptimal(const void* options, void* settings) {
    // HFWVR: DlssQuality -> the render size of the chosen mode (the game sizes its targets from these settings)
    uint8_t optq[128];
    const int quality = 0;  // DlssQuality removed (user Nov 25)
    if (options && quality && *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(options) + 32) != 0) {
        memcpy(optq, options, 88);
        reinterpret_cast<SlBase*>(optq)->next = nullptr;
        memcpy(optq + 32, &quality, 4);
        options = optq;
    }
    SlResult r = o_DLSSGetOptimal(options, settings);
    if (options && settings) {
        const auto* o = static_cast<const uint8_t*>(options);
        auto* st = static_cast<uint8_t*>(settings);
        auto u = [&](int off) -> uint32_t& { return *reinterpret_cast<uint32_t*>(st + off); };
        const uint32_t minW = u(44), minH = u(48), maxW = u(52), maxH = u(56);
        const bool pin = r == 0 && vr::g_config.disableDynamicResolution && u(32) && u(36);
        if (pin) {
            // HFWVR: pin the dynamic-resolution range to the chosen mode's optimal size (FF16 pinned to 50 %, which
            // forced Performance in Crimson Desert whatever the quality setting).
            uint32_t pw = u(32), ph = u(36);
            if (minW && maxW && minW <= maxW) pw = std::clamp(pw, minW, maxW);
            if (minH && maxH && minH <= maxH) ph = std::clamp(ph, minH, maxH);
            u(44) = u(52) = pw; u(48) = u(56) = ph;
        }
        static int s_n = 0;
        if (s_n++ < 12)
            LOG("SL: DLSS optimal settings for mode %u output %u x %u -> render %u x %u, dynamic range %u x %u .. %u x %u%s %u x %u (result %d); from%s",
                *reinterpret_cast<const uint32_t*>(o + 32), *reinterpret_cast<const uint32_t*>(o + 36),
                *reinterpret_cast<const uint32_t*>(o + 40), u(32), u(36), minW, minH, maxW, maxH,
                pin ? " -> range pinned to" : ", unchanged", u(44), u(48), r, GameStack().c_str());
    }
    return r;
}

SlResult Hk_GetFeatureFunction(Feature f, const char* name, void*& fn) {
    SlResult r = o_GetFeatureFunction(f, name, fn);
    static int s_n = 0;
    if (s_n++ < 12) LOG("SL: slGetFeatureFunction(feature %u, %s) -> %d", f, name ? name : "?", r);
    if (r == 0 && fn && name && !strcmp(name, "slDLSSGetOptimalSettings")) {
        if (!o_DLSSGetOptimal) o_DLSSGetOptimal = reinterpret_cast<DLSSGetOptimal_t>(fn);
        fn = reinterpret_cast<void*>(&Hk_DLSSGetOptimal);
        LOG("SL: slDLSSGetOptimalSettings wrapped");
    }
    if (r == 0 && fn && name && !strcmp(name, "slDLSSSetOptions")) {
        if (!o_DLSSSetOptions) o_DLSSSetOptions = reinterpret_cast<DLSSSetOptions_t>(fn);
        fn = reinterpret_cast<void*>(&Hk_DLSSSetOptions);
        LOG("SL: slDLSSSetOptions wrapped");
    }
    return r;
}

bool IsStreamline(HMODULE m) {
    char path[MAX_PATH] = {};
    if (!m || !GetModuleFileNameA(m, path, MAX_PATH)) return false;
    const char* n = strrchr(path, '\\');
    n = n ? n + 1 : path;
    return !_stricmp(n, "sl.interposer.dll");
}

template <typename T>
FARPROC Wrap(FARPROC real, T& orig, T hook) {
    if (!orig) orig = reinterpret_cast<T>(real);
    return reinterpret_cast<FARPROC>(hook);
}

// Diagnostics: which features the game asks about, and what Streamline answers (the test PC runs FSR with DLSS
// selected in the game's config, Nov 9)
SlResult Hk_IsFeatureSupported(Feature f, const void* adapterInfo) {
    SlResult r = o_IsFeatureSupported(f, adapterInfo);
    if (f == kFeatureDLSS && vr::g_config.devNoDlss) {
        LOG("SL: slIsFeatureSupported(DLSS) -> %d, reported as unsupported (DevNoDlss)", r);
        r = (SlResult)7;  // eErrorAdapterNotSupported
    }
    LOG("SL: slIsFeatureSupported(feature %u) -> %d", f, r);
    return r;
}
SlResult Hk_Init(const void* pref, uint64_t sdkVersion) {
    const SlResult r = o_Init(pref, sdkVersion);
    const auto* p = static_cast<const uint8_t*>(pref);
    // sl::Preferences: showConsole 32, logLevel 36, pathsToPlugins 40, numPathsToPlugins 48, pathToLogsAndData 56,
    // logMessageCallback 64, applicationId 72, engine 76, engineVersion 80, projectId 88, renderAPI 96, flags 100,
    // featuresToLoad 104, numFeaturesToLoad 112
    uint32_t nf = p ? *reinterpret_cast<const uint32_t*>(p + 112) : 0;
    const uint32_t* feats = p ? *reinterpret_cast<const uint32_t* const*>(p + 104) : nullptr;
    char list[128] = "";
    for (uint32_t i = 0; feats && i < nf && i < 8; ++i) snprintf(list + strlen(list), sizeof(list) - strlen(list), " %u", feats[i]);
    LOG("SL: slInit(sdk 0x%llX, flags 0x%X, %u features:%s) -> %d", (unsigned long long)sdkVersion,
        p ? *reinterpret_cast<const uint32_t*>(p + 100) : 0, nf, list, r);
    return r;
}

SlResult Hk_IsFeatureLoaded(Feature f, bool& loaded) {
    const SlResult r = o_IsFeatureLoaded(f, loaded);
    LOG("SL: slIsFeatureLoaded(feature %u) -> %d, loaded %d", f, r, (int)loaded);
    return r;
}
SlResult Hk_SetFeatureLoaded(Feature f, bool loaded) {
    const SlResult r = o_SetFeatureLoaded(f, loaded);
    LOG("SL: slSetFeatureLoaded(feature %u, %d) -> %d", f, (int)loaded, r);
    return r;
}
SlResult Hk_GetFeatureVersion(Feature f, void* version) {
    const SlResult r = o_GetFeatureVersion(f, version);
    const auto* v = static_cast<const uint32_t*>(version);  // sl::FeatureVersion: base 32 bytes, then versionSL (3 u32), versionNGX (3 u32)
    LOG("SL: slGetFeatureVersion(feature %u) -> %d, SL %u.%u.%u, NGX %u.%u.%u", f, r, v ? v[8] : 0, v ? v[9] : 0, v ? v[10] : 0,
        v ? v[11] : 0, v ? v[12] : 0, v ? v[13] : 0);
    return r;
}
SlResult Hk_GetFeatureRequirements(Feature f, void* req) {
    const SlResult r = o_GetFeatureRequirements(f, req);
    const auto* q = static_cast<const uint32_t*>(req);  // sl::FeatureRequirements: flags at 32, maxNumViewports 36, maxNumCPUThreads 40
    LOG("SL: slGetFeatureRequirements(feature %u) -> %d, flags 0x%X, viewports %u", f, r, q ? q[8] : 0, q ? q[9] : 0);
    return r;
}

FARPROC WINAPI Hk_GetProcAddress(HMODULE m, LPCSTR name) {
    FARPROC p = o_GetProcAddress(m, name);
    if (!p || !HIWORD(reinterpret_cast<ULONG_PTR>(name)) || strncmp(name, "sl", 2) != 0 || !IsStreamline(m)) return p;
    FARPROC r = p;
    if (!strcmp(name, "slGetNewFrameToken")) r = Wrap(p, o_GetNewFrameToken, &Hk_GetNewFrameToken);
    else if (!strcmp(name, "slSetConstants")) r = Wrap(p, o_SetConstants, &Hk_SetConstants);
    else if (!strcmp(name, "slSetTag")) r = Wrap(p, o_SetTag, &Hk_SetTag);
    else if (!strcmp(name, "slEvaluateFeature")) r = Wrap(p, o_Evaluate, &Hk_Evaluate);
    else if (!strcmp(name, "slAllocateResources")) r = Wrap(p, o_Allocate, &Hk_Allocate);
    else if (!strcmp(name, "slFreeResources")) r = Wrap(p, o_Free, &Hk_Free);
    else if (!strcmp(name, "slGetFeatureFunction")) r = Wrap(p, o_GetFeatureFunction, &Hk_GetFeatureFunction);
    else if (!strcmp(name, "slIsFeatureSupported")) r = Wrap(p, o_IsFeatureSupported, &Hk_IsFeatureSupported);
    else if (!strcmp(name, "slInit")) r = Wrap(p, o_Init, &Hk_Init);
    else if (!strcmp(name, "slIsFeatureLoaded")) r = Wrap(p, o_IsFeatureLoaded, &Hk_IsFeatureLoaded);
    else if (!strcmp(name, "slSetFeatureLoaded")) r = Wrap(p, o_SetFeatureLoaded, &Hk_SetFeatureLoaded);
    else if (!strcmp(name, "slGetFeatureVersion")) r = Wrap(p, o_GetFeatureVersion, &Hk_GetFeatureVersion);
    else if (!strcmp(name, "slGetFeatureRequirements")) r = Wrap(p, o_GetFeatureRequirements, &Hk_GetFeatureRequirements);
    if (r != p) LOG("SL: %s wrapped", name);
    return r;
}

}  // namespace

// HFW (user 0.19: changing the model did nothing): Streamline keeps its DLSS feature when only the preset changes, so
// the next evaluate of each viewport frees it (slFreeResources, after the game queue is idle) and Streamline creates it
// again with the new preset (fovdlss forces the preset at that NGX create).
namespace {
std::atomic<int> g_recreateMask{0};  // bit 0: game viewport, bit 1: right-eye viewport (+256)
using PFN_slFreeResources = SlResult (*)(uint32_t feature, const SlViewport& vp);
void MaybeRecreate(const SlViewport& vp) {
    const int bit = vp.value >= kRightEyeViewportOffset ? 2 : 1;
    if (!(g_recreateMask.load() & bit)) return;
    g_recreateMask.fetch_and(~bit);
    static PFN_slFreeResources s_free = nullptr;
    if (!s_free)
        if (HMODULE m = GetModuleHandleW(L"sl.interposer.dll")) s_free = reinterpret_cast<PFN_slFreeResources>(GetProcAddress(m, "slFreeResources"));
    if (!s_free) { LOG("SL: slFreeResources not found - the DLSS model applies after the game recreates DLSS"); return; }
    const bool idle = xr::WaitGameQueueIdle();
    const SlResult r = s_free(0 /* kFeatureDLSS */, vp);
    LOG("SL: DLSS feature of viewport %u freed for the model change (queue idle %d, result %d) - recreated with preset %d", vp.value,
        (int)idle, r, vr::g_config.dlssPreset);
}
}  // namespace

void ReapplyDlssOptions() {
    g_recreateMask = 3;
    uint8_t opt[128];
    SlViewport vp{};
    {
        std::lock_guard<std::mutex> lock(g_optMutex);
        if (!g_haveLastOpt || !o_DLSSSetOptions) {
            LOG("SL: DLSS model change saved; applies when the game next sets its DLSS options");
            return;
        }
        memcpy(opt, g_lastOpt, sizeof(opt));
        vp = g_lastOptVp;
    }
    const SlResult r = Hk_DLSSSetOptions(vp, opt);
    LOG("SL: DLSS options re-applied (preset %d, result %d)", vr::g_config.dlssPreset, r);
}

bool DlssEvaluatingRecently() { return GetTickCount64() - g_lastEval.load() < 500; }

void Install() {
    auto* base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
    const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return;
    int patched = 0;
    for (auto* imp = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress); imp->Name; ++imp) {
        if (_stricmp(reinterpret_cast<const char*>(base + imp->Name), "kernel32.dll") != 0) continue;
        auto* names = reinterpret_cast<IMAGE_THUNK_DATA*>(base + (imp->OriginalFirstThunk ? imp->OriginalFirstThunk : imp->FirstThunk));
        auto* addrs = reinterpret_cast<IMAGE_THUNK_DATA*>(base + imp->FirstThunk);
        for (; names->u1.AddressOfData; ++names, ++addrs) {
            if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)) continue;
            if (strcmp(reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + names->u1.AddressOfData)->Name, "GetProcAddress")) continue;
            DWORD old;
            if (!VirtualProtect(&addrs->u1.Function, sizeof(void*), PAGE_READWRITE, &old)) continue;
            o_GetProcAddress = reinterpret_cast<GetProcAddress_t>(addrs->u1.Function);
            addrs->u1.Function = reinterpret_cast<ULONG_PTR>(&Hk_GetProcAddress);
            VirtualProtect(&addrs->u1.Function, sizeof(void*), old, &old);
            ++patched;
        }
    }
    LOG("SL: GetProcAddress import %s (PerEyeDlss=%d)", patched ? "redirected" : "NOT found", (int)vr::g_config.perEyeDlss);
}

// HFWVR: Crimson Desert imports the Streamline functions statically (sl.interposer.dll IAT) - wrap them there.
void InstallIat() {
    auto* base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
    const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return;
    int patched = 0;
    for (auto* imp = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress); imp->Name; ++imp) {
        if (_stricmp(reinterpret_cast<const char*>(base + imp->Name), "sl.interposer.dll") != 0) continue;
        HMODULE sl = GetModuleHandleW(L"sl.interposer.dll");
        auto* names = reinterpret_cast<IMAGE_THUNK_DATA*>(base + (imp->OriginalFirstThunk ? imp->OriginalFirstThunk : imp->FirstThunk));
        auto* addrs = reinterpret_cast<IMAGE_THUNK_DATA*>(base + imp->FirstThunk);
        for (; names->u1.AddressOfData; ++names, ++addrs) {
            if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)) continue;
            const char* name = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + names->u1.AddressOfData)->Name;
            FARPROC real = reinterpret_cast<FARPROC>(addrs->u1.Function);
            if (sl && !real) real = GetProcAddress(sl, name);
            FARPROC w = real;
            if (!strcmp(name, "slGetNewFrameToken")) w = Wrap(real, o_GetNewFrameToken, &Hk_GetNewFrameToken);
            else if (!strcmp(name, "slSetConstants")) w = Wrap(real, o_SetConstants, &Hk_SetConstants);
            else if (!strcmp(name, "slSetTag")) w = Wrap(real, o_SetTag, &Hk_SetTag);
            else if (!strcmp(name, "slEvaluateFeature")) w = Wrap(real, o_Evaluate, &Hk_Evaluate);
            else if (!strcmp(name, "slGetFeatureFunction")) w = Wrap(real, o_GetFeatureFunction, &Hk_GetFeatureFunction);
            else if (!strcmp(name, "slIsFeatureSupported")) w = Wrap(real, o_IsFeatureSupported, &Hk_IsFeatureSupported);
            else if (!strcmp(name, "slInit")) w = Wrap(real, o_Init, &Hk_Init);
            else if (!strcmp(name, "slIsFeatureLoaded")) w = Wrap(real, o_IsFeatureLoaded, &Hk_IsFeatureLoaded);
            else if (!strcmp(name, "slSetFeatureLoaded")) w = Wrap(real, o_SetFeatureLoaded, &Hk_SetFeatureLoaded);
            else if (!strcmp(name, "slGetFeatureVersion")) w = Wrap(real, o_GetFeatureVersion, &Hk_GetFeatureVersion);
            else if (!strcmp(name, "slGetFeatureRequirements")) w = Wrap(real, o_GetFeatureRequirements, &Hk_GetFeatureRequirements);
            if (w == real || !real) continue;
            DWORD old;
            if (!VirtualProtect(&addrs->u1.Function, sizeof(void*), PAGE_READWRITE, &old)) continue;
            addrs->u1.Function = reinterpret_cast<ULONG_PTR>(w);
            VirtualProtect(&addrs->u1.Function, sizeof(void*), old, &old);
            ++patched;
        }
    }
    // slAllocateResources / slFreeResources are not imported: get them from the interposer for the per-eye viewport
    if (HMODULE sl = GetModuleHandleW(L"sl.interposer.dll")) {
        if (!o_Allocate) o_Allocate = reinterpret_cast<Allocate_t>(GetProcAddress(sl, "slAllocateResources"));
        if (!o_Free) o_Free = reinterpret_cast<Free_t>(GetProcAddress(sl, "slFreeResources"));
    }
    LOG("SL: %d sl.interposer imports wrapped (PerEyeDlss=%d)", patched, (int)vr::g_config.perEyeDlss);
}

void DevResetEvery(int on) { g_devResetEvery = on; }

// HFW 0.22: fraction of the game's render targets the scene fills (DLSS input extent / texture); false if unknown.
bool RenderExtentFraction(float* fx, float* fy) {
    const uint32_t v = g_extentFrac.load();
    if (!v) return false;
    *fx = (v & 0xFFFF) / 1000.f;
    *fy = (v >> 16) / 1000.f;
    return *fx > 0.05f && *fy > 0.05f;
}

}  // namespace sl_hooks
