// Step 1: show the game's flat output on a head-locked-at-recenter virtual
// screen (OpenXR quad layer) in a SteamVR headset.
//
// Everything runs on the game's render thread inside the Present hook:
//   xrWaitFrame -> xrBeginFrame -> copy backbuffer -> blit into XR image
//   -> xrEndFrame(quad layer) -> native Present.
// Our GPU work is submitted to the game's own direct queue, which is also the
// queue bound to the OpenXR session.

#include "hang_watch.h"
#include "xr_screen.h"
#include "vrkit_record.h"
#include "vrkit_menu_core.h"
#include "vrkit_options.h"
#include "aim.h"

#include <windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>

#define XR_USE_PLATFORM_WIN32
#define XR_USE_GRAPHICS_API_D3D12
#define XR_NO_PROTOTYPES
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#include <cmath>
#include <cstring>
#include <mutex>
#include <string>
#include <algorithm>
#include <map>
#include <vector>

#include "config.h"
#include "hfw_aim.h"
#include "log.h"
#include "vr_shared.h"
#include "stereo_render.h"
#include "camhook.h"
#include "vrkit_input.h"
#include "warp.h"
#include "cinematic.h"
#include "menu_options.h"
#include "hud_layer.h"
#include "vrkit_menu_d3d12.h"
#include "vrkit_menu_placement.h"
#include "vrpad.h"
#include "vrpad_xr.h"
#include "vrpad_vrkit.h"

namespace xr {
namespace {

// ---------------------------------------------------------------------------
// OpenXR function table
// ---------------------------------------------------------------------------
#define XR_INSTANCE_FUNCS(X)              \
    X(xrDestroyInstance)                  \
    X(xrGetInstanceProperties)            \
    X(xrResultToString)                   \
    X(xrGetSystem)                        \
    X(xrGetSystemProperties)              \
    X(xrCreateSession)                    \
    X(xrDestroySession)                   \
    X(xrPollEvent)                        \
    X(xrBeginSession)                     \
    X(xrEndSession)                       \
    X(xrWaitFrame)                        \
    X(xrBeginFrame)                       \
    X(xrEndFrame)                         \
    X(xrCreateReferenceSpace)             \
    X(xrDestroySpace)                     \
    X(xrLocateSpace)                      \
    X(xrLocateViews)                      \
    X(xrEnumerateSwapchainFormats)        \
    X(xrCreateSwapchain)                  \
    X(xrDestroySwapchain)                 \
    X(xrEnumerateSwapchainImages)         \
    X(xrAcquireSwapchainImage)            \
    X(xrWaitSwapchainImage)               \
    X(xrReleaseSwapchainImage)            \
    X(xrEnumerateViewConfigurationViews)  \
    X(xrStringToPath)                     \
    X(xrCreateActionSet)                  \
    X(xrDestroyActionSet)                 \
    X(xrCreateAction)                     \
    X(xrSuggestInteractionProfileBindings) \
    X(xrAttachSessionActionSets)          \
    X(xrCreateActionSpace)                \
    X(xrSyncActions)                      \
    X(xrGetActionStatePose)               \
    X(xrGetD3D12GraphicsRequirementsKHR)

PFN_xrGetInstanceProcAddr xrGetInstanceProcAddr = nullptr;
PFN_xrEnumerateInstanceExtensionProperties xrEnumerateInstanceExtensionProperties = nullptr;
PFN_xrCreateInstance xrCreateInstance = nullptr;
#define XR_DECLARE(name) PFN_##name name = nullptr;
XR_INSTANCE_FUNCS(XR_DECLARE)
#undef XR_DECLARE

// ---------------------------------------------------------------------------
// State
// ---------------------------------------------------------------------------
std::recursive_mutex g_mutex;
bool g_disabled = false;
ULONGLONG g_nextRetry = 0;

// Game objects
IDXGISwapChain* g_gameSwap = nullptr;  // weak; compared by pointer only
ID3D12CommandQueue* g_queue = nullptr;  // owned
ID3D12Device* g_device = nullptr;       // owned

// OpenXR
HMODULE g_loader = nullptr;
XrInstance g_instance = XR_NULL_HANDLE;
XrSystemId g_system = XR_NULL_SYSTEM_ID;
volatile long g_xrSwapCreates = 0;  // stereo / mono swapchain (re)creations, for the Perf log
uint32_t g_recW = 0, g_recH = 0;  // runtime's recommended per-eye image size
float g_eyeTanHeadset[2][4] = {};  // per eye: tan up, down, left, right (latest xrLocateViews)
volatile bool g_haveEyeTan = false;
XrSession g_session = XR_NULL_HANDLE;
XrSessionState g_state = XR_SESSION_STATE_UNKNOWN;
bool g_running = false;
XrSpace g_localSpace = XR_NULL_HANDLE;
XrSpace g_viewSpace = XR_NULL_HANDLE;
// Eye tracking (XR_EXT_eye_gaze_interaction) for foveated rendering
bool g_hasGazeExt = false;
XrActionSet g_gazeSet = XR_NULL_HANDLE;
XrAction g_gazeAction = XR_NULL_HANDLE;
XrSpace g_gazeSpace = XR_NULL_HANDLE;
uint32_t g_maxW = 4096, g_maxH = 4096;

XrSwapchain g_xrSwap = XR_NULL_HANDLE;
std::vector<XrSwapchainImageD3D12KHR> g_xrImages;
DXGI_FORMAT g_xrFormat = DXGI_FORMAT_UNKNOWN;
uint32_t g_xrW = 0, g_xrH = 0;
uint32_t g_xrLayers = 1;  // 2 = native stereo (array slice per eye)

// Virtual screen placement
XrPosef g_screenPose = {{0, 0, 0, 1}, {0, 0, -2.5f}};
bool g_needRecenter = true;
bool g_keyWasDown = false;
// VRMode 1: head pose at recenter time (yaw only + position), the origin of the game camera's head offset.
float g_recYawQ[4] = {0, 0, 0, 1};
float g_recPos[3] = {0, 0, 0};

// D3D12 blit resources
constexpr int kFrames = 3;
ID3D12RootSignature* g_rootSig = nullptr;
ID3DBlob* g_vs = nullptr;
ID3DBlob* g_ps = nullptr;
ID3D12PipelineState* g_pso = nullptr;
DXGI_FORMAT g_psoFormat = DXGI_FORMAT_UNKNOWN;
ID3D12DescriptorHeap* g_srvHeap = nullptr;
ID3D12DescriptorHeap* g_rtvHeap = nullptr;
UINT g_rtvInc = 0;
ID3D12CommandAllocator* g_alloc[kFrames] = {};
UINT64 g_allocFence[kFrames] = {};
int g_frameIdx = 0;
ID3D12GraphicsCommandList* g_list = nullptr;
ID3D12Fence* g_fence = nullptr;
UINT64 g_fenceValue = 0;
HANDLE g_fenceEvent = nullptr;

ID3D12Resource* g_inter = nullptr;  // copy of the game's backbuffer
// Frame warp: each eye's last image (a copy of g_inter when that eye was drawn), SRVs in g_srvHeap slots 1 and 2
ID3D12Resource* g_held[2] = {};
bool g_heldValid[2] = {};
ID3D12Resource* g_rebuiltSrv = nullptr;  // frame warp: the image in SRV slot 3
UINT g_srvInc = 0;
DXGI_FORMAT g_interFmt = DXGI_FORMAT_UNKNOWN;
UINT64 g_interW = 0;
UINT g_interH = 0;

uint64_t g_frameCount = 0;

template <typename T>
void SafeRelease(T*& p) {
    if (p) {
        p->Release();
        p = nullptr;
    }
}

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------
const char* ResultStr(XrResult r) {
    static thread_local char buf[XR_MAX_RESULT_STRING_SIZE];
    if (xrResultToString && g_instance && XR_SUCCEEDED(xrResultToString(g_instance, r, buf))) return buf;
    snprintf(buf, sizeof(buf), "XrResult(%d)", (int)r);
    return buf;
}

bool Check(XrResult r, const char* what) {
    if (XR_FAILED(r)) {
        LOG("OpenXR: %s failed: %s", what, ResultStr(r));
        return false;
    }
    return true;
}

const char* StateName(XrSessionState s) {
    switch (s) {
        case XR_SESSION_STATE_IDLE: return "IDLE";
        case XR_SESSION_STATE_READY: return "READY";
        case XR_SESSION_STATE_SYNCHRONIZED: return "SYNCHRONIZED";
        case XR_SESSION_STATE_VISIBLE: return "VISIBLE";
        case XR_SESSION_STATE_FOCUSED: return "FOCUSED";
        case XR_SESSION_STATE_STOPPING: return "STOPPING";
        case XR_SESSION_STATE_LOSS_PENDING: return "LOSS_PENDING";
        case XR_SESSION_STATE_EXITING: return "EXITING";
        default: return "UNKNOWN";
    }
}

bool IsLinearFormat(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
        case DXGI_FORMAT_R11G11B10_FLOAT:
        case DXGI_FORMAT_R32G32B32A32_FLOAT:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
            return true;
        default:
            return false;
    }
}

DXGI_FORMAT TypedFormat(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
        default: return f;
    }
}

D3D12_RESOURCE_BARRIER Transition(ID3D12Resource* r, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = r;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = before;
    b.Transition.StateAfter = after;
    return b;
}

void WaitGpuIdle() {
    if (!g_fence || !g_fenceEvent) return;
    if (g_fence->GetCompletedValue() < g_fenceValue) {
        g_fence->SetEventOnCompletion(g_fenceValue, g_fenceEvent);
        if (WaitForSingleObject(g_fenceEvent, 2000) != WAIT_OBJECT_0) LOG("WARNING: GPU idle wait timed out");
    }
}

