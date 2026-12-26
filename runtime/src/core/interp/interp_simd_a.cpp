// SPDX-License-Identifier: GPL-3.0-or-later
// Guest interpreter group "simd_a" (interp.h): Advanced SIMD vector forms with bits 28..24 = 01110 (three same, three different,
// two-register misc, across lanes, copy, permute, extract, table lookup), AES excepted. Semantics as the lifter's: the neon.h /
// fpexact.h / cxx_neon*.h / cxx_fp.h helpers where they exist (their NaN rules and rounding). FPSR.QC is not set (the lifter does
// not model it, docs/GAPS.md).
#include "interp.h"

#include <nxrecomp/cxx.h>

namespace nxi {
namespace {

using u64 = uint64_t;
using i128 = __int128;

inline u64 g(const V128& v, int sz, int i) { return vget(&v, sz, i); }
inline void p(V128& v, int sz, int i, u64 x) { vset(&v, sz, i, x); }
inline int64_t sx(u64 x, int sz) { return vsext(x, sz); }
inline u64 ones(int sz) { return sz == 3 ? ~0ull : (1ull << (8 << sz)) - 1; }
inline void put(Ctx* c, unsigned rd, V128 r, unsigned q) {   // a 64-bit (Q = 0) write clears the upper half
    if (!q) r.d[1] = 0;
    c->v[rd] = r;
}
inline V128 zero() { V128 r; r.d[0] = r.d[1] = 0; return r; }
inline float f32(u64 b) { return fp_from_bits32((uint32_t)b); }
inline double f64(u64 b) { return fp_from_bits64(b); }

// Runs `expr` with E (the element width in bits) a constant, for the templated cxx_neon1.h helpers.
#define BYE(sz, ...) ((sz) == 0 ? [&] { constexpr int E = 8; return __VA_ARGS__; }()                      \
                    : (sz) == 1 ? [&] { constexpr int E = 16; return __VA_ARGS__; }()                     \
                    : (sz) == 2 ? [&] { constexpr int E = 32; return __VA_ARGS__; }()                     \
                                : [&] { constexpr int E = 64; return __VA_ARGS__; }())
#define BYE3(sz, ...) ((sz) == 0 ? [&] { constexpr int E = 8; return __VA_ARGS__; }()                     \
                     : (sz) == 1 ? [&] { constexpr int E = 16; return __VA_ARGS__; }()                    \
                                 : [&] { constexpr int E = 32; return __VA_ARGS__; }())   // sizes 0..2 only

