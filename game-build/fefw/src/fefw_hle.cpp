// SPDX-License-Identifier: GPL-3.0-or-later
// Native routines that the lifted game code calls in place of a lifted guest function (GameConfig.inline_replace bodies; see
// recomp/games/fefw/config.py). Linked into fefw.exe with the lifted libraries (tools/build/fefw_build.py), so no runtime change is
// needed. Each one keeps the guest function's results exactly or hands the call back to the lifted original (`orig`).
#include <float.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <emmintrin.h>
#if defined(__SSE4_1__)
#include <smmintrin.h>   // _mm_round_ps (g3d Euler rows)
#endif
#if defined(__FMA__)
#include <immintrin.h>
#endif
#include <nxrecomp/ctx.h>
#include "fefw_hle_build.h"   // the addresses of main for the build being compiled
#include "zstd.h"

namespace {

// FEFW_HLE_ZSTD=0 turns the native zstd decoder off (every call goes to the lifted original).
int zstd_enabled() {
    static int on = -1;
    int v = __atomic_load_n(&on, __ATOMIC_RELAXED);
    if (v < 0) {
        const char* e = getenv("FEFW_HLE_ZSTD");
        v = !(e && e[0] == '0');
        __atomic_store_n(&on, v, __ATOMIC_RELAXED);
    }
    return v;
}

}  // namespace

// The game's zstd (1.5.x, statically linked in main): ZSTD_decompressMultiFrame(dctx, dst, dstCapacity, src, srcSize, dict, dictSize,
// ddict), which ZSTD_decompressStream's single-pass shortcut and the one-shot API call when whole frames are in memory (the loading /
// area-change hot path: 50-75 % of some loading frames). Decoding is defined by the format, so any conforming decoder writes the same
// bytes and returns the same size. Without a dictionary the guest dctx contributes only parameters that make a frame fail (window
// limit, magicless format, checksum policy), and its internal tables are reset before the next frame: a native error therefore
// re-runs the call in the lifted original, and so does any call with a dictionary. The registers the call leaves are x0 = the size;
// x19-x29 and SP are untouched (callee-saved), the rest are free under the AAPCS64.
// The guest dctx fields read (this build's layout, as the lifted ZSTD_decompressMultiFrame / ZSTD_decompressStream use them): the
// frame format at +0x7598 (0 = ZSTD_f_zstd1, with magic) and maxWindowSize at +0x7638 (the default, 2^27 + 1): with anything else
// set, the call stays with the original, so a window limit or format the native decoder does not share cannot change a result.
extern "C" void nx_hle_zstd_multiframe(Ctx* c, void (*orig)(Ctx*)) {
    const uint64_t dctx = c->x[0];
    if (!zstd_enabled() || c->x[5] || c->x[6] || c->x[7] || rd32(dctx + 0x7598) != 0 || rd64(dctx + 0x7638) != (1ull << 27) + 1) {
        orig(c);
        return;
    }
    static thread_local ZSTD_DCtx* d = nullptr;
    if (!d && !(d = ZSTD_createDCtx())) {
        orig(c);
        return;
    }
    const size_t r = ZSTD_decompressDCtx(d, reinterpret_cast<void*>(c->x[1]), static_cast<size_t>(c->x[2]),
                                         reinterpret_cast<const void*>(c->x[3]), static_cast<size_t>(c->x[4]));
    if (ZSTD_isError(r)) {
        orig(c);
        return;
    }
    c->x[0] = r;
}

// ---- Culling tests ---------------------------------------------------------------------------------------------------------------------
// Two leaf functions of main that the main thread calls for every object against every culling volume (2.6 % and 3.5 % of its time in the
// profile of 2026-11-14): "does this box touch the view volume" and "does this box touch this cylinder". Both read their two arguments,
// write nothing and return 0 or 1 in w0, so a native version only has to give the same answer. These are our own C++ for what the
// game's functions compute, with the operations in the game's order: every product, sum and comparison below is one the original
// makes, in single precision, with no multiply and add fused that the original kept apart (the pragma) and a fused one where it has
// FMLA (cull_fma, which follows the lifted code's own choice for the build: recomp fpexact.h nx_fmaf). A NaN can only reach a
// comparison here, and a comparison's answer does not depend on which NaN it is, so the lifted code's NaN bit patterns play no part.
// Checked with recomp/tests/hle_cull_test.cpp against the lifted functions: 3 million random cases each (random bytes, NaN, infinities,
// empty and inverted boxes, every plane count and flag among them), no answer differing, in each of the three ways the game code is
// built (FMA3; without it with NX_FAST_FMA; without it with the exact library fmaf).
//
// FEFW_HLE_CULL (environment): unset or 1 = the native tests (default), 0 = the lifted originals, 2 = both, compared: the lifted
// answer is the one returned, and cull_verify.log beside the program gets the first 16 calls that differ and a count line at the
// first call and at each power of four after it. On by default since fefw-recomp turned on this code of ours (their #217, metrist38),
// whose test also looks for the value at which each answer changes (recomp/tests/hle_cull_test.cpp).
#pragma clang fp contract(off)

namespace {

typedef float __attribute__((may_alias)) cf32;
typedef int32_t __attribute__((may_alias)) ci32;

inline float cull_fma(float a, float b, float c) {
#if defined(__FMA__)
    return __builtin_fmaf(a, b, c);
#elif defined(NX_FAST_FMA)
    return a * b + c;                  // two roundings, as the lifted code of this build
#else
    return fmaf(a, b, c);
#endif
}
inline float cull_sqrt(float x) { return _mm_cvtss_f32(_mm_sqrt_ss(_mm_set_ss(x))); }

// A box as the callers pass it: minimum at +0, maximum at +0x10 (x, y, z).
struct CullBox { const cf32 *mn, *mx; };
inline CullBox cull_box(uint64_t a) { return {reinterpret_cast<const cf32*>(a), reinterpret_cast<const cf32*>(a + 0x10)}; }

// View volume: its own bounds at +0x10 / +0x20, planes of 0x20 bytes from +0x30 (normal x, y, z, a fourth float multiplied by 0;
// distance at +0x10 of the entry), plane count at +0xf0, "use the bounds" at +0xf4, and at +0x100 bit 0 a flag that leaves plane 3 out.
// A plane's side: dot(normal, the box corner least far along the normal) + distance, summed as (z + x) + (w + y) like the original,
// whose four lanes these are (the corner's fourth lane is 0).
inline bool view_plane_out(const cf32* p, __m128 mn, __m128 mx) {
    const __m128 n = _mm_loadu_ps(p);
    const __m128 ge = _mm_cmpge_ps(n, _mm_setzero_ps());                     // false for a negative or NaN component: the maximum
    const __m128 prod = _mm_mul_ps(n, _mm_or_ps(_mm_and_ps(ge, mn), _mm_andnot_ps(ge, mx)));
    const __m128 s = _mm_add_ps(prod, _mm_movehl_ps(prod, prod));            // (x + z, y + w)
    const float side = (_mm_cvtss_f32(s) + _mm_cvtss_f32(_mm_shuffle_ps(s, s, 1))) + p[4];
    return side > 0.0f;
}

int cull_view_box(uint64_t v, uint64_t box) {
    const CullBox b = cull_box(box);
    const cf32 *lo = reinterpret_cast<const cf32*>(v + 0x10), *hi = reinterpret_cast<const cf32*>(v + 0x20);
    if (*reinterpret_cast<const ci32*>(v + 0xf4)) {
        if (lo[0] > b.mx[0] || b.mn[0] > hi[0] || lo[1] > b.mx[1] || b.mn[1] > hi[1] || lo[2] > b.mx[2] || b.mn[2] > hi[2]) return 0;
    }
    const int n = *reinterpret_cast<const ci32*>(v + 0xf0);
    if (n < 1) return 1;
    const __m128 xyz = _mm_castsi128_ps(_mm_set_epi32(0, -1, -1, -1));       // the corner's fourth lane is 0
    const __m128 mn = _mm_and_ps(_mm_loadu_ps(b.mn), xyz), mx = _mm_and_ps(_mm_loadu_ps(b.mx), xyz);
    const cf32* plane = reinterpret_cast<const cf32*>(v + 0x30);
    const bool skip3 = *reinterpret_cast<const uint8_t*>(v + 0x100) & 1;
    for (int i = 0; i < n; ++i) {
        if (skip3 && i == 3) continue;
        if (view_plane_out(plane + 8 * i, mn, mx)) return 0;
    }
    return 1;
}

// Cylinder volume (a thick ray): a frame of four columns at +0x10 (only its x and y rows are used), two end planes at +0x70 and +0x80
// (x, y, z, d) used when bit 0 of +0xb0 is set, six box corner numbers at +0x94 (bit 0 = maximum x, bit 1 = maximum y, bit 2 =
// maximum z: the box's outline seen along the axis, in order), the radius at +0xac.
inline int cull_edge_near_origin(float ax, float ay, float bx, float by, float radius) {
    const float ex = bx - ax, ey = by - ay;
    const float nx = 0.0f - ax, ny = 0.0f - ay;
    const float t = nx * ex + ny * ey;
    float cx, cy;
    if (t <= 0.0f) {
        cx = ax, cy = ay;
    } else {
        const float len2 = ex * ex + ey * ey;
        if (t >= len2) {
            cx = bx, cy = by;
        } else {
            const float f = t / len2;
            cx = ex * f + ax, cy = ey * f + ay;
        }
    }
    return cull_sqrt(cx * cx + cy * cy) <= radius;
}

int cull_cylinder_box(uint64_t v, uint64_t box) {
    const CullBox b = cull_box(box);
    if (*reinterpret_cast<const uint8_t*>(v + 0xb0) & 1) {
        for (int i = 0; i < 2; ++i) {
            const cf32* p = reinterpret_cast<const cf32*>(v + 0x70 + 0x10 * static_cast<uint64_t>(i));
            const float vx = !(p[0] >= 0.0f) ? b.mx[0] : b.mn[0];
            const float vy = !(p[1] >= 0.0f) ? b.mx[1] : b.mn[1];
            const float vz = !(p[2] >= 0.0f) ? b.mx[2] : b.mn[2];
            const float px = p[0] * vx, py = p[1] * vy, pz = p[2] * vz, pw = p[3] * 1.0f;
            if ((pz + px) + (pw + py) > 0.0f) return 0;
        }
    }
    const cf32* m = reinterpret_cast<const cf32*>(v + 0x10);          // m[4 * column + row]
    const ci32* corner = reinterpret_cast<const ci32*>(v + 0x94);
    float px[6], py[6];
    for (int j = 0; j < 6; ++j) {
        const int c = corner[j];
        const float cx = (c & 1) ? b.mx[0] : b.mn[0], cy = (c & 2) ? b.mx[1] : b.mn[1], cz = (c & 4) ? b.mx[2] : b.mn[2];
        px[j] = m[12] + cull_fma(m[8], cz, cull_fma(m[4], cy, m[0] * cx));
        py[j] = m[13] + cull_fma(m[9], cz, cull_fma(m[5], cy, m[1] * cx));
    }
    const float kEps = 1.1920929e-07f;
    int k = -1;
    for (int j = 0; j < 5; ++j) {
        const float dx = px[5] - px[j], dy = py[5] - py[j];
        if (!(dx * dx + dy * dy <= kEps)) {
            k = j;
            break;
        }
    }
    const float radius = *reinterpret_cast<const cf32*>(v + 0xac);
    int first_ccw = 1, from = 5, to = 5;
    if (k >= 0) {
        const float ax = px[5], ay = py[5], bx = px[k], by = py[k];
        if (cull_edge_near_origin(ax, ay, bx, by, radius)) return 1;
        const float ex = bx - ax, ey = by - ay;
        const float s = ((0.0f - ay) * ex) * 1.0f + ((0.0f - ax) * ey) * -1.0f;
        first_ccw = s >= 0.0f;
        from = k;
        to = k + 1;
    }
    int inside = 1;
    for (; to != 6; ++to) {
        const float ax = px[from], ay = py[from], bx = px[to], by = py[to];
        const float dx = ax - bx, dy = ay - by;
        if (dx * dx + dy * dy <= kEps) continue;
        if (cull_edge_near_origin(ax, ay, bx, by, radius)) return 1;
        if (inside) {
            const float ex = bx - ax, ey = by - ay;
            const float s = (ex * (0.0f - ay)) * 1.0f + (ey * (0.0f - ax)) * -1.0f;
            inside = first_ccw ^ !(s >= 0.0f);
        }
        from = to;
    }
    return inside;
}

int cull_mode() {
    static int mode = -1;
    int v = __atomic_load_n(&mode, __ATOMIC_RELAXED);
    if (v < 0) {
        const char* e = getenv("FEFW_HLE_CULL");
        v = e && e[0] >= '0' && e[0] <= '2' && !e[1] ? e[0] - '0' : 1;
        __atomic_store_n(&mode, v, __ATOMIC_RELAXED);
    }
    return v;
}

// FEFW_HLE_CULL=2: the lifted function has run and left its answer in w0; `mine` is the native one for the same arguments.
// vol_bytes / box_bytes: how much of each argument the log line shows (the screen-space tests pass their own sizes; the tile data
// behind the depth object is not logged).
void cull_verify(const char* name, int which, int mine, uint64_t vol, uint64_t box, const Ctx* c, int vol_bytes = 0x108,
                 int box_bytes = 0x20) {
    static uint64_t calls[5], differ[5];
    const uint64_t n = __atomic_add_fetch(&calls[which], 1, __ATOMIC_RELAXED);
    const int theirs = static_cast<int>(static_cast<uint32_t>(c->x[0]));
    uint64_t d = __atomic_load_n(&differ[which], __ATOMIC_RELAXED);
    const bool bad = theirs != mine;
    if (bad) d = __atomic_add_fetch(&differ[which], 1, __ATOMIC_RELAXED);
    const bool count_line = (n & (n - 1)) == 0 && (__builtin_ctzll(n) & 1) == 0;     // 1, 4, 16, 64, ...
    if (!(bad && d <= 16) && !count_line) return;
    FILE* f = fopen("cull_verify.log", "a");
    if (!f) return;
    if (bad && d <= 16) {
        fprintf(f, "%s: call %llu differs: lifted %d, native %d; volume", name, static_cast<unsigned long long>(n), theirs, mine);
        for (int i = 0; i < vol_bytes; i += 4) fprintf(f, " %08x", rd32(vol + static_cast<uint64_t>(i)));
        fprintf(f, "; box");
        for (int i = 0; i < box_bytes; i += 4) fprintf(f, " %08x", rd32(box + static_cast<uint64_t>(i)));
        fprintf(f, "\n");
    }
    if (count_line) fprintf(f, "%s: %llu calls compared, %llu differ\n", name, static_cast<unsigned long long>(n), static_cast<unsigned long long>(d));
    fclose(f);
}


// ---- Screen-space culling tests: on-screen area and the coarse depth (occlusion) test ---------------------------------------------------
// Three more leaf functions of main from the same culling work (profile of 2026-12-01, desktop: about 1.8 % of the main thread's busy
// time and 1.8 % of the workers'): "does this box cover enough of the screen", "is this box hidden behind the coarse depth tiles" and the
// tile test the second one calls. Like the tests above they read their arguments, write nothing a caller reads (the occlusion test fills
// a small block on its own stack for the tile test) and return 0 or 1 in w0. Our own C++ for what they compute, with the operations in
// the original's order and precision: separate products and sums, a fused one where the original has FMLA (cull_fma), single-precision
// division, and AArch64's FMAX / FMIN, CMGE and FCVTZS rules for NaN, zeros and out-of-range values. Checked with
// recomp/tests/hle_cull_screen_test.cpp against the lifted functions.
//
// FEFW_HLE_CULL_SCREEN (environment): unset or 1 = the native tests (default since 0.4.0), 0 = the lifted originals, 2 = both, compared (the lifted
// answer is returned; differences go to cull_verify.log as for FEFW_HLE_CULL, with "volume" = the object and "box" = the box or the
// rectangle block). Workers run these tests too: a depth tile rewritten between the two runs can log a difference that is not one, so
// read a handful of differences against millions of calls with that in mind. The first call with the switch on writes one line to
// stderr, so a log shows that this game build has the native versions.

// AArch64 FMAX / FMIN: a NaN operand gives NaN, and +0 is above -0. Which NaN does not matter here: these values only reach comparisons,
// FCVTZS and a stored depth that is only compared.
inline float a64_max(float a, float b) {
    if (a != a || b != b) return __builtin_nanf("");
    if (a == 0.0f && b == 0.0f) return signbit(a) ? b : a;
    return a > b ? a : b;
}
inline float a64_min(float a, float b) {
    if (a != a || b != b) return __builtin_nanf("");
    if (a == 0.0f && b == 0.0f) return signbit(a) ? a : b;
    return a < b ? a : b;
}
// FCVTZS to 32 bits: toward zero, saturating, NaN to 0.
inline int32_t a64_cvtzs(float x) {
    const double v = static_cast<double>(x);
    if (v != v) return 0;
    if (v >= 2147483647.0) return INT32_MAX;
    if (v <= -2147483648.0) return INT32_MIN;
    return static_cast<int32_t>(v);
}

// A box corner through a 4x4 matrix of four columns (m[4 * column + row]): ((c0 * x + c1 * y) + c2 * z) + c3 per row, the first product
// on its own and the next two fused (FMLA), as the originals do. `w_fma`: the fourth column is added with a fused multiply by 1.0
// (the occlusion test) instead of a plain sum (the area test); both round once, so they give the same value.
struct Clip { float x, y, z, w; };
inline float clip_row(const cf32* m, int r, float x, float y, float z) {
    return m[12 + r] + cull_fma(m[8 + r], z, cull_fma(m[4 + r], y, m[r] * x));
}
inline Clip clip_corner(const cf32* m, float x, float y, float z) {
    return {clip_row(m, 0, x, y, z), clip_row(m, 1, x, y, z), clip_row(m, 2, x, y, z), clip_row(m, 3, x, y, z)};
}

// On-screen area. Object: a view-projection matrix at +0x90 (four columns of four floats), the screen width at +0xd0 and height at +0xd4
// (int), the smallest area in pixels at +0xd8 (int). Box: minimum at +0, maximum at +0x10. The eight corners are projected (x / w,
// y / w, where 1 / w is one division and x, y are multiplied by it), their extent taken from limits of -FLT_MAX / +FLT_MAX, and the area
// (width / 2 * extent x) * (height / 2 * extent y) compared with the limit: 1 when it is not smaller (a NaN gives 0).
int cull_screen_area(uint64_t o, uint64_t box) {
    const CullBox b = cull_box(box);
    const cf32* m = reinterpret_cast<const cf32*>(o + 0x90);
    float lo_x = 3.40282347e38f, lo_y = 3.40282347e38f, hi_x = -3.40282347e38f, hi_y = -3.40282347e38f;
    for (int i = 0; i < 8; ++i) {
        const float x = (i & 1) ? b.mx[0] : b.mn[0], y = (i & 2) ? b.mx[1] : b.mn[1], z = (i & 4) ? b.mx[2] : b.mn[2];
        const float w = clip_row(m, 3, x, y, z);
        const float inv = 1.0f / w;
        const float sx = clip_row(m, 0, x, y, z) * inv, sy = clip_row(m, 1, x, y, z) * inv;
        lo_x = a64_min(lo_x, sx), lo_y = a64_min(lo_y, sy);
        hi_x = a64_max(hi_x, sx), hi_y = a64_max(hi_y, sy);
    }
    const float half_w = static_cast<float>(*reinterpret_cast<const ci32*>(o + 0xd0)) * 0.5f;
    const float half_h = static_cast<float>(*reinterpret_cast<const ci32*>(o + 0xd4)) * 0.5f;
    const float area = (half_w * (hi_x - lo_x)) * (half_h * (hi_y - lo_y));
    return area >= static_cast<float>(*reinterpret_cast<const ci32*>(o + 0xd8)) ? 1 : 0;
}

// Coarse depth tiles. Object: tile data at +0 (pointer), the width in tiles of four pixels at +0x18 and the height in rows at +0x1c
// (int). Each tile is 0x30 bytes and starts with four floats, one per pixel column; a row of tiles is width * 0x30 bytes. A screen
// rectangle (-1..1, y up) becomes pixel columns x0..x1 and rows y0..y1 (y flipped), clamped to the buffer. The box is hidden (1) when
// no covered pixel has a tile value at or below `depth` (a NaN on either side does not count); 0 as soon as one has, or when `skip` is
// set. The answer depends only on which pixels are covered, so the order they are looked at in is free. The covered pixels, per tile
// column, are those the game's test looks at:
//   - whole tiles from (x0 + 3) / 4 (at most width - 1) to (x1 - 3) / 4 (0 when x1 < 3);
//   - in the tile before those, the pixels from x0 % 4 on (when x0 is not a tile's first pixel);
//   - in the tile after them, the pixels below (x1 - 3) % 4, or the whole tile when x1 is 0..2.
// (These are pixels x0..x1 in the usual case; the rules above also hold at the buffer's edges and for one-pixel rectangles.)
inline bool tile_any_le(const uint8_t* t, __m128 depth, int lanes) {   // lanes: bit i = pixel column i of the tile
    return (_mm_movemask_ps(_mm_cmpge_ps(depth, _mm_loadu_ps(reinterpret_cast<const float*>(t)))) & lanes) != 0;
}
// -1: a buffer size this version does not cover (negative, or so large that the game's 32-bit pixel numbers wrap); the caller then
// runs the game's own test.
int cull_depth_tiles(uint64_t hiz, float min_x, float max_x, float min_y, float max_y, float depth, bool skip) {
    if (skip) return 0;
    const int64_t wt = *reinterpret_cast<const ci32*>(hiz + 0x18), ht = *reinterpret_cast<const ci32*>(hiz + 0x1c);
    if (wt < 0 || ht < 0 || wt > (1 << 24) || ht > (1 << 24)) return -1;
    const float half_w = static_cast<float>(wt * 4) * 0.5f, half_h = static_cast<float>(ht) * 0.5f;
    auto pixel = [](float v, int64_t count) {                          // FCVTZS, then clamped to 0..count - 1
        const int64_t p = a64_cvtzs(v);
        return p < 0 ? 0 : (p < count - 1 ? p : count - 1);
    };
    const int64_t x0 = pixel(cull_fma(half_w, min_x, half_w), wt * 4), x1 = pixel(cull_fma(half_w, max_x, half_w), wt * 4);
    const int64_t y0 = pixel(cull_fma(-half_h, max_y, half_h), ht), y1 = pixel(cull_fma(-half_h, min_y, half_h), ht);
    if (y1 < y0) return 1;
    const int64_t full_lo = (x0 + 3) / 4 < wt - 1 ? (x0 + 3) / 4 : wt - 1;
    const int64_t full_hi = x1 < 3 ? 0 : (x1 - 3) / 4;
    const int left = x0 > 0 && x0 % 4 ? (0xf << (x0 % 4)) & 0xf : 0;
    const int right = x1 < 0 ? 0 : x1 < 3 ? 0xf : (1 << ((x1 - 3) % 4)) - 1;
    const __m128 d = _mm_set1_ps(depth);
    const uint8_t* row = *reinterpret_cast<const uint8_t* const*>(hiz) + wt * 0x30 * y0;
    for (int64_t y = y0; y <= y1; ++y, row += wt * 0x30) {
        for (int64_t c = full_lo; c <= full_hi; ++c)
            if (tile_any_le(row + c * 0x30, d, 0xf)) return 0;
        if (left && tile_any_le(row + (full_lo - 1) * 0x30, d, left)) return 0;
        if (right && tile_any_le(row + (full_hi + 1) * 0x30, d, right)) return 0;
    }
    return 1;
}
// The tile test as the game calls it: x1 points at {min x, max x, min y, max y, depth, skip byte}.
int cull_depth_tiles_call(uint64_t hiz, uint64_t r) {
    const cf32* f = reinterpret_cast<const cf32*>(r);
    return cull_depth_tiles(hiz, f[0], f[1], f[2], f[3], f[4], *reinterpret_cast<const uint8_t*>(r + 0x14) & 1);
}

// Occlusion test of a box. Object: the coarse depth object's address at +0x10, the eye position at +0x20, a view-projection matrix at
// +0xb0 (four columns), the near limit at +0xf0. An eye inside the box (x, y, z; a NaN counts as outside) or a corner with w below the
// near limit means visible (1). Otherwise the corners are projected (x, y, z each times 1 / w), and the box is hidden (0) when the tile
// test finds every covered pixel's tile value above the box's nearest projected depth (the largest z).
int cull_occlusion_box(uint64_t o, uint64_t box) {
    const CullBox b = cull_box(box);
    const cf32* eye = reinterpret_cast<const cf32*>(o + 0x20);
    bool outside = false;
    for (int i = 0; i < 3; ++i) outside |= !(eye[i] >= b.mn[i]) || !(b.mx[i] >= eye[i]);
    if (!outside) return 1;
    const cf32* m = reinterpret_cast<const cf32*>(o + 0xb0);
    const float near_w = *reinterpret_cast<const cf32*>(o + 0xf0);
    Clip c[8];
    bool behind = false;
    for (int i = 0; i < 8; ++i) {
        c[i] = clip_corner(m, (i & 1) ? b.mx[0] : b.mn[0], (i & 2) ? b.mx[1] : b.mn[1], (i & 4) ? b.mx[2] : b.mn[2]);
        behind |= c[i].w < near_w;
    }
    if (behind) return 1;
    float lo_x = 3.40282347e38f, lo_y = 3.40282347e38f, hi_x = -3.40282347e38f, hi_y = -3.40282347e38f, hi_z = -3.40282347e38f;
    for (int i = 0; i < 8; ++i) {
        const float inv = 1.0f / c[i].w;
        const float x = c[i].x * inv, y = c[i].y * inv, z = c[i].z * inv;
        lo_x = a64_min(lo_x, x), lo_y = a64_min(lo_y, y);
        hi_x = a64_max(hi_x, x), hi_y = a64_max(hi_y, y), hi_z = a64_max(hi_z, z);
    }
    const uint64_t hiz = *reinterpret_cast<const uint64_t*>(o + 0x10);
    const int r = cull_depth_tiles(hiz, lo_x, hi_x, lo_y, hi_y, hi_z, false);
    return r < 0 ? r : r ^ 1;
}

int cull_screen_mode() {
    static int mode = -1;
    int v = __atomic_load_n(&mode, __ATOMIC_RELAXED);
    if (v < 0) {
        const char* e = getenv("FEFW_HLE_CULL_SCREEN");
        v = e && e[0] >= '0' && e[0] <= '2' ? e[0] - '0' : 1;   // on by default (0.4.0); 0... = the lifted originals ("0 " from cmd too)
        __atomic_store_n(&mode, v, __ATOMIC_RELAXED);
    }
    return v;
}

}  // namespace

