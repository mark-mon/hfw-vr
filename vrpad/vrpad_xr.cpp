// vrpad - OpenXR input: own action set, merged suggestions, per-frame read, haptics; loader hooks (mode B).
#include <windows.h>
#include <tlhelp32.h>
#define XR_NO_PROTOTYPES
#include <openxr/openxr.h>

#include "vrpad_xr.h"
#include "vrpad.h"
#include "vrpad_internal.h"

#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "MinHook.h"

namespace vrpad { namespace xr {
namespace {

enum { A_STICK, A_CLICK, A_PAD, A_PADCLICK, A_PADTOUCH, A_A, A_B, A_MENU, A_TRIGGER, A_GRIP, A_THUMBREST, A_HAPTIC, A_COUNT };
const struct { const char* n; XrActionType t; } kActions[A_COUNT] = {
    {"stick", XR_ACTION_TYPE_VECTOR2F_INPUT},  {"stick_click", XR_ACTION_TYPE_BOOLEAN_INPUT}, {"pad", XR_ACTION_TYPE_VECTOR2F_INPUT},
    {"pad_click", XR_ACTION_TYPE_FLOAT_INPUT}, {"pad_touch", XR_ACTION_TYPE_BOOLEAN_INPUT},  {"a", XR_ACTION_TYPE_BOOLEAN_INPUT},
    {"b", XR_ACTION_TYPE_BOOLEAN_INPUT},       {"menu", XR_ACTION_TYPE_BOOLEAN_INPUT},       {"trigger", XR_ACTION_TYPE_FLOAT_INPUT},
    {"grip", XR_ACTION_TYPE_FLOAT_INPUT},      {"thumbrest", XR_ACTION_TYPE_BOOLEAN_INPUT},  {"haptic", XR_ACTION_TYPE_VIBRATION_OUTPUT}};

// Per profile and hand: the component path for each action (nullptr = the controller has no such input).
struct ProfileBindings {
    const char* path;
    const char* in[2][A_COUNT];
};
#define IDX_HAND {"input/thumbstick", "input/thumbstick/click", "input/trackpad", "input/trackpad/force", "input/trackpad/touch", \
                  "input/a/click", "input/b/click", nullptr, "input/trigger/value", "input/squeeze/force", nullptr, "output/haptic"}
#define VIVE_HAND {nullptr, nullptr, "input/trackpad", "input/trackpad/click", "input/trackpad/touch", nullptr, nullptr, \
                   "input/menu/click", "input/trigger/value", "input/squeeze/click", nullptr, "output/haptic"}
#define WMR_HAND {"input/thumbstick", "input/thumbstick/click", "input/trackpad", "input/trackpad/click", "input/trackpad/touch", \
                  nullptr, nullptr, "input/menu/click", "input/trigger/value", "input/squeeze/click", nullptr, "output/haptic"}
#define SIMPLE_HAND {nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, "input/menu/click", "input/select/click", \
                     nullptr, nullptr, "output/haptic"}
const ProfileBindings kProfiles[] = {
    {"/interaction_profiles/valve/index_controller", {IDX_HAND, IDX_HAND}},
    {"/interaction_profiles/oculus/touch_controller",
     {{"input/thumbstick", "input/thumbstick/click", nullptr, nullptr, nullptr, "input/x/click", "input/y/click", "input/menu/click",
       "input/trigger/value", "input/squeeze/value", "input/thumbrest/touch", "output/haptic"},
      {"input/thumbstick", "input/thumbstick/click", nullptr, nullptr, nullptr, "input/a/click", "input/b/click", nullptr,
       "input/trigger/value", "input/squeeze/value", "input/thumbrest/touch", "output/haptic"}}},
    {"/interaction_profiles/htc/vive_controller", {VIVE_HAND, VIVE_HAND}},
    {"/interaction_profiles/microsoft/motion_controller", {WMR_HAND, WMR_HAND}},
    {"/interaction_profiles/khr/simple_controller", {SIMPLE_HAND, SIMPLE_HAND}},
};
constexpr int kProfileCount = (int)(sizeof(kProfiles) / sizeof(kProfiles[0]));

