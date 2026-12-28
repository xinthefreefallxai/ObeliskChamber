// SPDX-License-Identifier: GPL-3.0-or-later
// [gfx] own_uncalled_guard (ObeliskChamber_own_guard.h): the fault handler that answers for the lookup.
#include "ObeliskChamber_own_guard.h"

#include <Windows.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <span>
#include <utility>
#include <vector>

#include "ObeliskChamber_build.h"
#include "nxrt/config.h"
#include "nxrt/diag.h"
#include "nxrt/dispatch.h"
#include "nxrt/log.h"
#include "nxrt/memory.h"

namespace nxrt::games::ObeliskChamber::own_guard {
namespace {
constexpr const char* kTag = "own.guard";
constexpr uint64_t kLookupFrame = 80;
constexpr std::array<uint64_t, 3> kLookupAfter{0x44, 0xf4, 0x178};   // where in the lookup it goes on after its calls, in every version of the game so far
constexpr std::array<uint8_t, 10> kFrame{29, 30, 25, 31, 24, 23, 22, 21, 20, 19};   // whose register lies in which word of its frame, from sp on. 31: nobody's

// The handler reads these without a lock. install writes them before g_on, and only while no handler is there.
Lookup g_lookup;
std::vector<uint64_t> g_game;                          // where the lifted functions begin, sorted
std::atomic<bool> g_on{false}, g_given_up{false};
void* g_handler = nullptr;
std::atomic<uint64_t> g_answered{0};
std::array<std::atomic<uint64_t>, 8> g_places{};       // that had a full line: the address of a table's entry, or where a caller goes on

// How Windows names an access violation (seen on Windows 11). With a value that is no address at all (upper bits neither all 0 nor all 1) the processor does not
// say what it was about: Windows then reports a read, also for a write, or the second of these when the value was in rbp, and no address. So this alone does not
// tell a write. But once its frame is made the lookup writes only to the guest's registers, which cannot fault (Lookup::after).
constexpr ULONG_PTR kRead = 0, kThroughStackRegister = 3;

// Reads without a fault of its own, so that no other handler has to look at one while this fault is being answered.
bool peek(uint64_t at, void* to, size_t bytes) {
    SIZE_T n = 0;
    return ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(at), to, bytes, &n) && n == bytes;
}
bool peek(uint64_t at, uint64_t& to) { return peek(at, &to, sizeof to); }
// As many of these words (less than a page) as there are: memory can end behind the first of them. Returns their number.
size_t peek_words(uint64_t at, std::span<uint64_t> to) {
    if (peek(at, to.data(), to.size_bytes())) return to.size();
    const size_t n = std::min<size_t>(to.size(), (4096 - at % 4096) / 8);
    return peek(at, to.data(), n * 8) ? n : 0;
}
// Writes `right` if `was` is still there. False too when nothing can be written there: then the fault that is being answered stays the one that is reported.
// In a function of its own: clang only guards the calls in a __try, not what stands in it.
__declspec(noinline) bool exchange(uint64_t at, uint64_t was, uint64_t right) {
    return static_cast<uint64_t>(InterlockedCompareExchange64(reinterpret_cast<volatile LONG64*>(at), static_cast<LONG64>(right), static_cast<LONG64>(was))) == was;
}
__declspec(noinline) bool put_back(uint64_t at, uint64_t was, uint64_t right) {
    __try {
        return exchange(at, was, right);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
unsigned long long u(uint64_t v) { return v; }

// The function that this place lies in, as the unwinder knows it. nullptr: none.
RUNTIME_FUNCTION* function_at(uint64_t place, uint64_t& base) {
    DWORD64 b = 0;
    RUNTIME_FUNCTION* f = RtlLookupFunctionEntry(place, &b, nullptr);
    base = b;
    return f;
}
// Where it begins. A piece of a function that the compiler has split leads to the function by its unwind data (the format is documented by Microsoft).
uint64_t begin_of(uint64_t base, const RUNTIME_FUNCTION* f) {
    for (int pieces = 0; pieces < 8; ++pieces) {
        const auto* info = reinterpret_cast<const uint8_t*>(base + f->UnwindData);
        if (!(info[0] >> 3 & UNW_FLAG_CHAININFO)) return base + f->BeginAddress;
        f = reinterpret_cast<const RUNTIME_FUNCTION*>(info + 4 + ((info[2] + 1u) & ~1u) * 2);
    }
    return 0;
}

// Which entry of which table, and what it holds now. The table's address is in one of the processor's registers, and which one is the compiler's choice: it is
// the one that points to a table which has the entry for this hash. An entry that holds an address again was read wrongly, or written once more in the meantime,
// or something behind it is broken. Further on in the list the register may be gone.
struct Entry { uint64_t table = 0, names = 0, number = 0, count = 0, at = 0, holds = 0; };
using Registers = std::array<uint64_t, 16>;
constexpr std::array<const char*, 16> kRegisters{"rax", "rbx", "rcx", "rdx", "rsi", "rdi", "rbp", "rsp", "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15"};
Registers registers(const CONTEXT& c) { return {c.Rax, c.Rbx, c.Rcx, c.Rdx, c.Rsi, c.Rdi, c.Rbp, c.Rsp, c.R8, c.R9, c.R10, c.R11, c.R12, c.R13, c.R14, c.R15}; }
uint64_t number_of(uint64_t hash, uint64_t count) { return count & (count - 1) ? hash % count : hash & (count - 1); }
Entry entry_of(const Registers& in, uint64_t hash) {
    for (const uint64_t table : in) {
        uint64_t head[4], held = 0;
        if (table < 0x10000 || table % 8 || !peek(table, head, sizeof head)) continue;
        const auto [entries, count, first, size] = head;
        if (!entries || entries % 8 || !count || count > 1 << 20 || !size || size > 1 << 20) continue;
        const uint64_t which = number_of(hash, count);
        if (peek(entries + which * 8, held)) return {table, size, which, count, entries + which * 8, held};
    }
    return {};
}
std::string about(const Entry& e) {
    if (!e.table) return "table not found in the registers";
    char text[400];
    uint64_t node = 0;
    std::snprintf(text, sizeof text, "table %llx (%llu names), entry %llu of %llu at %llx holds %016llx, which is %s", u(e.table), u(e.names), u(e.number), u(e.count), u(e.at), u(e.holds),
                  !e.holds ? "empty" : peek(e.holds, node) ? "an address (it was read wrongly, or something behind it is broken)" : "no address");
    return text;
}

// Room for one table's entries, for one thread at a time. Fixed memory, so that nothing here depends on the heap before it is known that this is about a broken
// entry.
constexpr uint64_t kMost = 4096;
constexpr uint32_t kMends = 1000;                      // no more than so many in one run
constexpr uint64_t kInObject = 0x200;                  // how far into an object a table is looked for
struct Mended { uint64_t table = 0, at = 0, was = 0, right = 0; };
struct Room {
    static inline std::atomic<bool> taken{false};
    static inline std::array<uint64_t, kMost> held, right;
    static inline uint32_t mends = 0, written = 0;
    static inline std::array<Mended, 16> last;         // the last entries that were put back
    bool ours = false;
    Room() {
        const uint64_t end = GetTickCount64() + 50;
        while (!(ours = !taken.exchange(true, std::memory_order_acquire)) && GetTickCount64() < end) Sleep(0);
    }
    ~Room() { if (ours) taken.store(false, std::memory_order_release); }
};

// What the entry has to hold, worked out from the rest of the table: all its names hang in one chain that begins in its third word, those of one entry next to each
// other, and an entry holds what comes before the first of them, or 0 when it has none. Only when the chain is whole and every other entry is as it says.
bool right_for(const Entry& e, uint64_t& is) {
    uint64_t node = 0, before = e.table + 16, entries = 0, last = ~uint64_t{0}, names = 0;
    if (!peek(e.table, entries) || !peek(before, node)) return false;
    const std::span held(Room::held.data(), e.count), right(Room::right.data(), e.count);
    std::ranges::fill(right, 0);
    if (!peek(entries, held.data(), held.size() * 8)) return false;
    for (; node; ++names) {
        uint64_t next_hash[2];
        if (names == e.names || node % 8 || !peek(node, next_hash, sizeof next_hash)) return false;
        const uint64_t number = number_of(next_hash[1], e.count);
        if (number != last && std::exchange(right[number], before)) return false;
        last = number, before = node, node = next_hash[0];
    }
    held[e.number] = is = right[e.number];
    return names == e.names && std::ranges::equal(held, right);
}

// Whether these words are the head of such a table: its entries, at least two, how many, the first name, how many names, and how full it may get, a float.
constexpr size_t kHead = 5;
bool is_head(const uint64_t* w) {
    float full = 0;
    std::memcpy(&full, w + 4, sizeof full);
    return w[0] && w[0] % 8 == 0 && w[1] >= 2 && w[1] <= kMost && w[3] && w[3] <= kMost && full > 0 && full < 1e6f && static_cast<double>(w[3]) <= static_cast<double>(w[1]) * full + 1;
}

// This entry of this table, when the table is whole and the entry holds what belongs there.
bool is_right(uint64_t table, uint64_t at, Entry& e, uint64_t& right) {
    uint64_t head[kHead], now = 0;
    if (!peek(table, head, sizeof head) || !is_head(head) || at < head[0] || (at - head[0]) / 8 >= head[1]) return false;
    e = {table, head[3], (at - head[0]) / 8, head[1], at, 0};
    return right_for(e, right) && peek(at, now) && now == right;
}

// The entry that this broken value was read from: one register leads to its table, or to an object that the table lies in, which is how all functions of the game
// that look into these tables reach them. When the value is in more than one, nobody knows which of them was read, and when the entry seems to belong to two
// tables, nobody knows which one says what belongs there. `seen`: it is in some entry, whether that can be put back or not.
bool entry_with(const Registers& in, uint64_t value, Entry& e, uint64_t& right, uint64_t& seen) {
    for (const uint64_t object : in) {
        std::array<uint64_t, kInObject / 8 + kHead> words;
        if (object < 0x10000 || object % 8) continue;
        const size_t n = peek_words(object, words);
        for (size_t i = 0; i < kInObject / 8 && i + kHead <= n; ++i) {
            if (!is_head(&words[i])) continue;
            const uint64_t entries = words[i], count = words[i + 1], names = words[i + 3];
            const std::span held(Room::held.data(), count);
            if (!peek(entries, held.data(), held.size() * 8)) continue;
            const uint64_t number = static_cast<uint64_t>(std::ranges::find(held, value) - held.begin());
            if (number == count) continue;
            const uint64_t at = entries + number * 8, before = std::exchange(seen, at);
            if ((before && before != at) || std::ranges::count(held, value) > 1) return false;
            const Entry one{object + i * 8, names, number, count, at, value};
            uint64_t is = 0;
            if (!right_for(one, is)) continue;
            if (e.table && is != right) return false;
            e = one, right = is;
        }
    }
    return e.table != 0;
}

// The broken value is in no entry any more: another thread has put it back since this one read it. The table has to be whole now, so the value cannot come from
// further on in its chain, and there has to be one answer only.
bool put_back_before(const Registers& in, uint64_t value, Entry& e, uint64_t& right) {
    e = {};
    for (const Mended& m : Room::last) {
        if (!m.at || m.was != value || std::ranges::none_of(in, [&](uint64_t object) { return m.table - object < kInObject; })) continue;
        Entry one;
        uint64_t is = 0;
        if (!is_right(m.table, m.at, one, is) || is != m.right) continue;
        if (e.table && e.at != one.at) return false;
        e = one, right = is;
    }
    return e.table != 0;
}

void correct(CONTEXT& at, uint64_t value, uint64_t right) {
    static const std::array<uint64_t, 8> nobody{};     // an entry without names is 0. Who has read something else there goes on to the first name behind it: none
    for (DWORD64* r : {&at.Rax, &at.Rbx, &at.Rcx, &at.Rdx, &at.Rsi, &at.Rdi, &at.Rbp, &at.R8, &at.R9, &at.R10, &at.R11, &at.R12, &at.R13, &at.R14, &at.R15})
        if (*r == value) *r = right ? right : reinterpret_cast<uint64_t>(nobody.data());
}

// Puts a broken entry back, and gives the registers that hold the broken value the right one: the function can go on from where it was, as if nothing had been.
enum class Way { None, PutBack, PutBackBefore };
Way mend(const EXCEPTION_RECORD& fault, CONTEXT& at, Entry& e, uint64_t& right) {
    const Room room;
    if (!room.ours || Room::mends >= kMends) return Way::None;
    const Registers in = registers(at);
    const bool known = fault.ExceptionInformation[0] == kRead && fault.ExceptionInformation[1] != ~ULONG_PTR{0};
    for (const uint64_t value : in) {
        uint64_t behind = 0, seen = 0;
        // small numbers stand in registers for many reasons, and [memory] unmapped_access answers for them
        if (!(value >> 32) || peek(value, behind) || (known && fault.ExceptionInformation[1] - value >= 4096)) continue;
        const bool found = entry_with(in, value, e = {}, right, seen);
        if (found ? (right && !peek(right, behind)) || !put_back(e.at, value, right) : seen || !put_back_before(in, value, e, right)) continue;
        if (found) Room::last[Room::written++ % Room::last.size()] = {e.table, e.at, value, right};
        ++Room::mends;
        e.holds = value;
        correct(at, value, right);
        return found ? Way::PutBack : Way::PutBackBefore;
    }
    return Way::None;
}

// In the lookup, when the table is whole: what it reads through is nowhere in there, so it was read wrongly. It goes on from the entry, as it stands now, which
// is the beginning of its search. Which register that is only the instruction says: the hash is a number of the same looks.
bool read_again(CONTEXT& at, const Entry& of, uint64_t& value, uint64_t& right) {
    const uint64_t regs[16] = {at.Rax, at.Rcx, at.Rdx, at.Rbx, at.Rsp, at.Rbp, at.Rsi, at.Rdi, at.R8, at.R9, at.R10, at.R11, at.R12, at.R13, at.R14, at.R15};
    int base = -1;
    uint64_t address = 0, behind = 0;
    const Room room;
    if (!room.ours || Room::mends >= kMends || !of.table || !mem::instruction_reads_through(reinterpret_cast<const uint8_t*>(at.Rip), regs, &base, &address)) return false;
    value = regs[base];
    Entry e;
    if (address - value > 8 || !(value >> 32) || peek(value, behind) || !is_right(of.table, of.at, e, right)) return false;
    ++Room::mends;
    correct(at, value, right);
    return true;
}

// Each place gets its full line once, as long as there is room for it.
bool is_new(uint64_t place) {
    for (auto& known : g_places) {
        uint64_t was = known.load(std::memory_order_relaxed);
        if (!was && known.compare_exchange_strong(was, place, std::memory_order_relaxed)) return true;
        if (was == place) return false;
    }
    return false;
}

// The name asked for: the hash leaves its address and length in x1 and x2.
std::string about_name(const ::Ctx& c) {
    char name[65] = {};
    const uint64_t length = c.x[2];
    if (!length || length >= sizeof name || !peek(c.x[1], name, length)) return "?";
    for (uint64_t i = 0; i < length; ++i)
        if (name[i] < ' ' || name[i] > '~') return "?";
    return name;
}

std::string calls(uint64_t frame, uint64_t back) {
    char one[24];
    std::string text;
    for (int i = 0; i < 10 && back; ++i) {
        std::snprintf(one, sizeof one, "%s%llx", i ? " <- " : "", u(back));
        text += one;
        uint64_t up[2];
        if (!frame || frame % 8 || !peek(frame, up, sizeof up) || up[0] <= frame) break;
        frame = up[0], back = up[1];
    }
    return text;
}

void counted() {
    const uint64_t n = g_answered.fetch_add(1, std::memory_order_relaxed) + 1;
    uint64_t round = 10;
    while (round < n) round *= 10;
    if (round == n) NXLOG_W(kTag, "%llu reads through a broken entry so far, and the game went on", u(n));
}

void tell(const EXCEPTION_RECORD& fault, const Registers& in, uint64_t rip, const ::Ctx& c, bool hashed, const Entry& e, uint64_t frame, uint64_t back) {
    if (!is_new(e.table ? e.at : back)) return;
    char what[24] = "what is no address", one[40];
    if (fault.ExceptionInformation[0] == kRead && fault.ExceptionInformation[1] != ~ULONG_PTR{0}) std::snprintf(what, sizeof what, "%llx", u(fault.ExceptionInformation[1]));
    std::string held;                                      // the broken value itself is in one of them
    for (size_t i = 0; i < in.size(); ++i) {
        std::snprintf(one, sizeof one, " %s %llx", kRegisters[i], u(in[i]));
        held += one;
    }
    NXLOG_E(kTag, "a lookup of the game was to read at %s: it answers \"not there\", and the game goes on. The name: %s; hash %016llx; %s; called from %s; at +0x%llx of the lookup, with%s. "
            "Please report this line. [gfx] own_uncalled_guard = false lets the game crash here", what, hashed ? about_name(c).c_str() : "? (among names of the same entry)",
            u(hashed ? c.x[0] : 0), hashed ? about(e).c_str() : "in the list behind an entry", calls(frame, back).c_str(),
            u(rip - reinterpret_cast<uint64_t>(g_lookup.host)), held.c_str());
}

LONG CALLBACK on_fault(EXCEPTION_POINTERS* ep) {
    if (!g_on.load(std::memory_order_acquire) || !ep || !ep->ExceptionRecord || !ep->ContextRecord) return EXCEPTION_CONTINUE_SEARCH;
    const EXCEPTION_RECORD& fault = *ep->ExceptionRecord;
    CONTEXT& at = *ep->ContextRecord;
    if (fault.ExceptionCode != EXCEPTION_ACCESS_VIOLATION || fault.ExceptionFlags & EXCEPTION_NONCONTINUABLE || fault.NumberParameters < 2 ||
        (fault.ExceptionInformation[0] != kRead && fault.ExceptionInformation[0] != kThroughStackRegister))
        return EXCEPTION_CONTINUE_SEARCH;
    ::Ctx* const c = diag_thread_ctx();
    if (!c) return EXCEPTION_CONTINUE_SEARCH;
    const Registers in = registers(at);
    const uint64_t rip = at.Rip;
    uint64_t base = 0;
    RUNTIME_FUNCTION* const f = function_at(rip, base);
    const uint64_t begin = f ? begin_of(base, f) : 0;
    const bool guarded = begin && begin == reinterpret_cast<uint64_t>(g_lookup.host);
    if (!guarded && !std::ranges::binary_search(g_game, begin)) return EXCEPTION_CONTINUE_SEARCH;   // our own code can read what is not there, and has its own answer
    // The lookup in its frame, with the hash behind it?
    const uint64_t sp = c->x[31];
    std::array<uint64_t, kFrame.size()> kept;
    const bool framed = guarded && c->x[29] == sp && sp % 16 == 0 && std::ranges::find(g_lookup.after, c->x[30]) != g_lookup.after.end() && peek(sp, kept.data(), sizeof kept);
    // Another function may have called something already: then x30 is a place of its own.
    const auto from = [&] { return framed ? "called from " + calls(kept[0], kept[1]) : "x30 and the frames above: " + calls(c->x[29], c->x[30]); };
    Entry e;
    uint64_t right = 0, value = 0;
    if (const Way way = mend(fault, at, e, right); way != Way::None) {
        if (way == Way::PutBack)
            NXLOG_E(kTag, "the entry at %llx was put back: %016llx -> %016llx, as the rest of its table says. It was read %s, at %llx; %s. Please report this line", u(e.at),
                    u(e.holds), u(right), guarded ? "by the lookup" : "by another function", u(rip - reinterpret_cast<uint64_t>(GetModuleHandleW(nullptr))), from().c_str());
        else
            NXLOG_W(kTag, "the entry at %llx had been put back already when a second thread used %016llx from it: it goes on with %016llx", u(e.at), u(e.holds), u(right));
        counted();
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (!framed) return EXCEPTION_CONTINUE_SEARCH;
    const bool hashed = c->x[30] == g_lookup.after[0];     // later, x0 to x2 belong to the comparison of two names
    if (hashed) e = entry_of(in, c->x[0]);
    if (hashed && read_again(at, e, value, right)) {
        NXLOG_E(kTag, "a lookup of the game had read %016llx, which is nowhere in the table %llx: the table is whole, so it was read wrongly. It begins again with %016llx from the "
                "entry at %llx; %s. Please report this line", u(value), u(e.table), u(right), u(e.at), from().c_str());
        counted();
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    CONTEXT back = at;
    void* data = nullptr;
    DWORD64 establisher = 0;
    RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, at.Rip, f, &back, &data, &establisher, nullptr);
    if (!back.Rip || back.Rsp <= at.Rsp) return EXCEPTION_CONTINUE_SEARCH;

    counted();
    tell(fault, in, rip, *c, hashed, hashed ? e : Entry(), kept[0], kept[1]);

    // As the lookup returns: nothing found, its frame gone, and its caller has the registers back that it saved there. How it is lifted decides whether it has
    // changed them at all. Those of the processor come from the unwinder.
    c->x[0] = 0;
    for (size_t i = 0; i < kFrame.size(); ++i)
        if (kFrame[i] != 31) c->x[kFrame[i]] = kept[i];
    c->x[31] = sp + g_lookup.frame;
    at = back;
    return EXCEPTION_CONTINUE_EXECUTION;
}
}  // namespace

bool install(const Lookup& lookup) {
    remove();
    if (!lookup.host || !lookup.frame) return false;
    g_lookup = lookup;
    g_game = host_function_starts();
    for (auto& place : g_places) place = 0;
    Room::mends = Room::written = 0;
    Room::last = {};
    g_handler = AddVectoredExceptionHandler(0, on_fault);  // after those that give memory back or watch it
    g_on.store(g_handler != nullptr, std::memory_order_release);
    return g_handler != nullptr;
}

bool install_for_game() {
    static const bool wanted = config_get_bool("gfx", "own_renderer_uncalled", false) && config_get_bool("gfx", "own_uncalled_guard", true);
    if (!wanted || g_on.load(std::memory_order_acquire)) return wanted;
    if (g_given_up.load(std::memory_order_acquire) || !fn_count()) return false;
    static std::mutex mutex;
    std::lock_guard<std::mutex> lk(mutex);
    if (g_on.load(std::memory_order_acquire)) return true;
    const uint64_t at = g_build.own ? mem::kMainBase + own_addresses().kNameLookup : 0;
    if (at && install({fn_lookup(at), kLookupFrame, {at + kLookupAfter[0], at + kLookupAfter[1], at + kLookupAfter[2]}})) {
        NXLOG_I(kTag, "a lookup of a material's parameter that goes through a broken entry is answered");
        return true;
    }
    if (!g_given_up.exchange(true)) NXLOG_W(kTag, "no guard at the lookup of the materials' parameters: it was not found in this version of the game, and a broken entry ends the game");
    return false;
}

void remove() {
    g_on.store(false, std::memory_order_release);
    if (g_handler) RemoveVectoredExceptionHandler(g_handler);
    g_handler = nullptr;
    g_given_up = false;
}

uint64_t answered() { return g_answered.load(std::memory_order_relaxed); }

}  // namespace nxrt::games::ObeliskChamber::own_guard