extern "C" void nx_hle_cull_view_box(Ctx* c, void (*orig)(Ctx*)) {
    const int mode = cull_mode();
    if (mode == 0) {
        orig(c);
        return;
    }
    const uint64_t vol = c->x[0], box = c->x[1];
    const int r = cull_view_box(vol, box);
    if (mode == 2) {
        orig(c);
        cull_verify("view volume / box", 0, r, vol, box, c);
        return;
    }
    c->x[0] = static_cast<uint32_t>(r);
}

extern "C" void nx_hle_cull_cylinder_box(Ctx* c, void (*orig)(Ctx*)) {
    const int mode = cull_mode();
    if (mode == 0) {
        orig(c);
        return;
    }
    const uint64_t vol = c->x[0], box = c->x[1];
    const int r = cull_cylinder_box(vol, box);
    if (mode == 2) {
        orig(c);
        cull_verify("cylinder / box", 1, r, vol, box, c);
        return;
    }
    c->x[0] = static_cast<uint32_t>(r);
}

// FEFW_HLE_CULL_SCREEN: x0 = the object, x1 = the box (the tile test: x0 = the depth object, x1 = the rectangle block).
template <int (*Native)(uint64_t, uint64_t)>
void cull_screen_call(Ctx* c, void (*orig)(Ctx*), const char* name, int which, int obj_bytes, int arg_bytes) {
    const int mode = cull_screen_mode();
    if (mode == 0) {
        orig(c);
        return;
    }
    static int announced = 0;
    if (!__atomic_exchange_n(&announced, 1, __ATOMIC_RELAXED))
        fprintf(stderr, "fefw_hle: FEFW_HLE_CULL_SCREEN %d: native screen-space culling tests %s\n", mode, mode == 2 ? "compared" : "on");
    const uint64_t obj = c->x[0], arg = c->x[1];
    const int r = Native(obj, arg);
    if (r < 0 || mode == 2) {
        orig(c);
        if (r >= 0) cull_verify(name, which, r, obj, arg, c, obj_bytes, arg_bytes);
        return;
    }
    c->x[0] = static_cast<uint32_t>(r);
}

extern "C" void nx_hle_cull_screen_area(Ctx* c, void (*orig)(Ctx*)) {
    cull_screen_call<cull_screen_area>(c, orig, "screen area / box", 2, 0xdc, 0x20);
}
namespace { void pos3d_camera_seen(uint64_t o); }   // positional audio (below): the camera the occlusion test sees
extern "C" void nx_hle_cull_occlusion_box(Ctx* c, void (*orig)(Ctx*)) {
    pos3d_camera_seen(c->x[0]);
    cull_screen_call<cull_occlusion_box>(c, orig, "occlusion / box", 3, 0xf4, 0x20);
}
extern "C" void nx_hle_cull_depth_tiles(Ctx* c, void (*orig)(Ctx*)) {
    cull_screen_call<cull_depth_tiles_call>(c, orig, "depth tiles / rectangle", 4, 0x20, 0x18);
}

// For the test program (recomp/tests): the tests by their arguments.
extern "C" int nx_hle_cull_view_box_raw(uint64_t volume, uint64_t box) { return cull_view_box(volume, box); }
extern "C" int nx_hle_cull_cylinder_box_raw(uint64_t volume, uint64_t box) { return cull_cylinder_box(volume, box); }
extern "C" int nx_hle_cull_screen_area_raw(uint64_t object, uint64_t box) { return cull_screen_area(object, box); }
extern "C" int nx_hle_cull_occlusion_box_raw(uint64_t object, uint64_t box) { return cull_occlusion_box(object, box); }
extern "C" int nx_hle_cull_depth_tiles_raw(uint64_t depth_object, uint64_t rect) { return cull_depth_tiles_call(depth_object, rect); }

// ---- Culling loops (FEFW_HLE_CULL_LOOPS) --------------------------------------------------------------------------------------------------
// The two loops that run the culling tests above over the scene's objects, written natively so their bookkeeping stays in host registers
// instead of the lifted code's guest register file and stack frame (main-thread profile, Dec 1 2026: about 1.2 % of the main thread's
// non-wait time in the loops themselves, besides the tests they call). Every test is still called through the object's own table, so
// the lifted or native test runs as before; only the loop around it is ours. FEFW_HLE_CULL_LOOPS=0 turns it off (on by default since 0.4.0).
//  - Object visibility job (one batch of 64 objects per claim from a shared counter): for each object, run every enabled culler's test;
//    an object that passes them all and has at least two parts is handed on to the part-selection routine (lifted) when it is large
//    enough or flagged to skip the size check. Writes, per object, how many parts it handed on (0: none) into the job's result array.
//  - Range culling: for each enabled culler, test every object of [first, end) not yet marked culled and mark the ones it rejects;
//    stop early once a culler finds nothing left to pass. Returns how many objects were marked.
// Calls go through the runtime's flat function table, as the lifted code's indirect calls do (recomp nxrecomp/cxx.h nx_call_indirect).
// A call before the game has set up the culler type key it compares against, or with an object count too large for the result array,
// goes to the lifted original instead.
extern "C" uint32_t* nx_fn_flat;
extern "C" uint64_t nx_fn_flat_n;
extern "C" uintptr_t nx_fn_flat_host;