// ---- three same --------------------------------------------------------------------------------------------------------------
// Floating point: neon.h's f3s / f3d per lane (FADD ... FRSQRTS), plus FMULX, FACGE / FACGT and the pairwise forms.
bool three_same_fp(Ctx* c, uint32_t w, unsigned q, unsigned u) {
    const unsigned sz = bits(w, 22, 22), a = bits(w, 23, 23), opc = bits(w, 15, 11), key = (u << 4) | (a << 3) | (opc & 7);
    if (sz && !q) return false;
    int op = -1;
    bool pair = false, absv = false, mulx = false;
    switch (key) {
    case 0x00: op = F_MAXNM; break;   case 0x01: op = F_MLA; break;    case 0x02: op = F_ADD; break;
    case 0x03: mulx = true; break;    case 0x04: op = F_CMEQ; break;   case 0x06: op = F_MAX; break;
    case 0x07: op = F_RECPS; break;   case 0x08: op = F_MINNM; break;  case 0x09: op = F_MLS; break;
    case 0x0a: op = F_SUB; break;     case 0x0e: op = F_MIN; break;    case 0x0f: op = F_RSQRTS; break;
    case 0x10: op = F_MAXNM; pair = true; break;  case 0x12: op = F_ADD; pair = true; break;
    case 0x13: op = F_MUL; break;     case 0x14: op = F_CMGE; break;   case 0x15: op = F_CMGE; absv = true; break;
    case 0x16: op = F_MAX; pair = true; break;    case 0x17: op = F_DIV; break;
    case 0x18: op = F_MINNM; pair = true; break;  case 0x1a: op = F_ABD; break;
    case 0x1c: op = F_CMGT; break;    case 0x1d: op = F_CMGT; absv = true; break;
    case 0x1e: op = F_MIN; pair = true; break;
    default: return false;
    }
    const unsigned rd = bits(w, 4, 0), rn = bits(w, 9, 5), rm = bits(w, 20, 16);
    const V128 x = c->v[rn], y = c->v[rm], o = c->v[rd];
    const int es = 2 + sz, n = (q ? 16 : 8) >> es;
    V128 r = zero();
    for (int i = 0; i < n; i++) {
        u64 xa, xb;
        if (pair) {   // pairs of the concatenation x:y
            const int j = 2 * i;
            xa = j < n ? g(x, es, j) : g(y, es, j - n);
            xb = j + 1 < n ? g(x, es, j + 1) : g(y, es, j + 1 - n);
        } else {
            xa = g(x, es, i);
            xb = g(y, es, i);
        }
        int is_mask = 0;
        u64 out;
        if (sz) {
            double fa = f64(xa), fb = f64(xb), v;
            if (absv) { fa = fp_abs64(fa); fb = fp_abs64(fb); }
            uint64_t m = 0;
            v = mulx ? nx::fpm_mulx(fa, fb) : f3d(op, f64(g(o, es, i)), fa, fb, &m, &is_mask);
            out = is_mask ? m : fp_bits64(v);
        } else {
            float fa = f32(xa), fb = f32(xb), v;
            if (absv) { fa = fp_abs32(fa); fb = fp_abs32(fb); }
            uint32_t m = 0;
            v = mulx ? nx::fpm_mulx(fa, fb) : f3s(op, f32(g(o, es, i)), fa, fb, &m, &is_mask);
            out = is_mask ? m : fp_bits32(v);
        }
        p(r, es, i, out);
    }
    put(c, rd, r, q);
    return true;
}

