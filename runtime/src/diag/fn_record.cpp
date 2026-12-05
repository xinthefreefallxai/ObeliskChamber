// SPDX-License-Identifier: GPL-3.0-or-later
// Call recorder for the lifter's whole-function tests (recomp/oracle/fncheck, [diag] fn_record; off by default, test runs only).
// For each listed guest function the first [diag] fn_record_calls calls are saved at entry, in fncheck's file format
// (recomp/oracle/fncheck/fncase.py): every register, and the memory the call may touch:
//   * base.fnc, once: every readable page of the main module as it is at the first recorded call (code, read-only data, data),
//     and the data pages of the other modules (sdk, subsdk*, rtld), with the module list (name, base, size) in its header;
//   * modules.fnc, once: the other modules' code pages (fncheck.py check --modules follows calls into them; without it such a
//     call counts as leaving);
//   * per call: the modules' writable pages that differ from base.fnc, the stack from 64 KiB below SP to 16 KiB above it,
//     the thread's TLS blocks, and the pages reachable from the registers, from the function's seed slots and from those pages
//     by following pointers into the heap, the alias views, the stacks and the SDK modules, [diag] fn_record_depth levels deep
//     (default 4) and up to [diag] fn_record_pages pages a call (default 1024). Each pointer saves its own page and the one at
//     +0x200; a pointer in a register or seed slot also [diag] fn_record_below bytes below it (default 0; for code that
//     indexes backwards from an argument). [diag] fn_record_ms (default 100) caps the time a call spends here before the
//     search stops (the game thread waits meanwhile); each case's note gives that time.
// Seed slots ([diag] fn_record_seeds, written by `fncheck.py seeds` from an earlier recording's incomplete calls): lines
// `<function> <address>` naming a module word (a global) whose value the function follows, so the object it points to at
// the call is recorded although no register points into it.
// fncheck replays each call under Unicorn and as lifted code and compares the results. A call that touches a page the
// recording lacks is reported there as incomplete (no verdict), so the pointer search only has to be good, not perfect.
//
// [diag] fn_record = a file of guest addresses (hex, one per line, # comments) or a comma list. A function is recorded only
// when the build has an entry hook site on it (`entryhook <addr>`, from main.sites or a mod's exefs/*.sites).
// [diag] fn_record_dir = where the files go (default fncheck_record, next to the working directory).
// Recorded memory is game data: the files stay on the PC that made them.
#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <chrono>
#include <algorithm>
#include <vector>

#include "nxrt/config.h"
#include "nxrt/hooks.h"
#include "nxrt/log.h"
#include "nxrt/memory.h"
#include "nxrt/module.h"

namespace nxrt {
namespace {

constexpr uint64_t kPage = 0x1000;
constexpr uint64_t kStackBelow = 0x10000, kStackAbove = 0x4000;   // fncheck.py STACK_BELOW / STACK_ABOVE
constexpr uint64_t kSeedReach = 0x4000;                           // fncheck.py SEED_REACH
constexpr uint32_t kW = 1, kX = 2;                                  // fncase.py region flags

struct Recorder {
    std::mutex mu;
    std::string dir;
    int64_t calls = 50;
    std::unordered_map<uint64_t, std::atomic<int64_t>*> seen;      // function -> calls recorded (filled before the hooks go live)
    bool base_done = false;
    uint64_t main_base = 0, main_size = 0;
    std::map<uint64_t, std::vector<uint8_t>> base_rw;                // writable module pages at base time, for the diff
    std::unordered_map<uint64_t, std::vector<uint64_t>> seeds;       // function -> module words to follow ([diag] fn_record_seeds)
    int depth = 4;
    size_t max_pages = 1024;
    int64_t max_ms = 100;                                            // [diag] fn_record_ms: time cap of one call's pointer search
    uint64_t below = 0;                                              // bytes below each pointer also saved ([diag] fn_record_below)
    uint64_t files = 0, failures = 0;
    uint64_t rec = 0;                                                // this run's id, in base.fnc and every case
};
Recorder* g_rec = nullptr;

// Copies one page if this process can read it (a guard page, a reserved or unmapped one: false).
bool read_page(uint64_t addr, uint8_t* out) {
    SIZE_T n = 0;
    return ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(addr), out, kPage, &n) && n == kPage;
}

// One VirtualQuery: false when the page is not committed and readable (reserved, free, PAGE_NOACCESS, a guard page);
// otherwise true with its fncase flags.
bool page_info(uint64_t addr, uint32_t* flags) {
    MEMORY_BASIC_INFORMATION mbi{};
    *flags = 0;
    if (!VirtualQuery(reinterpret_cast<const void*>(addr), &mbi, sizeof mbi) || mbi.State != MEM_COMMIT ||
        (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)))
        return false;
    const DWORD p = mbi.Protect & 0xff;
    uint32_t& f = *flags;
    if (p == PAGE_READWRITE || p == PAGE_WRITECOPY || p == PAGE_EXECUTE_READWRITE || p == PAGE_EXECUTE_WRITECOPY) f |= kW;
    if (p == PAGE_EXECUTE_READ || p == PAGE_EXECUTE_READWRITE || p == PAGE_EXECUTE || p == PAGE_EXECUTE_WRITECOPY) f |= kX;
    return true;
}


