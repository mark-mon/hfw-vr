// HFWVR: the game's own rendering feature switches (debug commands "PearlAbyssEngine.Debug.ToggleRenderingFeature.X").
//
// Static analysis (build 26776744): the debug component's constructor (... mov [rcx+28h],rcx; mov [rcx+30h],rdx;
// mov [rcx+38h],r8; mov rax,[rdx+0A0h]; mov [rcx+40h],rax; mov [rcx+48h],r12; call Register) registers ~200 commands.
// Each block of Register: lea rdx,[name]; ... lea rcx,[handler]; ... call Bind(cmd, this, {handler, 0}).
// The ToggleRenderingFeature handlers are all the same stub with a different feature id:
//   mov rax,[rcx+38h]; mov rdx,[rax]; cmp byte [rdx+49h],0; je ret; mov rax,[rcx+30h]; mov dl,ID; mov rcx,[rax+50h];
//   mov rax,[rcx]; jmp [rax+0A0h]
// i.e. features = [[component+30h]+50h], Toggle(id) = features->vtable[0xA0 / 8](features, id).
// The component is found at run time by its vtable (the constructor's lea), scanning memory with ReadProcessMemory
// (Denuvo: an access violation kills the process). Toggles run on the game's main thread (frame timer hook).
#include "render_features.h"

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "camhook.h"
#include "log.h"

