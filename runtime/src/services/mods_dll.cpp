// SPDX-License-Identifier: GPL-3.0-or-later
// Code mods as DLLs (nxrt/mod_api.h): every *.dll in the exefs/ folder of an installed mod (installed_mods(), common.cpp) is loaded when
// play mode starts; its nxmod_init is called with a table of runtime functions at the game's first frame boundary (main thread), when
// the game's modules are mapped and relocated. [fs] dll_mods = false turns loading off.
// A DLL may also export nxmod_early, called straight after it is loaded: the place to register file edits (edit_file), which the RomFS
// image applies when it is built (fs.cpp, on the game's first file access, long before the first frame).
#define _SILENCE_CXX20_U8PATH_DEPRECATION_WARNING
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <utility>
#include <unordered_map>
#include <vector>

#include "nxrt/boot_timeline.h"
#include "nxrt/abi.h"
#include "nxrt/config.h"
#include "nxrt/dispatch.h"
#include "nxrt/game.h"
#include "nxrt/hooks.h"
#include "nxrt/kernel.h"
#include "nxrt/log.h"
#include "nxrt/memory.h"
#include "nxrt/mod_api.h"
#include "nxrt/mod_interfaces.h"
#include "nxrt/mod_panels.h"
#include "nxrt/services_api.h"
#include "services_internal.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace nxrt::services::modapi {
namespace {

constexpr const char* kTag = "mods";

struct Mod {
    std::string name;            // mod folder below [fs] mods, then the DLL's file name
    NxModApi api{};              // the mod's own copy (log() finds the mod by it)
    HMODULE dll = nullptr;
    NxModInitFn init = nullptr;
    std::string dir;             // the mod's folder, UTF-8
    std::vector<uint32_t> hooks; // added during nxmod_init, removed if the mod declines
    bool declined = false;       // nxmod_early returned nonzero: nxmod_init is not called
    size_t status = 0;           // its entry in State::status
    uint32_t bad_hooks = 0;      // hooks it added at a site this build was not lifted with (check_hook)
    std::string folder;          // mod folder below [fs] mods, as installed_mods() names it
    std::string dll_file;        // the DLL's file name
    std::filesystem::path dll_path;
    mutable std::string fingerprint;   // dll_fingerprint(), read once
};

// A DLL's fingerprint for merged edits: FNV-1a 64 over its bytes, 16 lower-case hex digits ("" when it can't be read). tools/modmerge
// (folder.rs dll_fingerprint) computes the same.
std::string dll_fingerprint(const std::filesystem::path& p) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return {};
    uint64_t h = 0xcbf29ce484222325ull;
    char buf[1 << 16];
    while (f) {
        f.read(buf, sizeof buf);
        for (std::streamsize i = 0; i < f.gcount(); ++i) {
            h ^= static_cast<unsigned char>(buf[i]);
            h *= 0x100000001b3ull;
        }
    }
    char out[17];
    std::snprintf(out, sizeof out, "%016llx", static_cast<unsigned long long>(h));
    return out;
}

const std::string& fingerprint_of(const Mod& m) {
    if (m.fingerprint.empty()) m.fingerprint = dll_fingerprint(m.dll_path);
    return m.fingerprint;
}

// What became of one code mod DLL, for <exe>_mods.json (write_status): the launcher's Mods page shows it after play.
struct DllStatus {
    std::string mod;             // the mod's folder name, as installed_mods() names it
    std::string dll;             // the DLL's file name
    uint64_t size = 0;           // its size and last write time (seconds since 1970) when loaded: the launcher compares them with the
    uint64_t mtime = 0;          // file's now, so a DLL replaced since (whatever its date) does not show this run's result
    const char* state = "";      // load_error, not_code_mod, declined_early, loaded, declined_init, started
    unsigned long error = 0;     // load_error: Windows' error code
    int code = 0;                // declined_early / declined_init: what nxmod_early / nxmod_init returned
    size_t hooks = 0;            // started: hooks it holds
    uint32_t bad_hooks = 0;      // hooks at sites this build lacks (they never run)
};
struct FrameFn {
    NxModFrameFn fn;
    void* user;
    const Mod* owner;            // the mod whose nxmod_init registered it (removed if that mod declines), or null
};

// A function a mod gave the game (make_function): the thunk "mod.fn.<n>" runs mod_function, which finds this by the thunk's name.
struct ModFn {
    NxModFunctionFn fn;
    void* user;
    const Mod* owner;            // the mod whose nxmod_init made it (switched off if that mod declines), or null
};

// A file edit a mod registered (edit_file)
struct Editor {
    std::string key;             // image path, lower case ASCII: "/gamedata/job.bin"
    std::string path;            // as the mod wrote it (handed back in NxModFile::path)
    NxModFileFn fn;
    void* user;
    const Mod* owner;            // the mod whose nxmod_early / nxmod_init registered it, or null
    bool (*match)(const std::string& key) = nullptr;   // a runtime edit (add_runtime_edit): matches by pattern instead of key
    std::string owner_name;      // a runtime edit's owner, for the log
};

// A panel a mod added to the Mods window and the menu's Mods tab (add_panel, version 5; EmblemWeave's version 4)
struct Panel {
    std::string title;
    NxModPanelFn fn;
    void* user;
    const Mod* owner;            // the mod whose nxmod_early / nxmod_init added it (removed if that mod declines), or null
    bool live;                   // shown: added outside those, or that nxmod_init has returned 0
};

struct State {
    std::mutex mu;
    std::vector<Panel> panels;
    std::atomic<size_t> live_panels{0};   // has_panels without the lock
    std::vector<Editor> editors;
    bool edits_closed = false;   // the RomFS image has asked: later edit_file calls are too late
    std::vector<std::string> folders;   // the installed mods' folders (mod_folder), filled on first use
    bool folders_known = false;
    ModCodec codec;
    std::unordered_map<std::string, ModFn> fns;   // by thunk name
    std::vector<Mod*> mods;      // never freed: hooks and frame callbacks may still point into the DLLs
    std::vector<FrameFn> frame;
    Mod* in_init = nullptr;      // the mod whose nxmod_init is running (main thread)
    uint32_t frame_hook = 0;
    uint64_t main_base = 0;
    std::vector<std::string> notices;   // shown on screen at start (notice())
    bool loaded = false;
    bool started = false;        // nxmod_init has run (first frame boundary)
    std::vector<DllStatus> status;                            // one per DLL found, in load order
    std::vector<std::pair<std::string, int>> missing_sites;   // mods whose hook sites this build lacks: (mod, count)
    bool dll_mods = true;        // [fs] dll_mods
    // Every midhook and entry hook a mod added in its nxmod_init, for shared_hooks in <exe>_mods.json: two mods at one address run
    // in load order and the first that returns "handled" ends the chain (hooks.cpp run_chain), so the launcher lists them as a
    // conflict. Inline hooks all run and are not listed.
    struct HookOwner { const char* kind; uint64_t addr; uint32_t id; const Mod* mod; };
    std::vector<HookOwner> hook_owners;
};
State& st() {
    static State s;
    return s;
}

std::string mod_name(const NxModApi* api) {
    std::lock_guard<std::mutex> lk(st().mu);
    for (const Mod* m : st().mods)
        if (&m->api == api) return m->name;
    return "?";
}

