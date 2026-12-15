// SPDX-License-Identifier: GPL-3.0-or-later
// Guest interpreter group "int" (interp.h): A64 data processing, immediate (op0 = 100x) and register (op0 = x101), ARMv8.0 as
// the Cortex-A57 has it (CRC32 included; later extensions such as PAC, MTE, flag manipulation and CSSC are refused). Semantics
// as the lifter's (recomp/nxrecomp/lift/tier2/int.py): ctx.h's flag and bit helpers, cxx.h's crc32.
#include "interp.h"

#include <nxrecomp/cxx.h>

namespace nxi {
namespace {

inline uint64_t ones(unsigned n) { return n >= 64 ? ~0ull : (1ull << n) - 1; }

// Writes a result of `sf` width (W results zero-extended); `sp`: register 31 is SP rather than XZR.
inline void put(Ctx* c, unsigned rd, uint64_t v, bool sf, bool sp = false) {
    if (!sf) v = (uint32_t)v;
    if (sp) setxsp(c, rd, v); else setx(c, rd, v);
}

// a + b + cin (sub: b inverted, cin 1) at `sf` width, setting NZCV when `s`.
inline uint64_t addc(Ctx* c, uint64_t a, uint64_t b, uint32_t cin, bool sf, bool s) {
    if (s) return sf ? adds64(c, a, b, cin) : adds32(c, (uint32_t)a, (uint32_t)b, cin);
    return a + b + cin;
}

// LSL / LSR / ASR / ROR by an immediate (amount below the width).
inline uint64_t shift(uint64_t v, unsigned type, unsigned n, bool sf) {
    if (!sf) {
        const uint32_t w = (uint32_t)v;
        switch (type) {
        case 0: return (uint32_t)(w << n);
        case 1: return w >> n;
        case 2: return (uint32_t)((int32_t)w >> n);
        default: return ror32(w, n);
        }
    }
    switch (type) {
    case 0: return v << n;
    case 1: return v >> n;
    case 2: return (uint64_t)((int64_t)v >> n);
    default: return ror64(v, n);
    }
}

// UXTB, UXTH, UXTW, UXTX, SXTB, SXTH, SXTW, SXTX.
inline uint64_t extend(uint64_t v, unsigned opt) {
    static const uint8_t width[4] = {8, 16, 32, 64};
    const unsigned n = width[opt & 3];
    return (opt & 4) ? (uint64_t)sext(v, n) : v & ones(n);
}

// DecodeBitMasks for logical immediates: false for the reserved encodings.
bool bitmask(unsigned n, unsigned immr, unsigned imms, bool sf, uint64_t& out) {
    const unsigned key = (n << 6) | (~imms & 0x3f);
    if (!key || (!sf && n)) return false;
    const unsigned len = 31 - __builtin_clz(key), esize = 1u << len, lv = esize - 1;
    const unsigned S = imms & lv, R = immr & lv;
    if (S == lv) return false;
    uint64_t e = ones(S + 1);
    if (R) e = ((e >> R) | (e << (esize - R))) & ones(esize);
    for (unsigned k = esize; k < 64; k *= 2) e |= e << k;
    out = sf ? e : (uint32_t)e;
    return true;
}

bool dp_imm(Ctx* c, uint32_t w, uint64_t pc) {
    const bool sf = bits(w, 31, 31);
    const unsigned rd = bits(w, 4, 0), rn = bits(w, 9, 5);
    switch (bits(w, 25, 23)) {
    case 0: case 1: {                                                    // ADR / ADRP
        const int64_t imm = sext((bits(w, 23, 5) << 2) | bits(w, 30, 29), 21);
        setx(c, rd, pcrel(pc, sf ? (pc & ~0xfffull) + (uint64_t)(imm << 12) : pc + (uint64_t)imm));   // Eden layout, as the lifter
        return true;
    }
    case 2: {                                                            // ADD / SUB (S) immediate
        const bool sub = bits(w, 30, 30), s = bits(w, 29, 29);
        const uint64_t b = (uint64_t)bits(w, 21, 10) << (bits(w, 22, 22) ? 12 : 0);
        put(c, rd, addc(c, xsp(c, rn), sub ? ~b : b, sub, sf, s), sf, !s);
        return true;
    }
    case 4: {                                                            // AND / ORR / EOR / ANDS immediate
        uint64_t m;
        if (!bitmask(bits(w, 22, 22), bits(w, 21, 16), bits(w, 15, 10), sf, m)) return false;
        const unsigned opc = bits(w, 30, 29);
        const uint64_t a = xr(c, rn);
        uint64_t r = opc == 1 ? a | m : opc == 2 ? a ^ m : a & m;
        if (opc == 3) r = sf ? logic64(c, r) : logic32(c, (uint32_t)r);
        put(c, rd, r, sf, opc != 3);
        return true;
    }
    case 5: {                                                            // MOVN / MOVZ / MOVK
        const unsigned opc = bits(w, 30, 29), hw = bits(w, 22, 21);
        if (opc == 1 || (!sf && hw >= 2)) return false;
        const unsigned sh = hw * 16;
        const uint64_t imm = (uint64_t)bits(w, 20, 5) << sh;
        put(c, rd, opc == 0 ? ~imm : opc == 2 ? imm : (xr(c, rd) & ~(0xffffull << sh)) | imm, sf);
        return true;
    }
    case 6: {                                                            // SBFM / BFM / UBFM
        const unsigned opc = bits(w, 30, 29), immr = bits(w, 21, 16), imms = bits(w, 15, 10), ds = sf ? 64 : 32;
        if (opc == 3 || bits(w, 22, 22) != sf || (!sf && (immr | imms) >= 32)) return false;
        const uint64_t src = xr(c, rn);
        uint64_t field, mask;                                            // field placed at its destination, mask of its bits
        unsigned top;                                                    // destination bit of the field's top bit
        if (imms >= immr) {
            const unsigned wd = imms - immr + 1;
            mask = ones(wd), field = (src >> immr) & mask, top = wd - 1;
        } else {
            const unsigned wd = imms + 1, pos = ds - immr;
            mask = ones(wd) << pos, field = (src & ones(wd)) << pos, top = imms + pos;
        }
        uint64_t r;
        if (opc == 1) r = (xr(c, rd) & ~mask) | field;                   // BFM keeps the other bits
        else if (opc == 0 && ((field >> top) & 1)) r = field | ~ones(top + 1);   // SBFM: sign-extend from the field's top
        else r = field;
        put(c, rd, r, sf);
        return true;
    }
    case 7: {                                                            // EXTR
        const unsigned imms = bits(w, 15, 10);
        if (bits(w, 30, 29) || bits(w, 21, 21) || bits(w, 22, 22) != sf || (!sf && imms >= 32)) return false;
        const uint64_t hi = xr(c, rn), lo = xr(c, bits(w, 20, 16));   // Rn:Rm
        uint64_t r;
        if (sf) r = imms ? (lo >> imms) | (hi << (64 - imms)) : lo;
        else r = imms ? ((uint32_t)lo >> imms) | ((uint32_t)hi << (32 - imms)) : (uint32_t)lo;
        put(c, rd, r, sf);
        return true;
    }
    default: return false;                                               // add / sub with tags (MTE), min / max immediate
    }
}

bool dp_reg(Ctx* c, uint32_t w) {
    const bool sf = bits(w, 31, 31), op = bits(w, 30, 30), s = bits(w, 29, 29);
    const unsigned rd = bits(w, 4, 0), rn = bits(w, 9, 5), rm = bits(w, 20, 16);
    const unsigned op2 = bits(w, 24, 21), op3 = bits(w, 15, 10);
    if (!bits(w, 28, 28)) {
        if (!bits(w, 24, 24)) {                                          // logical shifted register
            if (!sf && op3 >= 32) return false;
            uint64_t b = shift(xr(c, rm), bits(w, 23, 22), op3, sf);
            if (bits(w, 21, 21)) b = ~b;
            const uint64_t a = xr(c, rn);
            const unsigned opc = bits(w, 30, 29);
            uint64_t r = opc == 1 ? a | b : opc == 2 ? a ^ b : a & b;
            if (opc == 3) r = sf ? logic64(c, r) : logic32(c, (uint32_t)r);
            put(c, rd, r, sf);
            return true;
        }
        uint64_t b;
        if (!bits(w, 21, 21)) {                                          // ADD / SUB (S) shifted register
            const unsigned type = bits(w, 23, 22);
            if (type == 3 || (!sf && op3 >= 32)) return false;
            b = shift(xr(c, rm), type, op3, sf);
            put(c, rd, addc(c, xr(c, rn), op ? ~b : b, op, sf, s), sf);
        } else {                                                         // ADD / SUB (S) extended register
            const unsigned sh = bits(w, 12, 10);
            if (bits(w, 23, 22) || sh > 4) return false;
            b = extend(xr(c, rm), bits(w, 15, 13)) << sh;
            put(c, rd, addc(c, xsp(c, rn), op ? ~b : b, op, sf, s), sf, !s);
        }
        return true;
    }
    switch (op2) {
    case 0: {                                                            // ADC / SBC (S); RMIF / SETF* (v8.4) refused
        if (op3) return false;
        const uint64_t b = xr(c, rm);
        put(c, rd, addc(c, xr(c, rn), op ? ~b : b, c->C, sf, s), sf);
        return true;
    }
    case 2: {                                                            // CCMN / CCMP, register and immediate
        if (!s || bits(w, 10, 10) || bits(w, 4, 4)) return false;
        if (cond(c, (int)bits(w, 15, 12))) {
            const uint64_t b = bits(w, 11, 11) ? rm : xr(c, rm);
            addc(c, xr(c, rn), op ? ~b : b, op, sf, true);
        } else {
            set_nzcv(c, (int)bits(w, 3, 0));
        }
        return true;
    }
    case 4: {                                                            // CSEL / CSINC / CSINV / CSNEG
        if (s || bits(w, 11, 11)) return false;
        uint64_t r;
        if (cond(c, (int)bits(w, 15, 12))) r = xr(c, rn);
        else {
            r = xr(c, rm);
            if (op) r = ~r;
            r += bits(w, 10, 10);
        }
        put(c, rd, r, sf);
        return true;
    }
    case 6: {
        if (s) return false;
        const uint64_t a = xr(c, rn);
        uint64_t r;
        if (op) {                                                        // 1 source
            if (rm) return false;                                        // opcode2 != 0: PAC (v8.3)
            switch (op3) {
            case 0: r = sf ? rbit64(a) : rbit32((uint32_t)a); break;
            case 1: r = sf ? rev16_64(a) : rev16_32((uint32_t)a); break;
            case 2: r = sf ? rev32_64(a) : bswap32((uint32_t)a); break;
            case 3: if (!sf) return false; r = bswap64(a); break;
            case 4: r = sf ? clz64(a) : clz32((uint32_t)a); break;
            case 5: r = sf ? cls64(a) : cls32((uint32_t)a); break;
            default: return false;                                       // CTZ / CNT / ABS (CSSC) and unallocated
            }
        } else {                                                         // 2 source
            const uint64_t b = xr(c, rm);
            const unsigned amt = (unsigned)b & (sf ? 63 : 31);
            if (op3 >= 16 && op3 <= 23) {                                // CRC32{B,H,W,X}, CRC32C{B,H,W,X}
                const unsigned sz = op3 & 3;
                if ((sz == 3) != sf) return false;
                const uint32_t poly = (op3 & 4) ? 0x82f63b78u : 0xedb88320u, acc = (uint32_t)a;
                r = sz == 0 ? nx::crc32<1>(acc, b, poly) : sz == 1 ? nx::crc32<2>(acc, b, poly)
                  : sz == 2 ? nx::crc32<4>(acc, b, poly) : nx::crc32<8>(acc, b, poly);
                put(c, rd, r, false);
                return true;
            }
            switch (op3) {
            case 2: r = sf ? (b ? a / b : 0) : ((uint32_t)b ? (uint32_t)a / (uint32_t)b : 0); break;
            case 3: r = sf ? sdiv64(a, b) : sdiv32((uint32_t)a, (uint32_t)b); break;
            case 8: case 9: case 10: case 11: r = shift(a, op3 - 8, amt, sf); break;
            default: return false;                                       // MTE, PACGA, CSSC min / max, unallocated
            }
        }
        put(c, rd, r, sf);
        return true;
    }
    default:
        if (op2 < 8) return false;
        break;
    }
    // 3 source: MADD / MSUB, SMADDL / SMSUBL, SMULH, UMADDL / UMSUBL, UMULH
    if (op || s) return false;
    const unsigned op31 = bits(w, 23, 21);
    const bool o0 = bits(w, 15, 15);
    const uint64_t a = xr(c, rn), b = xr(c, rm), acc = xr(c, bits(w, 14, 10));
    uint64_t prod;
    switch (op31) {
    case 0: prod = a * b; break;
    case 1: if (!sf) return false; prod = (uint64_t)((int64_t)(int32_t)a * (int32_t)b); break;
    case 5: if (!sf) return false; prod = (uint64_t)(uint32_t)a * (uint32_t)b; break;
    case 2: case 6:
        if (!sf || o0) return false;
        setx(c, rd, op31 == 2 ? smulh(a, b) : umulh(a, b));
        return true;
    default: return false;
    }
    put(c, rd, o0 ? acc - prod : acc + prod, sf);
    return true;
}

}  // namespace

bool exec_int(Ctx* c, uint32_t w, uint64_t pc, Step&) {
    if (bits(w, 28, 26) == 4) return dp_imm(c, w, pc);                   // op0 = 100x
    if (bits(w, 27, 25) == 5) return dp_reg(c, w);                       // op0 = x101
    return false;
}

}  // namespace nxi
