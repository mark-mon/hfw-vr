#pragma once
#include <cstdint>

// Head aim (Mass Effect Andromeda style) for Crimson Desert's bow.
//
// While aiming (bow drawn), the GAME camera is steered towards where the head looks (right-stick injection through
// vrkit, closed loop on the measured game camera), so the crosshair / arrow follow the head. The rendered view is
// kept exactly on the head: render camera = Yaw(gameYaw - dYaw) * Pitch(gamePitch - dPitch) * head, where dYaw /
// dPitch are how far the game camera was turned by head aim. After aiming the yaw offset stays (the game camera
// simply points where you aimed), the pitch is steered back to where it was.
namespace aim {

// Main thread, once per main-view camera update, with the game's own camera (before the head pose).
void OnGameCamera(float yawDeg, float pitchDeg, float fovYDeg);
// ApplyHead: the 3x3 rotation (game camera axes, column vectors) to put in front of the head rotation, so the render
// camera = game camera * D * head. Identity when head aim has never turned the camera.
void RenderOffset(float D[3][3]);
bool Active();
// The HUD is aim-locked (centred on the view axis, HudAimDistance): crosshair seen / Q-LT aiming / always (trigger 3)
bool HudAimLock();
const char* Status();
void Install();  // dev trigger hfwvr_aim.trigger ("1" / "0": force aim on / off; "auto")

}  // namespace aim
