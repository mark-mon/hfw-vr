# Building HFWVR

HFWVR is cross-compiled on Linux with **clang-cl + lld-link** against an MSVC / Windows SDK sysroot. The output is a
64-bit `dxgi.dll` (proxy) + `dxgi.pdb`.

## What you need

- LLVM 22 or newer with `clang-cl` and `lld-link` (`$LLVM/bin/clang-cl`, `$LLVM/bin/lld-link`).
- An MSVC + Windows SDK sysroot (SDK **10.0.28000.0**) laid out as
  `include/`, `lib/x64/` (MSVC) and `Include/10.0.28000.0/{ucrt,um,shared}`, `Lib/10.0.28000.0/{um,ucrt}/x64` (SDK),
  copied from a Windows machine with Visual Studio Build Tools installed. `build.sh` builds a case-insensitive
  overlay of it, so mixed-case file names are fine.
- Python 3 (used by `build.sh` to write that overlay).

## Build

```sh
TOOLCHAIN=/path/to/sysroot LLVM=/path/to/llvm ./build.sh
# -> build/dxgi.dll, build/dxgi.pdb
```

The release package is `dxgi.dll` + `openxr_loader.dll` (the Khronos OpenXR loader, x64, from the OpenXR SDK release
matching `third_party/openxr/include`) + an optional `hfwvr_config.txt`.

Building with Visual Studio (cl / link) should also work: compile every `.cpp` in `src/`, `vrkit/`, `vrkit/third_party/imgui`
(core + dx12 backend files used), `vrpad/` and `third_party/minhook/src` with C++20, `/MT`, the defines and include
paths from `build.sh`, and link with `src/exports.def` and the libraries listed there (MFPlat / MFReadWrite
delay-loaded). This route is untested.

## Layout

- `src/` - the mod: proxy, OpenXR presentation (`xr_screen`), native stereo (`stereo_render`, `hfw_cam`), Streamline /
  DLSS hooks (`sl_hooks`, `mvfix`, `fovdlss`), VRS (`vrs`), HUD layer (`hud_layer`, `ui_probe`), aiming (`hfw_aim`,
  `aim_probe`), first person (`hfw_fp`), signatures (`hfw_sigs`), menu (`menu_options`), settings (`config`).
- `vrkit/` - in-headset ImGui menu, options, input, recorder.
- `vrpad/` - motion controllers as an XInput gamepad (map file, menu pages).
- `third_party/` - MinHook, OpenXR headers, RenderDoc app API header.
