// SPDX-License-Identifier: GPL-3.0-or-later
// nxrt::os virtual memory: fixed reservations in the guest range, commit / protect / query / decommit / release, and shared sections.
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
    CHECK(vi.base == p + 2 * ps);
    CHECK_EQ(vi.size, 2 * ps);

    Prot old = Prot::None;
    REQUIRE(vm_protect(p + 2 * ps, ps, Prot::R, &old));
    CHECK(old == Prot::RW);
    REQUIRE(vm_query(p + 2 * ps, &vi));
    CHECK(vi.prot == Prot::R);
    CHECK_EQ(vi.size, ps);
    CHECK_EQ(static_cast<unsigned char>(p[2 * ps]), 0xABu);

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
    Section* s = section_create(8 * ps);
    REQUIRE(s != nullptr);
    char* a = static_cast<char*>(section_map(s, 0, 8 * ps, kBase + 0x1000'0000ull, Prot::RW));
    char* b = static_cast<char*>(section_map(s, 0, 8 * ps, kBase + 0x2000'0000ull, Prot::RW));
    REQUIRE(a == reinterpret_cast<char*>(kBase + 0x1000'0000ull));
    REQUIRE(b == reinterpret_cast<char*>(kBase + 0x2000'0000ull));
    std::strcpy(a + ps, "shared bytes");
    CHECK(std::strcmp(b + ps, "shared bytes") == 0);
    b[3 * ps] = 42;
    CHECK_EQ(a[3 * ps], char(42));
    // a view of the second half starts at its own offset
    char* c = static_cast<char*>(section_map(s, 4 * ps, 4 * ps, 0, Prot::R));
    REQUIRE(c != nullptr);
    CHECK_EQ(c[0], char(0));   // byte 4*ps of the section: untouched
    CHECK(section_map(s, 0, ps, kBase + 0x1000'0000ull, Prot::RW) == nullptr);   // the address is taken
    section_close(s);   // views stay valid
    CHECK(std::strcmp(a + ps, "shared bytes") == 0);
    CHECK(section_unmap(a, 8 * ps));
    CHECK(section_unmap(b, 8 * ps));
    CHECK(section_unmap(c, 4 * ps));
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