namespace {

using cu8 = const volatile uint8_t;
template <class T> inline T gld(uint64_t a) { T v; memcpy(&v, reinterpret_cast<const void*>(a), sizeof v); return v; }
template <class T> inline void gst(uint64_t a, T v) { memcpy(reinterpret_cast<void*>(a), &v, sizeof v); }

constexpr uint64_t kCullTypeKey = fefw_build::kCullTypeKey;      // the game's static culler type key (pointer) and, 16 bytes on, its init guard
constexpr uint64_t kCullTypeGuard = fefw_build::kCullTypeGuard;
constexpr uint64_t kCullPartsMin = fefw_build::kCullPartsMin;     // float: the half-extent below which an object skips part selection
constexpr uint64_t kPickParts = fefw_build::kPickParts;        // part selection (records, part count), lifted
constexpr uint64_t kZeroFill = fefw_build::kZeroFill;         // the game's memset

inline void guest_call(Ctx* c, uint64_t fn) {
    c->x[8] = fn;
    const uint64_t d = fn - 0x7100000000ull, i = d >> 2 | d << 62;   // a misaligned address lands out of range
    if (i < __atomic_load_n(&nx_fn_flat_n, __ATOMIC_ACQUIRE)) {
        if (const uint32_t off = nx_fn_flat[i]) {
            reinterpret_cast<void (*)(Ctx*)>(nx_fn_flat_host + off)(c);
            return;
        }
    }
    call_indirect(c, fn);
}
// obj's virtual function at byte offset `slot` of its table, with x0 = obj and x1 = arg (other registers as they are); returns x0.
inline uint64_t vcall(Ctx* c, uint64_t obj, uint64_t slot, uint64_t arg) {
    c->x[0] = obj;
    c->x[1] = arg;
    guest_call(c, gld<uint64_t>(gld<uint64_t>(obj) + slot));
    return c->x[0];
}
inline uint64_t vcall0(Ctx* c, uint64_t obj, uint64_t slot) {
    c->x[0] = obj;
    guest_call(c, gld<uint64_t>(gld<uint64_t>(obj) + slot));
    return c->x[0];
}

int cull_loops_mode() {
    static int mode = -1;
    int v = __atomic_load_n(&mode, __ATOMIC_RELAXED);
    if (v < 0) {
        const char* e = getenv("FEFW_HLE_CULL_LOOPS");
        v = e && e[0] == '0' ? 0 : 1;   // on by default (0.4.0); a value starting with 0 ("0 " from cmd too) = the lifted originals
        __atomic_store_n(&mode, v, __ATOMIC_RELAXED);
        if (v) fprintf(stderr, "fefw_hle: FEFW_HLE_CULL_LOOPS: native culling loops on\n");
    }
    return v;
}
inline bool cull_type_ready() { return __atomic_load_n(reinterpret_cast<cu8*>(kCullTypeGuard), __ATOMIC_ACQUIRE) & 1; }

// A culler entry (24 bytes: descriptor, -, culler) is left out when its descriptor has the special type and the target's flag allows it.
inline bool culler_left_out(uint64_t desc, uint64_t target) {
    return gld<uint64_t>(desc + 8) == gld<uint64_t>(gld<uint64_t>(kCullTypeKey) + 8) && !(gld<uint8_t>(target + 104) & 1);
}
inline bool culler_on(uint64_t culler) { return gld<uint8_t>(culler + 8) == 1; }

// One object of the visibility job: true when every enabled culler passes it. rec: the object's 32-byte record, flags in its first word
// (1: tested, 2: the owner's pre-test passed, 4: visible).
bool object_visible(Ctx* c, uint64_t scene, uint32_t index, uint64_t ctxp) {
    const uint64_t target = gld<uint64_t>(ctxp);
    if (!target || gld<uint8_t>(target + 32) != 1) return false;
    const uint64_t owner_rec = gld<uint64_t>(scene + 16) + uint64_t(index) * 32;
    gst<uint32_t>(owner_rec, gld<uint32_t>(owner_rec) | 1);
    if (!(vcall(c, gld<uint64_t>(scene), 88, gld<uint32_t>(gld<uint64_t>(ctxp) + 36)) & 1)) return false;
    gst<uint32_t>(owner_rec, gld<uint32_t>(owner_rec) | 2);
    const uint64_t list = vcall0(c, gld<uint64_t>(scene), 112);
    for (uint64_t e = gld<uint64_t>(list), end = gld<uint64_t>(list + 8); e != end; e += 24) {
        const uint64_t culler = gld<uint64_t>(e + 16);
        if (culler_left_out(gld<uint64_t>(e), gld<uint64_t>(ctxp)) || !culler_on(culler)) continue;
        if (!(vcall(c, culler, 24, gld<uint64_t>(ctxp) + 48) & 1)) return false;
    }
    gst<uint32_t>(owner_rec, gld<uint32_t>(owner_rec) | 4);
    return true;
}

// Large enough for part selection: the largest half-extent of its box (min at +48, max at +64), with the game's comparison order.
bool object_large(uint64_t obj) {
    float h[3];
    for (int i = 0; i < 3; ++i) h[i] = (gld<float>(obj + 64 + 4 * i) - gld<float>(obj + 48 + 4 * i)) * 0.5f;
    float m = h[0] < h[1] ? h[1] : h[0];
    m = m < h[2] ? h[2] : m;
    return !(m < gld<float>(kCullPartsMin));
}

void visibility_job(Ctx* c, uint64_t job, int32_t which, uint64_t n) {
    const uint64_t alloc = gld<uint64_t>(gld<uint64_t>(job + 8) + 2112);
    c->x[2] = 4;
    const uint64_t out = vcall(c, alloc, 16, n * 4);
    if (n) {
        c->x[0] = out;
        c->x[1] = 0;
        c->x[2] = n * 4;
        guest_call(c, kZeroFill);
    }
    const uint64_t slot = job + 48 + int64_t(which) * 16;
    gst<uint64_t>(slot, out);
    gst<uint64_t>(slot + 8, n);
    for (;;) {
        const int32_t first = int32_t(__atomic_fetch_add(reinterpret_cast<uint32_t*>(job + 20), 64u, __ATOMIC_SEQ_CST));
        if (first >= int32_t(n)) return;
        const int32_t stop = int32_t(uint32_t(first) + 64) < int32_t(n) ? int32_t(uint32_t(first) + 64) : int32_t(n);
        for (int64_t i = first; int32_t(i) != stop; ++i) {
            const uint64_t scene = gld<uint64_t>(job + 24), objs = gld<uint64_t>(job + 32);
            const uint64_t rec = gld<uint64_t>(scene + 16) + uint64_t(uint32_t(i)) * 32;
            const uint64_t keep = gld<uint64_t>(rec + 8);
            gst<uint32_t>(rec, 0);
            gst<uint64_t>(rec + 16, keep);
            const uint64_t ctxp = objs + uint64_t(i) * 16;
            c->x[2] = ctxp;
            uint32_t parts = 0;
            if (object_visible(c, gld<uint64_t>(job + 24), uint32_t(i), ctxp)) {
                const uint64_t obj = gld<uint64_t>(ctxp);
                const uint64_t count = (gld<uint64_t>(obj + 88) - gld<uint64_t>(obj + 80)) >> 5;
                if (int32_t(count) >= 2) {
                    const uint64_t recs = gld<uint64_t>(gld<uint64_t>(job + 24) + 16);
                    if ((gld<uint8_t>(obj + 104) & 2) || object_large(obj)) {
                        c->x[0] = recs + uint64_t(uint32_t(i)) * 32;
                        c->x[1] = uint32_t(count);
                        guest_call(c, kPickParts);
                        parts = uint32_t(count);
                    }
                }
            }
            gst<uint32_t>(gld<uint64_t>(slot) + uint64_t(i) * 4, parts);
        }
    }
}

uint32_t cull_range(Ctx* c, uint64_t scene, uint32_t index, uint64_t ctxp, int32_t first, int32_t end) {
    const uint64_t recs = gld<uint64_t>(scene + 16);
    const uint64_t list = vcall0(c, gld<uint64_t>(scene), 112);
    const uint64_t begin = gld<uint64_t>(list), stop = gld<uint64_t>(list + 8);
    if (begin == stop || first >= end) return 0;
    const uint64_t rec = recs + uint64_t(index) * 32;   // marks: bytes [rec+8, rec+16), one per object
    uint32_t marked = 0;
    for (uint64_t e = begin; e != stop; e += 24) {
        const uint64_t culler = gld<uint64_t>(e + 16);
        if (culler_left_out(gld<uint64_t>(e), gld<uint64_t>(ctxp))) continue;
        bool passed_any = false;
        for (int64_t i = first; int32_t(i) != end; ++i) {
            const uint64_t marks = gld<uint64_t>(rec + 8);
            if (marks != gld<uint64_t>(rec + 16) && gld<uint8_t>(marks + i) != 0) continue;
            if (culler_on(culler) && !(vcall(c, culler, 24, gld<uint64_t>(gld<uint64_t>(ctxp) + 80) + uint64_t(i) * 32) & 1)) {
                gst<uint8_t>(gld<uint64_t>(rec + 8) + i, 0xff);
                ++marked;
                continue;
            }
            passed_any = true;
        }
        if (!passed_any) break;
    }
    return marked;
}

}  // namespace

// x0 = the job, w1 = which result slot.
extern "C" void nx_hle_cull_visibility_job(Ctx* c, void (*orig)(Ctx*)) {
    const uint64_t job = c->x[0], n = gld<uint64_t>(c->x[0] + 40);
    if (!cull_loops_mode() || !cull_type_ready() || (n >> 62)) {
        orig(c);
        return;
    }
    visibility_job(c, job, int32_t(c->x[1]), n);
}
// x0 = the scene, w1 = its record index, x2 = the culling context, w3 / w4 = the object range; returns how many were marked.
extern "C" void nx_hle_cull_range(Ctx* c, void (*orig)(Ctx*)) {
    if (!cull_loops_mode() || !cull_type_ready()) {
        orig(c);
        return;
    }
    const uint32_t r = cull_range(c, c->x[0], uint32_t(c->x[1]), c->x[2], int32_t(c->x[3]), int32_t(c->x[4]));
    c->x[0] = r;
}

// ---- World object passes (FEFW_HLE_OBJECT_PASSES) -----------------------------------------------------------------------------------------
// Three per-frame passes over each world object (A: apply a pending state change, then update; B: second update; C: late update, then
// refresh the object's cached flags), written natively. Each pass calls one table slot of each of the object's components, after first
// deciding whether the object has anything to do: that decision walks up the parent chain, and the walk is where most of the passes' own
// time goes (main-thread profile, Dec 1 2026: about 2.6 % of the main thread's non-wait time in the three passes themselves). The
// components and the other game routines they call stay lifted and are called as before. FEFW_HLE_OBJECT_PASSES=0 turns it off (on
// by default since 0.4.0).
namespace {

// Object fields (byte offsets).
constexpr uint64_t kObjManager = 0x8, kObjActive = 0x120, kObjEnabled = 0x121, kObjDirty = 0x122, kObjAllActive = 0x123,
                   kObjLive = 0x124, kObjState = 0x12c, kObjWanted = 0x12d, kObjComponents = 0x248, kObjParent = 0x2e0;
// Per pass: its own component list (used when the byte after it is set), the component's skip byte, and the table slot called.
struct PassInfo { uint64_t list, use_list, skip, slot; };
constexpr PassInfo kPassA = {0x260, 0x278, 0x11, 4 * 8}, kPassB = {0x280, 0x298, 0x12, 5 * 8}, kPassC = {0x2c0, 0x2d8, 0x14, 7 * 8};
constexpr uint64_t kRemoveSlot = 9 * 8;                  // called on every component when the object is being removed
constexpr int kStateRunning = 2, kStateRemoving = 3;     // states 1 and 3 stop the parent chain

constexpr uint64_t kObjUpdateCommon = fefw_build::kObjUpdateCommon;   // the object's own update, run before its components in passes A and B
constexpr uint64_t kObjUpdateB = fefw_build::kObjUpdateB;        // pass B's extra step
constexpr uint64_t kObjQueueRemoval = fefw_build::kObjQueueRemoval;   // (manager, object)
constexpr uint64_t kRemovalLock = fefw_build::kRemovalLock, kLock = fefw_build::kLock, kUnlock = fefw_build::kUnlock;

int object_passes_mode() {
    static int mode = -1;
    int v = __atomic_load_n(&mode, __ATOMIC_RELAXED);
    if (v < 0) {
        const char* e = getenv("FEFW_HLE_OBJECT_PASSES");
        v = e && e[0] == '0' ? 0 : 1;   // on by default (0.4.0); a value starting with 0 ("0 " from cmd too) = the lifted originals
        __atomic_store_n(&mode, v, __ATOMIC_RELAXED);
        if (v) fprintf(stderr, "fefw_hle: FEFW_HLE_OBJECT_PASSES: native world object passes on\n");
    }
    return v;
}

inline uint8_t obj_byte(uint64_t o, uint64_t off) { return gld<uint8_t>(o + off); }
inline uint64_t obj_parent(uint64_t o) { return gld<uint64_t>(o + kObjParent); }

// Every ancestor enabled, active and in a state that lets the chain through.
bool ancestors_live(uint64_t o) {
    for (uint64_t p = obj_parent(o); p; p = obj_parent(p))
        if (obj_byte(p, kObjEnabled) != 1 || obj_byte(p, kObjActive) != 1 || (obj_byte(p, kObjState) & 0xfd) == 1) return false;
    return true;
}
bool ancestors_active(uint64_t o) {
    for (uint64_t p = obj_parent(o); p; p = obj_parent(p))
        if (!(obj_byte(p, kObjActive) & 1)) return false;
    return true;
}
uint8_t live_now(uint64_t o) {
    return obj_byte(o, kObjEnabled) == 1 && (obj_byte(o, kObjActive) & 1) && ancestors_live(o);
}
// Whether a pass has anything to do: a change is pending, the object became active since the last pass C, it is not simply running,
// or whether it is live differs from what pass C last recorded.
bool pass_has_work(uint64_t o) {
    if (obj_byte(o, kObjDirty) & 1) return true;
    if (!(obj_byte(o, kObjAllActive) & 1) && (obj_byte(o, kObjActive) != 1 || !ancestors_active(o))) return false;
    if (obj_byte(o, kObjState) != kStateRunning) return true;
    return obj_byte(o, kObjLive) != live_now(o);
}

void call_obj(Ctx* c, uint64_t fn, uint64_t a0) {
    c->x[0] = a0;
    guest_call(c, fn);
}
// One table slot of each component of a list; the list's end is read once, before the first call.
void each_component(Ctx* c, uint64_t list, uint64_t slot, uint64_t skip_off) {
    const uint64_t end = gld<uint64_t>(list + 8);
    for (uint64_t it = gld<uint64_t>(list); it != end; it += 8) {
        const uint64_t comp = gld<uint64_t>(it);
        if (skip_off && gld<uint8_t>(comp + skip_off)) continue;
        vcall0(c, comp, slot);
    }
}
void run_pass(Ctx* c, uint64_t o, const PassInfo& p) {
    each_component(c, obj_byte(o, p.use_list) ? o + p.list : o + kObjComponents, p.slot, p.skip);
}

void object_pass_a(Ctx* c, uint64_t o) {
    const uint8_t state = obj_byte(o, kObjState), wanted = obj_byte(o, kObjWanted);
    if (state != wanted) {
        const bool both_running = (state & 0xfe) == kStateRunning && (wanted & 0xfe) == kStateRunning;
        if (!both_running) gst<uint8_t>(o + kObjDirty, 1);
        gst<uint8_t>(o + kObjState, wanted);
        if (wanted == kStateRemoving) {
            call_obj(c, kObjUpdateCommon, o);
            each_component(c, o + kObjComponents, kRemoveSlot, 0);
            const uint64_t manager = gld<uint64_t>(o + kObjManager);
            call_obj(c, kLock, kRemovalLock);
            c->x[1] = o;
            call_obj(c, kObjQueueRemoval, manager);
            gst<uint8_t>(manager + 0x50, 1);
            call_obj(c, kUnlock, kRemovalLock);
            return;
        }
    }
    if (!pass_has_work(o)) return;
    call_obj(c, kObjUpdateCommon, o);
    run_pass(c, o, kPassA);
}

void object_pass_b(Ctx* c, uint64_t o) {
    if (!pass_has_work(o)) return;
    call_obj(c, kObjUpdateB, o);
    call_obj(c, kObjUpdateCommon, o);
    run_pass(c, o, kPassB);
}

void object_pass_c(Ctx* c, uint64_t o) {
    if (pass_has_work(o)) run_pass(c, o, kPassC);
    uint8_t live = 0, all_active = 0;
    if (obj_byte(o, kObjActive) == 1) {
        all_active = ancestors_active(o);
        gst<uint8_t>(o + kObjAllActive, all_active);
        live = obj_byte(o, kObjEnabled) == 1 && (obj_byte(o, kObjState) & 0xfd) != 1 && ancestors_live(o);
    } else {
        gst<uint8_t>(o + kObjAllActive, 0);
    }
    gst<uint8_t>(o + kObjLive, live);
    gst<uint8_t>(o + kObjDirty, 0);
}

}  // namespace