bool three_same(Ctx* c, uint32_t w, unsigned q, unsigned u) {
    const unsigned opc = bits(w, 15, 11);
    if (opc >= 0x18) return three_same_fp(c, w, q, u);
    const int sz = (int)bits(w, 23, 22);
    const unsigned rd = bits(w, 4, 0), rn = bits(w, 9, 5), rm = bits(w, 20, 16);
    const V128 a = c->v[rn], b = c->v[rm], o = c->v[rd];
    V128 r = zero();
    if (opc == 3) {   // AND BIC ORR ORN / EOR BSL BIT BIF, on whole 64-bit halves
        for (int i = 0; i < 2; i++) {
            const u64 x = a.d[i], y = b.d[i], d = o.d[i];
            switch ((u << 2) | sz) {
            case 0: r.d[i] = x & y; break;              case 1: r.d[i] = x & ~y; break;
            case 2: r.d[i] = x | y; break;              case 3: r.d[i] = x | ~y; break;
            case 4: r.d[i] = x ^ y; break;              case 5: r.d[i] = (d & x) | (~d & y); break;
            case 6: r.d[i] = (d & ~y) | (x & y); break; default: r.d[i] = (d & y) | (x & ~y); break;
            }
        }
        put(c, rd, r, q);
        return true;
    }
    if (sz == 3 && !q) return false;
    switch (opc) {   // reserved sizes
    case 0x00: case 0x02: case 0x04: case 0x0c: case 0x0d: case 0x0e: case 0x0f: case 0x12: case 0x14: case 0x15:
        if (sz == 3) return false;
        break;
    case 0x13: if (sz == 3 || (u && sz)) return false; break;
    case 0x16: if (sz == 0 || sz == 3) return false; break;
    case 0x17: if (u) return false; break;
    default: break;
    }
    const int n = (q ? 16 : 8) >> sz;
    const bool pair = opc >= 0x14;   // SMAXP .. ADDP (SQDMULH is excluded below)
    const u64 m = ones(sz);
    for (int i = 0; i < n; i++) {
        u64 x, y;
        if (pair && opc != 0x16) {
            const int j = 2 * i;
            x = j < n ? g(a, sz, j) : g(b, sz, j - n);
            y = j + 1 < n ? g(a, sz, j + 1) : g(b, sz, j + 1 - n);
        } else {
            x = g(a, sz, i);
            y = g(b, sz, i);
        }
        const int64_t sxv = sx(x, sz), syv = sx(y, sz);
        const u64 old = g(o, sz, i);
        u64 z = 0;
        switch (opc) {
        case 0x00: z = u ? (x + y) >> 1 : (u64)((sxv + syv) >> 1); break;
        case 0x02: z = u ? (x + y + 1) >> 1 : (u64)((sxv + syv + 1) >> 1); break;
        case 0x04: z = u ? (u64)(((int64_t)x - (int64_t)y) >> 1) : (u64)((sxv - syv) >> 1); break;
        case 0x01: z = u ? v_sat_u((i128)x + y, sz) : v_sat_s((i128)sxv + syv, sz); break;
        case 0x05: z = u ? v_sat_u((i128)x - y, sz) : v_sat_s((i128)sxv - syv, sz); break;
        case 0x06: z = (u ? x > y : sxv > syv) ? m : 0; break;
        case 0x07: z = (u ? x >= y : sxv >= syv) ? m : 0; break;
        case 0x08: z = u ? BYE(sz, nx::n1_shl_reg<E, false, false, false>(x, y)) : BYE(sz, nx::n1_shl_reg<E, true, false, false>(x, y)); break;
        case 0x09: z = u ? BYE(sz, nx::n1_shl_reg<E, false, true, false>(x, y)) : BYE(sz, nx::n1_shl_reg<E, true, true, false>(x, y)); break;
        case 0x0a: z = u ? BYE(sz, nx::n1_shl_reg<E, false, false, true>(x, y)) : BYE(sz, nx::n1_shl_reg<E, true, false, true>(x, y)); break;
        case 0x0b: z = u ? BYE(sz, nx::n1_shl_reg<E, false, true, true>(x, y)) : BYE(sz, nx::n1_shl_reg<E, true, true, true>(x, y)); break;
        case 0x0c: case 0x14: z = (u ? x > y : sxv > syv) ? x : y; break;
        case 0x0d: case 0x15: z = (u ? x < y : sxv < syv) ? x : y; break;
        case 0x0e: z = (u ? x > y : sxv > syv) ? x - y : y - x; break;
        case 0x0f: z = old + ((u ? x > y : sxv > syv) ? x - y : y - x); break;
        case 0x10: z = u ? x - y : x + y; break;
        case 0x11: z = (u ? x == y : (x & y) != 0) ? m : 0; break;
        case 0x12: z = u ? old - x * y : old + x * y; break;
        case 0x13: z = u ? nx::pmull8_(x, y) : x * y; break;
        case 0x16: {   // SQDMULH / SQRDMULH
            const int e = 8 << sz;
            z = v_sat_s(((i128)sxv * syv * 2 + (u ? (i128)1 << (e - 1) : 0)) >> e, sz);
            break;
        }
        case 0x17: z = x + y; break;
        default: return false;
        }
        p(r, sz, i, z);
    }
    put(c, rd, r, q);
    return true;
}