// A value worth following: inside a guest range whose pages are not already in base.fnc.
bool chase_target(uint64_t v) {
    using namespace mem;
    return (v >= kHeapBase && v < kHeapBase + kHeapMax) || (v >= kAliasBase && v < kAliasBase + kAliasSize) ||
           (v >= kStackBase && v < kStackBase + kStackSize) || (v >= kKernelBase && v < kKernelBase + kKernelSize) ||
           (v >= kSdkBase && v < kHeapBase);
}

struct Pages {
    std::map<uint64_t, std::pair<std::vector<uint8_t>, uint32_t>> m;   // address -> bytes, flags
    bool add(uint64_t a, uint32_t flags) {
        a &= ~(kPage - 1);
        if (m.count(a)) return true;
        std::vector<uint8_t> b(kPage);
        if (!read_page(a, b.data())) return false;
        m.emplace(a, std::make_pair(std::move(b), flags));
        return true;
    }
};

std::string dec(uint64_t v) { char b[24]; std::snprintf(b, sizeof b, "%llu", static_cast<unsigned long long>(v)); return b; }

// fncase.py write(): magic, version, header length, JSON header, padding to 16, the regions' bytes (runs of pages with equal flags)
bool write_file(const std::string& path, const std::string& head_fields, const Pages& p) {
    struct Run { uint64_t addr; uint32_t flags; std::vector<const std::vector<uint8_t>*> pages; };
    std::vector<Run> runs;
    for (const auto& [a, bf] : p.m) {
        if (!runs.empty() && runs.back().addr + runs.back().pages.size() * kPage == a && runs.back().flags == bf.second)
            runs.back().pages.push_back(&bf.first);
        else
            runs.push_back({a, bf.second, {&bf.first}});
    }
    std::string h = "{" + head_fields + ",\"regions\":[";
    for (size_t i = 0; i < runs.size(); ++i)
        h += (i ? ",[" : "[") + dec(runs[i].addr) + "," + dec(runs[i].pages.size() * kPage) + "," + dec(runs[i].flags) + "]";
    h += "]}";
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    std::setvbuf(f, nullptr, _IOFBF, 1 << 20);
    const uint32_t ver = 1, len = static_cast<uint32_t>(h.size());
    std::fwrite("NXFC", 1, 4, f);
    std::fwrite(&ver, 4, 1, f);
    std::fwrite(&len, 4, 1, f);
    std::fwrite(h.data(), 1, h.size(), f);
    static const char zero[16] = {};
    std::fwrite(zero, 1, (16 - (12 + h.size()) % 16) % 16, f);
    for (const Run& r : runs)
        for (const auto* pg : r.pages) std::fwrite(pg->data(), 1, kPage, f);
    return std::fclose(f) == 0;
}

void take_base(Recorder& r) {
    r.base_done = true;
    Module* m = module_at(mem::kMainBase);
    if (!m) { NXLOG_W("fncheck", "fn_record: no main module at 0x%llx", static_cast<unsigned long long>(mem::kMainBase)); return; }
    r.main_base = m->base();
    r.main_size = m->size();
    Pages p, code;
    size_t main_pages = 0;
    std::string mods;                          // "modules": [[name, base, size], ...] in load order (import resolution, fncheck.py)
    for (Module* mod : modules()) {
        const bool is_main = mod == m;
        mods += std::string(mods.empty() ? "" : ",") + "[\"" + mod->name() + "\"," + dec(mod->base()) + "," + dec(mod->size()) + "]";
        for (uint64_t a = mod->base(); a < mod->base() + mod->size(); a += kPage) {
            uint32_t fl;
            if (!page_info(a, &fl)) continue;
            if (!is_main && (fl & kX)) {             // other modules' code goes to modules.fnc: a check that uses it follows imports
                code.add(a, fl);
                continue;
            }
            if (!p.add(a, fl)) continue;
            main_pages += is_main ? 1 : 0;
            if (fl & kW) r.base_rw[a] = p.m[a].first;
        }
    }
    const std::string path = r.dir + "\\base.fnc";
    const std::string code_path = r.dir + "\\modules.fnc";
    if (!write_file(code_path, "\"kind\":\"modules\",\"rec\":" + dec(r.rec) + ",\"note\":\"the code pages of the modules other than main\"", code))
        NXLOG_W("fncheck", "fn_record: cannot write %s (imports cannot be followed)", code_path.c_str());
    if (!write_file(path, "\"kind\":\"base\",\"rec\":" + dec(r.rec) + ",\"modules\":[" + mods + "]" +
                              ",\"note\":\"main's pages and the other modules' data pages at the first recorded call\"", p)) {
        NXLOG_W("fncheck", "fn_record: cannot write %s: the calls recorded in this run cannot be checked", path.c_str());
        return;
    }
    ++r.files;
    NXLOG_I("fncheck", "fn_record: base %s: %zu pages (%zu of main, %zu writable)", path.c_str(), p.m.size(), main_pages,
            r.base_rw.size());
}