// x0 = the object.
extern "C" void nx_hle_object_pass_a(Ctx* c, void (*orig)(Ctx*)) {
    if (!object_passes_mode()) return orig(c);
    object_pass_a(c, c->x[0]);
}
extern "C" void nx_hle_object_pass_b(Ctx* c, void (*orig)(Ctx*)) {
    if (!object_passes_mode()) return orig(c);
    object_pass_b(c, c->x[0]);
}
extern "C" void nx_hle_object_pass_c(Ctx* c, void (*orig)(Ctx*)) {
    if (!object_passes_mode()) return orig(c);
    object_pass_c(c, c->x[0]);
}

// ---- PhysX AABB tree raycast (FEFW_HLE_PHYSX_RAYCAST) -------------------------------------------------------------------------------------
// The game's PhysX scene query walk of an AABB tree for a ray (PhysX 4.1 AABBTreeRaycast with RayAABBTest; the algorithm and the
// box test follow PhysX's own source, NVIDIA PhysX SDK, BSD-3-Clause: physx/source/geomutils/src/GuAABBTreeQuery.h and
// GuBVHTestsSIMD.h), written natively with SSE in the lane order and precision of the game's build: separate products and sums, fused
// where the game's code fuses them (cull_fma), the AArch64 rules for NaN in min and max. The per-hit callback stays lifted and is called
// as before. Main-thread profile (Dec 1 2026): about 1.2 % of the main thread's non-wait time in this walk. FEFW_HLE_PHYSX_RAYCAST=0
// turns it off (on by default since 0.4.0). Checked against the lifted function on 25,000 random trees (up to 3,000 boxes, chains deep enough to
// grow the stack, NaN and infinite coordinates and lengths, callbacks that stop the walk or shorten the ray, some onto a box's face),
// in each of the three ways the game code is built: every callback's arguments, the result, the final distance and every byte the
// walk can reach matched, and seven planted mistakes were each caught. The inflated walk (swept shapes): 15,000 trees in each mode,
// random inflations (zero, negative, NaN among them), the same checks, two more planted mistakes caught.
// The traversal stack lives in host memory; the game's keeps 256 entries inline and grows on the guest heap past that, which only a
// tree with more than 256 pending nodes reaches.
namespace {

int physx_switch(int* mode, const char* name, const char* what) {
    int v = __atomic_load_n(mode, __ATOMIC_RELAXED);
    if (v < 0) {
        const char* e = getenv(name);
        v = e && e[0] == '0' ? 0 : 1;   // on by default (0.4.0); a value starting with 0 ("0 " from cmd too) = the lifted originals
        __atomic_store_n(mode, v, __ATOMIC_RELAXED);
        if (v) fprintf(stderr, "fefw_hle: %s: native PhysX %s on\n", name, what);
    }
    return v;
}
int physx_raycast_mode() {
    static int mode = -1;
    return physx_switch(&mode, "FEFW_HLE_PHYSX_RAYCAST", "tree raycast");
}
// The inflated walk (swept shapes: movement and camera collision) has its own switch, so an A/B can tell the two apart.
int physx_sweep_mode() {
    static int mode = -1;
    return physx_switch(&mode, "FEFW_HLE_PHYSX_SWEEP", "tree walk for swept shapes");
}

inline __m128 v_fma(__m128 a, __m128 b, __m128 c) {   // a * b + c, fused as the game's FMLA (see cull_fma)
#if defined(__FMA__)
    return _mm_fmadd_ps(a, b, c);
#elif defined(NX_FAST_FMA)
    return _mm_add_ps(_mm_mul_ps(a, b), c);
#else
    alignas(16) float x[4], y[4], z[4];
    _mm_store_ps(x, a), _mm_store_ps(y, b), _mm_store_ps(z, c);
    for (int i = 0; i < 4; ++i) x[i] = fmaf(x[i], y[i], z[i]);
    return _mm_load_ps(x);
#endif
}
inline __m128 v_yzx(__m128 v) { return _mm_shuffle_ps(v, v, _MM_SHUFFLE(3, 0, 2, 1)); }
inline __m128 v_abs(__m128 v) { return _mm_andnot_ps(_mm_set1_ps(-0.0f), v); }
inline __m128 v_xyz0(const uint64_t a) {               // x, y, z of a 16-byte load, w = 0
    return _mm_and_ps(_mm_loadu_ps(reinterpret_cast<const float*>(a)), _mm_castsi128_ps(_mm_set_epi32(0, -1, -1, -1)));
}

// A ray against boxes given as centre and extents, both doubled (the ray's origin and direction are doubled to match).
struct RayBoxTest {
    __m128 org, dir, neg_dir_yzx, abs_dir, abs_dir_yzx, lo, hi, inflation = _mm_setzero_ps();   // inflation doubled, w = 0
    void set_reach(const float ext[3]) {               // the ray's bounding box: origin to `ext`
        alignas(16) float o[4], l[4] = {0, 0, 0, 0}, h[4] = {0, 0, 0, 0};
        _mm_store_ps(o, org);
        for (int i = 0; i < 3; ++i) l[i] = a64_min(o[i], ext[i]), h[i] = a64_max(o[i], ext[i]);
        lo = _mm_load_ps(l), hi = _mm_load_ps(h);
    }
    void set_distance(float d) {
        alignas(16) float o[4], v[4];
        _mm_store_ps(o, org), _mm_store_ps(v, dir);
        const float ext[3] = {cull_fma(v[0], d, o[0]), cull_fma(v[1], d, o[1]), cull_fma(v[2], d, o[2])};
        set_reach(ext);
    }
    // Box from its minimum and maximum corners (16-byte loads at mn and mx; only x, y, z are used); kInflate grows it by the
    // inflation first (the walk for a swept shape).
    template <bool kInflate>
    bool hits(uint64_t mn, uint64_t mx, __m128* centre = nullptr) const {
        const __m128 a = v_xyz0(mn), b = v_xyz0(mx);
        const __m128 c = _mm_add_ps(a, b), e = kInflate ? _mm_add_ps(inflation, _mm_sub_ps(b, a)) : _mm_sub_ps(b, a);
        if (centre) *centre = c;
        const __m128 off = _mm_sub_ps(org, c);
        const __m128 f = v_fma(off, neg_dir_yzx, _mm_mul_ps(dir, v_yzx(off)));
        const __m128 g = v_fma(abs_dir_yzx, e, _mm_mul_ps(abs_dir, v_yzx(e)));
        const __m128 m = _mm_and_ps(_mm_and_ps(_mm_cmpge_ps(_mm_add_ps(c, e), lo), _mm_cmpge_ps(hi, _mm_sub_ps(c, e))),
                                    _mm_cmpge_ps(g, v_abs(f)));
        return (_mm_movemask_ps(m) & 7) == 7;          // the w lane is 0 >= 0 throughout
    }
};

RayBoxTest ray_box_test(uint64_t origin, uint64_t direction, float max_dist) {
    RayBoxTest t;
    float o[3], d[3], ext[3];
    for (int i = 0; i < 3; ++i) {
        const float oi = gld<float>(origin + 4 * i), di = gld<float>(direction + 4 * i);
        o[i] = oi + oi, d[i] = di + di;
        // unbounded ray (FLT_MAX or more; a NaN length counts as bounded, as the game's "less than" on AArch64 flags):
        // the origin where the direction is 0, else as far as a float goes that way
        ext[i] = !(max_dist >= 3.40282347e38f) ? o[i] + d[i] * max_dist : d[i] == 0 ? o[i] : d[i] >= 0 ? 3.40282347e38f : -3.40282347e38f;
    }
    t.org = _mm_setr_ps(o[0], o[1], o[2], 0);
    t.dir = _mm_setr_ps(d[0], d[1], d[2], 0);
    t.neg_dir_yzx = _mm_xor_ps(_mm_set1_ps(-0.0f), _mm_setr_ps(d[1], d[2], d[0], 0));
    t.abs_dir = v_abs(t.dir);
    t.abs_dir_yzx = v_yzx(t.abs_dir);
    t.set_reach(ext);
    return t;
}

// Tree node: minimum (12 bytes), maximum (12), then data: bit 0 leaf; leaf: primitive count in bits 1-4, first index (into the tree's
// index list) from bit 5; inner: the first of its two consecutive children from bit 1.
constexpr uint64_t kNodeSize = 28;
inline uint32_t node_data(uint64_t n) { return gld<uint32_t>(n + 24); }

// x1 = the bounds holder (boxes at +0), x2 = the tree (nodes at +8, indices at +16), x3 = origin, x4 = unit direction, x5 = the
// distance (in, and out when a hit shortens it), x7 = the hit callback; returns 0 when the callback stopped the walk.
template <bool kInflate>
uint32_t physx_raycast(Ctx* c) {
    const uint64_t boxes = gld<uint64_t>(c->x[1]), tree = c->x[2], nodes = gld<uint64_t>(tree + 8);
    const uint64_t max_dist = c->x[5], callback = c->x[7];
    RayBoxTest test = ray_box_test(c->x[3], c->x[4], gld<float>(max_dist));
    if (kInflate) {   // x6: the inflation (x, y, z), doubled like the boxes
        const float ix = gld<float>(c->x[6]), iy = gld<float>(c->x[6] + 4), iz = gld<float>(c->x[6] + 8);
        test.inflation = _mm_setr_ps(ix + ix, iy + iy, iz + iz, 0);
    }

    uint64_t inline_stack[256];
    uint64_t* stack = inline_stack;
    size_t cap = 256, top = 0;
    uint64_t* heap = nullptr;
    auto push = [&](uint64_t n) {
        if (top == cap) {
            uint64_t* grown = static_cast<uint64_t*>(malloc(cap * 2 * sizeof(uint64_t)));
            if (!grown) {
                fprintf(stderr, "fefw_hle: PhysX raycast: out of memory for %zu pending tree nodes\n", cap * 2);
                abort();
            }
            memcpy(grown, stack, cap * sizeof(uint64_t));
            free(heap);
            stack = heap = grown, cap *= 2;
        }
        stack[top++] = n;
    };
    // The callback writes the hit distance through a pointer: a host slot (guest addresses are host addresses). The guest stack
    // pointer and x30 stay as the caller left them, so to the guest unwinder and backtraces the callback looks tail-called from the
    // caller, with no frame of ours in between.
    alignas(16) float slot_mem[4] = {};
    const uint64_t slot = reinterpret_cast<uint64_t>(&slot_mem[0]);
    uint32_t result = 1;

    push(nodes);
    while (top) {
        uint64_t node = stack[--top];
        if (!test.hits<kInflate>(node, node + 12)) continue;
        bool reached = true;
        while (!(node_data(node) & 1)) {
            const uint64_t kids = nodes + uint64_t(node_data(node) >> 1) * kNodeSize;
            __m128 c0, c1;
            const bool b0 = test.hits<kInflate>(kids, kids + 12, &c0);
            const bool b1 = test.hits<kInflate>(kids + kNodeSize, kids + kNodeSize + 12, &c1);
            if (b0 && b1) {   // both: go on with the nearer along the ray, keep the other for later
                alignas(16) float p[4];
                _mm_store_ps(p, _mm_mul_ps(_mm_sub_ps(c1, c0), test.dir));
                const bool second_farther = (p[0] + p[1]) + (p[2] + p[3]) > 0;
                push(kids + (second_farther ? kNodeSize : 0));
                node = kids + (second_farther ? 0 : kNodeSize);
            } else if (b0 || b1) {
                node = b0 ? kids : kids + kNodeSize;
            } else {
                reached = false;
                break;
            }
        }
        if (!reached) continue;
        const uint32_t data = node_data(node), count = (data >> 1) & 15;
        uint64_t prim = gld<uint64_t>(tree + 16) + uint64_t(data >> 5) * 4;
        for (uint32_t k = 0; k < count; ++k, prim += 4) {
            const uint32_t index = gld<uint32_t>(prim);
            if (count >= 2) {
                const uint64_t box = boxes + uint64_t(index) * 24;
                if (!test.hits<kInflate>(box, box + 12)) continue;
            }
            const float before = gld<float>(max_dist);
            gst<float>(slot, before);
            const uint64_t pcb = gld<uint64_t>(callback), extra = gld<uint64_t>(callback + 8);
            c->x[0] = pcb;
            c->x[1] = slot;
            c->x[2] = index;
            c->x[3] = gld<uint64_t>(extra + 24);
            c->x[4] = gld<uint64_t>(extra + 32);
            guest_call(c, gld<uint64_t>(gld<uint64_t>(pcb) + 16));
            if (!(c->x[0] & 1)) {
                result = 0;
                goto done;
            }
            const float hit = gld<float>(slot);
            if (hit < before) {
                gst<float>(max_dist, hit);
                test.set_distance(hit);
            }
        }
    }
done:
    free(heap);
    return result;
}

}  // namespace

extern "C" void nx_hle_physx_raycast(Ctx* c, void (*orig)(Ctx*)) {
    if (!physx_raycast_mode()) return orig(c);
    c->x[0] = physx_raycast<false>(c);
}
// The same walk for a swept shape: every box grown by the inflation at x6 (PhysX's AABBTreeRaycast<true>). FEFW_HLE_PHYSX_SWEEP=0
// turns it off (on by default since 0.4.0).
extern "C" void nx_hle_physx_raycast_inflated(Ctx* c, void (*orig)(Ctx*)) {
    if (!physx_sweep_mode()) return orig(c);
    c->x[0] = physx_raycast<true>(c);
}