// Rotate v by unit quaternion q.
XrVector3f Rotate(const XrQuaternionf& q, const XrVector3f& v) {
    XrVector3f u{q.x, q.y, q.z};
    auto cross = [](const XrVector3f& a, const XrVector3f& b) {
        return XrVector3f{a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
    };
    XrVector3f t = cross(u, v);
    t = {2 * t.x, 2 * t.y, 2 * t.z};
    XrVector3f c = cross(u, t);
    return {v.x + q.w * t.x + c.x, v.y + q.w * t.y + c.y, v.z + q.w * t.z + c.z};
}

// ---------------------------------------------------------------------------
// OpenXR lifetime
// ---------------------------------------------------------------------------
bool LoadLoader() {
    std::wstring path = vr::g_gameDir + L"\\openxr_loader.dll";
    g_loader = LoadLibraryW(path.c_str());
    if (!g_loader) g_loader = LoadLibraryW(L"openxr_loader.dll");
    if (!g_loader) {
        LOG("ERROR: openxr_loader.dll not found next to ffxvi.exe (err %lu)", GetLastError());
        return false;
    }
    xrGetInstanceProcAddr =
        reinterpret_cast<PFN_xrGetInstanceProcAddr>(GetProcAddress(g_loader, "xrGetInstanceProcAddr"));
    if (!xrGetInstanceProcAddr) {
        LOG("ERROR: xrGetInstanceProcAddr missing from openxr_loader.dll");
        return false;
    }
    xrGetInstanceProcAddr(XR_NULL_HANDLE, "xrEnumerateInstanceExtensionProperties",
                          reinterpret_cast<PFN_xrVoidFunction*>(&xrEnumerateInstanceExtensionProperties));
    xrGetInstanceProcAddr(XR_NULL_HANDLE, "xrCreateInstance", reinterpret_cast<PFN_xrVoidFunction*>(&xrCreateInstance));
    return xrEnumerateInstanceExtensionProperties && xrCreateInstance;
}

bool CreateInstance() {
    uint32_t count = 0;
    XrResult r = xrEnumerateInstanceExtensionProperties(nullptr, 0, &count, nullptr);
    if (XR_FAILED(r)) {
        LOG("OpenXR: no runtime available yet (is SteamVR installed and set as the OpenXR runtime?) result %d", (int)r);
        return false;
    }
    std::vector<XrExtensionProperties> exts(count, {XR_TYPE_EXTENSION_PROPERTIES});
    xrEnumerateInstanceExtensionProperties(nullptr, count, &count, exts.data());
    bool hasD3D12 = false;
    for (auto& e : exts)
        if (strcmp(e.extensionName, XR_KHR_D3D12_ENABLE_EXTENSION_NAME) == 0) hasD3D12 = true;
    if (!hasD3D12) {
        LOG("ERROR: OpenXR runtime does not support %s", XR_KHR_D3D12_ENABLE_EXTENSION_NAME);
        g_disabled = true;
        return false;
    }

    for (auto& e : exts)
        if (strcmp(e.extensionName, XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME) == 0) g_hasGazeExt = true;
    LOG("OpenXR: eye gaze extension %s", g_hasGazeExt ? "available (enabled for foveated rendering)" : "not offered by the runtime");
    const char* enabled[] = {XR_KHR_D3D12_ENABLE_EXTENSION_NAME, XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME};
    XrInstanceCreateInfo ci{XR_TYPE_INSTANCE_CREATE_INFO};
    strcpy_s(ci.applicationInfo.applicationName, "HFWVR");
    ci.applicationInfo.applicationVersion = 1;
    strcpy_s(ci.applicationInfo.engineName, "HFWVR");
    ci.applicationInfo.engineVersion = 1;
    ci.applicationInfo.apiVersion = XR_API_VERSION_1_0;
    ci.enabledExtensionCount = g_hasGazeExt ? 2 : 1;
    ci.enabledExtensionNames = enabled;
    r = xrCreateInstance(&ci, &g_instance);
    if (XR_FAILED(r)) {
        LOG("OpenXR: xrCreateInstance failed (%d); will retry", (int)r);
        g_instance = XR_NULL_HANDLE;
        return false;
    }

#define XR_LOAD(name) \
    xrGetInstanceProcAddr(g_instance, #name, reinterpret_cast<PFN_xrVoidFunction*>(&name));
    XR_INSTANCE_FUNCS(XR_LOAD)
#undef XR_LOAD
#define XR_VERIFY(name)                                    \
    if (!name) {                                           \
        LOG("ERROR: OpenXR function %s missing", #name);   \
        g_disabled = true;                                 \
        return false;                                      \
    }
    XR_INSTANCE_FUNCS(XR_VERIFY)
#undef XR_VERIFY

    XrInstanceProperties props{XR_TYPE_INSTANCE_PROPERTIES};
    if (XR_SUCCEEDED(xrGetInstanceProperties(g_instance, &props)))
        LOG("OpenXR runtime: %s %u.%u.%u", props.runtimeName, XR_VERSION_MAJOR(props.runtimeVersion),
            XR_VERSION_MINOR(props.runtimeVersion), XR_VERSION_PATCH(props.runtimeVersion));
    return true;
}

bool GetSystem() {
    XrSystemGetInfo gi{XR_TYPE_SYSTEM_GET_INFO};
    gi.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    XrResult r = xrGetSystem(g_instance, &gi, &g_system);
    if (r == XR_ERROR_FORM_FACTOR_UNAVAILABLE) {
        LOG("OpenXR: headset not available yet; will retry");
        g_system = XR_NULL_SYSTEM_ID;
        return false;
    }
    if (!Check(r, "xrGetSystem")) {
        g_system = XR_NULL_SYSTEM_ID;
        return false;
    }
    XrSystemProperties sp{XR_TYPE_SYSTEM_PROPERTIES};
    if (XR_SUCCEEDED(xrGetSystemProperties(g_instance, g_system, &sp))) {
        g_maxW = sp.graphicsProperties.maxSwapchainImageWidth;
        g_maxH = sp.graphicsProperties.maxSwapchainImageHeight;
        LOG("OpenXR system: %s (max swapchain %u x %u)", sp.systemName, g_maxW, g_maxH);
    }
    XrViewConfigurationView vcv[2] = {{XR_TYPE_VIEW_CONFIGURATION_VIEW}, {XR_TYPE_VIEW_CONFIGURATION_VIEW}};
    uint32_t nv = 0;
    if (XR_SUCCEEDED(xrEnumerateViewConfigurationViews(g_instance, g_system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 2,
                                                       &nv, vcv)) && nv >= 1) {
        g_recW = vcv[0].recommendedImageRectWidth;
        g_recH = vcv[0].recommendedImageRectHeight;
        LOG("OpenXR recommended eye image: %u x %u (max %u x %u)", g_recW, g_recH, vcv[0].maxImageRectWidth,
            vcv[0].maxImageRectHeight);
    }
    return true;
}

void DestroyMenu();
void DestroyHudSwapchain();
void StopSubmit();
void ResetPairBuild();
void CloseNativeFrameEmpty();

void DestroySwapchain() {
    StopSubmit();
    ResetPairBuild();
    WaitGpuIdle();
    if (g_xrSwap) xrDestroySwapchain(g_xrSwap);
    g_xrSwap = XR_NULL_HANDLE;
    g_xrImages.clear();
    g_xrW = g_xrH = 0;
    SafeRelease(g_rtvHeap);
}

// Eye gaze action (only when the runtime and the headset support it). Failure just leaves foveation fixed.
// HFW 0.23: one action set of ours (eye gaze + both controllers' aim pose) plus vrpad's (motion controllers -> the
// game's pad). Actions and suggestions once per instance; attach and spaces per session; one xrSyncActions per OpenXR
// frame (SyncInput, from PublishHeadSample on whichever thread runs the frame loop).
XrInstance g_inputInstance = XR_NULL_HANDLE;
XrAction g_aimAction = XR_NULL_HANDLE;
XrPath g_handPath[2] = {XR_NULL_PATH, XR_NULL_PATH};
XrSpace g_aimSpace[2] = {XR_NULL_HANDLE, XR_NULL_HANDLE};
bool g_vrpadActions = false;
bool g_inputAttached = false;

XrPath ToPath(const char* str) {
    XrPath p = XR_NULL_PATH;
    xrStringToPath(g_instance, str, &p);
    return p;
}

void CreateInputActions() {
    g_inputInstance = g_instance;
    g_gazeSet = XR_NULL_HANDLE;
    g_gazeAction = g_aimAction = XR_NULL_HANDLE;
    g_vrpadActions = false;
    XrActionSetCreateInfo asi{XR_TYPE_ACTION_SET_CREATE_INFO};
    strcpy_s(asi.actionSetName, "hfwvr_input");
    strcpy_s(asi.localizedActionSetName, "HFWVR input");
    if (!Check(xrCreateActionSet(g_instance, &asi, &g_gazeSet), "xrCreateActionSet(hfwvr_input)")) { g_gazeSet = XR_NULL_HANDLE; return; }
    g_handPath[0] = ToPath("/user/hand/left");
    g_handPath[1] = ToPath("/user/hand/right");
    XrActionCreateInfo aci{XR_TYPE_ACTION_CREATE_INFO};
    aci.actionType = XR_ACTION_TYPE_POSE_INPUT;
    strcpy_s(aci.actionName, "aim");
    strcpy_s(aci.localizedActionName, "Controller aim");
    aci.countSubactionPaths = 2;
    aci.subactionPaths = g_handPath;
    if (!Check(xrCreateAction(g_gazeSet, &aci, &g_aimAction), "xrCreateAction(aim)")) g_aimAction = XR_NULL_HANDLE;
    // eye gaze (only when the headset has it)
    // eye gaze only when FoveatedGaze is on (0.23b: never synced before 0.23; suspect in the user's freeze)
    if (g_hasGazeExt && vr::g_config.foveatedGaze) {
        XrSystemEyeGazeInteractionPropertiesEXT eg{XR_TYPE_SYSTEM_EYE_GAZE_INTERACTION_PROPERTIES_EXT};
        XrSystemProperties sp{XR_TYPE_SYSTEM_PROPERTIES};
        sp.next = &eg;
        if (XR_SUCCEEDED(xrGetSystemProperties(g_instance, g_system, &sp)) && eg.supportsEyeGazeInteraction) {
            XrActionCreateInfo gci{XR_TYPE_ACTION_CREATE_INFO};
            gci.actionType = XR_ACTION_TYPE_POSE_INPUT;
            strcpy_s(gci.actionName, "gaze");
            strcpy_s(gci.localizedActionName, "Eye gaze");
            if (XR_SUCCEEDED(xrCreateAction(g_gazeSet, &gci, &g_gazeAction))) {
                XrActionSuggestedBinding b{g_gazeAction, ToPath("/user/eyes_ext/input/gaze_ext/pose")};
                XrInteractionProfileSuggestedBinding sb{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
                sb.interactionProfile = ToPath("/interaction_profiles/ext/eye_gaze_interaction");
                sb.countSuggestedBindings = 1;
                sb.suggestedBindings = &b;
                if (!Check(xrSuggestInteractionProfileBindings(g_instance, &sb), "xrSuggestInteractionProfileBindings(eye gaze)"))
                    g_gazeAction = XR_NULL_HANDLE;
            } else g_gazeAction = XR_NULL_HANDLE;
        } else LOG("OpenXR: this headset reports no eye tracking; foveated rendering stays fixed");
    }
    // motion controllers: our aim poses, merged with vrpad's bindings per profile (OpenXR keeps one suggestion per profile)
    g_vrpadActions = vrpad::Enabled() && vrpad::xr::CreateActions(g_instance, xrGetInstanceProcAddr);
    static const char* kProfiles[] = {"/interaction_profiles/valve/index_controller", "/interaction_profiles/oculus/touch_controller",
                                      "/interaction_profiles/htc/vive_controller", "/interaction_profiles/microsoft/motion_controller",
                                      "/interaction_profiles/khr/simple_controller"};
    int okProfiles = 0;
    for (const char* prof : kProfiles) {
        XrActionSuggestedBinding b[2] = {{g_aimAction, ToPath("/user/hand/left/input/aim/pose")},
                                         {g_aimAction, ToPath("/user/hand/right/input/aim/pose")}};
        XrInteractionProfileSuggestedBinding sb{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
        sb.interactionProfile = ToPath(prof);
        sb.countSuggestedBindings = g_aimAction ? 2 : 0;
        sb.suggestedBindings = b;
        XrResult r;
        if (g_vrpadActions) r = vrpad::xr::SuggestMerged(xrSuggestInteractionProfileBindings, g_instance, &sb);
        else if (g_aimAction) r = xrSuggestInteractionProfileBindings(g_instance, &sb);
        else continue;
        if (XR_SUCCEEDED(r)) ++okProfiles;
        else LOG("OpenXR: bindings for %s rejected (%d)", prof, (int)r);
    }
    LOG("OpenXR input: aim poses %s, eye gaze %s, motion controllers as a pad %s (%d controller profiles)", g_aimAction ? "yes" : "no",
        g_gazeAction ? "yes" : "no", g_vrpadActions ? "on (vrpad)" : "off", okProfiles);
}

void SetupInput() {
    if (!xrCreateActionSet || !xrSyncActions) return;
    if (g_inputInstance != g_instance) CreateInputActions();
    if (!g_gazeSet) return;
    XrActionSet sets[2] = {g_gazeSet, XR_NULL_HANDLE};
    uint32_t n = 1;
    if (g_vrpadActions && vrpad::xr::ActionSet()) sets[n++] = vrpad::xr::ActionSet();
    XrSessionActionSetsAttachInfo ai{XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO};
    ai.countActionSets = n;
    ai.actionSets = sets;
    g_inputAttached = Check(xrAttachSessionActionSets(g_session, &ai), "xrAttachSessionActionSets");
    if (!g_inputAttached) return;
    XrActionSpaceCreateInfo si{XR_TYPE_ACTION_SPACE_CREATE_INFO};
    si.poseInActionSpace = {{0, 0, 0, 1}, {0, 0, 0}};
    if (g_gazeAction) {
        si.action = g_gazeAction;
        if (!Check(xrCreateActionSpace(g_session, &si, &g_gazeSpace), "xrCreateActionSpace(eye gaze)")) g_gazeSpace = XR_NULL_HANDLE;
        else LOG("OpenXR: eye tracking available; foveated rendering can follow the gaze (FoveatedGaze)");
    }
    if (g_aimAction)
        for (int hnd = 0; hnd < 2; ++hnd) {
            si.action = g_aimAction;
            si.subactionPath = g_handPath[hnd];
            if (!Check(xrCreateActionSpace(g_session, &si, &g_aimSpace[hnd]), "xrCreateActionSpace(aim)")) g_aimSpace[hnd] = XR_NULL_HANDLE;
        }
}

// Once per OpenXR frame: our actions + vrpad's (controllers -> the game's pad).
bool g_syncOk = false;
void SyncInput() {
    g_syncOk = false;
    if (!g_inputAttached || !g_session || vr::g_config.devNoInputSync) return;
    XrActiveActionSet aas[2] = {{g_gazeSet, XR_NULL_PATH}, {XR_NULL_HANDLE, XR_NULL_PATH}};
    uint32_t n = 1;
    if (g_vrpadActions && vrpad::xr::ActionSet()) aas[n++] = {vrpad::xr::ActionSet(), XR_NULL_PATH};
    XrActionsSyncInfo si{XR_TYPE_ACTIONS_SYNC_INFO};
    si.countActiveActionSets = n;
    si.activeActionSets = aas;
    hang_watch::Stage(10);
    hang_watch::Enter(1);
    const XrResult r = xrSyncActions(g_session, &si);
    hang_watch::Leave(1);
    hang_watch::Stage(11);
    static int s_syncLogs = 0;
    if (s_syncLogs < 3 || (r != XR_SUCCESS && r != XR_SESSION_NOT_FOCUSED && s_syncLogs < 20)) {
        ++s_syncLogs;
        LOG("OpenXR input: xrSyncActions -> %d (%u action sets)", (int)r, n);
    }
    g_syncOk = r == XR_SUCCESS;
    if (g_vrpadActions && g_syncOk) { hang_watch::Stage(12); vrpad::xr::AfterSync(g_session); hang_watch::Stage(13); }
}

// Right / left controller aim pose (OpenXR LOCAL space) at `time`.
bool LocateAim(int hand, XrTime time, XrPosef* pose) {
    if (!g_syncOk || !g_aimSpace[hand]) return false;
    XrActionStatePose ps{XR_TYPE_ACTION_STATE_POSE};
    XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
    gi.action = g_aimAction;
    gi.subactionPath = g_handPath[hand];
    if (XR_FAILED(xrGetActionStatePose(g_session, &gi, &ps)) || !ps.isActive) return false;
    XrSpaceLocation l{XR_TYPE_SPACE_LOCATION};
    if (XR_FAILED(xrLocateSpace(g_aimSpace[hand], g_localSpace, time, &l))) return false;
    if (!(l.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT)) return false;
    *pose = l.pose;
    return true;
}

// Gaze direction in head (VIEW) space at `time`; false when not tracked.
bool LocateGaze(XrTime time, float dir[3]) {
    if (!g_gazeSpace || !vr::g_config.foveatedGaze || !g_syncOk) return false;
    XrActionStatePose ps{XR_TYPE_ACTION_STATE_POSE};
    XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
    gi.action = g_gazeAction;
    if (XR_FAILED(xrGetActionStatePose(g_session, &gi, &ps)) || !ps.isActive) return false;
    XrSpaceLocation gl{XR_TYPE_SPACE_LOCATION};
    if (XR_FAILED(xrLocateSpace(g_gazeSpace, g_viewSpace, time, &gl))) return false;
    if (!(gl.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT)) return false;
    const XrVector3f f = Rotate(gl.pose.orientation, {0, 0, -1});
    dir[0] = f.x;
    dir[1] = f.y;
    dir[2] = f.z;
    static bool s_logged = false;
    if (!s_logged) {
        s_logged = true;
        LOG("OpenXR: first eye gaze sample (%.2f, %.2f, %.2f)", f.x, f.y, f.z);
    }
    return true;
}

void DestroySession() {
    StopSubmit();
    DestroySwapchain();
    DestroyMenu();
    DestroyHudSwapchain();
    if (g_gazeSpace) xrDestroySpace(g_gazeSpace);
    g_gazeSpace = XR_NULL_HANDLE;
    for (auto& sp : g_aimSpace) { if (sp) xrDestroySpace(sp); sp = XR_NULL_HANDLE; }
    g_inputAttached = g_syncOk = false;
    if (g_vrpadActions) vrpad::xr::OnSessionEnd();
    if (g_localSpace) xrDestroySpace(g_localSpace);
    if (g_viewSpace) xrDestroySpace(g_viewSpace);
    g_localSpace = g_viewSpace = XR_NULL_HANDLE;
    if (g_session) {
        xrDestroySession(g_session);
        LOG("OpenXR session destroyed");
    }
    g_session = XR_NULL_HANDLE;
    g_running = false;
    g_state = XR_SESSION_STATE_UNKNOWN;
}

void DestroyInstance() {
    DestroySession();
    if (g_gazeSet && g_instance) xrDestroyActionSet(g_gazeSet);  // (vrpad's set goes with the instance)
    g_gazeSet = XR_NULL_HANDLE;
    g_gazeAction = g_aimAction = XR_NULL_HANDLE;
    g_inputInstance = XR_NULL_HANDLE;
    g_vrpadActions = false;
    if (g_instance) xrDestroyInstance(g_instance);
    g_instance = XR_NULL_HANDLE;
    g_system = XR_NULL_SYSTEM_ID;
}

bool CreateSession() {
    XrGraphicsRequirementsD3D12KHR req{XR_TYPE_GRAPHICS_REQUIREMENTS_D3D12_KHR};
    if (!Check(xrGetD3D12GraphicsRequirementsKHR(g_instance, g_system, &req), "xrGetD3D12GraphicsRequirementsKHR"))
        return false;
    LUID luid = g_device->GetAdapterLuid();
    if (memcmp(&luid, &req.adapterLuid, sizeof(LUID)) != 0) {
        // Real headsets: usually means the game runs on another GPU (laptops / multi-GPU) and session
        // creation will fail. SteamVR's null driver reports some other adapter, so only warn and try.
        LOG("WARNING: OpenXR wants adapter LUID %08lX:%08lX, the game uses %08lX:%08lX. "
            "If session creation fails, set the game to use the headset's GPU.",
            req.adapterLuid.HighPart, req.adapterLuid.LowPart, luid.HighPart, luid.LowPart);
    }

    XrGraphicsBindingD3D12KHR binding{XR_TYPE_GRAPHICS_BINDING_D3D12_KHR};
    binding.device = g_device;
    binding.queue = g_queue;
    XrSessionCreateInfo sci{XR_TYPE_SESSION_CREATE_INFO};
    sci.next = &binding;
    sci.systemId = g_system;
    if (!Check(xrCreateSession(g_instance, &sci, &g_session), "xrCreateSession")) {
        g_session = XR_NULL_HANDLE;
        return false;
    }

    XrReferenceSpaceCreateInfo rs{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
    rs.poseInReferenceSpace = {{0, 0, 0, 1}, {0, 0, 0}};
    rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    if (!Check(xrCreateReferenceSpace(g_session, &rs, &g_localSpace), "xrCreateReferenceSpace(LOCAL)")) {
        DestroySession();
        return false;
    }
    rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
    if (!Check(xrCreateReferenceSpace(g_session, &rs, &g_viewSpace), "xrCreateReferenceSpace(VIEW)")) {
        DestroySession();
        return false;
    }
    SetupInput();
    LOG("OpenXR session created");
    return true;
}

void PollEvents() {
    XrEventDataBuffer ev{XR_TYPE_EVENT_DATA_BUFFER};
    while (g_instance && xrPollEvent(g_instance, &ev) == XR_SUCCESS) {
        switch (ev.type) {
            case XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED: {
                auto* e = reinterpret_cast<XrEventDataSessionStateChanged*>(&ev);
                g_state = e->state;
                LOG("OpenXR session state -> %s", StateName(g_state));
                if (g_state == XR_SESSION_STATE_READY) {
                    XrSessionBeginInfo bi{XR_TYPE_SESSION_BEGIN_INFO};
                    bi.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                    if (Check(xrBeginSession(g_session, &bi), "xrBeginSession")) {
                        g_running = true;
                        g_needRecenter = true;
                    }
                } else if (g_state == XR_SESSION_STATE_STOPPING) {
                    StopSubmit();
                    ResetPairBuild();
                    Check(xrEndSession(g_session), "xrEndSession");
                    g_running = false;
                } else if (g_state == XR_SESSION_STATE_EXITING || g_state == XR_SESSION_STATE_LOSS_PENDING) {
                    DestroySession();
                    g_nextRetry = GetTickCount64() + 3000;
                    return;
                }
                break;
            }
            case XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING:
                LOG("OpenXR instance loss pending (SteamVR closed?)");
                DestroyInstance();
                g_nextRetry = GetTickCount64() + 5000;
                return;
            default:
                break;
        }
        ev = {XR_TYPE_EVENT_DATA_BUFFER};
    }
}

// ---------------------------------------------------------------------------
// D3D12 resources
// ---------------------------------------------------------------------------
const char* kBlitHlsl = R"(
Texture2D src : register(t0);
SamplerState samp : register(s0);
cbuffer Params : register(b0) { uint mode; float sharpen; float2 texel; };
struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
VSOut VSMain(uint id : SV_VertexID) {
    VSOut o;
    float2 uv = float2((id << 1) & 2, id & 2);
    o.uv = uv;
    o.pos = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
float3 SrgbToLinear(float3 c) { return c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4); }
float3 LinearToSrgb(float3 c) { return c <= 0.0031308 ? c * 12.92 : 1.055 * pow(c, 1.0 / 2.4) - 0.055; }
// LumaSharpen (CeeJay.dk, "normal" pattern): sharpens the luma only, the difference to a 4-tap blur, clamped.
float3 LumaSharpen(float3 ori, float2 uv) {
    float2 d = texel * 0.5;
    float3 blur = src.SampleLevel(samp, uv + float2(d.x, -d.y), 0).rgb + src.SampleLevel(samp, uv - float2(d.x, -d.y), 0).rgb +
                  src.SampleLevel(samp, uv + d, 0).rgb + src.SampleLevel(samp, uv - d, 0).rgb;
    blur *= 0.25;
    // classic limit 0.035 up to strength 1; above that the limit grows with the strength (so 2..5 still add detail)
    const float sharpClamp = 0.035 * max(1.0, sharpen);
    float3 sharp = ori - blur;
    float3 strengthLuma = float3(0.2126, 0.7152, 0.0722) * sharpen * (0.5 / sharpClamp);
    float sharpLuma = saturate(dot(sharp, strengthLuma) + 0.5);
    sharpLuma = (sharpClamp * 2.0) * sharpLuma - sharpClamp;
    return ori + sharpLuma;
}
float4 PSMain(VSOut i) : SV_Target {
    float3 c = saturate(src.SampleLevel(samp, i.uv, 0).rgb);
    if (sharpen > 0) c = saturate(LumaSharpen(c, i.uv));
    if (mode == 1) c = SrgbToLinear(c);
    if (mode == 2) c = LinearToSrgb(c);
    return float4(c, 1);
}
)";

bool CompileShaders() {
    HMODULE dc = LoadLibraryW(L"d3dcompiler_47.dll");
    if (!dc) {
        LOG("ERROR: d3dcompiler_47.dll not found");
        return false;
    }
    auto compile = reinterpret_cast<pD3DCompile>(GetProcAddress(dc, "D3DCompile"));
    if (!compile) return false;
    ID3DBlob* err = nullptr;
    auto build = [&](const char* entry, const char* target, ID3DBlob** out) {
        HRESULT hr = compile(kBlitHlsl, strlen(kBlitHlsl), "hfwvr_blit", nullptr, nullptr, entry, target,
                             D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, out, &err);
        if (FAILED(hr)) {
            LOG("ERROR: shader %s failed: %s", entry, err ? (const char*)err->GetBufferPointer() : "?");
            SafeRelease(err);
            return false;
        }
        SafeRelease(err);
        return true;
    };
    return build("VSMain", "vs_5_0", &g_vs) && build("PSMain", "ps_5_0", &g_ps);
}

bool EnsureGpuResources() {
    if (g_list) return true;
    HRESULT hr;

    if (!CompileShaders()) return false;

    D3D12_DESCRIPTOR_RANGE range{};
    range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    range.NumDescriptors = 1;
    range.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
    D3D12_ROOT_PARAMETER params[2]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[0].DescriptorTable.NumDescriptorRanges = 1;
    params[0].DescriptorTable.pDescriptorRanges = &range;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[1].Constants.Num32BitValues = 4;  // mode, sharpen, texel size
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_STATIC_SAMPLER_DESC ss{};
    ss.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    ss.AddressU = ss.AddressV = ss.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    ss.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    ss.MaxLOD = D3D12_FLOAT32_MAX;
    ss.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC rsd{2, params, 1, &ss, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ID3DBlob* blob = nullptr;
    ID3DBlob* err = nullptr;
    hr = D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err);
    if (FAILED(hr)) {
        LOG("ERROR: root signature: %s", err ? (const char*)err->GetBufferPointer() : "?");
        SafeRelease(err);
        return false;
    }
    hr = g_device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&g_rootSig));
    SafeRelease(blob);
    if (FAILED(hr)) return false;

    // slot 0 the game's image, 1 and 2 the held eye images (frame warp), 3 the rebuilt eye (frame warp)
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    if (FAILED(g_device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_srvHeap)))) return false;
    g_srvInc = g_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    g_rtvInc = g_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);

    for (int i = 0; i < kFrames; ++i)
        if (FAILED(g_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g_alloc[i]))))
            return false;
    if (FAILED(g_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_alloc[0], nullptr,
                                           IID_PPV_ARGS(&g_list))))
        return false;
    g_list->Close();
    if (FAILED(g_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_fence)))) return false;
    g_fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    LOG("D3D12 blit resources created");
    return true;
}

bool EnsurePso(DXGI_FORMAT fmt) {
    if (g_pso && g_psoFormat == fmt) return true;
    SafeRelease(g_pso);
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = g_rootSig;
    pd.VS = {g_vs->GetBufferPointer(), g_vs->GetBufferSize()};
    pd.PS = {g_ps->GetBufferPointer(), g_ps->GetBufferSize()};
    auto& rt = pd.BlendState.RenderTarget[0];
    rt.SrcBlend = rt.SrcBlendAlpha = D3D12_BLEND_ONE;
    rt.DestBlend = rt.DestBlendAlpha = D3D12_BLEND_ZERO;
    rt.BlendOp = rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    rt.LogicOp = D3D12_LOGIC_OP_NOOP;
    rt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pd.SampleMask = UINT_MAX;
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd.RasterizerState.DepthClipEnable = TRUE;
    pd.DepthStencilState.DepthEnable = FALSE;
    pd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    pd.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    D3D12_DEPTH_STENCILOP_DESC so{D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
                                  D3D12_COMPARISON_FUNC_ALWAYS};
    pd.DepthStencilState.FrontFace = pd.DepthStencilState.BackFace = so;
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = 1;
    pd.RTVFormats[0] = fmt;
    pd.SampleDesc.Count = 1;
    HRESULT hr = g_device->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&g_pso));
    if (FAILED(hr)) {
        LOG("ERROR: CreateGraphicsPipelineState(fmt %d) failed 0x%08lX", (int)fmt, hr);
        return false;
    }
    g_psoFormat = fmt;
    return true;
}