int record(::Ctx* c, uint64_t addr, void* user) {
    auto* n = static_cast<std::atomic<int64_t>*>(user);
    Recorder& r = *g_rec;
    if (n->load(std::memory_order_relaxed) >= r.calls) return 0;
    std::lock_guard<std::mutex> lk(r.mu);
    const int64_t k = n->load(std::memory_order_relaxed);
    if (k >= r.calls) return 0;
    n->store(k + 1, std::memory_order_relaxed);
    const auto t0 = std::chrono::steady_clock::now();   // the note's time: the whole stall after the lock, but the file write
    if (!r.base_done) take_base(r);

    Pages p;
    std::vector<uint8_t> cur(kPage);
    for (const auto& [a, b] : r.base_rw)       // module pages that changed since base.fnc (ReadProcessMemory: the SDK can make
        if (read_page(a, cur.data()) && std::memcmp(cur.data(), b.data(), kPage) != 0)   // static data no-access, svc_memory.cpp)
            p.m.emplace(a, std::make_pair(cur, kW));
    const uint64_t sp = c->x[31];
    for (uint64_t a = (sp - kStackBelow) & ~(kPage - 1); a < sp + kStackAbove; a += kPage) p.add(a, kW);
    std::deque<std::pair<uint64_t, int>> todo;
    size_t chased = 0;                         // pages the pointer search added: the cap counts these alone
    std::unordered_set<uint64_t> tried;        // pages probed in this call, saved or not: each is queried once (a pointer-dense
                                               // page names the same unreadable pages hundreds of times)
    bool out_of_time = false;                  // [diag] fn_record_ms: the call's game thread waits while the search runs
    auto seed = [&](uint64_t v, int depth, uint64_t span = 0x200) {
        if (!chase_target(v) || out_of_time) return;
        auto take = [&](uint64_t a) {          // with the page's own flags: an SDK code page must stay executable for Unicorn
            a &= ~(kPage - 1);
            if (chased >= r.max_pages || !tried.insert(a).second || p.m.count(a)) return;
            if (std::chrono::steady_clock::now() - t0 > std::chrono::milliseconds(r.max_ms)) { out_of_time = true; return; }
            uint32_t fl;
            if (!page_info(a, &fl)) return;    // unreadable: no ReadProcessMemory
            if (fl & kX) { p.add(a, fl); return; }     // code: saved, not searched for pointers, not counted
            if (p.add(a, kW)) { todo.emplace_back(a, depth); ++chased; }
        };
        for (uint64_t a = v & ~(kPage - 1); a <= ((v + span) & ~(kPage - 1)); a += kPage) take(a);   // the pointer's own pages first
        if (depth == 1)                        // [diag] fn_record_below: registers and seed slots only, so the page budget
            for (uint64_t k = kPage; k <= r.below && k <= v; k += kPage) take(v - k);   // still reaches deeper objects
    };
    seed(c->tpidr, 1);
    seed(c->tpidrro, 1);
    for (int i = 0; i < 32; ++i) seed(c->x[i], 1);
    if (auto it = r.seeds.find(addr); it != r.seeds.end())
        for (uint64_t slot : it->second) {
            uint64_t v = 0;
            SIZE_T got = 0;
            if (ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(slot), &v, 8, &got) && got == 8)
                seed(v, 1, kSeedReach);           // the object the slot points to, as far as fncheck.py seeds looked
        }
    while (!todo.empty()) {
        auto [a, depth] = todo.front();
        todo.pop_front();
        if (depth >= r.depth) continue;
        const auto& b = p.m[a].first;
        for (size_t o = 0; o < kPage; o += 8) {
            uint64_t v;
            std::memcpy(&v, b.data() + o, 8);
            seed(v, depth + 1);
        }
    }
    // the header: fncase.py's 'case' keys
    std::ostringstream h;
    h << "\"kind\":\"case\",\"rec\":" << r.rec << ",\"fn\":" << addr << ",\"regs\":{\"x\":[";
    for (int i = 0; i < 31; ++i) h << (i ? "," : "") << c->x[i];
    h << "],\"sp\":" << sp << ",\"v\":[";
    for (int i = 0; i < 32; ++i) {
        char v[40];
        std::snprintf(v, sizeof v, "\"%016llx%016llx\"", static_cast<unsigned long long>(c->v[i].d[1]), static_cast<unsigned long long>(c->v[i].d[0]));
        h << (i ? "," : "") << v;
    }
    h << "],\"nzcv\":" << ((c->N << 3) | (c->Z << 2) | (c->C << 1) | c->V) << ",\"fpcr\":" << c->fpcr << ",\"fpsr\":" << c->fpsr
      << ",\"tpidr\":" << c->tpidr << ",\"tpidrro\":" << c->tpidrro << "},\"note\":\"call " << (k + 1) << ", thread "
      << GetCurrentThreadId() << ", " << p.m.size() << " pages, "
      << (out_of_time ? "pointer search stopped by fn_record_ms" : chased >= r.max_pages ? "pointer search capped" : "pointer search complete")
      << ", " << std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count() << " ms"
      << "\"";
    char name[64];
    std::snprintf(name, sizeof name, "\\%llx_%03lld.fnc", static_cast<unsigned long long>(addr), static_cast<long long>(k));
    if (write_file(r.dir + name, h.str(), p)) ++r.files;
    else if (r.failures++ == 0) NXLOG_W("fncheck", "fn_record: cannot write %s%s", r.dir.c_str(), name);
    return 0;   // the function runs as usual
}