// ---- nn::g3d per-bone axes (FEFW_HLE_G3D_BONES) ------------------------------------------------------------------------------------------
// A loop of nn::g3d (Nintendo's model library, linked into main, not the sdk module) that the main thread runs over every bone of a model each frame (about 1.1 % of its non-wait time in the profile of
// Dec 1 2026): for each bone whose weight is not near zero it copies the bone's flags and words to the output, takes two of the bone's
// axes, makes the third with a cross product and normalises them, and writes the 3 x 4 result. The game's build does the shuffles for
// the cross products with table lookups, which are slow in lifted code; this is our own scalar C++ with the same operations in the same
// order and precision (products and sums apart, fused where the game fuses them: cull_fma). Checked against the lifted function on
// 20,000 random bone sets (up to 40 bones; NaN, infinities, zero and parallel axes, weights at the threshold) in each of the three ways
// the game code is built: every byte written matched, except that where a result is NaN only its NaN bits may differ (x86 and AArch64
// choose NaN bits differently; a NaN stays a NaN); six planted mistakes were each caught. Microbenchmark (g++ -O2 -mfma, 40 bones):
// 118 ns a bone lifted, 6.5 ns native. FEFW_HLE_G3D_BONES=0 turns it off (on by default since 0.4.0).
namespace {

int g3d_bones_mode() {
    static int mode = -1;
    int v = __atomic_load_n(&mode, __ATOMIC_RELAXED);
    if (v < 0) {
        const char* e = getenv("FEFW_HLE_G3D_BONES");
        v = e && e[0] == '0' ? 0 : 1;   // on by default (0.4.0); a value starting with 0 ("0 " from cmd too) = the lifted originals
        __atomic_store_n(&mode, v, __ATOMIC_RELAXED);
        if (v) fprintf(stderr, "fefw_hle: FEFW_HLE_G3D_BONES: native g3d bone axes on\n");
    }
    return v;
}

// x0 = the model's bone set (count u16 at +10, bones of 80 bytes at [+0]), x1 = the output (96 bytes a bone).
// Bone: +0 16 bytes and +16 16 bytes copied out, +32 and +48 two axes (x, y, z, w), +64 flags, +68 weight.
// Output: +0 flags (bits 23-27 from the bone's, inverted), +16 the bone's first 16 bytes, +32 / +48 / +64 three rows
// (third axis, second axis normalised, cross product normalised; w = 0), +80 the bone's second 16 bytes with w = 0.
void g3d_bone_axes(Ctx* c) {
    const uint64_t set = c->x[0];
    uint64_t bone = gld<uint64_t>(set), out = c->x[1];
    for (uint32_t i = 0; i < gld<uint16_t>(set + 10); ++i, bone += 80, out += 96) {   // the count is read each time, as the original does
        if (fabsf(gld<float>(bone + 68)) < 0.001f) continue;
        const uint32_t flags = gld<uint32_t>(bone + 64);
        gst<uint32_t>(out, ((gld<uint32_t>(out) & ~0x0f800000u) | (flags & 0x0f800000u)) ^ 0x0f800000u);
        gst<uint64_t>(out + 24, gld<uint64_t>(bone + 8));
        gst<uint64_t>(out + 16, gld<uint64_t>(bone));
        gst<uint64_t>(out + 80, gld<uint64_t>(bone + 16));
        gst<uint64_t>(out + 88, gld<uint64_t>(bone + 24));
        float a[4], b[4];
        for (int k = 0; k < 4; ++k) a[k] = gld<float>(bone + 32 + 4 * k), b[k] = gld<float>(bone + 48 + 4 * k);
        const float bb[4] = {b[0] * b[0], b[1] * b[1], b[2] * b[2], b[3] * b[3]};
        const float len2_b = (bb[2] + bb[0]) + (bb[3] + bb[1]);
        if (len2_b == 0.0f) continue;
        // a x b, and in w the rounding left over from a.w * b.w (the game computes all four lanes the same way)
        const float x[4] = {cull_fma(-b[1], a[2], a[1] * b[2]), cull_fma(-b[2], a[0], a[2] * b[0]), cull_fma(-b[0], a[1], a[0] * b[1]),
                            cull_fma(-b[3], a[3], a[3] * b[3])};
        const float xx[4] = {x[0] * x[0], x[1] * x[1], x[2] * x[2], x[3] * x[3]};
        const float len2_x = (xx[2] + xx[0]) + (xx[3] + xx[1]);
        if (len2_x == 0.0f) continue;
        const float inv_b = 1.0f / cull_sqrt(len2_b), inv_x = 1.0f / cull_sqrt(len2_x);
        const float nb[3] = {b[0] * inv_b, b[1] * inv_b, b[2] * inv_b}, nx[3] = {x[0] * inv_x, x[1] * inv_x, x[2] * inv_x};
        const float t[3] = {cull_fma(-nx[1], nb[2], nb[1] * nx[2]), cull_fma(-nx[2], nb[0], nb[2] * nx[0]),
                            cull_fma(-nx[0], nb[1], nb[0] * nx[1])};
        for (int r = 0; r < 3; ++r) {
            gst<float>(out + 32 + 16 * r, t[r]);
            gst<float>(out + 36 + 16 * r, nb[r]);
            gst<float>(out + 40 + 16 * r, nx[r]);
            gst<uint32_t>(out + 44 + 16 * r, 0);
        }
        gst<uint32_t>(out + 92, 0);
    }
}

}  // namespace

extern "C" void nx_hle_g3d_bone_axes(Ctx* c, void (*orig)(Ctx*)) {
    if (!g3d_bones_mode()) return orig(c);
    g3d_bone_axes(c);
}

// ---- LOD level pick (FEFW_HLE_LOD_PICK) ---------------------------------------------------------------------------------------------------
// The game's per-group LOD update, which the main thread runs over every LOD group each frame, alone or from a parallel-for job (about
// 0.75 % of its non-wait time in the profile of Dec 1 2026). For one group it grows the group's box from its parts (or sets it from the
// model's own extent), then for each LOD user picks a level: in screen mode it projects the box's eight corners, takes the height they
// cover on screen and walks the model's size thresholds; in distance mode it walks distance thresholds from the camera to the box. It
// writes the level, and whether it changed, to each user's state. Lifted, the eight projections and divisions go through the scalar
// helpers one lane at a time; this is our own C++ with the same operations in the same order and precision (fused where the game fuses
// them: cull_fma) and AArch64's comparison rules for NaN (a64_min / a64_max, and the conditions written out below). The game aborts on a
// model mode or state mode it does not know: such a group goes to the game's own code before anything is written. Checked against the lifted function on 30,000 random groups
// (parts, both modes, NaN, infinities and w = 0 corners, thresholds equal to the size or distance) in each of the three ways the game
// code is built (with flag bytes and unknown modes too): every byte written matched, except NaN bits, and the groups the game aborts on
// went to the game in both; 16 planted mistakes were each caught. Microbenchmark (g++ -O2 -mfma,
// 4 parts, 3 users): 85 -> 31 ns a group in screen mode, 2.6x in distance mode. FEFW_HLE_LOD_PICK=0 turns it off (on by default since 0.4.1).
namespace {

int lod_pick_mode() {
    static int mode = -1;
    int v = __atomic_load_n(&mode, __ATOMIC_RELAXED);
    if (v < 0) {
        const char* e = getenv("FEFW_HLE_LOD_PICK");
        v = e && e[0] == '0' ? 0 : 1;   // on by default (0.4.1); a value starting with 0 ("0 " from cmd too) = the lifted original
        __atomic_store_n(&mode, v, __ATOMIC_RELAXED);
        if (!v) fprintf(stderr, "fefw_hle: FEFW_HLE_LOD_PICK=0: lifted LOD level pick\n");
    }
    return v;
}

constexpr uint64_t kLodModels = fefw_build::kLodModels;   // the address of the pointer to the models' LOD records (112 bytes each)

[[noreturn]] void lod_unknown(const char* what, uint32_t v) {
    fprintf(stderr, "fefw_hle: LOD level pick: unknown %s %u (the game aborts here too)\n", what, v);
    fflush(stderr);
    abort();
}

// The camera record the manager uses: the first of its two pointers that is set.
inline uint64_t lod_camera(uint64_t mgr) {
    const uint64_t a = gld<uint64_t>(mgr + 16616);
    return a ? a : gld<uint64_t>(mgr + 16632);
}

struct LodBox { __m128 mn, mx; };

// AArch64 FMIN / FMAX on four lanes (see a64_min / a64_max): -0 below +0; the default NaN (0x7fc00000) if either is NaN (the game
// keeps an input NaN's payload, so only the bits of a NaN may differ).
inline __m128 v_nan_to_default(__m128 r, __m128 a, __m128 b) {
    const __m128 nan = _mm_cmpunord_ps(a, b);
    return _mm_or_ps(_mm_andnot_ps(nan, r), _mm_and_ps(nan, _mm_castsi128_ps(_mm_set1_epi32(0x7fc00000))));
}
inline __m128 v_a64_min(__m128 a, __m128 b) { return v_nan_to_default(_mm_or_ps(_mm_min_ps(a, b), _mm_min_ps(b, a)), a, b); }
inline __m128 v_a64_max(__m128 a, __m128 b) { return v_nan_to_default(_mm_and_ps(_mm_max_ps(a, b), _mm_max_ps(b, a)), a, b); }
inline float lane(__m128 v, int i) { alignas(16) float f[4]; _mm_store_ps(f, v); return f[i]; }

// Screen height of the box, as the game measures it: each corner through the four columns c[0..3] (x, y, z, 1), y / w, the spread of
// those over all eight corners, halved and clamped to [0, 1]. The four corners of a face go in the four lanes.
float lod_screen_size(const LodBox& b, const __m128 c[4]) {
    alignas(16) float mn[4], mx[4], cy[4], cw[4];
    _mm_store_ps(mn, b.mn), _mm_store_ps(mx, b.mx);
    for (int k = 0; k < 4; ++k) cy[k] = lane(c[k], 1), cw[k] = lane(c[k], 3);
    const __m128 x = _mm_setr_ps(mx[0], mn[0], mn[0], mx[0]), y = _mm_setr_ps(mx[1], mx[1], mn[1], mn[1]);
    const __m128 part_y = v_fma(_mm_set1_ps(cy[1]), y, _mm_mul_ps(_mm_set1_ps(cy[0]), x));
    const __m128 part_w = v_fma(_mm_set1_ps(cw[1]), y, _mm_mul_ps(_mm_set1_ps(cw[0]), x));
    const __m128 one = _mm_set1_ps(1.0f);
    alignas(16) float sy[8];
    for (int f = 0; f < 2; ++f) {
        const __m128 z = _mm_set1_ps(f ? mx[2] : mn[2]);
        const __m128 yy = v_fma(_mm_set1_ps(cy[3]), one, v_fma(_mm_set1_ps(cy[2]), z, part_y));
        const __m128 ww = v_fma(_mm_set1_ps(cw[3]), one, v_fma(_mm_set1_ps(cw[2]), z, part_w));
        _mm_store_ps(sy + 4 * f, _mm_mul_ps(_mm_div_ps(one, ww), yy));
    }
    float lo = sy[0] > FLT_MAX ? FLT_MAX : sy[0], hi = sy[0] < -FLT_MAX ? -FLT_MAX : sy[0];
    for (int k = 1; k < 8; ++k) {   // FCSEL on MI: false for NaN, which then wins
        const float v = sy[k];
        lo = lo < v ? lo : v, hi = v < hi ? hi : v;
    }
    const float s = fabsf(hi - lo) * 0.5f;
    const float t = s > 1.0f ? 1.0f : s;
    return s < 0.0f ? 0.0f : t;
}

// Distance from the point p to the box (0 inside), all four lanes as the game sums them.
float lod_distance(const LodBox& b, uint64_t p) {
    const __m128 center = _mm_mul_ps(_mm_add_ps(b.mx, b.mn), _mm_set1_ps(0.5f)), half = _mm_sub_ps(b.mx, center);
    const __m128 e = _mm_sub_ps(v_a64_max(v_abs(_mm_sub_ps(_mm_loadu_ps(reinterpret_cast<const float*>(p)), center)), half), half);
    alignas(16) float d[4];
    _mm_store_ps(d, _mm_mul_ps(e, e));
    return cull_sqrt((d[2] + d[0]) + (d[3] + d[1]));
}

inline __m128 lod_load4(uint64_t a) { return _mm_loadu_ps(reinterpret_cast<const float*>(a)); }
inline void lod_store4(uint64_t a, __m128 v) { _mm_storeu_ps(reinterpret_cast<float*>(a), v); }

// Writes level lvl to a user's state (current at +0, new at +4, state at +8: 1 settled, 2 changing).
inline void lod_set_state(uint64_t st, uint32_t mode, uint32_t lvl, bool immediate) {
    if (immediate || mode == 0) {
        gst<uint32_t>(st, lvl), gst<uint32_t>(st + 4, lvl), gst<uint32_t>(st + 8, 1);
        return;
    }
    const uint32_t cur = gld<uint32_t>(st);
    gst<uint32_t>(st + 4, lvl);
    if (mode == 1) {
        if (cur != lvl) gst<uint32_t>(st + 8, 2);
    } else if (mode == 2) {
        if (cur == lvl) gst<uint32_t>(st + 8, 1);
    } else {
        lod_unknown("state mode", mode);
    }
}

inline bool lod_state_skipped(uint64_t st) {
    return (gld<uint8_t>(st + 20) & 1) || (gld<uint8_t>(st + 21) & 1) || (gld<uint8_t>(st + 22) & 1) || gld<uint32_t>(st + 8) == 3;
}

// True when the game would abort on this group: a model mode other than 0 / 1 (screen / distance) reached by a user, or a state mode
// other than 0..3 that is not written immediately. Checked before anything is written, so the caller can hand the call to the game.
bool lod_would_abort(uint64_t self, uint64_t cam, uint64_t grp, uint64_t mdl) {
    const bool immediate = gld<uint8_t>(cam + 58) != 1 || gld<uint8_t>(mdl + 97) != 1;
    const uint64_t states = gld<uint64_t>(grp + 192);
    const bool bad_kind = gld<uint32_t>(mdl + 32) > 1;
    for (uint64_t u = gld<uint64_t>(self + 104), e = gld<uint64_t>(self + 112); u != e; u += 96) {
        const uint64_t st = states + static_cast<int64_t>(gld<int32_t>(u + 80)) * 24;
        if (lod_state_skipped(st)) continue;
        if (bad_kind && gld<uint8_t>(lod_camera(gld<uint64_t>(self)) + 56) == 1) return true;
        if (!immediate && gld<uint32_t>(st + 8) > 3) return true;
    }
    for (uint64_t p = gld<uint64_t>(self + 128), e = gld<uint64_t>(self + 136); p != e; p += 8) {
        const uint64_t st = states + static_cast<int64_t>(gld<int32_t>(p + 4)) * 24;
        if (!lod_state_skipped(st) && !immediate && gld<uint32_t>(st + 8) > 3) return true;
    }
    return false;
}

// x0 = the LOD manager, x1 = the group's index (groups of 224 bytes at [x0 + 56]).
// Group: +0 up to four parts of 32 bytes (handle, then a range of s32 sub-box indices), +128 part count, +144 / +160 box min / max,
// +176 model index, +180 camera slot, +184..186 flags (+185 cleared on return), +192 user states (24 bytes each).
// Manager: +104 / +112 LOD users (96 bytes: 4 x 4 projection at +0, point at +64, state index at +80), +128 / +136 pairs of state
// indices (s32 source, s32 target) that copy a level, +8 the parts' handle table.
void lod_pick(Ctx* c, void (*orig)(Ctx*)) {
    const uint64_t self = c->x[0];
    const uint64_t cam = lod_camera(gld<uint64_t>(self));
    const uint64_t grp = gld<uint64_t>(self + 56) + c->x[1] * 224;
    if (gld<uint8_t>(grp + 185) == 1 && !(gld<uint8_t>(grp + 186) & 1) && gld<uint8_t>(grp + 184) == 1) {
        const uint64_t models = gld<uint64_t>(kLodModels);
        const uint64_t mdl = gld<uint64_t>(models) + static_cast<int64_t>(gld<int32_t>(grp + 176)) * 112;
        if (lod_would_abort(self, cam, grp, mdl)) return orig(c);   // nothing written yet: the game's own code aborts its way
        const __m128 ext = lod_load4(mdl + 80);
        const bool from_model = gld<uint8_t>(mdl + 96) & 1;
        LodBox box = {_mm_setr_ps(FLT_MAX, FLT_MAX, FLT_MAX, 0.0f), _mm_setr_ps(-FLT_MAX, -FLT_MAX, -FLT_MAX, 0.0f)};
        auto grow = [&](uint64_t mn, uint64_t mx) {
            box.mn = v_a64_min(box.mn, lod_load4(mn));
            box.mx = v_a64_max(box.mx, lod_load4(mx));
        };
        const uint64_t parts = gld<uint64_t>(grp + 128);
        for (uint64_t i = 0; i < parts; ++i) {
            const uint64_t part = grp + (i << 5), handles = gld<uint64_t>(self + 8), key = gld<uint64_t>(part);
            uint64_t obj = 0;
            if (gld<uint16_t>(handles + 50) == static_cast<uint16_t>(key >> 48)) {
                const uint64_t slot = gld<uint64_t>(handles + 88) + (static_cast<uint64_t>(static_cast<uint32_t>(key)) << 4);
                if (gld<uint16_t>(slot + 8) == static_cast<uint16_t>(key >> 32)) obj = gld<uint64_t>(slot);
            }
            uint64_t p = gld<uint64_t>(part + 8);
            const uint64_t end = gld<uint64_t>(part + 16);
            if (p == end) {
                grow(obj + 48, obj + 64);
            } else {
                do {
                    const uint64_t sub = gld<uint64_t>(obj + 80) + static_cast<int64_t>(gld<int32_t>(p)) * 32;
                    p += 4;
                    grow(sub, sub + 16);
                } while (p != end);
            }
        }
        if (from_model) {
            const __m128 center = _mm_mul_ps(_mm_add_ps(box.mx, box.mn), _mm_set1_ps(0.5f)), half = _mm_mul_ps(ext, _mm_set1_ps(0.5f));
            box = {_mm_sub_ps(center, half), _mm_add_ps(half, center)};
        }
        lod_store4(grp + 144, box.mn), lod_store4(grp + 160, box.mx);

        const bool immediate = gld<uint8_t>(cam + 58) != 1 || gld<uint8_t>(mdl + 97) != 1;
        const uint64_t users_end = gld<uint64_t>(self + 112);
        for (uint64_t u = gld<uint64_t>(self + 104); u != users_end; u += 96) {
            const uint64_t st = gld<uint64_t>(grp + 192) + static_cast<int64_t>(gld<int32_t>(u + 80)) * 24;
            if (lod_state_skipped(st)) continue;
            const uint32_t mode = gld<uint32_t>(st + 8);
            const uint64_t cam2 = lod_camera(gld<uint64_t>(self));
            int32_t lvl = 0;
            if (gld<uint8_t>(cam2 + 56) == 1) {
                const uint64_t slot = cam2 + static_cast<int64_t>(gld<int32_t>(grp + 180)) * 12;
                const float scale = gld<float>(cam2 + 64) * gld<float>(slot + 76);
                const int32_t levels = gld<int32_t>(mdl + 64), start = gld<int32_t>(slot + 68);
                const int32_t cap = levels < gld<int32_t>(slot + 72) ? levels : gld<int32_t>(slot + 72);
                const int32_t top = start > cap ? start : cap;
                uint64_t thr = mdl + 36 + (static_cast<uint64_t>(static_cast<int64_t>(start)) << 2);
                const uint32_t kind = gld<uint32_t>(mdl + 32);
                bool found = false;
                uint32_t l = static_cast<uint32_t>(start) - 1;
                if (kind == 1) {
                    const float dist = lod_distance(box, u + 64);
                    for (int64_t n = static_cast<int64_t>(top) - start; n; --n, thr += 4) {
                        ++l;
                        if (dist <= scale * gld<float>(thr)) { found = true; break; }   // the game goes on while HI: also for NaN
                    }
                    if (!found) l = static_cast<uint32_t>(top);
                    lvl = static_cast<int32_t>(l);
                    if (!(lvl < levels)) lvl = gld<uint8_t>(cam2 + 57) != 0 ? -2 : levels - 1;
                } else if (kind == 0) {
                    __m128 cols[4];
                    for (int k = 0; k < 4; ++k) cols[k] = lod_load4(u + 16 * k);
                    const float size = lod_screen_size(box, cols), inv = 1.0f / scale;
                    for (int64_t n = static_cast<int64_t>(top) - start; n; --n, thr += 4) {
                        ++l;
                        if (size >= inv * gld<float>(thr)) { found = true; break; }   // the game goes on while LT: also for NaN
                    }
                    if (!found) l = static_cast<uint32_t>(top);
                    lvl = static_cast<int32_t>(l);
                    if (!(lvl < levels)) {
                        lvl = levels - 1;
                        if (gld<uint8_t>(cam2 + 57) == 1) {
                            const float far = gld<float>(mdl + 68);
                            if (far <= 0.0f || far <= lod_distance(box, u + 64)) lvl = -2;
                        }
                    }
                } else {
                    lod_unknown("model mode", kind);
                }
            }
            lod_set_state(st, mode, static_cast<uint32_t>(lvl), immediate);
        }

        const uint64_t pairs_end = gld<uint64_t>(self + 136);
        for (uint64_t p = gld<uint64_t>(self + 128); p != pairs_end; p += 8) {
            const uint64_t states = gld<uint64_t>(grp + 192);
            const uint64_t st = states + static_cast<int64_t>(gld<int32_t>(p + 4)) * 24;
            if (lod_state_skipped(st)) continue;
            const uint32_t mode = gld<uint32_t>(st + 8);
            const uint32_t lvl = gld<uint32_t>(states + static_cast<int64_t>(gld<int32_t>(p)) * 24 + 4);
            lod_set_state(st, mode, lvl, immediate);
        }
    }
    gst<uint8_t>(grp + 185, 0);
}

}  // namespace