bool EnsureIntermediate(const D3D12_RESOURCE_DESC& bb) {
    if (g_inter && g_interFmt == bb.Format && g_interW == bb.Width && g_interH == bb.Height) return true;
    WaitGpuIdle();
    SafeRelease(g_inter);
    for (auto*& h : g_held) SafeRelease(h);
    g_heldValid[0] = g_heldValid[1] = false;
    g_rebuiltSrv = nullptr;

    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = bb.Width;
    rd.Height = bb.Height;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = bb.Format;
    rd.SampleDesc.Count = 1;
    HRESULT hr = g_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                                                   D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr,
                                                   IID_PPV_ARGS(&g_inter));
    if (FAILED(hr)) {
        LOG("ERROR: intermediate texture creation failed 0x%08lX", hr);
        return false;
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = TypedFormat(bb.Format);
    sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sd.Texture2D.MipLevels = 1;
    g_device->CreateShaderResourceView(g_inter, &sd, g_srvHeap->GetCPUDescriptorHandleForHeapStart());
    g_interFmt = bb.Format;
    g_interW = bb.Width;
    g_interH = bb.Height;
    LOG("Game backbuffer: %llu x %u, format %d", bb.Width, bb.Height, (int)bb.Format);
    if (bb.Format == DXGI_FORMAT_R10G10B10A2_UNORM)
        LOG("Note: 10-bit backbuffer. If colours look washed out, turn HDR off in the game.");
    return true;
}

DXGI_FORMAT ChooseXrFormat() {
    uint32_t n = 0;
    xrEnumerateSwapchainFormats(g_session, 0, &n, nullptr);
    std::vector<int64_t> fmts(n);
    xrEnumerateSwapchainFormats(g_session, n, &n, fmts.data());
    const DXGI_FORMAT prefs[] = {DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, DXGI_FORMAT_B8G8R8A8_UNORM_SRGB,
                                 DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R8G8B8A8_UNORM,
                                 DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_R10G10B10A2_UNORM};
    for (DXGI_FORMAT p : prefs)
        for (int64_t f : fmts)
            if (f == p) return p;
    return n ? (DXGI_FORMAT)fmts[0] : DXGI_FORMAT_UNKNOWN;
}

// layers = 2 for native stereo: one array slice per eye (each eye can use the full max swapchain width; a
// double-wide image limited each eye to half of it).
bool EnsureXrSwapchain(uint32_t w, uint32_t h, uint32_t layers = 1) {
    w = (std::min)(w, g_maxW);
    h = (std::min)(h, g_maxH);
    if (g_xrSwap && g_xrW == w && g_xrH == h && g_xrLayers == layers) return true;
    CloseNativeFrameEmpty();
    DestroySwapchain();

    if (g_xrFormat == DXGI_FORMAT_UNKNOWN) {
        g_xrFormat = ChooseXrFormat();
        LOG("OpenXR swapchain format: %d", (int)g_xrFormat);
        if (g_xrFormat == DXGI_FORMAT_UNKNOWN) return false;
    }
    if (!EnsurePso(g_xrFormat)) return false;

    XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
    ci.format = g_xrFormat;
    ci.sampleCount = 1;
    ci.width = w;
    ci.height = h;
    ci.faceCount = 1;
    ci.arraySize = layers;
    ci.mipCount = 1;
    if (!Check(xrCreateSwapchain(g_session, &ci, &g_xrSwap), "xrCreateSwapchain")) {
        g_xrSwap = XR_NULL_HANDLE;
        return false;
    }
    uint32_t n = 0;
    xrEnumerateSwapchainImages(g_xrSwap, 0, &n, nullptr);
    g_xrImages.assign(n, {XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR});
    xrEnumerateSwapchainImages(g_xrSwap, n, &n, reinterpret_cast<XrSwapchainImageBaseHeader*>(g_xrImages.data()));

    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, n * layers, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    if (FAILED(g_device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_rtvHeap)))) return false;
    D3D12_CPU_DESCRIPTOR_HANDLE h0 = g_rtvHeap->GetCPUDescriptorHandleForHeapStart();
    for (uint32_t i = 0; i < n; ++i) {
        for (uint32_t l = 0; l < layers; ++l) {
            D3D12_RENDER_TARGET_VIEW_DESC rv{};
            rv.Format = g_xrFormat;  // runtimes may create typeless images, so be explicit
            if (layers > 1) {
                rv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
                rv.Texture2DArray.FirstArraySlice = l;
                rv.Texture2DArray.ArraySize = 1;
            } else {
                rv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
            }
            D3D12_CPU_DESCRIPTOR_HANDLE hnd{h0.ptr + (SIZE_T)(i * layers + l) * g_rtvInc};
            g_device->CreateRenderTargetView(g_xrImages[i].texture, &rv, hnd);
        }
    }
    g_xrW = w;
    g_xrH = h;
    g_xrLayers = layers;
    ++g_xrSwapCreates;
    LOG("OpenXR swapchain created: %u x %u x %u layer(s), %u images", w, h, layers, n);
    return true;
}

void ReleaseGpuResources() {
    WaitGpuIdle();
    DestroySwapchain();
    SafeRelease(g_inter);
    SafeRelease(g_pso);
    SafeRelease(g_list);
    for (auto& a : g_alloc) SafeRelease(a);
    SafeRelease(g_fence);
    SafeRelease(g_srvHeap);
    SafeRelease(g_rootSig);
    SafeRelease(g_vs);
    SafeRelease(g_ps);
    if (g_fenceEvent) CloseHandle(g_fenceEvent);
    g_fenceEvent = nullptr;
    g_fenceValue = 0;
    for (auto& v : g_allocFence) v = 0;
    g_psoFormat = g_interFmt = DXGI_FORMAT_UNKNOWN;
}

// ---------------------------------------------------------------------------
// Per-frame work
// ---------------------------------------------------------------------------
// Frame warp: the held images (same size and format as g_inter), created on first use.
bool EnsureHeld() {
    if (g_held[0] && g_held[1]) return true;
    if (!g_inter) return false;
    const D3D12_RESOURCE_DESC rd = g_inter->GetDesc();
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    for (int e = 0; e < 2; ++e) {
        if (FAILED(g_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                                     nullptr, IID_PPV_ARGS(&g_held[e])))) {
            LOG("ERROR: frame warp: held image %d failed", e);
            return false;
        }
        g_held[e]->SetName(e ? L"hfwvr held right" : L"hfwvr held left");
        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = TypedFormat(rd.Format);
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Texture2D.MipLevels = 1;
        D3D12_CPU_DESCRIPTOR_HANDLE h = g_srvHeap->GetCPUDescriptorHandleForHeapStart();
        h.ptr += (SIZE_T)(1 + e) * g_srvInc;
        g_device->CreateShaderResourceView(g_held[e], &sd, h);
        g_heldValid[e] = false;
    }
    LOG("Frame warp: held eye images %llu x %u", (unsigned long long)rd.Width, rd.Height);
    return true;
}

// Frame warp: the rebuilt eye image (warp.cpp) in SRV slot 3; recreated views when it changes.
void SetRebuiltSrv(ID3D12Resource* r) {
    if (r == g_rebuiltSrv) return;
    g_rebuiltSrv = r;
    D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sd.Texture2D.MipLevels = 1;
    D3D12_CPU_DESCRIPTOR_HANDLE h = g_srvHeap->GetCPUDescriptorHandleForHeapStart();
    h.ptr += 3 * (SIZE_T)g_srvInc;
    g_device->CreateShaderResourceView(r, &sd, h);
}

// backbuffer: the game's image (copied to g_inter and drawn). nullptr: draw the held image of eye `heldEye` instead
// (heldEye 2: the rebuilt eye image, same colour encoding as the game's image).
// saveEye >= 0: also keep a copy of g_inter as that eye's held image (frame warp).
void RecordAndSubmit(ID3D12Resource* backbuffer, uint32_t imageIndex, uint32_t layer = 0, int saveEye = -1, int heldEye = -1) {
    const uint32_t x0 = 0, w = g_xrW;
    int f = g_frameIdx;
    g_frameIdx = (g_frameIdx + 1) % kFrames;
    if (g_fence->GetCompletedValue() < g_allocFence[f]) {
        g_fence->SetEventOnCompletion(g_allocFence[f], g_fenceEvent);
        WaitForSingleObject(g_fenceEvent, 1000);
    }
    g_alloc[f]->Reset();
    g_list->Reset(g_alloc[f], g_pso);

    if (backbuffer) {
        D3D12_RESOURCE_BARRIER pre[2] = {
            Transition(backbuffer, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE),
            Transition(g_inter, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST)};
        g_list->ResourceBarrier(2, pre);
        g_list->CopyResource(g_inter, backbuffer);
        D3D12_RESOURCE_BARRIER post[2] = {
            Transition(backbuffer, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PRESENT),
            Transition(g_inter, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE)};
        g_list->ResourceBarrier(2, post);
        if (saveEye >= 0 && saveEye < 2 && g_held[saveEye]) {
            D3D12_RESOURCE_BARRIER a[2] = {
                Transition(g_inter, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE),
                Transition(g_held[saveEye], D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST)};
            g_list->ResourceBarrier(2, a);
            g_list->CopyResource(g_held[saveEye], g_inter);
            D3D12_RESOURCE_BARRIER b[2] = {
                Transition(g_inter, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
                Transition(g_held[saveEye], D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE)};
            g_list->ResourceBarrier(2, b);
        }
    }

    // OpenXR D3D12 colour images are in RENDER_TARGET state while acquired.
    UINT mode = 0;
    bool srcLinear = IsLinearFormat(TypedFormat(g_interFmt));
    bool dstLinear = IsLinearFormat(g_xrFormat);
    if (!srcLinear && dstLinear) mode = 1;
    if (srcLinear && !dstLinear) mode = 2;

    D3D12_CPU_DESCRIPTOR_HANDLE rtv{g_rtvHeap->GetCPUDescriptorHandleForHeapStart().ptr +
                                    (SIZE_T)(imageIndex * g_xrLayers + (std::min)(layer, g_xrLayers - 1)) * g_rtvInc};
    g_list->SetGraphicsRootSignature(g_rootSig);
    g_list->SetDescriptorHeaps(1, &g_srvHeap);
    D3D12_GPU_DESCRIPTOR_HANDLE srcTable = g_srvHeap->GetGPUDescriptorHandleForHeapStart();
    if (!backbuffer && heldEye >= 0 && heldEye <= 2) srcTable.ptr += (UINT64)(1 + heldEye) * g_srvInc;
    g_list->SetGraphicsRootDescriptorTable(0, srcTable);
    const float sharpen = (std::max)(0.f, vr::g_config.lumaSharpen);
    const float consts[4] = {0, sharpen, 1.f / (float)(std::max)((UINT64)1, g_interW), 1.f / (float)(std::max)(1u, g_interH)};
    g_list->SetGraphicsRoot32BitConstants(1, 4, consts, 0);
    g_list->SetGraphicsRoot32BitConstant(1, mode, 0);
    g_list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    D3D12_VIEWPORT vp{(float)x0, 0, (float)w, (float)g_xrH, 0, 1};
    D3D12_RECT sc{(LONG)x0, 0, (LONG)(x0 + w), (LONG)g_xrH};
    g_list->RSSetViewports(1, &vp);
    g_list->RSSetScissorRects(1, &sc);
    g_list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g_list->DrawInstanced(3, 1, 0, 0);
    g_list->Close();

    ID3D12CommandList* lists[] = {g_list};
    g_queue->ExecuteCommandLists(1, lists);
    g_queue->Signal(g_fence, ++g_fenceValue);
    g_allocFence[f] = g_fenceValue;
}

constexpr ULONGLONG kTrackedAfterMs = 1000;  // live gameplay camera this long before leaving the theater view
// While paging through menus (a short live stretch ended within the last 8 s) the bar is higher: page changes on the
// 5090 show the gameplay camera for 0.8-0.9 s, sometimes 1.25-1.7 s (user log, Oct 28).
constexpr ULONGLONG kTrackedAfterPagingMs = 2200, kPagingWindowMs = 8000;
XrTime g_frameTime = 0;  // predicted display time of the OpenXR frame being built
vrkit::menu::QuadPlacer g_menuPlacer;

void UpdateRecenter(XrTime time) {
    g_frameTime = time;
    int key = vr::g_config.recenterKey;
    bool down = key > 0 && (GetAsyncKeyState(key) & 0x8000) != 0;
    if (down && !g_keyWasDown) g_needRecenter = true;
    g_keyWasDown = down;
    if (!g_needRecenter) return;

    XrSpaceLocation loc{XR_TYPE_SPACE_LOCATION};
    if (XR_FAILED(xrLocateSpace(g_viewSpace, g_localSpace, time, &loc))) return;
    const XrSpaceLocationFlags need = XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT;
    if ((loc.locationFlags & need) != need) return;

    XrVector3f fwd = Rotate(loc.pose.orientation, {0, 0, -1});
    float yaw = atan2f(-fwd.x, -fwd.z);
    float d = vr::g_config.screenDistance;
    const XrVector3f& p = loc.pose.position;
    g_screenPose.position = {p.x - d * sinf(yaw), p.y + vr::g_config.screenVerticalOffset, p.z - d * cosf(yaw)};
    g_screenPose.orientation = {0, sinf(yaw * 0.5f), 0, cosf(yaw * 0.5f)};
    g_recYawQ[0] = 0; g_recYawQ[1] = sinf(yaw * 0.5f); g_recYawQ[2] = 0; g_recYawQ[3] = cosf(yaw * 0.5f);
    g_recPos[0] = p.x; g_recPos[1] = p.y; g_recPos[2] = p.z;
    g_needRecenter = false;
    LOG("Screen recentered: pos (%.2f, %.2f, %.2f) yaw %.1f deg", g_screenPose.position.x, g_screenPose.position.y,
        g_screenPose.position.z, yaw * 57.2958f);
}

// VRMode 1: head pose + both eyes' field of view for the game camera (published every frame).
void PublishHeadSample(XrTime time) {
    hang_watch::Stage(9);
    SyncInput();  // once per OpenXR frame: controllers (vrpad -> the game's pad), aim poses, eye gaze
    XrSpaceLocation loc{XR_TYPE_SPACE_LOCATION};
    if (XR_FAILED(xrLocateSpace(g_viewSpace, g_localSpace, time, &loc))) return;
    const XrSpaceLocationFlags need = XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT;
    if ((loc.locationFlags & need) != need) return;

    XrViewLocateInfo vli{XR_TYPE_VIEW_LOCATE_INFO};
    vli.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    vli.displayTime = time;
    vli.space = g_viewSpace;
    XrViewState vs{XR_TYPE_VIEW_STATE};
    XrView views[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
    uint32_t n = 0;
    vrs::HeadSample h;
    h.tanUp = h.tanDown = h.tanLeft = h.tanRight = 0;
    if (XR_SUCCEEDED(xrLocateViews(g_session, &vli, &vs, 2, &n, views)) && n == 2) {
        for (int e = 0; e < 2; ++e) {
            const XrView& v = views[e];
            h.eye[e].q[0] = v.pose.orientation.x; h.eye[e].q[1] = v.pose.orientation.y;
            h.eye[e].q[2] = v.pose.orientation.z; h.eye[e].q[3] = v.pose.orientation.w;
            h.eye[e].p[0] = v.pose.position.x; h.eye[e].p[1] = v.pose.position.y; h.eye[e].p[2] = v.pose.position.z;
            h.eyeTan[e][0] = tanf(v.fov.angleUp);
            h.eyeTan[e][1] = tanf(-v.fov.angleDown);
            h.eyeTan[e][2] = tanf(-v.fov.angleLeft);
            h.eyeTan[e][3] = tanf(v.fov.angleRight);
        }
        static bool s_tanLogged = false;
        memcpy(g_eyeTanHeadset, h.eyeTan, sizeof(g_eyeTanHeadset));
        g_haveEyeTan = true;
        if (!s_tanLogged) {
            s_tanLogged = true;
            for (int e = 0; e < 2; ++e)
                LOG("OpenXR eye %d FOV tangents: up %.3f down %.3f left %.3f right %.3f", e, h.eyeTan[e][0], h.eyeTan[e][1],
                    h.eyeTan[e][2], h.eyeTan[e][3]);
        }
        for (auto& v : views) {
            h.tanLeft = std::max(h.tanLeft, tanf(-v.fov.angleLeft));
            h.tanRight = std::max(h.tanRight, tanf(v.fov.angleRight));
            h.tanUp = std::max(h.tanUp, tanf(v.fov.angleUp));
            h.tanDown = std::max(h.tanDown, tanf(-v.fov.angleDown));
        }
    } else {
        h.tanLeft = h.tanRight = h.tanUp = h.tanDown = 1.0f;  // 90 degrees if the runtime gives no views
    }
    XrPosef P = loc.pose;
    if (const auto& c = vr::g_config; c.devHeadSwayM > 0 || c.devHeadSwayDeg > 0) {  // dev: simulated head motion
        const double t = (double)time * 1e-9, w = 6.283185307 / (c.devHeadSwayPeriod > 0.1f ? c.devHeadSwayPeriod : 4.f);
        P.position.x += c.devHeadSwayM * (float)sin(w * t);
        P.position.y += 0.5f * c.devHeadSwayM * (float)sin(w * t * 0.7 + 1.0);
        P.position.z += 0.3f * c.devHeadSwayM * (float)cos(w * t * 0.5);
        const float yaw = c.devHeadSwayDeg * 0.01745329f * (float)sin(w * t * 0.8 + 0.5);
        const float pitch = 0.5f * c.devHeadSwayDeg * 0.01745329f * (float)sin(w * t * 1.3);
        const float qy[4] = {0, sinf(yaw / 2), 0, cosf(yaw / 2)}, qx[4] = {sinf(pitch / 2), 0, 0, cosf(pitch / 2)};
        float q0[4] = {P.orientation.x, P.orientation.y, P.orientation.z, P.orientation.w}, q1[4], q2[4];
        vrs::QuatMul(qy, qx, q1);
        vrs::QuatMul(q1, q0, q2);
        P.orientation = {q2[0], q2[1], q2[2], q2[3]};
        static bool s_logged = false;
        if (!s_logged) {
            s_logged = true;
            LOG("Dev: simulated head sway %.3f m, %.1f deg, period %.1f s", c.devHeadSwayM, c.devHeadSwayDeg, c.devHeadSwayPeriod);
        }
    }
    if (const float hy = vr::g_config.devHeadYawDeg; hy != 0.f) {   // dev: fixed head yaw
        const float yaw = hy * 0.01745329f;
        const float qy[4] = {0, sinf(yaw / 2), 0, cosf(yaw / 2)};
        float q0[4] = {P.orientation.x, P.orientation.y, P.orientation.z, P.orientation.w}, q2[4];
        vrs::QuatMul(qy, q0, q2);
        P.orientation = {q2[0], q2[1], q2[2], q2[3]};
    }
    h.abs.q[0] = P.orientation.x; h.abs.q[1] = P.orientation.y; h.abs.q[2] = P.orientation.z; h.abs.q[3] = P.orientation.w;
    h.abs.p[0] = P.position.x; h.abs.p[1] = P.position.y; h.abs.p[2] = P.position.z;
    float inv[4];
    vrs::QuatConj(g_recYawQ, inv);
    vrs::QuatMul(inv, h.abs.q, h.rel.q);
    float d[3] = {h.abs.p[0] - g_recPos[0], h.abs.p[1] - g_recPos[1], h.abs.p[2] - g_recPos[2]};
    vrs::QuatRotate(inv, d, h.rel.p);
    h.gazeValid = LocateGaze(time, h.gazeDir);
    for (int hnd = 0; hnd < 2; ++hnd) {
        XrPosef cp;
        if (!LocateAim(hnd, time, &cp)) continue;
        vrs::Pose& ab = h.ctrlAbs[hnd];
        ab.q[0] = cp.orientation.x; ab.q[1] = cp.orientation.y; ab.q[2] = cp.orientation.z; ab.q[3] = cp.orientation.w;
        ab.p[0] = cp.position.x; ab.p[1] = cp.position.y; ab.p[2] = cp.position.z;
        vrs::QuatMul(inv, ab.q, h.ctrlRel[hnd].q);
        const float dc[3] = {ab.p[0] - g_recPos[0], ab.p[1] - g_recPos[1], ab.p[2] - g_recPos[2]};
        vrs::QuatRotate(inv, dc, h.ctrlRel[hnd].p);
        h.ctrlValid[hnd] = true;
    }
    h.valid = true;
    vrs::PublishHead(h);
}


// ---------------------------------------------------------------------------
// In-headset settings menu (vrkit, D3D12 backend): a head-locked quad layer drawn on top while open.
// ---------------------------------------------------------------------------
XrSwapchain g_menuSwap = XR_NULL_HANDLE;
std::vector<XrSwapchainImageD3D12KHR> g_menuImages;
ID3D12CommandAllocator* g_menuAlloc[3] = {};
ID3D12GraphicsCommandList* g_menuList = nullptr;
ID3D12Fence* g_menuFence = nullptr;
HANDLE g_menuEvent = nullptr;
uint64_t g_menuFenceValue = 0;
uint64_t g_menuAllocFence[3] = {};
int g_menuFrame = 0;
bool g_menuReady = false;
bool g_menuFailed = false;
bool g_menuVisible = false;
bool g_menuShot = false;      // xrshot taken this frame: also save the menu image
void SaveXrImage(ID3D12Resource* img, UINT slice = 0, D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_RENDER_TARGET,
                 const wchar_t* tag = nullptr);
XrCompositionLayerQuad g_menuQuad{XR_TYPE_COMPOSITION_LAYER_QUAD};
uint64_t g_xrFramesThisSecond = 0, g_xrFps = 0;
ULONGLONG g_xrFpsTick = 0;

void DestroyMenu() {
    StopSubmit();
    if (g_menuSwap) xrDestroySwapchain(g_menuSwap);
    g_menuSwap = XR_NULL_HANDLE;
    g_menuImages.clear();
}

bool EnsureMenu() {
    if (g_menuFailed) return false;
    if (!g_menuReady) {
        if (!menu_options::Init(g_device, 3)) { g_menuFailed = true; return false; }
        for (auto& a : g_menuAlloc)
            if (FAILED(g_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a)))) { g_menuFailed = true; return false; }
        if (FAILED(g_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_menuAlloc[0], nullptr, IID_PPV_ARGS(&g_menuList))) ||
            FAILED(g_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_menuFence)))) { g_menuFailed = true; return false; }
        g_menuList->Close();
        g_menuEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        g_menuReady = true;
    }
    return true;
}