// ---- three different (long, wide, narrow high) -------------------------------------------------------------------------------
bool three_diff(Ctx* c, uint32_t w, unsigned q, unsigned u) {
    const int sz = (int)bits(w, 23, 22);
    const unsigned opc = bits(w, 15, 12), rd = bits(w, 4, 0), rn = bits(w, 9, 5), rm = bits(w, 20, 16);
    const V128 a = c->v[rn], b = c->v[rm], o = c->v[rd];
    if (opc == 0xe) {   // PMULL / PMULL2: 8-bit lanes or one 64 x 64 -> 128
        if (u || sz == 1 || sz == 2) return false;
        if (sz == 3) { c->v[rd] = nx::clmul64(a.d[q], b.d[q]); return true; }
        V128 r = zero();
        for (int i = 0; i < 8; i++) p(r, 1, i, nx::pmull8_(g(a, 0, 8 * q + i), g(b, 0, 8 * q + i)));
        c->v[rd] = r;
        return true;
    }
    if (sz == 3 || opc == 0xf) return false;
    if ((opc == 9 || opc == 0xb || opc == 0xd) && (u || sz == 0)) return false;
    const int n = 8 >> sz, ws = sz + 1, hi = q ? n : 0;
    if (opc == 4 || opc == 6) {   // ADDHN / RADDHN / SUBHN / RSUBHN (+2): narrow high halves, the "2" forms keep the lower half
        V128 r = q ? o : zero();
        for (int i = 0; i < n; i++)
            p(r, sz, hi + i, BYE3(sz, nx::n1_hn<E>(g(a, ws, i), g(b, ws, i), opc == 6, u != 0)));
        c->v[rd] = r;
        return true;
    }
    auto ext = [&](u64 x, int s) { return u ? x : (u64)sx(x, s); };
    V128 r = zero();
    for (int i = 0; i < n; i++) {
        const u64 ra = g(a, sz, hi + i), rb = g(b, sz, hi + i), old = g(o, ws, i);
        const u64 x = (opc == 1 || opc == 3) ? ext(g(a, ws, i), ws) : ext(ra, sz), y = ext(rb, sz);
        const u64 abd = (u ? x > y : (int64_t)x > (int64_t)y) ? x - y : y - x;
        u64 z;
        switch (opc) {
        case 0: case 1: z = x + y; break;
        case 2: case 3: z = x - y; break;
        case 5: z = old + abd; break;
        case 7: z = abd; break;
        case 8: z = old + x * y; break;
        case 0xa: z = old - x * y; break;
        case 0xc: z = x * y; break;
        default: {   // SQDMLAL (9), SQDMLSL (0xb), SQDMULL (0xd)
            const int mode = opc == 0xd ? 0 : opc == 9 ? 1 : 2;
            z = BYE3(sz, nx::n1_dmul<E>(ra, rb, old, mode));
            break;
        }
        }
        p(r, ws, i, z);
    }
    c->v[rd] = r;
    return true;
}

// ---- two-register misc -------------------------------------------------------------------------------------------------------
uint64_t cvt_int(double v, int mode, bool uns, bool dbl) {   // FCVT[NMPZA][SU]: round (fp_frint64 modes), then saturate
    switch (mode) {
    case 1: v = round(v); break;
    case 2: v = floor(v); break;
    case 3: v = ceil(v); break;
    case 4: v = trunc(v); break;
    default: v = rint(v); break;
    }
    return dbl ? (uns ? f2u64(v) : f2s64(v)) : (uns ? f2u32(v) : f2s32(v));
}

