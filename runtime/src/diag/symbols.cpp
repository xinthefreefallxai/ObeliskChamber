// SPDX-License-Identifier: GPL-3.0-or-later
// Host-code symbolisation from the MSVC-format linker map that lld-link writes next to the exe (/MAP). Reads the
// "Publics by Value" and "Static symbols" entries, undecorates the MSVC names with dbghelp and resolves a host address
// to the nearest preceding symbol. Only the main exe has a table; other modules are reported by name and offset.
//
// Linux: there is no linker map to read. The table is the ELF symbol table (.symtab, else .dynsym) of /proc/self/exe, read with mmap by
// symbols_load_map() (the function symbols, sorted by address; Itanium names are demangled when a lookup describes them), so an exe
// that is not stripped names its host frames without -rdynamic. Other modules (libc, the Vulkan driver, ...) are named by dladdr.
// symbols_load_map_text still parses MSVC-format map text (the tests feed it fixed text); symbols_load_map(path) with a path reads such a
// text file on both platforms.
#include "nxrt/symbols.h"

#ifdef _WIN32
#include <windows.h>
#include <dbghelp.h>
#else
#include <cxxabi.h>
#include <dlfcn.h>
#include <elf.h>
#include <fcntl.h>
#include <link.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string_view>
#include <vector>

#ifdef _WIN32
#pragma comment(lib, "dbghelp.lib")
#endif