bool EnsureMenuSwapchain() {
    if (g_menuSwap) return true;
    XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    ci.usageFlags = XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT | XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
    ci.format = g_xrFormat == DXGI_FORMAT_R8G8B8A8_UNORM ? DXGI_FORMAT_R8G8B8A8_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    ci.sampleCount = 1;
    ci.width = vrkit::menu12::Width();
    ci.height = vrkit::menu12::Height();
    ci.faceCount = 1;
    ci.arraySize = 1;
    ci.mipCount = 1;
    if (!Check(xrCreateSwapchain(g_session, &ci, &g_menuSwap), "xrCreateSwapchain (menu)")) {
        g_menuSwap = XR_NULL_HANDLE;
        return false;
    }
    uint32_t n = 0;
    xrEnumerateSwapchainImages(g_menuSwap, 0, &n, nullptr);
    g_menuImages.assign(n, {XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR});
    xrEnumerateSwapchainImages(g_menuSwap, n, &n, reinterpret_cast<XrSwapchainImageBaseHeader*>(g_menuImages.data()));
    LOG("Menu swapchain created: %u x %u", ci.width, ci.height);
    return true;
}

// Once per OpenXR frame, before xrEndFrame. Returns the menu layer while the menu is open, else nullptr.
// HFW 0.36 (user): Debug "Save menu screenshots + settings": every page (and a second picture of long pages
// scrolled to the end) saved as <game>\hfwvr_menu_dump\NN_<page>[_2].bmp, while the menu stays open.
struct MenuDumpStep { int page, row; std::wstring name; };
std::vector<MenuDumpStep> g_dumpSteps;
size_t g_dumpIdx = 0;
int g_dumpWait = 0, g_dumpPage0 = 0, g_dumpRow0 = 0;
bool g_dumpActive = false;
void MenuDumpBegin() {
    using namespace vrkit::menu::core;
    g_dumpSteps.clear();
    auto pages = vrkit::Options::Get().Pages();
    for (int p = 0; p < PageCount() && p < (int)pages.size(); ++p) {
        std::wstring nm;
        for (char ch : pages[p]) nm += (ch == ' ' || ch == '(' || ch == ')') ? L'_' : (wchar_t)ch;
        wchar_t b[160];
        swprintf(b, 160, L"hfwvr_menu_dump\\%02d_%ls", p + 1, nm.c_str());
        g_dumpSteps.push_back({p, 0, b});
        const int rows = RowCount(p);
        if (rows > 11) g_dumpSteps.push_back({p, rows - 1, std::wstring(b) + L"_2"});
    }
    GetSelection(g_dumpPage0, g_dumpRow0);
    CreateDirectoryW((vr::g_gameDir + L"\\hfwvr_menu_dump").c_str(), nullptr);
    g_dumpIdx = 0;
    g_dumpWait = 0;
    g_dumpActive = !g_dumpSteps.empty();
    LOG("menu dump: %zu pictures", g_dumpSteps.size());
}

const XrCompositionLayerBaseHeader* MenuFrame() {
    bool dumpSave = false;
    if (g_dumpActive) {
        if (!vrkit::menu::core::IsOpen()) { g_dumpActive = false; LOG("menu dump: stopped (menu closed)"); }
        else {
            const MenuDumpStep& st = g_dumpSteps[g_dumpIdx];
            vrkit::menu::core::SetSelection(st.page, st.row);
            dumpSave = ++g_dumpWait >= 4;   // a few frames so the page (and its scrolling) has settled
        }
    }
    ULONGLONG now = GetTickCount64();
    ++g_xrFramesThisSecond;
    if (now - g_xrFpsTick >= 1000) { g_xrFps = g_xrFramesThisSecond; g_xrFramesThisSecond = 0; g_xrFpsTick = now; }
    g_menuVisible = false;
    hang_watch::Stage(20);
    if (g_menuReady) vrpad::menu::Frame();
    hang_watch::Stage(21);  // controller pages: live values, press-to-assign, game pad neutral while open
    hang_watch::Stage(22);
    if (!EnsureMenu() || !vrkit::menu12::Update()) {
        g_menuPlacer.Update(false, false, XrPosef{{0, 0, 0, 1}, {0, 0, 0}});  // re-anchor next time it opens
        return nullptr;
    }
    if (!EnsureMenuSwapchain()) return nullptr;
    int f = g_menuFrame;
    g_menuFrame = (g_menuFrame + 1) % 3;
    if (g_menuFence->GetCompletedValue() < g_menuAllocFence[f]) {
        g_menuFence->SetEventOnCompletion(g_menuAllocFence[f], g_menuEvent);
        WaitForSingleObject(g_menuEvent, 1000);
    }
    uint32_t idx = 0;
    XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    if (!Check(xrAcquireSwapchainImage(g_menuSwap, &ai, &idx), "xrAcquireSwapchainImage (menu)")) return nullptr;
    XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wi.timeout = XR_INFINITE_DURATION;
    bool ok = Check(xrWaitSwapchainImage(g_menuSwap, &wi), "xrWaitSwapchainImage (menu)");
    if (ok) {
        g_menuAlloc[f]->Reset();
        g_menuList->Reset(g_menuAlloc[f], nullptr);
        vrkit::menu12::Record(g_menuList);
        ID3D12Resource* img = g_menuImages[idx].texture;
        auto b0 = Transition(img, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_DEST);
        g_menuList->ResourceBarrier(1, &b0);
        g_menuList->CopyResource(img, vrkit::menu12::Texture());
        auto b1 = Transition(img, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_RENDER_TARGET);
        g_menuList->ResourceBarrier(1, &b1);
        g_menuList->Close();
        ID3D12CommandList* lists[] = {g_menuList};
        g_queue->ExecuteCommandLists(1, lists);
        g_queue->Signal(g_menuFence, ++g_menuFenceValue);
        g_menuAllocFence[f] = g_menuFenceValue;
        if (g_menuShot) SaveXrImage(img);
        if (dumpSave && g_dumpActive) {
            const std::wstring tag = L"@" + g_dumpSteps[g_dumpIdx].name;
            SaveXrImage(img, 0, D3D12_RESOURCE_STATE_RENDER_TARGET, tag.c_str());
            g_dumpWait = 0;
            if (++g_dumpIdx >= g_dumpSteps.size()) {
                g_dumpActive = false;
                vrkit::menu::core::SetSelection(g_dumpPage0, g_dumpRow0);
                LOG("menu dump: done (%zu pictures in hfwvr_menu_dump)", g_dumpSteps.size());
            }
        }
    }
    g_menuShot = false;
    XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    xrReleaseSwapchainImage(g_menuSwap, &ri);
    if (!ok) return nullptr;
    // World anchor: the panel stays where it opened (placed in front of the head at that moment); Head: follows.
    XrSpaceLocation hl{XR_TYPE_SPACE_LOCATION};
    const bool headOk = g_frameTime && XR_SUCCEEDED(xrLocateSpace(g_viewSpace, g_localSpace, g_frameTime, &hl)) &&
                        (hl.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT);
    g_menuPlacer.Update(true, headOk, hl.pose);
    g_menuQuad = {XR_TYPE_COMPOSITION_LAYER_QUAD};
    g_menuQuad.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    g_menuQuad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    g_menuQuad.subImage.swapchain = g_menuSwap;
    g_menuQuad.subImage.imageRect = {{0, 0}, {(int32_t)vrkit::menu12::Width(), (int32_t)vrkit::menu12::Height()}};
    g_menuPlacer.Apply(menu_options::Placement(), g_localSpace, g_viewSpace, vrkit::menu12::Width(),
                       vrkit::menu12::Height(), g_menuQuad);
    g_menuVisible = true;
    return reinterpret_cast<const XrCompositionLayerBaseHeader*>(&g_menuQuad);
}

// ---------------------------------------------------------------------------
// HUD layer (hud_layer.cpp redirects the game's UI composite into its own texture): copied into an OpenXR swapchain
// once per OpenXR frame and shown as a quad, head-locked in the head-tracked views, on the screen otherwise.
// ---------------------------------------------------------------------------
XrSwapchain g_hudSwap = XR_NULL_HANDLE;
std::vector<XrSwapchainImageD3D12KHR> g_hudImages;
uint32_t g_hudSwapW = 0, g_hudSwapH = 0;
ID3D12CommandAllocator* g_hudAlloc[3] = {};
ID3D12GraphicsCommandList* g_hudList = nullptr;
ID3D12Fence* g_hudFence = nullptr;
HANDLE g_hudEvent = nullptr;
uint64_t g_hudFenceValue = 0;
uint64_t g_hudAllocFence[3] = {};
int g_hudFrame = 0;
XrCompositionLayerQuad g_hudQuad{XR_TYPE_COMPOSITION_LAYER_QUAD};
bool g_hudLogged = false;

void DestroyHudSwapchain() {
    StopSubmit();
    if (g_hudSwap) xrDestroySwapchain(g_hudSwap);
    g_hudSwap = XR_NULL_HANDLE;
    g_hudImages.clear();
    g_hudSwapW = g_hudSwapH = 0;
}

// onScreen: draw the HUD over the theater screen (same pose and size) instead of head-locked.
// ---- Full-screen fades in the HUD (user, Oct 28: at the start of a new game the opening 3D scene was covered by a
// HUD-sized black box). The game fades with a uniform overlay in its UI image; flat that covers the screen, in VR the
// head-locked HUD panel turns into a black rectangle. A 16 x 9 grid of HUD pixels is read back each frame (3 frames
// late); while nearly all samples are the same dark, non-transparent colour, the HUD layer is not shown.
constexpr int kProbeX = 16, kProbeY = 9, kProbeN = kProbeX * kProbeY, kProbeStride = 512;
ID3D12Resource* g_probeBuf = nullptr;
uint8_t* g_probeMap = nullptr;
bool g_probeValid[3] = {};
int g_fadeRun = 0, g_clearRun = 0, g_fadeLogs = 0;
bool g_hudFade = false;
// HFWVR head aim: the bow's crosshair (an X with a centre dot) in a small patch at the HUD centre (test 048 shots)
constexpr UINT kCrossMax = 128, kCrossPitch = 512;  // user Nov 23 (4368 x 3632): the crosshair outgrew a 64 px patch
ID3D12Resource* g_crossBuf = nullptr;
uint8_t* g_crossMap = nullptr;
UINT g_crossSize[3] = {};
std::atomic<bool> g_crosshair{false};
int g_crossOn = 0, g_crossOff = 0;
ULONGLONG g_hudFadeSince = 0;  // HFWVR: a "fade" that lasts is a full-screen menu (title screen) -> theater screen
std::atomic<bool> g_hudMovie{false};
int g_movieRun = 0, g_movieClear = 0;

// Called with slot f's previous readback complete (its fence waited); returns whether to show the HUD this frame.
void ProbeResult(int f) {
    if (!g_probeMap || !g_probeValid[f]) return;
    const uint8_t* base = g_probeMap + (size_t)f * kProbeN * kProbeStride;
    int hist[4][32] = {};
    for (int i = 0; i < kProbeN; ++i)
        for (int c = 0; c < 4; ++c) ++hist[c][base[i * kProbeStride + c] >> 3];
    int mode[4];
    for (int c = 0; c < 4; ++c) {
        int best = 0;
        for (int b = 1; b < 32; ++b)
            if (hist[c][b] > hist[c][best]) best = b;
        mode[c] = best;
    }
    int same = 0;
    for (int i = 0; i < kProbeN; ++i) {
        const uint8_t* px = base + i * kProbeStride;
        bool ok = true;
        for (int c = 0; c < 4; ++c) ok = ok && std::abs((px[c] >> 3) - mode[c]) <= 1;
        same += ok;
    }
    if (vr::g_config.verboseLog) {  // dev: what the HUD image holds (opening cinematic investigation)
        static int s_n = 0;
        if (++s_n % 45 == 0) {
            int opaqueDark = 0, clear = 0, opaque = 0;
            for (int i = 0; i < kProbeN; ++i) {
                const uint8_t* px = base + i * kProbeStride;
                if (px[3] < 16) ++clear;
                if (px[3] > 200) ++opaque;
                if (px[3] > 128 && px[0] < 50 && px[1] < 50 && px[2] < 50) ++opaqueDark;
            }
            char rows[kProbeY][kProbeX + 1];
            for (int y = 0; y < kProbeY; ++y) {
                for (int x = 0; x < kProbeX; ++x) {
                    const uint8_t* px = base + (y * kProbeX + x) * kProbeStride;
                    const int lum = (px[0] + px[1] + px[2]) / 3;
                    rows[y][x] = px[3] < 16 ? '.' : px[3] < 128 ? (lum < 50 ? ':' : '+') : (lum < 50 ? '#' : lum < 160 ? 'o' : '@');
                }
                rows[y][kProbeX] = 0;
            }
            LOG("HUD probe: clear %d opaque %d opaque-dark %d of %d; mode rgba %d %d %d %d /31 (%d alike) | %s|%s|%s|%s|%s|%s|%s|%s|%s",
                clear, opaque, opaqueDark, kProbeN, mode[0], mode[1], mode[2], mode[3], same, rows[0], rows[1], rows[2], rows[3],
                rows[4], rows[5], rows[6], rows[7], rows[8]);
        }
    }
    // Letterbox mask of the opening cinematic (user log Oct 29, 42-102 s): rows 0 and 8 clear, rows 1-7 opaque black.
    {
        int edgeClear = 0, midDark = 0;
        for (int i = 0; i < kProbeN; ++i) {
            const uint8_t* px = base + i * kProbeStride;
            const int row = i / kProbeX;
            if (row == 0 || row == kProbeY - 1) edgeClear += px[3] < 16;
            else midDark += px[3] > 200 && px[0] < 40 && px[1] < 40 && px[2] < 40;
        }
        const bool movie = edgeClear >= 2 * kProbeX * 9 / 10 && midDark >= (kProbeY - 2) * kProbeX * 85 / 100;
        g_movieRun = movie ? g_movieRun + 1 : 0;
        g_movieClear = movie ? 0 : g_movieClear + 1;
        const bool was = g_hudMovie;
        if (!was && g_movieRun >= 10) g_hudMovie = true;   // ~0.2 s at 45+ fps
        if (was && g_movieClear >= 10) g_hudMovie = false;
        if (was != g_hudMovie.load())
            LOG("HUD: letterboxed cinematic mask %s (edges clear %d / %d, middle dark %d / %d)",
                g_hudMovie ? "seen: flat screen, no HUD panel" : "gone: back to normal", edgeClear, 2 * kProbeX, midDark,
                (kProbeY - 2) * kProbeX);
    }
    const bool dark = mode[0] <= 5 && mode[1] <= 5 && mode[2] <= 5;  // < ~0.2
    const bool fade = same >= kProbeN * 9 / 10 && mode[3] >= 4 && dark;  // alpha > ~0.12
    g_fadeRun = fade ? g_fadeRun + 1 : 0;
    g_clearRun = fade ? 0 : g_clearRun + 1;
    const bool was = g_hudFade;
    if (!g_hudFade && g_fadeRun >= 3) g_hudFade = true, g_hudFadeSince = GetTickCount64();
    if (g_hudFade && g_clearRun >= 2) g_hudFade = false;
    if (was != g_hudFade && g_fadeLogs++ < 200)
        LOG("HUD: %s (%d of %d samples alike, alpha ~%d / 31)", g_hudFade ? "full-screen fade overlay, panel hidden"
                                                                    : "fade overlay gone, panel shown", same, kProbeN, mode[3]);
}

