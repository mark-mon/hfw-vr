// vrkit - renderer-independent part of the in-game settings menu (used by the D3D11 and D3D9 backends).
// Owns the ImGui context, input handling (open/close, navigation) and the menu layout. A backend creates its
// device objects, calls InitImGui once, and each frame: UpdateInput(); if open: <backend>_NewFrame(), BuildFrame(),
// then renders ImGui::GetDrawData().
#pragma once
#include <string>
#include <functional>
#include "vrkit_input.h"

namespace vrkit { namespace menu {

// Optional game-specific look (HFW 0.26). theme.enabled = false keeps the plain vrkit look.
// Colours are 0xAABBGGRR (ImGui's IM_COL32 order): use Rgba().
constexpr unsigned Rgba(unsigned r, unsigned g, unsigned b, unsigned a = 255) { return (a << 24) | (b << 16) | (g << 8) | r; }
struct Theme {
    bool enabled = false;
    // fonts (TrueType data in the host's memory, kept alive by the host); null = Windows UI font
    const void* bodyTtf = nullptr; int bodyTtfSize = 0;        // rows, help
    const void* boldTtf = nullptr; int boldTtfSize = 0;        // selected row, values
    const void* headTtf = nullptr; int headTtfSize = 0;        // title, tabs, footer (shown UPPER CASE, letter-spaced)
    float titleScale = 1.45f, tabScale = 1.0f, headSpacing = 0.12f;   // x fontPx; spacing x size
    std::string titleMain, titleAccent, titleSub;             // e.g. "HORIZON FORBIDDEN WEST" "VR" "0.26"
    unsigned panelTop = Rgba(14, 22, 32, 238), panelBottom = Rgba(6, 10, 16, 242);
    unsigned border = Rgba(170, 210, 225, 70), corner = Rgba(240, 160, 70, 230);
    unsigned text = Rgba(236, 230, 218), dim = Rgba(150, 160, 168), faint = Rgba(255, 255, 255, 14);
    unsigned accent = Rgba(240, 150, 60), accentHi = Rgba(255, 196, 120), secondary = Rgba(110, 205, 225);
    unsigned selFill = Rgba(240, 150, 60, 80), warn = Rgba(255, 120, 90), helpFill = Rgba(255, 255, 255, 10);
    float chamfer = 34.f;          // cut corners (top-left / bottom-right), layout units
    bool triangles = true;         // faint triangle motif in the top-right corner
};

struct Settings {
    std::string title = "VR mod";
    unsigned texW = 1280, texH = 960;   // menu size (layout units = texture pixels for D3D11)
    float fontPx = 34.f;                // text size in layout units
    float fontOversample = 1.f;         // D3D9 backend: rasterise the font this much larger (the menu is scaled up when drawn)
    float backgroundAlpha = 0.94f;      // panel opacity (1 = nothing behind the menu shows through)
    std::wstring configPath;            // where Options::Save writes on close (empty: not saved)
    std::function<std::string()> statusLine;   // optional line under the title (fps, version...)
    input::Settings input;
    Theme theme;
};

namespace core {
bool InitImGui(const Settings& s);    // ImGui context, font, style (also configures + hooks input)
void ShutdownImGui();
const Settings& Get();
// Poll input, handle open/close and navigation. Returns true while the menu is open.
bool UpdateInput();
// Build this frame's menu (ImGui::NewFrame ... ImGui::Render). Call after the backend's NewFrame.
void BuildFrame();
bool IsOpen();
// Optional: while this returns true (e.g. "press a controller button to assign"), menu input is ignored:
// no navigation, no closing (the capturing code ends it itself, or by a timeout).
void SetInputCapture(std::function<bool()> capturing);
void SetOpen(bool open);
// HFW 0.36: page / row selection for automatic menu screenshots (rows = visible rows of that page)
int PageCount();
int RowCount(int page);
void GetSelection(int& page, int& row);
void SetSelection(int page, int row);
} // namespace core

} } // namespace vrkit::menu
