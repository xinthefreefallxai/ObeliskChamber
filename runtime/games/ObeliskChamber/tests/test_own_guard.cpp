// SPDX-License-Identifier: GPL-3.0-or-later
// [gfx] own_uncalled_guard (ObeliskChamber_own_guard.h): a lookup of our own, made the way lifted code is, goes through a table with a broken entry. The guard
// answers for it and for nothing else.
#include <Windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <functional>
#include <string>
#include <thread>
#include <vector>

#include "ObeliskChamber_build.h"
#include "ObeliskChamber_own_guard.h"
#include "nxrt/config.h"
#include "nxrt/diag.h"
#include "nxrt/dispatch.h"
#include "nxrt/log.h"
#include "nxrt/memory.h"
#include "test_framework.h"
NXTEST_GROUP(gfx_own_guard)

using namespace nxrt::games::ObeliskChamber;

namespace {
constexpr uint64_t kAfterHash = 0x71000a0044, kAfterCompare = 0x71000a00f4, kAfterOther = 0x71000a0178, kCaller = 0x71000b0010, kCallersCaller = 0x71000b0020;
constexpr uint64_t kBroken = 0xc3a51b22d00f1ee8;       // no address: its upper bits are neither all 0 nor all 1
constexpr uint64_t kNothingThere = 0x1008;             // an address, with nothing at it: Windows gives out nothing below 64 KiB
constexpr uint64_t kBuckets = 47;
uint64_t addr(const void* p) { return reinterpret_cast<uint64_t>(p); }
uint64_t load(uint64_t a) { return *reinterpret_cast<const volatile uint64_t*>(a); }
void store(uint64_t a, uint64_t v) { *reinterpret_cast<volatile uint64_t*>(a) = v; }

struct Name { const char* text; uint64_t length; };
struct Node { uint64_t next = 0, hash = 0; const char* text = nullptr; uint64_t length = 0, value = 0; };
uint64_t hash_of(const char* p, uint64_t n) {
    uint64_t h = 0xcbf29ce484222325;
    for (uint64_t i = 0; i < n; ++i) h = (h ^ static_cast<uint8_t>(p[i])) * 0x100000001b3;
    return h;
}
struct Table {
    alignas(8) uint64_t head[5] = {0, 0, 0, 0, 0x3f800000};   // the last: how full it may get, 1.0f
    std::array<uint64_t, kBuckets> buckets{};
    std::array<Node, 8> nodes{};
    uint64_t used = 0;
    Table() {
        head[0] = addr(buckets.data()), head[1] = kBuckets;
        for (const char* n : {"Position", "Colour", "Width", "Rim", "Shade"}) add(n);
    }
    ~Table() { SecureZeroMemory(head, sizeof head), SecureZeroMemory(buckets.data(), sizeof buckets); }   // the next test may find it on the stack
    uint64_t& bucket(const char* n) { return buckets[hash_of(n, std::strlen(n)) % kBuckets]; }
    void add(const char* n) {                          // each name in an entry of its own, which the test checks
        Node& at = nodes[used++];
        at.hash = hash_of(n, std::strlen(n)), at.text = n, at.length = std::strlen(n), at.value = 100 + used;
        // an entry holds what comes BEFORE the first node of its list, as in the game's library
        firsts[used - 1] = addr(&at);
        bucket(n) = addr(&firsts[used - 1]);
        head[3] = used;
    }
    std::array<uint64_t, 8> firsts{};
    // As the game's library really has it: one chain through all names, and an entry holds what comes before its first name, the first of all the table's third word.
    void chain() { chain(head); }
    void chain(uint64_t* in) {                         // with its head somewhere else
        if (in != head) std::memcpy(in, head, sizeof head);
        buckets.fill(0);
        in[2] = addr(&nodes[0]);
        for (uint64_t i = 0; i < used; ++i) {
            nodes[i].next = i + 1 < used ? addr(&nodes[i + 1]) : 0;
            if (uint64_t& b = bucket(nodes[i].text); !b) b = i ? addr(&nodes[i - 1]) : addr(&in[2]);
        }
    }
};

// What the lookup calls, out of the compiler's sight.
__declspec(noinline) void hash_like(::Ctx* c) {
    const uint64_t text = c->x[0], length = c->x[1];
    c->x[0] = hash_of(reinterpret_cast<const char*>(text), length);
    c->x[1] = text, c->x[2] = length;
}
__declspec(noinline) void compare_like(::Ctx* c) { c->x[0] = std::memcmp(reinterpret_cast<const void*>(c->x[0]), reinterpret_cast<const void*>(c->x[1]), c->x[2]) != 0; }
void (*volatile g_hash)(::Ctx*) = hash_like;
void (*volatile g_compare)(::Ctx*) = compare_like;

enum class Way { Read, Write, BeforeTheHash, OtherFrame, ReadsWrongly };
volatile Way g_way = Way::Read;                        // set before the threads start

uint64_t kept_at(int r) { return r == 25 ? 16 : 32 + 8 * static_cast<uint64_t>(24 - r); }

// The body, for two functions: the lookup that is guarded, and one like it that is not.
__forceinline void body(::Ctx* c) {
    c->x[31] -= 80;
    store(c->x[31], c->x[29]);
    store(c->x[31] + 8, c->x[30]);
    for (int r = 19; r < 26; ++r) store(c->x[31] + kept_at(r), c->x[r]);
    c->x[29] = c->x[31];
    const uint64_t table = c->x[0], name = c->x[1];
    for (int r = 19; r < 26; ++r) c->x[r] = kBroken + r;   // it uses them, as code that is lifted in the plain way does. The calls see them, so they are written
    if (g_way == Way::BeforeTheHash) load(kBroken);
    const uint64_t count = load(table + 8), text = load(name), length = load(name + 8);
    c->x[0] = text, c->x[1] = length;
    c->x[30] = kAfterHash;
    g_hash(c);
    const uint64_t hash = c->x[0], which = hash % count;
    if (g_way == Way::OtherFrame) c->x[29] += 16;
    uint64_t node = load(load(table) + which * 8);
    if (node && g_way == Way::Write) store(kNothingThere, 1);
    if (node && g_way == Way::ReadsWrongly) node = kBroken;   // and memory does not have it
    if (node) node = load(node);
    for (; node; node = load(node)) {
        const uint64_t other = load(node + 8);
        if (other % count != which) { node = 0; break; }
        if (other != hash || load(node + 24) != length) continue;
        c->x[0] = text, c->x[1] = load(node + 16), c->x[2] = length;
        c->x[30] = kAfterCompare;
        g_compare(c);
        if (!static_cast<uint32_t>(c->x[0])) break;
    }
    c->x[0] = node;
    for (int r = 19; r < 26; ++r) c->x[r] = load(c->x[31] + kept_at(r));
    c->x[29] = load(c->x[31]);
    c->x[30] = load(c->x[31] + 8);
    c->x[31] += 80;
}
__declspec(noinline) void lookup(::Ctx* c) { body(c); }
volatile int g_other = 0;
__declspec(noinline) void unguarded(::Ctx* c) { g_other = g_other + 1, body(c); }
// A function of the game that has the table in an object of its own, and no frame that the guard knows.
struct Object { std::array<uint64_t, 21> before{}; Table table; };
std::function<void()> g_between;                       // after it has read the entry
__declspec(noinline) void between() { if (g_between) g_between(); }
__declspec(noinline) void by_object(::Ctx* c) {
    const uint64_t object = c->x[0], hash = c->x[1];
    uint64_t node = load(load(object + 0xa8) + hash % load(object + 0xb0) * 8);
    between();
    for (node = node ? load(node) : 0; node && load(node + 8) != hash; node = load(node)) {}
    c->x[0] = node, c->x[1] = load(object);
}
nxrt::GuestFn volatile g_by_object = by_object;
nxrt::GuestFn volatile g_lookup = lookup;
nxrt::GuestFn volatile g_unguarded = unguarded;

// A thread of the game with its stack and the frames of two callers.
struct Guest {
    ::Ctx c{};
    alignas(16) std::array<uint64_t, 128> stack{};
    Name name{};
    uint64_t top = 0;
    Guest() {
        top = addr(&stack[96]);
        stack[96] = addr(&stack[110]), stack[97] = kCallersCaller;
        nxrt::diag_set_thread_ctx(&c);
    }
    ~Guest() { nxrt::diag_set_thread_ctx(nullptr); }
    void ask(const Table& t, const char* n) {
        name = {n, std::strlen(n)};
        c.x[0] = addr(t.head), c.x[1] = addr(&name);
        for (int r = 19; r < 26; ++r) c.x[r] = 0x1900 + r;
        c.x[29] = top, c.x[30] = kCaller, c.x[31] = top;
    }
    bool returned() const {
        for (int r = 19; r < 26; ++r)
            if (c.x[r] != 0x1900u + r) return false;
        return c.x[29] == top && c.x[30] == kCaller && c.x[31] == top;
    }
};

// The call with values of the caller in the registers that a function has to keep, whole and floating point.
__declspec(noinline) bool keeps_the_callers(nxrt::GuestFn f, ::Ctx* c, volatile uint64_t* seed, volatile double* part) {
    const uint64_t a = seed[0], b = seed[1], d = seed[2], e = seed[3], g = seed[4], h = seed[5];
    const double p = part[0], q = part[1], r = part[2], s = part[3];
    f(c);
    return a == seed[0] && b == seed[1] && d == seed[2] && e == seed[3] && g == seed[4] && h == seed[5] && p == part[0] && q == part[1] && r == part[2] && s == part[3];
}
bool call(nxrt::GuestFn f, ::Ctx* c) {
    volatile uint64_t seed[6] = {11, 22, 33, 44, 55, 66};
    volatile double part[4] = {1.5, 2.5, 3.5, 4.5};
    return keeps_the_callers(f, c, seed, part);
}
// 0: it returned. Else the code of the fault that reached the caller.
ULONG_PTR g_kind = 0;                                  // of the last one: 0 a read, 1 a write
int kind_of(const EXCEPTION_POINTERS* ep) { return g_kind = ep->ExceptionRecord->ExceptionInformation[0], EXCEPTION_EXECUTE_HANDLER; }
DWORD fault_of(nxrt::GuestFn f, ::Ctx* c) {
    __try {
        f(c);
        return 0;
    } __except (kind_of(GetExceptionInformation())) {
        return GetExceptionCode();
    }
}

// `known`: the other two are functions of the game too.
struct Installed {
    static bool with(bool known) {
        nxrt::fn_clear();
        if (known) nxrt::fn_register(0x71000c0000, unguarded), nxrt::fn_register(0x71000d0000, by_object);
        return own_guard::install({lookup, 80, {kAfterHash, kAfterCompare, kAfterOther}});
    }
    bool ok;
    explicit Installed(bool known = true) : ok(with(known)) {}
    ~Installed() { own_guard::remove(); nxrt::fn_clear(); g_way = Way::Read; }
};
struct Lines {
    std::vector<std::string> all;
    Lines() { nxrt::log_set_sink([](nxrt::LogLevel, const char* line, void* user) { static_cast<Lines*>(user)->all.push_back(line); }, this); }
    ~Lines() { nxrt::log_set_sink(nullptr, nullptr); }
    std::vector<std::string> whole() const {               // those that tell all of it
        std::vector<std::string> of;
        for (const std::string& l : all)
            if (l.find("own.guard: a lookup of the game was to read") != std::string::npos) of.push_back(l);
        return of;
    }
};
}  // namespace

