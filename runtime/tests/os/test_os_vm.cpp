// SPDX-License-Identifier: GPL-3.0-or-later
// nxrt::os virtual memory: fixed reservations in the guest range, commit / protect / query / decommit / release, and shared sections.
#include <algorithm>
#include <cstring>

#include "nxrt/os/vm.h"
#include "test_framework.h"
NXTEST_GROUP(os_vm)

using namespace nxrt::os;

namespace {
constexpr uintptr_t kBase = 0x60'0000'0000ull;
}

NXTEST(page_sizes) {
    CHECK_EQ(page_size(), size_t(4096));
    CHECK(alloc_granularity() >= page_size());
}

NXTEST(reserve_commit_protect_query_release) {
    const size_t ps = page_size();
    void* base = vm_reserve(kBase, 16 * ps);
    REQUIRE(base == reinterpret_cast<void*>(kBase));

    VmInfo vi{};
    REQUIRE(vm_query(base, &vi));
    CHECK(vi.reserved);
    CHECK(!vi.committed);
    CHECK(vi.base == base);

    // a second reservation over the same range must fail, not replace
    CHECK(vm_reserve(kBase + 4 * ps, 4 * ps) == nullptr);

    char* p = static_cast<char*>(base);
    REQUIRE(vm_commit(p + 2 * ps, 2 * ps, Prot::RW));
    std::memset(p + 2 * ps, 0xAB, 2 * ps);
    REQUIRE(vm_query(p + 3 * ps, &vi));
    CHECK(vi.committed);
    CHECK(vi.prot == Prot::RW);
    // the region holding the address runs to the end of the commit (Windows' VirtualQuery starts it at the queried page, POSIX at the
    // commit's start)
    CHECK(static_cast<char*>(vi.base) >= p + 2 * ps && static_cast<char*>(vi.base) <= p + 3 * ps);
    CHECK(static_cast<char*>(vi.base) + vi.size == p + 4 * ps);

    Prot old = Prot::None;
    REQUIRE(vm_protect(p + 2 * ps, ps, Prot::R, &old));
    CHECK(old == Prot::RW);
    REQUIRE(vm_query(p + 2 * ps, &vi));
    CHECK(vi.prot == Prot::R);
    CHECK_EQ(vi.size, ps);
    CHECK_EQ(static_cast<unsigned char>(p[2 * ps]), 0xABu);
    // no access: not "committed" (accessible), but its commit state is
    REQUIRE(vm_protect(p + 3 * ps, ps, Prot::None));
    REQUIRE(vm_query(p + 3 * ps, &vi));
    CHECK(!vi.committed);
    CHECK(vi.state_committed);

    REQUIRE(vm_decommit(p + 2 * ps, 2 * ps));
    REQUIRE(vm_query(p + 2 * ps, &vi));
    CHECK(vi.reserved);
    CHECK(!vi.committed);
    REQUIRE(vm_commit(p + 2 * ps, ps, Prot::RW));
    CHECK_EQ(static_cast<unsigned char>(p[2 * ps]), 0u);   // decommit discarded the contents

    REQUIRE(vm_release(base, 16 * ps));
    REQUIRE(vm_query(base, &vi));
    CHECK(!vi.reserved);
}

