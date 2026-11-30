#include "ui_probe.h"
#include "render_size.h"

#include <windows.h>

#include <atomic>
#include <cstdio>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <vector>
#include <cstring>
#include <utility>

#include "config.h"
#include "log.h"
#include "camhook.h"
#include "stackdump.h"
#include "MinHook.h"
#include "hud_layer.h"
#include "vrs.h"

namespace ui_probe {
namespace {

struct ResInfo { ID3D12Resource* res = nullptr; UINT w = 0, h = 0; DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN; };
std::shared_mutex g_viewLock;
std::unordered_map<SIZE_T, ResInfo> g_rtvs, g_uavs;

enum Ev : uint8_t { kSetRT, kDraw, kDispatch, kCopy, kClear, kExec, kPso, kUavDispatch };
struct Event { Ev type; DWORD tid; void* cl; ResInfo r; UINT n; void* extra; };
std::mutex g_evLock;
std::vector<Event> g_ev;
std::atomic<int> g_capture{0};   // presents left to capture
std::atomic<bool> g_dump{false};
ID3D12Resource* g_bb[4] = {};

using CreateRTV_t = void(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Resource*, const D3D12_RENDER_TARGET_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
using CreateUAV_t = void(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Resource*, ID3D12Resource*, const D3D12_UNORDERED_ACCESS_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
using CopyDescS_t = void(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_DESCRIPTOR_HEAP_TYPE);
using CopyDesc_t = void(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, const UINT*, UINT,
                                           const D3D12_CPU_DESCRIPTOR_HANDLE*, const UINT*, D3D12_DESCRIPTOR_HEAP_TYPE);
CopyDescS_t o_CopyDescS; CopyDesc_t o_CopyDesc;
std::atomic<long> g_rtvCopies{0}, g_unknownBinds{0};
std::atomic<long> g_rtvMhCalls{0};  // HFW: runtime CreateRenderTargetView calls seen by the function hook
UINT g_rtvInc = 0;
using OMSetRT_t = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, BOOL, const D3D12_CPU_DESCRIPTOR_HANDLE*);
using Draw_t = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, UINT, UINT, UINT);
using DrawIdx_t = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, UINT, UINT, INT, UINT);
using Dispatch_t = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, UINT, UINT);
using CopyRes_t = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12Resource*, ID3D12Resource*);
using CopyTex_t = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, const D3D12_TEXTURE_COPY_LOCATION*, UINT, UINT, UINT, const D3D12_TEXTURE_COPY_LOCATION*, const D3D12_BOX*);
using ClearRTV_t = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, D3D12_CPU_DESCRIPTOR_HANDLE, const FLOAT*, UINT, const D3D12_RECT*);
using SetPso_t = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12PipelineState*);
using Exec_t = void(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
using ExecInd_t = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12CommandSignature*, UINT, ID3D12Resource*, UINT64, ID3D12Resource*, UINT64);
ExecInd_t o_ExecInd;
Draw_t d_Draw; DrawIdx_t d_DrawIdx; Dispatch_t d_Dispatch; ExecInd_t d_ExecInd;  // per-list (driver DDI) vtables
using BeginRP_t = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList4*, UINT, const D3D12_RENDER_PASS_RENDER_TARGET_DESC*,
                                          const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC*, D3D12_RENDER_PASS_FLAGS);
BeginRP_t o_BeginRP = nullptr;
using Reset_t = HRESULT(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12CommandAllocator*, ID3D12PipelineState*);
Reset_t o_Reset;
using SetCRDT_t = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, D3D12_GPU_DESCRIPTOR_HANDLE);
CreateRTV_t o_CreateRTV; CreateUAV_t o_CreateUAV; OMSetRT_t o_OMSetRT; Draw_t o_Draw; DrawIdx_t o_DrawIdx;
Dispatch_t o_Dispatch; CopyRes_t o_CopyRes; CopyTex_t o_CopyTex; ClearRTV_t o_ClearRTV; SetPso_t o_SetPso; Exec_t o_Exec;

// frame structure (test 023): ... tonemap -> backbuffer, UI target (2048x1152 RGBA8) , backbuffer, backbuffer
ID3D12Device* g_dev = nullptr;
ID3D12CommandQueue* g_queue = nullptr;
std::atomic<ID3D12Resource*> g_uiRt{nullptr};
std::atomic<int> g_block{0};            // dev: hfwvr_uiblock.trigger k -> the k-th backbuffer bind of a list goes to a scratch target
std::atomic<bool> g_uiDump{false};      // dev: hfwvr_uidump.trigger -> UI target saved at the next present
ID3D12Resource* g_scratch = nullptr;
ID3D12Resource* g_scratch16 = nullptr;      // RGBA16F scratch (mode -2)
ID3D12DescriptorHeap* g_scratch16Heap = nullptr;
ID3D12DescriptorHeap* g_scratchHeap = nullptr;
struct ListBB { void* cl; int binds; bool sawUi; bool sawUiClear; bool sawHdr; bool outputDone; };
thread_local ListBB t_lb{nullptr, 0, false, false, false, false};
// HFWVR (flash fix, 2026-11-22): the scene's output pass is the first swap-chain bind after a full-size HDR bind in
// RECORDING order across command lists - not only within one list. A frame whose output pass sat in a list without the
// HDR bind had its scene drawn into the HUD texture (one-frame scene flash on the HUD panel, user report).
std::atomic<bool> g_hdrPending{false};
std::atomic<long> g_outThisFrame{0}, g_framesNoOut{0}, g_framesMultiOut{0}, g_framesOneOut{0}, g_outByGlobal{0};
std::atomic<long> g_blocked{0};

bool IsBackbuffer(ID3D12Resource* r) {
    for (auto* b : g_bb) if (b && b == r) return true;
    return false;
}
bool EnsureScratch(UINT w, UINT h, DXGI_FORMAT f) {
    if (g_scratch) return true;
    if (!g_dev) return false;
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = w, d.Height = h, d.DepthOrArraySize = 1, d.MipLevels = 1, d.Format = f, d.SampleDesc.Count = 1;
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    if (FAILED(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&g_scratch))))
        return false;
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
    if (FAILED(g_dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_scratchHeap)))) return false;
    o_CreateRTV(g_dev, g_scratch, nullptr, g_scratchHeap->GetCPUDescriptorHandleForHeapStart());
    return true;
}

std::shared_mutex g_drvLock;
std::unordered_map<void*, bool> g_drvVts;
bool IsDrvVt(void** vt) {
    std::shared_lock<std::shared_mutex> l(g_drvLock);
    auto it = g_drvVts.find(vt);
    return it != g_drvVts.end() && it->second;
}

thread_local bool t_inUi = false;
thread_local int t_ownWork = 0;  // inside the Present hook: our own command lists (HUD composite, menu, XR copies)
std::atomic<long> g_widgetCalls{0};
thread_local D3D12_CPU_DESCRIPTOR_HANDLE t_rtv{0};  // last single RTV bound on this thread (game handle)
// user Nov 25 (minimap + quest text in the eye image's lower-left corner after one load): the swap chain bind the UI
// renderer draws through was left on the game buffer (taken as the scene output pass) -> Hk_UiRender redirects it.
thread_local bool t_bbToHud = false;              // the last bind on this thread already goes to the HUD texture
thread_local D3D12_CPU_DESCRIPTOR_HANDLE t_dsv{0}; thread_local bool t_hasDsv = false;
std::atomic<long> g_uiLateRedirects{0}, g_multiRedirects{0};
// dev (user Nov 25, In Ashes save): hfwvr_bindtrace.trigger -> every swap chain bind and renderInstances call of the next
// 2 frames logged with what the HUD redirect decided
std::atomic<int> g_trace{0};
std::atomic<long> g_traceN{0};
#define TRACE_BIND(...) do { if (g_trace.load(std::memory_order_relaxed) > 0 && g_traceN.fetch_add(1) < 4000) LOG(__VA_ARGS__); } while (0)

bool EnsureScratch16(UINT w, UINT h) {
    if (g_scratch16) return true;
    if (!g_dev) return false;
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = w, d.Height = h, d.DepthOrArraySize = 1, d.MipLevels = 1, d.Format = DXGI_FORMAT_R16G16B16A16_FLOAT, d.SampleDesc.Count = 1;
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    if (FAILED(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&g_scratch16))))
        return false;
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
    if (FAILED(g_dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_scratch16Heap)))) return false;
    o_CreateRTV(g_dev, g_scratch16, nullptr, g_scratch16Heap->GetCPUDescriptorHandleForHeapStart());
    return true;
}

thread_local void* t_cl = nullptr;
thread_local ResInfo t_rt;
thread_local UINT t_nrt = 0;