NXTEST(a_broken_entry_is_not_there) {
    Table t;
    const uint64_t good = t.bucket("Position");
    CHECK(t.bucket("Position") != t.bucket("Colour"));
    Guest g;
    const Installed on;
    CHECK(on.ok);
    g.ask(t, "Position");
    CHECK(call(g_lookup, &g.c));
    CHECK_EQ(g.c.x[0], addr(&t.nodes[0]));
    g.ask(t, "Nothing");
    CHECK(call(g_lookup, &g.c));
    CHECK_EQ(g.c.x[0], 0ull);
    const uint64_t before = own_guard::answered();

    t.bucket("Position") = kBroken;
    {
        const Lines lines;
        g.ask(t, "Position");
        CHECK(call(g_lookup, &g.c));                   // it comes back, with all that its caller had
        CHECK(g.returned());
        CHECK_EQ(g.c.x[0], 0ull);
        CHECK_EQ(own_guard::answered(), before + 1);
        REQUIRE(lines.whole().size() == 1);
        const std::string l = lines.whole()[0];
        char table[40], entry[40];
        std::snprintf(table, sizeof table, "table %llx (5 names)", static_cast<unsigned long long>(addr(t.head)));
        std::snprintf(entry, sizeof entry, "at %llx holds", static_cast<unsigned long long>(addr(&t.bucket("Position"))));
        for (const char* part : std::initializer_list<const char*>{table, entry, "c3a51b22d00f1ee8, which is no address", "The name: Position;", "called from 71000b0010 <- 71000b0020; at +0x", " of the lookup, with rax ", " r15 "})
            CHECK_MSG(l.find(part) != std::string::npos, (std::string(part) + " is not in: " + l).c_str());
    }
    g.ask(t, "Colour");                                // the others are still found
    CHECK(call(g_lookup, &g.c));
    CHECK_EQ(g.c.x[0], addr(&t.nodes[1]));
    {
        const Lines lines;
        for (int i = 0; i < 9; ++i) {
            g.ask(t, "Position");
            CHECK(call(g_lookup, &g.c) && g.returned() && !g.c.x[0]);
        }
        CHECK_EQ(own_guard::answered(), before + 10);
        CHECK(lines.whole().empty() && lines.all.size() <= 1);   // at most a short one, when the tenth in the life of the program is among them
    }
    t.bucket("Position") = good;
    g.ask(t, "Position");
    CHECK(call(g_lookup, &g.c));
    CHECK_EQ(g.c.x[0], addr(&t.nodes[0]));
}

