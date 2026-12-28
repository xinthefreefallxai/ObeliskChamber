// SPDX-License-Identifier: GPL-3.0-or-later
// A copy of the guest's memory in a file (nxrt/guest_snapshot.h). Layout: a 64 KiB header, the memory (sparse, each piece at a 64 KiB
// boundary, the heap once however many views it has), then the table of pieces.
#include "nxrt/guest_snapshot.h"

#include "nxrt/memory.h"

#ifdef _WIN32
#include <windows.h>
#include <winioctl.h>

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <vector>
#endif

namespace nxrt::snapshot {
#ifdef _WIN32
namespace {
constexpr char kMagic[8] = {'N', 'X', 'S', 'N', 'A', 'P', '0', '1'};
constexpr uint64_t kUnit = mem::kAllocGranularity;
constexpr uint64_t kFirst = mem::kAliasBase, kEnd = mem::kKernelBase + mem::kKernelSize;

struct Header {
    char magic[8];
    uint64_t pieces, table;
    Registers regs;
};
struct Piece {
    uint64_t address, size, offset;       // offset: in the file
};

struct Handle {
    HANDLE h = INVALID_HANDLE_VALUE;
    ~Handle() { if (h && h != INVALID_HANDLE_VALUE) CloseHandle(h); }
};

bool fail(std::string* err, const char* what) {
    if (err) *err = std::string(what) + ": error " + std::to_string(GetLastError());
    return false;
}

bool put(HANDLE f, uint64_t offset, const void* data, uint64_t bytes) {
    const auto* p = static_cast<const uint8_t*>(data);
    while (bytes) {
        OVERLAPPED o = {};
        o.Offset = static_cast<DWORD>(offset);
        o.OffsetHigh = static_cast<DWORD>(offset >> 32);
        DWORD done = 0;
        if (!WriteFile(f, p, static_cast<DWORD>(std::min<uint64_t>(bytes, 1u << 20)), &done, &o) || !done) return false;
        p += done;
        offset += done;
        bytes -= done;
    }
    return true;
}

bool empty(const uint8_t* p) {
    const auto* w = reinterpret_cast<const uint64_t*>(p);
    for (uint64_t i = 0; i < kUnit / 8; i += 8)
        if (w[i] | w[i + 1] | w[i + 2] | w[i + 3] | w[i + 4] | w[i + 5] | w[i + 6] | w[i + 7]) return false;
    return true;
}
}  // namespace

bool write(const std::string& file, const Registers& regs, std::string* err) {
    Handle f;
    f.h = CreateFileW(std::filesystem::path(file).c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f.h == INVALID_HANDLE_VALUE) return fail(err, "create the file");
    DWORD got = 0;
    if (!DeviceIoControl(f.h, FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, &got, nullptr)) return fail(err, "make the file sparse");

    const uint64_t heap = kUnit;                              // the heap's place in the file
    uint64_t next = heap + mem::kHeapMax;
    std::vector<Piece> pieces;
    std::vector<uint8_t> unit(kUnit);
    for (uint64_t at = kFirst; at < kEnd;) {
        MEMORY_BASIC_INFORMATION m = {};
        if (VirtualQuery(reinterpret_cast<void*>(at), &m, sizeof m) != sizeof m || !m.RegionSize) break;
        const uint64_t end = std::min<uint64_t>(reinterpret_cast<uint64_t>(m.BaseAddress) + m.RegionSize, kEnd);
        const bool readable = m.State == MEM_COMMIT && (m.Protect & 0xff) != PAGE_NOACCESS && (m.Protect & 0xff) != PAGE_EXECUTE && !(m.Protect & PAGE_GUARD);
        if (readable) {
            const uint64_t base = at & ~(kUnit - 1), size = (end - base + kUnit - 1) & ~(kUnit - 1);
            uint64_t section = 0, offset;
            const bool in_heap = at >= mem::kHeapBase && at < mem::kHeapBase + mem::kHeapMax;
            const bool alias = !in_heap && mem::heap_offset_of(at, &section);
            if (in_heap) offset = heap + (base - mem::kHeapBase);
            else if (alias) offset = heap + section - (at - base);
            else if (!pieces.empty() && pieces.back().address + pieces.back().size > base) offset = pieces.back().offset + (base - pieces.back().address);
            else offset = next;
            // Neighbours that continue each other become one piece. Pages inside a piece that are not there read as zero.
            if (!pieces.empty() && pieces.back().address + pieces.back().size >= base && pieces.back().offset + (base - pieces.back().address) == offset)
                pieces.back().size = std::max(pieces.back().size, base + size - pieces.back().address);
            else
                pieces.push_back({base, size, offset});
            if (!in_heap && !alias) next = std::max(next, offset + size);
            for (uint64_t u = base; u < end; u += kUnit) {
                // A view of heap pages that the heap itself has closed is the only way to their contents.
                if (alias && mem::is_mapped(mem::kHeapBase + (offset - heap) + (u - base), kUnit)) continue;
                const uint64_t from = std::max(u, at), to = std::min(u + kUnit, end);
                std::memset(unit.data(), 0, kUnit);
                std::memcpy(unit.data(), reinterpret_cast<const void*>(from), to - from);
                if (!empty(unit.data()) && !put(f.h, offset + (from - base), unit.data(), to - from)) return fail(err, "write the memory");
            }
        }
        at = end;
    }
    Header h = {};
    std::memcpy(h.magic, kMagic, sizeof kMagic);
    h.pieces = pieces.size();
    h.table = next;
    h.regs = regs;
    LARGE_INTEGER size;
    size.QuadPart = static_cast<LONGLONG>(next + ((pieces.size() * sizeof(Piece) + kUnit) & ~(kUnit - 1)));
    if (!SetFilePointerEx(f.h, size, nullptr, FILE_BEGIN) || !SetEndOfFile(f.h) || !put(f.h, next, pieces.data(), pieces.size() * sizeof(Piece)) ||
        !put(f.h, 0, &h, sizeof h))
        return fail(err, "write the table");
    return true;
}

bool map(const std::string& file, Registers* regs, std::string* err) {
    Handle f, section;
    f.h = CreateFileW(std::filesystem::path(file).c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f.h == INVALID_HANDLE_VALUE) return fail(err, "open the file");
    Header h = {};
    DWORD got = 0;
    if (!ReadFile(f.h, &h, sizeof h, &got, nullptr) || got != sizeof h || std::memcmp(h.magic, kMagic, sizeof kMagic) || h.pieces > 1u << 20) {
        if (err) *err = "not a snapshot of this version";
        return false;
    }
    std::vector<Piece> pieces(h.pieces);
    const auto bytes = static_cast<DWORD>(pieces.size() * sizeof(Piece));
    LARGE_INTEGER at;
    at.QuadPart = static_cast<LONGLONG>(h.table);
    if (!SetFilePointerEx(f.h, at, nullptr, FILE_BEGIN) || !ReadFile(f.h, pieces.data(), bytes, &got, nullptr) || got != bytes) return fail(err, "read the table");
    section.h = CreateFileMappingW(f.h, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (!section.h) return fail(err, "map the file");
    LARGE_INTEGER length;
    if (!GetFileSizeEx(f.h, &length)) return fail(err, "size of the file");
    for (const Piece& p : pieces) {
        const auto total = static_cast<uint64_t>(length.QuadPart);
        if (!p.size || (p.address | p.offset | p.size) % kUnit || p.address < kFirst || p.address >= kEnd || p.size > kEnd - p.address || p.offset > total ||
            p.size > total - p.offset) {
            if (err) *err = "damaged table";
            return false;
        }
        if (!MapViewOfFileEx(section.h, FILE_MAP_READ, static_cast<DWORD>(p.offset >> 32), static_cast<DWORD>(p.offset), p.size, reinterpret_cast<void*>(p.address)))
            return fail(err, "place a piece at its address");
    }
    *regs = h.regs;
    return true;
}
#else
bool write(const std::string&, const Registers&, std::string* err) { if (err) *err = "only on Windows"; return false; }
bool map(const std::string&, Registers*, std::string* err) { if (err) *err = "only on Windows"; return false; }
#endif
}  // namespace nxrt::snapshot
