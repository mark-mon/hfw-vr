#include "jittersync.h"

#include <windows.h>

#include <atomic>
#include <cmath>
#include <cstdio>

#include "config.h"
#include "log.h"

namespace jittersync {
namespace {
float Halton(uint32_t i, uint32_t b) { float f = 1, r = 0; while (i) { f /= b; r += f * (i % b); i /= b; } return r; }
constexpr uint32_t kPhases = 64;           // ring size (association only)
std::atomic<uint32_t> g_period{0};         // game jitter period (0 = none), calibrated
const uint32_t kPeriods[] = {0, 8, 16, 32, 64, 128, 256, 512, 1024, 2048, 4096, 8192};
std::atomic<int> g_k{-100};             // game jitter index = (frameIndex + k) & 63, calibrated on the render thread
std::atomic<uint32_t> g_w{0}, g_h{0};
std::atomic<long long> g_tokenFi{-1};   // token taken in the current main-thread frame (-1: not yet)
std::atomic<long long> g_lastTokenFi{-1};
struct Rec { uint32_t fi; float dx, dy; float nx, ny; bool valid; };  // pixels added to the game's jitter, and the NDC offset
Rec g_ring[kPhases];
SRWLOCK g_lock = SRWLOCK_INIT;
std::atomic<int> g_dbg{0};
std::atomic<long> g_applied{0}, g_hits{0}, g_misses{0}, g_calibs{0}, g_calibFail{0};

// game index = ((serial + k) mod period) + base   (test 077: base 1, period 32 -> indices 1..32)
std::atomic<int> g_base{0};
void Game(uint32_t fi, int k, float* jx, float* jy, uint32_t period, int base) {
    uint32_t i = fi + (uint32_t)k;
    if (period) i %= period;
    i += (uint32_t)base;
    *jx = Halton(i, 2) - 0.5f;
    *jy = Halton(i, 3) - 0.5f;
}
void Wanted(uint32_t fi, int k, float* jx, float* jy, uint32_t period, int base) {
    uint32_t t = (fi + (uint32_t)k) >> 1;  // one phase per tick, both eyes
    if (period) t %= period;
    t += (uint32_t)base;
    *jx = Halton(t, 2) - 0.5f;
    *jy = Halton(t, 3) - 0.5f;
}
bool On() { return vr::g_config.jitterSync && vr::g_config.vrMode == 2; }
}  // namespace

void OnFrameStart() {
    if (g_dbg.load(std::memory_order_relaxed) > 0) LOG("JSEV frame start t%lu", GetCurrentThreadId());
    g_tokenFi = -1;
}
void OnToken(uint32_t fi) {
    if (g_dbg.load(std::memory_order_relaxed) > 0) LOG("JSEV token %u t%lu", fi, GetCurrentThreadId());
    g_tokenFi = fi;
    g_lastTokenFi = fi;
}
void SetRenderSize(uint32_t w, uint32_t h) { g_w = w; g_h = h; }

bool ProjOffset(int eye, float* dxNdc, float* dyNdc) {
    *dxNdc = *dyNdc = 0;
    if (!On() || eye < 0) return false;
    const int k = g_k.load();
    const uint32_t w = g_w.load(), h = g_h.load();
    if (k == -100 || !w || !h) return false;
    long long fi = g_tokenFi.load();
    if (fi < 0) {  // the token for this frame comes later in the frame
        const long long last = g_lastTokenFi.load();
        if (last < 0) return false;
        fi = last + 1;
    }
    if (g_dbg.load(std::memory_order_relaxed) > 0) LOG("JSEV view eye %d -> serial %lld (%s) t%lu", eye, fi, g_tokenFi.load() >= 0 ? "token this frame" : "last + 1", GetCurrentThreadId());
    float gx, gy, wx, wy;
    Game((uint32_t)fi, k, &gx, &gy, g_period.load(), g_base.load());
    Wanted((uint32_t)fi, k, &wx, &wy, g_period.load(), g_base.load());
    const float dx = vr::g_config.jitterSyncSign[0] != 0 ? wx - gx : 0.f;  // pixels
    const float dy = vr::g_config.jitterSyncSign[1] != 0 ? wy - gy : 0.f;
    AcquireSRWLockExclusive(&g_lock);
    g_ring[(uint32_t)fi & (kPhases - 1)] = Rec{(uint32_t)fi, dx, dy, 0.f, 0.f, true};
    ReleaseSRWLockExclusive(&g_lock);
    *dxNdc = vr::g_config.jitterSyncSign[0] * 2.f * dx / (float)w;
    *dyNdc = vr::g_config.jitterSyncSign[1] * 2.f * dy / (float)h;
    AcquireSRWLockExclusive(&g_lock);
    g_ring[(uint32_t)fi & (kPhases - 1)].nx = *dxNdc;
    g_ring[(uint32_t)fi & (kPhases - 1)].ny = *dyNdc;
    ReleaseSRWLockExclusive(&g_lock);
    ++g_applied;
    return true;
}

bool AdjustJitter(uint32_t fi, float* j) {
    if (g_dbg.load(std::memory_order_relaxed) > 0) { --g_dbg; LOG("JSDBG %u %.5f %.5f t%lu", fi, j[0], j[1], GetCurrentThreadId()); }
    if (!vr::g_config.jitterSync) return false;
    // calibrate the game's index offset (every frame; cheap)
    // score every (period, offset) pair; the pair that matched most often over the run wins (small periods also match
    // while the index is small, so a single match is not enough)
    static long s_score[2][12][9] = {};
    static SRWLOCK s_cl = SRWLOCK_INIT;
    static int s_lockedP = -1, s_lockedK = 0, s_lockedB = 0, s_lockedMiss = 0;
    AcquireSRWLockExclusive(&s_cl);  // slSetConstants comes from several worker threads
    int bestP = -1, bestK = 0, bestB = 0;
    long best = 0;
    for (int b = 0; b < 2; ++b)
        for (int pi = 0; pi < 12; ++pi)
            for (int k = -4; k <= 4; ++k) {
                float gx, gy;
                Game(fi, k, &gx, &gy, kPeriods[pi], b);
                long& sc = s_score[b][pi][k + 4];
                if (fabsf(gx - j[0]) < 2e-3f && fabsf(gy - j[1]) < 2e-3f) ++sc;
                else sc = 0;  // one miss disqualifies (until it matches again)
                if (sc > best) { best = sc; bestP = pi; bestK = k; bestB = b; }
            }
    // sticky: once a pair has matched 256 frames in a row it stays until it misses 30 frames in a row
    if (s_lockedP >= 0) {
        if (s_score[s_lockedB][s_lockedP][s_lockedK + 4] > 0) s_lockedMiss = 0;
        else if (++s_lockedMiss >= 30) { LOG("JitterSync: calibration lost (period %u)", kPeriods[s_lockedP]); s_lockedP = -1; }
        if (s_lockedP >= 0) { bestP = s_lockedP; bestK = s_lockedK; bestB = s_lockedB; best = s_score[bestB][bestP][bestK + 4]; }
    }
    if (s_lockedP < 0 && best >= 256) {
        s_lockedP = bestP; s_lockedK = bestK; s_lockedB = bestB; s_lockedMiss = 0;
        LOG("JitterSync: calibration locked: game jitter index = ((serial %+d) mod %u) + %d", bestK, kPeriods[bestP], bestB);
    }
    ReleaseSRWLockExclusive(&s_cl);
    const int found = bestP >= 0 ? bestK : -100;
    const uint32_t per = bestP >= 0 ? kPeriods[bestP] : 0;
    if (found != -100) {
        if ((g_k.load() != found || g_period.load() != per) && s_lockedP < 0 && best >= 64)
            LOG("JitterSync: game jitter index = frame serial %+d, period %u (%ld frames in a row)", found, per, best);
        g_k = found;
        g_period = per;
        g_base = bestB;
        ++g_calibs;
    } else {
        ++g_calibFail;
    }
    if (!On()) return false;
    Rec r{};
    AcquireSRWLockShared(&g_lock);
    const uint32_t key = fi + (uint32_t)vr::g_config.jitterSyncLag;  // dev: which view frame belongs to this token
    r = g_ring[key & (kPhases - 1)];
    ReleaseSRWLockShared(&g_lock);
    if (!r.valid || r.fi != key) { ++g_misses; return false; }
    j[0] += r.dx;
    j[1] += r.dy;
    if ((++g_hits % 3600) == 1) LogStats();
    return true;
}

void DebugFrames(int n) { g_dbg = n; }

// The game builds clipToPrevClip from the projections it rendered with, so it now holds our offsets too:
// c2p_mod = T(-d_t) c2p T(d_{t-1}) (row vectors, T(d) adds d * w to clip x / y). DLSS must get the motion without them
// (the offsets are jitter, reported as such): c2p = T(d_t) c2p_mod T(-d_{t-1}); prevClipToClip likewise.
bool FixClipToPrev(uint32_t fi, float* c2p, float* p2c) {
    if (!On()) return false;
    Rec cur{}, prev{};
    AcquireSRWLockShared(&g_lock);
    cur = g_ring[fi & (kPhases - 1)];
    prev = g_ring[(fi - 1) & (kPhases - 1)];
    ReleaseSRWLockShared(&g_lock);
    const float ctx = (cur.valid && cur.fi == fi) ? cur.nx : 0.f, cty = (cur.valid && cur.fi == fi) ? cur.ny : 0.f;
    const float ptx = (prev.valid && prev.fi == fi - 1) ? prev.nx : 0.f, pty = (prev.valid && prev.fi == fi - 1) ? prev.ny : 0.f;
    if (ctx == 0 && cty == 0 && ptx == 0 && pty == 0) return false;
    auto fix = [](float* m, float ax, float ay, float bx, float by) {  // m <- T(a) m T(b)
        // left: T(a) m  -> row3 += ax * row0? no: T(a) has T[3][0] = ax, T[3][1] = ay: (T m)[3][j] = m[3][j] + ax m[0][j] + ay m[1][j]
        for (int j = 0; j < 4; ++j) m[12 + j] += ax * m[0 + j] + ay * m[4 + j];
        // right: m T(b) -> column 0 += b.x * column 3, column 1 += b.y * column 3
        for (int i = 0; i < 4; ++i) { m[i * 4 + 0] += bx * m[i * 4 + 3]; m[i * 4 + 1] += by * m[i * 4 + 3]; }
    };
    fix(c2p, ctx, cty, -ptx, -pty);
    if (p2c) fix(p2c, ptx, pty, -ctx, -cty);
    return true;
}
void LogStats() {
    LOG("JitterSync: %s, index offset %d period %u, render %ux%u, applied %ld, reported %ld, misses %ld, calibrations %ld / failed %ld",
        On() ? "on" : "off", g_k.load(), g_period.load(), g_w.load(), g_h.load(), g_applied.load(), g_hits.load(), g_misses.load(), g_calibs.load(),
        g_calibFail.load());
}
}  // namespace jittersync