// An address in the entry, but what it leads to is broken: further on in the same list, also after a comparison. The compiler reads the list through rbp here,
// and such a fault has a kind of its own.
NXTEST(a_broken_list_is_at_its_end) {
    Table t;
    Guest g;
    const Installed on;
    CHECK(on.ok);
    const uint64_t before = own_guard::answered();
    t.firsts[0] = kBroken;
    {
        const Lines lines;
        g.ask(t, "Position");
        CHECK(call(g_lookup, &g.c) && g.returned());
        CHECK_EQ(g.c.x[0], 0ull);
        REQUIRE(lines.whole().size() == 1);            // the entry is good, so what is broken stands only in a register
        CHECK_MSG(lines.whole()[0].find(" c3a51b22d00f1ee8") != std::string::npos, lines.whole()[0].c_str());
    }
    t.firsts[0] = addr(&t.nodes[0]);
    t.nodes[0].text = "Pasition";                      // the same length and hash: it is compared, is not the one, and its next is broken
    t.nodes[0].next = kBroken;
    g.ask(t, "Position");
    CHECK(call(g_lookup, &g.c) && g.returned());
    CHECK_EQ(g.c.x[0], 0ull);
    CHECK_EQ(own_guard::answered(), before + 2);
}

// The rest of the table says what the broken entry held.
NXTEST(a_broken_entry_is_put_back) {
    Table t;
    std::string second;                                // a name for the entry of the last one
    for (int i = 0; second.empty(); ++i)
        if (const std::string n = "More" + std::to_string(i); &t.bucket(n.c_str()) == &t.bucket("Shade")) second = n;
    t.add(second.c_str());
    t.chain();
    Guest g;
    const Installed on;
    CHECK(on.ok);
    const uint64_t before = own_guard::answered();
    const auto whole = t.buckets;
    uint64_t broken = 0;
    for (uint64_t i = 0; i < t.used; ++i)
        for (const uint64_t value : {kBroken + i, whole[&t.bucket(t.nodes[i].text) - t.buckets.data()] ^ 1ull << 45}) {
            t.bucket(t.nodes[i].text) = value;
            const Lines lines;
            g.ask(t, t.nodes[i].text);
            CHECK(call(g_lookup, &g.c) && g.returned());
            CHECK_EQ(g.c.x[0], addr(&t.nodes[i]));
            CHECK(t.buckets == whole);
            CHECK_EQ(own_guard::answered(), before + ++broken);
            char change[64];
            std::snprintf(change, sizeof change, "%016llx -> %016llx", static_cast<unsigned long long>(value), static_cast<unsigned long long>(t.bucket(t.nodes[i].text)));
            CHECK_EQ(std::count_if(lines.all.begin(), lines.all.end(), [&](const std::string& l) { return l.find("was put back") != std::string::npos && l.find(change) != std::string::npos; }), 1);
        }
    std::string nobody;                                // a name that the table does not have, whose entry has none
    for (int i = 0; nobody.empty(); ++i)
        if (const std::string n = "No" + std::to_string(i); !t.bucket(n.c_str())) nobody = n;
    t.bucket(nobody.c_str()) = kBroken;
    g.ask(t, nobody.c_str());
    CHECK(call(g_lookup, &g.c) && g.returned() && !g.c.x[0]);
    CHECK(t.buckets == whole);
    CHECK_EQ(own_guard::answered(), before + ++broken);
    t.bucket("Rim") = kNothingThere;                   // a small number, which a register can hold for another reason: nothing is written
    g.ask(t, "Rim");
    CHECK(call(g_lookup, &g.c) && g.returned() && !g.c.x[0]);
    CHECK_EQ(t.bucket("Rim"), kNothingThere);
}

