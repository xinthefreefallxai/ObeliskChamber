// SPDX-License-Identifier: GPL-3.0-or-later
// Guest interpreter group "fp" (interp.h): scalar floating point, FP <-> integer and FP <-> fixed point (bit 30 = 0, bits 28..24 =
// 11110 or 11111). Semantics as the lifter's (recomp/nxrecomp/lift/a64.py Lifter.fpsimd) with the same fpexact.h / ctx.h helpers:
// FPCR is not honoured (round to nearest, no flush-to-zero, FPCR.DN = 0). Half precision only for FCVT (no FEAT_FP16 on the A57).
#include "interp.h"

#include <cstring>

namespace nxi {
namespace {

template <class F> F get(const Ctx* c, unsigned r) { F x; std::memcpy(&x, &c->v[r], sizeof x); return x; }
// A scalar write zeroes the rest of the register.
template <class T> void put(Ctx* c, unsigned r, T x) { V128 t{}; std::memcpy(&t, &x, sizeof x); c->v[r] = t; }

// float / double overloads of the fpexact.h helpers, so one template serves both precisions.
float add(float a, float b) { return fp_add32(a, b); }   double add(double a, double b) { return fp_add64(a, b); }
float sub(float a, float b) { return fp_sub32(a, b); }   double sub(double a, double b) { return fp_sub64(a, b); }
float mul(float a, float b) { return fp_mul32(a, b); }   double mul(double a, double b) { return fp_mul64(a, b); }
float div(float a, float b) { return fp_div32(a, b); }   double div(double a, double b) { return fp_div64(a, b); }
float neg(float a) { return fp_neg32(a); }               double neg(double a) { return fp_neg64(a); }
float fab(float a) { return fp_abs32(a); }               double fab(double a) { return fp_abs64(a); }
float sqr(float a) { return fp_sqrt32(a); }              double sqr(double a) { return fp_sqrt64(a); }
float fma3(float n, float m, float a) { return fp_fma32(n, m, a); }
double fma3(double n, double m, double a) { return fp_fma64(n, m, a); }
float maxmin(float a, float b, int mn, int num) { return fp_maxmin32(a, b, mn, num); }
double maxmin(double a, double b, int mn, int num) { return fp_maxmin64(a, b, mn, num); }
float frint(float a, int m) { return fp_frint32(a, m); } double frint(double a, int m) { return fp_frint64(a, m); }

// The ops whose operands and result have the precision of ptype (0 single, 1 double); w is already known to be in the group.
template <class F> bool same_type(Ctx* c, uint32_t w) {
    const unsigned rd = bits(w, 4, 0), rn = bits(w, 9, 5), rm = bits(w, 20, 16);
    const F a = get<F>(c, rn), b = get<F>(c, rm);
    if (bits(w, 24, 24)) {                                         // FMADD a + n*m, FMSUB a - n*m, FNMADD -a - n*m, FNMSUB n*m - a
        const F r = get<F>(c, bits(w, 14, 10));                    // (FPNeg operands: a NaN taken from them keeps the flipped sign)
        switch (bits(w, 21, 21) * 2 + bits(w, 15, 15)) {
        case 0: put(c, rd, fma3(a, b, r)); break;
        case 1: put(c, rd, fma3(neg(a), b, r)); break;
        case 2: put(c, rd, fma3(neg(a), b, neg(r))); break;
        default: put(c, rd, fma3(a, b, neg(r))); break;
        }
        return true;
    }
    if (bits(w, 14, 10) == 0x10) {                                 // 1-source (FCVT handled by the caller)
        const unsigned op = bits(w, 20, 15);
        if (op == 0) put(c, rd, a);                                // FMOV: bit copy
        else if (op == 1) put(c, rd, fab(a));                      // FABS / FNEG: sign bit only, no quieting
        else if (op == 2) put(c, rd, neg(a));
        else if (op == 3) put(c, rd, sqr(a));
        else if (op >= 8 && op <= 15 && op != 13)                  // FRINTN P M Z A, X, I (X and I: the mode = nearest-even)
            put(c, rd, frint(a, "\0\3\2\4\1\0\0\0"[op - 8]));
        else return false;
        return true;
    }
    if (bits(w, 13, 10) == 8) {                                    // FCMP / FCMPE, with #0.0 when bit 3 is set
        if (bits(w, 15, 14) || bits(w, 2, 0)) return false;
        fcmp(c, (double)a, bits(w, 3, 3) ? 0.0 : (double)b);
        return true;
    }
    if (bits(w, 12, 10) == 4) {                                    // FMOV immediate (VFPExpandImm)
        if (bits(w, 9, 5)) return false;
        const uint64_t i8 = bits(w, 20, 13), b6 = (i8 >> 6) & 1, s = i8 >> 7;
        if (sizeof(F) == 4) put(c, rd, (uint32_t)(s << 31 | (b6 ^ 1) << 30 | (b6 ? 0x1fu : 0) << 25 | (i8 & 0x3f) << 19));
        else put(c, rd, s << 63 | (b6 ^ 1) << 62 | (b6 ? 0xffull : 0) << 54 | (i8 & 0x3f) << 48);
        return true;
    }
    switch (bits(w, 11, 10)) {
    case 1:                                                        // FCCMP / FCCMPE
        if (cond(c, (int)bits(w, 15, 12))) fcmp(c, (double)a, (double)b);
        else set_nzcv(c, (int)bits(w, 3, 0));
        return true;
    case 2: {                                                      // 2-source
        const unsigned op = bits(w, 15, 12);
        if (op == 0) put(c, rd, mul(a, b));
        else if (op == 1) put(c, rd, div(a, b));
        else if (op == 2) put(c, rd, add(a, b));
        else if (op == 3) put(c, rd, sub(a, b));
        else if (op <= 7) put(c, rd, maxmin(a, b, op & 1, op >> 1 & 1));   // FMAX FMIN FMAXNM FMINNM
        else if (op == 8) put(c, rd, neg(mul(a, b)));                       // FNMUL: the sign flips after the product
        else return false;
        return true;
    }
    case 3: put(c, rd, cond(c, (int)bits(w, 15, 12)) ? a : b); return true;   // FCSEL: bit copy
    default: return false;
    }
}

// FP -> integer: round (0 nearest-even, 1 ceiling, 2 floor, 3 towards zero, 4 ties away), then saturate (ctx.h f2s32..f2u64).
uint64_t to_int(double x, int mode, bool u, bool sf) {
    x = mode == 0 ? rint(x) : mode == 1 ? ceil(x) : mode == 2 ? floor(x) : mode == 3 ? trunc(x) : round(x);
    return sf ? (u ? f2u64(x) : f2s64(x)) : (u ? f2u32(x) : f2s32(x));
}

// SCVTF / UCVTF: one rounding, then an exact scale by 2^-fbits (fbits 0: none).
template <class F> F from_int(Ctx* c, uint32_t w, int fbits) {
    const unsigned rn = bits(w, 9, 5);
    const bool sf = bits(w, 31, 31), u = bits(w, 16, 16);
    const uint64_t x = xr(c, rn);
    F r = sf ? (u ? (F)x : (F)(int64_t)x) : (u ? (F)(uint32_t)x : (F)(int32_t)(uint32_t)x);
    return fbits ? r * (F)ldexp(1.0, -fbits) : r;
}

}  // namespace

bool exec_fp(Ctx* c, uint32_t w, uint64_t, Step&) {
    if (bits(w, 30, 30) || bits(w, 29, 29) || bits(w, 28, 25) != 0xf) return false;   // S = 1: unallocated
    const unsigned rd = bits(w, 4, 0), rn = bits(w, 9, 5), ty = bits(w, 23, 22);
    const bool sf = bits(w, 31, 31);
    if (bits(w, 24, 24)) {                                         // 3-source
        if (sf || ty > 1) return false;
        return ty ? same_type<double>(c, w) : same_type<float>(c, w);
    }
    const unsigned rmode = bits(w, 20, 19), opc = bits(w, 18, 16);
    if (!bits(w, 21, 21)) {                                        // FP <-> fixed point
        const int fbits = 64 - (int)bits(w, 15, 10);
        if (ty > 1 || (!sf && fbits > 32)) return false;
        if (rmode == 0 && (opc == 2 || opc == 3)) {
            if (ty) put(c, rd, from_int<double>(c, w, fbits)); else put(c, rd, from_int<float>(c, w, fbits));
        } else if (rmode == 3 && opc <= 1) {                       // FCVTZS / FCVTZU: exact scale by 2^fbits, then truncate
            const double x = (ty ? get<double>(c, rn) : (double)get<float>(c, rn)) * ldexp(1.0, fbits);
            const uint64_t r = to_int(x, 3, opc, sf);
            if (sf) setx(c, rd, r); else setw(c, rd, (uint32_t)r);
        } else return false;
        return true;
    }
    if (bits(w, 15, 10) == 0) {                                    // FP <-> integer
        if (opc >= 6) {                                            // FMOV
            if (ty == 2 && rmode == 1 && sf) {                     // the top half of a vector: Xd <- Vn.d[1] / Vd.d[1] <- Xn
                if (opc == 6) setx(c, rd, c->v[rn].d[1]); else c->v[rd].d[1] = xr(c, rn);
                return true;
            }
            if (rmode || ty != (unsigned)sf) return false;         // W <-> S, X <-> D (FP16 forms refused)
            if (opc == 6) setx(c, rd, sf ? c->v[rn].d[0] : c->v[rn].w[0]);
            else if (sf) put(c, rd, xr(c, rn));
            else put(c, rd, wr(c, rn));
            return true;
        }
        if (ty > 1) return false;
        if (opc == 2 || opc == 3) {                                // SCVTF / UCVTF
            if (rmode) return false;
            if (ty) put(c, rd, from_int<double>(c, w, 0)); else put(c, rd, from_int<float>(c, w, 0));
            return true;
        }
        int mode;                                                  // FCVT{N,P,M,Z}{S,U} (opcode 0 / 1), FCVTA{S,U} (opcode 4 / 5)
        if (opc <= 1) mode = (int)rmode;
        else if (rmode == 0) mode = 4;
        else return false;
        const uint64_t r = to_int(ty ? get<double>(c, rn) : (double)get<float>(c, rn), mode, opc & 1, sf);
        if (sf) setx(c, rd, r); else setw(c, rd, (uint32_t)r);
        return true;
    }
    if (sf) return false;                                          // M = 1: unallocated
    if (bits(w, 14, 10) == 0x10) {                                 // FCVT between half, single and double
        const unsigned op = bits(w, 20, 15);
        if (op == 4 || op == 5 || op == 7) {
            if (ty == 0 && op == 5) put(c, rd, fp_s2d(get<float>(c, rn)));
            else if (ty == 1 && op == 4) put(c, rd, fp_d2s(get<double>(c, rn)));
            else if (ty <= 1 && op == 7) put(c, rd, ty ? f64_to_half(get<double>(c, rn)) : f32_to_half(get<float>(c, rn)));
            else if (ty == 3 && op == 4) put(c, rd, half_to_f32(get<uint16_t>(c, rn)));
            else if (ty == 3 && op == 5) put(c, rd, half_to_f64(get<uint16_t>(c, rn)));
            else return false;
            return true;
        }
    }
    if (ty > 1) return false;
    return ty ? same_type<double>(c, w) : same_type<float>(c, w);
}

}  // namespace nxi