void api_log(const NxModApi* api, int level, const char* text) {
    const std::string name = mod_name(api);
    const char* t = text ? text : "";
    switch (level) {
    case 0: NXLOG_E(kTag, "%s: %s", name.c_str(), t); break;
    case 1: NXLOG_W(kTag, "%s: %s", name.c_str(), t); break;
    case 2: NXLOG_I(kTag, "%s: %s", name.c_str(), t); break;
    default: NXLOG_D(kTag, "%s: %s", name.c_str(), t); break;
    }
}

uint32_t track(uint32_t id) {
    if (id && st().in_init) st().in_init->hooks.push_back(id);
    return id;
}

// ---- the sites main was lifted with ---------------------------------------------------------------------------------------------------
// Whoever builds ObeliskChamber.exe writes the site list main was lifted with next to it, as <exe>.sites: Set up (fefw_build.py
// write_lifted_sites, with an @nsobid line) or the developer build (game-build/fefw/CMakeLists.txt, a copy of the list the libraries
// were lifted with). Without the file the list is unknown: hooks are not checked (a midhook only by the "is a lifted function" test).
struct SiteList {
    bool known = false;
    std::string bid;                                 // upper-case hex, "" when the file has no @nsobid line
    std::set<std::pair<std::string, uint64_t>> sites;   // (kind, guest address)
};

std::string upper(std::string t) {
    for (char& ch : t) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    return t;
}

// Reads a site list: `<kind> <address>` lines, `#` comments, `@nsobid <id>`. Every kind is kept (patch lines too).
bool read_site_list(const std::filesystem::path& file, SiteList* out) {
    std::ifstream f(file);
    if (!f) return false;
    std::string line;
    while (std::getline(f, line)) {
        if (const size_t h = line.find('#'); h != std::string::npos) line.resize(h);
        char kind[32] = {}, arg[80] = {};
        if (std::sscanf(line.c_str(), "%31s %79s", kind, arg) != 2) continue;
        if (_stricmp(kind, "@nsobid") == 0) out->bid = upper(arg);
        else out->sites.insert({kind, std::strtoull(arg, nullptr, 16)});
    }
    out->known = true;
    return true;
}

const SiteList& lifted_sites() {
    static const SiteList list = [] {
        SiteList l;
        wchar_t exe[MAX_PATH * 2];
        const DWORD n = GetModuleFileNameW(nullptr, exe, static_cast<DWORD>(std::size(exe)));
        if (n == 0 || n >= std::size(exe)) return l;
        const std::filesystem::path file = std::filesystem::path(exe).replace_extension(L".sites");
        const std::u8string name = file.filename().u8string();
        const char* shown = reinterpret_cast<const char*>(name.c_str());
        if (read_site_list(file, &l)) NXLOG_I(kTag, "this build's hook sites: %zu (%s)", l.sites.size(), shown);
        else NXLOG_I(kTag, "no %s next to the exe: hooks of code mods are not checked against this build's sites", shown);
        return l;
    }();
    return list;
}

// A main.sites build ID against the list's: a prefix of it, the rest zeros (as Set up's bid_matches).
bool same_build(const std::string& mod_bid, const std::string& list_bid) {
    if (list_bid.empty()) return true;               // a developer build's list: assume the same game build
    std::string full = list_bid;
    full.resize(64, '0');
    const std::string t = upper(mod_bid);
    if (t.size() < 16 || t.size() > 64 || full.compare(0, t.size(), t) != 0) return false;
    return full.find_first_not_of('0', t.size()) == std::string::npos;
}

// Whether a hook of this kind at addr can run in this build. Addresses outside main are not checked (sites are main's only).
bool site_ok(const char* kind, uint64_t addr) {
    const uint64_t base = st().main_base;
    if (!addr || !base || addr < base || addr >= base + 0x400000000ull) return true;
    const SiteList& l = lifted_sites();
    if (!l.known) return std::strcmp(kind, "midhook") != 0 || fn_lookup(addr) != nullptr;
    return l.sites.count({kind, addr}) != 0;
}

void check_hook(const char* api_fn, const char* kind, uint64_t addr) {
    if (site_ok(kind, addr)) return;
    Mod* m = st().in_init;
    if (m) ++m->bad_hooks;
    NXLOG_W(kTag, "%s: %s(0x%llx): this build has no %s site there, the hook will never run (a mod lists its sites in "
                  "exefs/*.sites; Set up builds them in)", m ? m->name.c_str() : "a code mod", api_fn,
            static_cast<unsigned long long>(addr), kind);
}

uint32_t api_hook_inline(uint64_t addr, NxModInlineFn fn, void* user) {
    check_hook("hook_inline", "inline", addr);
    return track(hook_add_inline(addr, fn, user));
}
uint32_t own(const char* kind, uint64_t addr, uint32_t id) {
    if (id && st().in_init) {
        std::lock_guard<std::mutex> lk(st().mu);
        st().hook_owners.push_back({kind, addr, id, st().in_init});
    }
    return id;
}
uint32_t api_hook_mid(uint64_t addr, NxModSiteFn fn, void* user) {
    check_hook("hook_mid", "midhook", addr);
    return own("midhook", addr, track(hook_add_mid(addr, fn, user)));
}
uint32_t api_hook_entry(uint64_t addr, NxModSiteFn fn, void* user) {
    check_hook("hook_entry", "entryhook", addr);
    return own("entryhook", addr, track(hook_add_entry(addr, fn, user)));
}
int api_hook_remove(uint32_t id) {
    {
        std::lock_guard<std::mutex> lk(st().mu);
        std::erase_if(st().hook_owners, [id](const State::HookOwner& h) { return h.id == id; });
    }
    return hook_remove(id) ? 1 : 0;
}

int api_is_function(uint64_t addr) { return addr && (fn_lookup(addr) || hle_is_thunk(addr)) ? 1 : 0; }

uint64_t api_call_guest(::Ctx* c, uint64_t addr, const uint64_t* args, int nargs) {
    if (!c || !addr) return 0;
    if (!api_is_function(addr)) {   // the runtime would trap (and end the game) on a call to an address that is not a lifted function
        NXLOG_W(kTag, "call_guest(0x%llx): not a lifted function, not called (returns 0)", static_cast<unsigned long long>(addr));
        return 0;
    }
    const ::Ctx saved = *c;
    for (int i = 0; i < 8; ++i) c->x[i] = (args && i < nargs) ? args[i] : 0;
    // below the caller's stack, 16-byte aligned (the stack the hook was given stays as it was)
    sp(c) = (sp(c) - 0x100) & ~uint64_t{0xF};
    call_indirect(c, addr);
    const uint64_t result = c->x[0];
    *c = saved;
    return result;
}

int api_is_mapped(uint64_t addr, uint64_t size) { return addr && mem::is_mapped(addr, size) ? 1 : 0; }

void api_on_frame(NxModFrameFn fn, void* user) {
    if (!fn) return;
    std::lock_guard<std::mutex> lk(st().mu);
    st().frame.push_back({fn, user, st().in_init});
}

// The handler of every make_function thunk: the runtime names the thunk it is running (hle_current_name), the name finds the mod's
// function. A function of a mod that declined, or an unknown name, answers 0.
void mod_function(::Ctx* c) {
    ModFn f{};
    if (const char* name = hle_current_name()) {
        std::lock_guard<std::mutex> lk(st().mu);
        if (auto it = st().fns.find(name); it != st().fns.end()) f = it->second;
    }
    if (f.fn) f.fn(c, f.user);
    else c->x[0] = 0;
}

