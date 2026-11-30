// vrpad - controller pages for the vrkit in-headset menu.
//   vrpad::menu::Register();   // after vrpad::Init, before vrkit::menu::Init (pages appear in registration order)
//   each frame, before vrkit::menu::Update():  vrpad::menu::Frame();
// Pages: "Controls" (one row per gamepad output: left / right picks an input, A = press the input to assign),
// "Controls (shift)" (the shift layer), "Controller" (live inputs, rule set in use, thresholds, haptics, reset,
// reload). Also makes the motion controllers drive the menu (vrkit pad source), keeps the game's pad neutral while
// the menu is open, and pauses menu navigation while waiting for a press-to-assign.
#pragma once

namespace vrpad { namespace menu {
void Register();
void Frame();
} }  // namespace vrpad::menu
