// HFW 0.30: where the game's aim ray really hits, read from the left eye's depth buffer.
//
// User on 0.29: the shots go through the crosshair, but the crosshair is not on the object being shot at (the HUD panel
// sits at a fixed distance, the game's ray starts at its orbited camera behind Aloy, not at the eyes). R.E.A.L. VR keeps
// the eyes at the orbited camera while aiming (no parallax, but the view swings round Aloy); here the view stays put
// and the crosshair is moved to the game ray's real hit point instead:
//  - hfw_cam records, for the left eye's camera update, the game's aim ray (its camera before the mod's undo: position +
//    forward) and the rendered camera (after head / eye).
//  - At that frame's DLSS evaluate (main thread, the game's command list) 64 points along the ray (from just past the
//    pivot to 400 m) are projected with Streamline's cameraViewToClip into the rendered extent; a tiny compute pass reads
//    the depth at those pixels into a buffer that is copied to a readback ring.
//  - 3 passes later the result is read: the first sample whose point lies BEHIND the surface at its pixel, close to that
//    surface (not a foreground occluder such as Aloy herself), gives the hit distance along the ray.
//  - hfw_aim::CrosshairOffsets / CrosshairDistance use that distance (past the pivot) for the crosshair direction and
//    the HUD distance (stereo depth on the target).
#include "aim_probe.h"
#include <windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include "config.h"
#include "hfw_aim.h"
#include "log.h"

namespace aim_probe {
namespace {

const char* kHlsl = R"(
cbuffer P : register(b0) { int4 g_px[64]; uint4 g_info; };   // pixel per sample; x = count, y = serial
Texture2D<float> g_depth : register(t0);
RWByteAddressBuffer g_out : register(u0);
[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    uint i = id.x;
    if (i == 0) g_out.Store(0, g_info.y);
    if (i < g_info.x) g_out.Store(4 + 4 * i, asuint(g_depth.Load(int3(g_px[i].xy, 0))));
}
)";

constexpr int kN = 64;          // samples along the ray
constexpr int kSlots = 4;       // readback ring
constexpr UINT kCbSlot = 1280;  // 64 * 16 + 16, 256-aligned
constexpr UINT kOutBytes = 512;

struct Snap {                   // left eye camera update (hfw_cam, main thread)
    bool valid = false;
    double camPos[3] = {};
    float R[3] = {}, U[3] = {}, F[3] = {};
    double rayO[3] = {};
    float rayD[3] = {};
    float orbit = 1.6f;
    ULONGLONG tick = 0;
};
Snap g_snap;

struct Slot {                   // what a pass asked (to evaluate its result later)
    bool used = false;
    uint32_t serial = 0;
    float t[kN] = {};
    float ndc[kN][2] = {};
    float fdPoint[kN] = {};     // forward distance of the sample point (view units)
    bool valid[kN] = {};
    float c2v[16] = {};
    float fsign = 1.f;
    float orbit = 1.6f;
};
Slot g_slots[kSlots];

ID3D12Device* g_dev = nullptr;
ID3D12RootSignature* g_rs = nullptr;
ID3D12PipelineState* g_pso = nullptr;
ID3D12DescriptorHeap* g_heap = nullptr;
ID3D12Resource *g_cb = nullptr, *g_out = nullptr, *g_read = nullptr;
uint8_t* g_cbMap = nullptr;
const uint8_t* g_readMap = nullptr;
UINT g_inc = 0;
bool g_failed = false;
uint32_t g_serial = 0;
std::mutex g_mu;

std::atomic<float> g_hitPastPivot{-1.f};    // metres past the pivot (smoothed), -1 none
std::atomic<ULONGLONG> g_hitTick{0};
std::atomic<long> g_passes{0}, g_hits{0}, g_sky{0}, g_stale{0};

DXGI_FORMAT SrvFormat(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R32_TYPELESS: case DXGI_FORMAT_D32_FLOAT: return DXGI_FORMAT_R32_FLOAT;
        case DXGI_FORMAT_R32G8X24_TYPELESS: case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
        case DXGI_FORMAT_R24G8_TYPELESS: case DXGI_FORMAT_D24_UNORM_S8_UINT: return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
        case DXGI_FORMAT_R16_TYPELESS: case DXGI_FORMAT_D16_UNORM: return DXGI_FORMAT_R16_UNORM;
        default: return f;
    }
}
D3D12_RESOURCE_BARRIER Tr(ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
    D3D12_RESOURCE_BARRIER x{};
    x.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    x.Transition = {r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, a, b};
    return x;
}
template <typename T>
T Orig(void* cl, int slot) { return reinterpret_cast<T>((*reinterpret_cast<void***>(cl))[slot]); }