namespace nxrt {
namespace {

constexpr uint64_t kDefaultPreferredBase = 0x140000000ull;  // MSVC default exe base, used when the map has no such line
constexpr uint64_t kMaxSymbolDistance = 1ull << 20;          // a symbol start further back than 1 MiB is not used
constexpr size_t kMaxDescribeName = 120;

struct Entry {
    uint64_t rva;      // relative to the image base the map was written for
    std::string name;  // undecorated when dbghelp could do it, otherwise the raw name
};

struct Table {
    std::vector<Entry> entries;  // sorted by rva
};

// Copy-on-write: a load builds a new table and swaps the pointer; readers keep the table they copied.
std::shared_mutex g_table_mu;
std::shared_ptr<const Table> g_table = std::make_shared<Table>();
#ifdef _WIN32
// dbghelp is not thread safe.
std::mutex g_dbghelp_mu;
#endif

std::shared_ptr<const Table> current_table() {
    std::shared_lock lk(g_table_mu);
    return g_table;
}

void install_table(std::shared_ptr<const Table> t) {
    std::unique_lock lk(g_table_mu);
    g_table = std::move(t);
}

bool is_space(char c) { return c == ' ' || c == '\t' || c == '\r'; }

struct Token {
    size_t pos;
    size_t len;
};

std::vector<Token> tokenize(std::string_view line) {
    std::vector<Token> out;
    size_t i = 0;
    while (i < line.size()) {
        while (i < line.size() && is_space(line[i])) ++i;
        size_t start = i;
        while (i < line.size() && !is_space(line[i])) ++i;
        if (i > start) out.push_back({start, i - start});
    }
    return out;
}

std::string_view trim(std::string_view s) {
    while (!s.empty() && is_space(s.front())) s.remove_prefix(1);
    while (!s.empty() && is_space(s.back())) s.remove_suffix(1);
    return s;
}

int hex_value(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool parse_hex(std::string_view s, uint64_t& out) {
    if (s.empty() || s.size() > 16) return false;
    uint64_t v = 0;
    for (char c : s) {
        int d = hex_value(c);
        if (d < 0) return false;
        v = (v << 4) | static_cast<uint64_t>(d);
    }
    out = v;
    return true;
}

// "XXXX:XXXXXXXX" as written in the map (segment:offset).
bool parse_seg_off(std::string_view s, unsigned& seg) {
    if (s.size() != 13 || s[4] != ':') return false;
    uint64_t seg64 = 0, off = 0;
    if (!parse_hex(s.substr(0, 4), seg64) || !parse_hex(s.substr(5, 8), off)) return false;
    seg = static_cast<unsigned>(seg64);
    return true;
}

#ifndef _WIN32
// Linux: names stay raw in the table (a 100k-function exe would spend seconds demangling at load); a lookup demangles the one it returns.
std::string undecorate(const std::string& raw) { return raw; }
std::string demangle(const std::string& raw) {
    if (raw.size() < 3 || raw[0] != '_' || raw[1] != 'Z') return raw;
    int status = 0;
    char* d = abi::__cxa_demangle(raw.c_str(), nullptr, nullptr, &status);
    if (!d) return raw;
    std::string out = d;
    free(d);
    return out;
}
#else
std::string undecorate(const std::string& raw) {
    if (raw.size() < 2 || raw[0] != '?') return raw;
    constexpr DWORD kFlags = UNDNAME_NO_ACCESS_SPECIFIERS | UNDNAME_NO_MEMBER_TYPE | UNDNAME_NO_ALLOCATION_LANGUAGE;
    char buf[4096];
    std::lock_guard lk(g_dbghelp_mu);
    DWORD n = UnDecorateSymbolName(raw.c_str(), buf, sizeof buf, kFlags);
    if (n == 0) return raw;
    buf[sizeof buf - 1] = '\0';
    return buf;
}
#endif

struct RawSymbol {
    unsigned seg;
    uint64_t abs;  // the Rva+Base column as written (runtime address at the preferred base)
    std::string name;
};

struct ParsedMap {
    uint64_t preferred = kDefaultPreferredBase;
    bool have_sections = false;
    std::map<unsigned, std::string> seg_class;  // segment number -> class (CODE, DATA, ...), from the section table
    std::vector<RawSymbol> raw;
};

// One line of the symbol tables: "<seg>:<off>  <name...>  <16 hex Rva+Base>  <Lib:Object>". Section-table rows
// ("<seg>:<off>  <len>H  <section>  <class>") are recorded in pm.seg_class. Anything else is ignored.
void parse_line(std::string_view line, ParsedMap& pm) {
    auto toks = tokenize(line);
    if (toks.size() < 4) return;
    auto tok = [&](size_t k) { return line.substr(toks[k].pos, toks[k].len); };
    unsigned seg = 0;
    if (!parse_seg_off(tok(0), seg)) return;
    const size_t n = toks.size();

    uint64_t abs = 0;
    if (tok(n - 2).size() == 16 && parse_hex(tok(n - 2), abs)) {
        size_t name_begin = toks[0].pos + toks[0].len;
        size_t name_end = toks[n - 2].pos;
        std::string_view name = trim(line.substr(name_begin, name_end - name_begin));
        if (name.empty()) return;
        pm.raw.push_back({seg, abs, std::string(name)});
        return;
    }

    uint64_t len = 0;
    if (n == 4 && tok(1).size() == 9 && tok(1)[8] == 'H' && parse_hex(tok(1).substr(0, 8), len)) {
        pm.seg_class[seg] = std::string(tok(3));
        pm.have_sections = true;
    }
}

ParsedMap parse_map_text(std::string_view text) {
    ParsedMap pm;
    constexpr std::string_view kPref = "Preferred load address is ";
    if (size_t p = text.find(kPref); p != std::string_view::npos) {
        uint64_t v = 0;
        size_t i = p + kPref.size(), digits = 0;
        while (i < text.size() && digits < 16 && hex_value(text[i]) >= 0) {
            v = (v << 4) | static_cast<uint64_t>(hex_value(text[i]));
            ++i;
            ++digits;
        }
        if (digits) pm.preferred = v;
    }
    size_t pos = 0;
    while (pos < text.size()) {
        size_t eol = text.find('\n', pos);
        if (eol == std::string_view::npos) eol = text.size();
        parse_line(text.substr(pos, eol - pos), pm);
        pos = eol + 1;
    }
    return pm;
}

std::shared_ptr<Table> build_table(const ParsedMap& pm) {
    auto t = std::make_shared<Table>();
    for (const auto& r : pm.raw) {
        if (r.seg == 0) continue;  // absolute / linker-defined
        if (pm.have_sections) {
            auto it = pm.seg_class.find(r.seg);
            if (it == pm.seg_class.end() || it->second != "CODE") continue;  // not in the executable image
        }
        if (r.abs < pm.preferred) continue;
        uint64_t rva = r.abs - pm.preferred;
        if (rva == 0) continue;
        t->entries.push_back({rva, undecorate(r.name)});
    }
    std::sort(t->entries.begin(), t->entries.end(),
              [](const Entry& a, const Entry& b) { return a.rva < b.rva; });
    return t;
}

#ifdef _WIN32
// <exe path with .map instead of the extension>
std::string default_map_path() {
    char buf[1024];
    DWORD n = GetModuleFileNameA(nullptr, buf, sizeof buf);
    if (n == 0 || n >= sizeof buf) return {};
    std::string p(buf, n);
    size_t slash = p.find_last_of("\\/");
    size_t dot = p.find_last_of('.');
    if (dot != std::string::npos && (slash == std::string::npos || dot > slash)) p.erase(dot);
    return p + ".map";
}
#endif

std::string hex64(uint64_t v) {
    char b[32];
    std::snprintf(b, sizeof b, "%llx", static_cast<unsigned long long>(v));
    return b;
}

}  // namespace

namespace {

std::mutex g_path_mu;
std::string g_loaded_path;

bool read_file(const std::string& path, std::string& text) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    text.assign((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    return true;
}

#ifdef _WIN32
// The path the linker recorded for the exe's PDB (CodeView record in the debug directory), with .map as the extension: the build
// folder, where pkp.map sits, when the exe was copied somewhere else (the play folder) without its map. Empty when there is none
// (the package flavour links with /PDBALTPATH:pkp.pdb: a bare name, which the caller resolves against the exe folder anyway).
std::string map_path_from_debug_directory() {
    const auto* base = reinterpret_cast<const unsigned char*>(GetModuleHandleA(nullptr));
    if (!base) return {};
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return {};
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return {};
    const IMAGE_DATA_DIRECTORY& dd = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DEBUG];
    if (!dd.VirtualAddress || dd.Size < sizeof(IMAGE_DEBUG_DIRECTORY)) return {};
    const auto* dir = reinterpret_cast<const IMAGE_DEBUG_DIRECTORY*>(base + dd.VirtualAddress);
    for (size_t i = 0; i < dd.Size / sizeof(IMAGE_DEBUG_DIRECTORY); ++i) {
        if (dir[i].Type != IMAGE_DEBUG_TYPE_CODEVIEW || dir[i].SizeOfData < 25 || !dir[i].AddressOfRawData) continue;
        const unsigned char* cv = base + dir[i].AddressOfRawData;
        if (std::memcmp(cv, "RSDS", 4) != 0) continue;
        const size_t maxlen = dir[i].SizeOfData - 24;
        std::string pdb(reinterpret_cast<const char*>(cv + 24), strnlen(reinterpret_cast<const char*>(cv + 24), maxlen));
        size_t slash = pdb.find_last_of("\\/");
        size_t dot = pdb.find_last_of('.');
        if (dot == std::string::npos || (slash != std::string::npos && dot < slash)) return {};
        return pdb.substr(0, dot) + ".map";
    }
    return {};
}

// "Timestamp is XXXXXXXX" of a map against the exe's header: the map belongs to this build.
bool map_matches_exe(const std::string& text) {
    constexpr std::string_view kTs = "Timestamp is ";
    const size_t p = text.find(kTs);
    if (p == std::string::npos || p > 4096) return false;
    uint64_t v = 0;
    size_t i = p + kTs.size(), digits = 0;
    while (i < text.size() && digits < 8 && hex_value(text[i]) >= 0) {
        v = (v << 4) | static_cast<uint64_t>(hex_value(text[i]));
        ++i;
        ++digits;
    }
    const auto* base = reinterpret_cast<const unsigned char*>(GetModuleHandleA(nullptr));
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    return digits == 8 && v == nt->FileHeader.TimeDateStamp;
}
#endif

#ifndef _WIN32
// ---- Linux: the ELF symbol table of the running exe ----------------------------------------------------------------------------------
// The load bias (what a link-time address is shifted by) and the load address of the main program, from the dynamic loader's list.
struct MainImage {
    uint64_t bias = 0;
    uint64_t fbase = 0;    // address of the first byte of the mapped image (dladdr's dli_fbase)
};
MainImage main_image() {
    static const MainImage m = [] {
        MainImage r;
        dl_iterate_phdr(
            [](dl_phdr_info* i, size_t, void* user) {
                auto* out = static_cast<MainImage*>(user);
                out->bias = i->dlpi_addr;
                uint64_t lo = ~0ull;
                for (int k = 0; k < i->dlpi_phnum; ++k)
                    if (i->dlpi_phdr[k].p_type == PT_LOAD && i->dlpi_phdr[k].p_vaddr < lo) lo = i->dlpi_phdr[k].p_vaddr;
                out->fbase = i->dlpi_addr + (lo == ~0ull ? 0 : lo);
                return 1;   // the first entry is the main program
            },
            &r);
        return r;
    }();
    return m;
}

// Function symbols of an ELF64 image in memory (.symtab, else .dynsym), keyed by their link-time address.
std::shared_ptr<Table> table_from_elf(const unsigned char* img, size_t size) {
    auto t = std::make_shared<Table>();
    if (size < sizeof(Elf64_Ehdr) || std::memcmp(img, ELFMAG, SELFMAG) != 0 || img[EI_CLASS] != ELFCLASS64) return t;
    const auto* eh = reinterpret_cast<const Elf64_Ehdr*>(img);
    if (eh->e_shoff == 0 || eh->e_shentsize != sizeof(Elf64_Shdr) || eh->e_shoff + uint64_t(eh->e_shnum) * sizeof(Elf64_Shdr) > size) return t;
    const auto* sh = reinterpret_cast<const Elf64_Shdr*>(img + eh->e_shoff);
    const Elf64_Shdr* symtab = nullptr;
    for (unsigned pass = 0; pass < 2 && !symtab; ++pass)
        for (unsigned i = 0; i < eh->e_shnum; ++i)
            if (sh[i].sh_type == (pass == 0 ? SHT_SYMTAB : SHT_DYNSYM)) { symtab = &sh[i]; break; }
    if (!symtab || symtab->sh_link >= eh->e_shnum || symtab->sh_offset + symtab->sh_size > size) return t;
    const Elf64_Shdr& strs = sh[symtab->sh_link];
    if (strs.sh_offset + strs.sh_size > size) return t;
    const char* str = reinterpret_cast<const char*>(img + strs.sh_offset);
    const auto* sym = reinterpret_cast<const Elf64_Sym*>(img + symtab->sh_offset);
    const size_t count = symtab->sh_size / sizeof(Elf64_Sym);
    t->entries.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        const Elf64_Sym& e = sym[i];
        if (ELF64_ST_TYPE(e.st_info) != STT_FUNC || e.st_shndx == SHN_UNDEF || e.st_value == 0 || e.st_name >= strs.sh_size) continue;
        t->entries.push_back({e.st_value, std::string(str + e.st_name, strnlen(str + e.st_name, strs.sh_size - e.st_name))});
    }
    std::sort(t->entries.begin(), t->entries.end(), [](const Entry& a, const Entry& b) { return a.rva < b.rva; });
    return t;
}

std::shared_ptr<Table> table_from_exe() {
    const int fd = open("/proc/self/exe", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return std::make_shared<Table>();
    struct stat st{};
    std::shared_ptr<Table> t;
    if (fstat(fd, &st) == 0 && st.st_size > 0) {
        void* m = mmap(nullptr, static_cast<size_t>(st.st_size), PROT_READ, MAP_PRIVATE, fd, 0);
        if (m != MAP_FAILED) {
            t = table_from_elf(static_cast<const unsigned char*>(m), static_cast<size_t>(st.st_size));
            munmap(m, static_cast<size_t>(st.st_size));
        }
    }
    close(fd);
    return t ? t : std::make_shared<Table>();
}
#endif

}  // namespace

size_t symbols_load_map(const char* map_path) {
#ifndef _WIN32
    if (!map_path) {   // the running exe's own ELF symbols
        std::shared_ptr<Table> t = table_from_exe();
        const size_t n = t->entries.size();
        install_table(std::move(t));
        std::lock_guard<std::mutex> lk(g_path_mu);
        g_loaded_path = n ? "/proc/self/exe" : "";
        return n;
    }
    std::string path = map_path;
#else
    std::string path = map_path ? std::string(map_path) : default_map_path();
#endif
    std::string text;
    bool found = read_file(path, text);
#ifdef _WIN32
    if (!found && !map_path) {
        // not next to the exe: the folder its PDB was written to (the build folder); only a map of this very build is used
        const std::string alt = map_path_from_debug_directory();
        if (!alt.empty() && alt != path && read_file(alt, text)) {
            if (map_matches_exe(text)) {
                found = true;
                path = alt;
            } else {
                text.clear();
            }
        }
    }
#endif
    if (!found) {
        install_table(std::make_shared<Table>());
        std::lock_guard<std::mutex> lk(g_path_mu);
        g_loaded_path.clear();
        return 0;
    }
    {
        std::lock_guard<std::mutex> lk(g_path_mu);
        g_loaded_path = path;
    }
    return symbols_load_map_text(text);
}

std::string symbols_map_path() {
    std::lock_guard<std::mutex> lk(g_path_mu);
    return g_loaded_path;
}

size_t symbols_load_map_text(const std::string& text) {
    std::shared_ptr<Table> t = build_table(parse_map_text(text));
    size_t n = t->entries.size();
    install_table(std::move(t));
    return n;
}

size_t symbols_count() { return current_table()->entries.size(); }

#ifndef _WIN32
SymbolInfo symbols_lookup(uint64_t host_addr) {
    SymbolInfo info;
    Dl_info di{};
    if (!dladdr(reinterpret_cast<void*>(static_cast<uintptr_t>(host_addr)), &di) || !di.dli_fbase) {
        info.module = "?";
        info.offset = host_addr;
        return info;
    }
    std::string full = di.dli_fname ? di.dli_fname : "";
    size_t slash = full.find_last_of('/');
    info.module = slash == std::string::npos ? full : full.substr(slash + 1);
    if (info.module.empty()) info.module = "?";
    const MainImage mi = main_image();
    const bool is_main = reinterpret_cast<uint64_t>(di.dli_fbase) == mi.fbase;
    if (is_main) {
        std::string exe;
        char buf[1024];
        const ssize_t n = readlink("/proc/self/exe", buf, sizeof buf - 1);
        if (n > 0) {
            exe.assign(buf, static_cast<size_t>(n));
            const size_t sl = exe.find_last_of('/');
            info.module = sl == std::string::npos ? exe : exe.substr(sl + 1);
        }
        info.offset = host_addr - mi.bias;   // the link-time address: what nm and addr2line take
        auto table = current_table();
        const auto& es = table->entries;
        auto it = std::upper_bound(es.begin(), es.end(), info.offset, [](uint64_t v, const Entry& e) { return v < e.rva; });
        if (it != es.begin()) {
            --it;
            const uint64_t dist = info.offset - it->rva;
            if (dist <= kMaxSymbolDistance) {
                info.symbol = demangle(it->name);
                info.sym_offset = dist;
                info.from_map = true;
            }
        }
        return info;
    }
    info.offset = host_addr - reinterpret_cast<uint64_t>(di.dli_fbase);   // another module: its dynamic symbols, when dladdr finds one
    if (di.dli_sname && di.dli_saddr) {
        info.symbol = demangle(di.dli_sname);
        info.sym_offset = host_addr - reinterpret_cast<uint64_t>(di.dli_saddr);
    }
    return info;
}
#else
SymbolInfo symbols_lookup(uint64_t host_addr) {
    SymbolInfo info;
    HMODULE mod = nullptr;
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCSTR>(static_cast<uintptr_t>(host_addr)), &mod) ||
        mod == nullptr) {
        info.module = "?";
        info.offset = host_addr;
        return info;
    }