// One that cannot be mended, however often it is read, does not keep another one from it.
NXTEST(a_hopeless_table_does_not_use_up_the_repair) {
    Table bad, good;
    good.chain();
    bad.bucket("Rim") = kBroken;                       // it has no chain
    Guest g;
    const Installed on;
    CHECK(on.ok);
    for (int i = 0; i < 1500; ++i) {
        g.ask(bad, "Rim");
        CHECK(call(g_lookup, &g.c) && g.returned() && !g.c.x[0]);
    }
    good.bucket("Rim") = kBroken + 8;                  // another value: with the same in two tables within reach there is no answer
    g.ask(good, "Rim");
    CHECK(call(g_lookup, &g.c) && g.returned());
    CHECK_EQ(g.c.x[0], addr(&good.nodes[3]));
}

// Other functions read on as well when the entry can be put back, and only then.
NXTEST(another_function_reads_on) {
    static_assert(offsetof(Object, table) == 0xa8);
    Object o;
    o.before[0] = 77;
    o.table.chain();
    const auto whole = o.table.buckets;
    Guest g;
    const Installed on;
    CHECK(on.ok);
    for (uint64_t i = 0; i < o.table.used; ++i) {
        o.table.bucket(o.table.nodes[i].text) = kBroken;
        const Lines lines;
        g.ask(o.table, "");
        g.c.x[0] = addr(&o), g.c.x[1] = o.table.nodes[i].hash;
        CHECK_EQ(fault_of(g_by_object, &g.c), DWORD(0));
        CHECK_EQ(g.c.x[0], addr(&o.table.nodes[i]));
        CHECK_EQ(g.c.x[1], 77ull);
        CHECK(o.table.buckets == whole);
        CHECK(std::count_if(lines.all.begin(), lines.all.end(), [](const std::string& l) { return l.find("was put back") != std::string::npos && l.find("by another function") != std::string::npos; }) == 1);
    }
    o.table.bucket("Rim") = kBroken;
    g.ask(o.table, "Rim");
    CHECK(call(g_unguarded, &g.c) && g.returned());
    CHECK_EQ(g.c.x[0], addr(&o.table.nodes[3]));

    o.table.bucket("Shade") = kBroken;                 // the same value in two entries: nobody knows which of them was read
    o.table.bucket("Rim") = kBroken;
    g.ask(o.table, "Shade");
    CHECK_EQ(fault_of(g_unguarded, &g.c), DWORD(EXCEPTION_ACCESS_VIOLATION));
    CHECK_EQ(o.table.bucket("Shade"), kBroken);
    CHECK_EQ(o.table.bucket("Rim"), kBroken);
    o.table.buckets = whole;

    o.table.head[3] = 4;                               // the table does not agree with itself: the fault goes to the crash report
    o.table.bucket("Rim") = kBroken;
    const auto was = o.table.buckets;
    g.c.x[0] = addr(&o), g.c.x[1] = o.table.nodes[3].hash;
    CHECK_EQ(fault_of(g_by_object, &g.c), DWORD(EXCEPTION_ACCESS_VIOLATION));
    CHECK(o.table.buckets == was);
}