bool Init(ID3D12Device* dev) {
    if (g_pso) return true;
    if (g_failed) return false;
    g_failed = true;
    using Compile_t = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*, LPCSTR, LPCSTR, UINT,
                                       UINT, ID3DBlob**, ID3DBlob**);
    HMODULE m = LoadLibraryW(L"d3dcompiler_47.dll");
    auto compile = m ? reinterpret_cast<Compile_t>(GetProcAddress(m, "D3DCompile")) : nullptr;
    if (!compile) return false;
    ID3DBlob *cs = nullptr, *err = nullptr, *blob = nullptr;
    if (FAILED(compile(kHlsl, strlen(kHlsl), "aim_probe", nullptr, nullptr, "main", "cs_5_1", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &cs, &err))) {
        LOG("aim probe: shader failed: %s", err ? (const char*)err->GetBufferPointer() : "?");
        if (err) err->Release();
        return false;
    }
    D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 1}};
    D3D12_ROOT_PARAMETER params[2]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    params[0].Descriptor = {0, 0};
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable = {2, ranges};
    D3D12_ROOT_SIGNATURE_DESC rsd{2, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err)) ||
        FAILED(dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&g_rs)))) {
        LOG("aim probe: root signature failed");
        return false;
    }
    blob->Release();
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = g_rs;
    pd.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
    if (FAILED(dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&g_pso)))) { LOG("aim probe: pipeline failed"); return false; }
    cs->Release();
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2 * kSlots, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_heap)))) return false;
    g_inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Height = bd.DepthOrArraySize = bd.MipLevels = bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    D3D12_HEAP_PROPERTIES up{D3D12_HEAP_TYPE_UPLOAD}, def{D3D12_HEAP_TYPE_DEFAULT}, rb{D3D12_HEAP_TYPE_READBACK};
    bd.Width = (UINT64)kCbSlot * kSlots;
    if (FAILED(dev->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&g_cb))) ||
        FAILED(g_cb->Map(0, nullptr, reinterpret_cast<void**>(&g_cbMap))))
        return false;
    bd.Width = kOutBytes;
    bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (FAILED(dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&g_out))))
        return false;
    bd.Flags = D3D12_RESOURCE_FLAG_NONE;
    bd.Width = (UINT64)kOutBytes * kSlots;
    void* mp = nullptr;
    if (FAILED(dev->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&g_read))) ||
        FAILED(g_read->Map(0, nullptr, &mp)) || !mp)
        return false;
    g_readMap = static_cast<const uint8_t*>(mp);
    g_dev = dev;
    g_failed = false;
    LOG("aim probe: pass ready (64 depth samples along the game's aim ray per left-eye frame while aiming)");
    return true;
}

// row-vector: out = [v 1] * M
void MulRow(const float v[4], const float* M, float out[4]) {
    for (int j = 0; j < 4; ++j) out[j] = v[0] * M[0 * 4 + j] + v[1] * M[1 * 4 + j] + v[2] * M[2 * 4 + j] + v[3] * M[3 * 4 + j];
}

// evaluate a finished slot: hit distance along the ray (metres from the ray origin) or < 0 (none / sky)
float Evaluate(const Slot& s, const uint8_t* data, bool* sky) {
    *sky = false;
    float prevDiff = 0, prevT = 0;
    bool havePrev = false;
    for (int i = 0; i < kN; ++i) {
        if (!s.valid[i]) { havePrev = false; continue; }
        float ds;
        memcpy(&ds, data + 4 + 4 * i, 4);
        const float c[4] = {s.ndc[i][0], s.ndc[i][1], ds, 1.f};
        float v[4];
        MulRow(c, s.c2v, v);
        if (std::fabs(v[3]) < 1e-9f) { havePrev = false; continue; }
        const float fdS = s.fsign * v[2] / v[3];          // surface forward distance at the sample's pixel
        const float fdP = s.fdPoint[i];
        const float diff = fdP - fdS;                      // > 0: the point is behind the surface
        if (!(fdS > 0) || fdS > 1e6f) { havePrev = true; prevDiff = -1; prevT = s.t[i]; continue; }   // sky / infinite
        if (diff > 0) {
            const float tol = std::fmax(1.5f, 0.12f * fdP);
            if (diff < tol) {                              // crossing near the surface: the hit
                if (havePrev && prevDiff < 0) {
                    const float k = prevDiff / (prevDiff - diff);
                    return prevT + (s.t[i] - prevT) * k;
                }
                return s.t[i];
            }
            // far in front of the point: an occluder seen from the eye (Aloy, a branch) - not the ray's hit
            havePrev = false;
            continue;
        }
        havePrev = true; prevDiff = diff; prevT = s.t[i];
    }
    *sky = true;
    return -1.f;
}

}  // namespace

