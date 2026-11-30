// vrpad - OpenXR side. Include after <openxr/openxr.h> is available (define XR_NO_PROTOTYPES as you like).
#pragma once
#include <windows.h>
#include <openxr/openxr.h>

namespace vrpad { namespace xr {

// ---- Mode A: the host owns the OpenXR session.
// Creates vrpad's action set (per hand: thumbstick, stick click, trackpad, pad click / force, pad touch, a, b, menu,
// trigger, grip, thumb rest, haptic). Call once per instance, before suggesting bindings.
bool CreateActions(XrInstance instance, PFN_xrGetInstanceProcAddr gipa);
// Suggest the host's bindings for one profile together with vrpad's (OpenXR keeps only the last suggestion per
// profile, so they must go in one call). `host` may be null: then vrpad's bindings alone (only do that for
// profiles the host's actions do not need: a new profile can change which one the runtime picks).
XrResult SuggestMerged(PFN_xrSuggestInteractionProfileBindings next, XrInstance instance, const XrInteractionProfileSuggestedBinding* host,
                       XrPath profile = XR_NULL_PATH);
// The profiles vrpad has bindings for (to call SuggestMerged for each one the host does not suggest, if wanted).
int SupportedProfiles(XrPath* out, int max);
XrActionSet ActionSet();              // add to xrAttachSessionActionSets and to every xrSyncActions
void AfterSync(XrSession session);    // read the states, map, haptic clicks (after a successful xrSyncActions)
void OnSessionEnd();                  // session destroyed / lost: the game gets its own pad again

// ---- Mode B: someone else's session. Hooks the loader's exports (and wraps what xrGetInstanceProcAddr hands
// out) for xrCreateInstance, xrSuggestInteractionProfileBindings, xrAttachSessionActionSets, xrSyncActions,
// xrDestroySession, xrDestroyInstance, and does mode A inside their calls: their suggestions are re-suggested
// merged with ours (only profiles they suggested), our set is appended at attach and sync. Any error in vrpad's
// part: their calls are passed through unchanged and vrpad turns itself off. Needs MH_Initialize().
bool HookLoader(HMODULE openxrLoader);
// Mode B without knowing the loader's path (recommended): hooks every openxr_loader*.dll when it is loaded (log
// line with its full path) AND the OpenXR runtime's negotiation (xrNegotiateLoaderRuntimeInterface), which every
// loader goes through, also one built into the host's DLL. When a call passes both, only the outer one acts.
// hookLoaders = false: runtime only. Call before the host loads OpenXR; needs MH_Initialize().
bool WatchModules(bool hookLoaders = true);

} }  // namespace vrpad::xr