// The function has the broken value, and another thread puts the entry back before it is used.
NXTEST(a_second_thread_goes_on_too) {
    Object o;
    o.table.chain();
    const auto whole = o.table.buckets;
    Guest g;
    const Installed on;
    CHECK(on.ok);
    const uint64_t before = own_guard::answered();
    const auto other = [&] {
        std::thread([&] {
            Guest h;
            h.ask(o.table, "Rim");
            CHECK(call(g_lookup, &h.c) && h.returned());
            CHECK_EQ(h.c.x[0], addr(&o.table.nodes[3]));
        }).join();
    };
    o.table.bucket("Rim") = kBroken;
    g_between = other;
    g.c.x[0] = addr(&o), g.c.x[1] = o.table.nodes[3].hash;
    CHECK_EQ(fault_of(g_by_object, &g.c), DWORD(0));
    CHECK_EQ(g.c.x[0], addr(&o.table.nodes[3]));
    CHECK_EQ(own_guard::answered(), before + 2);
    CHECK(o.table.buckets == whole);

    // The same value now stands further on in the chain. It was not read from the entry then, so there is no answer, and no going round.
    o.table.bucket("Rim") = kBroken + 1;
    g_between = [&] { other(), o.table.nodes[4].next = kBroken + 1; };
    g.c.x[0] = addr(&o), g.c.x[1] = o.table.nodes[3].hash;
    CHECK_EQ(fault_of(g_by_object, &g.c), DWORD(EXCEPTION_ACCESS_VIOLATION));
    g_between = nullptr;
}

