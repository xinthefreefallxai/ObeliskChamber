// SPDX-License-Identifier: GPL-3.0-or-later
// Mod swap (nxrt/mod_swap.h): replaced functions run their new copies through the exe's own addresses, from near and from far away, new
// ones are registered, the DLL's pointers to the exe are filled, and a swap that does not fit changes nothing.
#include "test_framework.h"
#include "test_platform.h"

#include "nxrt/dispatch.h"
#include "nxrt/entry_patch.h"
#include "nxrt/mod_swap.h"
#include "nxrt/module.h"
#include "nxrt/nxmodule.h"

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>

NXTEST_GROUP(mod_swap)

namespace {

constexpr uint64_t kBase = 0x7220000000ull;

#if defined(__clang__) || defined(__GNUC__)
#define NX_NOINLINE __attribute__((noinline))
#else
#define NX_NOINLINE __declspec(noinline)
#endif

// The exe's functions: one group per test, as a jump written over one stays.
#define NX_ORIG(name, value) NX_NOINLINE void name(::Ctx* c) { c->x[0] = value; c->x[1] = value; }
NX_ORIG(orig_a, 1)
NX_ORIG(orig_b, 2)
NX_ORIG(orig_c, 3)
NX_ORIG(orig_far, 4)
NX_ORIG(orig_kept, 5)
NX_ORIG(orig_kept2, 6)
NX_NOINLINE void resume_a(::Ctx* c, uint64_t pad) { c->x[0] = pad; c->x[1] = 7; }
NX_NOINLINE void resume_b(::Ctx* c, uint64_t pad) { c->x[0] = pad; c->x[1] = 8; }
// The DLL's.
void (*g_call_b)(::Ctx*) = nullptr;
NX_NOINLINE void new_a(::Ctx* c) { g_call_b(c); c->x[0] += 40; }        // calls the exe's orig_b through its pointer
NX_NOINLINE void new_d(::Ctx* c) { c->x[0] = 44; }
NX_NOINLINE void new_resume_a(::Ctx* c, uint64_t pad) { c->x[0] = pad + 1; }

// Called through volatile pointers, so nothing is resolved at compile time.
void (*volatile g_a)(::Ctx*) = orig_a;
void (*volatile g_b)(::Ctx*) = orig_b;
void (*volatile g_c)(::Ctx*) = orig_c;
void (*volatile g_far)(::Ctx*) = orig_far;
void (*volatile g_kept)(::Ctx*) = orig_kept;
void (*volatile g_res_a)(::Ctx*, uint64_t) = resume_a;
void (*volatile g_res_b)(::Ctx*, uint64_t) = resume_b;

uint64_t run(void (*f)(::Ctx*)) {
    ::Ctx c{};
    f(&c);
    return c.x[0];
}

struct Clean {
    Clean() { nxrt::modules_unload_all(); }
    ~Clean() { nxrt::modules_unload_all(); }
};

NxSwap swap_for(const FnEntry* fns, uint32_t nfns, const NxSwapImport* imports = nullptr, uint32_t nimports = 0, const NxResume* resume = nullptr,
                uint32_t nresume = 0) {
    const nxrt::ExeStamp e = nxrt::exe_stamp();
    return NxSwap{sizeof(NxSwap), nxrt::kModSwapFormat, nxrt::kAbiVersion, e.time, e.size, e.entry, 0, fns, nfns, imports, nimports, resume, nresume};
}

}  // namespace