extern "C" void nx_hle_lod_pick(Ctx* c, void (*orig)(Ctx*)) {
    if (!lod_pick_mode()) return orig(c);
    lod_pick(c, orig);
}

// ---- nn::g3d per-bone rotation from Euler angles (FEFW_HLE_G3D_EULER) ---------------------------------------------------------------------
// Another nn::g3d loop that the worker threads run inside the per-frame object update job the main thread waits for (about 3.5 % of that
// job in the profile of Dec 1 2026): for each bone that has one, it copies the bone's scale and translation to the output and builds the
// 3 x 3 rotation rows from three Euler angles, with the library's own sine and cosine (range reduced to [-pi, pi], folded into
// [-pi/2, pi/2], then two polynomials whose coefficients it reads from the library's tables). The game's build does this four lanes at a
// time; lifted, each lane operation goes through the scalar helpers. This is our own C++ of the same operations in the same order and
// precision (fused where the game fuses them: v_fma). Checked against the lifted function on 20,000 random bone sets (up to 60 bones;
// angles at the fold points, exact zeros and multiples of 2 pi, huge, NaN and infinite; skipped and out-of-range indices; random coefficient tables) in each of the three
// ways the game code is built and with SSE4.1: every byte written matched, except that where a result is NaN only its NaN bits may
// differ; 10 planted mistakes were each caught (two more were equivalent rewrites). Microbenchmark (g++ -O2 -mfma, 60 bones): 102 ns a
// bone lifted, 6.9 ns native. FEFW_HLE_G3D_EULER=0 turns it off (on by default since 0.4.1).
namespace {

int g3d_euler_mode() {
    static int mode = -1;
    int v = __atomic_load_n(&mode, __ATOMIC_RELAXED);
    if (v < 0) {
        const char* e = getenv("FEFW_HLE_G3D_EULER");
        v = e && e[0] == '0' ? 0 : 1;   // on by default (0.4.1); a value starting with 0 ("0 " from cmd too) = the lifted original
        __atomic_store_n(&mode, v, __ATOMIC_RELAXED);
        if (!v) fprintf(stderr, "fefw_hle: FEFW_HLE_G3D_EULER=0: lifted g3d Euler rotation\n");
    }
    return v;
}

constexpr uint64_t kG3dCosTable = fefw_build::kG3dCosTable, kG3dSinTable = fefw_build::kG3dSinTable;   // addresses of the pointers to the two tables

// FRINTN on four lanes (to nearest, ties to even; NaN stays NaN).
inline __m128 v_rint(__m128 x) {
#if defined(__SSE4_1__)
    return _mm_round_ps(x, _MM_FROUND_TO_NEAREST_INT | _MM_FROUND_NO_EXC);
#else
    const __m128 sign = _mm_set1_ps(-0.0f), big = _mm_set1_ps(8388608.0f);
    const __m128 ax = _mm_andnot_ps(sign, x);
    const __m128 r = _mm_or_ps(_mm_sub_ps(_mm_add_ps(ax, big), big), _mm_and_ps(sign, x));
    return _mm_or_ps(_mm_and_ps(_mm_cmplt_ps(ax, big), r), _mm_andnot_ps(_mm_cmplt_ps(ax, big), x));   // |x| >= 2^23 and NaN: unchanged
#endif
}
inline __m128 v_sel(__m128 m, __m128 a, __m128 b) { return _mm_or_ps(_mm_and_ps(m, a), _mm_andnot_ps(m, b)); }

// x0 = the skeleton (bone count u16 at +100, indices u32 at [+88] with bit 31 = none, sources of 48 bytes at [+72]), x1 = the output
// (bones of 96 bytes at [+24]). Source: +0 flags (bits 23-27 used), +4 three floats copied to +16, +16 three copied to +80, +32 the angles.
void g3d_euler_rows(Ctx* c) {
    const uint64_t skel = c->x[0];
    const uint64_t n = static_cast<uint64_t>(gld<uint16_t>(skel + 100)) << 2;
    if (!n) return;
    const uint64_t ts = gld<uint64_t>(kG3dSinTable), tc = gld<uint64_t>(kG3dCosTable);
    float ks[5], kc[5];
    for (int k = 0; k < 5; ++k) ks[k] = gld<float>(ts + 4 * k), kc[k] = gld<float>(tc + 4 * k);
    const __m128 one = _mm_set1_ps(1.0f);
    const __m128 inv_2pi = _mm_castsi128_ps(_mm_set1_epi32(0x3e22f983)), neg_2pi = _mm_castsi128_ps(_mm_set1_epi32(static_cast<int>(0xc0c90fdbu)));
    const __m128 half_pi = _mm_castsi128_ps(_mm_set1_epi32(0x3fc90fdb)), pi = _mm_castsi128_ps(_mm_set1_epi32(0x40490fdb));
    const __m128 neg_half_pi = _mm_castsi128_ps(_mm_set1_epi32(static_cast<int>(0xbfc90fdbu)));
    const __m128 neg_pi = _mm_castsi128_ps(_mm_set1_epi32(static_cast<int>(0xc0490fdbu)));
    const uint64_t idx_base = gld<uint64_t>(skel + 88), out_base = gld<uint64_t>(c->x[1] + 24);
    uint64_t src = gld<uint64_t>(skel + 72);
    for (uint64_t off = 0; off != n; off += 4, src += 48) {
        uint32_t idx = gld<uint32_t>(idx_base + off);
        if (idx >> 31) continue;
        idx &= 0x7fff;
        if (idx == 0x7fff) continue;
        const uint64_t dst = out_base + static_cast<uint64_t>(idx) * 96;
        const uint32_t head = gld<uint32_t>(dst);
        const __m128 scale = _mm_setr_ps(gld<float>(src + 4), gld<float>(src + 8), gld<float>(src + 12), 0.0f);
        const __m128 trans = _mm_setr_ps(gld<float>(src + 16), gld<float>(src + 20), gld<float>(src + 24), 0.0f);
        const uint32_t flags = gld<uint32_t>(src);
        _mm_storeu_ps(reinterpret_cast<float*>(dst + 16), scale);
        gst<uint32_t>(dst, (head & ~0x0f800000u) | (flags & 0x0f800000u));
        _mm_storeu_ps(reinterpret_cast<float*>(dst + 80), trans);

        __m128 a = _mm_setr_ps(gld<float>(src + 32), gld<float>(src + 36), gld<float>(src + 40), 0.0f);
        a = v_fma(neg_2pi, v_rint(_mm_mul_ps(a, inv_2pi)), a);
        const __m128 over = _mm_cmpgt_ps(a, half_pi);
        a = v_sel(over, _mm_sub_ps(pi, a), a);
        const __m128 under = _mm_cmpgt_ps(neg_half_pi, a);
        a = v_sel(under, _mm_sub_ps(neg_pi, a), a);
        const __m128 keep_cos = _mm_andnot_ps(under, _mm_xor_ps(over, _mm_castsi128_ps(_mm_set1_epi32(-1))));
        const __m128 a2 = _mm_mul_ps(a, a);
        __m128 p = v_fma(a2, _mm_set1_ps(-ks[0]), _mm_set1_ps(ks[1]));
        p = v_fma(a2, p, _mm_set1_ps(-ks[2]));
        p = v_fma(a2, p, _mm_set1_ps(ks[3]));
        p = v_fma(a2, p, _mm_set1_ps(-ks[4]));
        p = v_fma(a2, p, one);
        const __m128 sn = _mm_mul_ps(a, p);
        __m128 q = v_fma(a2, _mm_set1_ps(-kc[0]), _mm_set1_ps(kc[1]));
        q = v_fma(a2, q, _mm_set1_ps(-kc[2]));
        q = v_fma(a2, q, _mm_set1_ps(kc[3]));
        q = v_fma(a2, q, _mm_set1_ps(-kc[4]));
        q = v_fma(a2, q, one);
        const __m128 cs = v_sel(keep_cos, q, _mm_xor_ps(q, _mm_set1_ps(-0.0f)));
        alignas(16) float s[4], co[4];
        _mm_store_ps(s, sn), _mm_store_ps(co, cs);
        const float sx = s[0], sy = s[1], sz = s[2], cx = co[0], cy = co[1], cz = co[2];
        const __m128 row0 = _mm_mul_ps(_mm_setr_ps(cy, cy, sy, 0.0f), _mm_setr_ps(cz, sz, -1.0f, 0.0f));
        const __m128 t = _mm_mul_ps(_mm_setr_ps(sy, sy, cy, 0.0f), _mm_setr_ps(cz, sz, 1.0f, 0.0f));
        const __m128 u = _mm_setr_ps(sz, cz, 0.0f, 0.0f);
        const __m128 row1 = _mm_add_ps(_mm_mul_ps(t, _mm_set1_ps(sx)), _mm_mul_ps(_mm_mul_ps(u, _mm_set1_ps(cx)), _mm_setr_ps(-1.0f, 1.0f, 0.0f, 0.0f)));
        const __m128 row2 = _mm_add_ps(_mm_mul_ps(t, _mm_set1_ps(cx)), _mm_mul_ps(_mm_mul_ps(u, _mm_set1_ps(sx)), _mm_setr_ps(1.0f, -1.0f, 0.0f, 0.0f)));
        _mm_storeu_ps(reinterpret_cast<float*>(dst + 32), row0);
        _mm_storeu_ps(reinterpret_cast<float*>(dst + 48), row1);
        _mm_storeu_ps(reinterpret_cast<float*>(dst + 64), row2);
    }
}

}  // namespace

extern "C" void nx_hle_g3d_euler_rows(Ctx* c, void (*orig)(Ctx*)) {
    if (!g3d_euler_mode()) return orig(c);
    g3d_euler_rows(c);
}

// ---- Small allocations: nn::mem::StandardAllocator ----------------------------------------------------------------------------------------
// The SDK's StandardAllocator::Allocate / Free / Reallocate / GetSizeOf, replaced in the sdk module itself (config.py inline_replace), so
// every caller, the game's and the SDK's own, reaches this code at the cost of a direct call. On by default since 0.4.0;
// FEFW_HLE_SMALL_ALLOC=0 turns it off (everything goes to the lifted original). Dec 7-8 2026: loads shorter on the desktop (4K, 5/side,
// total 6.57 -> 5.92 s, loads 2 and 9 ranges apart) and the laptop (16.6 -> 15.6 s), fps within noise on both; one laptop batch of
// Dec 3-4 had walking -5.5% in area 3. A 60-minute desktop session kept private bytes flat (13,163 -> 13,173 MB from 5 to 50 min).
// Requests of 64 bytes or less with alignment 16 or less are served from 16/32/48/64-byte slots; anything else, and any pointer that is
// not one of ours, goes to the lifted original unchanged. The freeze on the frame before a loading screen makes 8-12 million such calls
// (desktop, Dec 2 2026), and the runtime-side wrappers of the same idea ([memory] small_alloc)
// halved it but cost 2-3% walking fps in their thunk round trips, which this avoids.
// Each thread keeps free lists per size and trades batches of 256 with a central list, so a thread that frees what another allocated does
// not grow without bound (thread caches with batch transfer to a central free list, as in TCMalloc's design: idea only, no code taken).
// Slot memory comes from the runtime's kernel region (nx_small_chunk) in 4 MiB chunks cut into 64 KiB pages. A thread fills its page with
// slots of every size in allocation order, as the SDK's heap keeps them: slots of one size per page cost 2.5-2.8% walking fps (desktop,
// Dec 2 2026), likely from objects the game uses together no longer sitting together. A byte per 16 bytes of each page (host memory) holds
// the size of the slot that starts there and tells Free, Reallocate and GetSizeOf whether a pointer is ours. Slots are never given back to the game's
// heap; FEFW_HLE_SMALL_ALLOC_MB (default 256) caps them, after which small requests go to the original as before.
extern "C" void f_750015d330(Ctx* c);   // the sdk module's StandardAllocator::Allocate(size, alignment), as replaced below (lifted code)