void ProbeRecord(ID3D12GraphicsCommandList* cl, ID3D12Resource* tex, uint32_t w, uint32_t h, int f) {
    if (!g_probeBuf) {
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_READBACK};
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = (UINT64)3 * kProbeN * kProbeStride;
        rd.Height = rd.DepthOrArraySize = rd.MipLevels = 1;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(g_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                     IID_PPV_ARGS(&g_probeBuf))))
            return;
        D3D12_RANGE rr{0, (SIZE_T)rd.Width};
        void* p = nullptr;
        if (FAILED(g_probeBuf->Map(0, &rr, &p))) return;
        g_probeMap = static_cast<uint8_t*>(p);
    }
    if (!g_probeMap) return;
    const DXGI_FORMAT fmt = tex->GetDesc().Format;
    if (fmt != DXGI_FORMAT_R8G8B8A8_TYPELESS && fmt != DXGI_FORMAT_R8G8B8A8_UNORM) return;
    D3D12_TEXTURE_COPY_LOCATION src{tex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    src.SubresourceIndex = 0;
    D3D12_TEXTURE_COPY_LOCATION dst{g_probeBuf, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    dst.PlacedFootprint.Footprint = {fmt, 1, 1, 1, 256};
    for (int y = 0; y < kProbeY; ++y)
        for (int x = 0; x < kProbeX; ++x) {
            const UINT px = (UINT)((x + 0.5f) * w / kProbeX), py = (UINT)((y + 0.5f) * h / kProbeY);
            D3D12_BOX box{px, py, 0, px + 1, py + 1, 1};
            dst.PlacedFootprint.Offset = ((UINT64)f * kProbeN + y * kProbeX + x) * kProbeStride;
            cl->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
        }
    g_probeValid[f] = true;
    // crosshair patch (head aim)
    if (!g_crossBuf) {
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_READBACK};
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = (UINT64)3 * kCrossMax * kCrossPitch;
        rd.Height = rd.DepthOrArraySize = rd.MipLevels = 1;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (SUCCEEDED(g_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                        IID_PPV_ARGS(&g_crossBuf)))) {
            void* p = nullptr;
            D3D12_RANGE rr{0, (SIZE_T)rd.Width};
            if (SUCCEEDED(g_crossBuf->Map(0, &rr, &p))) g_crossMap = static_cast<uint8_t*>(p);
        }
    }
    if (g_crossMap && w > 128 && h > 128) {
        UINT n = (UINT)(h * 0.035f);
        n = n < 32 ? 32 : n > kCrossMax ? kCrossMax : n;
        const UINT x0 = w / 2 - n / 2, y0 = h / 2 - n / 2;
        D3D12_BOX box{x0, y0, 0, x0 + n, y0 + n, 1};
        D3D12_TEXTURE_COPY_LOCATION cd{g_crossBuf, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
        cd.PlacedFootprint.Footprint = {fmt, n, n, 1, kCrossPitch};
        cd.PlacedFootprint.Offset = (UINT64)f * kCrossMax * kCrossPitch;
        cl->CopyTextureRegion(&cd, 0, 0, 0, &src, &box);
        g_crossSize[f] = n;
    }
}

// HFWVR (user Nov 24): dialogue scenes draw letterbox bars as UI - in VR a head-locked panel with black bars at the top
// and bottom. One pixel column near the left edge is read back; opaque near-black runs from the top and bottom of
// similar height with a clear middle = bars -> hud::SetBarKey (the bars are keyed out of the VR HUD image).
ID3D12Resource* g_barBuf = nullptr;
uint8_t* g_barMap = nullptr;
UINT g_barH[3] = {};
constexpr UINT kBarMaxH = 8192, kBarPitch = 256;
int g_barOn = 0, g_barOff = 0;
bool g_barsKeyed = false;

void BarRecord(ID3D12GraphicsCommandList* cl, ID3D12Resource* tex, uint32_t w, uint32_t h, int f) {
    g_barH[f] = 0;
    if (h > kBarMaxH || w < 64) return;
    if (!g_barBuf) {
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_READBACK};
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = (UINT64)3 * kBarMaxH * kBarPitch;
        rd.Height = rd.DepthOrArraySize = rd.MipLevels = 1;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(g_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                     IID_PPV_ARGS(&g_barBuf))))
            return;
        void* p = nullptr;
        D3D12_RANGE rr{0, (SIZE_T)rd.Width};
        if (FAILED(g_barBuf->Map(0, &rr, &p))) return;
        g_barMap = static_cast<uint8_t*>(p);
    }
    if (!g_barMap) return;
    const DXGI_FORMAT fmt = tex->GetDesc().Format;
    if (fmt != DXGI_FORMAT_R8G8B8A8_TYPELESS && fmt != DXGI_FORMAT_R8G8B8A8_UNORM) return;
    D3D12_TEXTURE_COPY_LOCATION src{tex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    src.SubresourceIndex = 0;
    D3D12_TEXTURE_COPY_LOCATION dst{g_barBuf, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    dst.PlacedFootprint.Footprint = {fmt, 1, h, 1, kBarPitch};
    dst.PlacedFootprint.Offset = (UINT64)f * kBarMaxH * kBarPitch;
    const UINT x = w * 3 / 100;
    D3D12_BOX box{x, 0, 0, x + 1, h, 1};
    cl->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
    g_barH[f] = h;
}

void BarResult(int f) {
    const UINT h = g_barH[f];
    if (!g_barMap || !h) return;
    const uint8_t* b = g_barMap + (size_t)f * kBarMaxH * kBarPitch;
    auto bar = [&](UINT y) { const uint8_t* p = b + (size_t)y * kBarPitch; return p[3] > 200 && p[0] < 24 && p[1] < 24 && p[2] < 24; };
    UINT top = 0, bot = 0;
    while (top < h && bar(top)) ++top;
    while (bot < h && bar(h - 1 - bot)) ++bot;
    UINT clear = 0, mid = 0;
    for (UINT y = top + h / 50; y + h / 50 < h - bot; ++y, ++mid) clear += b[(size_t)y * kBarPitch + 3] < 16;
    const bool bars = top >= h * 4 / 100 && bot >= h * 4 / 100 && top < h / 3 && bot < h / 3 &&
                      (top > bot ? top - bot : bot - top) <= h * 3 / 100 + 2 && mid && clear >= mid * 8 / 10;
    g_barOn = bars ? g_barOn + 1 : 0;
    g_barOff = bars ? 0 : g_barOff + 1;
    if (!g_barsKeyed && g_barOn >= 8) {
        g_barsKeyed = true;
        hud::SetBarKey(top + 1, h - bot - 1);
        LOG("HUD: letterbox bars in the UI (top %u, bottom %u of %u rows) -> keyed out of the VR HUD", top, bot, h);
    } else if (g_barsKeyed && bars) {
        hud::SetBarKey(top + 1, h - bot - 1);  // follow the bar height (animated in / out)
    } else if (g_barsKeyed && g_barOff >= 8) {
        g_barsKeyed = false;
        hud::SetBarKey(0, 0);
        LOG("HUD: letterbox bars gone");
    }
}

void CrossResult(int f) {
    const UINT n = g_crossSize[f];
    if (!g_crossMap || !n) return;
    const uint8_t* b = g_crossMap + (size_t)f * kCrossMax * kCrossPitch;
    int lit = 0, centre = 0;
    for (UINT y = 0; y < n; ++y)
        for (UINT x = 0; x < n; ++x) {
            const uint8_t a = b[y * kCrossPitch + x * 4 + 3];
            if (a > 100) {
                ++lit;
                if (x + 3 >= n / 2 && x <= n / 2 + 3 && y + 3 >= n / 2 && y <= n / 2 + 3) ++centre;
            }
        }
    // User Nov 25: head aim back to the build 19 rule (the sneak / crosshair changes of builds 20-22 are reverted).
    const bool seen = centre >= 1 && lit >= 12 && lit <= (int)(n * n * 45 / 100) && !g_hudFade;
    g_crossOn = seen ? g_crossOn + 1 : 0;
    g_crossOff = seen ? 0 : g_crossOff + 1;
    const bool was = g_crosshair.load();
    if (!was && g_crossOn >= 3) g_crosshair = true;
    if (was && g_crossOff >= 4) g_crosshair = false;
    if (was != g_crosshair.load()) LOG("HUD: crosshair %s (%d lit pixels, %d at the centre, patch %u px)", g_crosshair ? "seen" : "gone", lit, centre, n);
}

// Placement changes of the HUD layer (dev log for the menu-page flicker): -1 none, 0 on the theater screen,
// 1 head-locked (mono head-tracked), 2 head-locked (native stereo).
void NoteHudPlacement(int p) {
    static int s_last = -3, s_logs = 0;
    static ULONGLONG s_since = 0;
    if (p == s_last) return;
    const ULONGLONG now = GetTickCount64();
    if (s_logs++ < 400)
        LOG("HUD placement: %s -> %s after %llu ms", s_last == -1 ? "none" : s_last == 0 ? "screen" : s_last == 1 ? "head (mono)" : s_last == 2 ? "head (native)" : "start",
            p == -1 ? "none" : p == 0 ? "screen" : p == 1 ? "head (mono)" : "head (native)", s_since ? now - s_since : 0ull);
    s_last = p;
    s_since = now;
}

const XrCompositionLayerBaseHeader* HudFrame(bool onScreen, float screenW, float screenH) {
    if (!vr::g_config.hudLayer || !hud::Active() || !hud::Texture()) {
        if (g_hudMovie.exchange(false)) LOG("HUD: letterboxed cinematic mode ended (no HUD image)");
        g_movieRun = 0;
        NoteHudPlacement(-1);
        return nullptr;
    }
    NoteHudPlacement(onScreen ? 0 : stereo_render::NativeActive() ? 2 : 1);
    const uint32_t w = hud::Width(), h = hud::Height();
    if (!w || !h) return nullptr;
    if (!g_hudList) {
        for (auto& a : g_hudAlloc)
            if (FAILED(g_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a)))) return nullptr;
        if (FAILED(g_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_hudAlloc[0], nullptr, IID_PPV_ARGS(&g_hudList))) ||
            FAILED(g_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_hudFence))))
            return nullptr;
        g_hudList->Close();
        g_hudEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    }
    if (g_hudSwap && (g_hudSwapW != w || g_hudSwapH != h)) DestroyHudSwapchain();
    if (!g_hudSwap) {
        XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
        ci.usageFlags = XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT | XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
        ci.format = g_xrFormat == DXGI_FORMAT_R8G8B8A8_UNORM ? DXGI_FORMAT_R8G8B8A8_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
        ci.sampleCount = 1;
        ci.width = w;
        ci.height = h;
        ci.faceCount = 1;
        ci.arraySize = 1;
        ci.mipCount = 1;
        if (!Check(xrCreateSwapchain(g_session, &ci, &g_hudSwap), "xrCreateSwapchain (HUD)")) {
            g_hudSwap = XR_NULL_HANDLE;
            return nullptr;
        }
        uint32_t n = 0;
        xrEnumerateSwapchainImages(g_hudSwap, 0, &n, nullptr);
        g_hudImages.assign(n, {XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR});
        xrEnumerateSwapchainImages(g_hudSwap, n, &n, reinterpret_cast<XrSwapchainImageBaseHeader*>(g_hudImages.data()));
        g_hudSwapW = w;
        g_hudSwapH = h;
        LOG("HUD swapchain created: %u x %u", w, h);
    }
    int f = g_hudFrame;
    g_hudFrame = (g_hudFrame + 1) % 3;
    if (g_hudFence->GetCompletedValue() < g_hudAllocFence[f]) {
        g_hudFence->SetEventOnCompletion(g_hudAllocFence[f], g_hudEvent);
        WaitForSingleObject(g_hudEvent, 1000);
    }
    uint32_t idx = 0;
    XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    if (!Check(xrAcquireSwapchainImage(g_hudSwap, &ai, &idx), "xrAcquireSwapchainImage (HUD)")) return nullptr;
    XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wi.timeout = XR_INFINITE_DURATION;
    bool ok = Check(xrWaitSwapchainImage(g_hudSwap, &wi), "xrWaitSwapchainImage (HUD)");
    if (ok) {
        ProbeResult(f);
        BarResult(f);
        CrossResult(f);
        g_hudAlloc[f]->Reset();
        g_hudList->Reset(g_hudAlloc[f], nullptr);
        ProbeRecord(g_hudList, hud::RawTexture(), w, h, f);
        BarRecord(g_hudList, hud::RawTexture(), w, h, f);
        ID3D12Resource* img = g_hudImages[idx].texture;
        auto b0 = Transition(img, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_DEST);
        g_hudList->ResourceBarrier(1, &b0);
        g_hudList->CopyResource(img, hud::Texture());
        auto b1 = Transition(img, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_RENDER_TARGET);
        g_hudList->ResourceBarrier(1, &b1);
        g_hudList->Close();
        ID3D12CommandList* lists[] = {g_hudList};
        g_queue->ExecuteCommandLists(1, lists);
        g_queue->Signal(g_hudFence, ++g_hudFenceValue);
        g_hudAllocFence[f] = g_hudFenceValue;
        if (g_menuShot) SaveXrImage(img);
    }
    XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    xrReleaseSwapchainImage(g_hudSwap, &ri);
    // HFWVR (user, Nov 22: title screen black in the headset): an opaque dark full-screen UI that stays for more than
    // 1.5 s is a menu (title screen), not a fade: show it on the theater screen (world-locked, readable size).
    if (ok && g_hudFade && !onScreen && GetTickCount64() - g_hudFadeSince > 1500) {
        onScreen = true;
        screenW = vr::g_config.screenWidth;
        screenH = screenW * (float)h / (float)(w ? w : 1);
        static int s_n = 0;
        if (s_n++ < 20 && (s_n == 1 || GetTickCount64() - g_hudFadeSince < 1600)) LOG("HUD: lasting full-screen UI -> shown on the screen");
    }
    if (!ok || (g_hudFade && !onScreen) || g_hudMovie) return nullptr;  // on the theater screen a fade looks as it does flat
    const auto& c = vr::g_config;
    g_hudQuad = {XR_TYPE_COMPOSITION_LAYER_QUAD};
    g_hudQuad.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    g_hudQuad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    g_hudQuad.subImage.swapchain = g_hudSwap;
    g_hudQuad.subImage.imageRect = {{0, 0}, {(int32_t)w, (int32_t)h}};
    if (onScreen) {
        g_hudQuad.space = g_localSpace;
        g_hudQuad.pose = g_screenPose;
        g_hudQuad.size = {screenW, screenH};
    } else if (c.hudAnchor == 1 && !hfw_aim::HudAimLock()) {
        // (user Nov 23: with HudAnchor World the bow's crosshair stayed in the room while head aim turned the game
        // camera with the head; while aiming with HeadInCamera the HUD is head-locked - next branches)
        // fixed in the room: in front of the recentered head position / yaw
        const float s = g_recYawQ[1], co = g_recYawQ[3];
        const float yawSin = 2 * s * co, yawCos = co * co - s * s;  // yaw from the half-angle quaternion
        g_hudQuad.space = g_localSpace;
        g_hudQuad.pose.orientation = {g_recYawQ[0], g_recYawQ[1], g_recYawQ[2], g_recYawQ[3]};
        g_hudQuad.pose.position = {g_recPos[0] - c.hudDistance * yawSin, g_recPos[1] + c.hudHeight,
                                   g_recPos[2] - c.hudDistance * yawCos};
        g_hudQuad.size = {c.hudWidth, c.hudWidth * (float)h / (float)w};
    } else if (false && aim::Active()) {  // HFW: head aim undoes its own offset in the camera hook (hfw_cam UndoAim)
        // HFWVR head aim (user Nov 22: the crosshair moved against the head): while aiming, the HUD image is the game
        // camera's view, and the game camera lags / differs from the head -> place the panel along the GAME camera
        // (local space): orientation = recenter yaw * S D^T S (D: aim.cpp render offset), so the crosshair sits on the
        // real aim point in the world.
        float D[3][3], A[3][3];
        aim::RenderOffset(D);
        const float sg[3] = {1, 1, -1};
        for (int i = 0; i < 3; ++i)
            for (int j = 0; j < 3; ++j) A[i][j] = sg[i] * sg[j] * D[j][i];
        float q[4];  // matrix -> quaternion (x, y, z, w)
        const float tr = A[0][0] + A[1][1] + A[2][2];
        if (tr > 0) {
            const float k = 0.5f / sqrtf(tr + 1.f);
            q[3] = 0.25f / k, q[0] = (A[2][1] - A[1][2]) * k, q[1] = (A[0][2] - A[2][0]) * k, q[2] = (A[1][0] - A[0][1]) * k;
        } else if (A[0][0] > A[1][1] && A[0][0] > A[2][2]) {
            const float k = 2.f * sqrtf(1.f + A[0][0] - A[1][1] - A[2][2]);
            q[3] = (A[2][1] - A[1][2]) / k, q[0] = 0.25f * k, q[1] = (A[0][1] + A[1][0]) / k, q[2] = (A[0][2] + A[2][0]) / k;
        } else if (A[1][1] > A[2][2]) {
            const float k = 2.f * sqrtf(1.f + A[1][1] - A[0][0] - A[2][2]);
            q[3] = (A[0][2] - A[2][0]) / k, q[0] = (A[0][1] + A[1][0]) / k, q[1] = 0.25f * k, q[2] = (A[1][2] + A[2][1]) / k;
        } else {
            const float k = 2.f * sqrtf(1.f + A[2][2] - A[0][0] - A[1][1]);
            q[3] = (A[1][0] - A[0][1]) / k, q[0] = (A[0][2] + A[2][0]) / k, q[1] = (A[1][2] + A[2][1]) / k, q[2] = 0.25f * k;
        }
        float qw[4], off[3];
        vrs::QuatMul(g_recYawQ, q, qw);
        const float local[3] = {0, c.hudHeight, -c.hudDistance};
        vrs::QuatRotate(qw, local, off);
        const vrs::HeadSample hs = vrs::LatestHead();
        g_hudQuad.space = g_localSpace;
        g_hudQuad.pose.orientation = {qw[0], qw[1], qw[2], qw[3]};
        g_hudQuad.pose.position = {hs.abs.p[0] + off[0], hs.abs.p[1] + off[1], hs.abs.p[2] + off[2]};
        g_hudQuad.size = {c.hudWidth, c.hudWidth * (float)h / (float)w};
    } else {
        // aiming with HeadInCamera: the HUD centre (crosshair) exactly on the view axis = the game camera's aim ray
        const bool aimLock = hfw_aim::HudAimLock();
        static bool s_lockLog = false;
        if (aimLock != s_lockLog) { s_lockLog = aimLock; LOG("HUD: %s", aimLock ? "aim-locked (centred on the view, HudAimDistance)" : "back to its normal place"); }
        g_hudQuad.space = g_viewSpace;
        float dist = aimLock ? c.hudAimDistance : c.hudDistance;
        if (aimLock) if (const float hd = hfw_aim::CrosshairDistance(); hd > 0) dist = hd;   // 0.30: on the ray's hit
        if (aimLock && hfw_aim::ControllerAim()) {
            // HFW 0.23 (aim with the controller, 3DoF): the crosshair is the game camera's centre = the recentered forward
            // turned by the applied aim offsets (bearing right +, pitch up +). The panel goes on that ray, in front of the
            // head, so the crosshair lies where the right controller points.
            float ab = 0, ap = 0;
            hfw_aim::CrosshairOffsets(&ab, &ap);   // 0.28: incl. the orbit parallax
            const float yb = -ab * 0.01745329f * 0.5f, pp = ap * 0.01745329f * 0.5f;
            const float qy[4] = {0, sinf(yb), 0, cosf(yb)}, qx[4] = {sinf(pp), 0, 0, cosf(pp)};
            float q1[4], q2[4], off[3];
            vrs::QuatMul(qy, qx, q1);
            vrs::QuatMul(g_recYawQ, q1, q2);
            const float fwd[3] = {0, 0, -dist};
            vrs::QuatRotate(q2, fwd, off);
            const vrs::HeadSample hs = vrs::LatestHead();
            const float width = c.hudWidth * (dist / (c.hudDistance > 0.1f ? c.hudDistance : 0.1f)) * c.hudAimSize;
            g_hudQuad.space = g_localSpace;
            g_hudQuad.pose.orientation = {q2[0], q2[1], q2[2], q2[3]};
            g_hudQuad.pose.position = {hs.abs.p[0] + off[0], hs.abs.p[1] + off[1], hs.abs.p[2] + off[2]};
            g_hudQuad.size = {width, width * (float)h / (float)w};
        } else {
        const float width = aimLock ? c.hudWidth * (dist / (c.hudDistance > 0.1f ? c.hudDistance : 0.1f)) * c.hudAimSize : c.hudWidth;
        g_hudQuad.pose = {{0, 0, 0, 1}, {0, aimLock ? 0.f : c.hudHeight, -dist}};
        if (aimLock) {
            // 0.28: head aim - the view centre is the wanted direction; the crosshair goes where the game's ray (from
            // its orbited camera) meets targets AimConvergeDistance away = slightly toward the base direction
            float ab = 0, ap = 0, cb = 0, cp = 0;
            hfw_aim::AppliedOffsets(&ab, &ap);
            hfw_aim::CrosshairOffsets(&cb, &cp);
            const float yb = -(cb - ab) * 0.01745329f * 0.5f, pp = (cp - ap) * 0.01745329f * 0.5f;
            const float qy[4] = {0, sinf(yb), 0, cosf(yb)}, qx[4] = {sinf(pp), 0, 0, cosf(pp)};
            float q1[4], off[3];
            vrs::QuatMul(qy, qx, q1);
            const float fwd[3] = {0, 0, -dist};
            vrs::QuatRotate(q1, fwd, off);
            g_hudQuad.pose = {{q1[0], q1[1], q1[2], q1[3]}, {off[0], off[1], off[2]}};
        }
        g_hudQuad.size = {width, width * (float)h / (float)w};
        }
    }
    if (!g_hudLogged) {
        g_hudLogged = true;
        LOG("HUD layer shown (%s)", onScreen ? "on the screen" : "head-locked panel");
    }
    return reinterpret_cast<const XrCompositionLayerBaseHeader*>(&g_hudQuad);
}