NXTEST(swaps_adds_and_fills) {
    Clean guard;
    static const FnEntry fns[] = {{kBase + 0x100, orig_a}, {kBase + 0x200, orig_b}, {kBase + 0x300, orig_c}};
    static const NxResume resume[] = {{kBase + 0x110, resume_a}, {kBase + 0x120, resume_a}, {kBase + 0x210, resume_b}};
    static const NxModule nx = {"main", 0u, kBase, kBase + 0x1000, fns, 3, nullptr, 0, resume, 3, nullptr};
    CHECK(nxrt::nxmodule_register(nullptr, &nx, nxrt::kAbiVersion).ok());
    CHECK_EQ(run(g_a), uint64_t(1));

    static const FnEntry new_fns[] = {{kBase + 0x100, new_a}, {kBase + 0x140, new_d}};
    static const NxSwapImport imports[] = {{kBase + 0x200, &g_call_b}};
    static const NxResume new_resume[] = {{kBase + 0x110, new_resume_a}, {kBase + 0x120, new_resume_a}};
    std::string why;
    const uint64_t gen = nxrt::fn_generation();
    CHECK_MSG(nxrt::mod_swap_apply(swap_for(new_fns, 2, imports, 1, new_resume, 2), &why), why.c_str());
    CHECK(g_call_b == orig_b);
    CHECK_EQ(run(g_a), uint64_t(42));                                     // new_a: orig_b's 2 + 40
    CHECK_EQ(run(g_b), uint64_t(2));
    CHECK_EQ(run(g_c), uint64_t(3));
    CHECK(nxrt::fn_lookup(kBase + 0x100) == orig_a);                     // indirect calls go through the jump
    CHECK_EQ(run(nxrt::fn_lookup(kBase + 0x140)), uint64_t(44));
    ::Ctx c{};
    g_res_a(&c, 10);
    CHECK_EQ(c.x[0], uint64_t(11));
    g_res_b(&c, 10);
    CHECK_EQ(c.x[0], uint64_t(10));
    // crash reports and fault handling find the copy by its host address
    CHECK_EQ(nxrt::guest_function_of(reinterpret_cast<uint64_t>(&new_a)), kBase + 0x100);
    CHECK(nxrt::fn_generation() != gen);
}

NXTEST(far_copy) {
    Clean guard;
    static const FnEntry fns[] = {{kBase + 0x100, orig_far}};
    static const NxModule nx = {"main", 0u, kBase, kBase + 0x1000, fns, 1, nullptr, 0, nullptr, 0, nullptr};
    CHECK(nxrt::nxmodule_register(nullptr, &nx, nxrt::kAbiVersion).ok());
    // mov qword ptr [rcx + offsetof(Ctx, x)], 7 ; ret, in a page high in the address space (rdi, the first argument there, on Linux)
    void* page = nxrt::os::vm_reserve(0x7FF000000000ull, 4096);
    if (!page) page = nxrt::os::vm_reserve(0, 4096);
    CHECK(page != nullptr && nxrt::os::vm_commit(page, 4096, nxrt::os::Prot::RWX));
    if (!page) return;
#ifdef _WIN32
    uint8_t code[12] = {0x48, 0xC7, 0x81};
#else
    uint8_t code[12] = {0x48, 0xC7, 0x87};
#endif
    const uint32_t off = static_cast<uint32_t>(offsetof(::Ctx, x)), seven = 7;
    std::memcpy(code + 3, &off, 4);
    std::memcpy(code + 7, &seven, 4);
    code[11] = 0xC3;
    std::memcpy(page, code, sizeof code);
    const FnEntry new_fns[] = {{kBase + 0x100, reinterpret_cast<void (*)(::Ctx*)>(page)}};
    std::string why;
    CHECK_MSG(nxrt::mod_swap_apply(swap_for(new_fns, 1), &why), why.c_str());
    CHECK_EQ(run(g_far), uint64_t(7));
}

NXTEST(refused_changes_nothing) {
    Clean guard;
    static const FnEntry fns[] = {{kBase + 0x100, orig_kept}, {kBase + 0x200, orig_kept2}, {kBase + 0x300, orig_kept2}};
    static const NxResume resume[] = {{kBase + 0x110, resume_b}, {kBase + 0x210, resume_b}};
    static const NxModule nx = {"main", 0u, kBase, kBase + 0x1000, fns, 3, nullptr, 0, resume, 2, nullptr};
    CHECK(nxrt::nxmodule_register(nullptr, &nx, nxrt::kAbiVersion).ok());
    static void (*slot)(::Ctx*) = nullptr;
    static const FnEntry good[] = {{kBase + 0x100, new_d}};
    static const FnEntry shared[] = {{kBase + 0x100, new_d}, {kBase + 0x200, new_a}};        // orig_kept2 is 0x300's code too
    static const FnEntry outside[] = {{kBase + 0x100, new_d}, {kBase + 0x2000, new_a}};
    static const NxSwapImport no_import[] = {{kBase + 0x400, &slot}};
    static const NxResume no_pad[] = {{kBase + 0x118, new_resume_a}};
    static const NxResume two[] = {{kBase + 0x110, new_resume_a}, {kBase + 0x210, resume_a}};
    NxSwap old_format = swap_for(good, 1), other_exe = swap_for(good, 1), no_module = swap_for(good, 1);
    old_format.format++;
    other_exe.exe_time++;
    no_module.module_index = 9;
    const struct { const char* what; NxSwap s; } cases[] = {
        {"format", old_format}, {"exe", other_exe}, {"module", no_module}, {"shared code", swap_for(shared, 2)}, {"outside", swap_for(outside, 2)},
        {"import", swap_for(good, 1, no_import, 1)}, {"pad", swap_for(good, 1, nullptr, 0, no_pad, 1)}, {"pads of one entry", swap_for(good, 1, nullptr, 0, two, 2)},
    };
    for (const auto& t : cases) {
        std::string why;
        CHECK_MSG(!nxrt::mod_swap_apply(t.s, &why), t.what);
        CHECK_MSG(!why.empty(), t.what);
        CHECK_EQ(run(g_kept), uint64_t(5));
    }
    ::Ctx c{};
    g_res_b(&c, 3);
    CHECK_EQ(c.x[1], uint64_t(8));
    CHECK(nxrt::fn_lookup(kBase + 0x2000) == nullptr);
}

