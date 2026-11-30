#pragma once
// HFWVR 0.31: first-person camera (FirstPerson = Off | Immersive | Natural), see hfw_fp.cpp.
namespace hfw_fp {
bool Install();     // after hfw_sigs::Resolve
void Tick();        // periodic (hfw_aim::Poll): applies the config mode, restores the camera height at Off, logs
bool Available();   // both sites hooked
bool Active();
void Dump(const char* tag);   // dev: log the controller floats 0x700..0xD00      // first person on now
}  // namespace hfw_fp