// Dev: <game>\hfwvr_xrshot.trigger saves the next submitted OpenXR image (both eyes) as xrshot_N.bmp (half size).
int g_xrShotCount = 0;

// The trigger may hold a number: a burst of that many consecutive frames (dev: frame warp, drawn vs rebuilt eye).
int g_shotBurst = 0;
int g_shotStep = 1, g_shotPhase = 0;   // HFW dev: "N S" = N shots, one every S frames (arrow flight capture)
std::atomic<ULONGLONG> g_shotAt{0};  // menu button: a burst due at this tick count
bool XrShotPending() {  // a shot will be taken at the end of this frame (not consumed)
    if (g_shotBurst > 0) return true;
    if (const ULONGLONG at = g_shotAt.load(); at && GetTickCount64() >= at) return true;
    return GetFileAttributesW((vr::g_gameDir + L"\\hfwvr_xrshot.trigger").c_str()) != INVALID_FILE_ATTRIBUTES;
}
bool XrShotRequested() {
    if (const ULONGLONG at = g_shotAt.load(); at && GetTickCount64() >= at) {
        g_shotAt = 0;
        g_shotBurst = 4;
        LOG("XR shot: burst of 4 from the menu button");
    }
    if (g_shotBurst > 0) {
        if (++g_shotPhase < g_shotStep) return false;
        g_shotPhase = 0;
        --g_shotBurst;
        return true;
    }
    static ULONGLONG next = 0;
    ULONGLONG now = GetTickCount64();
    if (now < next) return false;
    next = now + 250;
    const std::wstring trig = vr::g_gameDir + L"\\hfwvr_xrshot.trigger";
    if (GetFileAttributesW(trig.c_str()) == INVALID_FILE_ATTRIBUTES) return false;
    int n = 1, step = 1;
    if (FILE* f = _wfopen(trig.c_str(), L"r")) {
        const int got = fscanf_s(f, "%d %d", &n, &step);
        if (got < 1) n = 1;
        if (got < 2) step = 1;
        fclose(f);
    }
    DeleteFileW(trig.c_str());
    g_shotStep = std::clamp(step, 1, 30); g_shotPhase = 0;
    g_shotBurst = std::clamp(n, 1, 60) - 1;
    return true;
}