NXTEST(records_must_agree) {
    // <exe>.swap next to this test's exe and mod_swap.txt in an exefs folder: one alone, or two names, never starts the game
    namespace stdfs = std::filesystem;
    const std::string exe = nxrt::os::exe_path();
    CHECK(!exe.empty());
    const stdfs::path record = stdfs::path(std::u8string(exe.begin(), exe.end())).replace_extension(".swap");   // Linux: no extension to replace
    const stdfs::path exefs = stdfs::temp_directory_path() / ("nxrt_mod_swap_" + std::to_string(nxtest::process_id()));
    const stdfs::path note = exefs / "mod_swap.txt";
    stdfs::create_directories(exefs);
    const auto put = [](const stdfs::path& p, const char* text) {
        stdfs::remove(p);
        if (text) std::ofstream(p, std::ios::binary) << text;
    };
    const struct { const char *swap, *note, *says; } cases[] = {
        {nullptr, nullptr, nullptr},
        {nullptr, "# x\nno-such.dll\n", "missing"},
        {"no-such.dll\n", nullptr, "different mods"},
        {"no-such.dll\n", "other.dll\n", "different mods"},
        {"# x\r\nno-such.dll\r\n", "no-such.dll\n", "can't be loaded"},
        {"# only this\n", "no-such.dll\n", ".swap file next to the exe can't be read"},
        {"no-such.dll\n", "../no-such.dll\n", "mod_swap.txt in the exefs folder can't be read"},
    };
    for (const auto& t : cases) {
        put(record, t.swap);
        put(note, t.note);
        std::string why;
        CHECK_EQ(nxrt::mod_swap_load(exefs.string(), &why), !t.says);
        CHECK_MSG(t.says ? why.find(t.says) != std::string::npos : why.empty(), why.c_str());
    }
    put(record, nullptr);
    stdfs::remove_all(exefs);
}

NXTEST(jumps_are_taken_back) {
    // the second address is in a view that can't be made writable, so the first keeps its code
    void* view = nullptr;
    const auto exe = static_cast<uint64_t>(nxrt::os::exe_image_base());
#ifdef _WIN32
    HANDLE map = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, 65536, nullptr);
    CHECK(map != nullptr);
    for (uint64_t at = (exe & ~0xFFFFull) + 0x20000000; !view && at < exe + 0x60000000; at += 0x1000000)
        view = MapViewOfFileEx(map, FILE_MAP_READ, 0, 0, 0, reinterpret_cast<void*>(at));
#else
    const int fd = open("/proc/self/exe", O_RDONLY | O_CLOEXEC);       // a shared view of a file opened for reading stays read-only
    CHECK(fd >= 0);
    for (uint64_t at = (exe & ~0xFFFFull) + 0x20000000; !view && at < exe + 0x60000000; at += 0x1000000) {
        void* p = mmap(reinterpret_cast<void*>(at), 65536, PROT_READ, MAP_SHARED | MAP_FIXED_NOREPLACE, fd, 0);
        if (p != MAP_FAILED) view = p;
    }
#endif
    CHECK(view != nullptr);
    if (!view) return;
    std::string why;
    const void* to = reinterpret_cast<const void*>(&new_d);
    CHECK(!nxrt::entry_jumps_write({{reinterpret_cast<void*>(&orig_kept), to}, {view, to}}, &why));
    CHECK(!why.empty());
    CHECK_EQ(run(g_kept), uint64_t(5));
#ifdef _WIN32
    UnmapViewOfFile(view);
    CloseHandle(map);
#else
    munmap(view, 65536);
    close(fd);
#endif
}
