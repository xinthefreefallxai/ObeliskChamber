// SPDX-License-Identifier: GPL-3.0-or-later
// The native screen-space culling tests of game-build/fefw/src/fefw_hle.cpp (FEFW_HLE_CULL_SCREEN: on-screen area, occlusion box, coarse
// depth tiles) against the game's own (lifted) functions, on random inputs: ordinary matrices, boxes and depth tiles, and "wild" ones
// (NaN, infinities, signed zeros, empty and inverted boxes, zero-sized buffers, rectangles off the screen). For each case it also bisects
// one input to the value at which the answer changes, which must be the same for both (random answers alone hardly ever land where
// one rounding decides them). Needs cull_screen_fns.inc, which hle_cull_extract.py writes from a lift of your own dump (game code:
// never committed):
//
//   python recomp/tests/hle_cull_extract.py <lift>/main recomp/tests/cull_screen_fns.inc 7101978d50 710196c9e0 710196d100
//   clang++ -O2 -mfma -std=c++20 -fno-exceptions -ffp-contract=off -DFEFW_BUILD_DB93B0125F4850601D61C3EDDE012F8EB2ECFE77 -I recomp/include -I recomp/tests -I game-build/fefw/third_party/zstd
//       recomp/tests/hle_cull_screen_test.cpp game-build/fefw/src/fefw_hle.cpp <zstd decoder objects or stubs> -o hle_cull_screen_test
//       (plus stubs for what fefw_hle.cpp takes from the game and runtime: f_750015d330, call_indirect, nx_fn_flat, nx_fn_flat_n,
//       nx_fn_flat_host, nx_small_chunk, nx_audio_pos3d_on, nx_audio_pos3d_put,
//       nx_audio_pos3d_view)
//   hle_cull_screen_test [cases, default 1000000]        exit 0 when no answer differs
// Run it for each way the game code is built: -mfma, and without it with and without -DNX_FAST_FMA.
#include <nxrecomp/cxx.h>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#ifdef _WIN32
extern "C" __declspec(dllimport) void* __stdcall VirtualAlloc(void* address, size_t size, unsigned long type, unsigned long protect);
#else
#include <sys/mman.h>
#endif
#include "cull_screen_fns.inc"

extern "C" {
int nx_hle_cull_screen_area_raw(uint64_t object, uint64_t box);
int nx_hle_cull_occlusion_box_raw(uint64_t object, uint64_t box);
int nx_hle_cull_depth_tiles_raw(uint64_t depth_object, uint64_t rect);
}

namespace {
std::mt19937 g(4242);
float rf(float a, float b) { return a + (b - a) * (g() / 4294967296.0f); }
float weird(float x) {
    switch (g() % 48) {
    case 0: return NAN;
    case 1: return INFINITY;
    case 2: return -INFINITY;
    case 3: return 0.0f;
    case 4: return -0.0f;
    case 5: return 1e-30f;
    case 6: return -NAN;
    case 7: return 3e38f;
    default: return x;
    }
}
uint64_t g_stack[4096];
Ctx* g_c;
int lifted(void (*fn)(Ctx*), const void* a, const void* b) {
    g_c->x[0] = reinterpret_cast<uint64_t>(a);
    g_c->x[1] = reinterpret_cast<uint64_t>(b);
    g_c->x[31] = reinterpret_cast<uint64_t>(&g_stack[2048]);
    fn(g_c);
    return static_cast<int>(static_cast<uint32_t>(g_c->x[0]));
}
template <typename T> uint64_t A(const T* p) { return reinterpret_cast<uint64_t>(p); }

int32_t to_key(float f) {
    int32_t i;
    memcpy(&i, &f, 4);
    return i >= 0 ? i : -(i & 0x7fffffff);
}
float from_key(int32_t k) {
    const uint32_t i = k >= 0 ? static_cast<uint32_t>(k) : static_cast<uint32_t>(-k) | 0x80000000u;
    float f;
    memcpy(&f, &i, 4);
    return f;
}
// The value (as a key) at which `test` first differs from its answer at lo, by bisection; INT32_MIN when lo and hi agree.
template <typename F>
int32_t flip_point(float* value, float lo, float hi, F test) {
    const float saved = *value;
    int64_t a = to_key(lo), b = to_key(hi);
    *value = lo;
    const int at_lo = test();
    *value = hi;
    int32_t found = INT32_MIN;
    if (test() != at_lo) {
        while (b - a > 1) {
            const int64_t m = a + (b - a) / 2;
            *value = from_key(static_cast<int32_t>(m));
            (test() == at_lo ? a : b) = m;
        }
        found = static_cast<int32_t>(a);
    }
    *value = saved;
    return found;
}

// A matrix of four columns: a perspective-like one (w grows with depth along a random axis), or anything at all.
void matrix(float* m, bool wild) {
    for (int k = 0; k < 16; k++) m[k] = rf(-1.5f, 1.5f);
    m[3] = rf(-0.05f, 0.05f), m[7] = rf(-0.05f, 0.05f), m[11] = rf(0.5f, 1.0f), m[15] = rf(-1.0f, 80.0f);
    m[12] = rf(-20, 20), m[13] = rf(-20, 20);
    if (wild)
        for (int k = 0; k < 16; k++) m[k] = weird(m[k]);
}
void make_box(float* box, bool wild, float spread) {
    for (int k = 0; k < 4; k++) {
        const float c = rf(-spread, spread);
        float h = rf(0, 8);
        if (g() % 20 == 0) h = 0;
        if (g() % 40 == 0) h = -h;
        box[k] = c - h, box[4 + k] = c + h;
        if (wild) box[k] = weird(box[k]), box[4 + k] = weird(box[4 + k]);
    }
}

// The coarse depth buffer sits in the middle of a larger zeroed area: a zero-sized buffer makes the original read a tile before it.
alignas(16) uint8_t g_arena[1 << 18];
struct DepthObj { uint64_t data; uint8_t pad[0x10]; int32_t w, h; };
void make_depth(DepthObj* d, bool wild) {
    memset(g_arena, 0, sizeof g_arena);
    d->w = static_cast<int32_t>(g() % 13), d->h = static_cast<int32_t>(g() % 13);
    if (g() % 16 == 0) d->w = 0;
    if (g() % 16 == 0) d->h = 0;
    uint8_t* base = g_arena + (1 << 17);
    d->data = A(base);
    const float level = rf(-0.5f, 1.5f);
    for (int t = 0; t < d->w * d->h; t++) {
        float* f = reinterpret_cast<float*>(base + 0x30 * t);
        for (int k = 0; k < 12; k++) f[k] = level + rf(-0.6f, 0.6f);
        if (wild)
            for (int k = 0; k < 4; k++) f[k] = weird(f[k]);
    }
}
}  // namespace