namespace {

constexpr uint64_t kSaRegion = 0x7E00000000ull;      // the runtime's kernel region (runtime/include/nxrt/memory.h kKernelBase / kKernelSize)
constexpr uint64_t kSaRegionSize = 0x100000000ull;
constexpr uint64_t kSaPage = 64ull << 10;
constexpr uint64_t kSaChunk = 4ull << 20;
constexpr int kSaClasses = 4;                         // 16, 32, 48, 64 bytes
constexpr uint32_t kSaBatch = 256;
constexpr uint32_t kSaCacheMax = 2 * kSaBatch;

// Per 64 KiB page of ours: one byte per 16 bytes, the size of the slot that starts there (1..4: size / 16; 0: none). Null: not ours.
uint8_t* g_sa_meta[kSaRegionSize / kSaPage];
struct SaSlot { SaSlot* next; };
struct SaCentral {
    int lock = 0;
    SaSlot* head[kSaClasses] = {};
    uint64_t chunk_next = 0, chunk_end = 0, pages_bytes = 0;
} g_sa;
int g_sa_full = 0;                                    // sticky: the cap is reached or the runtime gave no chunk
int g_sa_on = -1;
uint64_t g_sa_cap = 0;

struct SaCache {
    SaSlot* head[kSaClasses];
    uint32_t n[kSaClasses];
    uint64_t bump, bump_end;                          // one page for every size: slots follow each other in allocation order
};
thread_local SaCache t_sa;                            // zero-initialised, no constructor

// The central lock gives the processor away while it waits, as the runtime's nn::os::LockBusyMutex does (kernel/busy_mutex.cpp): under the
// console core model several guest threads share pinned host processors at mapped priorities, so a pure spin that outranks the holder on
// the same processor starves it (desktop, Dec 3 2026: the main thread stalled 170-410 ms about once a second with a spin here).
#ifdef _WIN32
extern "C" __declspec(dllimport) int __stdcall SwitchToThread(void);
extern "C" __declspec(dllimport) void __stdcall Sleep(unsigned long ms);
inline void sa_yield() { SwitchToThread(); }
inline void sa_sleep_1ms() { Sleep(1); }
#else
extern "C" int sched_yield(void);
extern "C" int usleep(unsigned int us);
inline void sa_yield() { sched_yield(); }
inline void sa_sleep_1ms() { usleep(1000); }
#endif
void sa_lock() {
    for (uint32_t spins = 0;; spins++) {
        if (!__atomic_load_n(&g_sa.lock, __ATOMIC_RELAXED) && !__atomic_exchange_n(&g_sa.lock, 1, __ATOMIC_ACQUIRE)) return;
        if (spins < 64) _mm_pause();
        else if (spins < 20000) sa_yield();
        else sa_sleep_1ms();
    }
}
void sa_unlock() { __atomic_store_n(&g_sa.lock, 0, __ATOMIC_RELEASE); }

bool sa_enabled() {
    int v = __atomic_load_n(&g_sa_on, __ATOMIC_ACQUIRE);   // g_sa_cap is written before the release store below
    if (v < 0) {
        const char* e = getenv("FEFW_HLE_SMALL_ALLOC");
        v = e && e[0] == '0' ? 0 : 1;   // on by default (0.4.0); a value starting with 0 ("0 " from cmd too) = the SDK's allocator
        const char* m = getenv("FEFW_HLE_SMALL_ALLOC_MB");
        long mb = m ? strtol(m, nullptr, 10) : 256;
        if (mb < 16) mb = 16;
        g_sa_cap = static_cast<uint64_t>(mb) << 20;
        __atomic_store_n(&g_sa_on, v, __ATOMIC_RELEASE);
        if (v) fprintf(stderr, "fefw_hle: FEFW_HLE_SMALL_ALLOC: native small allocations on (cap %ld MiB)\n", mb);
        else fprintf(stderr, "fefw_hle: FEFW_HLE_SMALL_ALLOC=0: small allocations go to the SDK's allocator\n");
    }
    return v != 0;
}

inline uint64_t sa_slot_bytes(int cls) { return 16ull * static_cast<uint64_t>(cls + 1); }

inline bool sa_ours(uint64_t p, int* cls) {
    if (p - kSaRegion >= kSaRegionSize) return false;
    const uint8_t* meta = __atomic_load_n(&g_sa_meta[(p - kSaRegion) / kSaPage], __ATOMIC_ACQUIRE);
    if (!meta) return false;
    const uint8_t v = meta[(p & (kSaPage - 1)) >> 4];
    if (!v) return false;
    *cls = v - 1;
    return true;
}

// A new page for this thread's bump range (lock held).
bool sa_new_page_locked(SaCache& tc) {
    if (g_sa.pages_bytes + kSaPage > g_sa_cap) {
        __atomic_store_n(&g_sa_full, 1, __ATOMIC_RELAXED);
        fprintf(stderr, "fefw_hle: small allocations: the cap of %llu MiB is reached; small requests go to the SDK from now on\n",
                static_cast<unsigned long long>(g_sa_cap >> 20));
        return false;
    }
    if (g_sa.chunk_next == g_sa.chunk_end) {
        const uint64_t c = nx_small_chunk(kSaChunk);
        if (!c || c - kSaRegion >= kSaRegionSize || kSaRegionSize - (c - kSaRegion) < kSaChunk || (c & (kSaPage - 1))) {
            __atomic_store_n(&g_sa_full, 1, __ATOMIC_RELAXED);
            fprintf(stderr, "fefw_hle: small allocations: no memory from the runtime; small requests go to the SDK from now on\n");
            return false;
        }
        g_sa.chunk_next = c;
        g_sa.chunk_end = c + kSaChunk;
    }
    uint8_t* meta = static_cast<uint8_t*>(calloc(kSaPage / 16, 1));
    if (!meta) {
        __atomic_store_n(&g_sa_full, 1, __ATOMIC_RELAXED);
        return false;
    }
    const uint64_t pg = g_sa.chunk_next;
    g_sa.chunk_next += kSaPage;
    g_sa.pages_bytes += kSaPage;
    __atomic_store_n(&g_sa_meta[(pg - kSaRegion) / kSaPage], meta, __ATOMIC_RELEASE);
    tc.bump = pg;
    tc.bump_end = pg + kSaPage;
    return true;
}

uint64_t sa_alloc(int cls) {
    SaCache& tc = t_sa;
    if (SaSlot* s = tc.head[cls]) {
        tc.head[cls] = s->next;
        tc.n[cls]--;
        return reinterpret_cast<uint64_t>(s);
    }
    if (tc.bump + sa_slot_bytes(cls) > tc.bump_end) {   // the page's last bytes, too few for this size, stay unused
        if (__atomic_load_n(&g_sa_full, __ATOMIC_RELAXED) && !__atomic_load_n(&g_sa.head[cls], __ATOMIC_RELAXED))
            return 0;                                             // full and nothing freed to take: the original, without the lock
        sa_lock();
        if (SaSlot* h = g_sa.head[cls]) {                         // a batch freed by any thread
            SaSlot* t = h;
            uint32_t n = 1;
            while (n < kSaBatch && t->next) {
                t = t->next;
                n++;
            }
            g_sa.head[cls] = t->next;
            sa_unlock();
            t->next = nullptr;
            tc.head[cls] = h->next;
            tc.n[cls] = n - 1;
            return reinterpret_cast<uint64_t>(h);
        }
        const bool ok = !__atomic_load_n(&g_sa_full, __ATOMIC_RELAXED) && sa_new_page_locked(tc);
        sa_unlock();
        if (!ok) return 0;
    }
    const uint64_t p = tc.bump;
    tc.bump += sa_slot_bytes(cls);
    g_sa_meta[(p - kSaRegion) / kSaPage][(p & (kSaPage - 1)) >> 4] = static_cast<uint8_t>(cls + 1);   // this thread's page: no other writer
    return p;
}

void sa_free(uint64_t p, int cls) {
    SaCache& tc = t_sa;
    SaSlot* s = reinterpret_cast<SaSlot*>(p);
    s->next = tc.head[cls];
    tc.head[cls] = s;
    if (++tc.n[cls] <= kSaCacheMax) return;
    SaSlot* h = tc.head[cls];   // give the first kSaBatch back
    SaSlot* t = h;
    for (uint32_t i = 1; i < kSaBatch; i++) t = t->next;
    tc.head[cls] = t->next;
    tc.n[cls] -= kSaBatch;
    sa_lock();
    t->next = g_sa.head[cls];
    g_sa.head[cls] = h;
    sa_unlock();
}

// The size class of a request, or -1 for the original.
inline int sa_class(uint64_t size, uint64_t align) {
    if (size == 0 || size > 64 || align == 0 || align > 16 || (align & (align - 1))) return -1;
    return static_cast<int>((size - 1) >> 4);
}

constexpr uint64_t kSaMainBase = 0x7100000000ull;     // the game's own module (main): runtime/include/nxrt/memory.h kMainBase up to kRemoteBase
constexpr uint64_t kSaMainEnd = 0x7200000000ull;

// Allocate: x0 = this, x1 = size, x2 = alignment; returns x0. Only calls from the game's own code (the return address in x30 inside main)
// get slots, as the runtime wrappers of the imports did: an allocator the SDK keeps for itself may sit on a region it hands to a service or
// the GPU, where a block from elsewhere would be wrong. Free, Reallocate and GetSizeOf answer for slots whoever calls them.
inline void sa_allocate(Ctx* c, void (*orig)(Ctx*), uint64_t align) {
    const int cls = sa_enabled() && c->x[30] - kSaMainBase < kSaMainEnd - kSaMainBase ? sa_class(c->x[1], align) : -1;
    if (cls >= 0)
        if (const uint64_t p = sa_alloc(cls)) {
            c->x[0] = p;
            return;
        }
    orig(c);
}

}  // namespace

// nn::mem::StandardAllocator::Allocate(size_t, size_t alignment); Allocate(size_t) passes alignment 16 and branches here.
extern "C" void nx_hle_sa_allocate_aligned(Ctx* c, void (*orig)(Ctx*)) { sa_allocate(c, orig, c->x[2]); }
// nn::mem::StandardAllocator::Free(void*): x1 = the block. Slots are only ever handed out while the switch is on, so the page table
// answers even after it (it is read once).
extern "C" void nx_hle_sa_free(Ctx* c, void (*orig)(Ctx*)) {
    int cls;
    if (sa_ours(c->x[1], &cls)) {
        sa_free(c->x[1], cls);
        return;
    }
    orig(c);
}
// nn::mem::StandardAllocator::Reallocate(void*, size_t): x1 = the block, x2 = the new size; returns x0. For a slot: the same slot when
// the size still fits, nullptr and the slot freed for size 0 (as realloc), else a block from Allocate(size, 16) (f_750015d330, this
// replacement: the size is over 64, so the lifted original serves it) with the slot's bytes copied, and the slot freed; when that fails the
// slot stays valid and nullptr is returned.
extern "C" void nx_hle_sa_reallocate(Ctx* c, void (*orig)(Ctx*)) {
    int cls;
    const uint64_t p = c->x[1], size = c->x[2];
    if (!sa_ours(p, &cls)) {
        orig(c);
        return;
    }
    if (size == 0) {
        sa_free(p, cls);
        c->x[0] = 0;
        return;
    }
    if (size <= sa_slot_bytes(cls)) {
        c->x[0] = p;
        return;
    }
    c->x[1] = size;   // x0 is still the allocator
    c->x[2] = 16;
    f_750015d330(c);
    const uint64_t q = c->x[0];
    if (!q) return;
    memcpy(reinterpret_cast<void*>(q), reinterpret_cast<const void*>(p), sa_slot_bytes(cls));
    sa_free(p, cls);
}
// nn::mem::StandardAllocator::GetSizeOf(const void*) const: x1 = the block; returns x0.
extern "C" void nx_hle_sa_get_size_of(Ctx* c, void (*orig)(Ctx*)) {
    int cls;
    if (sa_ours(c->x[1], &cls)) {
        c->x[0] = sa_slot_bytes(cls);
        return;
    }
    orig(c);
}

