#pragma once
// HFWVR: overrides of a few HFW graphics settings at the registry read (windowed mode for VR render sizing,
// motion blur off). See hfw_settings.cpp.
namespace hfw_settings {
void Install();          // early (before the game reads its settings), after LoadConfig
bool WindowedForVr();    // the game was told to start windowed (VR render size active)
}  // namespace hfw_settings