NXTEST(section_two_views_share_bytes) {
    const size_t ps = page_size();
    // a view's offset must sit on the allocation granularity (64 KiB on Windows), so the second-half view needs halves of that size
    const size_t n = std::max<size_t>(8 * ps, 2 * alloc_granularity());
    const size_t h = n / 2;
    Section* s = section_create(n);
    REQUIRE(s != nullptr);
    char* a = static_cast<char*>(section_map(s, 0, n, kBase + 0x1000'0000ull, Prot::RW));
    char* b = static_cast<char*>(section_map(s, 0, n, kBase + 0x2000'0000ull, Prot::RW));
    REQUIRE(a == reinterpret_cast<char*>(kBase + 0x1000'0000ull));
    REQUIRE(b == reinterpret_cast<char*>(kBase + 0x2000'0000ull));
    REQUIRE(vm_commit(a, n, Prot::RW));   // Windows: a SEC_RESERVE section's pages are used once committed (memory.cpp's heap does this)
    std::strcpy(a + ps, "shared bytes");
    CHECK(std::strcmp(b + ps, "shared bytes") == 0);
    b[3 * ps] = 42;
    CHECK_EQ(a[3 * ps], char(42));
    // a view of the second half starts at its own offset
    char* c = static_cast<char*>(section_map(s, h, h, 0, Prot::R));
    REQUIRE(c != nullptr);
    CHECK_EQ(c[0], char(0));   // byte h of the section: untouched
    a[h + ps] = 7;
    CHECK_EQ(c[ps], char(7));  // and sees writes through the first view
    CHECK(section_map(s, 0, ps, kBase + 0x1000'0000ull, Prot::RW) == nullptr);   // the address is taken
    section_close(s);   // views stay valid
    CHECK(std::strcmp(a + ps, "shared bytes") == 0);
    CHECK(section_unmap(a, n));
    CHECK(section_unmap(b, n));
    CHECK(section_unmap(c, h));
}

// A section view mapped over the caller's own reservation, then handed back as a reservation; two views see the same bytes.
NXTEST(section_view_over_own_reservation_and_back) {
    const size_t ps = page_size();
    constexpr uintptr_t kOwn = kBase + 0x3000'0000ull;
    void* res = vm_reserve(kOwn, 16 * ps);
    REQUIRE(res == reinterpret_cast<void*>(kOwn));
    Section* s = section_create(16 * ps);
    REQUIRE(s != nullptr);
    // section_map refuses the range (taken by our reservation); section_map_over takes it
    CHECK(section_map(s, 0, 8 * ps, kOwn, Prot::RW) == nullptr);
    char* a = static_cast<char*>(section_map_over(s, 0, 16 * ps, res, Prot::RW));
    REQUIRE(a == res);
    char* b = static_cast<char*>(section_map(s, 0, 16 * ps, kBase + 0x3800'0000ull, Prot::RW));   // a second view
    REQUIRE(b != nullptr);
    REQUIRE(vm_commit(a, 16 * ps, Prot::RW));   // Windows: commit the SEC_RESERVE section's pages before use
    std::strcpy(a + ps, "through a");
    CHECK(std::strcmp(b + ps, "through a") == 0);
    b[5 * ps] = 7;
    CHECK_EQ(a[5 * ps], char(7));
    // the second view is a partial one of the section too
    VmInfo vi{};
    REQUIRE(vm_query(a, &vi));
    CHECK(vi.committed);
    CHECK(vi.prot == Prot::RW);

    // back to a reservation: nothing accessible, the address space is still ours (nobody else can take it)
    REQUIRE(section_unmap_to_reserved(a, 16 * ps));
    REQUIRE(vm_query(a, &vi));
    CHECK(vi.reserved);
    CHECK(!vi.committed);
    CHECK(vm_reserve(kOwn, ps) == nullptr);
    CHECK(std::strcmp(b + ps, "through a") == 0);   // the other view keeps the section's pages
    // and it can be committed as private memory (zero filled), then released
    REQUIRE(vm_commit(a, ps, Prot::RW));
    CHECK_EQ(a[ps - 1], char(0));
    REQUIRE(vm_decommit(a, ps));
#ifndef _WIN32
    // a view of the second half over part of the reservation: offsets and sizes are independent of the reservation's (POSIX only:
    // Windows without placeholders can map a view only over a whole reservation, see os/win/vm.cpp section_map_over)
    char* c = static_cast<char*>(section_map_over(s, 8 * ps, 4 * ps, a + 4 * ps, Prot::R));
    REQUIRE(c == a + 4 * ps);
    CHECK_EQ(c[0], char(0));   // section byte 8*ps: untouched
    b[8 * ps + 1] = 9;
    CHECK_EQ(c[1], char(9));
    REQUIRE(section_unmap_to_reserved(c, 4 * ps));
#endif
    CHECK(section_unmap(b, 16 * ps));
    section_close(s);
    CHECK(vm_release(res, 16 * ps));
}

NXTEST(prot_at_and_readable) {
    const size_t ps = page_size();
    constexpr uintptr_t kP = kBase + 0x4000'0000ull;
    char* p = static_cast<char*>(vm_reserve(kP, 8 * ps));
    REQUIRE(p != nullptr);
    REQUIRE(vm_commit(p + ps, ps, Prot::R));
    REQUIRE(vm_commit(p + 2 * ps, ps, Prot::RW));
    Prot pr = Prot::RWX;
    REQUIRE(vm_prot_at(p, &pr));
    CHECK(pr == Prot::None);
    REQUIRE(vm_prot_at(p + ps + 5, &pr));
    CHECK(pr == Prot::R);
    REQUIRE(vm_prot_at(p + 2 * ps, &pr));
    CHECK(pr == Prot::RW);
    REQUIRE(vm_prot_at(reinterpret_cast<void*>(kP + 0x1000'0000ull), &pr));   // not mapped
    CHECK(pr == Prot::None);
    CHECK(vm_readable(p + ps, ps));
    CHECK(vm_readable(p + 2 * ps, 100));
    CHECK(!vm_readable(p, 16));
    CHECK(vm_readable(p + ps, 2 * ps));
    CHECK(!vm_readable(p + ps, 3 * ps));
    CHECK(vm_release(p, 8 * ps));
}

NXTEST(guarded_copy_survives_bad_addresses) {
    const size_t ps = page_size();
    char* base = static_cast<char*>(vm_reserve(0, 4 * ps));
    REQUIRE(base != nullptr);
    REQUIRE(vm_commit(base, ps, Prot::RW));
    REQUIRE(vm_commit(base + ps, ps, Prot::R));
    std::strcpy(base, "guarded");
    char out[16] = {};
    CHECK(vm_read_guarded(base, out, 8));
    CHECK(std::strcmp(out, "guarded") == 0);
    CHECK(vm_write_guarded(base, "GUARDED", 8));
    CHECK(std::strcmp(base, "GUARDED") == 0);
    CHECK(!vm_read_guarded(base + 2 * ps, out, 8));        // reserved, no access
    CHECK(!vm_write_guarded(base + 2 * ps, "x", 1));
    CHECK(!vm_read_guarded(nullptr, out, 8));
    vm_release(base, 4 * ps);
}