void NoteCamera(const double camPos[3], const float R[3], const float U[3], const float F[3], const double rayO[3],
                const float rayD[3], float orbit) {
    std::lock_guard<std::mutex> l(g_mu);
    memcpy(g_snap.camPos, camPos, sizeof(g_snap.camPos));
    memcpy(g_snap.R, R, 12); memcpy(g_snap.U, U, 12); memcpy(g_snap.F, F, 12);
    memcpy(g_snap.rayO, rayO, sizeof(g_snap.rayO));
    memcpy(g_snap.rayD, rayD, 12);
    g_snap.orbit = orbit >= 0 ? orbit : 1.6f;   // 0.31: 0 in first person
    g_snap.tick = GetTickCount64();
    g_snap.valid = true;
}

void OnEvaluate(ID3D12GraphicsCommandList* cl, const stereo_edge::Inputs& in) {
    if (!vr::g_config.aimDepthProbe || !cl || !in.depth || in.eye != 0 || !in.haveSl || in.w <= 0 || in.h <= 0) return;
    if (!hfw_aim::HudAimLock()) { g_hitPastPivot = -1.f; return; }
    std::lock_guard<std::mutex> l(g_mu);
    if (!g_snap.valid || GetTickCount64() - g_snap.tick > 200) return;
    if (!g_dev) {
        ID3D12Device* dev = nullptr;
        if (FAILED(cl->GetDevice(IID_PPV_ARGS(&dev))) || !dev) return;
        const bool ok = Init(dev);
        dev->Release();
        if (!ok) return;
    }
    const uint32_t serial = ++g_serial;
    const int slot = (int)(serial % kSlots);
    // 1. the result of the pass kSlots - 1 passes ago (long finished on the GPU)
    {
        const int old = (int)((serial + 1) % kSlots);
        Slot& o = g_slots[old];
        if (o.used) {
            uint32_t got = 0;
            memcpy(&got, g_readMap + (size_t)old * kOutBytes, 4);
            if (got == o.serial) {
                bool sky = false;
                const float t = Evaluate(o, g_readMap + (size_t)old * kOutBytes, &sky);
                float past = -1.f;
                if (t > 0) { past = t - o.orbit; ++g_hits; }
                else if (sky) { past = 400.f; ++g_sky; }
                if (past > 0) {
                    const float prev = g_hitPastPivot.load();
                    // smoothed in log space (surfaces change abruptly; flicker between near / far would jump the HUD)
                    const float sm = prev > 0 ? std::exp(std::log(prev) + 0.45f * (std::log(past) - std::log(prev))) : past;
                    g_hitPastPivot = sm;
                    g_hitTick = GetTickCount64();
                }
            } else ++g_stale;
            o.used = false;
        }
    }
    // 2. this pass: sample points along the game's aim ray, projected into this evaluate's camera
    Slot& s = g_slots[slot];
    s.serial = serial;
    s.orbit = g_snap.orbit;
    const float* v2c = reinterpret_cast<const float*>(in.sl + 32);
    memcpy(s.c2v, in.sl + 96, 64);
    s.fsign = v2c[2 * 4 + 3] >= 0 ? 1.f : -1.f;   // w = +z (forward +z) or -z (right-handed)
    struct { int px[kN][4]; uint32_t info[4]; } cb{};
    const float t0 = g_snap.orbit + 1.2f, t1 = 400.f;
    for (int i = 0; i < kN; ++i) {
        const float t = t0 * std::pow(t1 / t0, (float)i / (kN - 1));
        s.t[i] = t;
        double p[3];
        for (int k = 0; k < 3; ++k) p[k] = g_snap.rayO[k] + (double)g_snap.rayD[k] * t - g_snap.camPos[k];
        const float vx = (float)(p[0] * g_snap.R[0] + p[1] * g_snap.R[1] + p[2] * g_snap.R[2]);
        const float vy = (float)(p[0] * g_snap.U[0] + p[1] * g_snap.U[1] + p[2] * g_snap.U[2]);
        const float vz = (float)(p[0] * g_snap.F[0] + p[1] * g_snap.F[1] + p[2] * g_snap.F[2]);
        const float v[4] = {vx, vy, s.fsign * vz, 1.f};
        float c[4];
        MulRow(v, v2c, c);
        s.valid[i] = false;
        if (c[3] <= 1e-6f) continue;
        const float nx = c[0] / c[3], ny = c[1] / c[3];
        if (std::fabs(nx) > 0.995f || std::fabs(ny) > 0.995f) continue;
        s.ndc[i][0] = nx; s.ndc[i][1] = ny;
        s.fdPoint[i] = vz;
        s.valid[i] = true;
        cb.px[i][0] = in.x + (int)((nx * 0.5f + 0.5f) * (float)in.w);
        cb.px[i][1] = in.y + (int)((0.5f - ny * 0.5f) * (float)in.h);
    }
    cb.info[0] = kN;
    cb.info[1] = serial;
    memcpy(g_cbMap + (size_t)slot * kCbSlot, &cb, sizeof(cb));
    s.used = true;

    D3D12_CPU_DESCRIPTOR_HANDLE cpu = g_heap->GetCPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = g_heap->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += (SIZE_T)slot * 2 * g_inc;
    gpu.ptr += (UINT64)slot * 2 * g_inc;
    const D3D12_RESOURCE_DESC dd = in.depth->GetDesc();
    D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sd.Texture2D.MipLevels = 1;
    sd.Format = SrvFormat(dd.Format);
    g_dev->CreateShaderResourceView(in.depth, &sd, cpu);
    D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
    ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    ud.Format = DXGI_FORMAT_R32_TYPELESS;
    ud.Buffer.NumElements = kOutBytes / 4;
    ud.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    g_dev->CreateUnorderedAccessView(g_out, nullptr, &ud, D3D12_CPU_DESCRIPTOR_HANDLE{cpu.ptr + g_inc});

    const D3D12_RESOURCE_STATES kRead = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    if (!(in.depthState & kRead)) {
        D3D12_RESOURCE_BARRIER b = Tr(in.depth, in.depthState, (D3D12_RESOURCE_STATES)(in.depthState | kRead));
        cl->ResourceBarrier(1, &b);
    }
    ID3D12DescriptorHeap* heaps[] = {g_heap};
    Orig<void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, ID3D12DescriptorHeap* const*)>(cl, 28)(cl, 1, heaps);
    Orig<void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12RootSignature*)>(cl, 29)(cl, g_rs);
    Orig<void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12PipelineState*)>(cl, 25)(cl, g_pso);
    Orig<void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, D3D12_GPU_VIRTUAL_ADDRESS)>(cl, 37)(
        cl, 0, g_cb->GetGPUVirtualAddress() + (UINT64)slot * kCbSlot);
    Orig<void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, D3D12_GPU_DESCRIPTOR_HANDLE)>(cl, 31)(cl, 1, gpu);
    Orig<void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, UINT, UINT)>(cl, 14)(cl, 1, 1, 1);
    D3D12_RESOURCE_BARRIER b[2];
    b[0] = Tr(g_out, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    cl->ResourceBarrier(1, b);
    cl->CopyBufferRegion(g_read, (UINT64)slot * kOutBytes, g_out, 0, kOutBytes);
    b[0] = Tr(g_out, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    UINT nb = 1;
    if (!(in.depthState & kRead)) b[nb++] = Tr(in.depth, (D3D12_RESOURCE_STATES)(in.depthState | kRead), in.depthState);
    cl->ResourceBarrier(nb, b);
    stereo_edge::RestoreListState(cl);
    const long n = g_passes++;
    if (n < 3 || n % 600 == 0)
        LOG("aim probe: pass %ld (hits %ld, sky %ld, stale %ld), hit %.1f m past the pivot", n, g_hits.load(), g_sky.load(),
            g_stale.load(), g_hitPastPivot.load());
}

float HitPastPivot() {
    if (GetTickCount64() - g_hitTick.load() > 500) return -1.f;
    return g_hitPastPivot.load();
}

}  // namespace aim_probe