ResInfo Info(ID3D12Resource* r) {
    ResInfo i{r};
    if (r) {
        D3D12_RESOURCE_DESC d = r->GetDesc();
        i.w = (UINT)d.Width, i.h = d.Height, i.fmt = d.Format;
    }
    return i;
}
void Add(Ev t, void* cl, const ResInfo& r, UINT n, void* extra = nullptr) {
    if (g_capture.load(std::memory_order_relaxed) <= 0) return;
    std::lock_guard<std::mutex> l(g_evLock);
    if (g_ev.size() > 200000) return;
    if (t == kDraw && !g_ev.empty()) {  // merge consecutive draws of the same list / target
        for (size_t k = g_ev.size(); k-- > 0 && k + 64 > g_ev.size();) {
            Event& e = g_ev[k];
            if (e.cl != cl) continue;
            if (e.type == kDraw && e.r.res == r.res) { e.n += n; return; }
            break;
        }
    }
    g_ev.push_back(Event{t, GetCurrentThreadId(), cl, r, n, extra});
}

void STDMETHODCALLTYPE Hk_CreateRTV(ID3D12Device* d, ID3D12Resource* r, const D3D12_RENDER_TARGET_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE h) {
    o_CreateRTV(d, r, desc, h);
    std::unique_lock<std::shared_mutex> l(g_viewLock);
    g_rtvs[h.ptr] = Info(r);
}
// HFW (test 012: 246k binds with "unknown RTV"): the game creates most of its render target views right after device
// creation, long before the swap chain (where OnDevice hooks the real device). EarlyDevice hooks view creation on
// the device the game holds (Streamline's proxy) as soon as it exists; one trampoline set per distinct vtable.
template <int N> struct EarlyViews {
    static inline CreateRTV_t rtv = nullptr;
    static inline CreateUAV_t uav = nullptr;
    static void STDMETHODCALLTYPE Rtv(ID3D12Device* d, ID3D12Resource* r, const D3D12_RENDER_TARGET_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE h) {
        rtv(d, r, desc, h);
        std::unique_lock<std::shared_mutex> l(g_viewLock);
        g_rtvs[h.ptr] = Info(r);
    }
    static void STDMETHODCALLTYPE Uav(ID3D12Device* d, ID3D12Resource* r, ID3D12Resource* c, const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE h) {
        uav(d, r, c, desc, h);
        std::unique_lock<std::shared_mutex> l(g_viewLock);
        g_uavs[h.ptr] = Info(r);
    }
};
void STDMETHODCALLTYPE Hk_CreateUAV(ID3D12Device* d, ID3D12Resource* r, ID3D12Resource* c, const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE h) {
    o_CreateUAV(d, r, c, desc, h);
    std::unique_lock<std::shared_mutex> l(g_viewLock);
    g_uavs[h.ptr] = Info(r);
}
void PatchListVtable(void** vt);
std::mutex g_vtLock;
std::unordered_map<void*, int> g_seenVts;
void NoteVtable(ID3D12GraphicsCommandList* cl) {
    void** vt = *reinterpret_cast<void***>(cl);
    std::lock_guard<std::mutex> l(g_vtLock);
    if (g_seenVts.count(vt)) return;
    g_seenVts[vt] = 1;
    if (g_seenVts.size() > 6) { PatchListVtable(vt); return; }
    char d[64] = "?";
    HMODULE m = nullptr;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)vt[12], &m) && m) {
        char name[MAX_PATH];
        GetModuleFileNameA(m, name, MAX_PATH);
        const char* b = strrchr(name, '\\');
        snprintf(d, sizeof(d), "%s", b ? b + 1 : name);
    }
    LOG("UI probe: command list vtable %p seen (Draw in %s, list type %d) - patching", vt, d, (int)cl->GetType());
    PatchListVtable(vt);
}

void STDMETHODCALLTYPE Hk_CopyDescS(ID3D12Device* d, UINT n, D3D12_CPU_DESCRIPTOR_HANDLE dst, D3D12_CPU_DESCRIPTOR_HANDLE src,
                                    D3D12_DESCRIPTOR_HEAP_TYPE t) {
    o_CopyDescS(d, n, dst, src, t);
    if (t != D3D12_DESCRIPTOR_HEAP_TYPE_RTV || !g_rtvInc) return;
    std::unique_lock<std::shared_mutex> l(g_viewLock);
    for (UINT i = 0; i < n; ++i) {
        auto it = g_rtvs.find(src.ptr + (SIZE_T)i * g_rtvInc);
        if (it != g_rtvs.end()) g_rtvs[dst.ptr + (SIZE_T)i * g_rtvInc] = it->second;
    }
    g_rtvCopies.fetch_add(n, std::memory_order_relaxed);
}
void STDMETHODCALLTYPE Hk_CopyDesc(ID3D12Device* d, UINT nd, const D3D12_CPU_DESCRIPTOR_HANDLE* ds, const UINT* dsz, UINT ns,
                                   const D3D12_CPU_DESCRIPTOR_HANDLE* ss, const UINT* ssz, D3D12_DESCRIPTOR_HEAP_TYPE t) {
    o_CopyDesc(d, nd, ds, dsz, ns, ss, ssz, t);
    if (t != D3D12_DESCRIPTOR_HEAP_TYPE_RTV || !g_rtvInc) return;
    // flatten both range lists
    std::vector<SIZE_T> src, dst;
    for (UINT i = 0; i < ns; ++i) for (UINT k = 0; k < (ssz ? ssz[i] : 1); ++k) src.push_back(ss[i].ptr + (SIZE_T)k * g_rtvInc);
    for (UINT i = 0; i < nd; ++i) for (UINT k = 0; k < (dsz ? dsz[i] : 1); ++k) dst.push_back(ds[i].ptr + (SIZE_T)k * g_rtvInc);
    std::unique_lock<std::shared_mutex> l(g_viewLock);
    for (size_t i = 0; i < src.size() && i < dst.size(); ++i) {
        auto it = g_rtvs.find(src[i]);
        if (it != g_rtvs.end()) g_rtvs[dst[i]] = it->second;
    }
    g_rtvCopies.fetch_add((long)dst.size(), std::memory_order_relaxed);
}