bool misc_fp(Ctx* c, uint32_t w, unsigned q, unsigned u) {
    const unsigned sz = bits(w, 22, 22), a = bits(w, 23, 23), opc = bits(w, 16, 12), rd = bits(w, 4, 0), rn = bits(w, 9, 5);
    const V128 s = c->v[rn], o = c->v[rd];
    if (opc == 0x16 || opc == 0x17) {   // FCVTN / FCVTXN / FCVTL (+2)
        if (a || (u && (opc == 0x17 || !sz))) return false;
        V128 r;
        if (opc == 0x16) {   // narrow into the lower half, or the upper half keeping the lower
            const int n = sz ? 2 : 4;
            r = q ? o : zero();
            for (int i = 0; i < n; i++) {
                if (u) p(r, 2, (q ? 2 : 0) + i, fp_bits32(nx::fpm_fcvtxn(f64(g(s, 3, i)))));
                else if (sz) p(r, 2, (q ? 2 : 0) + i, fp_bits32(fp_d2s(f64(g(s, 3, i)))));
                else p(r, 1, (q ? 4 : 0) + i, f32_to_half(f32(g(s, 2, i))));
            }
        } else {
            r = zero();
            if (sz) for (int i = 0; i < 2; i++) p(r, 3, i, fp_bits64(fp_s2d(f32(g(s, 2, 2 * q + i)))));
            else for (int i = 0; i < 4; i++) p(r, 2, i, fp_bits32(half_to_f32((uint16_t)g(s, 1, 4 * q + i))));
        }
        c->v[rd] = r;
        return true;
    }
    if (sz && !q) return false;
    const int es = 2 + sz, n = (q ? 16 : 8) >> es;
    const unsigned key = (u << 6) | (a << 5) | opc;
    int frint = -1, cvt = -1, f1 = -1;
    switch (key) {
    case 0x18: frint = 0; break;   case 0x19: frint = 2; break;   case 0x38: frint = 3; break;   case 0x39: frint = 4; break;
    case 0x58: frint = 1; break;   case 0x59: frint = 0; break;   case 0x79: frint = 0; break;   // FRINTX / FRINTI: nearest
    case 0x1a: case 0x5a: cvt = 0; break;   case 0x3a: case 0x7a: cvt = 3; break;
    case 0x1b: case 0x5b: cvt = 2; break;   case 0x3b: case 0x7b: cvt = 4; break;
    case 0x1c: case 0x5c: cvt = 1; break;
    case 0x3c: case 0x7c: if (sz) return false; break;            // URECPE / URSQRTE
    case 0x1d: f1 = F1_SCVTF; break;   case 0x5d: f1 = F1_UCVTF; break;
    case 0x3d: f1 = F1_RECPE; break;   case 0x7d: f1 = F1_RSQRTE; break;
    case 0x2c: f1 = F1_CMGT0; break;   case 0x6c: f1 = F1_CMGE0; break;
    case 0x2d: f1 = F1_CMEQ0; break;   case 0x6d: f1 = F1_CMLE0; break;
    case 0x2e: f1 = F1_CMLT0; break;
    case 0x2f: f1 = F1_ABS; break;     case 0x6f: f1 = F1_NEG; break;   case 0x7f: f1 = F1_SQRT; break;
    default: return false;
    }
    if (frint >= 0) { v_frint(&c->v[rd], &s, frint, sz, n); return true; }
    if (f1 >= 0) { v_f1v_ref(&c->v[rd], &s, f1, sz, n); return true; }
    V128 r = zero();
    for (int i = 0; i < n; i++) {
        const u64 x = g(s, es, i);
        if (cvt >= 0) p(r, es, i, cvt_int(sz ? f64(x) : (double)f32(x), cvt, u, sz));
        else p(r, 2, i, u ? nx::ursqrte_((uint32_t)x) : nx::urecpe_((uint32_t)x));
    }
    put(c, rd, r, q);
    return true;
}

