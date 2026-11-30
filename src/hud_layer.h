#pragma once
#include <d3d12.h>
#include <dxgi.h>
#include <cstdint>

// HUD on its own layer.
// FF XVI draws the scene into a swap-chain-sized R10G10B10A2 image, then ~30 UI draws blend the HUD onto it through
// a UAV (premultiplied "over": rgb = dst*(1-a) + src, a = dst.a*(1-a) + a), and the final draw copies that image to
// the swap chain. The mod points that UAV at its own transparent RGBA8 texture instead, so the HUD lands there with
// correct alpha and the swap chain gets the scene without HUD. Each Present the HUD is copied out (for the VR HUD
// layer) and the texture cleared; after the VR side has taken the scene, the HUD is blended back onto the backbuffer
// so the desktop window still shows it.
namespace hud {

void OnDevice(ID3D12Device* device, ID3D12CommandQueue* queue);  // swap chain created (native device / queue)
void OnSwapChainSize(UINT w, UINT h);
// HFWVR: UI renderer redirect (ui_probe / UIRenderer2::renderInstances hook): RTV of the HUD texture for a w x h target.
bool RedirectRtv(UINT w, UINT h, D3D12_CPU_DESCRIPTOR_HANDLE* out);
bool AllowGameClear(void* res);  // HFW: the first UI target cleared in a frame clears the HUD texture; others draw on top
bool RedirectRtvSrgb(UINT w, UINT h, D3D12_CPU_DESCRIPTOR_HANDLE* out);  // HFW: sRGB view of the HUD texture; the game clears it itself
void SetDesktopComposite(bool on);  // dev: off = the HUD texture is not blended back onto the desktop window

// Present hook, in this order: BeforeVr() (copy + clear the HUD texture), then the VR code, then AfterVr().
void BeforeVr();
void AfterVr(IDXGISwapChain* sc);

bool Active();                 // the game's HUD is being redirected (texture exists and was used)
ID3D12Resource* Texture();     // last frame's HUD, R8G8B8A8_TYPELESS, premultiplied alpha, COPY_SOURCE state
ID3D12Resource* RawTexture();  // the same without the letterbox key (for detection)
// HFWVR: dialogue letterbox bars - rows < top and >= bottom: opaque near-black pixels keyed out of Texture() (0 = off)
void SetBarKey(uint32_t top, uint32_t bottom);
UINT Width();
UINT Height();

}  // namespace hud