extern std::atomic<ID3D12Resource*> g_hudRt;
extern std::atomic<ID3D12Resource*> g_uiCands[4];
bool IsHudRes(ID3D12Resource* r);
extern std::atomic<long> g_candBinds[4];
extern std::atomic<long> g_hudRedirects;
extern thread_local ID3D12GraphicsCommandList* t_curCl;
extern thread_local ID3D12Resource* t_curRt;
void STDMETHODCALLTYPE Hk_OMSetRT(ID3D12GraphicsCommandList* cl, UINT n, const D3D12_CPU_DESCRIPTOR_HANDLE* rtvs, BOOL range, const D3D12_CPU_DESCRIPTOR_HANDLE* dsv) {
    if (g_capture.load(std::memory_order_relaxed) > 0) NoteVtable(cl);
    ResInfo r{};
    if (n == 1 && rtvs) {
        std::shared_lock<std::shared_mutex> l(g_viewLock);
        auto it = g_rtvs.find(rtvs[0].ptr);
        if (it != g_rtvs.end()) r = it->second;
    }
    t_curCl = cl;
    t_curRt = r.res;
    if (r.res) for (int k = 0; k < 4; ++k) if (g_uiCands[k].load(std::memory_order_relaxed) == r.res) { g_candBinds[k].fetch_add(1, std::memory_order_relaxed); break; }
    if (r.res && vr::g_config.hudLayer && !t_ownWork && IsHudRes(r.res)) {
        D3D12_CPU_DESCRIPTOR_HANDLE hs;
        if (hud::RedirectRtvSrgb(r.w, r.h, &hs)) {   // HFW: the game's UI draws go into the HUD layer texture
            o_OMSetRT(cl, 1, &hs, FALSE, dsv);
            g_hudRedirects.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
    if (t_lb.cl != cl) t_lb = ListBB{cl, 0, false, false, false, false};
    if (n >= 1 && rtvs && !r.res) g_unknownBinds.fetch_add(1, std::memory_order_relaxed);
    if (g_trace.load(std::memory_order_relaxed) > 0 && rtvs && (n != 1 || !r.res)) {
        std::string d;
        { std::shared_lock<std::shared_mutex> l(g_viewLock);
          for (UINT i = 0; i < n && i < 8; ++i) {
              const SIZE_T h = range ? rtvs[0].ptr + (SIZE_T)i * g_rtvInc : rtvs[i].ptr;
              auto it = g_rtvs.find(h);
              char b[96];
              if (it == g_rtvs.end()) snprintf(b, sizeof b, " [%u: unknown %llX]", i, (unsigned long long)h);
              else snprintf(b, sizeof b, " [%u: %p %ux%u fmt %d%s]", i, it->second.res, it->second.w, it->second.h, (int)it->second.fmt, IsBackbuffer(it->second.res) ? " BB" : "");
              d += b;
          } }
        TRACE_BIND("TRACE bind: list %p thread %lu n %u range %d dsv %d%s%s", cl, GetCurrentThreadId(), n, (int)range, dsv ? 1 : 0, d.c_str(), t_inUi ? " (inUi)" : "");
    }
    D3D12_CPU_DESCRIPTOR_HANDLE sub;
    if (n == 1 && rtvs) t_rtv = rtvs[0];
    t_bbToHud = false; t_hasDsv = dsv != nullptr; if (dsv) t_dsv = *dsv;
    // user Nov 25 (In Ashes save, test 121): the minimap and quest tracker are drawn with TWO targets - the swap chain
    // buffer + a full-size R8G8 mask. Only single-target binds were redirected, so they landed in the eye image's
    // lower-left corner. Slot 0 -> the HUD texture, the other targets stay the game's.
    constexpr bool kCdBackbufferHud = false;  // HFW: the game never binds the swap chain buffer (test 020)
    if (kCdBackbufferHud && n >= 2 && n <= 8 && rtvs && vr::g_config.hudLayer && !t_ownWork && g_block.load(std::memory_order_relaxed) == 0) {
        ResInfo r0{};
        { std::shared_lock<std::shared_mutex> l(g_viewLock);
          auto it = g_rtvs.find(rtvs[0].ptr);
          if (it != g_rtvs.end()) r0 = it->second; }
        D3D12_CPU_DESCRIPTOR_HANDLE hs[8];
        if (r0.res && IsBackbuffer(r0.res) && hud::RedirectRtv(r0.w, r0.h, &hs[0])) {
            for (UINT i = 1; i < n; ++i) hs[i].ptr = range ? rtvs[0].ptr + (SIZE_T)i * g_rtvInc : rtvs[i].ptr;
            o_OMSetRT(cl, n, hs, FALSE, dsv);
            t_cl = cl, t_rt = r0, t_nrt = n; t_bbToHud = true;
            const long k = g_multiRedirects.fetch_add(1);
            if (k < 2 || (k % 20000) == 0) LOG("HUD: UI bind with %u targets (swap chain buffer + mask) -> HUD texture (%ld so far)", n, k + 1);
            TRACE_BIND("TRACE bind: list %p thread %lu n %u BB in slot 0 -> HUD", cl, GetCurrentThreadId(), n);
            return;
        }
    }
    if (t_inUi && g_block.load(std::memory_order_relaxed) < 100 && r.res && IsBackbuffer(r.res) && hud::RedirectRtv(r.w, r.h, &sub)) {  // UI draws -> HUD texture
        o_OMSetRT(cl, 1, &sub, FALSE, nullptr);
        t_cl = cl, t_rt = r; t_bbToHud = true;
        TRACE_BIND("TRACE bind: list %p thread %lu BB %ux%u -> HUD (inside renderInstances)", cl, GetCurrentThreadId(), r.w, r.h);
        return;
    }
    if (g_trace.load(std::memory_order_relaxed) > 0 && r.res && !IsBackbuffer(r.res))
        TRACE_BIND("TRACE bind: list %p thread %lu RT %p %ux%u fmt %d n %u%s", cl, GetCurrentThreadId(), r.res, r.w, r.h, (int)r.fmt, n, t_inUi ? " (inUi)" : "");
    if (r.res && r.fmt == DXGI_FORMAT_R16G16B16A16_FLOAT && r.w >= 1024 && !IsBackbuffer(r.res)) {
        t_lb.sawHdr = true;
        if (!t_ownWork) g_hdrPending.store(true, std::memory_order_relaxed);
    }
    if (kCdBackbufferHud && r.res && IsBackbuffer(r.res) && !t_ownWork && g_block.load(std::memory_order_relaxed) == 0 && vr::g_config.hudLayer) {
        // HUD layer (test 037): the first swap chain bind after the HDR chain is the scene's output pass; every other
        // swap chain bind is the UI (dozens per frame) -> those draw into the HUD texture.
        ++t_lb.binds;
        const bool pending = g_hdrPending.exchange(false, std::memory_order_relaxed);
        const bool output = pending;
        if (output) {
            if (!(t_lb.sawHdr && !t_lb.outputDone)) g_outByGlobal.fetch_add(1, std::memory_order_relaxed);
            t_lb.outputDone = true;
            g_outThisFrame.fetch_add(1, std::memory_order_relaxed);
        }
        TRACE_BIND("TRACE bind: list %p thread %lu BB %ux%u bind #%d -> %s", cl, GetCurrentThreadId(), r.w, r.h, t_lb.binds, output ? "SCENE OUTPUT (kept)" : "HUD");
        if (!output && hud::RedirectRtv(r.w, r.h, &sub)) {
            o_OMSetRT(cl, 1, &sub, FALSE, nullptr);
            t_cl = cl, t_rt = r; t_bbToHud = true;
            return;
        }
    } else if (r.res && IsBackbuffer(r.res)) {
        ++t_lb.binds;
        const int blk = g_block.load(std::memory_order_relaxed);
        const bool pick = blk >= 200 ? t_lb.binds >= blk - 200 : t_lb.binds == blk - 100;  // 2xx: bind #xx and later
        if (blk >= 100 && pick && hud::RedirectRtv(r.w, r.h, &sub)) {  // dev: this bind -> HUD texture
            rtvs = &sub;
            g_blocked.fetch_add(1, std::memory_order_relaxed);
        } else if (blk > 0 && blk < 100 && t_lb.binds == blk && EnsureScratch(r.w, r.h, r.fmt)) {
            sub = g_scratchHeap->GetCPUDescriptorHandleForHeapStart();
            rtvs = &sub;
            g_blocked.fetch_add(1, std::memory_order_relaxed);
        }
    } else if (r.res && t_lb.binds >= 1 && !t_lb.sawUi && r.fmt == DXGI_FORMAT_R8G8B8A8_UNORM) {
        t_lb.sawUi = true;
        vrs::ExcludeTarget(1, r.res);
        if (g_uiRt.exchange(r.res) != r.res) LOG("UI probe: UI target candidate %p %ux%u fmt %d", r.res, r.w, r.h, (int)r.fmt);
    }
    if (r.res && g_block.load(std::memory_order_relaxed) == -2 && r.fmt == DXGI_FORMAT_R16G16B16A16_FLOAT && r.w >= 1024 &&
        EnsureScratch16(r.w, r.h) && r.w == (UINT)g_scratch16->GetDesc().Width) {  // dev: every full-size HDR target -> scratch
        sub = g_scratch16Heap->GetCPUDescriptorHandleForHeapStart();
        rtvs = &sub;
        g_blocked.fetch_add(1, std::memory_order_relaxed);
    }
    if (r.res && r.res == g_uiRt.load(std::memory_order_relaxed) && g_block.load(std::memory_order_relaxed) == -1 &&
        EnsureScratch(r.w, r.h, r.fmt)) {  // dev: the UI target's pass draws into the scratch target (cleared once per list)
        sub = g_scratchHeap->GetCPUDescriptorHandleForHeapStart();
        rtvs = &sub;
        if (!t_lb.sawUiClear) {
            t_lb.sawUiClear = true;
            const FLOAT zero[4] = {0, 0, 0, 0};
            o_ClearRTV(cl, sub, zero, 0, nullptr);
        }
        g_blocked.fetch_add(1, std::memory_order_relaxed);
    }
    o_OMSetRT(cl, n, rtvs, range, dsv);
    t_cl = cl, t_rt = r, t_nrt = n;
    if (g_capture.load(std::memory_order_relaxed) <= 0) return;
    t_cl = cl, t_rt = r, t_nrt = n;
    Add(kSetRT, cl, r, n, dsv ? (void*)1 : nullptr);
}
void CountCandDraw(ID3D12GraphicsCommandList* cl);
void STDMETHODCALLTYPE Hk_Draw(ID3D12GraphicsCommandList* cl, UINT a, UINT b, UINT c, UINT d) {
    {
        void** vt = *reinterpret_cast<void***>(cl);
        if (d_Draw && vt[12] == (void*)&Hk_Draw) {
            if (IsDrvVt(vt)) d_Draw(cl, a, b, c, d);
            else o_Draw(cl, a, b, c, d);
        } else {
            o_Draw(cl, a, b, c, d);
        }
    }
    CountCandDraw(cl);
    if (g_capture.load(std::memory_order_relaxed) > 0) Add(kDraw, cl, t_cl == cl ? t_rt : ResInfo{}, 1);
}
void STDMETHODCALLTYPE Hk_DrawIdx(ID3D12GraphicsCommandList* cl, UINT a, UINT b, UINT c, INT d, UINT e) {
    {
        void** vt = *reinterpret_cast<void***>(cl);
        if (d_DrawIdx && vt[13] == (void*)&Hk_DrawIdx) {
            if (IsDrvVt(vt)) d_DrawIdx(cl, a, b, c, d, e);
            else o_DrawIdx(cl, a, b, c, d, e);
        } else {
            o_DrawIdx(cl, a, b, c, d, e);
        }
    }
    CountCandDraw(cl);
    if (g_capture.load(std::memory_order_relaxed) > 0) Add(kDraw, cl, t_cl == cl ? t_rt : ResInfo{}, 1);
}
HRESULT STDMETHODCALLTYPE Hk_Reset(ID3D12GraphicsCommandList* cl, ID3D12CommandAllocator* a, ID3D12PipelineState* p);
std::atomic<long> g_rpCalls{0}, g_rpBB{0};
void STDMETHODCALLTYPE Hk_BeginRP(ID3D12GraphicsCommandList4* cl, UINT n, const D3D12_RENDER_PASS_RENDER_TARGET_DESC* rts,
                                  const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC* ds, D3D12_RENDER_PASS_FLAGS flags) {
    g_rpCalls.fetch_add(1, std::memory_order_relaxed);
    ResInfo r{};
    if (n >= 1 && rts) {
        std::shared_lock<std::shared_mutex> l(g_viewLock);
        auto it = g_rtvs.find(rts[0].cpuDescriptor.ptr);
        if (it != g_rtvs.end()) r = it->second;
    }
    if (r.res && IsBackbuffer(r.res)) g_rpBB.fetch_add(1, std::memory_order_relaxed);
    if (g_capture.load(std::memory_order_relaxed) > 0) Add(kSetRT, cl, r, 100 + n, ds ? (void*)1 : nullptr);  // n >= 100: render pass
    o_BeginRP(cl, n, rts, ds, flags);
}
void STDMETHODCALLTYPE Hk_ExecInd(ID3D12GraphicsCommandList* cl, ID3D12CommandSignature* sig, UINT n, ID3D12Resource* a, UINT64 ao,
                                   ID3D12Resource* c, UINT64 co) {
    if (d_ExecInd && IsDrvVt(*reinterpret_cast<void***>(cl))) d_ExecInd(cl, sig, n, a, ao, c, co);
    else o_ExecInd(cl, sig, n, a, ao, c, co);
    if (g_capture.load(std::memory_order_relaxed) > 0) Add(kDraw, cl, t_cl == cl ? t_rt : ResInfo{}, 1);
}
void STDMETHODCALLTYPE Hk_Dispatch(ID3D12GraphicsCommandList* cl, UINT x, UINT y, UINT z) {
    {
        void** vt = *reinterpret_cast<void***>(cl);
        if (d_Dispatch && vt[14] == (void*)&Hk_Dispatch) {
            if (IsDrvVt(vt)) d_Dispatch(cl, x, y, z);
            else o_Dispatch(cl, x, y, z);
        } else {
            o_Dispatch(cl, x, y, z);
        }
    }
    if (g_capture.load(std::memory_order_relaxed) > 0) Add(kDispatch, cl, ResInfo{}, x * y * z);
}
// HFWVR dev (user Nov 23: which of the game's effects keep a history?): hfwvr_copylog.trigger -> for 3 s, every texture
// copy between two textures of the same description (the usual "work texture -> history" copy) is counted per
// destination and listed. g_copyLogUntil = GetTickCount64 deadline.
std::atomic<ULONGLONG> g_copyLogUntil{0};
struct CopyStat { ID3D12Resource* dst; ID3D12Resource* src; D3D12_RESOURCE_DESC d; long n; int kind; };
std::vector<CopyStat> g_copyStats;
std::mutex g_copyMutex;
void NoteCopy(ID3D12Resource* dst, ID3D12Resource* src, int kind) {
    if (!dst || !src || GetTickCount64() > g_copyLogUntil.load(std::memory_order_relaxed)) return;
    const D3D12_RESOURCE_DESC a = dst->GetDesc(), b = src->GetDesc();
    if (a.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER || a.Width != b.Width || a.Height != b.Height || a.Format != b.Format ||
        a.DepthOrArraySize != b.DepthOrArraySize)
        return;
    std::lock_guard<std::mutex> lock(g_copyMutex);
    for (auto& c : g_copyStats)
        if (c.dst == dst) { ++c.n; return; }
    if (g_copyStats.size() < 200) g_copyStats.push_back({dst, src, a, 1, kind});
}
void STDMETHODCALLTYPE Hk_CopyRes(ID3D12GraphicsCommandList* cl, ID3D12Resource* dst, ID3D12Resource* src) {
    o_CopyRes(cl, dst, src);
    NoteCopy(dst, src, 0);
    if (g_capture.load(std::memory_order_relaxed) > 0) Add(kCopy, cl, Info(dst), 0, src);
}
void STDMETHODCALLTYPE Hk_CopyTex(ID3D12GraphicsCommandList* cl, const D3D12_TEXTURE_COPY_LOCATION* dst, UINT x, UINT y, UINT z,
                                  const D3D12_TEXTURE_COPY_LOCATION* src, const D3D12_BOX* box) {
    o_CopyTex(cl, dst, x, y, z, src, box);
    if (dst && src && dst->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX && src->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX)
        NoteCopy(dst->pResource, src->pResource, 1);
    if (g_capture.load(std::memory_order_relaxed) > 0 && dst) Add(kCopy, cl, Info(dst->pResource), 1, src ? src->pResource : nullptr);
}
// HFW (test 020): the HUD seems to be drawn into its own back-buffer-sized RGBA8 sRGB target that the game clears every
// frame and composites in the final pass. Candidates = game-cleared RGBA8 targets of the swap chain size.
std::atomic<ID3D12Resource*> g_uiCands[4] = {};   // distinct candidates (dev dump)
std::atomic<long> g_uiCandClears{0};
// HFW HUD layer (test 022: candidate c1 = the HUD with alpha, the other candidate is a full-frame layer): the HUD
// target is the candidate with the most draws per frame; its binds and clears are redirected into the HUD texture.
std::atomic<long> g_candDraws[4] = {};
std::atomic<long> g_candBinds[4] = {}, g_candClearN[4] = {};
std::atomic<ID3D12Resource*> g_hudRt{nullptr};
std::atomic<bool> g_candHud[4] = {};   // HFW: candidates confirmed as UI targets (the game alternates between a pool of them)
std::atomic<long> g_hudClearSkips{0};
bool IsHudRes(ID3D12Resource* r) {
    if (!r) return false;
    for (int k = 0; k < 4; ++k)
        if (g_candHud[k].load(std::memory_order_relaxed) && g_uiCands[k].load(std::memory_order_relaxed) == r) return true;
    return false;
}
std::atomic<long> g_hudRedirects{0}, g_hudClears{0};
thread_local ID3D12GraphicsCommandList* t_curCl = nullptr;
thread_local ID3D12Resource* t_curRt = nullptr;
void CountCandDraw(ID3D12GraphicsCommandList* cl) {
    if (t_curCl != cl || !t_curRt) return;
    for (int k = 0; k < 4; ++k)
        if (g_uiCands[k].load(std::memory_order_relaxed) == t_curRt) { g_candDraws[k].fetch_add(1, std::memory_order_relaxed); return; }
}
void STDMETHODCALLTYPE Hk_ClearRTV(ID3D12GraphicsCommandList* cl, D3D12_CPU_DESCRIPTOR_HANDLE h, const FLOAT* c, UINT n, const D3D12_RECT* r) {
    o_ClearRTV(cl, h, c, n, r);
    ResInfo ri{};
    {
        std::shared_lock<std::shared_mutex> l(g_viewLock);
        auto it = g_rtvs.find(h.ptr);
        if (it != g_rtvs.end()) ri = it->second;
    }
    if (ri.res && vr::g_config.hudLayer && !t_ownWork && IsHudRes(ri.res)) {
        D3D12_CPU_DESCRIPTOR_HANDLE hs;
        if (!hud::AllowGameClear(ri.res)) g_hudClearSkips.fetch_add(1, std::memory_order_relaxed);  // a second UI target this frame draws on top
        else if (hud::RedirectRtvSrgb(ri.w, ri.h, &hs)) {
            const FLOAT zero[4] = {0, 0, 0, 0};
            o_ClearRTV(cl, hs, c ? c : zero, n, r);  // the HUD texture starts each frame where the game's UI target does
            g_hudClears.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (ri.res && !t_ownWork && !IsBackbuffer(ri.res) && (ri.fmt == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || ri.fmt == DXGI_FORMAT_R8G8B8A8_UNORM)) {
        UINT bw = 0, bh = 0;
        render_size::BackbufferSize(&bw, &bh);
        static std::atomic<UINT> s_candW{0}, s_candH{0};
        if (s_candW.exchange(bw) != bw || s_candH.exchange(bh) != bh)
        {
            for (auto& k : g_uiCands) k = nullptr;  // size changed: older candidates may be released
            for (auto& d : g_candDraws) d = 0;
            for (auto& d : g_candHud) d = false;
            if (g_hudRt.exchange(nullptr)) LOG("HUD: UI target size changed - looking for it again");
        }
        if (ri.w == bw && ri.h == bh) {
            g_uiCandClears.fetch_add(1, std::memory_order_relaxed);
            for (int k = 0; k < 4; ++k) if (g_uiCands[k].load(std::memory_order_relaxed) == ri.res) { g_candClearN[k].fetch_add(1, std::memory_order_relaxed); break; }
            bool known = false;
            for (auto& k : g_uiCands) known |= k.load() == ri.res;
            if (!known) {
                static std::atomic<int> s_next{0};
                const int slot = s_next.fetch_add(1) & 3;
                if (g_uiCands[slot].load() == g_hudRt.load()) g_hudRt = nullptr;
                g_candHud[slot] = false;
                g_uiCands[slot] = ri.res;
                g_candDraws[slot] = 0;
                static std::atomic<int> s_logs{0};
                if (s_logs.fetch_add(1) < 12)
                    LOG("UI probe: HUD target candidate #%d %p (%ux%u fmt %d) cleared to %.2f %.2f %.2f %.2f (thread %lu)", slot,
                        ri.res, ri.w, ri.h, (int)ri.fmt, c ? c[0] : 0, c ? c[1] : 0, c ? c[2] : 0, c ? c[3] : 0, GetCurrentThreadId());
            }
        }
    }
    if (g_capture.load(std::memory_order_relaxed) <= 0) return;
    Add(kClear, cl, ri, 0);
}
void STDMETHODCALLTYPE Hk_Exec(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* lists) {
    if (g_capture.load(std::memory_order_relaxed) > 0)
        for (UINT i = 0; i < n; ++i) Add(kExec, lists[i], ResInfo{}, i, q);
    o_Exec(q, n, lists);
}

void* PatchKeep(void** vt, int i, void* hook, void* orig) {
    // another vtable of the same runtime: its slot must forward to the same original (else leave it)
    if (vt[i] == hook || vt[i] != orig) return nullptr;
    DWORD old;
    if (!VirtualProtect(&vt[i], sizeof(void*), PAGE_EXECUTE_READWRITE, &old)) return nullptr;
    vt[i] = hook;
    VirtualProtect(&vt[i], sizeof(void*), old, &old);
    return orig;
}
void* Patch(void** vt, int i, void* hook) {
    DWORD old;
    if (!VirtualProtect(&vt[i], sizeof(void*), PAGE_EXECUTE_READWRITE, &old)) return nullptr;
    void* o = vt[i];
    vt[i] = hook;
    VirtualProtect(&vt[i], sizeof(void*), old, &old);
    return o;
}

template <int N> bool HookEarly(void** vt) {
    if (EarlyViews<N>::rtv) return false;
    EarlyViews<N>::rtv = (CreateRTV_t)Patch(vt, 20, (void*)&EarlyViews<N>::Rtv);
    EarlyViews<N>::uav = (CreateUAV_t)Patch(vt, 19, (void*)&EarlyViews<N>::Uav);
    return true;
}
void** g_earlyVts[2] = {};

void PatchListVtable(void** vt) {
    int n = 0, diff = 0;
    // Driver DDI vtable (one per command list object, Draw / Dispatch straight into nvwgf2umx): patching it CRASHED the
    // game at the title screen (test 027) - disabled.
    if (false && vt[12] != (void*)o_Draw && vt[12] != (void*)&Hk_Draw) {
        if (!d_Draw) {
            d_Draw = (Draw_t)vt[12], d_DrawIdx = (DrawIdx_t)vt[13], d_Dispatch = (Dispatch_t)vt[14], d_ExecInd = (ExecInd_t)vt[59];
            LOG("UI probe: driver DDI entries Draw %p DrawIdx %p Dispatch %p ExecuteIndirect %p", vt[12], vt[13], vt[14], vt[59]);
        }
        if (vt[12] == (void*)d_Draw && vt[13] == (void*)d_DrawIdx && vt[14] == (void*)d_Dispatch) {
            {
                std::unique_lock<std::shared_mutex> l(g_drvLock);
                g_drvVts[vt] = true;
            }
            DWORD old;
            if (VirtualProtect(&vt[12], sizeof(void*) * 48, PAGE_READWRITE, &old)) {
                vt[12] = (void*)&Hk_Draw, vt[13] = (void*)&Hk_DrawIdx, vt[14] = (void*)&Hk_Dispatch;
                if (vt[59] == (void*)d_ExecInd) vt[59] = (void*)&Hk_ExecInd;
                VirtualProtect(&vt[12], sizeof(void*) * 48, old, &old);
                n += 4;
            }
        }
    }
    struct S { int i; void* h; void* o; } slots[] = {{12, (void*)&Hk_Draw, (void*)o_Draw}, {13, (void*)&Hk_DrawIdx, (void*)o_DrawIdx},
        {14, (void*)&Hk_Dispatch, (void*)o_Dispatch}, {16, (void*)&Hk_CopyTex, (void*)o_CopyTex}, {17, (void*)&Hk_CopyRes, (void*)o_CopyRes},
        {48, (void*)&Hk_ClearRTV, (void*)o_ClearRTV}, {59, (void*)&Hk_ExecInd, (void*)o_ExecInd}, {10, (void*)&Hk_Reset, (void*)o_Reset}};
    for (auto& sl : slots) {
        if (vt[sl.i] == sl.h) continue;
        if (vt[sl.i] != sl.o) { ++diff; continue; }
        if (PatchKeep(vt, sl.i, sl.h, sl.o)) ++n;
    }
    if (g_seenVts.size() <= 6) LOG("UI probe:   vtable %p: %d slots patched, %d slots point elsewhere; OMSetRT %s, BeginRenderPass %s", vt, n, diff,
                                   vt[46] == (void*)&Hk_OMSetRT ? "hooked" : "OTHER", vt[68] == (void*)&Hk_BeginRP ? "hooked" : "OTHER");
}

const char* IsBB(ID3D12Resource* r) {
    for (auto* b : g_bb) if (b && b == r) return " [BACKBUFFER]";
    return "";
}

void Dump() {
    std::vector<Event> ev;
    {
        std::lock_guard<std::mutex> l(g_evLock);
        ev.swap(g_ev);
    }
    LOG("UI probe: %zu events over 2 presents (backbuffers %p %p %p); RTV descriptor copies so far %ld, binds with unknown RTV %ld; runtime RTV creations seen %ld",
        ev.size(), g_bb[0], g_bb[1], g_bb[2], g_rtvCopies.load(), g_unknownBinds.load(), g_rtvMhCalls.load());
    // per list: compact sequence; only lists that touch a backbuffer-sized target or are interesting are printed in full
    std::unordered_map<void*, std::string> seq;
    std::vector<void*> order;
    for (const Event& e : ev) {
        if (e.type == kExec) continue;
        if (!seq.count(e.cl)) order.push_back(e.cl);
        std::string& s = seq[e.cl];
        if (s.size() > 60000) continue;
        char b[256];
        switch (e.type) {
            case kSetRT: snprintf(b, sizeof(b), " %s(%p %ux%u f%d n%u%s%s)", e.n >= 100 ? "RP" : "RT", e.r.res, e.r.w, e.r.h, (int)e.r.fmt, e.n % 100, e.extra ? " +D" : "", IsBB(e.r.res)); break;
            case kDraw: snprintf(b, sizeof(b), " draw x%u", e.n); break;
            case kDispatch: snprintf(b, sizeof(b), " disp"); break;
            case kCopy: snprintf(b, sizeof(b), " COPY(%p %ux%u f%d <- %p)%s", e.r.res, e.r.w, e.r.h, (int)e.r.fmt, e.extra, IsBB(e.r.res)); break;
            case kClear: snprintf(b, sizeof(b), " clear(%p %ux%u f%d)%s", e.r.res, e.r.w, e.r.h, (int)e.r.fmt, IsBB(e.r.res)); break;
            default: b[0] = 0;
        }
        // collapse runs of dispatches
        if (e.type == kDispatch && s.size() >= 5 && s.compare(s.size() - 5, 5, " disp") == 0) { s += "+"; continue; }
        if (e.type == kDispatch && s.size() >= 1 && s.back() == '+') continue;
        s += b;
    }
    int k = 0;
    for (void* cl : order) {
        const std::string& s = seq[cl];
        DWORD tid = 0;
        for (const Event& e : ev) if (e.cl == cl) { tid = e.tid; break; }
        // tail only (the end of the frame list is what matters), in log-sized chunks
        const size_t from = s.size() > 9000 ? s.size() - 9000 : 0;
        LOG("UI probe: list %d %p (thread %lu), %zu chars%s:", k++, cl, tid, s.size(), from ? " (tail)" : "");
        for (size_t o = from; o < s.size(); o += 1800) LOG("UI probe:   %s", s.substr(o, 1800).c_str());
    }
    std::string ex;
    for (const Event& e : ev)
        if (e.type == kExec) {
            char b[64];
            snprintf(b, sizeof(b), " %p", e.cl);
            ex += b;
            if (ex.size() > 3000) break;
        }
    LOG("UI probe: submission order:%s", ex.c_str());
}

HRESULT STDMETHODCALLTYPE Hk_Reset(ID3D12GraphicsCommandList* cl, ID3D12CommandAllocator* a, ID3D12PipelineState* p) {
    if (t_lb.cl == cl) t_lb = ListBB{cl, 0, false, false, false, false};
    return o_Reset(cl, a, p);
}

void SaveRgba(ID3D12Resource* res, D3D12_RESOURCE_STATES state, const wchar_t* name) {
    D3D12_RESOURCE_DESC d = res->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT64 total = 0;
    g_dev->GetCopyableFootprints(&d, 0, 1, 0, &fp, nullptr, nullptr, &total);
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, bd.Width = total, bd.Height = 1, bd.DepthOrArraySize = 1, bd.MipLevels = 1;
    bd.SampleDesc.Count = 1, bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* rb = nullptr;
    ID3D12CommandAllocator* al = nullptr;
    ID3D12GraphicsCommandList* cl = nullptr;
    ID3D12Fence* fence = nullptr;
    if (FAILED(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rb))) ||
        FAILED(g_dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&al))) ||
        FAILED(g_dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, al, nullptr, IID_PPV_ARGS(&cl))) ||
        FAILED(g_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
        LOG("UI probe: readback setup failed");
        return;
    }
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = res, b.Transition.Subresource = 0, b.Transition.StateBefore = state;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    if (state != D3D12_RESOURCE_STATE_COPY_SOURCE) cl->ResourceBarrier(1, &b);
    D3D12_TEXTURE_COPY_LOCATION dst{rb, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT}, src{res, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    dst.PlacedFootprint = fp;
    src.SubresourceIndex = 0;
    o_CopyTex(cl, &dst, 0, 0, 0, &src, nullptr);
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    if (state != D3D12_RESOURCE_STATE_COPY_SOURCE) cl->ResourceBarrier(1, &b);
    cl->Close();
    ID3D12CommandList* lists[] = {cl};
    o_Exec(g_queue, 1, lists);
    g_queue->Signal(fence, 1);
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    fence->SetEventOnCompletion(1, ev);
    WaitForSingleObject(ev, 2000);
    CloseHandle(ev);
    uint8_t* data = nullptr;
    D3D12_RANGE rr{0, (SIZE_T)total};
    if (SUCCEEDED(rb->Map(0, &rr, (void**)&data))) {
        const uint32_t W = (uint32_t)d.Width / 2, H = d.Height / 2;
        // two BMPs: colour (premultiplied look over grey) and alpha
        for (int pass = 0; pass < 2; ++pass) {
            const uint32_t rowBytes = (W * 3 + 3) & ~3u;
            std::vector<uint8_t> bmp(54 + (size_t)rowBytes * H);
            auto put32 = [&](size_t o, uint32_t v) { memcpy(&bmp[o], &v, 4); };
            bmp[0] = 'B'; bmp[1] = 'M';
            put32(2, (uint32_t)bmp.size()); put32(10, 54); put32(14, 40); put32(18, W); put32(22, H);
            bmp[26] = 1; bmp[28] = 24; put32(34, rowBytes * H);
            uint64_t alphaSum = 0, nonzero = 0;
            for (uint32_t y = 0; y < H; ++y) {
                const uint8_t* srow = data + fp.Offset + (size_t)(y * 2) * fp.Footprint.RowPitch;
                uint8_t* drow = &bmp[54 + (size_t)(H - 1 - y) * rowBytes];
                for (uint32_t x = 0; x < W; ++x) {
                    const uint8_t* px = srow + (size_t)x * 2 * 4;
                    alphaSum += px[3];
                    nonzero += (px[0] | px[1] | px[2] | px[3]) ? 1 : 0;
                    if (pass == 0) { drow[x * 3 + 0] = px[2]; drow[x * 3 + 1] = px[1]; drow[x * 3 + 2] = px[0]; }
                    else drow[x * 3 + 0] = drow[x * 3 + 1] = drow[x * 3 + 2] = px[3];
                }
            }
            std::wstring path = vr::g_gameDir + L"\\" + name + (pass ? L"_alpha.bmp" : L"_rgb.bmp");
            if (FILE* f = _wfopen(path.c_str(), L"wb")) { fwrite(bmp.data(), 1, bmp.size(), f); fclose(f); }
            if (pass == 0) LOG("UI probe: saved %ls (%ux%u fmt %d), mean alpha %.1f, nonzero %.1f%%", name, (UINT)d.Width, d.Height, (int)d.Format,
                               (double)alphaSum / ((double)W * H), 100.0 * nonzero / ((double)W * H));
        }
        rb->Unmap(0, nullptr);
    }
    rb->Release(); al->Release(); cl->Release(); fence->Release();
}

// UIRenderer2::renderInstances (string "UIRenderer2_renderInstances", exe+0x4285750 in build 26776744):
// rcx = renderer, rdx = ?, r8d / r9d = instance range. Logs the render target bound on the calling thread.
using UiRender_t = void(__fastcall*)(void*, void*, int, int);
UiRender_t o_UiRender = nullptr;
std::atomic<long> g_uiCalls{0};
void __fastcall Hk_UiRender(void* self, void* ctx, int a, int b) {
    const long n = g_uiCalls.fetch_add(1);
    if (n < 12 || (n % 2000) == 0)
        LOG("UI probe: render passes %ld (backbuffer %ld); renderInstances #%ld (widgets %ld) thread %lu range %d..%d, list %p, last RT %p %ux%u fmt %d%s", g_rpCalls.load(), g_rpBB.load(), n, g_widgetCalls.load(), GetCurrentThreadId(), a, b, t_cl,
            t_rt.res, t_rt.w, t_rt.h, (int)t_rt.fmt, IsBackbuffer(t_rt.res) ? " [BACKBUFFER]" : "");
    if (n == 3) stackdump::Log("UIRenderer2::renderInstances");
    // HUD layer: the UI was bound to a swap chain buffer just before -> draw it into the HUD texture, then rebind
    D3D12_CPU_DESCRIPTOR_HANDLE hudRtv;
    ID3D12GraphicsCommandList* cl = (ID3D12GraphicsCommandList*)t_cl;
    const bool late = false;  // (a late redirect here was tried for the In Ashes HUD - not the cause, test 117)
    TRACE_BIND("TRACE renderInstances: list %p thread %lu range %d..%d RT %p %ux%u fmt %d %s%s", cl, GetCurrentThreadId(), a, b, t_rt.res, t_rt.w, t_rt.h,
               (int)t_rt.fmt, t_rt.res && IsBackbuffer(t_rt.res) ? (t_bbToHud ? "BB->HUD" : "BB (game)") : "offscreen", late ? " LATE->HUD" : "");
    t_inUi = true;
    o_UiRender(self, ctx, a, b);
    t_inUi = true;  // (as before: stays on for this thread's later swap chain binds)
}
// UI widget render (exe+0x4281110 in build 26776744; called per widget from two list renderers, calls the layer loop
// exe+0x4285220 -> layer render -> renderInstances). 6 args (4 regs + 2 stack). The HUD redirect covers its whole call.
using UiWidget_t = void(__fastcall*)(void*, void*, void*, void*, uint64_t, uint64_t);
UiWidget_t o_UiWidget = nullptr;
void __fastcall Hk_UiWidget(void* a, void* b, void* c, void* d, uint64_t e, uint64_t f) {
    g_widgetCalls.fetch_add(1, std::memory_order_relaxed);
    if (t_inUi) { o_UiWidget(a, b, c, d, e, f); return; }  // nested
    D3D12_CPU_DESCRIPTOR_HANDLE hudRtv;
    ID3D12GraphicsCommandList* cl = (ID3D12GraphicsCommandList*)t_cl;
    const bool redirect = false && cl && t_rt.res && IsBackbuffer(t_rt.res) && t_rtv.ptr &&
                          hud::RedirectRtv(t_rt.w, t_rt.h, &hudRtv);
    const D3D12_CPU_DESCRIPTOR_HANDLE game = t_rtv;
    if (redirect) o_OMSetRT(cl, 1, &hudRtv, FALSE, nullptr);
    t_inUi = false;
    o_UiWidget(a, b, c, d, e, f);
    t_inUi = false;
    if (redirect && t_cl == cl) {
        o_OMSetRT(cl, 1, &game, FALSE, nullptr);
        t_rtv = game;
    }
}

void InstallUiHook() {
    {
        auto w = camhook::FindPattern("48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 57 48 83 EC 50 48 8B 41 18 4D 8B D8 4C 8B C1 BD 01 00 00 00 49 8B F9 48 8B F2 0F B6 58 10");
        if (w.size() == 1) {
            MH_STATUS a = MH_CreateHook((void*)w[0], (void*)&Hk_UiWidget, (void**)&o_UiWidget);
            MH_STATUS b = a == MH_OK ? MH_EnableHook((void*)w[0]) : a;
            LOG("UI probe: UI widget render exe+0x%llX hooked %d / %d", (unsigned long long)(w[0] - (uintptr_t)GetModuleHandleW(nullptr)), (int)a, (int)b);
        } else {
            LOG("UI probe: UI widget render not found (%zu)", w.size());
        }
    }
    auto h = camhook::FindPattern("45 3B C1 0F 84 ?? ?? ?? ?? 48 89 5C 24 10 44 89 44 24 18 48 89 4C 24 08 55 56 57 41 54 41 55 41 56 41 57 48 81 EC 80 00 00 00");
    if (h.size() != 1) { LOG("UI probe: renderInstances not found (%zu)", h.size()); return; }
    MH_STATUS a = MH_CreateHook((void*)h[0], (void*)&Hk_UiRender, (void**)&o_UiRender);
    MH_STATUS b = a == MH_OK ? MH_EnableHook((void*)h[0]) : a;
    LOG("UI probe: renderInstances exe+0x%llX hooked %d / %d", (unsigned long long)(h[0] - (uintptr_t)GetModuleHandleW(nullptr)), (int)a, (int)b);
}

DWORD WINAPI Thread(LPVOID) {
    Sleep(4000);
    InstallUiHook();
    const std::wstring trig = vr::g_gameDir + L"\\hfwvr_uiprobe.trigger";
    for (;;) {
        Sleep(200);
        if (g_dump.exchange(false)) Dump();
        static const std::wstring btrig = vr::g_gameDir + L"\\hfwvr_uiblock.trigger";
        static const std::wstring dtrig = vr::g_gameDir + L"\\hfwvr_uidump.trigger";
        if (GetFileAttributesW(btrig.c_str()) != INVALID_FILE_ATTRIBUTES) {
            int k = 0;
            if (FILE* f = _wfopen(btrig.c_str(), L"r")) { if (fscanf_s(f, "%d", &k) != 1) k = 0; fclose(f); }  // -1 = the UI target
            DeleteFileW(btrig.c_str());
            g_block = k;
            hud::SetDesktopComposite(k < 100);
            LOG("UI probe: dev: backbuffer bind #%d of each list goes to a scratch target (0 = off), blocked so far %ld", k, g_blocked.load());
        }
        static const std::wstring ttrig = vr::g_gameDir + L"\\hfwvr_bindtrace.trigger";
        if (GetFileAttributesW(ttrig.c_str()) != INVALID_FILE_ATTRIBUTES) {
            DeleteFileW(ttrig.c_str());
            g_traceN = 0; g_trace = 4;
            LOG("UI probe: bind trace for 2 frames");
        }
        if (GetFileAttributesW(dtrig.c_str()) != INVALID_FILE_ATTRIBUTES) {
            DeleteFileW(dtrig.c_str());
            g_uiDump = true;
        }
        static const std::wstring ctrig = vr::g_gameDir + L"\\hfwvr_copylog.trigger";
        static ULONGLONG s_copyReport = 0;
        if (GetFileAttributesW(ctrig.c_str()) != INVALID_FILE_ATTRIBUTES) {
            DeleteFileW(ctrig.c_str());
            { std::lock_guard<std::mutex> lock(g_copyMutex); g_copyStats.clear(); }
            g_copyLogUntil = GetTickCount64() + 3000;
            s_copyReport = GetTickCount64() + 3200;
            LOG("UI probe: copy census for 3 s");
        }
        if (s_copyReport && GetTickCount64() >= s_copyReport) {
            s_copyReport = 0;
            std::lock_guard<std::mutex> lock(g_copyMutex);
            LOG("UI probe: copy census: %zu destinations (same-description texture copies in 3 s)", g_copyStats.size());
            for (auto& c : g_copyStats)
                LOG("UI probe:   %s %p <- %p: %dD %llu x %u x %u fmt %d flags 0x%X, %ld copies (%.1f/s)", c.kind ? "region" : "resource",
                    (void*)c.dst, (void*)c.src, (int)c.d.Dimension - 1, (unsigned long long)c.d.Width, c.d.Height,
                    c.d.DepthOrArraySize, (int)c.d.Format, (unsigned)c.d.Flags, c.n, c.n / 3.0);
        }
        if (GetFileAttributesW(trig.c_str()) == INVALID_FILE_ATTRIBUTES) continue;
        DeleteFileW(trig.c_str());
        {
            std::lock_guard<std::mutex> l(g_evLock);
            g_ev.clear();
        }
        g_capture = 3;  // starts at the next present, runs for 2
    }
}
}  // namespace