std::map<std::wstring, int> g_tagShotCount;
bool g_shotThisFrame = false;  // the lab already consumed this frame's shot request
void SaveXrImage(ID3D12Resource* img, UINT slice, D3D12_RESOURCE_STATES state, const wchar_t* tag) {
    D3D12_RESOURCE_DESC d = img->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT64 total = 0;
    if (slice >= d.DepthOrArraySize) slice = 0;
    g_device->GetCopyableFootprints(&d, slice, 1, 0, &fp, nullptr, nullptr, &total);
    fp.Offset = 0;
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = total;
    bd.Height = 1;
    bd.DepthOrArraySize = 1;
    bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* rb = nullptr;
    if (FAILED(g_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                 IID_PPV_ARGS(&rb)))) return;
    int f = g_frameIdx;
    g_frameIdx = (g_frameIdx + 1) % kFrames;
    if (g_fence->GetCompletedValue() < g_allocFence[f]) {
        g_fence->SetEventOnCompletion(g_allocFence[f], g_fenceEvent);
        WaitForSingleObject(g_fenceEvent, 1000);
    }
    g_alloc[f]->Reset();
    g_list->Reset(g_alloc[f], nullptr);
    auto b0 = Transition(img, state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    g_list->ResourceBarrier(1, &b0);
    D3D12_TEXTURE_COPY_LOCATION dst{rb, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    dst.PlacedFootprint = fp;
    D3D12_TEXTURE_COPY_LOCATION src{img, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    src.SubresourceIndex = slice;  // one mip: subresource = array slice
    g_list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    auto b1 = Transition(img, D3D12_RESOURCE_STATE_COPY_SOURCE, state);
    g_list->ResourceBarrier(1, &b1);
    g_list->Close();
    ID3D12CommandList* lists[] = {g_list};
    g_queue->ExecuteCommandLists(1, lists);
    g_queue->Signal(g_fence, ++g_fenceValue);
    g_allocFence[f] = g_fenceValue;
    g_fence->SetEventOnCompletion(g_fenceValue, g_fenceEvent);
    WaitForSingleObject(g_fenceEvent, 2000);

    uint8_t* data = nullptr;
    D3D12_RANGE r{0, (SIZE_T)total};
    if (SUCCEEDED(rb->Map(0, &r, reinterpret_cast<void**>(&data)))) {
        const uint32_t W = (uint32_t)d.Width / 2, H = d.Height / 2;
        const bool bgra = d.Format == DXGI_FORMAT_B8G8R8A8_UNORM || d.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ||
                          d.Format == DXGI_FORMAT_B8G8R8A8_TYPELESS;
        const uint32_t rowBytes = (W * 3 + 3) & ~3u;
        std::vector<uint8_t> bmp(54 + (size_t)rowBytes * H);
        auto put32 = [&](size_t o, uint32_t v) { memcpy(&bmp[o], &v, 4); };
        bmp[0] = 'B'; bmp[1] = 'M';
        put32(2, (uint32_t)bmp.size()); put32(10, 54); put32(14, 40); put32(18, W); put32(22, H);
        bmp[26] = 1; bmp[28] = 24; put32(34, rowBytes * H);
        for (uint32_t y = 0; y < H; ++y) {
            const uint8_t* srow = data + fp.Offset + (size_t)(y * 2) * fp.Footprint.RowPitch;
            uint8_t* drow = &bmp[54 + (size_t)(H - 1 - y) * rowBytes];
            for (uint32_t x = 0; x < W; ++x) {
                const uint8_t* px = srow + (size_t)x * 2 * 4;
                drow[x * 3 + 0] = bgra ? px[0] : px[2];
                drow[x * 3 + 1] = px[1];
                drow[x * 3 + 2] = bgra ? px[2] : px[0];
            }
        }
        rb->Unmap(0, nullptr);
        const int n = tag && *tag ? ++g_tagShotCount[tag] : ++g_xrShotCount;
        // HFW 0.36: tag "@relative\\name" = that exact file under the game folder (menu dump)
        const std::wstring path = tag && tag[0] == L'@' ? vr::g_gameDir + L"\\" + (tag + 1) + L".bmp"
                                                        : vr::g_gameDir + L"\\xrshot_" + (tag ? tag : L"") + std::to_wstring(n) + L".bmp";
        if (FILE* fo = _wfopen(path.c_str(), L"wb")) {
            fwrite(bmp.data(), 1, bmp.size(), fo);
            fclose(fo);
            LOG("XR shot saved: xrshot_%ls%d.bmp (%u x %u, format %d)", tag ? tag : L"", n, W, H, (int)d.Format);
        }
    }
    rb->Release();
}

// ---------------------------------------------------------------------------
// VRMode Native: the game renders two frames per tick (stereo_render), left eye then right eye, and presents each.
// One OpenXR frame spans both presents: the first opens it (wait/begin, acquire a double-wide image), each present
// is blitted into the half of the eye its camera was set up for, and the second present ends the frame.
// ---------------------------------------------------------------------------
struct NativeFrame {
    bool open = false;
    bool acquired = false;
    XrFrameState fs{XR_TYPE_FRAME_STATE};
    uint32_t idx = 0;
    int filled = 0;    // bit per eye
    int presents = 0;  // presents since the frame was opened
    uint32_t serial[2] = {0, 0};      // HFW dev: camera update serial each eye was paired with (lag check)
    uint64_t tag[2] = {0, 0};         // ...and its present tag
    XrCompositionLayerProjectionView views[2] = {{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW},
                                                 {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}};
};
NativeFrame g_nf;
XrCompositionLayerProjectionView g_heldView[2] = {{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW},
                                                  {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}};
uint64_t g_nativeFrames = 0;
std::atomic<int> g_lastPresentEye{-1};
uint64_t g_eyeMismatch = 0, g_eyeWaits = 0, g_eyeMissing = 0;

// Ends a pending native OpenXR frame without layers (leaving native mode, or the swapchain is about to be recreated
// between the two eyes: the frame's views would reference the destroyed swapchain).
void CloseNativeFrameEmpty() {
    if (!g_nf.open) return;
    if (g_nf.acquired) {
        XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        xrReleaseSwapchainImage(g_xrSwap, &ri);
    }
    XrFrameEndInfo ei{XR_TYPE_FRAME_END_INFO};
    ei.displayTime = g_nf.fs.predictedDisplayTime;
    ei.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    xrEndFrame(g_session, &ei);
    g_nf.open = false;
}

// HFW (user 0.20: eye alignment wrong after a Mono <-> Native switch): EVERY game present takes its rendered-frame
// queue entry here, whatever path shows it (native, mono, screen) - before, only the native path took them, so frames
// evaluated in mono piled up (8 queued) and native showed every image with the head pose of a frame 4 pairs older.
vrs::UsedSample g_presentFrame;
bool g_presentFrameValid = false;
int g_presentQueued = 0;
void TakePresentFrame() {
    g_presentFrameValid = vrs::PopRendered(&g_presentFrame, &g_presentQueued);
    if (g_presentQueued > 5) {  // can't be (the game has ~2-3 frames in flight): resynchronise on the newest
        int n = 0;
        vrs::UsedSample s;
        while (g_presentQueued > 3 && vrs::PopRendered(&s, &g_presentQueued)) { g_presentFrame = s; ++n; }
        static int s_logs = 0;
        if (s_logs++ < 10) LOG("Pose pairing: rendered-frame queue had %d extra entries - dropped", n);
    }
}

// Which camera update (pose, eye) the image in this backbuffer was rendered with.
bool PickPresentFrame(vrs::UsedSample& used, int& eye, bool& fresh) {
    const int lag = vr::g_config.poseLatencyFrames;
    const int nViews = 2;
    // HFW (user 0.19: judder on head motion): the frame this present shows = the oldest queued DLSS evaluate's camera
    // update (exact, whatever the GPU queue depth); the latency rule (PoseLatencyFrames) only without queued frames.
    int queued = 0;
    vrs::UsedSample fifo;
    if (g_presentFrameValid) { fifo = g_presentFrame; queued = g_presentQueued; }
    const bool haveFifo = vr::g_config.posePairing == 1 && g_presentFrameValid && fifo.eye >= 0 && fifo.eye < nViews;
    static long s_fifoUsed = 0, s_latUsed = 0, s_disagree = 0;
    static ULONGLONG s_nextPairLog = 0;
    bool haveUsed;
    if (haveFifo) {
        vrs::UsedSample lat;
        if (vrs::UsedForPresent(vrs::PresentCount(), lag, &lat) && (lat.eye != fifo.eye || lat.serial != fifo.serial)) ++s_disagree;
        used = fifo; haveUsed = true; ++s_fifoUsed;
    } else { haveUsed = vrs::UsedForPresent(vrs::PresentCount(), lag, &used); ++s_latUsed; }
    if (GetTickCount64() >= s_nextPairLog) {
        s_nextPairLog = GetTickCount64() + 20000;
        LOG("Pose pairing: %ld presents by the rendered-frame queue (%d queued now), %ld by the latency rule; the latency rule "
            "(lag %d) would have picked another frame in %ld", s_fifoUsed, queued, s_latUsed, lag, s_disagree);
    }
    fresh = haveUsed && used.eye >= 0 && used.eye < nViews && (haveFifo || used.presentTag + lag + 2 >= vrs::PresentCount());
    const int parityEye = ((stereo_render::CurrentPass() - lag) % nViews + nViews) % nViews;  // view rendered `lag` passes ago
    eye = fresh ? used.eye : parityEye;  // view index
    g_lastPresentEye = eye;
    if (fresh && !haveFifo && used.eye != parityEye) ++g_eyeMismatch;  // (the queue is exact; parity is the latency rule's guess)

    return haveUsed;
}

void RecordPair(uint32_t idx, const XrCompositionLayerProjectionView* v, uint64_t pair);   // HFW 0.32

void NativePresent(ID3D12Resource* bb, uint32_t eyeW, uint32_t eyeH) {
    NativeFrame& nf = g_nf;
    warp::Poll();
    // Which eye is in this backbuffer? The camera sample it was rendered with says so. The engine presents with a
    // pipeline delay of PoseLatencyFrames (1: the image presented on pass 1 was rendered by pass 0, the left eye),
    // so without a fresh sample (menus: no main-view camera update) the eye follows from the pass parity.
    vrs::UsedSample used;
    int eye = 0;
    bool fresh = false;
    const bool haveUsed = PickPresentFrame(used, eye, fresh);
    const int nViews = 2;

    // An OpenXR frame holds one game tick: left eye first, then right. Views without an open frame
    // are dropped. Frame warp: every present is a frame of its own (one eye drawn, the other held).
    const bool warp = stereo_render::WarpActive() && EnsureHeld();
    bool haveUsedDone = false;
    if (!nf.open && eye != 0 && !warp) {
        vrs::CountPresent();
        return;
    }
    if (!nf.open) {
        nf = NativeFrame{};
        XrFrameWaitInfo waitInfo{XR_TYPE_FRAME_WAIT_INFO};
        if (!Check(xrWaitFrame(g_session, &waitInfo, &nf.fs), "xrWaitFrame")) { vrs::CountPresent(); return; }
        XrFrameBeginInfo beginInfo{XR_TYPE_FRAME_BEGIN_INFO};
        if (!Check(xrBeginFrame(g_session, &beginInfo), "xrBeginFrame")) { vrs::CountPresent(); return; }
        nf.open = true;
        UpdateRecenter(nf.fs.predictedDisplayTime);
        PublishHeadSample(nf.fs.predictedDisplayTime);
        if (nf.fs.shouldRender) {
            XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
            if (Check(xrAcquireSwapchainImage(g_xrSwap, &ai, &nf.idx), "xrAcquireSwapchainImage")) {
                XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
                wi.timeout = XR_INFINITE_DURATION;
                nf.acquired = Check(xrWaitSwapchainImage(g_xrSwap, &wi), "xrWaitSwapchainImage");
                if (!nf.acquired) {
                    XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
                    xrReleaseSwapchainImage(g_xrSwap, &ri);
                }
            }
        }
    }

    // Warp lab (dev, Native stereo): the right eye shows its rebuild from the left eye, with the real right camera.
    const bool labOn = !warp && vr::g_config.warpLab && stereo_render::NativeActive() && EnsureHeld();
    if (nf.acquired && haveUsed && labOn && eye == 1 && g_heldValid[0]) {
        // lab 1: the real right camera; lab 2: the left camera moved by the eye separation, as frame warp does;
        // lab 3: frame warp's exact configuration (also the right eye's own image of the previous tick), against the
        // real right eye drawn this tick (saved as xrshot_real_N.bmp with each shot).
        const int lab = vr::g_config.warpLab;
        float off[3] = {0, 0, 0};
        const bool viaSep = lab >= 2;
        if (viaSep) {
            const vrs::HeadSample head = vrs::LatestHead();
            if (head.valid)
                for (int i = 0; i < 3; ++i) off[i] = (head.eye[1].p[i] - head.eye[0].p[i]) * vr::g_config.worldScale;
        }
        const bool own = lab == 3 && g_heldValid[1];
        warp::BeginPresent(1, fresh ? used.serial : 0);
        const bool shot = XrShotRequested();
        g_shotThisFrame = g_shotThisFrame || shot;
        if (shot) warp::RequestDump(1);  // this tick's right-eye depth, written with the rebuild
        if (ID3D12Resource* rebuilt = warp::Rebuild(0, g_held[0], own ? g_held[1] : nullptr, own, TypedFormat(g_interFmt), off, !viaSep)) {
            SetRebuiltSrv(rebuilt);
            RecordAndSubmit(bb, nf.idx, 1, lab == 3 ? 1 : -1);  // the real right eye (lab 3: also held for the next tick)
            if (lab == 3) {
                warp::Hold(1);
                g_heldValid[1] = true;
            }
            if (shot) SaveXrImage(g_xrImages[nf.idx].texture, 1, D3D12_RESOURCE_STATE_RENDER_TARGET, L"real_");
            RecordAndSubmit(nullptr, nf.idx, 1, -1, 2);
            if (shot) SaveXrImage(g_xrImages[nf.idx].texture, 1, D3D12_RESOURCE_STATE_RENDER_TARGET, L"reb_");
            XrCompositionLayerProjectionView& pv = nf.views[1];
            pv.pose.orientation = {used.abs.q[0], used.abs.q[1], used.abs.q[2], used.abs.q[3]};
            pv.pose.position = {used.abs.p[0], used.abs.p[1], used.abs.p[2]};
            pv.fov.angleLeft = -atanf(used.tanHalfH);
            pv.fov.angleRight = atanf(used.tanHalfH);
            pv.fov.angleUp = atanf(used.tanHalfV);
            pv.fov.angleDown = -atanf(used.tanHalfV);
            pv.subImage.swapchain = g_xrSwap;
            pv.subImage.imageRect = {{0, 0}, {(int32_t)eyeW, (int32_t)eyeH}};
            pv.subImage.imageArrayIndex = 1;
            nf.filled |= 2;
            haveUsedDone = true;
        }
    }
    if (nf.acquired && haveUsed && !haveUsedDone) {
        if (!warp && !labOn && vr::g_config.devCapture) warp::BeginPresent(eye, 0);  // dev dumps in plain Native
        RecordAndSubmit(bb, nf.idx, (uint32_t)eye, warp ? eye : labOn && eye == 0 ? 0 : -1);
        XrCompositionLayerProjectionView& pv = nf.views[eye];
        pv.pose.orientation = {used.abs.q[0], used.abs.q[1], used.abs.q[2], used.abs.q[3]};
        pv.pose.position = {used.abs.p[0], used.abs.p[1], used.abs.p[2]};
        pv.fov.angleLeft = -atanf(used.tanHalfH);
        pv.fov.angleRight = atanf(used.tanHalfH);
        pv.fov.angleUp = atanf(used.tanHalfV);
        pv.fov.angleDown = -atanf(used.tanHalfV);
        pv.subImage.swapchain = g_xrSwap;
        pv.subImage.imageRect = {{0, 0}, {(int32_t)eyeW, (int32_t)eyeH}};
        pv.subImage.imageArrayIndex = (uint32_t)eye;
        nf.filled |= 1 << eye;
        if (haveUsed) { nf.serial[eye] = used.serial; nf.tag[eye] = used.presentTag; }
        if (warp) {
            const int other = eye ^ 1;
            // The other eye of this tick: rebuilt from this image and depth, plus its own last image (warp.cpp), at
            // this pose moved by the eye separation. Without a rebuild: its last image, at the pose it was drawn with
            // (the compositor turns it).
            const vrs::HeadSample head = vrs::LatestHead();
            float sep[3] = {0, 0, 0};  // other eye - this eye, head space (meters)
            if (head.valid)
                for (int i = 0; i < 3; ++i) sep[i] = head.eye[other].p[i] - head.eye[eye].p[i];
            const float ws = vr::g_config.worldScale;
            const float camOff[3] = {sep[0] * ws, sep[1] * ws, sep[2] * ws};
            warp::BeginPresent(eye, fresh ? used.serial : 0);
            ID3D12Resource* rebuilt = head.valid ? warp::Rebuild(eye, g_inter, g_held[other], g_heldValid[other],
                                                                 TypedFormat(g_interFmt), camOff, false)
                                                 : nullptr;
            warp::Hold(eye);
            if (rebuilt) {
                SetRebuiltSrv(rebuilt);
                RecordAndSubmit(nullptr, nf.idx, (uint32_t)other, -1, 2);
                XrCompositionLayerProjectionView ov = pv;
                float R[3][3];
                vrs::QuatToMat3(used.abs.q, R);
                // world offset = R * sep (R column-vector rotation, as camera_hook)
                ov.pose.position.x += R[0][0] * sep[0] + R[0][1] * sep[1] + R[0][2] * sep[2];
                ov.pose.position.y += R[1][0] * sep[0] + R[1][1] * sep[1] + R[1][2] * sep[2];
                ov.pose.position.z += R[2][0] * sep[0] + R[2][1] * sep[1] + R[2][2] * sep[2];
                ov.subImage.imageArrayIndex = (uint32_t)other;
                nf.views[other] = ov;
                nf.filled |= 1 << other;
            } else if (g_heldValid[other]) {
                RecordAndSubmit(nullptr, nf.idx, (uint32_t)other, -1, other);
                nf.views[other] = g_heldView[other];
                nf.views[other].subImage.imageArrayIndex = (uint32_t)other;
                nf.filled |= 1 << other;
            }
            g_heldView[eye] = pv;
            g_heldValid[eye] = true;
        } else if (labOn && eye == 0) {  // warp lab: keep the left eye (image, depth, camera) for the right one
            warp::BeginPresent(0, fresh ? used.serial : 0);
            warp::Hold(0);
            g_heldValid[0] = true;
        }
    }
    vrs::CountPresent();
    ++nf.presents;
    if (warp) nf.presents = nViews;  // frame warp: this frame is complete
    const int all = (1 << nViews) - 1;
    // HFWVR (user Nov 22, right-eye-only flash; ~4 eye-order slips per 900 frames): a tick whose second present repeats
    // the left eye used to end with the left image shown to both eyes. Wait up to two more presents for the right one
    // (a repeated left image replaces the earlier one).
    if (nf.filled != all && nf.presents < nViews + 2) {
        if (nf.presents >= nViews) ++g_eyeWaits;
        return;
    }
    if (nf.filled != all) ++g_eyeMissing;

    // End the OpenXR frame.
    const bool takeShot = g_shotThisFrame || XrShotRequested();
    g_shotThisFrame = false;
    if (nf.acquired && nf.filled && takeShot) {
        if (!warp && !labOn && vr::g_config.devCapture) {
            warp::DumpNow(0);
            warp::DumpNow(1);
        }
        if (warp) LOG("XR shot: frame warp, eye %d drawn, eye %d rebuilt", eye, eye ^ 1);
        LOG("XR shot: native pair, left = camera update #%u (tag %llu), right = #%u (tag %llu), present %llu, lag %d",
            nf.serial[0], (unsigned long long)nf.tag[0], nf.serial[1], (unsigned long long)nf.tag[1],
            (unsigned long long)vrs::PresentCount(), vr::g_config.poseLatencyFrames);
        SaveXrImage(g_xrImages[nf.idx].texture);
        SaveXrImage(g_xrImages[nf.idx].texture, 1);  // right eye
        g_menuShot = true;
    }
    if (nf.acquired && (nf.filled & 3)) {   // HFW 0.32 recorder
        XrCompositionLayerProjectionView rv[2] = {nf.views[0], nf.views[1]};
        if ((nf.filled & 3) == 1) rv[1] = rv[0];
        if ((nf.filled & 3) == 2) rv[0] = rv[1];
        RecordPair(nf.idx, rv, g_nativeFrames + 1);
    }
    if (nf.acquired) {
        XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        xrReleaseSwapchainImage(g_xrSwap, &ri);
    }
    XrCompositionLayerProjection proj{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    const XrCompositionLayerBaseHeader* layers[4];
    uint32_t layerCount = 0;
    XrCompositionLayerQuad sq[2] = {{XR_TYPE_COMPOSITION_LAYER_QUAD}, {XR_TYPE_COMPOSITION_LAYER_QUAD}};
    const bool scriptedScreen = vr::g_config.scriptedOnScreen && camhook::ScriptedCamera();
    if (nf.acquired && (nf.filled & 3)) {
        if ((nf.filled & 3) == 1) nf.views[1] = nf.views[0];  // only one eye arrived: show it to both
        if ((nf.filled & 3) == 2) nf.views[0] = nf.views[1];
        if (scriptedScreen) {
            // HFWVR (user Nov 24): scripted-camera scenes on the theater screen, each eye its own image (flat stereo)
            const float w = vr::g_config.screenWidth;
            for (int e = 0; e < 2; ++e) {
                sq[e].space = g_localSpace;
                sq[e].eyeVisibility = e == 0 ? XR_EYE_VISIBILITY_LEFT : XR_EYE_VISIBILITY_RIGHT;
                sq[e].subImage = nf.views[e].subImage;
                sq[e].pose = g_screenPose;
                const XrRect2Di& r = nf.views[e].subImage.imageRect;
                sq[e].size = {w, w * (float)r.extent.height / (float)(r.extent.width ? r.extent.width : 1)};
                layers[layerCount++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&sq[e]);
            }
            static long s_n = 0;
            if (s_n++ % 900 == 0) LOG("Synced sequential stereo: scripted camera -> theater screen");
        } else {
        proj.space = g_localSpace;
        proj.viewCount = 2;
        proj.views = nf.views;
        layers[0] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&proj);
        layerCount = 1;
        }
    }
    if (nf.fs.shouldRender && layerCount)
        if (const XrCompositionLayerBaseHeader* hl = HudFrame(false, 0, 0)) layers[layerCount++] = hl;
    if (nf.fs.shouldRender)
        if (const XrCompositionLayerBaseHeader* m = MenuFrame()) layers[layerCount++] = m;
    g_menuShot = false;
    XrFrameEndInfo ei{XR_TYPE_FRAME_END_INFO};
    ei.displayTime = nf.fs.predictedDisplayTime;
    ei.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    ei.layerCount = layerCount;
    ei.layers = layers;
    Check(xrEndFrame(g_session, &ei), "xrEndFrame");
    nf.open = false;
    ++g_nativeFrames;
    if (g_nativeFrames == 1 || g_nativeFrames % 900 == 0) {
        const auto& l = nf.views[0];
        const auto& r = nf.views[1];
        float dx = r.pose.position.x - l.pose.position.x, dy = r.pose.position.y - l.pose.position.y,
              dz = r.pose.position.z - l.pose.position.z;
        LOG("Synced sequential stereo: %llu frames, eyes filled %d, eye order mismatches %llu (waited %llu, one eye only %llu), IPD %.1f mm, FOV %.1f x %.1f deg",
            (unsigned long long)g_nativeFrames, nf.filled, (unsigned long long)g_eyeMismatch, (unsigned long long)g_eyeWaits,
            (unsigned long long)g_eyeMissing,
            sqrtf(dx * dx + dy * dy + dz * dz) * 1000.f, (l.fov.angleRight - l.fov.angleLeft) * 57.2958f,
            (l.fov.angleUp - l.fov.angleDown) * 57.2958f);
    }
}


// ---------------------------------------------------------------------------
// HFW 0.22 (user: judder moving the head, "Veilguard needed 90 fps + n/2"; sharedtools jitter.txt fixes 1 + 2):
// headset-rate submission in Native stereo. A submit thread runs xrWaitFrame / xrBeginFrame / xrEndFrame every
// headset refresh and re-submits the newest finished stereo pair with the poses it was rendered with (a layer shows
// its swapchain's last released image). The game's present thread only acquires an image, copies both eyes into it,
// releases it and publishes the views. Optional pair-rate limiter (StereoPairRate): one pair every N refreshes.
// ---------------------------------------------------------------------------
std::mutex g_pubMutex;  // published layers (submit thread <-> present thread); never held while waiting for the other
struct Published {
    bool proj = false;
    XrCompositionLayerProjectionView views[2] = {{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW},
                                                 {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}};
    bool scripted = false;  // scripted camera: each eye on the theater screen
    XrPosef screenPose{{0, 0, 0, 1}, {0, 0, 0}};
    float screenW = 0;
    bool hud = false;
    XrCompositionLayerQuad hudQuad{XR_TYPE_COMPOSITION_LAYER_QUAD};
    bool menu = false;
    XrCompositionLayerQuad menuQuad{XR_TYPE_COMPOSITION_LAYER_QUAD};
    uint64_t pair = 0;  // published pair count
};
Published g_pub;
std::atomic<bool> g_submitWant{false}, g_submitBusy{false};
std::atomic<bool> g_submitThreadStarted{false};
std::atomic<long long> g_displayPeriodNs{11111111};
std::atomic<long long> g_lastDisplayTime{0};
struct PairBuild {
    bool acquired = false;
    uint32_t idx = 0;
    int filled = 0, presents = 0;
    uint32_t serial[2] = {0, 0};
    uint64_t tag[2] = {0, 0};
    XrCompositionLayerProjectionView views[2] = {{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW},
                                                 {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}};
};
PairBuild g_pb;
// stats (submit thread)
std::atomic<long> g_subFrames{0}, g_subNewPairs{0}, g_subRepeats{0}, g_subEmpty{0}, g_subLongWaits{0};

// HFW 0.32: vrkit recorder - both eyes of a finished stereo pair, from the eye swapchain image (array slices 0 / 1,
// render-target state), after the copies were queued on g_queue and before the image is released.
void RecordPair(uint32_t idx, const XrCompositionLayerProjectionView* v, uint64_t pair) {
    if (!vrkit::record::Wanted() || !g_queue || idx >= g_xrImages.size()) return;
    vrkit::record::FrameInfo fi;
    // 0.33: the real time of the pair (QPC, ns) - one clock for every path (the mono path has no headset display
    // time here: equal stamps made the video unplayable)
    { LARGE_INTEGER q, f; QueryPerformanceCounter(&q); QueryPerformanceFrequency(&f);
      fi.displayTimeNs = (int64_t)((double)q.QuadPart * 1e9 / (double)f.QuadPart); }
    fi.gameFrame = pair;
    fi.newGameFrame = true;
    auto toPose = [](const XrPosef& p) {
        vrkit::record::Pose r;   // NOT the XrPosef layout: field by field
        r.px = p.position.x; r.py = p.position.y; r.pz = p.position.z;
        r.qx = p.orientation.x; r.qy = p.orientation.y; r.qz = p.orientation.z; r.qw = p.orientation.w;
        return r;
    };
    for (int e = 0; e < 2; ++e) {
        fi.eye[e] = toPose(v[e].pose);
        fi.fov[e] = {v[e].fov.angleLeft, v[e].fov.angleRight, v[e].fov.angleUp, v[e].fov.angleDown};
    }
    fi.head = fi.rendered = fi.eye[0];
    vrkit::record::EyeD3D12 L, R;
    for (int e = 0; e < 2; ++e) {
        vrkit::record::EyeD3D12& d = e ? R : L;
        const XrRect2Di& r = v[e].subImage.imageRect;
        d.res = g_xrImages[idx].texture;
        d.rect = {r.offset.x, r.offset.y, r.extent.width, r.extent.height};
        d.arraySlice = (int)v[e].subImage.imageArrayIndex;
        d.state = D3D12_RESOURCE_STATE_RENDER_TARGET;
    }
    vrkit::record::SubmitEyesD3D12(g_queue, L, R, fi);
}

void ResetPairBuild() {  // an image the threaded path holds goes back (present thread)
    if (g_pb.acquired && g_xrSwap) {
        XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        xrReleaseSwapchainImage(g_xrSwap, &ri);
    }
    g_pb.acquired = false;
}

void StopSubmit() {  // present thread (or any caller holding g_mutex); the submit thread never takes g_mutex
    g_submitWant = false;
    for (int i = 0; i < 400 && g_submitBusy.load(); ++i) Sleep(1);
    std::lock_guard<std::mutex> lk(g_pubMutex);
    g_pub.proj = g_pub.hud = g_pub.menu = false;
}

DWORD WINAPI SubmitThread(void*) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    uint64_t lastPair = 0;
    ULONGLONG nextLog = GetTickCount64() + 10000;
    long long minWait = 0, maxWait = 0, sumWait = 0;
    long nWait = 0;
    double minPer = 1e9, maxPer = 0;
    for (;;) {
        g_submitBusy = true;
        if (!g_submitWant.load() || !g_session || !g_running) {
            g_submitBusy = false;
            Sleep(1);
            continue;
        }
        XrFrameWaitInfo waitInfo{XR_TYPE_FRAME_WAIT_INFO};
        XrFrameState fs{XR_TYPE_FRAME_STATE};
        LARGE_INTEGER t0, t1, qf;
        QueryPerformanceCounter(&t0);
        if (XR_FAILED(xrWaitFrame(g_session, &waitInfo, &fs))) { g_submitBusy = false; Sleep(5); continue; }
        QueryPerformanceCounter(&t1);
        QueryPerformanceFrequency(&qf);
        const long long waitUs = (t1.QuadPart - t0.QuadPart) * 1000000 / qf.QuadPart;
        minWait = nWait ? std::min(minWait, waitUs) : waitUs;
        maxWait = std::max(maxWait, waitUs);
        sumWait += waitUs;
        ++nWait;
        if (fs.predictedDisplayPeriod > 0) {
            g_displayPeriodNs = fs.predictedDisplayPeriod;
            minPer = std::min(minPer, fs.predictedDisplayPeriod / 1e6);
            maxPer = std::max(maxPer, fs.predictedDisplayPeriod / 1e6);
        }
        g_lastDisplayTime = fs.predictedDisplayTime;
        XrFrameBeginInfo beginInfo{XR_TYPE_FRAME_BEGIN_INFO};
        if (XR_FAILED(xrBeginFrame(g_session, &beginInfo))) { g_submitBusy = false; continue; }
        UpdateRecenter(fs.predictedDisplayTime);
        PublishHeadSample(fs.predictedDisplayTime);
        XrCompositionLayerProjection proj{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
        XrCompositionLayerQuad sq[2] = {{XR_TYPE_COMPOSITION_LAYER_QUAD}, {XR_TYPE_COMPOSITION_LAYER_QUAD}};
        XrCompositionLayerQuad hud{XR_TYPE_COMPOSITION_LAYER_QUAD}, menu{XR_TYPE_COMPOSITION_LAYER_QUAD};
        XrCompositionLayerProjectionView views[2];
        const XrCompositionLayerBaseHeader* layers[4];
        uint32_t layerCount = 0;
        XrFrameEndInfo ei{XR_TYPE_FRAME_END_INFO};
        ei.displayTime = fs.predictedDisplayTime;
        ei.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
        {
            std::lock_guard<std::mutex> lk(g_pubMutex);
            if (fs.shouldRender && g_pub.proj) {
                views[0] = g_pub.views[0];
                views[1] = g_pub.views[1];
                if (g_pub.scripted) {
                    for (int e = 0; e < 2; ++e) {
                        sq[e].space = g_localSpace;
                        sq[e].eyeVisibility = e == 0 ? XR_EYE_VISIBILITY_LEFT : XR_EYE_VISIBILITY_RIGHT;
                        sq[e].subImage = views[e].subImage;
                        sq[e].pose = g_pub.screenPose;
                        const XrRect2Di& r = views[e].subImage.imageRect;
                        sq[e].size = {g_pub.screenW, g_pub.screenW * (float)r.extent.height / (float)(r.extent.width ? r.extent.width : 1)};
                        layers[layerCount++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&sq[e]);
                    }
                } else {
                    proj.space = g_localSpace;
                    proj.viewCount = 2;
                    proj.views = views;
                    layers[layerCount++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&proj);
                }
                if (g_pub.pair != lastPair) { lastPair = g_pub.pair; ++g_subNewPairs; } else ++g_subRepeats;
            } else ++g_subEmpty;
            if (fs.shouldRender && layerCount && g_pub.hud) { hud = g_pub.hudQuad; layers[layerCount++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&hud); }
            if (fs.shouldRender && g_pub.menu) { menu = g_pub.menuQuad; layers[layerCount++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&menu); }
            ei.layerCount = layerCount;
            ei.layers = layers;
            Check(xrEndFrame(g_session, &ei), "xrEndFrame (submit thread)");
        }
        ++g_subFrames;
        if (waitUs < 1000) ++g_subLongWaits;  // (named for the log: returns without waiting = runtime not pacing us)
        g_submitBusy = false;
        if (GetTickCount64() >= nextLog) {
            nextLog = GetTickCount64() + 10000;
            LOG("XR pacing: headset rate - %ld submits in 10 s (%ld new pairs, %ld repeats, %ld empty), xrWaitFrame %.1f / %.1f / %.1f ms "
                "(min / avg / max, %ld under 1 ms), display period %.2f..%.2f ms",
                g_subFrames.exchange(0), g_subNewPairs.exchange(0), g_subRepeats.exchange(0), g_subEmpty.exchange(0),
                minWait / 1000.0, nWait ? sumWait / 1000.0 / nWait : 0.0, maxWait / 1000.0, g_subLongWaits.exchange(0), minPer, maxPer);
            minWait = maxWait = sumWait = 0; nWait = 0; minPer = 1e9; maxPer = 0;
        }
    }
}

// Pair-rate limiter (present thread, before each game frame's image is used): game frames at refresh / N * 2.
void LimitPairRate() {
    const int n = vr::g_config.stereoPairRate;  // refreshes per stereo pair; 0 = off
    if (n < 2) return;
    static LARGE_INTEGER qf{};
    if (!qf.QuadPart) QueryPerformanceFrequency(&qf);
    static long long next = 0;
    static HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    const long long cadence = g_displayPeriodNs.load() * n / 2 * qf.QuadPart / 1000000000LL;  // per game frame
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (!next || now.QuadPart > next + cadence) { next = now.QuadPart + cadence; return; }  // behind: restart
    const long long left = next - now.QuadPart;
    const long long leftUs = left * 1000000 / qf.QuadPart;
    if (leftUs > 1000 && timer) {
        LARGE_INTEGER due;
        due.QuadPart = -(leftUs - 700) * 10;  // 100 ns units, relative
        SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
        WaitForSingleObject(timer, 100);
    }
    do { QueryPerformanceCounter(&now); } while (now.QuadPart < next);
    next += cadence;
}

void NativePresentThreaded(ID3D12Resource* bb, uint32_t eyeW, uint32_t eyeH) {
    CloseNativeFrameEmpty();  // (switching from game pacing: no frame of ours may stay open)
    if (!g_submitThreadStarted.exchange(true)) {
        if (HANDLE t = CreateThread(nullptr, 0, SubmitThread, nullptr, 0, nullptr)) CloseHandle(t);
        LOG("XR pacing: headset-rate submit thread started (StereoPairRate %d)", vr::g_config.stereoPairRate);
    }
    g_submitWant = true;
    LimitPairRate();
    vrs::UsedSample used;
    int eye = 0;
    bool fresh = false;
    const bool haveUsed = PickPresentFrame(used, eye, fresh);
    PairBuild& pb = g_pb;
    if (!pb.acquired && eye != 0) {  // a pair starts with the left eye
        vrs::CountPresent();
        return;
    }
    if (!pb.acquired) {
        pb = PairBuild{};
        XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
        if (!Check(xrAcquireSwapchainImage(g_xrSwap, &ai, &pb.idx), "xrAcquireSwapchainImage")) { vrs::CountPresent(); return; }
        XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
        wi.timeout = XR_INFINITE_DURATION;
        if (!Check(xrWaitSwapchainImage(g_xrSwap, &wi), "xrWaitSwapchainImage")) {
            XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
            xrReleaseSwapchainImage(g_xrSwap, &ri);
            vrs::CountPresent();
            return;
        }
        pb.acquired = true;
    }
    if (haveUsed) {
        RecordAndSubmit(bb, pb.idx, (uint32_t)eye, -1);
        XrCompositionLayerProjectionView& pv = pb.views[eye];
        pv = {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW};
        pv.pose.orientation = {used.abs.q[0], used.abs.q[1], used.abs.q[2], used.abs.q[3]};
        pv.pose.position = {used.abs.p[0], used.abs.p[1], used.abs.p[2]};
        pv.fov.angleLeft = -atanf(used.tanHalfH);
        pv.fov.angleRight = atanf(used.tanHalfH);
        pv.fov.angleUp = atanf(used.tanHalfV);
        pv.fov.angleDown = -atanf(used.tanHalfV);
        pv.subImage.swapchain = g_xrSwap;
        pv.subImage.imageRect = {{0, 0}, {(int32_t)eyeW, (int32_t)eyeH}};
        pv.subImage.imageArrayIndex = (uint32_t)eye;
        pb.filled |= 1 << eye;
        pb.serial[eye] = used.serial;
        pb.tag[eye] = used.presentTag;
    }
    vrs::CountPresent();
    ++pb.presents;
    if (pb.filled != 3 && pb.presents < 4) {
        if (pb.presents >= 2) ++g_eyeWaits;
        return;
    }
    if (!pb.filled) { pb.presents = 0; return; }  // keep the image until something is drawn into it
    if (pb.filled != 3) ++g_eyeMissing;
    if ((pb.filled & 3) == 1) pb.views[1] = pb.views[0];  // only one eye arrived: show it to both
    if ((pb.filled & 3) == 2) pb.views[0] = pb.views[1];
    if (XrShotRequested()) {
        LOG("XR shot: native pair (headset pacing), left = camera update #%u (tag %llu), right = #%u (tag %llu), present %llu",
            pb.serial[0], (unsigned long long)pb.tag[0], pb.serial[1], (unsigned long long)pb.tag[1], (unsigned long long)vrs::PresentCount());
        SaveXrImage(g_xrImages[pb.idx].texture);
        SaveXrImage(g_xrImages[pb.idx].texture, 1);
        g_menuShot = true;
    }
    RecordPair(pb.idx, pb.views, g_subNewPairs.load() + 1);   // HFW 0.32 recorder
    XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    xrReleaseSwapchainImage(g_xrSwap, &ri);
    pb.acquired = false;
    // HUD + menu: their swapchains are filled here, once per pair; the submit thread re-submits the quads.
    const XrCompositionLayerBaseHeader* hl = HudFrame(false, 0, 0);
    XrCompositionLayerQuad hq{XR_TYPE_COMPOSITION_LAYER_QUAD};
    if (hl) hq = *reinterpret_cast<const XrCompositionLayerQuad*>(hl);
    const XrCompositionLayerBaseHeader* ml = MenuFrame();
    XrCompositionLayerQuad mq{XR_TYPE_COMPOSITION_LAYER_QUAD};
    if (ml) mq = *reinterpret_cast<const XrCompositionLayerQuad*>(ml);
    g_menuShot = false;
    {
        std::lock_guard<std::mutex> lk(g_pubMutex);
        g_pub.views[0] = pb.views[0];
        g_pub.views[1] = pb.views[1];
        g_pub.proj = true;
        g_pub.scripted = vr::g_config.scriptedOnScreen && camhook::ScriptedCamera();
        g_pub.screenPose = g_screenPose;
        g_pub.screenW = vr::g_config.screenWidth;
        g_pub.hud = hl != nullptr;
        if (hl) g_pub.hudQuad = hq;
        g_pub.menu = ml != nullptr;
        if (ml) g_pub.menuQuad = mq;
        ++g_pub.pair;
    }
    ++g_nativeFrames;
    if (g_nativeFrames == 1 || g_nativeFrames % 900 == 0) {
        const auto& l = pb.views[0];
        const auto& r = pb.views[1];
        float dx = r.pose.position.x - l.pose.position.x, dy = r.pose.position.y - l.pose.position.y,
              dz = r.pose.position.z - l.pose.position.z;
        LOG("Synced sequential stereo (headset pacing): %llu pairs, eyes filled %d, eye order mismatches %llu (waited %llu, one eye only %llu), IPD %.1f mm, FOV %.1f x %.1f deg",
            (unsigned long long)g_nativeFrames, pb.filled, (unsigned long long)g_eyeMismatch, (unsigned long long)g_eyeWaits,
            (unsigned long long)g_eyeMissing, sqrtf(dx * dx + dy * dy + dz * dz) * 1000.f,
            (l.fov.angleRight - l.fov.angleLeft) * 57.2958f, (l.fov.angleUp - l.fov.angleDown) * 57.2958f);
    }
}
}  // namespace

// ---------------------------------------------------------------------------
// Public entry points
// ---------------------------------------------------------------------------
// HFW: wait until the game's queue has finished all submitted work (DLSS feature recreation for a model change).
bool WaitGameQueueIdle() {
    ID3D12CommandQueue* q = g_queue;
    if (!q) return false;
    ID3D12Device* dev = nullptr;
    if (FAILED(q->GetDevice(IID_PPV_ARGS(&dev)))) return false;
    ID3D12Fence* f = nullptr;
    bool ok = false;
    if (SUCCEEDED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&f)))) {
        HANDLE e = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (e && SUCCEEDED(q->Signal(f, 1)) && SUCCEEDED(f->SetEventOnCompletion(1, e))) ok = WaitForSingleObject(e, 2000) == WAIT_OBJECT_0;
        if (e) CloseHandle(e);
        f->Release();
    }
    dev->Release();
    return ok;
}

