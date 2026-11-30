// HFWVR (Horizon Forbidden West VR) - dxgi.dll proxy entry point. Forked from CDVR 0.16.1 (Crimson Desert VR).
// HorizonForbiddenWest.exe has no static d3d12 / dxgi imports: it loads "dxgi.dll" by name at run time
// (R.E.A.L. VR also ships as dxgi.dll for this game), so this DLL next to the exe is picked up then. Every dxgi
// export is forwarded to System32\dxgi.dll (proxy_dxgi.cpp). Real work runs on a thread.
//
// Build 01 (2026-11-26): log + config + signature check of the known HFW sites + swap chain hooks + in-process
// OpenXR flat screen + vrkit menu. CDVR's game hooks (camhook, stereo_render, qpcprobe, aim, camscan) are compiled
// but NOT installed: they are Crimson Desert code and get HFW equivalents one by one.

#include <windows.h>
#include <string>

#include "hang_watch.h"
#include "hfw_pad.h"
#include "version.h"
#include "config.h"
#include "dxgi_hooks.h"
#include "log.h"
#include "rdoc.h"
#include "exit_trace.h"
#include "MinHook.h"
#include "dev_pad.h"
#include "gameinfo.h"
#include "camscan.h"
#include "camhook.h"
#include "aim.h"
#include "fovdlss.h"
#include "sl_hooks.h"
#include "stereo_render.h"
#include "qpcprobe.h"
#include "hfw_sigs.h"
#include "hfw_cam.h"
#include "hfw_aim.h"
#include "hfw_fp.h"
#include "hfw_settings.h"
#include "render_size.h"
#include "vrkit_record.h"
namespace fault_log { void Install(); }

extern "C" void* g_dxgiProcs[];
extern "C" const char* const g_dxgiNames[];
extern "C" const int g_dxgiCount;

static HMODULE g_self = nullptr;
static HMODULE g_sysDxgi = nullptr;
static int g_dxgiMissing = 0;

static void FailStub() {}  // exports the system dxgi does not have (never called by the game)

static void ResolveDxgi() {
    wchar_t path[MAX_PATH];
    GetSystemDirectoryW(path, MAX_PATH);
    wcscat_s(path, L"\\dxgi.dll");
    g_sysDxgi = LoadLibraryW(path);
    for (int i = 0; i < g_dxgiCount; ++i) {
        void* p = g_sysDxgi ? (void*)GetProcAddress(g_sysDxgi, g_dxgiNames[i]) : nullptr;
        if (!p) { p = (void*)&FailStub; ++g_dxgiMissing; }
        g_dxgiProcs[i] = p;
    }
}

static DWORD WINAPI InitThread(LPVOID) {
    using namespace vr;
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    g_gameDir = exe;
    g_gameDir = g_gameDir.substr(0, g_gameDir.find_last_of(L"\\/"));

    LogInit((g_gameDir + L"\\hfwvr.log").c_str());
    LOG("HFWVR %s loaded as dxgi.dll proxy (build %s %s). Game: %ls", HFWVR_VERSION, __DATE__, __TIME__, exe);
    LOG("System dxgi.dll %p, %d of %d exports not present there", g_sysDxgi, g_dxgiMissing, g_dxgiCount);
    gameinfo::LogExe();

    LoadConfig();
    {   // HFW 0.32: headset recorder (vrkit): menu Debug -> "Record 30 seconds video", Ctrl+F12, record.clip trigger
        vrkit::record::Settings rs = g_recordSettings;
        // HFW 0.33 (user): fixed - H.264 (plays everywhere), 30 s clips, no instant replay, always on
        rs.enable = true;
        rs.codec = "h264";
        rs.clipSec = 30;
        rs.replaySec = 0;
        rs.hud = false;
        rs.modName = "HFWVR";
        rs.modVersion = HFWVR_VERSION;
        rs.configPath = g_gameDir + L"\\hfwvr_config.txt";
        if (rs.folder.empty()) rs.folder = g_gameDir + L"\\hfwvr_recordings";
        rs.log = [](const char* m) { LOG("%s", m); };
        vrkit::record::Init(rs);
    }
    fault_log::Install();
    render_size::Install();   // user32 sizing imports (HFW: client size spoof for the VR render size)
    hfw_settings::Install();  // before the game reads its graphics settings (windowed for VR sizing, motion blur off)
    sl_hooks::Install();  // HFW: Streamline functions come from GetProcAddress(sl.interposer) -> wrap them there (per-eye DLSS)
    exittrace::Install();
    if (!g_config.enabled) {
        LOG("Disabled in hfwvr_config.txt");
        return 0;
    }
    const MH_STATUS mh = MH_Initialize();
    LOG("MinHook init: %d", (int)mh);
    fovdlss::Install();  // HFWVR: foveated DLSS (NGX hooks; does nothing while FoveatedDlss = 0)
    ApplyFoveatedDlss();  // user Nov 25: the config's FoveatedDlss was only applied by the menu (first load ran without it)
    dev_pad::Install();
    hang_watch::Start();
    hfw_pad::Install();  // HFW 0.23: VR motion controllers -> the game's pad (vrpad; before the OpenXR instance)  // XInput import hook (menu blocks the game's pad) + test pad trigger
    rdoc::Init();        // RenderDoc only when RenderDoc = 1 (development)
    if (!g_config.vrOutput) {
        LOG("VROutput=0: no OpenXR (capture mode)");
        return 0;
    }
    if (!hooks::InstallDxgiHooks()) LOG("ERROR: DXGI hooks failed to install; VR disabled");
    hfw_sigs::Resolve();  // HFW: log which known code sites match this exe (nothing hooked yet); after the DXGI
                          // hooks so the game's first swap chain is never missed
    hfw_cam::Install();
    hfw_aim::Install();
    hfw_fp::Install();    // HFW 0.31: first-person camera switch (does nothing while FirstPerson = Off)   // aiming state + camera input struct (head aim)   // camera blend result: log, dev test rotation, Mono / Native head + eye
    stereo_render::Install();  // VRMode Native: synchronized stereo (eye flips at the game thread's Present)
    if (mh == MH_OK || mh == MH_ERROR_ALREADY_INITIALIZED) qpcprobe::Install();  // dev: hfwvr_qpc.trigger = 2 s QPC call-site histogram
    return 0;
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_self = inst;
        DisableThreadLibraryCalls(inst);
        ResolveDxgi();  // must be ready before the game's first CreateDXGIFactory call
        HANDLE t = CreateThread(nullptr, 0, InitThread, nullptr, 0, nullptr);
        if (t) CloseHandle(t);
    }
    return TRUE;
}