bool misc(Ctx* c, uint32_t w, unsigned q, unsigned u) {
    const unsigned opc = bits(w, 16, 12), rd = bits(w, 4, 0), rn = bits(w, 9, 5);
    if (opc >= 0x16 || (opc >= 0x0c && opc <= 0x0f)) return misc_fp(c, w, q, u);
    const int sz = (int)bits(w, 23, 22);
    const V128 s = c->v[rn], o = c->v[rd];
    V128 r = zero();
    if (opc == 0x12 || opc == 0x14 || (opc == 0x13 && u)) {   // XTN SQXTUN SQXTN UQXTN SHLL (+2)
        if (sz == 3) return false;
        const int n = 8 >> sz, ws = sz + 1;
        if (opc == 0x13) {
            for (int i = 0; i < n; i++) p(r, ws, i, g(s, sz, (q ? n : 0) + i) << (8 << sz));
            c->v[rd] = r;
            return true;
        }
        r = q ? o : zero();
        for (int i = 0; i < n; i++) {
            const u64 x = g(s, ws, i);
            u64 z = x;
            if (opc == 0x14) z = u ? v_sat_u((i128)x, sz) : v_sat_s((i128)sx(x, ws), sz);
            else if (u) z = v_sat_u((i128)sx(x, ws), sz);
            p(r, sz, (q ? n : 0) + i, z);
        }
        c->v[rd] = r;
        return true;
    }
    if (opc == 0x13) return false;
    if (opc <= 1) {   // REV64 / REV32 / REV16: elements reversed inside 8-, 4- or 2-byte containers
        const int cb = opc == 1 ? (u ? 0 : 1) : (u ? 2 : 3);   // log2 of the container size in bytes
        if (sz >= cb || (opc == 1 && u)) return false;
        const int per = 1 << (cb - sz), n = (q ? 16 : 8) >> sz;
        for (int i = 0; i < n; i++) p(r, sz, (i / per) * per + (per - 1 - i % per), g(s, sz, i));
        put(c, rd, r, q);
        return true;
    }
    if (opc == 2 || opc == 6) {   // [SU]ADDLP / [SU]ADALP
        if (sz == 3) return false;
        const int ws = sz + 1, n = (q ? 16 : 8) >> ws;
        for (int i = 0; i < n; i++) {
            const u64 x = g(s, sz, 2 * i), y = g(s, sz, 2 * i + 1);
            const u64 sum = u ? x + y : (u64)(sx(x, sz) + sx(y, sz));
            p(r, ws, i, sum + (opc == 6 ? g(o, ws, i) : 0));
        }
        put(c, rd, r, q);
        return true;
    }
    if (opc == 5) {   // CNT / NOT / RBIT on bytes
        if (sz > (u ? 1 : 0)) return false;
        for (int i = 0; i < 16; i++) {
            const uint8_t x = s.b[i];
            r.b[i] = !u ? (uint8_t)__builtin_popcount(x) : sz ? nx::rbit8_(x) : (uint8_t)~x;
        }
        put(c, rd, r, q);
        return true;
    }
    if (opc > 0x0b) return false;
    if (sz == 3 && (!q || opc == 4)) return false;
    const int n = (q ? 16 : 8) >> sz, e = 8 << sz;
    const u64 m = ones(sz);
    for (int i = 0; i < n; i++) {
        const u64 x = g(s, sz, i), d = g(o, sz, i);
        const int64_t v = sx(x, sz);
        u64 z;
        switch (opc) {
        case 3: z = u ? v_sat_u((i128)d + v, sz) : v_sat_s((i128)sx(d, sz) + (i128)x, sz); break;   // USQADD / SUQADD
        case 4: z = u ? (x ? (u64)__builtin_clzll(x) - (64 - e) : (u64)e)                            // CLZ / CLS
                      : (u64)(__builtin_clrsbll(v) - (64 - e)); break;
        case 7: z = v_sat_s(u ? -(i128)v : (v < 0 ? -(i128)v : (i128)v), sz); break;                // SQNEG / SQABS
        case 8: z = (u ? v >= 0 : v > 0) ? m : 0; break;
        case 9: z = (u ? v <= 0 : v == 0) ? m : 0; break;
        case 0xa: if (u) return false; z = v < 0 ? m : 0; break;
        case 0xb: z = (u || v < 0) ? 0 - x : x; break;   // NEG / ABS
        default: return false;
        }
        p(r, sz, i, z);
    }
    put(c, rd, r, q);
    return true;
}

// ---- across lanes ------------------------------------------------------------------------------------------------------------
bool across(Ctx* c, uint32_t w, unsigned q, unsigned u) {
    const int sz = (int)bits(w, 23, 22);
    const unsigned opc = bits(w, 16, 12), rd = bits(w, 4, 0), rn = bits(w, 9, 5);
    const V128 s = c->v[rn];
    if (opc == 0x0c || opc == 0x0f) {   // FMAXNMV / FMINNMV / FMAXV / FMINV: the 4S form only
        if (!u || (sz & 1) || !q) return false;
        v_fred32(&c->v[rd], &s, sz >> 1, opc == 0x0c);
        return true;
    }
    if (sz == 3 || (sz == 2 && !q)) return false;
    const int n = (q ? 16 : 8) >> sz;
    V128 r = zero();
    u64 acc = g(s, sz, 0);
    if (opc == 3) {   // [SU]ADDLV: the sum, one element twice as wide
        acc = 0;
        for (int i = 0; i < n; i++) acc += u ? g(s, sz, i) : (u64)sx(g(s, sz, i), sz);
        p(r, sz + 1, 0, acc);
    } else {
        if (opc != 0x0a && opc != 0x1a && !(opc == 0x1b && !u)) return false;
        for (int i = 1; i < n; i++) {
            const u64 x = g(s, sz, i);
            if (opc == 0x1b) acc += x;
            else if (opc == 0x0a) acc = (u ? x > acc : sx(x, sz) > sx(acc, sz)) ? x : acc;
            else acc = (u ? x < acc : sx(x, sz) < sx(acc, sz)) ? x : acc;
        }
        p(r, sz, 0, acc);
    }
    c->v[rd] = r;
    return true;
}

