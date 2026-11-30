// vrpad - shared between vrpad.cpp (state, file, XInput output) and vrpad_xr.cpp (OpenXR input).
#pragma once
#include "vrpad_map.h"

namespace vrpad { namespace internal {
// One frame of controller input (from AfterSync). Maps it, stores the pad for the game, returns haptic edges.
void Publish(const PhysIn& in, Profile profile, Events& ev, Settings& st);
void Invalidate();              // no input this frame / session gone: the game gets its own pad
bool Simulate();
void SimulatedInput(PhysIn& in);
int LogInputLevel();
}}  // namespace vrpad::internal
