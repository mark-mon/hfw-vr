#pragma once
// HFWVR: the game's aiming state + the player camera's input struct (see hfw_aim.cpp).
namespace hfw_aim {
bool Install();                                   // after hfw_sigs::Resolve and MH_Initialize
void Poll();                                      // main thread, per camera update (dev trigger, state log)
void SetGameCamera(float yawDeg, float pitchDeg); // the game's own camera (before the head)
int State();                                      // raw [rcx+0x90]
bool Aiming();                                    // bow aiming (state != 0 && != 2)
void AppliedOffsets(float* bearingDeg, float* pitchDeg);  // head aim: how far the game camera is turned (render undoes it)
bool ControllerAim();
int FocusByte();          // HFW 0.27: Focus object +0x2B0 (-1 unknown)
bool FocusActive();       // HFW 0.27: Focus scanner view active
int ActiveSource();
float LastOrbitDistance();
float CrosshairDistance();   // HFW 0.30: eyes -> aim ray hit (VR m), -1 = unknown
void CrosshairOffsets(float* bearingDeg, float* pitchDeg);   // HFW 0.28: crosshair direction (parallax of the orbit)       // 0 game, 1 head, 2 right controller (bow: AimWith, Focus: FocusWith)
// HFW 0.25: offsets to undo for a camera with this bearing / pitch (deg): measured from the camera itself (the game's
// camera lags / smooths what we write, so the written offset did not match the rendered frame -> jerks)
void UndoOffsets(float camBearingDeg, float camPitchDeg, float* bearingDeg, float* pitchDeg);
float OrbitDistance(float* raw4 = nullptr);  // HFW 0.24: third-person orbit distance (m), -1 unknown  // HFW 0.23: aiming with the right controller (HUD goes on the controller ray)
bool HudAimLock();                                // HUD centred on the view (head aim while aiming)
const char* Status();
}  // namespace hfw_aim
