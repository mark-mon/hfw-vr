#include "gameinfo.h"
#include <windows.h>
#include <cstdint>
#include "log.h"

namespace gameinfo {
void LogExe() {
    auto* base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    unsigned long long size = 0;
    if (GetFileAttributesExW(exe, GetFileExInfoStandard, &fa)) size = ((unsigned long long)fa.nFileSizeHigh << 32) | fa.nFileSizeLow;
    LOG("exe: base %p, image size 0x%lX, PE timestamp 0x%08lX, file size %llu", base, nt->OptionalHeader.SizeOfImage,
        nt->FileHeader.TimeDateStamp, size);
    auto* sec = IMAGE_FIRST_SECTION(nt);
    for (int i = 0; i < nt->FileHeader.NumberOfSections; ++i)
        LOG("  section %-8.8s rva 0x%08lX size 0x%08lX flags 0x%08lX", (const char*)sec[i].Name, sec[i].VirtualAddress,
            sec[i].Misc.VirtualSize, sec[i].Characteristics);
}
}  // namespace gameinfo