uint64_t api_make_function(NxModFunctionFn fn, void* user) {
    if (!fn) return 0;
    std::string name;
    {
        std::lock_guard<std::mutex> lk(st().mu);
        name = "mod.fn." + std::to_string(st().fns.size());
        st().fns.emplace(name, ModFn{fn, user, st().in_init});
    }
    const uint64_t addr = hle_register(name.c_str(), &mod_function);
    if (!addr) {   // out of thunks (logged by the runtime)
        std::lock_guard<std::mutex> lk(st().mu);
        st().fns[name].fn = nullptr;
    }
    return addr;
}

int api_make_writable(uint64_t addr, uint64_t size) {
    if (!addr || !size || !mem::is_mapped(addr, size)) return 0;
    const uint64_t first = addr & ~uint64_t{mem::kPage - 1};
    const uint64_t end = (addr + size + mem::kPage - 1) & ~uint64_t{mem::kPage - 1};
    return mem::protect(first, end - first, mem::Prot::RW) ? 1 : 0;
}

// ---- version 3: file edits and helpers ---------------------------------------------------------------------------------------------
std::string edit_key(const char* path) {
    std::string k = path ? path : "";
    std::replace(k.begin(), k.end(), '\\', '/');
    while (!k.empty() && k.front() == '/') k.erase(k.begin());
    for (char& ch : k)
        if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch + 32);
    return k.empty() ? k : "/" + k;
}

int api_edit_file(const char* path, NxModFileFn fn, void* user) {
    const std::string key = edit_key(path);
    if (key.empty() || !fn) return 0;
    std::lock_guard<std::mutex> lk(st().mu);
    if (st().edits_closed) {
        NXLOG_W(kTag, "edit_file(%s): too late, the game's file system is already set up (register it from nxmod_early)", path);
        return 0;
    }
    st().editors.push_back({key, path, fn, user, st().in_init});
    return 1;
}

uint32_t api_mod_count() {
    std::lock_guard<std::mutex> lk(st().mu);
    if (!st().folders_known) {
        st().folders_known = true;
        namespace stdfs = std::filesystem;
        const stdfs::path root = stdfs::u8path(mods_dir());
        for (const RomfsMod& m : installed_mods()) {
            const std::u8string s = (root / stdfs::u8path(m.name)).lexically_normal().u8string();
            st().folders.emplace_back(reinterpret_cast<const char*>(s.data()), s.size());
        }
    }
    return static_cast<uint32_t>(st().folders.size());
}
const char* api_mod_folder(uint32_t index) {
    const uint32_t n = api_mod_count();
    std::lock_guard<std::mutex> lk(st().mu);
    return index < n ? st().folders[index].c_str() : nullptr;   // the strings are never changed once filled
}

int64_t api_read_file(const char* path, void* buf, uint64_t cap) {
    if (!path || !*path) return -1;
    std::error_code ec;
    const std::filesystem::path p = std::filesystem::u8path(path);
    if (!std::filesystem::is_regular_file(p, ec)) return -1;
    std::ifstream f(p, std::ios::binary | std::ios::ate);
    if (!f) return -1;
    const int64_t size = static_cast<int64_t>(f.tellg());
    if (size < 0) return -1;
    const uint64_t n = std::min<uint64_t>(static_cast<uint64_t>(size), buf ? cap : 0);
    if (n) {
        f.seekg(0);
        f.read(static_cast<char*>(buf), static_cast<std::streamsize>(n));
        if (static_cast<uint64_t>(f.gcount()) != n) return -1;
    }
    return size;
}

int api_write_file(const char* path, const void* data, uint64_t size) {
    if (!path || !*path || (size && !data)) return 0;
    const std::filesystem::path p = std::filesystem::u8path(path);
    std::filesystem::path tmp = p;
    tmp += L".tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f) return 0;
        if (size) f.write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
        f.flush();
        if (!f) return 0;
    }
    if (!MoveFileExW(tmp.c_str(), p.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        std::error_code ec;
        std::filesystem::remove(tmp, ec);
        return 0;
    }
    return 1;
}

int64_t api_zstd_decompress(const void* src, uint64_t src_size, void* dst, uint64_t cap) {
    return st().codec.zstd_decompress && src ? st().codec.zstd_decompress(src, src_size, dst, cap) : -1;
}
int64_t api_zstd_compress(const void* src, uint64_t src_size, void* dst, uint64_t cap, int level) {
    return st().codec.zstd_compress && (src || !src_size) ? st().codec.zstd_compress(src, src_size, dst, cap, level) : -1;
}

// ---- version 5 (EmblemWeave's version 4): panels in the Mods window and on the menu's Mods tab -----------------------------------------
std::atomic<bool> g_panel_visible{false};

int api_add_panel(const char* title, NxModPanelFn fn, void* user) {
    if (!title || !*title || !fn) return 0;
    std::lock_guard<std::mutex> lk(st().mu);
    // added from nxmod_early / nxmod_init: kept back until nxmod_init returns 0, so the overlay never calls into a mod that is still
    // starting or that declined
    const bool live = st().in_init == nullptr;
    st().panels.push_back({title, fn, user, st().in_init, live});
    if (live) st().live_panels.fetch_add(1, std::memory_order_relaxed);
    NXLOG_I(kTag, "%s: added the panel \"%s\" to the Mods window", st().in_init ? st().in_init->name.c_str() : "a code mod", title);
    return 1;
}
int api_panel_visible() { return g_panel_visible.load(std::memory_order_relaxed) ? 1 : 0; }

// The member after free_mem is open_list in this runtime's version 4 and add_panel in EmblemWeave's (mod_api.h, "Two version 4s"): both
// have three integer or pointer arguments and answer an int, so on Windows x64 they arrive in the same registers whichever name the
// mod called. open_list is given the calling game thread's Ctx; a title is never that Ctx.
int list_or_panel_impl(void* a, void* b, void* c) {
    ::Ctx* const cur = kernel::current_ctx();
    if (cur && a == static_cast<void*>(cur))
        return open_list(cur, reinterpret_cast<uint64_t>(b), static_cast<const ::NxModList*>(c));
    return api_add_panel(static_cast<const char*>(a), reinterpret_cast<NxModPanelFn>(b), c);
}

void* api_alloc(uint64_t size) { return std::calloc(1, static_cast<size_t>(size ? size : 1)); }
void api_free(void* p) { std::free(p); }

// What NxModFile::replace writes to: the public part first, so the mod's pointer is this object's.
struct FileCall {
    NxModFile pub;
    std::vector<uint8_t> next;
    bool replaced = false;
};
void file_replace(const NxModFile* file, const void* data, uint64_t size) {
    if (!file || (size && !data)) return;
    FileCall* call = reinterpret_cast<FileCall*>(const_cast<NxModFile*>(file));
    const uint8_t* b = static_cast<const uint8_t*>(data);
    std::vector<uint8_t> copy(b, b + size);   // data may point into the file's current content or into an earlier replace
    call->next = std::move(copy);
    call->replaced = true;
}

