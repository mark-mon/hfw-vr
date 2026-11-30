// sigscan: find game functions and globals at runtime by byte pattern, so small game updates don't break a mod.
// Header-only, x64, Windows. Needs MinHook's instruction-length decoder hde64 (third_party/minhook/src/hde).
// See README.md in this folder. Generalised from GranblueVR's src/gameaddr.cpp.
#pragma once
#include <windows.h>
#include <cstdint>
#include <cstdio>
#include <cstdarg>
#include <cstring>
#include <cstdlib>
#include <string>
#include <vector>
#include <algorithm>
#ifndef SIGSCAN_HDE64_HEADER
#define SIGSCAN_HDE64_HEADER "hde/hde64.h"   // set to wherever MinHook's hde64.h is, relative to an include path
#endif
#include SIGSCAN_HDE64_HEADER

namespace sigscan {

// A pattern: hex bytes and "??" wildcards. dispOff < 0: the address is the match itself (function start).
// Otherwise the address is RIP-relative: match + instrEnd + int32 at (match + dispOff) - a data reference
// ("mov rax, [rip+X]") or a call / jmp ("E8 rel32": dispOff 1, instrEnd 5).
struct Sig { const char* pat; int dispOff; int instrEnd; };
// rva: the address in the build the patterns were made on (used by MakeSigs and to detect that build).
struct Entry { const char* name; uintptr_t rva; bool code; bool required; Sig sig[2]; };
struct Result { int found = 0, missingRequired = 0; bool knownBuild = false; };
using LogFn = void (*)(const char* line);

namespace detail {
struct Range { const uint8_t* b; const uint8_t* e; };
using Pat = std::vector<int16_t>;

inline void Log(LogFn log, const char* fmt, ...) {
    if (!log) return;
    char buf[512]; va_list a; va_start(a, fmt); vsnprintf(buf, sizeof(buf), fmt, a); va_end(a);
    log(buf);
}
inline const IMAGE_NT_HEADERS64* Nt(uintptr_t base) {
    return (const IMAGE_NT_HEADERS64*)(base + ((const IMAGE_DOS_HEADER*)base)->e_lfanew);
}
// Committed, readable parts of the module's executable sections (the decrypted code, once the game runs).
inline std::vector<Range> ExecRanges(uintptr_t base) {
    std::vector<Range> out;
    auto nt = Nt(base);
    const IMAGE_SECTION_HEADER* s = IMAGE_FIRST_SECTION(nt);
    for (int i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
        if (!(s[i].Characteristics & IMAGE_SCN_MEM_EXECUTE)) continue;
        const uint8_t* p = (const uint8_t*)(base + s[i].VirtualAddress);
        const uint8_t* end = p + (std::max)(s[i].Misc.VirtualSize, s[i].SizeOfRawData);
        while (p < end) {
            MEMORY_BASIC_INFORMATION mbi;
            if (!VirtualQuery(p, &mbi, sizeof(mbi))) break;
            const uint8_t* re = (std::min)((const uint8_t*)mbi.BaseAddress + mbi.RegionSize, end);
            bool ok = mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) &&
                      (mbi.Protect & (PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY | PAGE_READONLY | PAGE_READWRITE));
            if (ok) { if (!out.empty() && out.back().e == p) out.back().e = re; else out.push_back({ p, re }); }
            p = re;
        }
    }
    return out;
}
inline const Range* RangeOf(const std::vector<Range>& rs, const uint8_t* p) {
    for (const Range& r : rs) if (p >= r.b && p < r.e) return &r;
    return nullptr;
}
inline Pat Parse(const char* s) {
    Pat p;
    while (*s) {
        if (*s == ' ') { ++s; continue; }
        if (*s == '?') { p.push_back(-1); while (*s == '?') ++s; continue; }
        char* e; long v = strtol(s, &e, 16);
        if (e == s) break;
        p.push_back((int16_t)v); s = e;
    }
    return p;
}
inline std::string ToString(const Pat& p) {
    std::string s; char b[4];
    for (size_t i = 0; i < p.size(); ++i) {
        if (i) s += ' ';
        if (p[i] < 0) s += "??"; else { snprintf(b, sizeof(b), "%02X", p[i]); s += b; }
    }
    return s;
}
inline bool MatchAt(const uint8_t* m, const Pat& p) {
    for (size_t i = 0; i < p.size(); ++i) if (p[i] >= 0 && m[i] != (uint8_t)p[i]) return false;
    return true;
}
inline void FindAll(const std::vector<Range>& rs, const Pat& p, std::vector<const uint8_t*>& out, size_t cap) {
    size_t a = 0;
    while (a < p.size() && p[a] < 0) ++a;
    if (a == p.size()) return;
    for (const Range& r : rs) {
        if ((size_t)(r.e - r.b) < p.size()) continue;
        const uint8_t* q = r.b + a;
        const uint8_t* lim = r.e - p.size() + a + 1;
        while (q < lim) {
            q = (const uint8_t*)memchr(q, (uint8_t)p[a], lim - q);
            if (!q) break;
            if (MatchAt(q - a, p)) { out.push_back(q - a); if (out.size() >= cap) return; }
            ++q;
        }
    }
}
inline uintptr_t Target(const uint8_t* m, const Sig& s) {
    if (s.dispOff < 0) return (uintptr_t)m;
    int32_t d; memcpy(&d, m + s.dispOff, 4);
    return (uintptr_t)m + s.instrEnd + d;
}
inline int ImmSize(const hde64s& hs) {
    return (hs.flags & F_IMM64) ? 8 : (hs.flags & F_IMM32) ? 4 : (hs.flags & F_IMM16) ? 2 : (hs.flags & F_IMM8) ? 1 : 0;
}
inline bool RipRel(const hde64s& hs) { return (hs.flags & F_MODRM) && hs.modrm_mod == 0 && hs.modrm_rm == 5; }
// One instruction, with the fields that change when code is relinked (RIP displacements, relative jump / call
// targets) as wildcards. Struct offsets and constants stay, so a build with a different data layout won't match.
inline int AppendInstr(const std::vector<Range>& rs, const uint8_t* p, Pat& pat) {
    hde64s hs; hde64_disasm(p, &hs);
    if (hs.flags & F_ERROR) return 0;
    const Range* r = RangeOf(rs, p);
    if (!r || p + hs.len > r->e) return 0;
    size_t at = pat.size();
    for (int i = 0; i < hs.len; ++i) pat.push_back(p[i]);
    int imm = ImmSize(hs);
    if (RipRel(hs)) { int d = hs.len - imm - 4; for (int i = 0; i < 4; ++i) pat[at + d + i] = -1; }
    if (hs.flags & F_RELATIVE) for (int i = 0; i < imm; ++i) pat[at + hs.len - imm + i] = -1;
    return hs.len;
}
inline size_t FixedCount(const Pat& p) { size_t n = 0; for (int16_t v : p) n += v >= 0; return n; }
// Grows a pattern instruction by instruction from s until it matches only at s.
inline Pat Grow(const std::vector<Range>& rs, const uint8_t* s, size_t maxLen) {
    Pat pat; const uint8_t* p = s;
    std::vector<const uint8_t*> hits; bool scanned = false;
    while (pat.size() < maxLen) {
        int n = AppendInstr(rs, p, pat);
        if (!n) break;
        p += n;
        if (FixedCount(pat) < 6) continue;
        if (!scanned) {
            hits.clear(); FindAll(rs, pat, hits, 100000);
            if (hits.size() >= 100000) continue;
            scanned = true;
        } else {
            std::vector<const uint8_t*> keep;
            for (const uint8_t* h : hits) { const Range* r = RangeOf(rs, h); if (r && h + pat.size() <= r->e && MatchAt(h, pat)) keep.push_back(h); }
            hits.swap(keep);
        }
        if (hits.size() == 1 && hits[0] == s) { while (!pat.empty() && pat.back() < 0) pat.pop_back(); return pat; }
        if (hits.empty()) break;
    }
    return {};
}
struct Ref { const uint8_t* s; int dispOff; int instrEnd; };
// Instructions that address `target` RIP-relatively (data), or call / jump to it (calls = true).
inline void FindRefs(const std::vector<Range>& rs, uintptr_t target, bool calls, std::vector<Ref>& refs, size_t cap) {
    for (const Range& r : rs) {
        for (const uint8_t* i = r.b + 1; i + 4 <= r.e; ++i) {
            int32_t d; memcpy(&d, i, 4);
            int64_t k = (int64_t)target - (int64_t)(uintptr_t)i - 4 - d;   // immediate bytes after the displacement
            if (k != 0 && k != 1 && k != 2 && k != 4) continue;
            if (calls) {
                if (k == 0 && (i[-1] == 0xE8 || i[-1] == 0xE9)) refs.push_back({ i - 1, 1, 5 });
            } else {
                int best = 0;
                for (int back = 1; back <= 8 && i - back >= r.b; ++back) {
                    hde64s hs; hde64_disasm(i - back, &hs);
                    if ((hs.flags & F_ERROR) || !RipRel(hs) || i - back + hs.len != i + 4 + k || ImmSize(hs) != k) continue;
                    best = back; break;
                }
                if (!best) continue;
                while (i - best - 1 >= r.b) {   // prefixes the shortest decode left out
                    uint8_t b = i[-best - 1];
                    if (!((b >= 0x40 && b <= 0x4F) || b == 0x66 || b == 0xF2 || b == 0xF3)) break;
                    hde64s hs; hde64_disasm(i - best - 1, &hs);
                    if ((hs.flags & F_ERROR) || !RipRel(hs) || i - best - 1 + hs.len != i + 4 + k) break;
                    ++best;
                }
                refs.push_back({ i - best, best, best + 4 + (int)k });
            }
            if (refs.size() >= cap) return;
        }
    }
}
} // namespace detail

