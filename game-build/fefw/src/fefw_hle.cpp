// SPDX-License-Identifier: GPL-3.0-or-later
// Native routines that the lifted game code calls in place of a lifted guest function (GameConfig.inline_replace bodies; see
// recomp/games/fefw/config.py). Linked into fefw.exe with the lifted libraries (tools/build/fefw_build.py), so no runtime change is
// needed. Each one keeps the guest function's results exactly or hands the call back to the lifted original (`orig`).
#include <math.h>
#include <stdint.h>
#include <chrono>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <emmintrin.h>
#if defined(__FMA__)
#include <immintrin.h>
#endif
#include <nxrecomp/ctx.h>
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
extern "C" void nx_hle_cull_occlusion_box(Ctx* c, void (*orig)(Ctx*)) {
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

constexpr uint64_t kCullTypeKey = 0x710223e038ull;      // the game's static culler type key (pointer) and, 16 bytes on, its init guard
constexpr uint64_t kCullTypeGuard = 0x710223e048ull;
constexpr uint64_t kCullPartsMin = 0x71021a7538ull;     // float: the half-extent below which an object skips part selection
constexpr uint64_t kPickParts = 0x7101977f90ull;        // part selection (records, part count), lifted
constexpr uint64_t kZeroFill = 0x7101a43dd0ull;         // the game's memset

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

constexpr uint64_t kObjUpdateCommon = 0x7100a9da20ull;   // the object's own update, run before its components in passes A and B
constexpr uint64_t kObjUpdateB = 0x7100a9e1e0ull;        // pass B's extra step
constexpr uint64_t kObjQueueRemoval = 0x7100a9a4e0ull;   // (manager, object)
constexpr uint64_t kRemovalLock = 0x71021a7560ull, kLock = 0x7101a41ed0ull, kUnlock = 0x7101a41ee0ull;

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
extern "C" __declspec(dllimport) int __stdcall SwitchToThread(void);
extern "C" __declspec(dllimport) void __stdcall Sleep(unsigned long ms);
void sa_lock() {
    for (uint32_t spins = 0;; spins++) {
        if (!__atomic_load_n(&g_sa.lock, __ATOMIC_RELAXED) && !__atomic_exchange_n(&g_sa.lock, 1, __ATOMIC_ACQUIRE)) return;
        if (spins < 64) _mm_pause();
        else if (spins < 20000) SwitchToThread();
        else Sleep(1);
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

// ---- Graphics workers' per-pass recording slices ----------------------------------------------------------------------------------------
// The game's render passes that record on its 5 graphics workers start one std::function per worker, then the main thread waits for all
// five. Each worker's function (lambda 0x7100a88d40) records a contiguous slice of the pass's elements: slice = count / 5, worker i takes
// [i*slice, (i+1)*slice), worker 4 takes the rest. The lists are submitted in worker order, so the draw order is the slices joined.
// Equal counts are not equal work: the main thread waits for the slowest slice (laptop slow frames, Dec 8 2026: 29-35% of main's time
// in that join, against 8% in median frames).
//
// FEFW_HLE_GFX_SLICES (off by default): 1 = the same slices, written natively (for the A/B baseline and the statistics); 2 = slices of
// about equal cost: each worker's time per element in this pass's previous join gives a cost curve, and the five boundaries cut it into
// equal parts (scaled to this join's element count). The elements, their order and the lists they go into are the same as the
// original's, only the boundaries between lists move; each list starts from a reset state cache, so what is drawn should not change
// (to check with screenshots).
// FEFW_HLE_GFX_STATS (needs GFX_SLICES): every 5 s a line in gfx_slices.log (next to NXRT_LOG's file when set): joins, the slowest
// slice and the mean slice per join, and the spread of the five workers' start times (wake-up).
namespace {

int env_mode_g(const char* name, int* cache) {
    int v = __atomic_load_n(cache, __ATOMIC_RELAXED);
    if (v < 0) {
        const char* e = getenv(name);
        v = e && e[0] >= '0' && e[0] <= '9' ? e[0] - '0' : 0;   // off unless set
        __atomic_store_n(cache, v, __ATOMIC_RELAXED);
        if (v) fprintf(stderr, "fefw_hle: %s=%d\n", name, v);
    }
    return v;
}
int gfx_slices_mode() { static int m = -1; return env_mode_g("FEFW_HLE_GFX_SLICES", &m); }
int gfx_stats_mode() { static int m = -1; return gfx_slices_mode() ? env_mode_g("FEFW_HLE_GFX_STATS", &m) : 0; }

inline uint64_t gfx_now_ns() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

constexpr uint64_t kBadFunctionCall = 0x710060a310ull;   // the game's throw of std::bad_function_call (an element without its object)
constexpr int kGfxWorkers = 5;

// One per pass (keyed by its element container): the previous join's per-worker time and element count, double-buffered by join parity.
// Only one join runs at a time (the main thread starts the five and waits for them before anything else), and the last worker to finish
// flips the parity before it returns, so every worker of the next join reads the same finished half.
struct GfxPass {
    uint64_t key;                                // container address, 0 = free
    uint32_t parity;                             // which half the next join reads
    uint32_t arrived;                            // bit per worker index finished in this join
    uint32_t broken;                             // a join that wasn't exactly workers 0..4 once: equal slices from then on
    uint64_t ns[2][kGfxWorkers];
    uint32_t n[2][kGfxWorkers];
    uint64_t start_ns[kGfxWorkers];              // statistics: this join's start times
};
constexpr int kGfxPasses = 64;
GfxPass g_gfx[kGfxPasses];

GfxPass* gfx_pass(uint64_t key) {
    uint32_t h = uint32_t((key >> 4) * 0x9E3779B1u) >> 26;   // 64 slots
    for (int probe = 0; probe < kGfxPasses; ++probe, h = (h + 1) & (kGfxPasses - 1)) {
        uint64_t k = __atomic_load_n(&g_gfx[h].key, __ATOMIC_ACQUIRE);
        if (k == key) return &g_gfx[h];
        if (k == 0) {
            uint64_t expect = 0;
            if (__atomic_compare_exchange_n(&g_gfx[h].key, &expect, key, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return &g_gfx[h];
            if (expect == key) return &g_gfx[h];
        }
    }
    static int warned = 0;
    if (!__atomic_exchange_n(&warned, 1, __ATOMIC_RELAXED))
        fprintf(stderr, "fefw_hle: gfx slices: pass table full (%d); further passes keep the game's slices and get no statistics\n", kGfxPasses);
    return nullptr;   // table full: the pass keeps the game's equal slices
}

// Boundaries b[0..5] (b[0] = 0, b[5] = count) of about equal cost from the previous join's slices. The previous join's index space is
// mapped onto this one's by scaling (counts change a little from frame to frame), each previous slice contributing its time spread evenly
// over its elements. Every worker of a join computes the same boundaries from the same finished half, so slices never overlap or leave
// gaps whatever the timing.
void gfx_cost_bounds(const GfxPass& p, uint32_t half, int32_t count, int32_t b[kGfxWorkers + 1]) {
    uint64_t total_ns = 0;
    uint32_t total_n = 0;
    for (int i = 0; i < kGfxWorkers; ++i) if (p.n[half][i]) { total_ns += p.ns[half][i]; total_n += p.n[half][i]; }   // an empty slice's time is overhead
    b[0] = 0;
    b[kGfxWorkers] = count;
    if (total_n == 0 || total_ns == 0 || count < kGfxWorkers) {   // nothing to go by: the game's equal slices
        const int32_t slice = count / kGfxWorkers;
        for (int i = 1; i < kGfxWorkers; ++i) b[i] = slice * i;
        return;
    }
    // Walk the previous slices in order; target cost k/5 of the total for boundary k. Positions are in previous elements, then scaled.
    double acc = 0.0, pos = 0.0;
    int seg = 0;
    for (int k = 1; k < kGfxWorkers; ++k) {
        const double target = double(total_ns) * k / kGfxWorkers;
        while (seg < kGfxWorkers) {
            const uint32_t n = p.n[half][seg];
            const double t = double(p.ns[half][seg]);
            if (n == 0) { ++seg; continue; }
            if (acc + t >= target) {
                const double frac = t > 0.0 ? (target - acc) / t : 0.0;
                const double at = pos + frac * n;
                int32_t v = int32_t(at * double(count) / double(total_n) + 0.5);
                if (v < b[k - 1]) v = b[k - 1];
                if (v > count) v = count;
                b[k] = v;
                break;
            }
            acc += t;
            pos += n;
            ++seg;
        }
        if (seg >= kGfxWorkers) b[k] = count;
    }
    // No slice more than twice the game's (a stalled worker would otherwise hand most of the next join to the others, and the game may
    // size per-list memory for about count / 5 elements): clamp each boundary into the range that keeps every slice within the cap.
    const int32_t cap = 2 * ((count + kGfxWorkers - 1) / kGfxWorkers);
    for (int k = 1; k < kGfxWorkers; ++k) {
        const int32_t lo = count - (kGfxWorkers - k) * cap, hi = b[k - 1] + cap;
        if (b[k] > hi) b[k] = hi;
        if (b[k] < lo) b[k] = lo;
        if (b[k] < b[k - 1]) b[k] = b[k - 1];
        if (b[k] > count) b[k] = count;
    }
}

struct GfxStats {
    uint64_t joins, max_ns, sum_ns, wake_ns, elems;
};
GfxStats g_gs;
uint64_t g_gs_since = 0;

void gfx_stats_log(uint64_t t) {
    uint64_t since = __atomic_load_n(&g_gs_since, __ATOMIC_ACQUIRE);
    if (!since) { __atomic_compare_exchange_n(&g_gs_since, &since, t, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED); return; }
    if (t < since || t - since < 5000000000ull) return;
    if (!__atomic_compare_exchange_n(&g_gs_since, &since, t, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) return;
    GfxStats s;
    uint64_t* from = reinterpret_cast<uint64_t*>(&g_gs);
    uint64_t* to = reinterpret_cast<uint64_t*>(&s);
    for (size_t i = 0; i < sizeof s / 8; ++i) to[i] = __atomic_exchange_n(&from[i], 0, __ATOMIC_RELAXED);
    static char path[1024];
    if (!path[0]) {   // next to NXRT_LOG's file when it is set, else the working folder
        const char* e = getenv("NXRT_LOG");
        size_t dir = 0;
        if (e) for (size_t i = 0; e[i]; ++i) if (e[i] == '/' || e[i] == '\\') dir = i + 1;
        if (dir >= sizeof path - 16) dir = 0;
        if (dir) memcpy(path, e, dir);
        memcpy(path + dir, "gfx_slices.log", 15);
    }
    FILE* f = fopen(path, "a");
    if (!f) return;
    const double secs = double(t - since) / 1e9, ms = 1e-6, j = s.joins ? double(s.joins) : 1.0;
    fprintf(f, "%.1f s: mode %d; joins %.0f/s, elements %.0f/s; per join: slowest slice %.3f ms, mean slice %.3f ms (slowest/mean %.2f), "
               "start spread %.3f ms; slowest slices %.2f ms/s\n",
            secs, gfx_slices_mode(), s.joins / secs, s.elems / secs, s.max_ns * ms / j, s.sum_ns * ms / (j * kGfxWorkers),
            s.sum_ns ? double(s.max_ns) * kGfxWorkers / double(s.sum_ns) : 0.0, s.wake_ns * ms / j, s.max_ns * ms / secs);
    fclose(f);
}

}   // namespace

// The lambda: x0 = the std::function's callable (+8: the worker context, +16: the pass's element container), x1 = &worker index.
extern "C" void nx_hle_gfx_slice(Ctx* c, void (*orig)(Ctx*)) {
    const int mode = gfx_slices_mode();
    if (!mode) {
        orig(c);
        return;
    }
    const int stats = gfx_stats_mode();
    const uint64_t wctx = gld<uint64_t>(c->x[0] + 8), list = gld<uint64_t>(c->x[0] + 16);
    const uint32_t idx = gld<uint32_t>(c->x[1]);
    const uint64_t builder = wctx + 560;   // passed to each element; *builder is the worker's command list recorder
    const uint8_t kind = gld<uint8_t>(list + 76);
    int32_t count;
    if (kind == 1)
        count = int32_t(gld<uint32_t>(list + 72) + uint32_t((gld<uint64_t>(list + 32) - gld<uint64_t>(list + 24)) >> 3));
    else
        count = int32_t(uint32_t((gld<uint64_t>(list + 56) - gld<uint64_t>(list + 48)) >> 3));
    // The game's slice (signed divide by 5, as its multiply-high sequence), then its clamp: end = min(begin + slice, count), worker 4 to count.
    const int32_t slice = count / kGfxWorkers;
    int32_t begin = int32_t(uint32_t(slice) * idx), end = int32_t(uint32_t(begin) + uint32_t(slice));
    if (count < end) end = count;
    if (!(int32_t(idx) < 4)) end = count;
    GfxPass* p = (mode == 2 || stats) && idx < uint32_t(kGfxWorkers) ? gfx_pass(list) : nullptr;
    uint32_t half = 0;
    if (p) {
        half = __atomic_load_n(&p->parity, __ATOMIC_ACQUIRE);
        if (mode == 2 && !__atomic_load_n(&p->broken, __ATOMIC_RELAXED)) {
            int32_t b[kGfxWorkers + 1];
            gfx_cost_bounds(*p, half, count, b);
            begin = b[idx];
            end = b[idx + 1];
        }
    }
    const uint64_t rec = gld<uint64_t>(builder);
    vcall0(c, rec, 40);   // begin recording into this worker's list
    const uint64_t t0 = p ? gfx_now_ns() : 0;
    if (p && stats) p->start_ns[idx] = t0;
    // Which storage the elements come from is decided once before the loop, as the original does; the array or page table is re-read
    // for every element, as it does too.
    const uint8_t kind2 = gld<uint8_t>(list + 76);   // re-read after the begin call, as the original
    const int src = !(kind2 & 1) ? 0 : int32_t(gld<uint32_t>(list + 72)) <= 0 ? 1 : 2;
    const uint64_t pages = src == 2 ? gld<uint64_t>(list) : 0;
    for (int32_t i = begin; i < end; ++i) {   // the original's loop: skipped when begin >= end, else until i == end
        uint64_t elem;
        if (src == 0)
            elem = gld<uint64_t>(gld<uint64_t>(list + 48) + uint64_t(int64_t(i)) * 8);
        else if (src == 1)
            elem = gld<uint64_t>(gld<uint64_t>(list + 24) + uint64_t(int64_t(i)) * 8);
        else
            elem = gld<uint64_t>(gld<uint64_t>(pages) + (uint64_t(int64_t(i)) >> 8) * 24) + uint64_t(uint32_t(i) & 0xff) * 80;
        const uint64_t obj = gld<uint64_t>(elem + 32);
        if (!obj) {
            guest_call(c, kBadFunctionCall);   // never returns
            return;
        }
        vcall(c, obj, 48, builder);
    }
    if (p) {
        const uint64_t t1 = gfx_now_ns();
        const uint32_t next = half ^ 1;
        p->ns[next][idx] = t1 - t0;
        p->n[next][idx] = uint32_t(end > begin ? end - begin : 0);
        const uint32_t bit = 1u << idx, before = __atomic_fetch_or(&p->arrived, bit, __ATOMIC_ACQ_REL);
        if (before & bit) __atomic_store_n(&p->broken, 1, __ATOMIC_RELAXED);   // same index twice in one join: stop moving boundaries
        if ((before | bit) == (1u << kGfxWorkers) - 1) {   // the last of the five: close this join
            if (stats) {
                uint64_t mx = 0, sum = 0, s0 = ~0ull, s1 = 0;
                uint32_t el = 0;
                for (int i = 0; i < kGfxWorkers; ++i) {
                    const uint64_t d = p->ns[next][i];
                    if (d > mx) mx = d;
                    sum += d;
                    el += p->n[next][i];
                    if (p->start_ns[i] < s0) s0 = p->start_ns[i];
                    if (p->start_ns[i] > s1) s1 = p->start_ns[i];
                }
                __atomic_fetch_add(&g_gs.joins, 1, __ATOMIC_RELAXED);
                __atomic_fetch_add(&g_gs.max_ns, mx, __ATOMIC_RELAXED);
                __atomic_fetch_add(&g_gs.sum_ns, sum, __ATOMIC_RELAXED);
                __atomic_fetch_add(&g_gs.wake_ns, s1 - s0, __ATOMIC_RELAXED);
                __atomic_fetch_add(&g_gs.elems, el, __ATOMIC_RELAXED);
            }
            __atomic_store_n(&p->arrived, 0, __ATOMIC_RELAXED);
            __atomic_store_n(&p->parity, next, __ATOMIC_RELEASE);
            if (stats) gfx_stats_log(t1);
        }
    }
    // End recording: the original tail-calls the recorder's slot 48 with x1 = that function's address.
    const uint64_t rec2 = gld<uint64_t>(builder);
    const uint64_t fn = gld<uint64_t>(gld<uint64_t>(rec2) + 48);
    c->x[0] = rec2;
    c->x[1] = fn;
    guest_call(c, fn);
}