// Memory is right, and the lookup has something else.
NXTEST(what_was_read_wrongly_is_read_again) {
    Table t;
    t.chain();
    const auto whole = t.buckets;
    Guest g;
    const Installed on;
    CHECK(on.ok);
    g_way = Way::ReadsWrongly;
    {
        const Lines lines;
        for (uint64_t i = 0; i < t.used; ++i) {
            g.ask(t, t.nodes[i].text);
            CHECK(call(g_lookup, &g.c) && g.returned());
            CHECK_EQ(g.c.x[0], addr(&t.nodes[i]));
        }
        CHECK(t.buckets == whole);
        CHECK_EQ(std::ranges::count_if(lines.all, [](const std::string& l) { return l.find("so it was read wrongly") != std::string::npos; }), 5);
        CHECK(lines.whole().empty());
    }
    g.ask(t, "Rim");
    CHECK_EQ(fault_of(g_unguarded, &g.c), DWORD(EXCEPTION_ACCESS_VIOLATION));      // in another function nobody knows what it had read
    t.nodes[4].next = kBroken;                                                    // the chain is broken: no search is begun again
    g.ask(t, "Rim");
    CHECK(call(g_lookup, &g.c) && g.returned() && !g.c.x[0]);
}

// Two tables within reach of one register.
NXTEST(two_tables_have_to_agree) {
    Table one, two;
    std::array<uint64_t, 128> object{};
    uint64_t *first = &object[21], *second = &object[30];
    Guest g;
    const Installed on;
    CHECK(on.ok);
    const auto ask = [&](uint64_t hash) {
        g.c.x[0] = addr(object.data()), g.c.x[1] = hash;
        return fault_of(g_by_object, &g.c);
    };
    one.chain(first), two.chain(second);
    one.bucket("Rim") = kBroken;
    CHECK_EQ(ask(one.nodes[3].hash), DWORD(0));                                    // only one of them has it
    CHECK_EQ(g.c.x[0], addr(&one.nodes[3]));

    one.bucket("Rim") = two.bucket("Rim") = kBroken;                               // both have it
    CHECK_EQ(ask(one.nodes[3].hash), DWORD(EXCEPTION_ACCESS_VIOLATION));
    CHECK(one.bucket("Rim") == kBroken && two.bucket("Rim") == kBroken);

    one.chain(first), std::memcpy(second, first, sizeof one.head);                 // the same entries, and what comes before the first name is in two places
    one.bucket("Position") = kBroken;
    CHECK_EQ(ask(one.nodes[0].hash), DWORD(EXCEPTION_ACCESS_VIOLATION));
    CHECK_EQ(one.bucket("Position"), kBroken);
    SecureZeroMemory(object.data(), sizeof object);
}

// A table whose head ends where memory ends, and one that cannot be written to.
NXTEST(at_the_edge_of_memory) {
    auto* const page = static_cast<uint8_t*>(VirtualAlloc(nullptr, 8192, MEM_RESERVE, PAGE_READWRITE));
    REQUIRE(page && VirtualAlloc(page, 4096, MEM_COMMIT, PAGE_READWRITE));
    Table t;
    Guest g;
    const Installed on;
    CHECK(on.ok);
    auto* const head = reinterpret_cast<uint64_t*>(page + 4096 - sizeof t.head);
    t.chain(head);
    t.bucket("Rim") = kBroken;
    g.ask(t, "Rim");
    g.c.x[0] = addr(head);
    CHECK(call(g_lookup, &g.c) && g.returned());
    CHECK_EQ(g.c.x[0], addr(&t.nodes[3]));

    Object o;
    o.table.chain();
    o.table.bucket("Rim") = kBroken;
    std::memcpy(page, o.table.buckets.data(), sizeof o.table.buckets);
    o.table.head[0] = addr(page);
    DWORD old = 0;
    REQUIRE(VirtualProtect(page, 4096, PAGE_READONLY, &old));
    g.c.x[0] = addr(&o), g.c.x[1] = o.table.nodes[3].hash;
    CHECK_EQ(fault_of(g_by_object, &g.c), DWORD(EXCEPTION_ACCESS_VIOLATION));
    CHECK(g_kind != 1);                                                            // the read of the function, not the write of the guard
    CHECK_EQ(g.c.x[0], addr(&o));
    g.ask(o.table, "Rim");
    CHECK(call(g_lookup, &g.c) && g.returned() && !g.c.x[0]);
    REQUIRE(VirtualProtect(page, 4096, PAGE_READWRITE, &old));                     // and once it can be written to, it is put back
    g.ask(o.table, "Rim");
    CHECK(call(g_lookup, &g.c) && g.returned());
    CHECK_EQ(g.c.x[0], addr(&o.table.nodes[3]));
    VirtualFree(page, 0, MEM_RELEASE);
}

NXTEST(it_ends_after_so_many) {
    Table t;
    t.chain();
    Guest g;
    const Lines lines;                                 // so that they are not all printed
    const Installed on;
    CHECK(on.ok);
    int found = 0;
    for (int i = 0; i < 1001; ++i) {
        t.bucket("Rim") = kBroken;
        g.ask(t, "Rim");
        CHECK(call(g_lookup, &g.c) && g.returned());
        found += g.c.x[0] == addr(&t.nodes[3]);
    }
    CHECK_EQ(found, 1000);
    CHECK_EQ(t.bucket("Rim"), kBroken);
}