std::vector<uint64_t> parse_list(const std::string& v) {
    std::string text = v;
    if (v.find(',') == std::string::npos) {
        std::ifstream f(v);
        if (f) { std::stringstream ss; ss << f.rdbuf(); text = ss.str(); }
    }
    std::vector<uint64_t> out;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        line = line.substr(0, line.find('#'));
        for (size_t i = 0; i < line.size();) {
            size_t j = line.find_first_of(", \t\r", i);
            if (j == std::string::npos) j = line.size();
            if (j > i) {
                const uint64_t a = std::strtoull(line.substr(i, j - i).c_str(), nullptr, 16);
                if (a) out.push_back(a);
            }
            i = j + 1;
        }
    }
    return out;
}

}  // namespace

void fn_record_install() {
    const std::string list = config_get_str("diag", "fn_record", "");
    if (list.empty()) return;
    auto* r = new Recorder();
    r->dir = config_get_str("diag", "fn_record_dir", "fncheck_record");
    r->calls = config_get_int("diag", "fn_record_calls", 50);
    r->depth = static_cast<int>(config_get_int("diag", "fn_record_depth", 4));
    r->max_pages = static_cast<size_t>(config_get_int("diag", "fn_record_pages", 1024));
    r->max_ms = std::max<int64_t>(1, config_get_int("diag", "fn_record_ms", 100));
    const int64_t below = config_get_int("diag", "fn_record_below", 0);
    r->below = below < 0 ? 0 : below > 0x40000 ? 0x40000 : static_cast<uint64_t>(below);   // at most 256 KiB
    const std::string seeds = config_get_str("diag", "fn_record_seeds", "");
    if (!seeds.empty()) {
        std::ifstream f(seeds);
        std::string line;
        while (std::getline(f, line)) {
            line = line.substr(0, line.find('#'));
            std::istringstream in(line);
            std::string fn, slot;
            if (in >> fn >> slot) r->seeds[std::strtoull(fn.c_str(), nullptr, 16)].push_back(std::strtoull(slot.c_str(), nullptr, 16));
        }
        if (r->seeds.empty()) NXLOG_W("fncheck", "fn_record: no seeds read from %s", seeds.c_str());
    }
    std::error_code ec;
    std::filesystem::create_directories(r->dir, ec);
    if (ec) NXLOG_W("fncheck", "fn_record: cannot create %s: %s", r->dir.c_str(), ec.message().c_str());
    r->rec = (static_cast<uint64_t>(GetCurrentProcessId()) << 32) ^ GetTickCount64();
    const std::vector<uint64_t> fns = parse_list(list);
    for (uint64_t a : fns) r->seen.emplace(a, new std::atomic<int64_t>(0));
    g_rec = r;
    for (auto& [a, n] : r->seen) hook_add_entry(a, record, n);
    NXLOG_I("fncheck", "fn_record: %zu functions, up to %lld calls each, depth %d, %zu pages a call, seeds for %zu functions, into %s"
            " (a function needs an entryhook site in this build)", r->seen.size(), static_cast<long long>(r->calls), r->depth,
            r->max_pages, r->seeds.size(), r->dir.c_str());
}

}  // namespace nxrt