// The original tile test reads its four lane bits (1, 2, 4, 8) from main's read-only data at this guest address.
bool map_lane_bits() {
    const uint64_t page = 0x7101abc000ull;
#ifdef _WIN32
    void* p = VirtualAlloc(reinterpret_cast<void*>(page), 0x1000, 0x3000 /* MEM_COMMIT | MEM_RESERVE */, 0x04 /* PAGE_READWRITE */);
#else
#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0      // older systems: the address is only a hint, and the check below tells
#endif
    void* p = mmap(reinterpret_cast<void*>(page), 0x1000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (p == MAP_FAILED) p = nullptr;
#endif
    if (p != reinterpret_cast<void*>(page)) return false;
    const uint32_t bits[4] = {1, 2, 4, 8};
    memcpy(reinterpret_cast<uint8_t*>(p) + 0x4d0, bits, sizeof bits);
    return true;
}

int main(int argc, char** argv) {
    g_c = static_cast<Ctx*>(calloc(1, sizeof(Ctx) + 4096));
    const long cases = argc > 1 ? atol(argv[1]) : 1000000;
    if (!map_lane_bits()) {
        printf("cannot map the page at 0x7101abc000 that the original tile test reads\n");
        return 2;
    }
    alignas(16) uint8_t area[0xe0];
    alignas(16) uint8_t occl[0x100];
    alignas(16) float box[8];
    alignas(16) float rect[6];
    DepthObj depth{};
    long bad[3] = {0, 0, 0}, ans[3][2] = {{0, 0}, {0, 0}, {0, 0}}, edge[3] = {0, 0, 0}, edges[3] = {0, 0, 0};
    for (long it = 0; it < cases; it++) {
        const bool wild = it % 3 == 0;
        // on-screen area
        memset(area, 0, sizeof area);
        matrix(reinterpret_cast<float*>(area + 0x90), wild);
        int32_t wh[3] = {static_cast<int32_t>(g() % 4097), static_cast<int32_t>(g() % 2305), static_cast<int32_t>(g() % 20000)};
        if (g() % 50 == 0) wh[0] = -wh[0];
        if (g() % 50 == 0) wh[2] = -wh[2];
        if (g() % 100 == 0) wh[1] = INT32_MAX;
        memcpy(area + 0xd0, wh, sizeof wh);
        make_box(box, wild, 50);
        const int a0 = lifted(g_7101978d50, area, box), n0 = nx_hle_cull_screen_area_raw(A(area), A(box));
        if (a0 != n0 && bad[0]++ < 8) printf("screen area: lifted %d, native %d (case %ld)\n", a0, n0, it);
        ans[0][a0 & 1]++;
        {
            const int32_t l = flip_point(&box[4], box[0], box[0] + 1e4f, [&] { return lifted(g_7101978d50, area, box); });
            const int32_t n = flip_point(&box[4], box[0], box[0] + 1e4f, [&] { return nx_hle_cull_screen_area_raw(A(area), A(box)); });
            if (l != INT32_MIN) edges[0]++;
            if (l != n && edge[0]++ < 8) printf("screen area edge: lifted %d, native %d (case %ld)\n", l, n, it);
        }

        // coarse depth tiles on their own
        make_depth(&depth, wild);
        for (int k = 0; k < 4; k++) rect[k] = wild ? weird(rf(-1.6f, 1.6f)) : rf(-1.3f, 1.3f);
        if (!wild && rect[0] > rect[1]) std::swap(rect[0], rect[1]);
        if (!wild && rect[2] > rect[3]) std::swap(rect[2], rect[3]);
        rect[4] = wild ? weird(rf(-0.5f, 1.5f)) : rf(-0.5f, 1.5f);
        uint32_t skip = g() % 10 == 0 ? static_cast<uint32_t>(g()) : (wild ? static_cast<uint32_t>(g()) & ~1u : 0u);
        memcpy(&rect[5], &skip, 4);
        const int a1 = lifted(g_710196d100, &depth, rect), n1 = nx_hle_cull_depth_tiles_raw(A(&depth), A(rect));
        if (a1 != n1 && bad[1]++ < 8)
            printf("depth tiles: lifted %d, native %d (case %ld, %dx%d, rect %g %g %g %g depth %g)\n", a1, n1, it, depth.w, depth.h, rect[0],
                   rect[1], rect[2], rect[3], rect[4]);
        ans[1][a1 & 1]++;
        {
            const int32_t l = flip_point(&rect[4], -2.0f, 3.0f, [&] { return lifted(g_710196d100, &depth, rect); });
            const int32_t n = flip_point(&rect[4], -2.0f, 3.0f, [&] { return nx_hle_cull_depth_tiles_raw(A(&depth), A(rect)); });
            if (l != INT32_MIN) edges[1]++;
            if (l != n && edge[1]++ < 8) printf("depth tiles edge: lifted %d, native %d (case %ld)\n", l, n, it);
        }

        // occlusion box (calls the tile test)
        memset(occl, 0, sizeof occl);
        const uint64_t dp = A(&depth);
        memcpy(occl + 0x10, &dp, 8);
        make_box(box, wild, 30);
        float* eye = reinterpret_cast<float*>(occl + 0x20);
        for (int k = 0; k < 4; k++) eye[k] = g() % 8 == 0 ? (box[k] + box[4 + k]) * 0.5f : rf(-60, 60);
        if (wild)
            for (int k = 0; k < 4; k++) eye[k] = weird(eye[k]);
        matrix(reinterpret_cast<float*>(occl + 0xb0), wild);
        float near_w = g() % 10 == 0 ? rf(-5, 5) : 0.1f;
        if (wild) near_w = weird(near_w);
        memcpy(occl + 0xf0, &near_w, 4);
        const int a2 = lifted(g_710196c9e0, occl, box), n2 = nx_hle_cull_occlusion_box_raw(A(occl), A(box));
        if (a2 != n2 && bad[2]++ < 8) printf("occlusion box: lifted %d, native %d (case %ld)\n", a2, n2, it);
        ans[2][a2 & 1]++;
        {
            float* m15 = reinterpret_cast<float*>(occl + 0xb0) + 15;     // the w offset moves the box in depth and across the screen
            const int32_t l = flip_point(m15, -100.0f, 100.0f, [&] { return lifted(g_710196c9e0, occl, box); });
            const int32_t n = flip_point(m15, -100.0f, 100.0f, [&] { return nx_hle_cull_occlusion_box_raw(A(occl), A(box)); });
            if (l != INT32_MIN) edges[2]++;
            if (l != n && edge[2]++ < 8) printf("occlusion box edge: lifted %d, native %d (case %ld)\n", l, n, it);
        }
    }
    const char* names[3] = {"screen area", "depth tiles", "occlusion box"};
    long fail = 0;
    for (int i = 0; i < 3; i++) {
        printf("%s: %ld cases, %ld differ (answers 0 / 1: %ld / %ld); edges %ld differ of %ld\n", names[i], cases, bad[i], ans[i][0], ans[i][1],
               edge[i], edges[i]);
        fail += bad[i] + edge[i];
    }
    return fail ? 1 : 0;
}