// MinHook on the runtime's own CreateRenderTargetView / CreateUnorderedAccessView (function level: every caller,
// whatever wrapper object it goes through).
CreateRTV_t o_RtvMh = nullptr;
CreateUAV_t o_UavMh = nullptr;
void STDMETHODCALLTYPE Hk_RtvMh(ID3D12Device* d, ID3D12Resource* r, const D3D12_RENDER_TARGET_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE h) {
    o_RtvMh(d, r, desc, h);
    g_rtvMhCalls.fetch_add(1, std::memory_order_relaxed);
    std::unique_lock<std::shared_mutex> l(g_viewLock);
    g_rtvs[h.ptr] = Info(r);
}
void STDMETHODCALLTYPE Hk_UavMh(ID3D12Device* d, ID3D12Resource* r, ID3D12Resource* c, const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE h) {
    o_UavMh(d, r, c, desc, h);
    std::unique_lock<std::shared_mutex> l(g_viewLock);
    g_uavs[h.ptr] = Info(r);
}

void EarlyRealDevice(IUnknown* adapter, int level) {
    static bool done = false;
    if (done) return;
    done = true;
    wchar_t sys[MAX_PATH];
    GetSystemDirectoryW(sys, MAX_PATH);
    wcscat_s(sys, L"\\d3d12.dll");
    HMODULE m = LoadLibraryW(sys);
    using Create_t = HRESULT(WINAPI*)(IUnknown*, int, REFIID, void**);
    auto create = m ? (Create_t)GetProcAddress(m, "D3D12CreateDevice") : nullptr;
    ID3D12Device* real = nullptr;
    const HRESULT hr = create ? create(adapter, level, IID_PPV_ARGS(&real)) : E_FAIL;
    if (FAILED(hr) || !real) { LOG("UI probe: real device for view hooks: 0x%08lX", hr); return; }
    void** vt = *reinterpret_cast<void***>(real);
    MH_STATUS a = MH_CreateHook(vt[20], (void*)&Hk_RtvMh, (void**)&o_RtvMh);
    if (a == MH_OK) a = MH_EnableHook(vt[20]);
    MH_STATUS b = MH_CreateHook(vt[19], (void*)&Hk_UavMh, (void**)&o_UavMh);
    if (b == MH_OK) b = MH_EnableHook(vt[19]);
    LOG("UI probe: function hooks on the runtime's CreateRenderTargetView %p (%d) / CreateUnorderedAccessView %p (%d), device %p",
        vt[20], (int)a, vt[19], (int)b, real);
    real->Release();
}