// ---- copy, permute, extract, table lookup ------------------------------------------------------------------------------------
bool copy(Ctx* c, uint32_t w, unsigned q, unsigned u) {
    const unsigned imm5 = bits(w, 20, 16), imm4 = bits(w, 14, 11), rd = bits(w, 4, 0), rn = bits(w, 9, 5);
    if (!(imm5 & 0xf)) return false;
    const int es = __builtin_ctz(imm5), idx = (int)(imm5 >> (es + 1)), n = (q ? 16 : 8) >> es;
    if (u) {   // INS (element)
        if (!q) return false;
        vset(&c->v[rd], es, idx, g(c->v[rn], es, (int)(imm4 >> es)));
        return true;
    }
    switch (imm4) {
    case 0: case 1: {   // DUP (element / general)
        if (es == 3 && !q) return false;
        const u64 x = imm4 ? xr(c, rn) : g(c->v[rn], es, idx);
        V128 r = zero();
        for (int i = 0; i < n; i++) p(r, es, i, x);
        c->v[rd] = r;
        return true;
    }
    case 3:   // INS (general)
        if (!q) return false;
        vset(&c->v[rd], es, idx, xr(c, rn));
        return true;
    case 5:   // SMOV
        if (es >= 2 + (int)q) return false;
        if (q) setx(c, rd, (u64)sx(g(c->v[rn], es, idx), es));
        else setw(c, rd, (uint32_t)sx(g(c->v[rn], es, idx), es));
        return true;
    case 7:   // UMOV
        if (q ? es != 3 : es == 3) return false;
        setx(c, rd, g(c->v[rn], es, idx));
        return true;
    default:
        return false;
    }
}

}  // namespace

bool exec_simd_a(Ctx* c, uint32_t w, uint64_t, Step&) {
    if (bits(w, 31, 31) || bits(w, 28, 24) != 0x0e || (w & 0xff3e0c00) == 0x4e280800) return false;
    const unsigned q = bits(w, 30, 30), u = bits(w, 29, 29);
    const unsigned rd = bits(w, 4, 0), rn = bits(w, 9, 5), rm = bits(w, 20, 16);
    if (bits(w, 21, 21)) {
        if (bits(w, 10, 10)) return three_same(c, w, q, u);
        if (bits(w, 11, 10) == 0) return three_diff(c, w, q, u);
        if (bits(w, 20, 17) == 0) return misc(c, w, q, u);
        if (bits(w, 20, 17) == 8) return across(c, w, q, u);
        return false;
    }
    if (bits(w, 15, 15)) return false;
    const int sz = (int)bits(w, 23, 22);
    if (bits(w, 10, 10)) return sz == 0 && copy(c, w, q, u);   // DUP INS SMOV UMOV
    if (u) {   // EXT
        if (sz || (!q && bits(w, 14, 14))) return false;
        v_ext_ref(&c->v[rd], &c->v[rn], &c->v[rm], (int)bits(w, 14, 11), (int)q);
        return true;
    }
    if (bits(w, 11, 10) == 0) {   // TBL / TBX, 1..4 table registers
        if (sz) return false;
        v_tbl(c, (int)rd, (int)rn, (int)bits(w, 14, 13) + 1, (int)rm, (int)q, (int)bits(w, 12, 12));
        return true;
    }
    if ((bits(w, 14, 12) & 3) == 0 || (sz == 3 && !q)) return false;   // UZP1 TRN1 ZIP1 UZP2 TRN2 ZIP2
    v_perm(&c->v[rd], &c->v[rn], &c->v[rm], (int)bits(w, 14, 12), sz, (q ? 16 : 8) >> sz);
    return true;
}

}  // namespace nxi