// Takes back what a declining mod registered: its hooks, frame callbacks, functions and file edits.
void withdraw(Mod* m) {
    for (uint32_t id : m->hooks) hook_remove(id);
    m->hooks.clear();
    std::lock_guard<std::mutex> lk(st().mu);
    std::erase_if(st().frame, [m](const FrameFn& f) { return f.owner == m; });
    std::erase_if(st().hook_owners, [m](const State::HookOwner& h) { return h.mod == m; });
    std::erase_if(st().editors, [m](const Editor& e) { return e.owner == m; });
    std::erase_if(st().panels, [m](const Panel& p) { return p.owner == m; });   // never live: their mod had not started
    for (auto& [name, f] : st().fns)   // the thunks stay (the game may hold their addresses): they answer 0 from now on
        if (f.owner == m) f.fn = nullptr;
}

// ---- <exe>_mods.json: what became of each code mod, for the launcher ----------------------------------------------------------------
// Written next to ObeliskChamber.exe (as <exe>_crash.txt is) when the DLLs are loaded and again once they have started, so a run that
// stops in between still leaves the first. The launcher's Mods page reads it after play ([fs] mod_status = false: not written).
std::string json_str(const std::string& t) {
    std::string out = "\"";
    for (const unsigned char ch : t) {
        if (ch == '"' || ch == '\\') { out += '\\'; out += static_cast<char>(ch); }
        else if (ch < 0x20) { char b[8]; std::snprintf(b, sizeof b, "\\u%04x", ch); out += b; }
        else out += static_cast<char>(ch);
    }
    return out + "\"";
}

void write_status(const char* phase) {
    static const bool on = config_get_bool("fs", "mod_status", true);
    if (!on || !config_get_str("mods", "capture_edits_to", "").empty()) return;   // a merger capture run is not play: keep the last play's record
    wchar_t exe[MAX_PATH * 2];
    const DWORD n = GetModuleFileNameW(nullptr, exe, static_cast<DWORD>(std::size(exe)));
    if (n == 0 || n >= std::size(exe)) return;
    std::filesystem::path file(exe);
    file.replace_extension();
    file += L"_mods.json";
    std::string j;
    {
        std::lock_guard<std::mutex> lk(st().mu);
        if (st().status.empty() && st().missing_sites.empty() && st().dll_mods) {   // no code mods: nothing to say, no older run's file
            std::error_code ec;
            std::filesystem::remove(file, ec);
            return;
        }
        j = "{\n  \"version\": 1,\n  \"phase\": " + json_str(phase) + ",\n  \"dll_mods\": " + (st().dll_mods ? "true" : "false") +
            ",\n  \"dlls\": [";
        for (size_t i = 0; i < st().status.size(); ++i) {
            const DllStatus& d = st().status[i];
            j += (i ? ",\n    " : "\n    ");
            j += "{\"mod\": " + json_str(d.mod) + ", \"dll\": " + json_str(d.dll) + ", \"size\": " + std::to_string(d.size) +
                 ", \"mtime\": " + std::to_string(d.mtime) + ", \"state\": " + json_str(d.state) +
                 ", \"error\": " + std::to_string(d.error) + ", \"code\": " + std::to_string(d.code) +
                 ", \"hooks\": " + std::to_string(d.hooks) + ", \"bad_hooks\": " + std::to_string(d.bad_hooks) + "}";
        }
        j += st().status.empty() ? "],\n  \"missing_sites\": [" : "\n  ],\n  \"missing_sites\": [";
        for (size_t i = 0; i < st().missing_sites.size(); ++i)
            j += std::string(i ? ", " : "") + "{\"mod\": " + json_str(st().missing_sites[i].first) +
                 ", \"count\": " + std::to_string(st().missing_sites[i].second) + "}";
        j += "],\n  \"shared_hooks\": [";
        // (kind, address) -> the mods with a hook there, in the order their hooks run (registration order), each once
        std::map<std::pair<std::string, uint64_t>, std::vector<std::string>> at;
        for (const State::HookOwner& h : st().hook_owners) {
            const std::string& who = h.mod->status < st().status.size() ? st().status[h.mod->status].mod : h.mod->name;
            std::vector<std::string>& v = at[{h.kind, h.addr}];
            if (std::find(v.begin(), v.end(), who) == v.end()) v.push_back(who);
        }
        bool first = true;
        for (const auto& [key, who] : at) {
            if (who.size() < 2) continue;
            char addr[24];
            std::snprintf(addr, sizeof addr, "0x%llx", static_cast<unsigned long long>(key.second));
            j += std::string(first ? "\n    " : ",\n    ") + "{\"kind\": " + json_str(key.first) + ", \"addr\": \"" + addr +
                 "\", \"mods\": [";
            for (size_t i = 0; i < who.size(); ++i) j += std::string(i ? ", " : "") + json_str(who[i]);
            j += "]}";
            first = false;
        }
        j += first ? "]\n}\n" : "\n  ]\n}\n";
    }
    std::filesystem::path tmp = file;
    tmp += L".tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f) return;
        f.write(j.data(), static_cast<std::streamsize>(j.size()));
        if (!f) return;
    }
    if (!MoveFileExW(tmp.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        std::error_code ec;
        std::filesystem::remove(tmp, ec);
    }
}

DllStatus& status_of(const Mod* m) { return st().status[m->status]; }   // under st().mu

// nxmod_init of every loaded mod, in load order: at the first frame boundary, once the game's modules are mapped and relocated
void start_all() {
    std::vector<Mod*> mods;
    {
        std::lock_guard<std::mutex> lk(st().mu);
        mods = st().mods;
    }
    for (Mod* m : mods) {
        if (m->declined) continue;
        st().in_init = m;
        const int rc = m->init(&m->api, m->dir.c_str());
        st().in_init = nullptr;
        {
            std::lock_guard<std::mutex> lk(st().mu);
            DllStatus& d = status_of(m);
            d.state = rc != 0 ? "declined_init" : "started";
            d.code = rc;
            d.hooks = rc != 0 ? 0 : m->hooks.size();
            d.bad_hooks = m->bad_hooks;
        }
        if (rc != 0) {
            withdraw(m);
            NXLOG_W(kTag, "%s: declined to start (nxmod_init returned %d); its hooks are removed", m->name.c_str(), rc);
            continue;   // the DLL stays loaded: it may still own memory the runtime saw
        }
        {
            std::lock_guard<std::mutex> lk(st().mu);
            for (Panel& p : st().panels)
                if (p.owner == m && !p.live) {
                    p.live = true;
                    st().live_panels.fetch_add(1, std::memory_order_relaxed);
                }
        }
        NXLOG_I(kTag, "%s: code mod started (%zu hooks)", m->name.c_str(), m->hooks.size());
    }
    write_status("started");
}

// the game's frame boundary (GamePlay::frame_update, also play mode's own hook): never "handled", the game's function runs as usual
int frame_hook(::Ctx* c, uint64_t, void*) {
    if (!st().started) {
        st().started = true;
        boot_mark("game's first frame update");
        start_all();
    }
    std::vector<FrameFn> fns;
    {
        std::lock_guard<std::mutex> lk(st().mu);
        fns = st().frame;
    }
    for (const FrameFn& f : fns) f.fn(c, f.user);
    return 0;
}

std::string u8(const std::filesystem::path& p) {
    const std::u8string s = p.u8string();
    return std::string(reinterpret_cast<const char*>(s.data()), s.size());
}