// Our own code reads what may not be there, and has its own answer.
NXTEST(only_the_games_functions_are_helped) {
    Object o;
    o.table.chain();
    o.table.bucket("Rim") = kBroken;
    Guest g;
    const Installed on(false);
    CHECK(on.ok);
    g.c.x[0] = addr(&o), g.c.x[1] = o.table.nodes[3].hash;
    CHECK_EQ(fault_of(g_by_object, &g.c), DWORD(EXCEPTION_ACCESS_VIOLATION));
    CHECK_EQ(o.table.bucket("Rim"), kBroken);
}

// Nothing is written when the rest of the table is not whole.
NXTEST(a_table_that_is_not_whole_stays_as_it_is) {
    Guest g;
    const Installed on;
    CHECK(on.ok);
    for (int what = 0; what < 9; ++what) {
        Table t;
        t.chain();
        t.bucket("Colour") = kBroken;
        if (what == 0) t.head[3] = 4;                                              // fewer names than the chain has
        if (what == 1) t.head[3] = 6;                                              // more
        if (what == 2) t.bucket("Shade") = kBroken;                                // another entry is broken too
        if (what == 3) t.nodes[3].next = kBroken;                                  // the chain is broken
        if (what == 4) t.nodes[4].next = addr(&t.nodes[0]);                        // it goes round
        if (what == 5) t.nodes[1].hash += 1;                                       // the name itself has moved to another entry
        if (what == 6) t.bucket("Shade") = 0, t.nodes[4].hash = t.nodes[1].hash;   // its names are in two places of the chain
        if (what == 7) t.head[4] = 0;                                              // this is not how full a table may get
        if (what == 8) t.head[4] = 0x3d4ccccd;                                     // 0.05: it would have had to grow for so many names
        const auto was = t.buckets;
        g.ask(t, "Colour");
        CHECK(call(g_lookup, &g.c) && g.returned() && !g.c.x[0]);
        CHECK(t.buckets == was);
    }
    // An object that only looks a little like one: a table has two entries or more.
    uint64_t one = kBroken, end = 0;
    std::array<uint64_t, 100> object{};
    object[0] = addr(&one), object[1] = 1, object[2] = addr(&end), object[3] = 1;
    g.c.x[0] = addr(object.data()) - 0xa8, g.c.x[1] = 5;
    CHECK_EQ(fault_of(g_by_object, &g.c), DWORD(EXCEPTION_ACCESS_VIOLATION));
    CHECK_EQ(one, kBroken);
}

NXTEST(an_entry_is_put_back_under_many_threads) {
    Table t;
    t.chain();
    const auto whole = t.buckets;
    const Installed on;
    CHECK(on.ok);
    std::atomic<int> wrong{0}, turn{0};
    std::vector<std::thread> threads;
    for (int n = 0; n < 6; ++n)
        threads.emplace_back([&] {
            Guest g;
            for (int i = 0; i < 40; ++i) {
                if (turn.fetch_add(1) % 6 == 0) std::atomic_ref(t.bucket("Width")).store(kBroken);
                g.ask(t, "Width");
                // "not there" when another thread has put it back since this one read it
                if (!call(g_lookup, &g.c) || !g.returned() || (g.c.x[0] && g.c.x[0] != addr(&t.nodes[2]))) ++wrong;
            }
        });
    for (std::thread& th : threads) th.join();
    CHECK_EQ(wrong.load(), 0);
    Guest g;
    for (int i = 0; i < 2; ++i) {
        g.ask(t, "Width");
        CHECK(call(g_lookup, &g.c));
    }
    CHECK_EQ(g.c.x[0], addr(&t.nodes[2]));
    CHECK(t.buckets == whole);
}