void EarlyDevice(ID3D12Device* dev) {
    if (!dev) return;
    void** vt = *reinterpret_cast<void***>(dev);
    if (vt == g_earlyVts[0] || vt == g_earlyVts[1]) return;
    bool ok = false;
    if (!g_earlyVts[0]) { g_earlyVts[0] = vt; ok = HookEarly<0>(vt); }
    else if (!g_earlyVts[1]) { g_earlyVts[1] = vt; ok = HookEarly<1>(vt); }
    LOG("UI probe: early view hooks on device %p (vtable %p): %s", dev, vt, ok ? "installed" : "no free slot");
}

void OnDevice(ID3D12Device* dev, ID3D12CommandQueue* queue) {
    static bool done = false;
    if (done || !dev) return;
    done = true;
    g_dev = dev;
    g_dev->AddRef();
    g_queue = queue;
    g_queue->AddRef();
    ID3D12CommandAllocator* alloc = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))) ||
        FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr, IID_PPV_ARGS(&list)))) {
        if (alloc) alloc->Release();
        LOG("UI probe: no command list");
        return;
    }
    list->Close();
    void** lvt = *reinterpret_cast<void***>(list);
    void** dvt = *reinterpret_cast<void***>(dev);
    void** qvt = *reinterpret_cast<void***>(queue);
    o_CreateUAV = (CreateUAV_t)Patch(dvt, 19, (void*)&Hk_CreateUAV);
    o_CreateRTV = (CreateRTV_t)Patch(dvt, 20, (void*)&Hk_CreateRTV);
    g_rtvInc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    o_CopyDesc = (CopyDesc_t)Patch(dvt, 23, (void*)&Hk_CopyDesc);
    o_CopyDescS = (CopyDescS_t)Patch(dvt, 24, (void*)&Hk_CopyDescS);
    o_Draw = (Draw_t)Patch(lvt, 12, (void*)&Hk_Draw);
    o_DrawIdx = (DrawIdx_t)Patch(lvt, 13, (void*)&Hk_DrawIdx);
    o_Dispatch = (Dispatch_t)Patch(lvt, 14, (void*)&Hk_Dispatch);
    o_CopyTex = (CopyTex_t)Patch(lvt, 16, (void*)&Hk_CopyTex);
    o_CopyRes = (CopyRes_t)Patch(lvt, 17, (void*)&Hk_CopyRes);
    o_OMSetRT = (OMSetRT_t)Patch(lvt, 46, (void*)&Hk_OMSetRT);
    o_ClearRTV = (ClearRTV_t)Patch(lvt, 48, (void*)&Hk_ClearRTV);
    o_ExecInd = (ExecInd_t)Patch(lvt, 59, (void*)&Hk_ExecInd);
    o_Reset = (Reset_t)Patch(lvt, 10, (void*)&Hk_Reset);
    o_BeginRP = (BeginRP_t)Patch(lvt, 68, (void*)&Hk_BeginRP);
    o_Exec = (Exec_t)Patch(qvt, 10, (void*)&Hk_Exec);
    list->Release();
    alloc->Release();
    LOG("UI probe: hooks %s (hfwvr_uiprobe.trigger)", o_CreateRTV && o_OMSetRT && o_Draw && o_Exec ? "installed" : "PARTIAL");
    HANDLE t = CreateThread(nullptr, 0, Thread, nullptr, 0, nullptr);
    if (t) CloseHandle(t);
}