// Finds every entry in the main module (call once, before installing any hook in it: hooks change the bytes).
// out[i] = absolute address of tab[i], or 0. knownImageSize: SizeOfImage of the build the patterns were made on.
inline Result Resolve(const Entry* tab, int n, uintptr_t* out, uint32_t knownImageSize, LogFn log) {
    using namespace detail;
    Result res;
    uintptr_t base = (uintptr_t)GetModuleHandleW(nullptr);
    uint32_t imageSize = Nt(base)->OptionalHeader.SizeOfImage;
    std::vector<Range> rs = ExecRanges(base);
    int atKnown = 0;
    for (int id = 0; id < n; ++id) {
        const Entry& e = tab[id];
        uintptr_t a = 0; int from = -1;
        for (int k = 0; k < 2; ++k) {
            if (!e.sig[k].pat) continue;
            std::vector<const uint8_t*> hits;
            FindAll(rs, Parse(e.sig[k].pat), hits, 4);
            if (hits.size() != 1) { Log(log, "sigscan: %s pattern %d: %zu matches", e.name, k + 1, hits.size()); continue; }
            uintptr_t t = Target(hits[0], e.sig[k]);
            if (!a) { a = t; from = k; }
            else if (t != a) Log(log, "sigscan: %s: patterns disagree (+0x%llx / +0x%llx), using pattern %d", e.name,
                                 (unsigned long long)(a - base), (unsigned long long)(t - base), from + 1);
        }
        out[id] = a;
        if (a) {
            ++res.found;
            if (a == base + e.rva) ++atKnown;
            else Log(log, "sigscan: %s at +0x%llx (pattern %d)", e.name, (unsigned long long)(a - base), from + 1);
        } else {
            if (e.required) ++res.missingRequired;
            Log(log, "sigscan: %s NOT FOUND (%s)", e.name, e.required ? "required" : "optional");
        }
    }
    res.knownBuild = atKnown == n && imageSize == knownImageSize;
    Log(log, "sigscan: %d/%d found (image size 0x%x, timestamp 0x%x)%s", res.found, n, imageSize, Nt(base)->FileHeader.TimeDateStamp,
        res.knownBuild ? ", known build" : ", different build");
    return res;
}