namespace render_features {
namespace {

std::vector<Feature> g_list;
uintptr_t g_vtable = 0;      // the component's vtable (absolute)
std::atomic<uintptr_t> g_comp{0};
std::atomic<bool> g_scanning{false};
std::mutex g_qMutex;
std::vector<int> g_queue;    // feature ids to toggle on the main thread
std::atomic<long> g_done{0};

bool Rd(uintptr_t a, void* out, size_t n) {
    SIZE_T got = 0;
    return a && ReadProcessMemory(GetCurrentProcess(), (void*)a, out, n, &got) && got == n;
}

// Find the component: a qword == vtable with [obj+28h] == obj, in committed private read/write memory.
DWORD WINAPI ScanThread(void*) {
    const ULONGLONG t0 = GetTickCount64();
    MEMORY_BASIC_INFORMATION mbi{};
    uintptr_t a = 0x10000;
    std::vector<uint8_t> buf(1 << 20);
    long regions = 0;
    uintptr_t found = 0;
    while (!found && VirtualQuery((void*)a, &mbi, sizeof(mbi)) == sizeof(mbi)) {
        const uintptr_t base = (uintptr_t)mbi.BaseAddress, end = base + mbi.RegionSize;
        if (mbi.State == MEM_COMMIT && mbi.Type == MEM_PRIVATE && (mbi.Protect & 0xFF) == PAGE_READWRITE && !(mbi.Protect & (PAGE_GUARD | PAGE_NOCACHE | PAGE_WRITECOMBINE)) &&
            mbi.RegionSize <= (512ull << 20)) {
            ++regions;
            for (uintptr_t p = base; p < end && !found; p += buf.size()) {
                const size_t n = (size_t)std::min<uintptr_t>(buf.size(), end - p);
                SIZE_T got = 0;
                if (!ReadProcessMemory(GetCurrentProcess(), (void*)p, buf.data(), n, &got)) continue;
                for (size_t i = 0; i + 0x30 <= got; i += 8) {
                    uintptr_t v;
                    memcpy(&v, buf.data() + i, 8);
                    if (v != g_vtable) continue;
                    uintptr_t self = 0;
                    memcpy(&self, buf.data() + i + 0x28, 8);
                    if (self == p + i) { found = p + i; break; }
                }
            }
        }
        if (end <= a) break;
        a = end;
    }
    g_comp = found;
    g_scanning = false;
    LOG("Render features: component %s (%p) after %llu ms, %ld regions", found ? "found" : "NOT FOUND", (void*)found,
        GetTickCount64() - t0, regions);
    return 0;
}

}  // namespace

void Install() {
    const uintptr_t mod = (uintptr_t)GetModuleHandleW(nullptr);
    // constructor tail: mov [rcx+28h],rcx; mov [rcx+30h],rdx; mov [rcx+38h],r8; mov rax,[rdx+0A0h]; mov [rcx+40h],rax;
    // mov [rcx+48h],r12; call Register
    auto hits = camhook::FindPattern("48 89 49 28 48 89 51 30 4C 89 41 38 48 8B 82 A0 00 00 00 48 89 41 40 4C 89 61 48 E8");
    if (hits.size() != 1) { LOG("Render features: debug component constructor NOT FOUND (%zu)", hits.size()); return; }
    const uintptr_t h = hits[0];
    uint8_t pre[10];
    int32_t rel = 0;
    // lea rax,[rip+vt] (48 8D 05 disp32) ; mov [rcx],rax (48 89 01) right before
    if (!Rd(h - 10, pre, 10) || pre[0] != 0x48 || pre[1] != 0x8D || pre[2] != 0x05 || pre[7] != 0x48 || pre[8] != 0x89 || pre[9] != 0x01) {
        LOG("Render features: vtable lea not where expected");
        return;
    }
    memcpy(&rel, pre + 3, 4);
    g_vtable = h - 3 + rel;
    if (!Rd(h + 28, &rel, 4)) return;
    const uintptr_t reg = h + 32 + rel;
    // walk Register: lea rdx,[rip+name] (48 8D 15) followed within 0x30 bytes by lea rcx,[rip+handler] (48 8D 0D)
    std::vector<uint8_t> code(0x9000);
    if (!Rd(reg, code.data(), code.size())) { LOG("Render features: Register unreadable"); return; }
    static const uint8_t kStub[] = {0x48, 0x8B, 0x41, 0x38, 0x48, 0x8B, 0x10, 0x80, 0x7A, 0x49, 0x00, 0x74};
    static const char kPrefix[] = "PearlAbyssEngine.Debug.ToggleRenderingFeature.";
    for (size_t i = 0; i + 7 < code.size(); ++i) {
        if (code[i] != 0x48 || code[i + 1] != 0x8D || code[i + 2] != 0x15) continue;
        int32_t nr;
        memcpy(&nr, &code[i + 3], 4);
        const uintptr_t name = reg + i + 7 + nr;
        char s[128] = {};
        if (!Rd(name, s, sizeof(s) - 1) || strncmp(s, kPrefix, sizeof(kPrefix) - 1)) continue;
        for (size_t j = i + 7; j + 7 < i + 0x40 && j + 7 < code.size(); ++j) {
            if (code[j] != 0x48 || code[j + 1] != 0x8D || code[j + 2] != 0x0D) continue;
            int32_t hr;
            memcpy(&hr, &code[j + 3], 4);
            const uintptr_t handler = reg + j + 7 + hr;
            uint8_t stub[24];
            if (Rd(handler, stub, sizeof(stub)) && !memcmp(stub, kStub, sizeof(kStub)) && stub[17] == 0xB2) {
                Feature f;
                f.name = s + sizeof(kPrefix) - 1;
                f.id = stub[18];
                g_list.push_back(f);
            }
            break;
        }
    }
    LOG("Render features: %zu toggles found (component vtable exe+0x%llX, Register exe+0x%llX)", g_list.size(),
        (unsigned long long)(g_vtable - mod), (unsigned long long)(reg - mod));
    std::string all;
    for (auto& f : g_list) all += f.name + "=" + std::to_string(f.id) + " ";
    LOG("Render features: %s", all.c_str());
}

std::vector<Feature>& List() { return g_list; }

void Request(int id) {
    {
        std::lock_guard<std::mutex> lock(g_qMutex);
        g_queue.push_back(id);
    }
    if (!g_comp.load() && g_vtable && !g_scanning.exchange(true)) {
        if (HANDLE t = CreateThread(nullptr, 0, ScanThread, nullptr, 0, nullptr)) CloseHandle(t);
    }
}

void OnMainThreadFrame() {
    const uintptr_t comp = g_comp.load(std::memory_order_relaxed);
    if (!comp) return;
    std::vector<int> q;
    {
        std::lock_guard<std::mutex> lock(g_qMutex);
        if (g_queue.empty()) return;
        q.swap(g_queue);
    }
    uintptr_t a = 0, feats = 0, vt = 0, fn = 0;
    if (!Rd(comp + 0x30, &a, 8) || !Rd(a + 0x50, &feats, 8) || !Rd(feats, &vt, 8) || !Rd(vt + 0xA0, &fn, 8) || !fn) {
        LOG("Render features: feature object not readable (component %p)", (void*)comp);
        return;
    }
    using Toggle_t = void(__fastcall*)(void*, uint8_t);
    for (int id : q) {
        reinterpret_cast<Toggle_t>(fn)((void*)feats, (uint8_t)id);
        ++g_done;
        const char* nm = "?";
        for (auto& f : g_list) if (f.id == id) nm = f.name.c_str();
        LOG("Render features: toggled %s (id %d) via exe+0x%llX", nm, id, (unsigned long long)(fn - (uintptr_t)GetModuleHandleW(nullptr)));
    }
}

}  // namespace render_features