void OwnWork(bool on) { t_ownWork += on ? 1 : -1; }
bool LookupRtv(SIZE_T handle, ID3D12Resource** res, UINT* w, UINT* h, DXGI_FORMAT* fmt) {
    std::shared_lock<std::shared_mutex> l(g_viewLock);
    auto it = g_rtvs.find(handle);
    if (it == g_rtvs.end() || !it->second.res) return false;
    *res = it->second.res; *w = it->second.w; *h = it->second.h; *fmt = it->second.fmt;
    return true;
}
bool IsHudTarget(ID3D12Resource* r) {
    if (!r) return false;
    for (auto& c : g_uiCands) if (c.load(std::memory_order_relaxed) == r) return true;
    return false;
}
bool InOwnWork() { return t_ownWork > 0; }

void OnPresent(IDXGISwapChain* sc) {
    if (g_trace.load() > 0) { const int t = g_trace.fetch_sub(1) - 1; LOG("TRACE present (%d left)", t); }
    {   // HFW: pick the HUD target = the candidate with the most draws (>= 2 per frame) over 60 presents
        static int s_n = 0;
        if (++s_n >= 60) {
            s_n = 0;
            long best = 0, second = 0; int bk = -1;
            static int s_statLogs = 0;
            static UINT s_statW = 0;
            { UINT bw = 0, bh = 0; render_size::BackbufferSize(&bw, &bh); if (bw != s_statW) { s_statW = bw; s_statLogs = 0; } }
            if (s_statLogs < 40) {
                ++s_statLogs;
                char b[400]; int o = 0;
                for (int k = 0; k < 4; ++k)
                    o += snprintf(b + o, sizeof(b) - o, " #%d %p: %ld clears %ld binds %ld draws;", k, (void*)g_uiCands[k].load(),
                                  g_candClearN[k].load(), g_candBinds[k].load(), g_candDraws[k].load());
                LOG("HUD stats (60 presents):%s current %p", b, (void*)g_hudRt.load());
            }
            for (auto& x : g_candBinds) x = 0;
            for (auto& x : g_candClearN) x = 0;
            for (int k = 0; k < 4; ++k) {
                const long d = g_candDraws[k].exchange(0);
                if (!g_uiCands[k].load()) continue;
                if (d > best) { second = best; best = d; bk = k; } else if (d > second) second = d;
            }
            if (bk >= 0 && best >= 120 && best > 2 * second) {
                ID3D12Resource* t = g_uiCands[bk].load();
                g_candHud[bk] = true;
                if (g_hudRt.exchange(t) != t)
                    LOG("HUD: game UI target = candidate #%d %p (%ld draws / 60 frames, next best %ld) -> HUD layer", bk, t, best, second);
            }
            static ULONGLONG s_log = 0;
            if (g_hudRt.load() && GetTickCount64() >= s_log) {
                s_log = GetTickCount64() + 30000;
                LOG("HUD: %ld UI binds and %ld clears redirected so far (%ld second-target clears skipped)", g_hudRedirects.load(), g_hudClears.load(), g_hudClearSkips.load());
            }
        }
    }
    {   // output-pass detection per presented frame (flash diagnostics)
        const long o = g_outThisFrame.exchange(0);
        if (vr::g_config.hudLayer) {
            if (o == 0) ++g_framesNoOut;
            else if (o == 1) ++g_framesOneOut;
            else ++g_framesMultiOut;
        }
        static ULONGLONG s_t = 0;
        const ULONGLONG now = GetTickCount64();
        if (now - s_t > 30000) {
            s_t = now;
            LOG("HUD: scene output passes per frame: one %ld, none %ld, several %ld; found across lists %ld",
                g_framesOneOut.load(), g_framesNoOut.load(), g_framesMultiOut.load(), g_outByGlobal.load());
        }
    }
    {   // the swap chain's buffers (again after ResizeBuffers: new resources)
        IDXGISwapChain3* s3 = nullptr;
        if (SUCCEEDED(sc->QueryInterface(IID_PPV_ARGS(&s3)))) {
            ID3D12Resource* cur = nullptr;
            if (SUCCEEDED(s3->GetBuffer(s3->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&cur)))) {
                cur->Release();
                if (!IsBackbuffer(cur)) {
                    DXGI_SWAP_CHAIN_DESC d{};
                    s3->GetDesc(&d);
                    for (UINT i = 0; i < 4; ++i) {
                        ID3D12Resource* b = nullptr;
                        g_bb[i] = (i < d.BufferCount && SUCCEEDED(s3->GetBuffer(i, IID_PPV_ARGS(&b)))) ? b : nullptr;
                        if (b) b->Release();
                    }
                    LOG("UI probe: swap chain buffers %p %p %p (%u x %u)", g_bb[0], g_bb[1], g_bb[2], d.BufferDesc.Width, d.BufferDesc.Height);
                }
            }
            s3->Release();
        }
    }
    {   // dev: hfwvr_uicand.trigger -> the HUD target candidate saved (alternating assumed state SRV / RT)
        static const std::wstring ctr = vr::g_gameDir + L"\\hfwvr_uicand.trigger";
        static ULONGLONG s_next = 0;
        if (GetTickCount64() >= s_next) {
            s_next = GetTickCount64() + 250;
            if (GetFileAttributesW(ctr.c_str()) != INVALID_FILE_ATTRIBUTES) {
                DeleteFileW(ctr.c_str());
                bool any = false;
                static int n = 0;
                ++n;
                for (int k = 0; k < 4; ++k) {
                    ID3D12Resource* cnd = g_uiCands[k].load();
                    if (!cnd) continue;
                    // only resources that still exist at the current size
                    D3D12_RESOURCE_DESC dd = cnd->GetDesc();
                    UINT bw = 0, bh = 0;
                    render_size::BackbufferSize(&bw, &bh);
                    if (dd.Width != bw || dd.Height != bh) continue;
                    any = true;
                    wchar_t name[64];
                    swprintf(name, 64, L"uicand_%d_c%d_%ls", n, k, n & 1 ? L"asSRV" : L"asRT");
                    LOG("UI probe: dumping HUD candidate #%d %p (%ld clears so far)", k, cnd, g_uiCandClears.load());
                    SaveRgba(cnd, n & 1 ? D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_RENDER_TARGET, name);
                }
                if (any) {
                } else LOG("UI probe: no HUD candidate yet");
            }
        }
    }
    if (g_uiDump.exchange(false)) {
        LOG("UI probe: dump requested (HUD active %d, UI target %p)", (int)hud::Active(), g_uiRt.load());
        if (ID3D12Resource* ht = hud::Active() ? hud::Texture() : nullptr) {
            static int hn = 0;
            wchar_t hname[64];
            swprintf(hname, 64, L"uihud_%d", ++hn);
            SaveRgba(ht, D3D12_RESOURCE_STATE_COPY_SOURCE, hname);
        }
        if (ID3D12Resource* ui = g_uiRt.load()) {
            static int n = 0;
            wchar_t name[64];
            ++n;
            swprintf(name, 64, L"uirt_%d_%ls", n, n & 1 ? L"asRT" : L"asSRV");
            SaveRgba(ui, n & 1 ? D3D12_RESOURCE_STATE_RENDER_TARGET : D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, name);
            if (g_scratch && g_block.load() == -1) {
                swprintf(name, 64, L"uiscratch_%d", n);
                SaveRgba(g_scratch, D3D12_RESOURCE_STATE_RENDER_TARGET, name);
            }
        } else {
            LOG("UI probe: no UI target candidate yet");
        }
    }
    const int c = g_capture.load(std::memory_order_relaxed);
    if (c <= 0) return;
    if (c == 3) {
        IDXGISwapChain3* s3 = nullptr;
        if (SUCCEEDED(sc->QueryInterface(IID_PPV_ARGS(&s3)))) {
            for (UINT i = 0; i < 3; ++i) {
                ID3D12Resource* b = nullptr;
                if (SUCCEEDED(s3->GetBuffer(i, IID_PPV_ARGS(&b)))) { g_bb[i] = b; b->Release(); }
            }
            s3->Release();
        }
        std::lock_guard<std::mutex> l(g_evLock);
        g_ev.clear();
    }
    if (g_capture.fetch_sub(1) == 1) g_dump = true;
}
}  // namespace ui_probe