void load_one(const std::string& mod, const std::filesystem::path& mod_dir, const std::filesystem::path& file, uint64_t base) {
    const std::string name = mod + "/" + u8(file.filename());
    size_t rec = 0;
    {
        std::lock_guard<std::mutex> lk(st().mu);
        rec = st().status.size();
        DllStatus d;
        d.mod = mod;
        d.dll = u8(file.filename());
        WIN32_FILE_ATTRIBUTE_DATA fa{};
        if (GetFileAttributesExW(file.c_str(), GetFileExInfoStandard, &fa)) {
            d.size = (static_cast<uint64_t>(fa.nFileSizeHigh) << 32) | fa.nFileSizeLow;
            const uint64_t ft = (static_cast<uint64_t>(fa.ftLastWriteTime.dwHighDateTime) << 32) | fa.ftLastWriteTime.dwLowDateTime;
            constexpr uint64_t kTo1970 = 116444736000000000ull;   // 100 ns intervals from 1601 to 1970
            d.mtime = ft > kTo1970 ? (ft - kTo1970) / 10000000ull : 0;
        }
        st().status.push_back(std::move(d));
    }
    const auto set_state = [rec](const char* state, unsigned long error = 0, int code = 0) {
        std::lock_guard<std::mutex> lk(st().mu);
        st().status[rec].state = state;
        st().status[rec].error = error;
        st().status[rec].code = code;
    };
    // LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR needs a full path (a relative one fails with ERROR_INVALID_PARAMETER): [fs] mods may be relative
    std::error_code ec;
    const std::filesystem::path full = std::filesystem::absolute(file, ec);
    HMODULE dll = LoadLibraryExW((ec ? file : full).wstring().c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (!dll) {
        const unsigned long err = GetLastError();
        set_state("load_error", err);
        NXLOG_E(kTag, "%s: cannot be loaded (Windows error %lu)", name.c_str(), err);
        return;
    }
    const auto init = reinterpret_cast<NxModInitFn>(GetProcAddress(dll, "nxmod_init"));
    if (!init) {
        set_state("not_code_mod");
        NXLOG_W(kTag, "%s: no nxmod_init export, not a code mod: unloaded", name.c_str());
        FreeLibrary(dll);
        return;
    }
    Mod* m = new Mod;
    m->name = name;
    m->dll = dll;
    m->api.version = NXMOD_API_VERSION;
    m->api.size = sizeof(NxModApi);
    m->api.game_id = game::info().id;
    m->api.main_base = base;
    m->api.log = &api_log;
    m->api.hook_inline = &api_hook_inline;
    m->api.hook_mid = &api_hook_mid;
    m->api.hook_entry = &api_hook_entry;
    m->api.hook_remove = &api_hook_remove;
    m->api.call_guest = &api_call_guest;
    m->api.is_mapped = &api_is_mapped;
    m->api.on_frame = &api_on_frame;
    m->api.is_function = &api_is_function;
    m->api.make_function = &api_make_function;
    m->api.make_writable = &api_make_writable;
    m->api.edit_file = &api_edit_file;
    m->api.mod_count = &api_mod_count;
    m->api.mod_folder = &api_mod_folder;
    m->api.read_file = &api_read_file;
    m->api.write_file = &api_write_file;
    m->api.zstd_decompress = &api_zstd_decompress;
    m->api.zstd_compress = &api_zstd_compress;
    m->api.alloc = &api_alloc;
    m->api.free_mem = &api_free;
    // open_list / add_panel: one member, two names (list_or_panel)
    m->api.add_panel = reinterpret_cast<int (*)(const char*, NxModPanelFn, void*)>(&modapi::list_or_panel);
    m->api.panel_visible = &api_panel_visible;
    m->api.get_interface = &nxrt::nxmod::get_interface;   // version 6 (nxrt/mod_interfaces.h)
    m->init = init;
    m->dir = u8(mod_dir);
    m->folder = mod;
    m->dll_file = u8(file.filename());
    m->dll_path = ec ? file : full;
    m->status = rec;
    set_state("loaded");
    {
        std::lock_guard<std::mutex> lk(st().mu);
        st().mods.push_back(m);
    }
    NXLOG_I(kTag, "%s: loaded, starts at the first frame", name.c_str());
    // nxmod_early (optional): before the game's file system is set up, so the mod can register file edits
    if (const auto early = reinterpret_cast<NxModEarlyFn>(GetProcAddress(dll, "nxmod_early"))) {
        st().in_init = m;
        const int rc = early(&m->api, m->dir.c_str());
        st().in_init = nullptr;
        {
            std::lock_guard<std::mutex> lk(st().mu);
            st().status[rec].bad_hooks = m->bad_hooks;
        }
        if (rc != 0) {
            set_state("declined_early", 0, rc);
            m->declined = true;
            withdraw(m);
            NXLOG_W(kTag, "%s: declined at load (nxmod_early returned %d): not started", name.c_str(), rc);
        }
    }
}

}  // namespace

int sites_missing(const std::string& mod_dir) {
    namespace stdfs = std::filesystem;
    const SiteList& l = lifted_sites();
    if (!l.known || mod_dir.empty()) return -1;
    std::error_code ec;
    int missing = 0;
    for (const stdfs::directory_entry& e : stdfs::directory_iterator(stdfs::u8path(mod_dir) / "exefs", ec)) {
        if (!e.is_regular_file(ec) || _wcsicmp(e.path().extension().c_str(), L".sites") != 0) continue;
        SiteList want;
        if (!read_site_list(e.path(), &want) || want.bid.empty() || !same_build(want.bid, l.bid)) continue;
        for (const auto& s : want.sites) {
            // only the kinds a mod can add (Set up skips any other with a warning, fefw-recomp #165), or such a line would read as
            // missing on every start
            const std::string& k = s.first;
            if (k != "inline" && k != "midhook" && k != "entryhook") continue;
            missing += l.sites.count(s) == 0;
        }
    }
    return missing;
}

std::string notice() {
    std::lock_guard<std::mutex> lk(st().mu);
    std::string out;
    for (const std::string& n : st().notices) out += (out.empty() ? "" : "\n") + n;
    return out;
}

void set_codec(const ModCodec& c) { st().codec = c; }

namespace {
ListOpener g_list_opener = nullptr;
}
void set_list_opener(ListOpener fn) { g_list_opener = fn; }
int open_list(::Ctx* c, uint64_t item, const ::NxModList* list) {
    if (!g_list_opener || !c || !item || !list || list->size < sizeof(::NxModList) || list->count < 1) return 0;
    return g_list_opener(c, item, list);
}

bool editor_matches(const Editor& e, const std::string& key) { return e.match ? e.match(key) : e.key == key; }

namespace {
void check_absorbed();   // merged DLL edits, below
}

bool file_edit_wanted(const std::string& image_path) {
    if (!capturing_edits()) check_absorbed();
    const std::string key = edit_key(image_path.c_str());
    std::lock_guard<std::mutex> lk(st().mu);
    st().edits_closed = true;
    return std::any_of(st().editors.begin(), st().editors.end(), [&](const Editor& e) { return editor_matches(e, key); });
}

bool add_runtime_edit(const char* owner, bool (*match)(const std::string& key), void (*fn)(const NxModFile* file, void* user), void* user) {
    if (!match || !fn) return false;
    std::lock_guard<std::mutex> lk(st().mu);
    if (st().edits_closed) {
        NXLOG_W(kTag, "%s: file edit registered too late, the game's file system is already set up", owner ? owner : "?");
        return false;
    }
    Editor e;
    e.fn = fn;
    e.user = user;
    e.owner = nullptr;
    e.match = match;
    e.owner_name = owner ? owner : "runtime";
    // runtime edits first: a code mod's edit of the same file sees the result
    const auto it = std::find_if(st().editors.begin(), st().editors.end(), [](const Editor& x) { return !x.match; });
    st().editors.insert(it, std::move(e));
    return true;
}

