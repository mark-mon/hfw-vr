#pragma once
// HFW 0.23: VR motion controllers as the game's gamepad (shared vrpad module: map file + in-headset "Controls" pages).
namespace hfw_pad {
void Install();       // after MH_Initialize, before the OpenXR instance (MotionControllers = 1)
const char* Status();
}
