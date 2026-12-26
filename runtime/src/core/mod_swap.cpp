// SPDX-License-Identifier: GPL-3.0-or-later
// Mod swap (include/nxrt/mod_swap.h): loads the DLL with the functions the installed mods change and puts them in place of the exe's.
#include "nxrt/mod_swap.h"

#ifdef _WIN32
#include <windows.h>
#endif

#include <algorithm>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <vector>

#include "nxrt/dispatch.h"
#include "nxrt/entry_patch.h"
#include "nxrt/log.h"
#include "nxrt/nxmodule.h"
#include "nxrt/os/proc.h"

namespace nxrt {
namespace {

const char* const kTag = "mod_swap";

bool fail(std::string* why, const char* fmt, ...) {
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    *why = buf;
    return false;
}

unsigned long long ull(uint64_t v) { return v; }

const FnEntry* find_fn(const NxModule* nx, uint64_t addr) {
    const FnEntry* end = nx->fns + nx->nfns;
    const FnEntry* f = std::lower_bound(nx->fns, end, addr, [](const FnEntry& e, uint64_t a) { return e.addr < a; });
    return f != end && f->addr == addr ? f : nullptr;
}

const NxResume* find_pad(const NxModule* nx, uint64_t pad) {
    const NxResume* end = nx->resume + nx->nresume;
    const NxResume* r = std::lower_bound(nx->resume, end, pad, [](const NxResume& e, uint64_t a) { return e.pad < a; });
    return r != end && r->pad == pad ? r : nullptr;
}

// Every lifted function's host address in the exe, sorted; one that several guest functions share is there as often.
std::vector<uint64_t> exe_functions() {
    std::vector<uint64_t> v;
    for (const NxModule* nx : nxmodules()) {
        for (int i = 0; i < nx->nfns; i++) v.push_back(reinterpret_cast<uint64_t>(nx->fns[i].fn));
        std::vector<uint64_t> u;                   // a resume entry has a row per landing pad
        for (int i = 0; i < nx->nresume; i++) u.push_back(reinterpret_cast<uint64_t>(nx->resume[i].fn));
        std::sort(u.begin(), u.end());
        v.insert(v.end(), u.begin(), std::unique(u.begin(), u.end()));
    }
    std::sort(v.begin(), v.end());
    return v;
}

// The DLL a record of Set up names; empty when there is no such file, "?" when it can't be read. The name is a file in mod_swap/, never a
// path elsewhere.
std::string read_record(const std::filesystem::path& file) {
    std::error_code ec;
    if (!std::filesystem::exists(file, ec) && !ec) return {};
    std::string name;
    std::ifstream f(file);
    while (std::getline(f, name) && (name.empty() || name[0] == '#')) {}
    if (!name.empty() && name.back() == '\r') name.pop_back();
    return name.empty() || name[0] == '#' || name.find_first_of("/\\:") != std::string::npos ? "?" : name;
}

}  // namespace

ExeStamp exe_stamp() {
#ifdef _WIN32
    const auto* base = reinterpret_cast<const uint8_t*>(GetModuleHandleW(nullptr));
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
    return {nt->FileHeader.TimeDateStamp, nt->OptionalHeader.SizeOfImage, nt->OptionalHeader.AddressOfEntryPoint};
#else
    return {0, 0, 0};                              // Set up makes no swap library for Linux (mod_swap_load)
#endif
}

bool mod_swap_apply(const NxSwap& s, std::string* why) {
    if (s.size != sizeof(NxSwap) || s.format != kModSwapFormat || s.abi != kAbiVersion)
        return fail(why, "it was made by another version (format %u, ABI %u)", s.format, s.abi);
    const ExeStamp exe = exe_stamp();
    if (s.exe_time != exe.time || s.exe_size != exe.size || s.exe_entry != exe.entry) return fail(why, "it was made for another build of the game's exe");
    const NxModule* nx = nxmodule_by_index(s.module_index);
    if (!nx) return fail(why, "module %u is not loaded", s.module_index);

    std::map<void*, const void*> swaps;            // the exe's function -> its new copy
    std::vector<const FnEntry*> added;             // functions the exe does not have (a hook's continuation, mod code)
    for (uint32_t i = 0; i < s.nfns; i++) {
        const FnEntry& f = s.fns[i];
        if (!f.fn || f.addr - nx->base >= nx->text_end - nx->base) return fail(why, "function 0x%llx is outside %s", ull(f.addr), nx->name);
        if (const FnEntry* old = find_fn(nx, f.addr)) {
            if (!swaps.emplace(reinterpret_cast<void*>(old->fn), reinterpret_cast<const void*>(f.fn)).second)
                return fail(why, "function 0x%llx shares its code with another", ull(f.addr));
        } else {
            added.push_back(&f);
        }
    }
    const size_t replaced = swaps.size();
    for (uint32_t i = 0; i < s.nresume; i++) {     // where an exception lands in a replaced function: the exe's table keeps its entry
        const NxResume& r = s.resume[i];
        const NxResume* old = find_pad(nx, r.pad);
        if (!old || !r.fn) return fail(why, "landing pad 0x%llx is not in the exe", ull(r.pad));
        const auto it = swaps.emplace(reinterpret_cast<void*>(old->fn), reinterpret_cast<const void*>(r.fn));
        if (!it.second && it.first->second != reinterpret_cast<const void*>(r.fn)) return fail(why, "landing pad 0x%llx is in two functions", ull(r.pad));
    }
    const std::vector<uint64_t> all = exe_functions();
    std::vector<EntryJump> jumps;
    for (const auto& [from, to] : swaps) {
        const auto [first, next] = std::equal_range(all.begin(), all.end(), reinterpret_cast<uint64_t>(from));
        if (next - first != 1) return fail(why, "a function shares its code with another");
        if (next != all.end() && *next - *first < kEntryJumpBytes) return fail(why, "a function is too short for a jump");
        jumps.push_back({from, to});
    }
    for (uint32_t i = 0; i < s.nimports; i++) {
        const FnEntry* f = find_fn(nx, s.imports[i].addr);
        if (!f) return fail(why, "the exe has no function 0x%llx", ull(s.imports[i].addr));
        *s.imports[i].slot = f->fn;
    }
    if (!entry_jumps_write(jumps, why)) return false;
    for (const FnEntry* f : added) fn_register(f->addr, f->fn);
    for (uint32_t i = 0; i < s.nfns; i++)
        if (find_fn(nx, s.fns[i].addr)) fn_add_host(s.fns[i].addr, s.fns[i].fn);      // crash reports name the function
    NXLOG_I(kTag, "%zu functions of %s replaced, %zu added, %u calls into the exe", replaced, nx->name, added.size(), s.nimports);
    return true;
}

bool mod_swap_load(const std::string& exefs, std::string* why) {
    namespace stdfs = std::filesystem;
#ifdef _WIN32
    std::wstring exe(32768, L'\0');                // the longest path Windows has
    exe.resize(GetModuleFileNameW(nullptr, exe.data(), static_cast<DWORD>(exe.size())));
    const stdfs::path record = stdfs::path(exe).replace_extension(L".swap");
#else
    stdfs::path record = stdfs::u8path(os::exe_path());
    record += ".swap";                             // the executable has no extension to replace
#endif
    const std::string name = read_record(record), files = read_record(stdfs::u8path(exefs) / "mod_swap.txt");
    if (name.empty() && files.empty()) return true;
    if (name == "?" || files == "?") return fail(why, "%s can't be read", name == "?" ? "the .swap file next to the exe" : "mod_swap.txt in the exefs folder");
    if (name.empty()) return fail(why, "the .swap file next to the exe is missing");
    if (name != files) return fail(why, "the exe and the exefs folder are set up for different mods (Set up was stopped, or [fs] exefs names another game folder)");
#ifndef _WIN32
    return fail(why, "mod_swap/%s can't be loaded: the Linux build has no mod swaps, run Set up again", name.c_str());
#else
    const auto t0 = std::chrono::steady_clock::now();
    const stdfs::path file = record.parent_path() / L"mod_swap" / name;
    HMODULE dll = LoadLibraryExW(file.wstring().c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (!dll) return fail(why, "mod_swap\\%s can't be loaded (error %lu)", name.c_str(), GetLastError());
    const auto* swap = reinterpret_cast<const NxSwap*>(GetProcAddress(dll, "nx_mod_swap"));
    if (!swap || !mod_swap_apply(*swap, why)) {
        if (!swap) fail(why, "mod_swap\\%s is not a mod swap", name.c_str());
        FreeLibrary(dll);
        return false;
    }
    // no function outside the DLL is one of its: guest_function_of takes the nearest one below an address
    const auto* image = reinterpret_cast<const uint8_t*>(dll);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(image + reinterpret_cast<const IMAGE_DOS_HEADER*>(image)->e_lfanew);
    fn_add_host(0, reinterpret_cast<GuestFn>(reinterpret_cast<uint64_t>(image)));
    fn_add_host(0, reinterpret_cast<GuestFn>(reinterpret_cast<uint64_t>(image) + nt->OptionalHeader.SizeOfImage));
    NXLOG_I(kTag, "%s in place (%.1f ms)", name.c_str(), std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
    return true;
#endif
}

}  // namespace nxrt