// In the game: our hooks are put in before the game's functions are there, so the guard is asked for again until they are.
NXTEST(it_waits_for_the_games_code) {
    const Own* const before = g_build.own;
    nxrt::config_set("gfx", "own_renderer_uncalled", "true");
    own_guard::remove();
    nxrt::fn_clear();
    for (const auto& [id, at] : {std::pair{"DB93B0125F4850601D61C3EDDE012F8EB2ECFE77", 0x7100af2320ull}, {"BDE67CF40E0FE77113188F3AA9D01DD545C6B536", 0x7100af8300ull}}) {
        g_build.own = own_table(id, nxrt::mem::kMainBase);
        const Lines lines;
        CHECK(!own_guard::install_for_game() && !own_guard::install_for_game());
        CHECK(lines.all.empty());                      // the game's code is not there yet
        nxrt::fn_register(0x71000c0000, unguarded);
        CHECK(!own_guard::install_for_game() && !own_guard::install_for_game());
        CHECK_EQ(lines.all.size(), size_t(1));         // it is, and the lookup is not among it: said once
        nxrt::fn_register(at, lookup);
        CHECK(!own_guard::install_for_game());         // and not asked again
        CHECK_EQ(lines.all.size(), size_t(1));
        own_guard::remove();
        CHECK(own_guard::install_for_game() && own_guard::install_for_game());
        CHECK(lines.all.size() <= 2);                  // it is there, which is no warning
        own_guard::remove();
        nxrt::fn_clear();
    }
    g_build.own = nullptr;                             // a version that nobody knows
    nxrt::fn_register(0x7100af2320, lookup);
    CHECK(!own_guard::install_for_game());
    own_guard::remove();
    nxrt::fn_clear();
    g_build.own = before;
    nxrt::config_set("gfx", "own_renderer_uncalled", "false");
}

// The whole line comes once for each place, and for so many places only.
NXTEST(each_place_is_told_once) {
    Table t;
    t.buckets.fill(kBroken);
    Guest g;
    const Installed on;
    CHECK(on.ok);
    const uint64_t before = own_guard::answered();
    const Lines lines;
    std::vector<uint64_t> places;
    for (int i = 0; places.size() < 10; ++i) {
        const std::string name = "Name" + std::to_string(i);
        const uint64_t place = addr(&t.bucket(name.c_str()));
        if (std::find(places.begin(), places.end(), place) != places.end()) continue;
        places.push_back(place);
        for (int again = 0; again < 2; ++again) {
            g.ask(t, name.c_str());
            CHECK(call(g_lookup, &g.c) && g.returned() && !g.c.x[0]);
        }
        CHECK(lines.whole().size() == std::min(places.size(), size_t(8)));
    }
    CHECK_EQ(own_guard::answered(), before + 20);
}

NXTEST(on_every_thread) {
    Table t;
    t.bucket("Width") = kBroken;
    const Installed on;
    CHECK(on.ok);
    const uint64_t before = own_guard::answered();
    std::atomic<int> wrong{0};
    std::vector<std::thread> threads;
    for (int n = 0; n < 6; ++n)
        threads.emplace_back([&] {
            Guest g;
            for (int i = 0; i < 500; ++i) {
                g.ask(t, "Width");
                if (!call(g_lookup, &g.c) || !g.returned() || g.c.x[0]) ++wrong;
                g.ask(t, "Rim");
                if (!call(g_lookup, &g.c) || !g.returned() || g.c.x[0] != addr(&t.nodes[3])) ++wrong;
            }
        });
    for (std::thread& th : threads) th.join();
    CHECK_EQ(wrong.load(), 0);
    CHECK_EQ(own_guard::answered(), before + 3000);
}

// All of these have to reach the crash report.
NXTEST(nothing_else_is_answered) {
    Table t;
    t.bucket("Shade") = kBroken;
    Guest g;
    const Installed on;
    CHECK(on.ok);
    const uint64_t before = own_guard::answered();
    g.ask(t, "Shade");
    CHECK_EQ(fault_of(g_unguarded, &g.c), DWORD(EXCEPTION_ACCESS_VIOLATION));       // the same read in another function
    for (const Way way : {Way::Write, Way::BeforeTheHash, Way::OtherFrame}) {
        g_way = way;
        g.ask(t, "Shade");
        CHECK_EQ(fault_of(g_lookup, &g.c), DWORD(EXCEPTION_ACCESS_VIOLATION));
    }
    g_way = Way::Read;
    g.ask(t, "Shade");
    g.name.text = reinterpret_cast<const char*>(kBroken);                          // the hash faults, not the lookup
    CHECK_EQ(fault_of(g_lookup, &g.c), DWORD(EXCEPTION_ACCESS_VIOLATION));
    nxrt::diag_set_thread_ctx(nullptr);                                            // a thread that is none of the game's
    g.ask(t, "Shade");
    CHECK_EQ(fault_of(g_lookup, &g.c), DWORD(EXCEPTION_ACCESS_VIOLATION));
    nxrt::diag_set_thread_ctx(&g.c);
    CHECK_EQ(own_guard::answered(), before);
    own_guard::remove();
    g.ask(t, "Shade");
    CHECK_EQ(fault_of(g_lookup, &g.c), DWORD(EXCEPTION_ACCESS_VIOLATION));          // switched off
    CHECK_EQ(own_guard::answered(), before);
}