void OnSwapChainCreated(IDXGISwapChain* sc, ID3D12CommandQueue* queue) {
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    if (queue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT) {
        LOG("Swap chain queue is not a direct queue; ignoring");
        queue->Release();
        return;
    }
    if (g_queue == queue) {
        queue->Release();  // same queue, drop the extra reference
    } else {
        if (g_queue) {
            LOG("Game switched to a new D3D12 queue; restarting VR session");
            ReleaseGpuResources();
            DestroySession();
            SafeRelease(g_queue);
            SafeRelease(g_device);
        }
        g_queue = queue;
        if (FAILED(queue->GetDevice(IID_PPV_ARGS(&g_device)))) {
            LOG("ERROR: could not get D3D12 device from queue");
            SafeRelease(g_queue);
            return;
        }
    }
    warp::Init(g_device, g_queue);  // frame warp: the rebuild runs on the game's queue
    g_gameSwap = sc;
    LOG("Tracking swap chain %p (device %p, queue %p)", sc, g_device, g_queue);
}

void OnResizeBuffers(IDXGISwapChain* sc) {
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    if (sc == g_gameSwap) WaitGpuIdle();
}

void OnPresent(IDXGISwapChain* sc) {
    hang_watch::Stage(1);
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    hang_watch::Stage(2);
    if (sc == g_gameSwap) { hang_watch::NotePresent(); hang_watch::RegisterThisThread("present thread"); }
    if (sc == g_gameSwap) TakePresentFrame();
    if (g_disabled || sc != g_gameSwap || !g_queue || !g_device) return;

    ULONGLONG now = GetTickCount64();
    if (!g_instance) {
        if (now < g_nextRetry) return;
        g_nextRetry = now + 3000;
        if (!g_loader && !LoadLoader()) {
            g_disabled = true;
            return;
        }
        if (!CreateInstance()) return;
    }
    if (g_system == XR_NULL_SYSTEM_ID) {
        if (now < g_nextRetry) return;
        g_nextRetry = now + 3000;
        if (!GetSystem()) return;
    }
    if (!g_session) {
        if (now < g_nextRetry) return;
        if (!CreateSession()) {
            g_nextRetry = now + 3000;
            return;
        }
    }

    PollEvents();
    if (!g_session || !g_running) return;

    IDXGISwapChain3* sc3 = nullptr;
    if (FAILED(sc->QueryInterface(IID_PPV_ARGS(&sc3)))) return;
    ID3D12Resource* bb = nullptr;
    HRESULT hr = sc3->GetBuffer(sc3->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&bb));
    sc3->Release();
    if (FAILED(hr) || !bb) return;
    D3D12_RESOURCE_DESC bd = bb->GetDesc();

    if (!EnsureGpuResources()) {
        LOG("ERROR: GPU resource setup failed; VR disabled");
        g_disabled = true;
        bb->Release();
        return;
    }
    const bool native = (vr::g_config.vrMode == 2 || vr::g_config.vrMode == 3) && stereo_render::NativeActive();
    if (!EnsureIntermediate(bd) ||
        !EnsureXrSwapchain((uint32_t)bd.Width, bd.Height, native ? 2u : 1)) {
        bb->Release();
        return;
    }
    const bool threaded = native && vr::g_config.xrPacing == 1 && !stereo_render::WarpActive() && !vr::g_config.warpLab;
    if (threaded) {
        NativePresentThreaded(bb, g_xrW, g_xrH);
        bb->Release();
        return;
    }
    if (g_submitWant.load()) StopSubmit();  // back to game pacing: this thread runs the frame loop again
    ResetPairBuild();
    if (native) {
        NativePresent(bb, g_xrW, g_xrH);
        bb->Release();
        return;
    }
    CloseNativeFrameEmpty();  // left native mode mid-frame

    XrFrameWaitInfo waitInfo{XR_TYPE_FRAME_WAIT_INFO};
    XrFrameState fs{XR_TYPE_FRAME_STATE};
    hang_watch::Stage(30);
    if (!Check(xrWaitFrame(g_session, &waitInfo, &fs), "xrWaitFrame")) {
        bb->Release();
        return;
    }
    XrFrameBeginInfo beginInfo{XR_TYPE_FRAME_BEGIN_INFO};
    hang_watch::Stage(31);
    if (!Check(xrBeginFrame(g_session, &beginInfo), "xrBeginFrame")) {
        bb->Release();
        return;
    }

    UpdateRecenter(fs.predictedDisplayTime);
    const bool tracked = vr::g_config.vrMode >= 1;
    if (tracked) PublishHeadSample(fs.predictedDisplayTime);

    XrCompositionLayerQuad quad{XR_TYPE_COMPOSITION_LAYER_QUAD};
    XrCompositionLayerProjection proj{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    XrCompositionLayerProjectionView pviews[2] = {{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW},
                                                  {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}};
    const XrCompositionLayerBaseHeader* layers[3];
    uint32_t layerCount = 0;

    if (fs.shouldRender) {
        uint32_t idx = 0;
        XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
        if (Check(xrAcquireSwapchainImage(g_xrSwap, &ai, &idx), "xrAcquireSwapchainImage")) {
            XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
            wi.timeout = XR_INFINITE_DURATION;
            if (Check(xrWaitSwapchainImage(g_xrSwap, &wi), "xrWaitSwapchainImage")) {
                RecordAndSubmit(bb, idx);
                if (const long long fp = camhook::FlashPresent(); fp >= 0) {  // dev: pipeline latency probe
                    const long long d = (long long)vrs::PresentCount() - fp;
                    static wchar_t kTags[24][16];
                    if (!kTags[0][0]) for (int k = 0; k < 24; ++k) swprintf(kTags[k], 16, L"flash%02d_", k);
                    const int st = camhook::FlashStride();
                    if (d >= 0 && d % st == 0 && d / st < 24) SaveXrImage(g_xrImages[idx].texture, 0, D3D12_RESOURCE_STATE_RENDER_TARGET, kTags[d / st]);
                }
                if (XrShotRequested()) {
                    SaveXrImage(g_xrImages[idx].texture);
                    g_menuShot = true;
                }
                {   // HFW 0.33 recorder: mono / screen frames (the same image for both halves; poses not known here)
                    XrCompositionLayerProjectionView rv[2] = {{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW},
                                                              {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}};
                    for (auto& v : rv) {
                        v.pose.orientation.w = 1;
                        v.subImage.imageRect = {{0, 0}, {(int32_t)g_xrW, (int32_t)g_xrH}};
                    }
                    RecordPair(idx, rv, vrs::PresentCount());
                }
                XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
                xrReleaseSwapchainImage(g_xrSwap, &ri);

                vrs::UsedSample used;
                // Head-tracked only while the gameplay camera is live. Menus, loading screens and cutscenes without
                // a gameplay camera stop updating it: the stale sample would stretch the 2D screen over the whole
                // field of view, so those go to the theater screen instead.
                const bool haveUsed = tracked && vrs::UsedForPresent(vrs::PresentCount(), vr::g_config.poseLatencyFrames, &used);
                const bool live = haveUsed && used.presentTag + vr::g_config.poseLatencyFrames + 3 >= vrs::PresentCount();
                // Back to head-tracked only after the gameplay camera has been live for a moment: switching pages in
                // the pause menu (LB / RB) briefly renders the gameplay camera, which made the view jump between
                // the theater screen and head-tracked.
                // Time-based (run 214 / user on the 5090: some menu page changes still flipped the HUD to head-locked
                // for a moment); short live stretches that don't switch are logged.
                static ULONGLONG s_liveSince = 0;
                static int s_shortLogs = 0;
                static ULONGLONG s_lastShort = 0;  // end of the last live stretch that did not switch (menu paging)
                static bool s_tracked = false;
                const ULONGLONG nowMs = GetTickCount64();
                if (live && !s_liveSince) s_liveSince = nowMs;
                if (!live) {
                    if (s_liveSince && !s_tracked && nowMs - s_liveSince < 3000) {  // longer: native stereo ran meanwhile
                        s_lastShort = nowMs;
                        if (s_shortLogs++ < 100)
                            LOG("View: gameplay camera live for %llu ms in the theater view (no switch)", nowMs - s_liveSince);
                    }
                    s_liveSince = 0;
                    s_tracked = false;
                } else if (nowMs - s_liveSince >= (s_lastShort && nowMs - s_lastShort < kPagingWindowMs ? kTrackedAfterPagingMs
                                                                                                     : kTrackedAfterMs)) {
                    s_tracked = true;
                }
                const bool fresh = s_tracked && !g_hudMovie;
                static int s_lastView = -1;
                if (tracked && s_lastView != (int)fresh) {
                    s_lastView = (int)fresh;
                    LOG("View: %s", fresh ? "head-tracked (gameplay camera)" : "theater screen (no gameplay camera)");
                }
                if (fresh) {
                    // Head-tracked mono: the frame was rendered from used.abs with a symmetric FOV; both eyes get
                    // that image and pose, and the runtime reprojects it to each eye's actual pose.
                    XrPosef pose;
                    pose.orientation = {used.abs.q[0], used.abs.q[1], used.abs.q[2], used.abs.q[3]};
                    pose.position = {used.abs.p[0], used.abs.p[1], used.abs.p[2]};
                    XrFovf fov;
                    fov.angleLeft = -atanf(used.tanHalfH);
                    fov.angleRight = atanf(used.tanHalfH);
                    fov.angleUp = atanf(used.tanHalfV);
                    fov.angleDown = -atanf(used.tanHalfV);
                    for (auto& pv : pviews) {
                        pv.pose = pose;
                        pv.fov = fov;
                        pv.subImage.swapchain = g_xrSwap;
                        pv.subImage.imageRect = {{0, 0}, {(int32_t)g_xrW, (int32_t)g_xrH}};
                        pv.subImage.imageArrayIndex = 0;
                    }
                    proj.space = g_localSpace;
                    proj.viewCount = 2;
                    proj.views = pviews;
                    layers[0] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&proj);
                    layerCount = 1;
                    static bool logged = false;
                    if (!logged) {
                        logged = true;
                        LOG("Head-tracked projection layer: FOV %.1f x %.1f deg", 2 * atanf(used.tanHalfH) * 57.2958f,
                            2 * atanf(used.tanHalfV) * 57.2958f);
                    }
                } else {
                float width = vr::g_config.screenWidth;
                quad.space = g_localSpace;
                quad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
                quad.subImage.swapchain = g_xrSwap;
                quad.subImage.imageRect = {{0, 0}, {(int32_t)g_xrW, (int32_t)g_xrH}};
                quad.subImage.imageArrayIndex = 0;
                quad.pose = g_screenPose;
                quad.size = {width, width * (float)bd.Height / (float)bd.Width};
                // Movies fill the whole (headset-shaped) image, stretched; shown at 16:9 they look right (user, 2026-11-08).
                if (cinematic::Active()) quad.size.height = width * 9.f / 16.f;
                layers[0] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&quad);
                layerCount = 1;
                }
            }
        }
    }

    if (fs.shouldRender && layerCount) {
        const bool onScreen = layers[0] == reinterpret_cast<const XrCompositionLayerBaseHeader*>(&quad);
        hang_watch::Stage(33);
        if (const XrCompositionLayerBaseHeader* hl = HudFrame(onScreen, quad.size.width, quad.size.height))
            layers[layerCount++] = hl;
    }
    if (fs.shouldRender)
        if (const XrCompositionLayerBaseHeader* m = MenuFrame()) layers[layerCount++] = m;
    g_menuShot = false;
    XrFrameEndInfo ei{XR_TYPE_FRAME_END_INFO};
    ei.displayTime = fs.predictedDisplayTime;
    ei.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    ei.layerCount = layerCount;
    ei.layers = layers;
    hang_watch::Stage(34);
    Check(xrEndFrame(g_session, &ei), "xrEndFrame");
    bb->Release();
    vrs::CountPresent();

    if (++g_frameCount == 1) LOG("First VR frame submitted");
    if (vr::g_config.verboseLog && g_frameCount % 600 == 0) LOG("VR frames submitted: %llu", g_frameCount);
}

bool HudMovieMode() { return g_hudMovie.load(); }

void RequestRecenter() { g_needRecenter = true; }
void StartMenuDump() { MenuDumpBegin(); }
void RequestShotBurst(int delayMs) {
    g_shotAt = GetTickCount64() + (ULONGLONG)delayMs;
    LOG("XR shot: burst requested from the menu (in %d ms)", delayMs);
}
unsigned VrFramesPerSecond() { return (unsigned)g_xrFps; }
void RecommendedEyeSize(unsigned* w, unsigned* h) { *w = g_recW; *h = g_recH; }
bool HeadsetEyeTangents(float out[2][4]) {
    if (!g_haveEyeTan) return false;
    memcpy(out, g_eyeTanHeadset, sizeof(g_eyeTanHeadset));
    return true;
}
void MaxSwapchainSize(unsigned* w, unsigned* h) { *w = g_maxW; *h = g_maxH; }
long SwapchainCreates() { return g_xrSwapCreates; }

bool CrosshairVisible() { return g_crosshair.load(); }

int LastPresentEye() { return g_lastPresentEye.load(); }

}  // namespace xr
