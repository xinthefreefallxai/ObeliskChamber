// SPDX-License-Identifier: GPL-3.0-or-later
// Guest interpreter group "simd_b" (interp.h): AdvSIMD vector forms with bits 28..24 = 01111 (modified immediate, shift by
// immediate, by element), every AdvSIMD scalar form (bit 30 = 1, bits 28..25 = 1111) and the AES / SHA-1 / SHA-256 instructions.
// Semantics as the lifter's (lift/a64.py simd, tier2 neon*.py / x_neon*.py / fp.py / ext.py), through the same helpers: neon.h
// (v_f3e, v_f3v, v_f1v, v_shift, v_shll, v_qshrn, v_mull, v_mul_elem, v_sat_*), cxx_neon1.h (n1_*), cxx_fp.h (fpm_*), fpexact.h
// and cxx.h (crypto). FPSR.QC is not set, as in lifted code (docs/GAPS.md).
#include "interp.h"

#include <type_traits>

#include <nxrecomp/cxx.h>

namespace nxi {
namespace {

#define EV(e) decltype(e)::value

inline V128 vz() { V128 r; r.d[0] = 0; r.d[1] = 0; return r; }
inline int64_t sx(uint64_t v, int es) { return vsext(v, es); }

// f(integral_constant<int, element bits>) for a runtime element size (0..3), so the n1_* templates can be used.
template <class F> uint64_t by_es(int es, F f) {
    switch (es) {
    case 0: return f(std::integral_constant<int, 8>());
    case 1: return f(std::integral_constant<int, 16>());
    case 2: return f(std::integral_constant<int, 32>());
    default: return f(std::integral_constant<int, 64>());
    }
}
template <class F> uint64_t by_b(bool b, F f) { return b ? f(std::true_type()) : f(std::false_type()); }

// Lanewise result: lane i of d = f(lane i of n, lane i of m, old lane i of d), cnt lanes of size es, the rest of d cleared.
template <class F> void lanes(Ctx* c, unsigned d, unsigned n, unsigned m, int es, int cnt, F f) {
    const V128 a = c->v[n], b = c->v[m], o = c->v[d];
    V128 r = vz();
    for (int i = 0; i < cnt; i++) vset(&r, es, i, f(vget(&a, es, i), vget(&b, es, i), vget(&o, es, i)));
    c->v[d] = r;
}
inline uint64_t fb(float x) { return fp_bits32(x); }
inline uint64_t fb(double x) { return fp_bits64(x); }
// The same on single (dbl = 0) or double lanes: f(x, y) gets floats or doubles and returns a float / double.
template <class F> void flanes(Ctx* c, unsigned d, unsigned n, unsigned m, bool dbl, int cnt, F f) {
    lanes(c, d, n, m, dbl ? 3 : 2, cnt, [&](uint64_t a, uint64_t b, uint64_t) {
        return dbl ? fb(f(fp_from_bits64(a), fp_from_bits64(b))) : fb(f(fp_from_bits32((uint32_t)a), fp_from_bits32((uint32_t)b)));
    });
}

// FP -> integer: v already scaled; mode as fp_frint64 (0 nearest-even, 1 away, 2 floor, 3 ceil, 4 zero); AArch64 saturation.
uint64_t f2i(double v, int mode, bool uns, bool d64) {
    v = fp_frint64(v, mode);
    return d64 ? (uns ? f2u64(v) : f2s64(v)) : (uns ? f2u32(v) : f2s32(v));
}
uint64_t cvt_lane(uint64_t a, bool dbl, int mode, bool uns, int fbits) {
    const double x = dbl ? fp_from_bits64(a) : (double)fp_from_bits32((uint32_t)a);
    return f2i(ldexp(x, fbits), mode, uns, dbl);
}
// Integer -> FP: one rounding, then an exact scale by 2^-fbits (the lifter's float(a) / 2^fbits).
uint64_t icvt_lane(uint64_t a, bool dbl, bool uns, int fbits) {
    if (dbl) return fb(ldexp(uns ? (double)a : (double)(int64_t)a, -fbits));
    return fb(ldexpf(uns ? (float)(uint32_t)a : (float)(int32_t)a, -fbits));
}

// SQDMULH / SQRDMULH of two es-sized lanes.
uint64_t qdmulh(uint64_t a, uint64_t b, int es, bool rnd) {
    const int e = 8 << es;
    __int128 p = (__int128)sx(a, es) * sx(b, es) * 2;
    if (rnd) p += (__int128)1 << (e - 1);
    return v_sat_s(p >> e, es);
}

// SQDMULL / SQDMLAL / SQDMLSL (mode 0 / 1 / 2): source lanes es (1, 2) of n from `off`, m lane `bi` (or off + k when bi < 0).
void dmull(Ctx* c, unsigned d, unsigned n, unsigned m, int es, int cnt, int off, int bi, int mode) {
    const V128 a = c->v[n], b = c->v[m], o = c->v[d];
    V128 r = vz();
    for (int k = 0; k < cnt; k++) {
        const uint64_t x = vget(&a, es, off + k), y = vget(&b, es, bi < 0 ? off + k : bi), acc = vget(&o, es + 1, k);
        vset(&r, es + 1, k, es == 1 ? nx::n1_dmul<16>(x, y, acc, mode) : nx::n1_dmul<32>(x, y, acc, mode));
    }
    c->v[d] = r;
}

// AdvSIMDExpandImm; false for the forms the A57 lacks (FP16 FMOV, FMOV double with Q = 0).
bool expand_imm(int op, int cmode, uint64_t imm8, int q, uint64_t& out) {
    uint64_t v = 0;
    switch (cmode >> 1) {
    case 0: case 1: case 2: case 3: v = (imm8 << (8 * (cmode >> 1))) * 0x100000001ull; break;
    case 4: case 5: v = (imm8 << (8 * ((cmode >> 1) & 1))) * 0x0001000100010001ull; break;
    case 6: v = ((cmode & 1) ? (imm8 << 16) | 0xffff : (imm8 << 8) | 0xff) * 0x100000001ull; break;
    default:
        if (!(cmode & 1) && !op) { v = imm8 * 0x0101010101010101ull; break; }
        if (!(cmode & 1)) { for (int i = 0; i < 8; i++) if (imm8 >> i & 1) v |= 0xffull << (8 * i); break; }
        {
            const uint64_t a = imm8 >> 7, b = imm8 >> 6 & 1, cdefgh = imm8 & 0x3f;
            if (!op) v = ((a << 31) | ((b ^ 1) << 30) | ((b ? 0x1full : 0) << 25) | (cdefgh << 19)) * 0x100000001ull;
            else if (q) v = (a << 63) | ((b ^ 1) << 62) | ((b ? 0xffull : 0) << 54) | (cdefgh << 48);
            else return false;
        }
    }
    out = v;
    return true;
}

// ---- shift by immediate (vector and scalar) -------------------------------------------------------------------------------
bool shift_imm(Ctx* c, uint32_t w, bool scalar) {
    const unsigned rd = bits(w, 4, 0), rn = bits(w, 9, 5), immh = bits(w, 22, 19), immhb = bits(w, 22, 16), opc = bits(w, 15, 11);
    const bool u = bits(w, 29, 29), q = bits(w, 30, 30);
    const int es = 31 - __builtin_clz(immh), cnt = scalar ? 1 : (q ? 16 : 8) >> es;
    const int sr = (16 << es) - (int)immhb, sl = (int)immhb - (8 << es);
    V128* D = &c->v[rd];
    const V128* N = &c->v[rn];
    if (opc >= 0x10 && opc <= 0x14) {                            // narrowing and long: the destination / source is es + 1
        if (es == 3) return false;
        if (opc == 0x14) {                                       // SSHLL / USHLL (SXTL / UXTL)
            if (scalar) return false;
            v_shll(D, N, sl, es, u, q);
            return true;
        }
        if (!u && opc < 0x12) {                                  // SHRN / RSHRN: truncating
            if (scalar) return false;
            const V128 a = *N;
            V128 r = q ? *D : vz();
            const int n = 8 >> es;
            for (int k = 0; k < n; k++) {
                unsigned __int128 x = vget(&a, es + 1, k);
                if (opc & 1) x += (unsigned __int128)1 << (sr - 1);
                vset(&r, es, (q ? n : 0) + k, (uint64_t)(x >> sr));
            }
            *D = r;
            return true;
        }
        const int src_signed = !(u && opc >= 0x12), dst_signed = !u;
        if (scalar) v_qshrn_s(D, N, sr, es, opc & 1, src_signed, dst_signed);
        else v_qshrn(D, N, sr, es, opc & 1, src_signed, dst_signed, q);
        return true;
    }
    if (opc == 0x1c || opc == 0x1f) {                            // SCVTF / UCVTF / FCVTZS / FCVTZU, fixed point
        if (es < 2 || (!scalar && es == 3 && !q)) return false;
        const bool dbl = es == 3;
        lanes(c, rd, rn, rn, es, scalar ? 1 : (q ? 16 : 8) >> es, [&](uint64_t a, uint64_t, uint64_t) {
            return opc == 0x1c ? icvt_lane(a, dbl, u, sr) : cvt_lane(a, dbl, 4, u, sr);
        });
        return true;
    }
    const bool qsat = opc == 0x0c || opc == 0x0e;               // SQSHLU / SQSHL / UQSHL: any size, also scalar
    if (scalar ? (es != 3 && !qsat) : (es == 3 && !q)) return false;
    auto run = [&](auto f) { lanes(c, rd, rn, rn, es, cnt, [&](uint64_t a, uint64_t, uint64_t o) { return by_es(es, [&](auto E) { return f(E, a, o); }); }); };
    switch (opc) {
    case 0x00: v_shift(D, N, sr, es, u ? 2 : 1, cnt); return true;                                  // SSHR / USHR
    case 0x02: run([&](auto E, uint64_t a, uint64_t o) { return o + by_b(!u, [&](auto S) { return nx::n1_shr<EV(E), EV(S)>(a, sr); }); }); return true;
    case 0x04: run([&](auto E, uint64_t a, uint64_t) { return by_b(!u, [&](auto S) { return nx::n1_rshr<EV(E), EV(S)>(a, sr); }); }); return true;
    case 0x06: run([&](auto E, uint64_t a, uint64_t o) { return o + by_b(!u, [&](auto S) { return nx::n1_rshr<EV(E), EV(S)>(a, sr); }); }); return true;
    case 0x08:                                                                                      // SRI
        if (!u) return false;
        run([&](auto E, uint64_t a, uint64_t o) { return nx::n1_sri<EV(E)>(a, o, sr); });
        return true;
    case 0x0a:                                                                                      // SHL / SLI
        if (!u) v_shift(D, N, sl, es, 0, cnt);
        else run([&](auto E, uint64_t a, uint64_t o) { return nx::n1_sli<EV(E)>(a, o, sl); });
        return true;
    case 0x0c:                                                                                      // SQSHLU
        if (!u) return false;
        run([&](auto E, uint64_t a, uint64_t) { return nx::n1_qshlu_imm<EV(E)>(a, sl); });
        return true;
    case 0x0e: run([&](auto E, uint64_t a, uint64_t) { return by_b(!u, [&](auto S) { return nx::n1_qshl_imm<EV(E), EV(S)>(a, sl); }); }); return true;
    }
    return false;
}

// ---- by element (vector and scalar) -----------------------------------------------------------------------------------------
bool by_elem(Ctx* c, uint32_t w, bool scalar) {
    const unsigned rd = bits(w, 4, 0), rn = bits(w, 9, 5), opc = bits(w, 15, 12), size = bits(w, 23, 22);
    const unsigned L = bits(w, 21, 21), M = bits(w, 20, 20), H = bits(w, 11, 11);
    const bool u = bits(w, 29, 29), q = bits(w, 30, 30);
    const bool fp = opc == 1 || opc == 5 || opc == 9;            // FMLA, FMLS, FMUL / FMULX
    if (fp) {
        if (!(size & 2) || (u && opc != 9)) return false;
        const bool sz = size & 1;
        if (sz && (L || (!scalar && !q))) return false;
        const unsigned rm = bits(w, 20, 16), idx = sz ? H : (H << 1) | L;
        const int n = scalar ? 1 : sz ? 2 : q ? 4 : 2;
        if (u) {                                                 // FMULX
            const V128 m = c->v[rm];
            const uint64_t e = vget(&m, sz ? 3 : 2, idx);
            flanes(c, rd, rn, rn, sz, n, [&](auto x, auto) { return nx::fpm_mulx(x, decltype(x)(sz ? fp_from_bits64(e) : fp_from_bits32((uint32_t)e))); });
        } else {
            v_f3e(&c->v[rd], &c->v[rn], &c->v[rm], idx, opc == 1 ? F_MLA : opc == 5 ? F_MLS : F_MUL, sz, n);
        }
        return true;
    }
    if (size != 1 && size != 2) return false;
    const int es = size;
    const unsigned rm = es == 1 ? bits(w, 19, 16) : bits(w, 20, 16), idx = es == 1 ? (H << 2) | (L << 1) | M : (H << 1) | L;
    const int cnt = scalar ? 1 : (q ? 16 : 8) >> es;
    if (!u && (opc == 3 || opc == 7 || opc == 11)) {             // SQDMLAL / SQDMLSL / SQDMULL (and "2")
        const int n = scalar ? 1 : 8 >> es;
        dmull(c, rd, rn, rm, es, n, scalar || !q ? 0 : n, (int)idx, opc == 11 ? 0 : opc == 3 ? 1 : 2);
        return true;
    }
    if (!u && (opc == 12 || opc == 13)) {                        // SQDMULH / SQRDMULH
        const V128 m = c->v[rm];
        const uint64_t e = vget(&m, es, idx);
        lanes(c, rd, rn, rn, es, cnt, [&](uint64_t a, uint64_t, uint64_t) { return qdmulh(a, e, es, opc == 13); });
        return true;
    }
    if (scalar) return false;
    if (opc == 2 || opc == 6 || opc == 10) {                     // [SU]MLAL / [SU]MLSL / [SU]MULL (and "2")
        v_mull(&c->v[rd], &c->v[rn], &c->v[rm], es, q, u, opc == 10 ? 0 : opc == 2 ? 1 : 2, (int)idx);
        return true;
    }
    const int acc = !u && opc == 8 ? 0 : u && opc == 0 ? 1 : u && opc == 4 ? 2 : -1;   // MUL / MLA / MLS
    if (acc < 0) return false;
    v_mul_elem(&c->v[rd], &c->v[rn], &c->v[rm], es, (int)idx, acc, cnt);
    return true;
}

// ---- scalar three same / three different / two-register misc / pairwise / copy ------------------------------------------------
bool scalar3(Ctx* c, uint32_t w) {
    const unsigned rd = bits(w, 4, 0), rn = bits(w, 9, 5), rm = bits(w, 20, 16), opc = bits(w, 15, 11);
    const int es = bits(w, 23, 22);
    const bool u = bits(w, 29, 29), a = bits(w, 23, 23), sz = bits(w, 22, 22);
    V128 *D = &c->v[rd], *N = &c->v[rn], *Mv = &c->v[rm];
    if (opc >= 0x18) {                                           // floating point
        const int key = (u << 6) | (a << 5) | (int)opc;
        int op = -1;
        switch (key) {
        case 0x1c: op = F_CMEQ; break;
        case 0x1f: op = F_RECPS; break;
        case 0x3f: op = F_RSQRTS; break;
        case 0x5c: op = F_CMGE; break;
        case 0x7a: op = F_ABD; break;
        case 0x7c: op = F_CMGT; break;
        case 0x1b: flanes(c, rd, rn, rm, sz, 1, [](auto x, auto y) { return nx::fpm_mulx(x, y); }); return true;   // FMULX
        case 0x5d: case 0x7d:                                    // FACGE / FACGT
            lanes(c, rd, rn, rm, sz ? 3 : 2, 1, [&](uint64_t x, uint64_t y, uint64_t) -> uint64_t {
                const double p = fabs(sz ? fp_from_bits64(x) : fp_from_bits32((uint32_t)x));
                const double r = fabs(sz ? fp_from_bits64(y) : fp_from_bits32((uint32_t)y));
                return (key == 0x5d ? p >= r : p > r) ? ~0ull : 0;
            });
            return true;
        default: return false;
        }
        v_f3v(D, N, Mv, op, sz, 1);
        return true;
    }
    auto run = [&](auto f) { lanes(c, rd, rn, rm, es, 1, f); };
    switch (opc) {
    case 0x01: run([&](uint64_t x, uint64_t y, uint64_t) { return u ? v_sat_u((__int128)x + y, es) : v_sat_s((__int128)sx(x, es) + sx(y, es), es); }); return true;
    case 0x05: run([&](uint64_t x, uint64_t y, uint64_t) { return u ? v_sat_u((__int128)x - y, es) : v_sat_s((__int128)sx(x, es) - sx(y, es), es); }); return true;
    case 0x09: case 0x0b:                                        // SQSHL / UQSHL / SQRSHL / UQRSHL (register)
        run([&](uint64_t x, uint64_t y, uint64_t) {
            return by_es(es, [&](auto E) { return by_b(!u, [&](auto S) { return by_b(opc == 0x0b, [&](auto R) {
                return nx::n1_shl_reg<EV(E), EV(S), true, EV(R)>(x, y); }); }); });
        });
        return true;
    case 0x16:                                                   // SQDMULH / SQRDMULH
        if (es != 1 && es != 2) return false;
        run([&](uint64_t x, uint64_t y, uint64_t) { return qdmulh(x, y, es, u); });
        return true;
    }
    if (es != 3) return false;                                   // the rest are D only
    switch (opc) {
    case 0x06: v_i3v(D, N, Mv, u ? I_CMHI : I_CMGT, 3, 1); return true;
    case 0x07: v_i3v(D, N, Mv, u ? I_CMHS : I_CMGE, 3, 1); return true;
    case 0x10: v_i3v(D, N, Mv, u ? I_SUB : I_ADD, 3, 1); return true;
    case 0x11: v_i3v(D, N, Mv, u ? I_CMEQ : I_CMTST, 3, 1); return true;
    case 0x08: case 0x0a:                                        // SSHL / USHL / SRSHL / URSHL
        run([&](uint64_t x, uint64_t y, uint64_t) {
            return by_b(!u, [&](auto S) { return by_b(opc == 0x0a, [&](auto R) { return nx::n1_shl_reg<64, EV(S), false, EV(R)>(x, y); }); });
        });
        return true;
    }
    return false;
}

bool scalar_diff(Ctx* c, uint32_t w) {                           // SQDMLAL / SQDMLSL / SQDMULL
    const unsigned opc = bits(w, 15, 12), es = bits(w, 23, 22);
    if (bits(w, 29, 29) || (es != 1 && es != 2) || (opc != 9 && opc != 11 && opc != 13)) return false;
    dmull(c, bits(w, 4, 0), bits(w, 9, 5), bits(w, 20, 16), es, 1, 0, -1, opc == 13 ? 0 : opc == 9 ? 1 : 2);
    return true;
}

bool scalar_misc(Ctx* c, uint32_t w) {
    const unsigned rd = bits(w, 4, 0), rn = bits(w, 9, 5), opc = bits(w, 16, 12);
    const int es = bits(w, 23, 22);
    const bool u = bits(w, 29, 29), a = bits(w, 23, 23), sz = bits(w, 22, 22);
    V128 *D = &c->v[rd], *N = &c->v[rn];
    auto run = [&](int les, auto f) { lanes(c, rd, rn, rn, les, 1, f); };
    if (opc >= 0x0c && opc != 0x12 && opc != 0x14) {             // floating point
        const int key = (u << 6) | (a << 5) | (int)opc;
        int op1 = -1, mode = -1;
        switch (key) {
        case 0x2c: op1 = F1_CMGT0; break;
        case 0x2d: op1 = F1_CMEQ0; break;
        case 0x2e: op1 = F1_CMLT0; break;
        case 0x6c: op1 = F1_CMGE0; break;
        case 0x6d: op1 = F1_CMLE0; break;
        case 0x1d: op1 = F1_SCVTF; break;
        case 0x5d: op1 = F1_UCVTF; break;
        case 0x3d: op1 = F1_RECPE; break;
        case 0x7d: op1 = F1_RSQRTE; break;
        case 0x1a: case 0x5a: mode = 0; break;                   // FCVTN[SU]
        case 0x1b: case 0x5b: mode = 2; break;                   // FCVTM[SU]
        case 0x1c: case 0x5c: mode = 1; break;                   // FCVTA[SU]
        case 0x3a: case 0x7a: mode = 3; break;                   // FCVTP[SU]
        case 0x3b: case 0x7b: mode = 4; break;                   // FCVTZ[SU]
        case 0x3f:                                               // FRECPX
            flanes(c, rd, rn, rn, sz, 1, [](auto x, auto) { return nx::fpm_recpx(x); });
            return true;
        case 0x56:                                               // FCVTXN s, d
            if (!sz) return false;
            run(3, [](uint64_t x, uint64_t, uint64_t) { return fb(nx::fpm_fcvtxn(fp_from_bits64(x))); });
            return true;
        default: return false;
        }
        if (op1 >= 0) v_f1v(D, N, op1, sz, 1);
        else run(sz ? 3 : 2, [&](uint64_t x, uint64_t, uint64_t) { return cvt_lane(x, sz, mode, u, 0); });
        return true;
    }
    switch (opc) {
    case 0x03:                                                   // SUQADD / USQADD
        run(es, [&](uint64_t x, uint64_t, uint64_t o) { return u ? v_sat_u((__int128)o + sx(x, es), es) : v_sat_s((__int128)sx(o, es) + x, es); });
        return true;
    case 0x07:                                                   // SQABS / SQNEG
        run(es, [&](uint64_t x, uint64_t, uint64_t) { const __int128 v = sx(x, es); return v_sat_s(u ? -v : v < 0 ? -v : v, es); });
        return true;
    case 0x12: case 0x14:                                        // SQXTUN / SQXTN / UQXTN
        if (es == 3 || (opc == 0x12 && !u)) return false;
        {
            const uint64_t x = vget(N, es + 1, 0);
            V128 r = vz();
            vset(&r, es, 0, opc == 0x12 ? v_sat_u(sx(x, es + 1), es) : u ? v_sat_u(x, es) : v_sat_s(sx(x, es + 1), es));
            *D = r;
        }
        return true;
    }
    if (es != 3) return false;
    switch ((u << 5) | opc) {
    case 0x08: run(3, [](uint64_t x, uint64_t, uint64_t) { return (int64_t)x > 0 ? ~0ull : 0; }); return true;     // CMGT #0
    case 0x28: run(3, [](uint64_t x, uint64_t, uint64_t) { return (int64_t)x >= 0 ? ~0ull : 0; }); return true;    // CMGE #0
    case 0x09: v_i1v(D, N, I1_CMEQ0, 3, 1); return true;
    case 0x29: run(3, [](uint64_t x, uint64_t, uint64_t) { return (int64_t)x <= 0 ? ~0ull : 0; }); return true;    // CMLE #0
    case 0x0a: run(3, [](uint64_t x, uint64_t, uint64_t) { return (int64_t)x < 0 ? ~0ull : 0; }); return true;     // CMLT #0
    case 0x0b: v_i1v(D, N, I1_ABS, 3, 1); return true;
    case 0x2b: v_i1v(D, N, I1_NEG, 3, 1); return true;
    }
    return false;
}

bool scalar_pair(Ctx* c, uint32_t w) {
    const unsigned rd = bits(w, 4, 0), rn = bits(w, 9, 5), opc = bits(w, 16, 12);
    const bool u = bits(w, 29, 29), a = bits(w, 23, 23), sz = bits(w, 22, 22);
    const V128 n = c->v[rn];
    V128 r = vz();
    if (!u) {                                                    // ADDP d, v.2d
        if (opc != 0x1b || bits(w, 23, 22) != 3) return false;
        r.d[0] = n.d[0] + n.d[1];
    } else {
        const int kind = opc == 0x0d && !a ? 0 : opc == 0x0c ? 1 : opc == 0x0f ? 2 : -1;   // FADDP, FMAXNMP / FMINNMP, FMAXP / FMINP
        if (kind < 0) return false;
        if (sz) r.df[0] = kind ? fp_maxmin64(n.df[0], n.df[1], a, kind == 1) : fp_add64(n.df[0], n.df[1]);
        else r.f[0] = kind ? fp_maxmin32(n.f[0], n.f[1], a, kind == 1) : fp_add32(n.f[0], n.f[1]);
    }
    c->v[rd] = r;
    return true;
}

bool crypto_sha(Ctx* c, uint32_t w) {
    const unsigned rd = bits(w, 4, 0), rn = bits(w, 9, 5), rm = bits(w, 20, 16);
    V128 &d = c->v[rd], n = c->v[rn], m = c->v[rm];
    if (bits(w, 21, 21) == 0) {                                  // three registers
        switch (bits(w, 14, 12)) {
        case 0: d = nx::sha1c(d, n.w[0], m); return true;
        case 1: d = nx::sha1p(d, n.w[0], m); return true;
        case 2: d = nx::sha1m(d, n.w[0], m); return true;
        case 3: d = nx::sha1su0(d, n, m); return true;
        case 4: d = nx::sha256h(d, n, m); return true;
        case 5: d = nx::sha256h2(d, n, m); return true;
        case 6: d = nx::sha256su1(d, n, m); return true;
        }
        return false;
    }
    switch (bits(w, 16, 12)) {                                   // two registers
    case 0: { V128 r = vz(); r.w[0] = nx::sha1h(n.w[0]); d = r; return true; }
    case 1: d = nx::sha1su1(d, n); return true;
    case 2: d = nx::sha256su0(d, n); return true;
    }
    return false;
}

bool scalar(Ctx* c, uint32_t w) {
    if (bits(w, 24, 24)) {                                       // 11111: by element, shift by immediate
        if (!bits(w, 10, 10)) return by_elem(c, w, true);
        return !bits(w, 23, 23) && bits(w, 22, 19) && shift_imm(c, w, true);
    }
    if ((w & 0xffe08c00) == 0x5e000000 || (w & 0xfffe0c00) == 0x5e280800) return crypto_sha(c, w);
    if (!bits(w, 21, 21)) {                                      // copy: DUP (element) to scalar
        if ((w & 0xffe0fc00) != 0x5e000400) return false;
        const unsigned imm5 = bits(w, 20, 16);
        const int es = __builtin_ctz(imm5 | 0x20);
        if (es > 3) return false;
        const V128 n = c->v[bits(w, 9, 5)];
        V128 r = vz();
        vset(&r, es, 0, vget(&n, es, imm5 >> (es + 1)));
        c->v[bits(w, 4, 0)] = r;
        return true;
    }
    if (bits(w, 10, 10)) return scalar3(c, w);
    if (!bits(w, 11, 11)) return scalar_diff(c, w);
    if (bits(w, 20, 17) == 0) return scalar_misc(c, w);
    if (bits(w, 20, 17) == 8) return scalar_pair(c, w);
    return false;
}

#undef EV

}  // namespace

bool exec_simd_b(Ctx* c, uint32_t w, uint64_t, Step&) {
    if ((w & 0xff3e0c00) == 0x4e280800) {                        // AESE / AESD / AESMC / AESIMC
        const unsigned op = bits(w, 16, 12);
        if (bits(w, 23, 22) || op < 4 || op > 7) return false;
        V128 &d = c->v[bits(w, 4, 0)], n = c->v[bits(w, 9, 5)];
        d = op == 4 ? nx::aese(d, n) : op == 5 ? nx::aesd(d, n) : op == 6 ? nx::aesmc(n) : nx::aesimc(n);
        return true;
    }
    if (bits(w, 31, 31)) return false;
    if (bits(w, 30, 30) && bits(w, 28, 25) == 0xf) return scalar(c, w);
    if (bits(w, 28, 24) != 0x0f) return false;
    if (!bits(w, 10, 10)) return by_elem(c, w, false);
    if (bits(w, 23, 23)) return false;
    if (bits(w, 22, 19)) return shift_imm(c, w, false);
    if (bits(w, 11, 11)) return false;                           // modified immediate (o2 = 1: FP16 FMOV)
    const unsigned rd = bits(w, 4, 0), cmode = bits(w, 15, 12), op = bits(w, 29, 29), q = bits(w, 30, 30);
    uint64_t imm;
    if (!expand_imm(op, cmode, (bits(w, 18, 16) << 5) | bits(w, 9, 5), q, imm)) return false;
    V128 r = c->v[rd];
    const bool logic = cmode < 12 && (cmode & 1);                // ORR / BIC (immediate)
    for (int i = 0; i < 2; i++) r.d[i] = !logic ? (op && cmode != 14 && cmode != 15 ? ~imm : imm) : op ? r.d[i] & ~imm : r.d[i] | imm;
    if (!q) r.d[1] = 0;
    c->v[rd] = r;
    return true;
}

}  // namespace nxi
