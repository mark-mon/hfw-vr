#pragma once
// Dev (HFWVR): D3D12 frame structure probe - which render targets / UAVs / copies each command list touches, in which
// order lists are submitted, and where the swap chain buffers are written (UI pass hunt). hfwvr_uiprobe.trigger.
#include <d3d12.h>
#include <dxgi1_4.h>
namespace ui_probe {
void OnDevice(ID3D12Device* dev, ID3D12CommandQueue* queue);
void EarlyDevice(ID3D12Device* dev);
void EarlyRealDevice(IUnknown* adapter, int level);  // HFW: MinHook the runtime's view creation functions  // HFW: view creation hooks right at D3D12CreateDevice (game creates its RTVs early)
void OnPresent(IDXGISwapChain* sc);
void OwnWork(bool on);
bool InOwnWork();
// HFW: the resource / size / format behind an RTV descriptor (runtime view-creation hooks); false if unknown
bool LookupRtv(SIZE_T handle, ID3D12Resource** res, UINT* w, UINT* h, DXGI_FORMAT* fmt);
bool IsHudTarget(ID3D12Resource* r);  // one of the game's UI targets (redirected to the HUD layer)  // this thread is recording the mod's own Present work
// Present hook: our own work starts / ends on this thread (no HUD redirect)
}
