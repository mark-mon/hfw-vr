#include "vrkit_menu_core.h"
#include "vrkit_options.h"
#include <windows.h>
#include <vector>
#include <algorithm>
#include "imgui.h"
#include <cmath>
#include <cfloat>
#include <cstring>

namespace vrkit { namespace menu { namespace core {

namespace {
Settings g_s;
ImGuiContext* g_im = nullptr;
bool g_open = false;
std::function<bool()> g_capture;
int g_page = 0, g_sel = 0;
LARGE_INTEGER g_qpf, g_last;
ImFont *g_fBold = nullptr, *g_fHead = nullptr, *g_fTitle = nullptr;   // theme fonts (null: the default font)

std::vector<int> PageItems(int page) {
    auto& opts = Options::Get().All();
    auto pages = Options::Get().Pages();
    std::vector<int> r;
    if (pages.empty()) return r;
    page = (std::min)(page, (int)pages.size() - 1);
    for (int k = 0; k < (int)opts.size(); ++k)
        if (opts[k].page == pages[page] && (!opts[k].visible || opts[k].visible())) r.push_back(k);
    return r;
}

void Close() {
    g_open = false;
    input::SetBlocking(false);
    if (Options::Get().Dirty() && !g_s.configPath.empty()) {
        if (Options::Get().Save(g_s.configPath)) Log("vrkit: settings saved");
    }
}

void Navigate(uint32_t b) {
    auto pages = Options::Get().Pages();
    if (pages.empty()) return;
    if (b & input::PagePrev) { g_page = (g_page + (int)pages.size() - 1) % (int)pages.size(); g_sel = 0; }
    if (b & input::PageNext) { g_page = (g_page + 1) % (int)pages.size(); g_sel = 0; }
    auto items = PageItems(g_page);
    if (items.empty()) return;
    int n = (int)items.size();
    if (b & input::Up) g_sel = (g_sel + n - 1) % n;
    if (b & input::Down) g_sel = (g_sel + 1) % n;
    g_sel = (std::min)(g_sel, n - 1);
    Option& o = Options::Get().All()[items[g_sel]];
    if (b & input::Left) Options::Get().Step(o, -1);
    if (b & input::Right) Options::Get().Step(o, +1);
    if (b & input::Accept) Options::Get().Activate(o);
    if (b & input::Reset) Options::Get().Reset(o);
}
} // namespace

bool InitImGui(const Settings& s) {
    if (g_im) return true;
    g_s = s;
    input::Configure(s.input);
    input::InstallHooks();
    IMGUI_CHECKVERSION();
    g_im = ImGui::CreateContext();
    ImGui::SetCurrentContext(g_im);
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr; io.LogFilename = nullptr;
    io.DisplaySize = ImVec2((float)s.texW, (float)s.texH);
    // a clear UI font from Windows at the requested size; ImGui's built-in font as fallback
    float os = s.fontOversample > 0 ? s.fontOversample : 1.f;
    ImFont* f = nullptr;
    const Theme& th = s.theme;
    if (th.enabled && th.bodyTtf) {   // theme fonts from memory (owned by the host)
        ImFontConfig fc; fc.FontDataOwnedByAtlas = false; fc.OversampleH = 2;
        f = io.Fonts->AddFontFromMemoryTTF(const_cast<void*>(th.bodyTtf), th.bodyTtfSize, s.fontPx * os, &fc);
        if (f && th.boldTtf) g_fBold = io.Fonts->AddFontFromMemoryTTF(const_cast<void*>(th.boldTtf), th.boldTtfSize, s.fontPx * os, &fc);
        if (f && th.headTtf) {
            g_fHead = io.Fonts->AddFontFromMemoryTTF(const_cast<void*>(th.headTtf), th.headTtfSize, s.fontPx * th.tabScale * os, &fc);
            g_fTitle = io.Fonts->AddFontFromMemoryTTF(const_cast<void*>(th.headTtf), th.headTtfSize, s.fontPx * th.titleScale * os, &fc);
        }
        if (!f) Log("vrkit: theme font failed - Windows font");
    }
    wchar_t win[MAX_PATH]; char path[MAX_PATH * 2];
    if (!f && GetWindowsDirectoryW(win, MAX_PATH)) {
        for (const wchar_t* name : { L"\\Fonts\\segoeui.ttf", L"\\Fonts\\arial.ttf" }) {
            std::wstring p = std::wstring(win) + name;
            WideCharToMultiByte(CP_UTF8, 0, p.c_str(), -1, path, sizeof(path), nullptr, nullptr);
            if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES && (f = io.Fonts->AddFontFromFileTTF(path, s.fontPx * os))) break;
        }
    }
    if (!f) { ImFontConfig fc; fc.SizePixels = s.fontPx * os; io.Fonts->AddFontDefault(&fc); }
    io.FontGlobalScale = 1.f / os;
    ImGuiStyle& st = ImGui::GetStyle();
    st.WindowRounding = 14.f; st.WindowBorderSize = 0.f; st.WindowPadding = ImVec2(0, 0);
    st.Colors[ImGuiCol_WindowBg] = ImVec4(0.07f, 0.08f, 0.11f, s.backgroundAlpha);
    if (th.enabled) { st.Colors[ImGuiCol_WindowBg] = ImVec4(0, 0, 0, 0); st.WindowRounding = 0.f; }   // the theme draws its own panel
    QueryPerformanceFrequency(&g_qpf); QueryPerformanceCounter(&g_last);
    return true;
}

void ShutdownImGui() {
    if (g_im) { ImGui::DestroyContext(g_im); g_im = nullptr; }
    g_open = false;
}

const Settings& Get() { return g_s; }

bool UpdateInput() {
    if (!g_im) return false;
    static int rehook = 0;
    if ((++rehook % 300) == 1) input::InstallHooks();   // the game may load XInput late
    uint32_t b = input::Poll();
    if (g_open && g_capture && g_capture()) { ImGui::SetCurrentContext(g_im); return true; }   // input goes to the capture
    if (b & input::Toggle) { if (g_open) Close(); else { g_open = true; input::SetBlocking(true); } b &= ~input::Toggle; }
    else if (g_open && (b & input::Back)) { Close(); return false; }
    if (!g_open) return false;
    Navigate(b);
    ImGui::SetCurrentContext(g_im);
    return true;
}

namespace {
// ---- themed menu (Theme.enabled) ----
std::string Upper(const std::string& t) { std::string r = t; for (char& c : r) if (c >= 'a' && c <= 'z') c = (char)(c - 32); return r; }
// width of letter-spaced text
float SpacedW(ImFont* f, float size, const std::string& t, float sp) {
    float w = 0;
    for (size_t i = 0; i < t.size(); ++i) w += f->CalcTextSizeA(size, FLT_MAX, 0, &t[i], &t[i] + 1).x + (i + 1 < t.size() ? sp : 0);
    return w;
}
float DrawSpaced(ImDrawList* dl, ImFont* f, float size, ImVec2 p, ImU32 col, const std::string& t, float sp) {
    const float x0 = p.x;
    for (size_t i = 0; i < t.size(); ++i) {
        dl->AddText(f, size, p, col, &t[i], &t[i] + 1);
        p.x += f->CalcTextSizeA(size, FLT_MAX, 0, &t[i], &t[i] + 1).x + sp;
    }
    return p.x - sp - x0;
}
ImU32 Mul(ImU32 c, float a) { unsigned al = (unsigned)((c >> 24) * a); return (c & 0x00FFFFFF) | (al << 24); }
void Arrow(ImDrawList* dl, float x, float cy, float h, bool right, ImU32 col) {
    if (right) dl->AddTriangleFilled(ImVec2(x, cy - h), ImVec2(x + h * 0.9f, cy), ImVec2(x, cy + h), col);
    else dl->AddTriangleFilled(ImVec2(x + h * 0.9f, cy - h), ImVec2(x, cy), ImVec2(x + h * 0.9f, cy + h), col);
}
// a controller button hint: label in a ring (round for A / B / X / Y, a pill for LB / RB), returns its width
float ButtonHint(ImDrawList* dl, ImFont* f, float size, ImVec2 p, const char* b, ImU32 ring, ImU32 txt) {
    ImVec2 ts = f->CalcTextSizeA(size, FLT_MAX, 0, b);
    const float h = size * 1.0f, cy = p.y + size * 0.55f;
    if (strlen(b) == 1) {
        const float r = h * 0.52f;
        dl->AddCircle(ImVec2(p.x + r, cy), r, ring, 24, 2.f);
        dl->AddText(f, size, ImVec2(p.x + r - ts.x * 0.5f, cy - ts.y * 0.5f), txt, b);
        return r * 2;
    }
    const float w = ts.x + h * 0.7f;
    dl->AddRect(ImVec2(p.x, cy - h * 0.5f), ImVec2(p.x + w, cy + h * 0.5f), ring, h * 0.5f, 0, 2.f);
    dl->AddText(f, size, ImVec2(p.x + (w - ts.x) * 0.5f, cy - ts.y * 0.5f), txt, b);
    return w;
}

void BuildThemed() {
    const Settings& S = g_s;
    const Theme& T = S.theme;
    ImFont* fBody = ImGui::GetFont();
    ImFont* fBold = g_fBold ? g_fBold : fBody;
    ImFont* fHead = g_fHead ? g_fHead : fBody;
    ImFont* fTitle = g_fTitle ? g_fTitle : fHead;
    const float W = (float)S.texW, H = (float)S.texH, fp = S.fontPx, pad = fp * 0.95f, ch = T.chamfer;
    const float sHead = fp * T.tabScale, sTitle = fp * T.titleScale;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const double t = ImGui::GetTime();
    // panel: chamfered outline (top-left, bottom-right cut), vertical gradient
    const ImVec2 P[6] = {ImVec2(ch, 0), ImVec2(W, 0), ImVec2(W, H - ch), ImVec2(W - ch, H), ImVec2(0, H), ImVec2(0, ch)};
    {
        const int strips = 24;
        for (int i = 0; i < strips; ++i) {   // gradient in horizontal strips, clipped to the chamfers
            const float y0 = H * i / strips, y1 = H * (i + 1) / strips;
            const float k = (i + 0.5f) / strips;
            const ImVec4 a = ImGui::ColorConvertU32ToFloat4(T.panelTop), b = ImGui::ColorConvertU32ToFloat4(T.panelBottom);
            const ImU32 c = ImGui::ColorConvertFloat4ToU32(ImVec4(a.x + (b.x - a.x) * k, a.y + (b.y - a.y) * k, a.z + (b.z - a.z) * k, a.w + (b.w - a.w) * k));
            auto xl = [&](float y) { return y < ch ? ch - y : 0.f; };
            auto xr = [&](float y) { return y > H - ch ? W - (y - (H - ch)) : W; };
            const ImVec2 q[4] = {ImVec2(xl(y0), y0), ImVec2(xr(y0), y0), ImVec2(xr(y1), y1), ImVec2(xl(y1), y1)};
            dl->AddConvexPolyFilled(q, 4, c);
        }
    }
    // faint triangle motif (Horizon's triangular patterns), top right
    if (T.triangles) {
        const float s0 = fp * 1.5f;
        for (int r = 0; r < 4; ++r)
            for (int c = 0; c <= r + 2; ++c) {
                const float x = W - pad - c * s0 * 0.5f - r * s0 * 0.5f, y = pad * 0.4f + r * s0 * 0.866f;
                const bool up = (c % 2) == 0;
                const float a = 0.10f - r * 0.022f;
                const ImU32 col = Mul(T.secondary, a);
                if (up) dl->AddTriangle(ImVec2(x, y + s0 * 0.866f), ImVec2(x - s0 * 0.5f, y), ImVec2(x + s0 * 0.5f, y), col, 1.5f);
                else dl->AddTriangle(ImVec2(x, y), ImVec2(x - s0 * 0.5f, y + s0 * 0.866f), ImVec2(x + s0 * 0.5f, y + s0 * 0.866f), col, 1.5f);
            }
    }
    dl->AddPolyline(P, 6, T.border, ImDrawFlags_Closed, 2.f);
    // corner brackets in the accent colour (on the two square corners) + chamfer edges
    const float bl = fp * 1.1f;
    dl->AddLine(ImVec2(W - bl, 1.5f), ImVec2(W - 1.5f, 1.5f), T.corner, 4.f); dl->AddLine(ImVec2(W - 1.5f, 1.5f), ImVec2(W - 1.5f, bl), T.corner, 4.f);
    dl->AddLine(ImVec2(1.5f, H - bl), ImVec2(1.5f, H - 1.5f), T.corner, 4.f); dl->AddLine(ImVec2(1.5f, H - 1.5f), ImVec2(bl, H - 1.5f), T.corner, 4.f);
    dl->AddLine(P[5], P[0], T.corner, 3.f); dl->AddLine(P[2], P[3], T.corner, 3.f);

    // title: HORIZON FORBIDDEN WEST  VR   (version), status on the right under it
    float y = pad * 0.75f;
    float x = pad + ch * 0.4f;
    const float spT = sTitle * T.headSpacing;
    const std::string tm = T.titleMain.empty() ? Upper(S.title) : T.titleMain;
    x += DrawSpaced(dl, fTitle, sTitle, ImVec2(x, y), T.text, tm, spT);
    if (!T.titleAccent.empty()) { x += sTitle * 0.45f; x += DrawSpaced(dl, fTitle, sTitle, ImVec2(x, y), T.accent, T.titleAccent, spT); }
    if (!T.titleSub.empty()) {
        x += sTitle * 0.4f;
        DrawSpaced(dl, fHead, sHead * 0.8f, ImVec2(x, y + sTitle - sHead * 0.95f), T.dim, T.titleSub, sHead * 0.8f * T.headSpacing);
    }
    y += sTitle * 1.05f;
    if (S.statusLine) {
        std::string st = S.statusLine();
        dl->AddText(fBody, fp * 0.72f, ImVec2(pad + ch * 0.4f, y), T.secondary, st.c_str());
    }
    y += fp * 1.15f;
    // tabs: upper case, spaced; selected = bright with an accent bar; LB / RB hints at both ends
    auto pages = Options::Get().Pages();
    const float spH = sHead * T.headSpacing, gap = sHead * 1.3f;
    std::vector<float> tw(pages.size());
    float total = 0;
    for (size_t p = 0; p < pages.size(); ++p) { tw[p] = SpacedW(fHead, sHead, Upper(pages[p]), spH); total += tw[p] + (p ? gap : 0); }
    const float hintW = ButtonHint(dl, fHead, sHead * 0.62f, ImVec2(-1000, -1000), "LB", 0, 0);
    float tx0 = pad + hintW + sHead * 0.6f, tx1 = W - pad - hintW - sHead * 0.6f;
    const bool over = total > tx1 - tx0;
    const float arrowX0 = tx0, arrowX1 = tx1 - sHead * 0.2f;
    if (over) { tx0 += sHead * 0.55f; tx1 -= sHead * 0.55f; }   // room for the more-tabs arrows
    const float avail = tx1 - tx0;
    // scroll so the selected tab is centred when they do not all fit
    float selL = 0;
    for (int p = 0; p < g_page && p < (int)pages.size(); ++p) selL += tw[p] + gap;
    static float s_scroll = 0;
    float target = 0;
    if (over) target = (std::max)(0.f, (std::min)(selL + tw[(std::min)(g_page, (int)pages.size() - 1)] * 0.5f - avail * 0.5f, total - avail));
    s_scroll += (target - s_scroll) * 0.35f;
    const float tabY = y, tabH = sHead * 1.25f;
    ButtonHint(dl, fHead, sHead * 0.62f, ImVec2(pad, tabY + sHead * 0.2f), "LB", T.dim, T.dim);
    ButtonHint(dl, fHead, sHead * 0.62f, ImVec2(W - pad - hintW, tabY + sHead * 0.2f), "RB", T.dim, T.dim);
    dl->PushClipRect(ImVec2(tx0 - 5, tabY - 8), ImVec2(tx1 + 5, tabY + tabH + 12), true);
    x = tx0 - s_scroll;
    for (int p = 0; p < (int)pages.size(); ++p) {
        const bool sel = p == g_page;
        DrawSpaced(dl, fHead, sHead, ImVec2(x, tabY), sel ? T.text : T.dim, Upper(pages[p]), spH);
        if (sel) dl->AddRectFilled(ImVec2(x - 4, tabY + tabH), ImVec2(x + tw[p] + 4, tabY + tabH + 4), T.accent);
        x += tw[p] + gap;
    }
    dl->PopClipRect();
    if (over) {   // more tabs than fit: arrows on the side(s) that have more
        const float h = sHead * 0.22f, cy = tabY + sHead * 0.55f;
        if (s_scroll > 2) Arrow(dl, arrowX0, cy, h, false, T.accent);
        if (s_scroll < total - avail - 2) Arrow(dl, arrowX1, cy, h, true, T.accent);
    }
    y = tabY + tabH + 4;
    // full-width rule: secondary fading out to both sides
    dl->AddRectFilledMultiColor(ImVec2(pad, y), ImVec2(W * 0.5f, y + 2), Mul(T.secondary, 0.f), Mul(T.secondary, 0.55f), Mul(T.secondary, 0.55f), Mul(T.secondary, 0.f));
    dl->AddRectFilledMultiColor(ImVec2(W * 0.5f, y), ImVec2(W - pad, y + 2), Mul(T.secondary, 0.55f), Mul(T.secondary, 0.f), Mul(T.secondary, 0.f), Mul(T.secondary, 0.55f));
    y += fp * 0.7f;

    // rows
    auto items = PageItems(g_page);
    const float rowH = fp * 1.42f, listTop = y, listBottom = H - fp * 5.0f;
    const int visibleRows = (std::max)(1, (int)((listBottom - listTop) / rowH));
    const int first = (std::max)(0, (std::min)(g_sel - visibleRows / 2, (int)items.size() - visibleRows));
    auto& opts = Options::Get().All();
    const float pulse = 0.85f + 0.15f * (float)std::sin(t * 3.0);
    for (int r = first; r < (int)items.size() && r < first + visibleRows; ++r) {
        Option& o = opts[items[r]];
        const float ry = listTop + (r - first) * rowH, mid = ry + rowH * 0.42f;
        const bool sel = r == g_sel;
        if (sel) {
            dl->AddRectFilledMultiColor(ImVec2(pad * 0.5f, ry - 3), ImVec2(W * 0.78f, ry + rowH - 7), Mul(T.selFill, pulse), Mul(T.selFill, 0.f),
                                        Mul(T.selFill, 0.f), Mul(T.selFill, pulse));
            dl->AddRectFilled(ImVec2(pad * 0.5f, ry - 3), ImVec2(pad * 0.5f + 5, ry + rowH - 7), T.accent);
            dl->AddLine(ImVec2(pad * 0.5f, ry + rowH - 7), ImVec2(W - pad * 0.5f, ry + rowH - 7), Mul(T.accent, 0.35f), 1.5f);
        } else if (r + 1 < (int)items.size()) {
            dl->AddLine(ImVec2(pad, ry + rowH - 7), ImVec2(W - pad, ry + rowH - 7), T.faint, 1.f);
        }
        const bool info = o.type == OptType::Action && !(o.onChange || o.onActivate);
        // HFW 0.35: an info row in capitals is a group heading (accent colour, bold, letter-spaced look)
        bool heading = info && !o.label.empty();
        for (char ch : o.label) if (ch >= 'a' && ch <= 'z') { heading = false; break; }
        if (heading)
            dl->AddText(fBold, fp, ImVec2(pad + 4, ry), T.accentHi, o.label.c_str());
        else
            dl->AddText(sel ? fBold : fBody, fp, ImVec2(pad + 10, ry), sel ? T.text : (info ? T.dim : Mul(T.text, 0.86f)), o.label.c_str());
        float vx = W - pad;
        if (o.type == OptType::Action) {
            if (!info) {   // runnable: an arrow (accent when selected)
                const float h = fp * 0.24f;
                Arrow(dl, vx - h, mid, h, true, sel ? T.accent : T.dim);
                vx -= h * 2.2f;
            }
        } else {
            const std::string v = Options::Get().DisplayText(o);
            ImFont* fv = sel ? fBold : fBody;
            const ImVec2 vs = fv->CalcTextSizeA(fp, FLT_MAX, 0, v.c_str());
            if (sel) {
                const float h = fp * 0.2f;
                Arrow(dl, vx - h, mid, h, true, T.accent);
                vx -= h + fp * 0.35f;
                dl->AddText(fv, fp, ImVec2(vx - vs.x, ry), T.accentHi, v.c_str());
                vx -= vs.x + fp * 0.35f + h;
                Arrow(dl, vx, mid, h, false, T.accent);
                vx -= fp * 0.2f;
            } else {
                dl->AddText(fv, fp, ImVec2(vx - vs.x, ry), Mul(T.text, 0.7f), v.c_str());
                vx -= vs.x;
            }
        }
        if (o.needsRestart) {
            const std::string rs = "RESTART";
            const float sz = fp * 0.6f, w = SpacedW(fHead, sz, rs, sz * 0.1f);
            const float bx = vx - w - fp * 0.9f;
            dl->AddRect(ImVec2(bx - 8, mid - sz * 0.62f), ImVec2(bx + w + 8, mid + sz * 0.62f), Mul(T.warn, 0.8f), 3.f, 0, 1.5f);
            DrawSpaced(dl, fHead, sz, ImVec2(bx, mid - sz * 0.55f), T.warn, rs, sz * 0.1f);
        }
    }
    if (items.empty()) dl->AddText(fBody, fp, ImVec2(pad, listTop), T.dim, "(nothing on this page)");
    // scroll marks
    if ((int)items.size() > visibleRows) {
        const float sx = W - pad * 0.45f, sy0 = listTop, sy1 = listTop + visibleRows * rowH - 8;
        dl->AddLine(ImVec2(sx, sy0), ImVec2(sx, sy1), T.faint, 3.f);
        const float k0 = (float)first / items.size(), k1 = (float)(first + visibleRows) / items.size();
        dl->AddLine(ImVec2(sx, sy0 + (sy1 - sy0) * k0), ImVec2(sx, sy0 + (sy1 - sy0) * (std::min)(1.f, k1)), T.accent, 3.f);
    }
    // help box
    const float hy = H - fp * 4.55f, hb = H - fp * 1.75f;
    dl->AddRectFilled(ImVec2(pad * 0.6f, hy - 8), ImVec2(W - pad * 0.6f, hb), T.helpFill);
    dl->AddRectFilled(ImVec2(pad * 0.6f, hy - 8), ImVec2(pad * 0.6f + 3, hb), T.secondary);
    if (!items.empty()) {
        const Option& o = opts[items[(std::min)(g_sel, (int)items.size() - 1)]];
        std::string h = o.help;
        ImGui::SetCursorScreenPos(ImVec2(pad + 6, hy));
        ImGui::PushTextWrapPos(W - pad);
        ImGui::PushFont(fBody);
        ImGui::PushStyleColor(ImGuiCol_Text, Mul(T.text, 0.78f));
        ImGui::TextWrapped("%s", h.c_str());
        ImGui::PopStyleColor(); ImGui::PopFont(); ImGui::PopTextWrapPos();
        if (!o.key.empty()) {   // config key, small, bottom right of the box
            const float sz = fp * 0.6f;
            const ImVec2 ks = fBody->CalcTextSizeA(sz, FLT_MAX, 0, o.key.c_str());
            dl->AddText(fBody, sz, ImVec2(W - pad - ks.x, hb - ks.y - 4), T.dim, o.key.c_str());
        }
    }
    // footer: button hints
    const float fy = H - fp * 1.3f, hs = fp * 0.62f, ls = fp * 0.72f;
    x = pad + ch * 0.3f;
    struct Hint { const char* b; const char* what; };
    const Hint hints[] = {{"A", "CHANGE"}, {"Y", "RESET"}, {"LB", ""}, {"RB", "PAGE"}, {"B", "CLOSE"}};
    for (const Hint& hn : hints) {
        x += ButtonHint(dl, fHead, hs, ImVec2(x, fy), hn.b, T.text, T.text) + fp * (*hn.what ? 0.3f : 0.15f);
        if (*hn.what) x += DrawSpaced(dl, fHead, ls, ImVec2(x, fy - ls * 0.02f), T.dim, hn.what, ls * T.headSpacing) + fp * 0.9f;
    }
}
}  // namespace

void BuildFrame() {
    ImGui::SetCurrentContext(g_im);
    ImGuiIO& io = ImGui::GetIO();
    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    io.DeltaTime = (std::max)(0.001f, (float)(now.QuadPart - g_last.QuadPart) / (float)g_qpf.QuadPart); g_last = now;
    io.DisplaySize = ImVec2((float)g_s.texW, (float)g_s.texH);
    ImGui::NewFrame();
    const float W = (float)g_s.texW, H = (float)g_s.texH, pad = g_s.fontPx * 0.6f;
    ImGui::SetNextWindowPos(ImVec2(0, 0)); ImGui::SetNextWindowSize(ImVec2(W, H));
    ImGui::Begin("##vrkit", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoScrollbar);
    if (g_s.theme.enabled) { BuildThemed(); ImGui::End(); ImGui::Render(); return; }
    const ImU32 cText = IM_COL32(235, 238, 245, 255), cDim = IM_COL32(150, 158, 175, 255), cAcc = IM_COL32(110, 180, 255, 255),
                cSel = IM_COL32(60, 90, 140, 255), cWarn = IM_COL32(255, 190, 90, 255);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    float y = pad;
    // title + status
    dl->AddText(ImVec2(pad, y), cText, g_s.title.c_str());
    if (g_s.statusLine) { std::string st = g_s.statusLine(); ImVec2 ts = ImGui::CalcTextSize(st.c_str()); dl->AddText(ImVec2(W - pad - ts.x, y), cDim, st.c_str()); }
    y += g_s.fontPx * 1.4f;
    // page tabs
    auto pages = Options::Get().Pages();
    float x = pad;
    for (int p = 0; p < (int)pages.size(); ++p) {
        ImVec2 ts = ImGui::CalcTextSize(pages[p].c_str());
        if (p == g_page) dl->AddRectFilled(ImVec2(x - 8, y - 4), ImVec2(x + ts.x + 8, y + ts.y + 4), cSel, 6.f);
        dl->AddText(ImVec2(x, y), p == g_page ? cText : cDim, pages[p].c_str());
        x += ts.x + 28;
    }
    y += g_s.fontPx * 1.5f;
    dl->AddLine(ImVec2(pad, y - 8), ImVec2(W - pad, y - 8), cDim, 2.f);
    // rows (scrolled so the selection stays visible)
    auto items = PageItems(g_page);
    float rowH = g_s.fontPx * 1.35f, listTop = y, listBottom = H - g_s.fontPx * 5.2f;
    int visibleRows = (std::max)(1, (int)((listBottom - listTop) / rowH));
    int first = (std::max)(0, (std::min)(g_sel - visibleRows / 2, (int)items.size() - visibleRows));
    auto& opts = Options::Get().All();
    for (int r = first; r < (int)items.size() && r < first + visibleRows; ++r) {
        Option& o = opts[items[r]];
        float ry = listTop + (r - first) * rowH;
        if (r == g_sel) dl->AddRectFilled(ImVec2(pad * 0.5f, ry - 4), ImVec2(W - pad * 0.5f, ry + rowH - 6), cSel, 6.f);
        dl->AddText(ImVec2(pad, ry), cText, o.label.c_str());
        std::string v = Options::Get().DisplayText(o);
        bool adjustable = o.type != OptType::Action;
        // actions without a function are information rows (their label is the content): no "[ run ]"
        std::string shown = o.type == OptType::Action ? ((o.onChange || o.onActivate) ? "[ run ]" : "") : (r == g_sel && adjustable ? "<  " + v + "  >" : v);
        ImVec2 vs = ImGui::CalcTextSize(shown.c_str());
        float vx = W - pad - vs.x;
        if (o.needsRestart) {
            const char* rs = "restart";
            ImVec2 rsz = ImGui::CalcTextSize(rs);
            dl->AddText(ImVec2(vx - rsz.x - 24, ry), cWarn, rs);
        }
        dl->AddText(ImVec2(vx, ry), r == g_sel ? cAcc : cText, shown.c_str());
    }
    if (items.empty()) dl->AddText(ImVec2(pad, listTop), cDim, "(nothing on this page)");
    // help for the selected option + controls
    float hy = H - g_s.fontPx * 4.6f;
    dl->AddLine(ImVec2(pad, hy - 10), ImVec2(W - pad, hy - 10), cDim, 2.f);
    if (!items.empty()) {
        const Option& o = opts[items[(std::min)(g_sel, (int)items.size() - 1)]];
        std::string h = o.help;
        if (!o.key.empty()) h += (h.empty() ? "" : "   ") + std::string("[") + o.key + "]";
        ImGui::SetCursorScreenPos(ImVec2(pad, hy));
        ImGui::PushTextWrapPos(W - pad);
        ImGui::PushStyleColor(ImGuiCol_Text, cDim);
        ImGui::TextWrapped("%s", h.c_str());
        ImGui::PopStyleColor(); ImGui::PopTextWrapPos();
    }
    const char* keys = "A: change   Y: undo   LB/RB: page   B: close";
    dl->AddText(ImVec2(pad, H - g_s.fontPx * 1.4f), cDim, keys);
    ImGui::End();
    ImGui::Render();
}

bool IsOpen() { return g_open; }
void SetInputCapture(std::function<bool()> c) { g_capture = std::move(c); }
int PageCount() { return (int)Options::Get().Pages().size(); }
int RowCount(int page) { return (int)PageItems(page).size(); }
void GetSelection(int& page, int& row) { page = g_page; row = g_sel; }
void SetSelection(int page, int row) { g_page = page; g_sel = row; }
void SetOpen(bool open) { if (open == g_open) return; if (open) { g_open = true; input::SetBlocking(true); } else Close(); }

} } } // namespace vrkit::menu::core