// ---- The world job system's group jobs and joins (FEFW_HLE_JOB_GROUPS, FEFW_HLE_JOB_STATS) -------------------------------------------------
// The game updates its world components in groups: for each group the main thread waits until every Basic worker is parked again
// (JobContext::Drain), submits one job that all workers may join, and joins it (JobContext::Wait), running the job itself meanwhile.
// The job's callable (GroupCallable::Invoke) claims runs of components from a shared atomic cursor: the first run is count / (2 (W + 1))
// components (W = the worker count), and each thread halves its own run after each claim, down to one. A 4K profile (Dec 8 2026) found
// the main thread running most of that work itself in slow frames while the workers were mostly parked.
//
// FEFW_HLE_JOB_GROUPS (2 by default since 0.4.1; 0 = the lifted original): 1 = Invoke written natively with the same claims (every component's update is the same guest
// call, made in the same way), 2 = the same but every claim takes one component, so a worker that wakes late still finds work and one
// heavy component no longer drags a run of others with it. The components of a group are updated concurrently by design (any thread
// takes any run), but the original always updates each run's neighbours one after another on one thread (with count >= 2 (W + 1), for
// example, components 0 and 1 always share the first run); mode 2 can update such neighbours at the same time. A hidden dependency between
// neighbours would show as a picture or behaviour difference, so mode 2 needs its own screenshot check.
// FEFW_HLE_JOB_STATS (off by default; does nothing with FEFW_HLE_JOB_GROUPS=0): every 5 s job_stats.log (next to NXRT_LOG's file when set, else the working folder) gets one line: groups,
// components and time run by the main thread and by the workers, Drain and Wait time on the main thread, and (FEFW_HLE_JOB_STATS=2)
// the heaviest single component of each main-thread run. Drain and Wait keep the lifted originals; the switch only times them.
namespace {

int env_mode(const char* name, int* cache) {
    int v = __atomic_load_n(cache, __ATOMIC_RELAXED);
    if (v < 0) {
        const char* e = getenv(name);
        v = e && e[0] >= '0' && e[0] <= '9' ? e[0] - '0' : 0;   // off unless set
        __atomic_store_n(cache, v, __ATOMIC_RELAXED);
        if (v) fprintf(stderr, "fefw_hle: %s=%d\n", name, v);
    }
    return v;
}
int job_groups_mode() {   // 2 (one component per claim) by default since 0.4.1; a set value 0-9 wins, so 0 = the lifted original
    static int m = -1;
    int v = __atomic_load_n(&m, __ATOMIC_RELAXED);
    if (v < 0) {
        const char* e = getenv("FEFW_HLE_JOB_GROUPS");
        v = e && e[0] >= '0' && e[0] <= '9' ? e[0] - '0' : 2;
        __atomic_store_n(&m, v, __ATOMIC_RELAXED);
        if (v != 2) fprintf(stderr, "fefw_hle: FEFW_HLE_JOB_GROUPS=%d\n", v);
    }
    return v;
}
int job_stats_mode() { static int m = -1; return job_groups_mode() ? env_mode("FEFW_HLE_JOB_STATS", &m) : 0; }

constexpr uint64_t kJobContextRef = fefw_build::kJobContextRef;   // GOT slot holding the address of g_job_context (a pointer to the JobContext)

inline uint64_t now_ns() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

// Counters, summed over all threads (relaxed atomics) and reset at each log line.
struct JobStats {
    uint64_t main_invokes, main_comps, main_ns, main_max_comp_ns, main_heavy_runs;
    uint64_t worker_invokes, worker_empty, worker_comps, worker_ns;
    uint64_t drains, drain_ns, waits, wait_ns, wait_invoke_ns;
    uint64_t group_comps_hist[6];   // main invokes by group size: 1, 2-4, 5-16, 17-64, 65-256, more
};
JobStats g_js;
uint64_t g_js_since = 0;
thread_local uint64_t t_invoke_ns = 0;   // time this thread spent in Invoke (for the Wait split)
thread_local int t_in_wait = 0;          // > 0 while this thread is inside JobContext::Wait (statistics only)

inline void js_add(uint64_t& field, uint64_t v) { __atomic_fetch_add(&field, v, __ATOMIC_RELAXED); }
inline void js_max(uint64_t& field, uint64_t v) {
    uint64_t cur = __atomic_load_n(&field, __ATOMIC_RELAXED);
    while (v > cur && !__atomic_compare_exchange_n(&field, &cur, v, true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
}

// Any thread that calls Wait may write the next line: the one that moves g_js_since forward (compare-exchange) writes it, so the log
// keeps going whichever threads keep waiting.
void js_maybe_log(uint64_t t) {
    uint64_t since = __atomic_load_n(&g_js_since, __ATOMIC_ACQUIRE);
    if (!since) { __atomic_compare_exchange_n(&g_js_since, &since, t, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED); return; }
    if (t < since || t - since < 5000000000ull) return;
    if (!__atomic_compare_exchange_n(&g_js_since, &since, t, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) return;
    JobStats s;
    uint64_t* from = reinterpret_cast<uint64_t*>(&g_js);
    uint64_t* to = reinterpret_cast<uint64_t*>(&s);
    for (size_t i = 0; i < sizeof s / 8; ++i) to[i] = __atomic_exchange_n(&from[i], 0, __ATOMIC_RELAXED);   // no add lost between read and reset
    const double secs = double(t - since) / 1e9, ms = 1e-6;
    static char path[1024];
    if (!path[0]) {   // next to NXRT_LOG's file when it is set (test runs keep logs out of the run folder), else the working folder
        const char* e = getenv("NXRT_LOG");
        size_t dir = 0;
        if (e) for (size_t i = 0; e[i]; ++i) if (e[i] == '/' || e[i] == '\\') dir = i + 1;
        if (dir >= sizeof path - 16) dir = 0;
        if (dir) memcpy(path, e, dir);
        memcpy(path + dir, "job_stats.log", 14);
    }
    FILE* f = fopen(path, "a");
    if (!f) return;
    const uint64_t comps = s.main_comps + s.worker_comps;
    fprintf(f, "%.1f s: groups %.0f/s; components %.0f/s, main ran %.1f%%; main in groups %.2f ms/s, workers %.2f ms/s; worker joins %.0f/s "
               "(%.0f%% found nothing); main Drain %.0f/s %.2f ms/s; main Wait %.0f/s %.2f ms/s (%.2f running jobs); groups by size 1/2-4/5-16/"
               "17-64/65-256/more: %llu/%llu/%llu/%llu/%llu/%llu",
            secs, s.main_invokes / secs, comps / secs, comps ? 100.0 * s.main_comps / comps : 0.0, s.main_ns * ms / secs, s.worker_ns * ms / secs,
            s.worker_invokes / secs, s.worker_invokes ? 100.0 * s.worker_empty / s.worker_invokes : 0.0, s.drains / secs, s.drain_ns * ms / secs,
            s.waits / secs, s.wait_ns * ms / secs, s.wait_invoke_ns * ms / secs, (unsigned long long)s.group_comps_hist[0],
            (unsigned long long)s.group_comps_hist[1], (unsigned long long)s.group_comps_hist[2], (unsigned long long)s.group_comps_hist[3],
            (unsigned long long)s.group_comps_hist[4], (unsigned long long)s.group_comps_hist[5]);
    if (job_stats_mode() >= 2)
        fprintf(f, "; heaviest component %.3f ms; main runs whose heaviest component took over half the run %llu", s.main_max_comp_ns * ms,
                (unsigned long long)s.main_heavy_runs);
    fprintf(f, "\n");
    fclose(f);
}

// x0 = the callable (+8: the group's view: begin, end), x2 = &cursor. x1 is not read: it can be 0 on a worker and guest_call clobbers
// it (laptop, Dec 8: reading it after the loop crashed on a Basic worker). The statistics call a run "main" when it happens inside
// JobContext::Wait on this thread (t_in_wait, set by nx_hle_job_wait): the joining thread, in practice the main thread.
void job_group_invoke(Ctx* c, int mode, int stats) {
    const uint64_t callable = c->x[0], cursor = c->x[2];
    const uint64_t view = gld<uint64_t>(callable + 8);
    const int32_t count = int32_t(uint32_t((gld<uint64_t>(view + 8) - gld<uint64_t>(view)) >> 3));
    if (count < 1) return;
    const uint64_t ctx = gld<uint64_t>(gld<uint64_t>(kJobContextRef));
    const uint32_t div = (uint32_t((gld<uint64_t>(ctx + 2088) - gld<uint64_t>(ctx + 2080)) >> 2) & ~1u) + 2;
    int32_t chunk = mode == 2 ? 1 : int32_t(div) == 0 ? 0 : count / int32_t(div);   // sdiv: div is never 0 (it is at least 2)
    if (chunk < 1) chunk = 1;
    const uint64_t t0 = stats ? now_ns() : 0;
    uint64_t ran = 0, max_comp = 0;
    for (;;) {
        int32_t first = int32_t(__atomic_fetch_add(reinterpret_cast<uint32_t*>(cursor), uint32_t(chunk), __ATOMIC_SEQ_CST));
        if (first < count) {
            const int32_t limit = int32_t(uint32_t(first) + uint32_t(chunk)) < count ? int32_t(uint32_t(first) + uint32_t(chunk)) : count;
            do {
                const uint64_t comp = gld<uint64_t>(gld<uint64_t>(gld<uint64_t>(callable + 8)) + uint64_t(int64_t(first)) * 8);   // begin re-read, as the original
                const uint64_t tc = stats >= 2 ? now_ns() : 0;
                c->x[0] = comp;
                guest_call(c, gld<uint64_t>(gld<uint64_t>(comp) + 32));
                if (stats >= 2) { const uint64_t d = now_ns() - tc; if (d > max_comp) max_comp = d; }
                ++ran;
                ++first;
            } while (first < limit);
        }
        if (mode != 2) {
            chunk = int32_t(uint32_t(chunk) >> 1);
            if (chunk < 1) chunk = 1;
        }
        if (first >= count) break;
    }
    if (!stats) return;
    const uint64_t t1 = now_ns(), d = t1 - t0;
    t_invoke_ns += d;
    if (t_in_wait > 0) {
        js_add(g_js.main_invokes, 1);
        js_add(g_js.main_comps, ran);
        js_add(g_js.main_ns, d);
        const int b = count <= 1 ? 0 : count <= 4 ? 1 : count <= 16 ? 2 : count <= 64 ? 3 : count <= 256 ? 4 : 5;
        js_add(g_js.group_comps_hist[b], 1);
        if (stats >= 2) {
            js_max(g_js.main_max_comp_ns, max_comp);
            if (max_comp * 2 > d) js_add(g_js.main_heavy_runs, 1);
        }
    } else {
        js_add(g_js.worker_invokes, 1);
        if (!ran) js_add(g_js.worker_empty, 1);
        js_add(g_js.worker_comps, ran);
        js_add(g_js.worker_ns, d);
    }
}

}  // namespace

// fw::world GroupCallable::Invoke(callable, &worker, &cursor)
extern "C" void nx_hle_job_group_invoke(Ctx* c, void (*orig)(Ctx*)) {
    const int mode = job_groups_mode();
    if (!mode) {
        orig(c);
        return;
    }
    job_group_invoke(c, mode, job_stats_mode());
}
// fw::world JobContext::Drain(context): the lifted original, timed when FEFW_HLE_JOB_STATS is set
extern "C" void nx_hle_job_drain(Ctx* c, void (*orig)(Ctx*)) {
    if (!job_stats_mode()) {
        orig(c);
        return;
    }
    const uint64_t t0 = now_ns();
    orig(c);
    js_add(g_js.drains, 1);
    js_add(g_js.drain_ns, now_ns() - t0);
}
// fw::world JobContext::Wait(context, ticket): the lifted original, timed when FEFW_HLE_JOB_STATS is set; the main thread writes the log
extern "C" void nx_hle_job_wait(Ctx* c, void (*orig)(Ctx*)) {
    if (!job_stats_mode()) {
        orig(c);
        return;
    }
    const uint64_t t0 = now_ns(), inv0 = t_invoke_ns;
    ++t_in_wait;
    orig(c);
    --t_in_wait;
    const uint64_t t1 = now_ns();
    js_add(g_js.waits, 1);
    js_add(g_js.wait_ns, t1 - t0);
    js_add(g_js.wait_invoke_ns, t_invoke_ns - inv0);
    js_maybe_log(t1);
}

// ---- Positional audio: which renderer voice plays which 3D sound, and where (off by default) ----
// nn::atk's BasicSound::Update (main 0x7100280a00; one direct caller, the sound player's per-frame loop) is wrapped: the lifted original
// runs unchanged, then, when the runtime's [audio] positional is on, a wave, sequence or stream sound with a 3D actor reports each of its renderer
// voices (nn::audio VoiceInfo id and node id) with the sound's position in the listener's space. The runtime keeps the latest report
// per voice id (services/audio_native/positional.h); the renderer matches it against the voice's node id, which changes each time a
// voice slot is acquired, so a stale report is never used for another sound. Nothing here writes guest memory: the game's audio is the
// same with the switch on or off.
// The walk (this build of main; the nn::atk library linked into it), each field as the code that uses it reads it:
//   sound: vtable 0x7101fbced8 = WaveSound; +0x40 the ambient parameter callback (a Sound3DManager when its table's slot 2 is
//     0x7100277f50, Sound3DManager's ambient update), +0x58 the sound's own 3D parameters (position: 3 floats at +0);
//     its driver player at +0x250 (WaveSound's player getter, slot 8, adds 0x250).
//   manager: listener list at +0x28 (end) / +0x30 (first node; node +8 = next); the listener is node - 0x88, its matrix 4 x float4 at +0.
//     The listener-space position is col0 * x + col1 * y + col2 * z + col3, multiply then two fused multiply-adds then an add, as the
//     engine's pan step (0x71002776b0) computes it. The engine's pan reads atan2(x, -z): x is right, -z ahead.
//   player +0x168 the channel (0 when none) -> channel +0x190 the voice -> voice +0xc4 its channel count (1 or 2), +0x60 * c + 0x58 the
//     pooled nn::audio voice of channel c -> that +0x31 set while it holds a voice slot, +0x20 its nn::audio::VoiceType (one pointer:
//     the VoiceInfo) -> VoiceInfo +0x10 id (the renderer's voice slot), +0x14 node id.
// The camera: the listener's matrix may not follow the camera's tilt, so with each report the walk also sends the view direction of the
// camera the occlusion test (FEFW_HLE_CULL_SCREEN's occlusion box, the main view's coarse depth test) last ran with: its object holds a
// view-projection matrix at +0xb0 (four columns of four floats), whose w row (each column's fourth value) points along the camera's view
// in world space; an orthographic projection (w row 0, 0, 0) is skipped. It goes with how long ago the test last ran (a scene without
// it, a menu or a cutscene, then stops using it). The runtime turns the sounds by the difference in tilt.
// Sequence sounds (vtable 0x7101fbc3f0): player at +0x248 (slot 8 adds 0x248), its tracks at player +0x158 (16 pointers, 0 = unused),
//   each track's channels a list from track +0x260 (next at channel +0x198), a channel live while its +0xc1 is set, its voice at +0x190
//   as for a wave sound. Stream sounds (vtable 0x7101fbc848): player at +0x300 (slot 8 adds 0x300), channel count at player +0x470,
//   channel i's voice at player +0x488 + i * 0x1080 (at most 16). Each report says which kind of sound it came from.
// Guest memory read across threads (the sound player's thread reading the atk driver's
// pools, which are never unmapped) may be a frame old; the node id check covers a voice that was reused meanwhile.
extern "C" int nx_audio_pos3d_on(void);                                                   // fefw_rt.dll (runtime positional.cpp)
extern "C" void nx_audio_pos3d_put(uint32_t id, uint32_t node_id, float x, float y, float z, uint32_t kind);
extern "C" void nx_audio_pos3d_view(float cam_x, float cam_y, float cam_z, float lis_x, float lis_y, float lis_z, int32_t cam_age_ms);

namespace {

std::atomic<float> g_pos3d_cam[3] = {};   // the occlusion test's camera view direction (world space), 0, 0, 0 until one was seen
std::atomic<bool> g_pos3d_cam_seen{false};  // set by the occlusion test, taken by the sound reports (which time it)

// Called for every box the occlusion test checks (possibly from several job threads): it writes only when the camera changed, so the
// shared line is read, not bounced, while the view holds still.
void pos3d_camera_seen(uint64_t o) {
    static const int on = nx_audio_pos3d_on();
    if (!on) return;
    const float* m = reinterpret_cast<const float*>(o + 0xb0);
    const float f[3] = {m[3], m[7], m[11]};
    if (!(f[0] * f[0] + f[1] * f[1] + f[2] * f[2] > 1e-12f)) return;   // orthographic (or NaN): not a view we can hear from
    for (int k = 0; k < 3; k++)
        if (g_pos3d_cam[k].load(std::memory_order_relaxed) != f[k]) g_pos3d_cam[k].store(f[k], std::memory_order_relaxed);
    if (!g_pos3d_cam_seen.load(std::memory_order_relaxed)) g_pos3d_cam_seen.store(true, std::memory_order_relaxed);
}

// How long ago (ms) the occlusion test last ran with a camera, as the sound reports see it; -1 before the first.
int32_t pos3d_camera_age() {
    static std::atomic<int64_t> last{0};
    const int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    if (g_pos3d_cam_seen.exchange(false, std::memory_order_relaxed)) last.store(now, std::memory_order_relaxed);
    const int64_t t = last.load(std::memory_order_relaxed);
    return t == 0 ? -1 : static_cast<int32_t>(std::min<int64_t>(now - t, INT32_MAX));
}

constexpr uint64_t kWaveSoundVtable = fefw_build::kWaveSoundVtable;
constexpr uint64_t kSequenceSoundVtable = fefw_build::kSequenceSoundVtable;
constexpr uint64_t kStreamSoundVtable = fefw_build::kStreamSoundVtable;
constexpr uint64_t kSound3DManagerAmbientUpdate = fefw_build::kSound3DManagerAmbientUpdate;

// Each renderer voice of one atk Voice (1 or 2 channels), with the sound's listener-space position.
void pos3d_voice(uint64_t voice, const float* l, uint32_t kind) {
    if (!voice) return;
    const int32_t n = static_cast<int32_t>(rd32(voice + 0xc4));
    if (n < 1 || n > 2) return;
    for (int32_t c = 0; c < n; c++) {
        const uint64_t impl = rd64(voice + 0x60 * static_cast<uint64_t>(c) + 0x58);
        if (!impl || rd8(impl + 0x31) != 1) continue;
        const uint64_t info = rd64(impl + 0x20);
        if (!info) continue;
        nx_audio_pos3d_put(rd32(info + 0x10), rd32(info + 0x14), l[0], l[1], l[2], kind);
    }
}

void pos3d_report(uint64_t sound) {
    const uint64_t vt = rd64(sound);
    const uint32_t kind = vt == kWaveSoundVtable ? 0 : vt == kSequenceSoundVtable ? 1 : vt == kStreamSoundVtable ? 2 : 3;
    if (kind == 3) return;
    const uint64_t manager = rd64(sound + 0x40), param = rd64(sound + 0x58);
    if (!manager || !param) return;
    const uint64_t mtable = rd64(manager);
    if (!mtable || rd64(mtable + 0x10) != kSound3DManagerAmbientUpdate) return;
    const uint64_t node = rd64(manager + 0x30);
    if (!node || node == manager + 0x28) return;    // no listener
    const uint64_t listener = node - 0x88;
    float m[16], p[3];
    memcpy(m, reinterpret_cast<const void*>(listener), sizeof m);
    memcpy(p, reinterpret_cast<const void*>(param), sizeof p);
    float l[3];
    for (int k = 0; k < 3; k++) l[k] = fmaf(m[8 + k], p[2], fmaf(m[4 + k], p[1], m[k] * p[0])) + m[12 + k];
    // the listener's ahead (-z) in world space: minus its matrix's third row
    nx_audio_pos3d_view(g_pos3d_cam[0].load(std::memory_order_relaxed), g_pos3d_cam[1].load(std::memory_order_relaxed),
                        g_pos3d_cam[2].load(std::memory_order_relaxed), -m[2], -m[6], -m[10], pos3d_camera_age());
    if (kind == 0) {            // wave sound: its player's one channel
        const uint64_t channel = rd64(sound + 0x250 + 0x168);
        if (channel) pos3d_voice(rd64(channel + 0x190), l, kind);
    } else if (kind == 1) {     // sequence sound: up to 16 tracks, each a list of channels (live while +0xc1 is set)
        const uint64_t player = sound + 0x248;
        for (uint64_t t = 0; t < 16; t++) {
            const uint64_t track = rd64(player + 0x158 + 8 * t);
            if (!track) continue;
            uint64_t ch = rd64(track + 0x260);
            for (int i = 0; ch && i < 64; i++, ch = rd64(ch + 0x198))   // bounded: the driver thread may relink it meanwhile
                if (rd8(ch + 0xc1) != 0) pos3d_voice(rd64(ch + 0x190), l, kind);
        }
    } else {                    // stream sound: up to 16 channels of 0x1080 bytes, each with its voice
        const uint64_t player = sound + 0x300;
        const int32_t n = std::clamp(static_cast<int32_t>(rd32(player + 0x470)), 0, 16);
        for (int32_t i = 0; i < n; i++) pos3d_voice(rd64(player + 0x488 + static_cast<uint64_t>(i) * 0x1080), l, kind);
    }
}

}  // namespace

// nn::atk BasicSound::Update(sound): the lifted original, then the report above when [audio] positional is on
extern "C" void nx_hle_atk_sound_update(Ctx* c, void (*orig)(Ctx*)) {
    static const int on = nx_audio_pos3d_on();
    const uint64_t sound = c->x[0];
    orig(c);
    if (on) pos3d_report(sound);
}