    char path[1024];
    DWORD n = GetModuleFileNameA(mod, path, sizeof path);
    std::string full = n ? std::string(path, n) : std::string();
    size_t slash = full.find_last_of("\\/");
    info.module = slash == std::string::npos ? full : full.substr(slash + 1);
    if (info.module.empty()) info.module = "?";

    uint64_t base = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(mod));
    info.offset = host_addr - base;
    if (mod != GetModuleHandleA(nullptr)) return info;  // the map describes the main exe only

    auto table = current_table();
    const auto& es = table->entries;
    auto it = std::upper_bound(es.begin(), es.end(), info.offset,
                               [](uint64_t v, const Entry& e) { return v < e.rva; });
    if (it == es.begin()) return info;
    --it;
    uint64_t dist = info.offset - it->rva;
    if (dist > kMaxSymbolDistance) return info;
    info.symbol = it->name;
    info.sym_offset = dist;
    info.from_map = true;
    return info;
}
#endif

std::string symbols_describe(uint64_t host_addr) {
    SymbolInfo s = symbols_lookup(host_addr);
    if (s.module == "?") return "0x" + hex64(host_addr);
    std::string out = s.module + "+0x" + hex64(s.offset);
    if (!s.symbol.empty()) {
        std::string name = s.symbol.size() > kMaxDescribeName ? s.symbol.substr(0, kMaxDescribeName) : s.symbol;
        out += " (" + name + "+0x" + hex64(s.sym_offset) + ")";
    }
    return out;
}

}  // namespace nxrt