namespace {

// ---- merged DLL edits (services_api.h: capturing_edits, capture_finish, dll_edits.tsv) ----
struct Absorbed {
    std::string folder, dll, key, fingerprint, by;   // by: the merged mod's folder
};
struct Captured {
    std::string folder, dll, fingerprint, key;
    bool steady = true;   // two runs of the edit gave the same file
};
struct MergeState {
    std::mutex mu;
    bool loaded = false;
    std::vector<Absorbed> absorbed;
    std::set<std::string> warned;   // "folder/dll" told to merge again
    std::vector<Captured> captured;
    std::vector<std::pair<std::string, std::string>> order;   // set_romfs_order: (mod name, romfs/ folder), the last laid wins
    bool checked = false;           // check_absorbed has run
    std::set<std::string> left_out; // merged mods not used for this start (merged_mod_left_out): their lists count for nothing
};
MergeState& ms() {
    static MergeState s;
    return s;
}

std::string capture_dir() { return config_get_str("mods", "capture_edits_to", ""); }

std::vector<std::string> split_tabs(const std::string& line) {
    std::vector<std::string> out;
    size_t at = 0;
    while (true) {
        const size_t t = line.find('\t', at);
        out.push_back(line.substr(at, t == std::string::npos ? std::string::npos : t - at));
        if (t == std::string::npos) return out;
        at = t + 1;
    }
}

// The dll_edits.tsv files of the installed mods whose RomFS is used (a merged mod switched off holds nothing the game reads).
void load_absorbed() {
    std::lock_guard<std::mutex> lk(ms().mu);
    if (ms().loaded) return;
    ms().loaded = true;
    if (!capture_dir().empty()) return;
    for (const RomfsMod& m : installed_mods()) {
        if (m.romfs.empty() || ms().left_out.count(m.name)) continue;
        std::ifstream f(std::filesystem::u8path(m.romfs).parent_path() / "dll_edits.tsv", std::ios::binary);
        std::string line;
        while (f && std::getline(f, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.empty() || line[0] == '#') continue;
            const auto c = split_tabs(line);
            if (c.size() < 4) continue;
            ms().absorbed.push_back({c[0], c[1], edit_key(c[2].c_str()), c[3], m.name});
            NXLOG_I(kTag, "%s: holds %s's edit of %s (merged)", m.name.c_str(), c[1].c_str(), c[2].c_str());
        }
    }
}

// True when the merged mods already hold this DLL's edit of `key`: the edit is skipped. A DLL changed since the merge is skipped too,
// with a notice once, so the merged rows are never added a second time.
// True when `by`'s copy of `key` is the one the game uses: no mod laid after it has the file.
bool wins_file(const std::string& by, const std::string& key) {
    const auto& o = ms().order;
    const auto it = std::find_if(o.begin(), o.end(), [&](const auto& x) { return x.first == by; });
    if (it == o.end()) return false;
    std::error_code ec;
    for (auto j = it + 1; j != o.end(); ++j)
        if (!j->second.empty() && std::filesystem::exists(std::filesystem::u8path(j->second) / std::filesystem::u8path(key.substr(1)), ec)) return false;
    return true;
}

bool absorbed(const Mod& m, const std::string& key) {
    load_absorbed();
    std::lock_guard<std::mutex> lk(ms().mu);
    for (const Absorbed& a : ms().absorbed) {
        if (a.key != key || _stricmp(a.folder.c_str(), m.folder.c_str()) != 0 || _stricmp(a.dll.c_str(), m.dll_file.c_str()) != 0) continue;
        if (!wins_file(a.by, key)) {   // another mod's copy is used ([fs] mod_priority, a name sorting ahead): the DLL edit must run
            if (ms().warned.insert(a.by + key).second)
                NXLOG_W(kTag, "%s holds %s's edit of %s, but another mod's copy of that file is used: the edit runs as usual; merge again",
                        a.by.c_str(), m.name.c_str(), key.c_str());
            continue;
        }
        if (fingerprint_of(m) != a.fingerprint && ms().warned.insert(m.folder + "/" + m.dll_file).second) {
            NXLOG_W(kTag, "%s: changed since %s was merged: its edits from then are used; merge your mods again", m.name.c_str(), a.by.c_str());
            std::lock_guard<std::mutex> lk2(st().mu);
            st().notices.push_back(m.folder + " changed since your mods were merged: merge them again");
        }
        return true;
    }
    return false;
}

bool write_bytes(const std::filesystem::path& p, const std::vector<uint8_t>& data) {
    std::error_code ec;
    std::filesystem::create_directories(p.parent_path(), ec);
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    if (!f) return false;
    f.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
    return static_cast<bool>(f);
}

// One editor's answer for `in`: true with the new bytes in `out` when it replaced the file.
bool run_editor(const Editor& e, const std::string& image_path, const std::vector<uint8_t>& in, std::vector<uint8_t>& out) {
    FileCall call;
    call.pub.path = e.match ? image_path.c_str() : e.path.c_str();
    call.pub.data = in.data();
    call.pub.size = in.size();
    call.pub.replace = &file_replace;
    e.fn(&call.pub, e.user);
    if (!call.replaced) return false;
    out = std::move(call.next);
    return true;
}

// Capture run: each code mod's edit alone on the game's own bytes, saved as that mod's copy of the file. The edit is run twice: a mod
// whose two answers differ (random values, a counter) is marked "changes" in the list, and the merger leaves its edits to the game.
void capture_one(const Editor& e, const std::string& image_path, const std::string& key, const std::vector<uint8_t>& original) {
    std::vector<uint8_t> first, second;
    if (!run_editor(e, image_path, original, first)) return;
    const bool steady = run_editor(e, image_path, original, second) && first == second;
    std::string rel = image_path;
    while (!rel.empty() && rel.front() == '/') rel.erase(rel.begin());
    const std::filesystem::path out = std::filesystem::u8path(capture_dir()) / std::filesystem::u8path(e.owner->folder) /
                                      std::filesystem::u8path(e.owner->dll_file) / "romfs" / std::filesystem::u8path(rel);
    if (!write_bytes(out, first)) {
        NXLOG_E(kTag, "%s: its edit of %s could not be saved to %s", e.owner->name.c_str(), image_path.c_str(), u8(out).c_str());
        return;
    }
    NXLOG_I(kTag, "%s: edit of %s captured (%zu -> %zu bytes)%s", e.owner->name.c_str(), image_path.c_str(), original.size(), first.size(),
            steady ? "" : "; a second run gave a different file, so the merger will leave this edit to the game");
    std::lock_guard<std::mutex> lk(ms().mu);
    ms().captured.push_back({e.owner->folder, e.owner->dll_file, fingerprint_of(*e.owner), key, steady});
}

// Capture run: the code mods' edits of one file run one after the other as in the game (each sees what the one before left), saved as
// <capture folder>/_together/romfs/<image path>. The merger compares it with its own merge of the single copies: when they differ,
// the edits build on each other (one mod looks for a row another adds) and are left to the game.
void capture_together(const std::vector<Editor>& run, const std::string& image_path, const std::vector<uint8_t>& original) {
    // written whenever two or more code mods' editors are offered the file, also when only one of them changed it this way: a mod
    // that edits alone but not after another one is exactly what the comparison is for
    if (std::count_if(run.begin(), run.end(), [](const Editor& e) { return e.owner != nullptr; }) < 2) return;
    std::vector<uint8_t> data = original, next;
    for (const Editor& e : run)
        if (e.owner && run_editor(e, image_path, data, next)) data = std::move(next);
    std::string rel = image_path;
    while (!rel.empty() && rel.front() == '/') rel.erase(rel.begin());
    const std::filesystem::path out = std::filesystem::u8path(capture_dir()) / "_together" / "romfs" / std::filesystem::u8path(rel);
    if (!write_bytes(out, data)) NXLOG_E(kTag, "the code mods' edits of %s run together could not be saved to %s", image_path.c_str(), u8(out).c_str());
}

// Once the edits close (every DLL loaded and its nxmod_early run): a merged row whose DLL is not loaded (removed, its exefs off,
// [fs] dll_mods off, declined) still has its rows in the merged file, so say so.
void check_absorbed() {
    load_absorbed();
    std::vector<std::string> gone;
    {
        std::lock_guard<std::mutex> lk(ms().mu);
        if (ms().checked) return;
        ms().checked = true;
        std::lock_guard<std::mutex> lk2(st().mu);
        for (const Absorbed& a : ms().absorbed) {
            const bool live = std::any_of(st().mods.begin(), st().mods.end(), [&](const Mod* m) {
                return !m->declined && _stricmp(m->folder.c_str(), a.folder.c_str()) == 0 && _stricmp(m->dll_file.c_str(), a.dll.c_str()) == 0;
            });
            if (!live && ms().warned.insert("gone/" + a.folder + "/" + a.dll).second) gone.push_back(a.folder + "/" + a.dll + " (in " + a.by + ")");
        }
        for (const std::string& g : gone) st().notices.push_back(g + " is not loaded, but your merged mods still hold its changes: merge again");
    }
    for (const std::string& g : gone) NXLOG_W(kTag, "%s: not loaded, but the merged file still holds its edits; merge your mods again", g.c_str());
}

}  // namespace

