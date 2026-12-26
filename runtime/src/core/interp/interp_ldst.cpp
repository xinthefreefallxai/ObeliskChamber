// SPDX-License-Identifier: GPL-3.0-or-later
// Guest interpreter group "ldst" (interp.h): every load and store (op0 = x1x0). GPR and FP / SIMD single registers in all
// addressing modes, literals, pairs, exclusives, load-acquire / store-release (and LRCPC), LSE atomics, AdvSIMD structures.
// Semantics as the lifter's (recomp/nxrecomp/lift/a64.py loadstore, tier2/x_ldst.py, lse.py; ctx.h's exclusive monitor).
// Register writeback happens after the access: a load with Rt == Rn ends with the written-back address, a store stores the
// original Rt (as Unicorn). Like lifted code, atomics do not check alignment, except the 128-bit ones (LDXP / CASP of X
// registers), which refuse a misaligned address instead of faulting on the host (cmpxchg16b).
#include "interp.h"

#include <cstring>
#include <type_traits>

namespace nxi {
namespace {

uint64_t ldz(uint64_t a, unsigned sz) {        // zero-extended load of 1 << sz bytes
    switch (sz) {
    case 0: return rd8(a);
    case 1: return rd16(a);
    case 2: return rd32(a);
    default: return rd64(a);
    }
}
int64_t lds(uint64_t a, unsigned sz) { return sext(ldz(a, sz), 8 << sz); }
void stz(uint64_t a, unsigned sz, uint64_t v) {
    switch (sz) {
    case 0: wr8(a, (uint8_t)v); break;
    case 1: wr16(a, (uint16_t)v); break;
    case 2: wr32(a, (uint32_t)v); break;
    default: wr64(a, v); break;
    }
}

// LSE ld<op> / swp: returns the old value. op: 0 add, 1 clr, 2 eor, 3 set, 4 smax, 5 smin, 6 umax, 7 umin, 8 swp.
template <class T>
uint64_t amo(uint64_t a, unsigned op, T v) {
    T* p = reinterpret_cast<T*>(a);
    switch (op) {
    case 0: return __atomic_fetch_add(p, v, __ATOMIC_SEQ_CST);
    case 1: return __atomic_fetch_and(p, (T)~v, __ATOMIC_SEQ_CST);
    case 2: return __atomic_fetch_xor(p, v, __ATOMIC_SEQ_CST);
    case 3: return __atomic_fetch_or(p, v, __ATOMIC_SEQ_CST);
    case 8: return __atomic_exchange_n(p, v, __ATOMIC_SEQ_CST);
    default: break;
    }
    using S = std::make_signed_t<T>;
    T old = __atomic_load_n(p, __ATOMIC_RELAXED);
    for (;;) {
        bool take = op == 4 ? (S)v > (S)old : op == 5 ? (S)v < (S)old : op == 6 ? v > old : v < old;
        if (__atomic_compare_exchange_n(p, &old, take ? v : old, false, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) return old;
    }
}
template <class T>
uint64_t cas(uint64_t a, T e, T n) {
    __atomic_compare_exchange_n(reinterpret_cast<T*>(a), &e, n, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return e;
}
uint64_t ld_acq(uint64_t a, unsigned sz) {
    switch (sz) {
    case 0: return __atomic_load_n((uint8_t*)a, __ATOMIC_ACQUIRE);
    case 1: return __atomic_load_n((uint16_t*)a, __ATOMIC_ACQUIRE);
    case 2: return __atomic_load_n((uint32_t*)a, __ATOMIC_ACQUIRE);
    default: return __atomic_load_n((uint64_t*)a, __ATOMIC_ACQUIRE);
    }
}
void st_rel(uint64_t a, unsigned sz, uint64_t v) {     // seq_cst, as the lifter's STLR (see a64.py)
    switch (sz) {
    case 0: __atomic_store_n((uint8_t*)a, (uint8_t)v, __ATOMIC_SEQ_CST); break;
    case 1: __atomic_store_n((uint16_t*)a, (uint16_t)v, __ATOMIC_SEQ_CST); break;
    case 2: __atomic_store_n((uint32_t*)a, (uint32_t)v, __ATOMIC_SEQ_CST); break;
    default: __atomic_store_n((uint64_t*)a, v, __ATOMIC_SEQ_CST); break;
    }
}

// LSE atomics: size 111 0 00 A R 1 Rs o3 opc 00 Rn Rt (LDAPR is o3 = 1, opc = 100).
bool lse(Ctx* c, uint32_t w) {
    const unsigned sz = bits(w, 31, 30), rs = bits(w, 20, 16), rt = bits(w, 4, 0), opc = bits(w, 14, 12);
    const uint64_t a = xsp(c, bits(w, 9, 5));
    unsigned op = opc;
    if (bits(w, 15, 15)) {
        if (opc == 4) {                                            // LDAPR
            if (bits(w, 23, 22) != 2 || rs != 31) return false;
            setx(c, rt, ld_acq(a, sz));
            return true;
        }
        if (opc) return false;
        op = 8;                                                    // SWP
    }
    const uint64_t v = xr(c, rs);
    uint64_t o;
    switch (sz) {
    case 0: o = amo<uint8_t>(a, op, (uint8_t)v); break;
    case 1: o = amo<uint16_t>(a, op, (uint16_t)v); break;
    case 2: o = amo<uint32_t>(a, op, (uint32_t)v); break;
    default: o = amo<uint64_t>(a, op, v); break;
    }
    setx(c, rt, o);
    return true;
}

// Exclusives, LDAR / STLR, CAS, CASP: size 001000 o2 L o1 Rs o0 Rt2 Rn Rt.
bool excl(Ctx* c, uint32_t w) {
    const unsigned sz = bits(w, 31, 30), o2 = bits(w, 23, 23), load = bits(w, 22, 22), o1 = bits(w, 21, 21);
    const unsigned rs = bits(w, 20, 16), rt2 = bits(w, 14, 10), rt = bits(w, 4, 0);
    const uint64_t a = xsp(c, bits(w, 9, 5));
    if (o1 && !o2 && sz < 2) {                                     // CASP: register pairs, even numbered
        if ((rs | rt) & 1) return false;
        if (sz == 0) {
            const uint64_t e = cas<uint64_t>(a, (uint64_t)wr(c, rs) | (uint64_t)wr(c, rs + 1) << 32,
                                             (uint64_t)wr(c, rt) | (uint64_t)wr(c, rt + 1) << 32);
            setw(c, rs, (uint32_t)e);
            setw(c, rs + 1, (uint32_t)(e >> 32));
        } else {
            if (a & 15) return false;
            unsigned __int128 e = (unsigned __int128)xr(c, rs + 1) << 64 | xr(c, rs);
            const unsigned __int128 n = (unsigned __int128)xr(c, rt + 1) << 64 | xr(c, rt);
            __atomic_compare_exchange_n(reinterpret_cast<unsigned __int128*>(a), &e, n, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
            setx(c, rs, (uint64_t)e);
            setx(c, rs + 1, (uint64_t)(e >> 64));
        }
        return true;
    }
    if (o1) {
        if (o2) {                                                  // CAS
            const uint64_t e = xr(c, rs), n = xr(c, rt);
            uint64_t o;
            switch (sz) {
            case 0: o = cas<uint8_t>(a, (uint8_t)e, (uint8_t)n); break;
            case 1: o = cas<uint16_t>(a, (uint16_t)e, (uint16_t)n); break;
            case 2: o = cas<uint32_t>(a, (uint32_t)e, (uint32_t)n); break;
            default: o = cas<uint64_t>(a, e, n); break;
            }
            setx(c, rs, o);
            return true;
        }
        if (load) {                                                // LDXP: 2 x 32 = one 64-bit access, 2 x 64 = 128-bit
            if (sz == 2) {
                const uint64_t v = __atomic_load_n((uint64_t*)a, __ATOMIC_ACQUIRE);
                c->ex_addr = a;
                c->ex_val = v;
                setw(c, rt, (uint32_t)v);
                setw(c, rt2, (uint32_t)(v >> 32));
            } else {
                if (a & 15) return false;
                uint64_t lo, hi;
                ldxp128(c, a, &lo, &hi);
                setx(c, rt, lo);
                setx(c, rt2, hi);
            }
        } else {
            setw(c, rs, sz == 2 ? stxp32(c, a, wr(c, rt), wr(c, rt2)) : stxp64(c, a, xr(c, rt), xr(c, rt2)));
        }
        return true;
    }
    if (o2) {                                                      // LDAR / STLR (o0 = 0: LDLAR / STLLR, ARMv8.1 LOR)
        if (!bits(w, 15, 15)) return false;
        if (load) setx(c, rt, ld_acq(a, sz));
        else st_rel(a, sz, xr(c, rt));
        return true;
    }
    if (load) {                                                    // LDXR / LDAXR
        c->ex_addr = a;
        c->ex_val = ldz(a, sz);
        setx(c, rt, c->ex_val);
        return true;
    }
    const uint64_t v = xr(c, rt);                                  // STXR / STLXR
    uint32_t r;
    switch (sz) {
    case 0: r = stx8(c, a, (uint8_t)v); break;
    case 1: r = stx16(c, a, (uint16_t)v); break;
    case 2: r = stx32(c, a, (uint32_t)v); break;
    default: r = stx64(c, a, v); break;
    }
    setw(c, rs, r);
    return true;
}

// AdvSIMD structures: 0 Q 00110 S P L R Rm opcode size Rn Rt (S: single structure, P: post-index, Rm = 31: by the size).
bool vstruct(Ctx* c, uint32_t w) {
    const unsigned q = bits(w, 30, 30), post = bits(w, 23, 23), load = bits(w, 22, 22), rm = bits(w, 20, 16);
    const unsigned size = bits(w, 11, 10), rt = bits(w, 4, 0), rn = bits(w, 9, 5);
    if (!post && rm) return false;
    const uint64_t a = xsp(c, rn);
    const unsigned vb = q ? 16 : 8;
    uint64_t total;
    V128 t[4];
    if (!bits(w, 24, 24)) {                                        // multiple structures
        if (bits(w, 21, 21)) return false;
        unsigned rpt, selem;
        switch (bits(w, 15, 12)) {
        case 0: rpt = 1, selem = 4; break;
        case 2: rpt = 4, selem = 1; break;
        case 4: rpt = 1, selem = 3; break;
        case 6: rpt = 3, selem = 1; break;
        case 7: rpt = 1, selem = 1; break;
        case 8: rpt = 1, selem = 2; break;
        case 10: rpt = 2, selem = 1; break;
        default: return false;
        }
        if (size == 3 && !q && selem > 1) return false;
        const unsigned es = 1u << size, n = rpt * selem, lanes = vb / es;
        total = (uint64_t)n * vb;
        if (load) for (unsigned i = 0; i < n; i++) vzero(&t[i]);
        uint64_t off = 0;
        for (unsigned r = 0; r < rpt; r++)                         // element e of structure s: register r + s, lane e
            for (unsigned e = 0; e < lanes; e++)
                for (unsigned s = 0; s < selem; s++, off += es) {
                    if (load) std::memcpy(t[r + s].b + e * es, (void*)(a + off), es);
                    else std::memcpy((void*)(a + off), c->v[(rt + r + s) & 31].b + e * es, es);
                }
        if (load) for (unsigned i = 0; i < n; i++) c->v[(rt + i) & 31] = t[i];
    } else {                                                       // single structure: one lane, or LDnR
        const unsigned op = bits(w, 15, 13), s_bit = bits(w, 12, 12);
        const unsigned selem = ((op & 1) << 1 | bits(w, 21, 21)) + 1;
        unsigned sc = op >> 1, idx = 0;
        switch (sc) {
        case 0: idx = q << 3 | s_bit << 2 | size; break;
        case 1: if (size & 1) return false; idx = q << 2 | s_bit << 1 | size >> 1; break;
        case 2:
            if (size == 0) idx = q << 1 | s_bit;
            else if (size == 1 && !s_bit) sc = 3, idx = q;
            else return false;
            break;
        default:
            if (!load || s_bit) return false;
            sc = size;
            break;
        }
        const unsigned es = 1u << sc;
        total = (uint64_t)selem * es;
        for (unsigned s = 0; s < selem; s++) {
            V128& v = c->v[(rt + s) & 31];
            const uint64_t ea = a + s * es;
            if (op >> 1 == 3) {                                    // LDnR: the element in every lane
                vzero(&t[s]);
                for (unsigned e = 0; e < vb / es; e++) std::memcpy(t[s].b + e * es, (void*)ea, es);
            } else if (load) {
                t[s] = v;
                std::memcpy(t[s].b + idx * es, (void*)ea, es);
            } else {
                std::memcpy((void*)ea, v.b + idx * es, es);
            }
        }
        if (load) for (unsigned s = 0; s < selem; s++) c->v[(rt + s) & 31] = t[s];
    }
    if (post) setxsp(c, rn, a + (rm == 31 ? total : c->x[rm]));
    return true;
}

// Pairs: opc 101 V 0 mode L imm7 Rt2 Rn Rt (mode 00 no-allocate, 01 post, 10 offset, 11 pre).
bool pair(Ctx* c, uint32_t w) {
    const unsigned opc = bits(w, 31, 30), v = bits(w, 26, 26), mode = bits(w, 24, 23), load = bits(w, 22, 22);
    const unsigned rt = bits(w, 4, 0), rt2 = bits(w, 14, 10), rn = bits(w, 9, 5);
    if (opc == 3 || (!v && opc == 1 && (!load || mode == 0))) return false;   // LDPSW has no no-allocate form; STGP is MTE
    const unsigned sz = v ? 2 + opc : (opc == 2 ? 3 : 2), nb = 1u << sz;
    const uint64_t base = xsp(c, rn), wbv = base + (uint64_t)(sext(bits(w, 21, 15), 7) << sz);
    const uint64_t a = mode == 1 ? base : wbv;
    if (v) {
        if (load) {
            const V128 t1 = rdv(a, (int)nb), t2 = rdv(a + nb, (int)nb);
            c->v[rt] = t1;
            c->v[rt2] = t2;
        } else {
            wrv(a, &c->v[rt], (int)nb);
            wrv(a + nb, &c->v[rt2], (int)nb);
        }
    } else if (load) {
        const uint64_t t1 = opc == 1 ? (uint64_t)lds(a, 2) : ldz(a, sz), t2 = opc == 1 ? (uint64_t)lds(a + 4, 2) : ldz(a + nb, sz);
        setx(c, rt2, t2);
        setx(c, rt, t1);
    } else {
        const uint64_t t1 = xr(c, rt), t2 = xr(c, rt2);
        stz(a, sz, t1);
        stz(a + nb, sz, t2);
    }
    if (mode & 1) setxsp(c, rn, wbv);
    return true;
}

// Single register: size 111 V 0 U opc ... (U = 1: unsigned imm12; else imm9 forms, register offset, atomics).
bool single(Ctx* c, uint32_t w) {
    const unsigned size = bits(w, 31, 30), v = bits(w, 26, 26), opc = bits(w, 23, 22), rt = bits(w, 4, 0), rn = bits(w, 9, 5);
    unsigned sc = size;
    if (v && (opc & 2)) {
        if (size) return false;
        sc = 4;
    }
    const uint64_t base = xsp(c, rn);
    uint64_t a;
    bool wb = false, plain = true;                                 // plain: an offset form (PRFM allowed)
    if (bits(w, 24, 24)) {
        a = base + ((uint64_t)bits(w, 21, 10) << sc);
    } else if (!bits(w, 21, 21)) {
        const uint64_t imm = (uint64_t)sext(bits(w, 20, 12), 9);
        const unsigned m = bits(w, 11, 10);
        a = m == 1 ? base : base + imm;
        wb = m & 1;
        plain = m == 0;
        if (m == 2 && v) return false;                             // LDTR / STTR: as LDUR / STUR at EL0, no FP forms
    } else if (bits(w, 11, 10) == 2) {
        const unsigned opt = bits(w, 15, 13), rm = bits(w, 20, 16);
        if (!(opt & 2)) return false;
        uint64_t off = xr(c, rm);
        if (opt == 2) off = (uint32_t)off;
        else if (opt == 6) off = (uint64_t)(int64_t)(int32_t)off;
        a = base + (off << (bits(w, 12, 12) ? sc : 0));
    } else {
        return !v && !bits(w, 11, 10) && lse(c, w);
    }
    if (v) {
        const int nb = 1 << sc;
        if (opc & 1) c->v[rt] = rdv(a, nb);
        else wrv(a, &c->v[rt], nb);
    } else if (size == 3 && opc == 2) {
        return plain;                                              // PRFM / PRFUM: no-op
    } else if (opc == 3 && size >= 2) {
        return false;                                              // no LDRSW to W, no LDRS of 64 bits
    } else if (opc == 0) {
        stz(a, size, xr(c, rt));
    } else if (opc == 1) {
        setx(c, rt, ldz(a, size));
    } else {
        const uint64_t s = (uint64_t)lds(a, size);
        if (opc == 2) setx(c, rt, s);
        else setw(c, rt, (uint32_t)s);
    }
    if (wb) setxsp(c, rn, base + (uint64_t)sext(bits(w, 20, 12), 9));
    return true;
}

// Literal (size 011 V 00 imm19 Rt) and LRCPC2 unscaled (size 011001 opc 0 imm9 00 Rn Rt).
bool literal(Ctx* c, uint32_t w, uint64_t pc) {
    const unsigned opc = bits(w, 31, 30), v = bits(w, 26, 26), rt = bits(w, 4, 0);
    if (bits(w, 25, 24) == 1 && !v) {                              // STLUR / LDAPUR / LDAPURS*
        if (bits(w, 21, 21) || bits(w, 11, 10)) return false;
        const unsigned sz = opc, o = bits(w, 23, 22);
        if (o >= 2 && sz >= 5 - o) return false;
        const uint64_t a = xsp(c, bits(w, 9, 5)) + (uint64_t)sext(bits(w, 20, 12), 9);
        if (o == 0) { st_rel(a, sz, xr(c, rt)); return true; }
        const uint64_t x = ld_acq(a, sz);
        if (o == 1) setx(c, rt, x);
        else if (o == 2) setx(c, rt, (uint64_t)sext(x, 8 << sz));
        else setw(c, rt, (uint32_t)sext(x, 8 << sz));
        return true;
    }
    if (bits(w, 25, 24)) return false;
    const uint64_t a = pcrel(pc, pc + (uint64_t)(sext(bits(w, 23, 5), 19) * 4));   // LDR literal: Eden layout, as the lifter
    if (v) {
        if (opc == 3) return false;
        c->v[rt] = rdv(a, 4 << opc);
    } else if (opc == 0) {
        setx(c, rt, rd32(a));
    } else if (opc == 1) {
        setx(c, rt, rd64(a));
    } else if (opc == 2) {
        setx(c, rt, (uint64_t)(int64_t)(int32_t)rd32(a));
    }                                                              // opc 3: PRFM literal, a no-op
    return true;
}

}  // namespace

bool exec_ldst(Ctx* c, uint32_t w, uint64_t pc, Step&) {
    switch (bits(w, 29, 27)) {
    case 1:                                                        // 001: exclusives / ordered (V = 0), AdvSIMD structures (V = 1)
        if (!bits(w, 26, 26)) return !bits(w, 24, 24) && excl(c, w);
        return !bits(w, 31, 31) && vstruct(c, w);
    case 3: return literal(c, w, pc);
    case 5: return pair(c, w);
    case 7: return single(c, w);
    default: return false;                                         // 000 / 010 / 100 / 110 with bit 27 = 1: not on these CPUs
    }
}

}  // namespace nxi
