#pragma once
#include <cstdint>

namespace hfw_sigs {
enum Id { PatchCamera, LocateHeadPitch, HeadPitch, Aiming, Focus, CloseCam, Gamepad, FpExplore, FpAim, FpTarget,
          MenuFlag, StatePtr, GameState, StateByte, CreateDevicePath, kCount };
extern uintptr_t g_addr[kCount];
extern bool g_resolved;
void Resolve();  // once, at start-up; logs every site
inline uintptr_t Addr(Id i) { return g_addr[i]; }
}  // namespace hfw_sigs