bool capturing_edits() { return !capture_dir().empty(); }

bool merged_mod_stale(const std::string& name, const std::string& romfs, const std::vector<std::pair<std::string, std::string>>& romfs_mods,
                      std::string* why) {
    namespace stdfs = std::filesystem;
    std::error_code ec;
    if (romfs.empty()) return false;
    const stdfs::path root = stdfs::u8path(romfs).parent_path();
    if (!stdfs::exists(root / "merged_by_obelisk_modmerge.txt", ec)) return false;   // not a merged mod
    // The record (merge_inputs.txt, tools/modmerge folder.rs merge_state): "mod <name> romfs=on|off exefs=on|off" per mod and
    // "file <mod> <path> content <fingerprint>" for each mod's copy of a file that was merged ("file <mod> <path> <size> <time>" for
    // the other files, which the merge does not hold). A merge made before records has none and is taken as it is.
    struct Copy {
        std::string mod, path, fingerprint;
    };
    std::set<std::string> rec_on, with_files;
    std::vector<Copy> merged_copies;
    bool has_record = false;
    {
        std::ifstream f(root / "merge_inputs.txt", std::ios::binary);
        std::string line;
        while (f && std::getline(f, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.empty() || line[0] == '#') continue;
            has_record = true;
            const auto c = split_tabs(line);
            if (c[0] == "incomplete") {
                *why = "its last merge stopped part-way";
                return true;
            }
            if (c[0] == "mod" && c.size() >= 3 && c[2] == "romfs=on") rec_on.insert(c[1]);
            if (c[0] == "file" && c.size() >= 2) with_files.insert(c[1]);
            if (c[0] == "file" && c.size() >= 4 && c[3].compare(0, 8, "content ") == 0) merged_copies.push_back({c[1], c[2], c[3].substr(8)});
        }
    }
    // mods/<16 hex digits>/...: the merger records every title's mods, the game lists only this title's. A recorded mod in a title
    // folder is expected only when that folder still holds a mod the game lists.
    auto title_of = [](const std::string& n) -> std::string {
        size_t at = 0;
        while (at <= n.size()) {
            const size_t e = n.find('/', at);
            const std::string part = n.substr(at, e == std::string::npos ? std::string::npos : e - at);
            if (part.size() == 16 && std::all_of(part.begin(), part.end(), [](unsigned char ch) { return std::isxdigit(ch) != 0; })) return part;
            if (e == std::string::npos) break;
            at = e + 1;
        }
        return std::string();
    };
    if (has_record) {
        std::set<std::string> now, titles;
        const stdfs::path mods_root = [&] {   // the merged mod's name is its path below the mods folder
            stdfs::path r = root;
            for (size_t i = 0; i <= static_cast<size_t>(std::count(name.begin(), name.end(), '/')); ++i) r = r.parent_path();
            return r;
        }();
        for (const auto& [n, r] : romfs_mods) {
            if (!title_of(n).empty()) titles.insert(title_of(n));
            if (n != name && !r.empty()) now.insert(n);
        }
        for (const std::string& n : with_files) {
            const std::string t = title_of(n);
            if (rec_on.count(n) && !now.count(n) && (t.empty() || titles.count(t))) {
                *why = n + " was removed or switched off since";
                return true;
            }
        }
        for (const auto& [n, r] : romfs_mods) {
            if (n == name || r.empty() || with_files.count(n)) continue;
            // a mod with files that the merge never saw (an empty romfs/ leaves no "file" line and changes nothing)
            bool any = false;
            try {
                for (stdfs::recursive_directory_iterator it(stdfs::u8path(r), ec), end; !ec && it != end; it.increment(ec))
                    if (it->is_regular_file(ec)) {
                        any = true;
                        break;
                    }
            } catch (const std::exception&) {   // a name the walk cannot hold: count the mod as having files
                any = true;
            }
            if (any) {
                *why = n + " was added or switched on since";
                return true;
            }
        }
        // each mod's copy of a merged file must still be the bytes that were merged (a mod updated in place)
        for (const Copy& c : merged_copies) {
            if (!now.count(c.mod)) continue;   // another title's, or handled above
            const std::string got = dll_fingerprint(mods_root / stdfs::u8path(c.mod) / "romfs" / stdfs::u8path(c.path));
            if (got != c.fingerprint) {
                *why = c.mod + "'s " + c.path + " changed since";
                return true;
            }
        }
    }
    // the code mods whose edits it holds: each must be loaded and be the same DLL
    std::ifstream f(root / "dll_edits.tsv", std::ios::binary);
    std::string line;
    std::lock_guard<std::mutex> lk(st().mu);
    while (f && std::getline(f, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        const auto c = split_tabs(line);
        if (c.size() < 4) continue;
        const auto it = std::find_if(st().mods.begin(), st().mods.end(), [&](const Mod* m) {
            return !m->declined && _stricmp(m->folder.c_str(), c[0].c_str()) == 0 && _stricmp(m->dll_file.c_str(), c[1].c_str()) == 0;
        });
        if (it == st().mods.end()) {
            *why = c[0] + "'s " + c[1] + " is not loaded (removed, switched off, or code mods are off), and the merge holds its changes";
            return true;
        }
        if (fingerprint_of(**it) != c[3]) {
            *why = c[0] + "'s " + c[1] + " changed since";
            return true;
        }
    }
    return false;
}

void merged_mod_left_out(const std::string& name, const std::string& why) {
    NXLOG_W(kTag, "%s: this merged mod is out of date (%s) and is not used for this start; run the mod merger again", name.c_str(), why.c_str());
    {
        std::lock_guard<std::mutex> lk(ms().mu);
        ms().left_out.insert(name);
    }
    std::lock_guard<std::mutex> lk(st().mu);
    st().notices.push_back(name + " is out of date (" + why + ") and was not used: run the mod merger again");
}

void set_romfs_order(const std::vector<std::pair<std::string, std::string>>& mods) {
    std::lock_guard<std::mutex> lk(ms().mu);
    ms().order = mods;
}

void capture_finish(bool ok) {
    if (!capturing_edits()) return;
    if (!ok) {
        NXLOG_E(kTag, "capture run: the RomFS could not be set up, nothing captured");
        log_flush();
        TerminateProcess(GetCurrentProcess(), 1);
    }
    std::string text = "# Code mods' file edits, each run alone on the game's own file, in the order the game runs them (tools/modmerge)\n"
                       "# order\tmod folder\tDLL\tDLL fingerprint\timage path\tsteady (the same file from two runs) or changes\n";
    {
        std::lock_guard<std::mutex> lk(ms().mu);
        for (size_t i = 0; i < ms().captured.size(); ++i) {
            const Captured& c = ms().captured[i];
            text += std::to_string(i) + "\t" + c.folder + "\t" + c.dll + "\t" + c.fingerprint + "\t" + c.key + "\t" + (c.steady ? "steady" : "changes") + "\n";
        }
    }
    const std::filesystem::path list = std::filesystem::u8path(capture_dir()) / "dll_edits.tsv";
    const bool written = write_bytes(list, std::vector<uint8_t>(text.begin(), text.end()));
    NXLOG_I(kTag, "captured %zu code mod file edit(s) into %s%s; ending this run", ms().captured.size(), capture_dir().c_str(), written ? "" : " (the list could not be written)");
    log_flush();
    // TerminateProcess, not ExitProcess: this thread holds the file system's lock and other threads are mid-work; the files are closed
    TerminateProcess(GetCurrentProcess(), written ? 0 : 1);
}

bool file_edit_run(const std::string& image_path, std::vector<uint8_t>& data) {
    const std::string key = edit_key(image_path.c_str());
    std::vector<Editor> run;
    {
        std::lock_guard<std::mutex> lk(st().mu);
        st().edits_closed = true;
        for (const Editor& e : st().editors)
            if (editor_matches(e, key)) run.push_back(e);
    }
    if (capturing_edits()) {   // the code mods' edits, each alone; the runtime's own edits are not part of a mod
        const std::vector<uint8_t> original = data;
        for (const Editor& e : run)
            if (e.owner) capture_one(e, image_path, key, original);
        capture_together(run, image_path, original);
        return false;
    }
    bool changed = false;
    for (const Editor& e : run) {   // each editor sees what the one before it left
        if (e.owner && absorbed(*e.owner, key)) {
            NXLOG_I(kTag, "%s: edit of %s skipped: a merged mod already holds it", e.owner->name.c_str(), image_path.c_str());
            continue;
        }
        FileCall call;
        call.pub.path = e.match ? image_path.c_str() : e.path.c_str();
        call.pub.data = data.data();
        call.pub.size = data.size();
        call.pub.replace = &file_replace;
        e.fn(&call.pub, e.user);
        if (!call.replaced) continue;
        NXLOG_I(kTag, "%s: %s edited (%zu -> %zu bytes)", e.owner ? e.owner->name.c_str() : !e.owner_name.empty() ? e.owner_name.c_str() : "?",
                image_path.c_str(), data.size(),
                call.next.size());
        data = std::move(call.next);
        changed = true;
    }
    return changed;
}

void register_interfaces() {
    // obeliskchamber.list (version 1): open_list by name, which in versions 4 and 5 shares its member with add_panel
    static const NxModListApi kList = {sizeof(NxModListApi), 1, &open_list};
    static const bool added = nxrt::nxmod::interfaces().add(NXMOD_LIST_INTERFACE, 1, &kList);
    (void)added;
}

void load_dll_mods(uint64_t base, uint64_t frame_update) {
    if (st().loaded) return;
    st().loaded = true;
    register_interfaces();   // before any mod can ask (nxmod_early)
    st().main_base = base;
    // a mod whose hook sites this build was not lifted with: say so on screen as well as in the log, since its hooks would never run
    for (const RomfsMod& mod : installed_mods()) {
        if (mod.exefs.empty()) continue;
        const int missing = sites_missing(u8(std::filesystem::u8path(mod.exefs).parent_path()));
        if (missing <= 0) continue;
        NXLOG_W(kTag, "%s: %d of its hook sites (exefs/*.sites) are not in this build: its hooks will not run. Run Set up.",
                mod.name.c_str(), missing);
        std::lock_guard<std::mutex> lk(st().mu);
        st().notices.push_back(mod.name + ": run Set up (its hook sites are not in this build)");
        st().missing_sites.emplace_back(mod.name, missing);
    }
    if (!config_get_bool("fs", "dll_mods", true)) {
        NXLOG_I(kTag, "code mods (exefs/*.dll) are off ([fs] dll_mods = false)");
        {
            std::lock_guard<std::mutex> lk(st().mu);
            st().dll_mods = false;
        }
        write_status("loaded");
        return;
    }
    namespace stdfs = std::filesystem;
    for (const RomfsMod& mod : installed_mods()) {
        if (mod.exefs.empty()) continue;
        std::error_code ec;
        std::vector<stdfs::path> dlls;
        for (const stdfs::directory_entry& e : stdfs::directory_iterator(stdfs::u8path(mod.exefs), ec)) {
            if (!e.is_regular_file(ec)) continue;
            std::wstring ext = e.path().extension().wstring();
            std::transform(ext.begin(), ext.end(), ext.begin(), ::towlower);
            if (ext == L".dll") dlls.push_back(e.path());
        }
        std::sort(dlls.begin(), dlls.end());
        for (const stdfs::path& p : dlls) load_one(mod.name, stdfs::u8path(mod.exefs).parent_path(), p, base);
    }
    write_status("loaded");
    std::lock_guard<std::mutex> lk(st().mu);
    if (st().mods.empty()) return;
    if (frame_update) st().frame_hook = hook_add_entry(base + frame_update, &frame_hook);
    else NXLOG_W(kTag, "the game names no frame boundary: code mods are loaded but never started");
}

int list_or_panel(void* a, void* b, void* c) { return list_or_panel_impl(a, b, c); }

// ---- the Mods window's panels (mod API version 5) ----
std::vector<PanelInfo> panels() {
    std::lock_guard<std::mutex> lk(st().mu);
    std::vector<PanelInfo> out;
    out.reserve(st().panels.size());
    for (const Panel& p : st().panels)
        if (p.live) out.push_back({p.title, p.owner ? p.owner->name : std::string(), p.fn, p.user});
    return out;
}
bool has_panels() { return st().live_panels.load(std::memory_order_relaxed) != 0; }

void set_panel_visible(bool visible) { g_panel_visible.store(visible, std::memory_order_relaxed); }

}  // namespace nxrt::services::modapi