// Pattern generator. Run on the known build (the one whose rvas are in tab), before any hook. Writes C++ table lines
// to outPath: per entry the function-start pattern (code) plus the shortest unique reference patterns (call sites
// for code, RIP-relative accesses for data), taken from two different places in the code.
inline bool MakeSigs(const Entry* tab, int n, uint32_t knownImageSize, const wchar_t* outPath, LogFn log) {
    using namespace detail;
    uintptr_t base = (uintptr_t)GetModuleHandleW(nullptr);
    auto nt = Nt(base);
    if (nt->OptionalHeader.SizeOfImage != knownImageSize) { Log(log, "sigscan: MakeSigs needs the known build"); return false; }
    std::vector<Range> rs = ExecRanges(base);
    FILE* f = _wfopen(outPath, L"w");
    if (!f) return false;
    fprintf(f, "// image size 0x%x, timestamp 0x%x\n", nt->OptionalHeader.SizeOfImage, nt->FileHeader.TimeDateStamp);
    struct Cand { Pat pat; int dispOff, instrEnd; const uint8_t* at; };
    for (int id = 0; id < n; ++id) {
        const Entry& e = tab[id];
        uintptr_t target = base + e.rva;
        std::vector<Cand> c;
        if (e.code) { Pat p = Grow(rs, (const uint8_t*)target, 128); if (!p.empty()) c.push_back({ p, -1, 0, (const uint8_t*)target }); }
        std::vector<Ref> refs; FindRefs(rs, target, e.code, refs, 400);
        std::vector<Cand> rc;
        for (const Ref& r : refs) { Pat p = Grow(rs, r.s, 96); if (!p.empty()) rc.push_back({ p, r.dispOff, r.instrEnd, r.s }); }
        std::sort(rc.begin(), rc.end(), [](const Cand& a, const Cand& b) { return FixedCount(a.pat) < FixedCount(b.pat); });
        for (const Cand& x : rc) {
            if (c.size() >= 2) break;
            bool distinct = true;
            for (const Cand& y : c) if (x.at > y.at - 0x400 && x.at < y.at + 0x400) distinct = false;
            if (distinct) c.push_back(x);
        }
        Log(log, "sigscan: %s: %zu references, %zu patterns", e.name, refs.size(), c.size());
        fprintf(f, "    { \"%s\", 0x%llx, %s, %s, { ", e.name, (unsigned long long)e.rva, e.code ? "true" : "false", e.required ? "true" : "false");
        for (size_t k = 0; k < c.size() && k < 2; ++k)
            fprintf(f, "%s{ \"%s\", %d, %d }", k ? ", " : "", ToString(c[k].pat).c_str(), c[k].dispOff, c[k].instrEnd);
        fprintf(f, " } },\n");
    }
    fclose(f);
    return true;
}

} // namespace sigscan
