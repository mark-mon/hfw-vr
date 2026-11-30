#pragma once
// HFWVR game camera hook (CameraManager::Update blend result, R.E.A.L. VR's PatchCamera site). See hfw_cam.cpp.
namespace hfw_cam {
bool Install();       // after hfw_sigs::Resolve
bool Installed();
long long Calls();
long long Applied();
void SetCameraSync(bool on);   // HFW 0.36: Debug "Stereo tests"  // camera updates that got the head pose (Mono)
}  // namespace hfw_cam