std::recursive_mutex g_mu;
XrInstance g_inst = XR_NULL_HANDLE;
PFN_xrGetInstanceProcAddr g_gipa = nullptr;
XrActionSet g_set = XR_NULL_HANDLE;
XrAction g_act[2][A_COUNT] = {};
XrPath g_profilePath[kProfileCount] = {}, g_hand[2] = {};
bool g_failed = false;

PFN_xrStringToPath p_StringToPath;
PFN_xrPathToString p_PathToString;
PFN_xrCreateActionSet p_CreateActionSet;
PFN_xrCreateAction p_CreateAction;
PFN_xrDestroyActionSet p_DestroyActionSet;
PFN_xrGetActionStateBoolean p_GetBool;
PFN_xrGetActionStateFloat p_GetFloat;
PFN_xrGetActionStateVector2f p_GetVec2;
PFN_xrApplyHapticFeedback p_Haptic;
PFN_xrGetCurrentInteractionProfile p_GetProfile;

template <class F>
bool Get(const char* name, F& out) {
    PFN_xrVoidFunction f = nullptr;
    if (!g_gipa || XR_FAILED(g_gipa(g_inst, name, &f)) || !f) return false;
    out = reinterpret_cast<F>(f);
    return true;
}
XrPath Path(const char* s) {
    XrPath p = XR_NULL_PATH;
    if (p_StringToPath) p_StringToPath(g_inst, s, &p);
    return p;
}
int ProfileIndex(XrPath p) {
    for (int i = 0; i < kProfileCount; ++i)
        if (g_profilePath[i] == p && p) return i;
    return -1;
}
void ResetInstance() {
    g_inst = XR_NULL_HANDLE;
    g_set = XR_NULL_HANDLE;
    memset(g_act, 0, sizeof(g_act));
    memset(g_profilePath, 0, sizeof(g_profilePath));
    g_hand[0] = g_hand[1] = XR_NULL_PATH;
    g_failed = false;
    internal::Invalidate();
}

}  // namespace

bool CreateActions(XrInstance inst, PFN_xrGetInstanceProcAddr gipa) {
    std::lock_guard<std::recursive_mutex> l(g_mu);
    if (g_set && inst == g_inst) return true;
    if (!Enabled() || !inst || !gipa) return false;
    g_inst = inst;
    g_gipa = gipa;
    if (!(Get("xrStringToPath", p_StringToPath) && Get("xrPathToString", p_PathToString) && Get("xrCreateActionSet", p_CreateActionSet) &&
          Get("xrCreateAction", p_CreateAction) && Get("xrGetActionStateBoolean", p_GetBool) && Get("xrGetActionStateFloat", p_GetFloat) &&
          Get("xrGetActionStateVector2f", p_GetVec2) && Get("xrApplyHapticFeedback", p_Haptic) &&
          Get("xrGetCurrentInteractionProfile", p_GetProfile))) {
        Log("vrpad: OpenXR functions missing; controller remap off");
        g_failed = true;
        return false;
    }
    Get("xrDestroyActionSet", p_DestroyActionSet);
    for (int i = 0; i < kProfileCount; ++i) g_profilePath[i] = Path(kProfiles[i].path);
    g_hand[0] = Path("/user/hand/left");
    g_hand[1] = Path("/user/hand/right");
    XrActionSetCreateInfo si{XR_TYPE_ACTION_SET_CREATE_INFO};
    strcpy_s(si.actionSetName, "vrpad");
    strcpy_s(si.localizedActionSetName, "vrpad gamepad mapping");
    XrResult r = p_CreateActionSet(inst, &si, &g_set);
    if (XR_FAILED(r)) { Log("vrpad: xrCreateActionSet failed (%d)", (int)r); g_set = XR_NULL_HANDLE; g_failed = true; return false; }
    for (int h = 0; h < 2; ++h)
        for (int a = 0; a < A_COUNT; ++a) {
            XrActionCreateInfo ai{XR_TYPE_ACTION_CREATE_INFO};
            snprintf(ai.actionName, sizeof(ai.actionName), "vrpad_%s_%s", h ? "r" : "l", kActions[a].n);
            snprintf(ai.localizedActionName, sizeof(ai.localizedActionName), "vrpad %s %s", h ? "right" : "left", kActions[a].n);
            ai.actionType = kActions[a].t;
            r = p_CreateAction(g_set, &ai, &g_act[h][a]);
            if (XR_FAILED(r)) {
                Log("vrpad: xrCreateAction %s failed (%d)", ai.actionName, (int)r);
                if (p_DestroyActionSet) p_DestroyActionSet(g_set);
                g_set = XR_NULL_HANDLE;
                g_failed = true;
                return false;
            }
        }
    Log("vrpad: OpenXR action set created (%d actions, %d controller profiles)", 2 * A_COUNT, kProfileCount);
    return true;
}

int SupportedProfiles(XrPath* out, int max) {
    std::lock_guard<std::recursive_mutex> l(g_mu);
    int n = 0;
    for (int i = 0; i < kProfileCount && n < max; ++i)
        if (g_profilePath[i]) out[n++] = g_profilePath[i];
    return n;
}

XrResult SuggestMerged(PFN_xrSuggestInteractionProfileBindings next, XrInstance inst, const XrInteractionProfileSuggestedBinding* host,
                       XrPath profile) {
    std::lock_guard<std::recursive_mutex> l(g_mu);
    if (host) profile = host->interactionProfile;
    std::vector<XrActionSuggestedBinding> v;
    if (host) v.assign(host->suggestedBindings, host->suggestedBindings + host->countSuggestedBindings);
    const int pi = g_set ? ProfileIndex(profile) : -1;
    const size_t hostCount = v.size();
    if (pi >= 0)
        for (int h = 0; h < 2; ++h)
            for (int a = 0; a < A_COUNT; ++a)
                if (const char* c = kProfiles[pi].in[h][a]) {
                    char p[128];
                    snprintf(p, sizeof(p), "/user/hand/%s/%s", h ? "right" : "left", c);
                    v.push_back({g_act[h][a], Path(p)});
                }
    if (v.empty()) return XR_SUCCESS;
    XrInteractionProfileSuggestedBinding sb{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
    sb.next = host ? host->next : nullptr;
    sb.interactionProfile = profile;
    sb.countSuggestedBindings = (uint32_t)v.size();
    sb.suggestedBindings = v.data();
    XrResult r = next(inst, &sb);
    if (XR_FAILED(r) && host && v.size() > hostCount) {
        Log("vrpad: merged suggestion for %s failed (%d); suggesting the host's bindings alone", pi >= 0 ? kProfiles[pi].path : "?", (int)r);
        r = next(inst, host);
    } else if (pi >= 0) {
        Log("vrpad: bindings for %s: %zu of the host + %zu vrpad", kProfiles[pi].path, hostCount, v.size() - hostCount);
    }
    return r;
}

XrActionSet ActionSet() {
    std::lock_guard<std::recursive_mutex> l(g_mu);
    return g_failed ? XR_NULL_HANDLE : g_set;
}

void AfterSync(XrSession s) {
    if (!g_set || g_failed) return;
    PhysIn in;
    int active = 0;
    for (int h = 0; h < 2; ++h) {
        HandIn& x = in.h[h];
        XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
        auto vec = [&](int a, float& ox, float& oy) {
            gi.action = g_act[h][a];
            XrActionStateVector2f v{XR_TYPE_ACTION_STATE_VECTOR2F};
            if (XR_SUCCEEDED(p_GetVec2(s, &gi, &v)) && v.isActive) { ox = v.currentState.x; oy = v.currentState.y; ++active; }
        };
        auto b = [&](int a, bool& o) {
            gi.action = g_act[h][a];
            XrActionStateBoolean v{XR_TYPE_ACTION_STATE_BOOLEAN};
            if (XR_SUCCEEDED(p_GetBool(s, &gi, &v)) && v.isActive) { o = v.currentState != XR_FALSE; ++active; }
        };
        auto f = [&](int a, float& o) {
            gi.action = g_act[h][a];
            XrActionStateFloat v{XR_TYPE_ACTION_STATE_FLOAT};
            if (XR_SUCCEEDED(p_GetFloat(s, &gi, &v)) && v.isActive) { o = v.currentState; ++active; }
        };
        vec(A_STICK, x.sx, x.sy);
        b(A_CLICK, x.sclick);
        vec(A_PAD, x.px, x.py);
        f(A_PADCLICK, x.padClick);
        b(A_PADTOUCH, x.padTouch);
        b(A_A, x.a);
        b(A_B, x.b);
        b(A_MENU, x.menu);
        f(A_TRIGGER, x.trigger);
        f(A_GRIP, x.grip);
        b(A_THUMBREST, x.thumbrest);
    }
    // Controller profile (every 2 s): right hand first, else left.
    static Profile prof = Profile::Unknown;
    static ULONGLONG lastCheck = 0;
    const ULONGLONG now = GetTickCount64();
    if (now - lastCheck >= 2000) {
        lastCheck = now;
        Profile found = Profile::Unknown;
        for (int h = 1; h >= 0 && found == Profile::Unknown; --h) {
            XrInteractionProfileState ps{XR_TYPE_INTERACTION_PROFILE_STATE};
            if (XR_FAILED(p_GetProfile(s, g_hand[h], &ps)) || !ps.interactionProfile) continue;
            char buf[XR_MAX_PATH_LENGTH] = "";
            uint32_t n = 0;
            p_PathToString(g_inst, ps.interactionProfile, sizeof(buf), &n, buf);
            found = ProfileFromPath(buf);
            static std::string lastName;
            if (lastName != buf) { lastName = buf; Log("vrpad: %s hand interaction profile: %s", h ? "right" : "left", buf); }
        }
        prof = found;
    }
    if (!active && internal::Simulate()) {
        internal::SimulatedInput(in);
        active = 1;
    }
    if (!active) { internal::Invalidate(); return; }
    Events ev;
    Settings st;
    internal::Publish(in, prof, ev, st);
    for (int h = 0; h < 2; ++h) {
        // press: haptic_strength / haptic_ms; release: a lighter, shorter tick (MEA: 0.35 / 20 ms press, 0.2 / 12 ms release)
        const bool press = ev.gripOn[h] || ev.padOn[h], release = ev.gripOff[h] || ev.padOff[h];
        if (press || release) {
            XrHapticActionInfo hi{XR_TYPE_HAPTIC_ACTION_INFO};
            hi.action = g_act[h][A_HAPTIC];
            XrHapticVibration vib{XR_TYPE_HAPTIC_VIBRATION};
            const float ms = press ? (float)st.hapticMs : (st.hapticMs * 0.6f < 1.f ? 1.f : st.hapticMs * 0.6f);
            vib.duration = (XrDuration)(ms * 1000000.0f);
            vib.frequency = XR_FREQUENCY_UNSPECIFIED;
            vib.amplitude = press ? st.hapticStrength : st.hapticStrength * 0.57f;
            p_Haptic(s, &hi, (const XrHapticBaseHeader*)&vib);
        }
    }
}

void OnSessionEnd() { internal::Invalidate(); }

// ================================================================================== mode B: loader hooks
namespace {

PFN_xrGetInstanceProcAddr o_gipa = nullptr;     // loader export xrGetInstanceProcAddr (trampoline)
PFN_xrGetInstanceProcAddr o_rtGipa = nullptr;   // the runtime's xrGetInstanceProcAddr (from its negotiation)
PFN_xrGetInstanceProcAddr g_instGipa = nullptr; // what to use for vrpad's own calls on the host's instance
void* g_exportAddr[8] = {};
// A host call can pass two of our wrappers (loader export, then the runtime under it): only the outer one acts.
thread_local int t_depth = 0;
struct Outer {
    bool outer;
    Outer() : outer(t_depth++ == 0) {}
    ~Outer() { --t_depth; }
};
XrSession g_session = XR_NULL_HANDLE;
bool g_attached = false, g_suggestDone = false, g_disabled = false;
thread_local bool t_ours = false;
std::map<XrPath, std::vector<XrActionSuggestedBinding>> g_hostSuggest;  // their last successful suggestion per profile
PFN_xrSuggestInteractionProfileBindings g_suggestNext = nullptr;

PFN_xrCreateInstance n_CreateInstance[3];
PFN_xrSuggestInteractionProfileBindings n_Suggest[3];
PFN_xrAttachSessionActionSets n_Attach[3];
PFN_xrSyncActions n_Sync[3];
PFN_xrDestroySession n_DestroySession[3];
PFN_xrDestroyInstance n_DestroyInstance[3];

XrResult CreateInstanceImpl(PFN_xrCreateInstance next, PFN_xrGetInstanceProcAddr gipa, const char* via, const XrInstanceCreateInfo* ci,
                            XrInstance* inst) {
    Outer o;
    if (!o.outer) return next(ci, inst);
    const XrResult r = next(ci, inst);
    if (XR_SUCCEEDED(r) && inst) {
        std::lock_guard<std::recursive_mutex> l(g_mu);
        ResetInstance();
        g_session = XR_NULL_HANDLE;
        g_attached = g_suggestDone = g_disabled = false;
        g_hostSuggest.clear();
        g_inst = *inst;
        g_instGipa = gipa;
        Log("vrpad: OpenXR instance created by the host (%s), seen at the %s", ci && ci->applicationInfo.applicationName[0] ? ci->applicationInfo.applicationName : "?", via);
    }
    return r;
}

XrResult SuggestImpl(PFN_xrSuggestInteractionProfileBindings next, PFN_xrGetInstanceProcAddr gipa, XrInstance inst,
                     const XrInteractionProfileSuggestedBinding* sb) {
    Outer o;
    if (!o.outer) return next(inst, sb);
    const XrResult r = next(inst, sb);
    if (XR_SUCCEEDED(r) && sb && !t_ours) {
        std::lock_guard<std::recursive_mutex> l(g_mu);
        if (!g_inst) { g_inst = inst; g_instGipa = gipa; }
        g_suggestNext = next;
        g_hostSuggest[sb->interactionProfile].assign(sb->suggestedBindings, sb->suggestedBindings + sb->countSuggestedBindings);
    }
    return r;
}

XrResult AttachImpl(PFN_xrAttachSessionActionSets next, XrSession s, const XrSessionActionSetsAttachInfo* ai) {
    Outer o;
    if (!o.outer) return next(s, ai);
    std::unique_lock<std::recursive_mutex> l(g_mu);
    if (g_disabled || !ai || !Enabled() || !CreateActions(g_inst, g_instGipa ? g_instGipa : (o_gipa ? o_gipa : o_rtGipa))) {
        if (!g_disabled && ai && Enabled()) Log("vrpad: attach seen but no host instance known; remap off for this session");
        l.unlock();
        return next(s, ai);
    }
    if (!g_suggestDone) {
        g_suggestDone = true;
        PFN_xrSuggestInteractionProfileBindings sug = g_suggestNext;
        if (!sug) Get("xrSuggestInteractionProfileBindings", sug);
        int merged = 0;
        for (auto& [prof, binds] : g_hostSuggest) {
            if (ProfileIndex(prof) < 0) continue;  // only profiles the host suggested AND vrpad knows
            XrInteractionProfileSuggestedBinding hs{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
            hs.interactionProfile = prof;
            hs.countSuggestedBindings = (uint32_t)binds.size();
            hs.suggestedBindings = binds.data();
            t_ours = true;
            const XrResult rs = sug ? SuggestMerged(sug, g_inst, &hs) : XR_ERROR_FUNCTION_UNSUPPORTED;
            t_ours = false;
            if (XR_SUCCEEDED(rs)) ++merged;
        }
        if (!merged) {
            Log("vrpad: the host suggested no controller profile vrpad knows; remap off");
            g_disabled = true;
            l.unlock();
            return next(s, ai);
        }
    }
    std::vector<XrActionSet> sets(ai->actionSets, ai->actionSets + ai->countActionSets);
    sets.push_back(g_set);
    XrSessionActionSetsAttachInfo a2 = *ai;
    a2.countActionSets = (uint32_t)sets.size();
    a2.actionSets = sets.data();
    l.unlock();
    const XrResult r = next(s, &a2);
    l.lock();
    if (XR_SUCCEEDED(r)) {
        g_session = s;
        g_attached = true;
        Log("vrpad: attached with the host's %u action set(s)", ai->countActionSets);
        return r;
    }
    Log("vrpad: attach with vrpad's action set failed (%d); attaching the host's sets alone", (int)r);
    g_disabled = true;
    l.unlock();
    return next(s, ai);
}

XrResult SyncImpl(PFN_xrSyncActions next, XrSession s, const XrActionsSyncInfo* si) {
    Outer o;
    if (!o.outer) return next(s, si);
    bool ours;
    {
        std::lock_guard<std::recursive_mutex> l(g_mu);
        ours = g_attached && s == g_session && si && !g_disabled;
    }
    if (!ours) return next(s, si);
    std::vector<XrActiveActionSet> sets(si->activeActionSets, si->activeActionSets + si->countActiveActionSets);
    sets.push_back({g_set, XR_NULL_PATH});
    XrActionsSyncInfo s2 = *si;
    s2.countActiveActionSets = (uint32_t)sets.size();
    s2.activeActionSets = sets.data();
    const XrResult r = next(s, &s2);
    if (XR_FAILED(r)) {
        Log("vrpad: xrSyncActions with vrpad's action set failed (%d); remap off, the host's controls back", (int)r);
        {
            std::lock_guard<std::recursive_mutex> l(g_mu);
            g_disabled = true;
        }
        internal::Invalidate();
        return next(s, si);
    }
    if (r == XR_SUCCESS) AfterSync(s);
    else internal::Invalidate();  // XR_SESSION_NOT_FOCUSED etc.
    return r;
}

XrResult DestroySessionImpl(PFN_xrDestroySession next, XrSession s) {
    Outer o;
    if (!o.outer) return next(s);
    {
        std::lock_guard<std::recursive_mutex> l(g_mu);
        if (s == g_session) { g_session = XR_NULL_HANDLE; g_attached = false; internal::Invalidate(); }
    }
    return next(s);
}
XrResult DestroyInstanceImpl(PFN_xrDestroyInstance next, XrInstance i) {
    Outer o;
    if (!o.outer) return next(i);
    {
        std::lock_guard<std::recursive_mutex> l(g_mu);
        if (i == g_inst) { ResetInstance(); g_session = XR_NULL_HANDLE; g_attached = g_suggestDone = false; g_hostSuggest.clear(); }
    }
    return next(i);
}

#define WR(k, gp, via)                                                                                                         \
    XrResult XRAPI_CALL W##k##_CreateInstance(const XrInstanceCreateInfo* c, XrInstance* i) { return CreateInstanceImpl(n_CreateInstance[k], gp, via, c, i); } \
    XrResult XRAPI_CALL W##k##_Suggest(XrInstance i, const XrInteractionProfileSuggestedBinding* b) { return SuggestImpl(n_Suggest[k], gp, i, b); }        \
    XrResult XRAPI_CALL W##k##_Attach(XrSession s, const XrSessionActionSetsAttachInfo* a) { return AttachImpl(n_Attach[k], s, a); }                     \
    XrResult XRAPI_CALL W##k##_Sync(XrSession s, const XrActionsSyncInfo* a) { return SyncImpl(n_Sync[k], s, a); }                                       \
    XrResult XRAPI_CALL W##k##_DestroySession(XrSession s) { return DestroySessionImpl(n_DestroySession[k], s); }                                        \
    XrResult XRAPI_CALL W##k##_DestroyInstance(XrInstance i) { return DestroyInstanceImpl(n_DestroyInstance[k], i); }
WR(0, o_gipa, "loader")
WR(1, o_gipa, "loader")
WR(2, o_rtGipa, "runtime")
#undef WR

struct XrHook { const char* name; void* w0; void* w1; void** n0; void** n1; void* w2; void** n2; };
const XrHook kXrHooks[] = {
    {"xrCreateInstance", (void*)W0_CreateInstance, (void*)W1_CreateInstance, (void**)&n_CreateInstance[0], (void**)&n_CreateInstance[1], (void*)W2_CreateInstance, (void**)&n_CreateInstance[2]},
    {"xrSuggestInteractionProfileBindings", (void*)W0_Suggest, (void*)W1_Suggest, (void**)&n_Suggest[0], (void**)&n_Suggest[1], (void*)W2_Suggest, (void**)&n_Suggest[2]},
    {"xrAttachSessionActionSets", (void*)W0_Attach, (void*)W1_Attach, (void**)&n_Attach[0], (void**)&n_Attach[1], (void*)W2_Attach, (void**)&n_Attach[2]},
    {"xrSyncActions", (void*)W0_Sync, (void*)W1_Sync, (void**)&n_Sync[0], (void**)&n_Sync[1], (void*)W2_Sync, (void**)&n_Sync[2]},
    {"xrDestroySession", (void*)W0_DestroySession, (void*)W1_DestroySession, (void**)&n_DestroySession[0], (void**)&n_DestroySession[1], (void*)W2_DestroySession, (void**)&n_DestroySession[2]},
    {"xrDestroyInstance", (void*)W0_DestroyInstance, (void*)W1_DestroyInstance, (void**)&n_DestroyInstance[0], (void**)&n_DestroyInstance[1], (void*)W2_DestroyInstance, (void**)&n_DestroyInstance[2]},
};

XrResult XRAPI_CALL Hk_Gipa(XrInstance inst, const char* name, PFN_xrVoidFunction* fn) {
    const XrResult r = o_gipa(inst, name, fn);
    if (XR_FAILED(r) || !name || !fn || !*fn) return r;
    if (!strcmp(name, "xrGetInstanceProcAddr")) { *fn = (PFN_xrVoidFunction)Hk_Gipa; return r; }
    for (size_t i = 0; i < sizeof(kXrHooks) / sizeof(kXrHooks[0]); ++i) {
        const XrHook& h = kXrHooks[i];
        if (strcmp(name, h.name) != 0) continue;
        if ((void*)*fn == g_exportAddr[i] || (void*)*fn == h.w0 || (void*)*fn == h.w1) break;  // the hooked export itself
        *h.n1 = (void*)*fn;
        *fn = (PFN_xrVoidFunction)h.w1;
        Log("vrpad: xrGetInstanceProcAddr(%s): wrapped", name);
        break;
    }
    return r;
}

XrResult XRAPI_CALL Hk_RtGipa(XrInstance inst, const char* name, PFN_xrVoidFunction* fn) {
    const XrResult r = o_rtGipa(inst, name, fn);
    if (XR_FAILED(r) || !name || !fn || !*fn) return r;
    if (!strcmp(name, "xrGetInstanceProcAddr")) { *fn = (PFN_xrVoidFunction)Hk_RtGipa; return r; }
    for (const XrHook& h : kXrHooks) {
        if (strcmp(name, h.name) != 0) continue;
        if ((void*)*fn == h.w2) break;
        *h.n2 = (void*)*fn;
        *fn = (PFN_xrVoidFunction)h.w2;
        break;
    }
    return r;
}

// Loader <-> runtime negotiation (openxr_loader_negotiation.h; stable ABI).
struct NegLoaderInfo { int structType; uint32_t structVersion; size_t structSize; uint32_t minIf, maxIf; XrVersion minApi, maxApi; };
struct NegRuntimeRequest { int structType; uint32_t structVersion; size_t structSize; uint32_t runtimeIf; XrVersion runtimeApi; PFN_xrGetInstanceProcAddr gipa; };
using PFN_Negotiate = XrResult(XRAPI_CALL*)(const NegLoaderInfo*, NegRuntimeRequest*);
PFN_Negotiate o_negotiate = nullptr;
XrResult XRAPI_CALL Hk_Negotiate(const NegLoaderInfo* li, NegRuntimeRequest* rq) {
    const XrResult r = o_negotiate(li, rq);
    if (XR_SUCCEEDED(r) && rq && rq->gipa && (void*)rq->gipa != (void*)Hk_RtGipa) {
        o_rtGipa = rq->gipa;
        rq->gipa = Hk_RtGipa;
        Log("vrpad: OpenXR runtime negotiated: its functions are wrapped (works for any loader)");
    }
    return r;
}

bool g_hookLoaders = true, g_loaderHooked = false, g_runtimeHooked = false;
void* g_dllCookie = nullptr;

bool HookRuntime(HMODULE m, const wchar_t* path) {
    void* f = (void*)GetProcAddress(m, "xrNegotiateLoaderRuntimeInterface");
    if (!f || g_runtimeHooked) return false;
    if (MH_CreateHook(f, (void*)Hk_Negotiate, (void**)&o_negotiate) == MH_OK && MH_EnableHook(f) == MH_OK) {
        g_runtimeHooked = true;
        Log("vrpad: OpenXR runtime %ls: negotiation hooked", path);
        return true;
    }
    Log("vrpad: OpenXR runtime %ls: hook failed", path);
    return false;
}

void OnModule(HMODULE m, const wchar_t* path, const wchar_t* base) {
    std::wstring b = base ? base : L"";
    for (auto& c : b) c = (wchar_t)towlower(c);
    if (b.find(L"openxr_loader") != std::wstring::npos) {
        Log("vrpad: OpenXR loader loaded: %ls", path);
        if (g_hookLoaders && !g_loaderHooked) HookLoader(m);
        else if (g_loaderHooked) Log("vrpad: (a second OpenXR loader: only the runtime hook covers it)");
        return;
    }
    if (GetProcAddress(m, "xrNegotiateLoaderRuntimeInterface")) HookRuntime(m, path);
}

struct UStr { USHORT Length, MaximumLength; PWSTR Buffer; };
struct DllNotifyLoaded { ULONG Flags; const UStr* FullDllName; const UStr* BaseDllName; PVOID DllBase; ULONG SizeOfImage; };
VOID CALLBACK DllNotify(ULONG reason, const DllNotifyLoaded* d, PVOID) {
    if (reason != 1 || !d || !d->BaseDllName) return;  // 1 = loaded
    std::wstring full(d->FullDllName->Buffer, d->FullDllName->Length / 2), base(d->BaseDllName->Buffer, d->BaseDllName->Length / 2);
    OnModule((HMODULE)d->DllBase, full.c_str(), base.c_str());
}

}  // namespace

bool WatchModules(bool hookLoaders) {
    if (!Enabled()) return false;
    g_hookLoaders = hookLoaders;
    // Modules already loaded
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
    if (snap != INVALID_HANDLE_VALUE) {
        MODULEENTRY32W me{sizeof(me)};
        for (BOOL ok = Module32FirstW(snap, &me); ok; ok = Module32NextW(snap, &me)) OnModule(me.hModule, me.szExePath, me.szModule);
        CloseHandle(snap);
    }
    using PFN_Reg = LONG(NTAPI*)(ULONG, PVOID, PVOID, PVOID*);
    auto reg = (PFN_Reg)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "LdrRegisterDllNotification");
    if (!reg || reg(0, (PVOID)DllNotify, nullptr, &g_dllCookie) != 0) {
        Log("vrpad: cannot watch module loads");
        return false;
    }
    Log("vrpad: watching for the OpenXR loader / runtime (loader hooks %s)", hookLoaders ? "on" : "off: runtime only");
    return true;
}

bool HookLoader(HMODULE xr) {
    if (!xr || !Enabled()) return false;
    auto gipa = (void*)GetProcAddress(xr, "xrGetInstanceProcAddr");
    if (!gipa) { Log("vrpad: openxr_loader has no xrGetInstanceProcAddr"); return false; }
    if (MH_CreateHook(gipa, (void*)Hk_Gipa, (void**)&o_gipa) != MH_OK || MH_EnableHook(gipa) != MH_OK) {
        Log("vrpad: hooking xrGetInstanceProcAddr failed");
        return false;
    }
    g_gipa = o_gipa;
    int n = 1;
    for (size_t i = 0; i < sizeof(kXrHooks) / sizeof(kXrHooks[0]); ++i) {
        const XrHook& h = kXrHooks[i];
        void* f = (void*)GetProcAddress(xr, h.name);
        g_exportAddr[i] = f;
        if (f && MH_CreateHook(f, h.w0, h.n0) == MH_OK && MH_EnableHook(f) == MH_OK) ++n;
        else Log("vrpad: loader export %s not hooked", h.name);
    }
    g_loaderHooked = true;
    Log("vrpad: openxr_loader hooked (%d functions)", n);
    return true;
}

} }  // namespace vrpad::xr
