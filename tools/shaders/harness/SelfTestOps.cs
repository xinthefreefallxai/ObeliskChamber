// SPDX-License-Identifier: MIT
// --self-tests programs, op, sreg, attr and cf groups: AmpereEmit's dispatch case by case (every modifier and operand form its
// emitter tells apart, and the forms it rejects), every special register of its table in every stage, attribute loads, stores
// and interpolation over the whole attribute space in every stage (EmitAttributes.cs, our copies of Ryujinx's attribute emitters),
// and the front end's control flow (branches with conditions, inlined subroutines, jump tables). Synthetic encodings only.
using Nx.Shaders.Ampere;
using Ryujinx.Graphics.Shader;
using Ryujinx.Graphics.Shader.Translation;
using System;
using System.Collections.Generic;
using System.Linq;
using O = Nx.Shaders.Ampere.Operand;
using V = Ryujinx.Graphics.Shader.ShaderStage;

namespace SpirvHarness
{
    static partial class SelfTests
    {
        static readonly V[] AllStages = { V.Vertex, V.TessellationControl, V.TessellationEvaluation, V.Geometry, V.Fragment, V.Compute };

        static string StageTag(V st) => st switch
        {
            V.Vertex => "vs", V.TessellationControl => "tcs", V.TessellationEvaluation => "tes", V.Geometry => "gs", V.Fragment => "fs", _ => "cs",
        };

        /// Float inputs: R5 = lane id as float, R6 = R5 * 0.5, R7 = R5 + 1, R8 = R6 - 2; integer R9 = lane id * 3, R10 = lane id ^ 0x55.
        static void In(B b)
        {
            b.A("I2F", "", R(5), R(4)); b.A("FMUL", "", R(6), R(5), F(0.5f)); b.A("FADD", "", R(7), R(5), F(1f)); b.A("FADD", "", R(8), R(6), F(-2f));
            b.A("IMAD", "", R(9), R(4), I(3), R(RZ)); b.A("LOP3", "LUT", R(10), R(4), I(0x55), R(RZ), I(0x3c), NPT);
        }

        static void OpCases(List<Case> cases)
        {
            void Op(string name, Action<B> body) => cases.Add(new Case("op." + name, Frag(b => { In(b); body(b); })));
            void OpS(string name, V st, Action<B> body, Spec s = null) => cases.Add(new Case("op." + name, Stage(st, b => { In(b); body(b); }, s)));
            // texture coordinates R12..R15 from the float inputs
            Action<B> co = b => { b.A("MOV", "", R(12), R(5)); b.A("MOV", "", R(13), R(6)); b.A("MOV", "", R(14), R(7)); b.A("MOV", "", R(15), R(8)); };

            // ---- no-ops, exit, kill, barriers
            Op("nops", b => { foreach (string n in new[] { "NOP", "DEPBAR", "BSSY", "BSYNC", "BREAK", "WARPSYNC", "ERRBAR", "YIELD", "CCTL" }) b.A(n, "", R(0)); b.A("FADD", "", R(0), R(5), R(6)); });
            Op("exit_guarded", b => { b.G(0, false, "EXIT", ""); b.A("FADD", "", R(0), R(5), R(6)); });
            Op("kill", b => { b.G(0, true, "KILL", ""); b.A("FADD", "", R(0), R(5), R(6)); });
            Op("kill_cond", b => { b.A("KILL", "", P(0, true)); b.A("MOV", "", R(1), R(7)); });
            OpS("bar_sync", V.Compute, b => { b.A("BAR", "SYNC", I(0)); b.A("BAR", "", I(0)); b.A("MOV", "", R(0), R(9)); });
            OpS("bar_arv", V.Compute, b => b.A("BAR", "ARV", I(0), I(32)));
            OpS("membar", V.Compute, b => { b.A("MEMBAR", "SC.CTA"); b.A("MEMBAR", "SC.GPU"); b.A("MOV", "", R(0), R(9)); });
            OpS("bar_divergent", V.Compute, b => { b.G(0, false, "BRA", "", L(b.N + 2)); b.A("BAR", "SYNC", I(0)); b.A("MOV", "", R(0), R(9)); });
            Op("never", b => { b.G(7, true, "FADD", "", R(0), R(5), R(6)); b.A("MOV", "", R(1), R(5)); });
            Op("guard_uniform", b => { b.A("UISETP", "NE.U32.AND", UP(1), UP(7), U(4), I(0), UP(7)); b.X(1, false, true, 0, 0, "FADD", "", R(0), R(5), R(6)); b.X(1, true, true, 0, 0, "MOV", "", R(1), R(5)); });

            // ---- moves and selects
            Op("mov", b => { b.A("MOV", "", R(0), R(5)); b.A("R2UR", "", U(4), R(9)); b.A("MOV", "", R(1), U(4)); b.A("MOV", "", R(2), C(3, 0x10)); b.A("MOV", "", R(3), I(0x3f800000)); b.A("MOV", "", U(RZ - 192), R(1)); b.A("MOV", "", R(RZ), R(1)); });
            Op("sel", b => { b.A("SEL", "", R(0), R(9), R(10), P(0)); b.A("SEL", "", R(1), R(9), I(7), P(0, true)); b.A("FSEL", "", R(2), R(5), F(2f), P(0)); b.A("FSEL", "", R(3), AbsR(8), NegR(6), PT); });
            Op("cs2r", b => { b.A("CS2R", "", R(0), SR("SRZ")); b.A("CS2R", "32", R(2), SR("SR_CLOCKLO")); b.A("CS2R", "", R(12), SR("SR_CLOCKLO")); b.A("FADD", "", R(3), R(5), R(12)); });
            Op("cs2r_bad", b => b.A("CS2R", "", R(0), SR("SR_PM0")));
            Op("isberd", b => { b.A("ISBERD", "", R(0), M(9)); b.A("ISBERD", "", R(1), R(10)); });
            Op("lepc_bmov", b => { b.A("LEPC", "", R(0)); b.A("BMOV", "64", X("ATEXIT_PC"), R(0)); b.A("BMOV", "32", X("B15"), X("MACTIVE")); b.A("BMOV", "32.PQUAD", X("MACTIVE"), X("B15")); b.A("MOV", "", R(1), R(5)); });
            Op("bmov_bad", b => b.A("BMOV", "32", X("B1"), R(0)));
            Op("unknown_op", b => b.A("VABSDIFF4", "", R(0), R(9), R(10), R(RZ)));
            Op("too_few_operands", b => b.A("SEL", "", R(0), R(9)));

            // ---- predicates to and from registers
            Op("p2r", b => { b.A("ISETP", "GT.AND", P(1), P(2), R(9), I(5), PT); b.A("P2R", "", R(0), X("PR"), R(10), I(0x7f)); b.A("P2R", "B1", R(1), X("PR"), R(10), I(0x3));
                b.A("P2R", "B2", R(2), X("PR"), RZr(), I(0x6)); b.A("P2R", "B3", R(3), X("PR"), R(9), I(0x1)); });
            Op("up2ur", b => { b.A("UISETP", "GT.AND", UP(1), UP(2), U(4), I(5), UP(7)); b.A("UP2UR", "", U(6), X("UPR"), U(5), I(0x7f)); b.A("MOV", "", R(0), U(6)); });
            Op("p2r_bad", b => b.A("P2R", "", R(0), X("CC"), R(10), I(0x7f)));
            Op("r2p", b => { b.A("R2P", "", X("PR"), R(9), I(0x7f)); b.A("R2P", "", X("PR"), RS(10, ".B2"), I(0x3)); b.A("R2P", "", X("PR"), RS(10, ".B1"), I(0x4)); b.A("R2P", "", X("PR"), RS(10, ".B3"), I(0x8));
                b.A("SEL", "", R(0), I(1), I(2), P(1)); b.A("SEL", "", R(1), I(1), I(2), P(3)); });
            Op("r2p_bad", b => b.A("R2P", "", X("PR"), R(9), R(10)));

            // ---- float arithmetic
            Op("fadd", b => { b.A("FADD", "", R(0), R(5), NegR(6)); b.A("FADD", "SAT", R(1), AbsR(5), F(0.25f)); b.A("FADD", "FTZ.RZ", R(2), R(5), C(3, 0x8)); b.A("FADD", "", R(3), R(5), I(1)); });
            // directed rounding (.RZ/.RM/.RP): the nearest result stepped one ulp by the sign of its exact error (AmpereEmit RoundDirected)
            Op("round_fmul", b => { b.A("FMUL", "FTZ.RZ", R(0), R(5), R(6)); b.A("FMUL", "RM", R(1), R(5), F(0.1f)); b.A("FMUL", "RP.SAT", R(2), NegR(5), R(6)); });
            Op("round_ffma", b => { b.A("FFMA", "RZ", R(0), R(5), R(6), R(7)); b.A("FFMA", "RM", R(1), R(5), F(3f), NegR(7)); b.A("FFMA", "RP", R(2), R(5), R(6), R(8)); });
            Op("round_fadd", b => { b.A("FADD", "FTZ.RM", R(0), R(5), R(6)); b.A("FADD", "RP", R(1), R(5), NegR(7)); b.A("FADD", "RZ", R(2), R(5), F(1e-8f)); });
            Op("round_f2h", b => { b.A("F2F", "F16.F32.RZ", R(0), R(5)); b.A("F2FP", "PACK_AB.RM", R(1), R(5), R(6)); b.A("F2FP", "MERGE_C.RP", R(2), R(6), R(7));
                b.A("FMUL", "M8.RZ", R(3), R(5), R(6)); });
            Op("round_i2f", b => { b.A("I2FP", "F32.U32.RZ", R(0), R(9)); b.A("I2FP", "F32.S32.RM", R(1), R(10)); b.A("I2F", "RP", R(2), R(9)); b.A("I2F", "U32.RZ", R(3), R(10)); });
            Op("round_fadd_zero", b => { b.A("FADD", "FTZ.RM", R(0), R(255), R(5)); b.A("FADD", "RM", R(1), NegR(6), R(255)); b.A("FADD", "RZ", R(2), R(255), R(7)); });
            Op("round_i2f_up", b => { b.A("I2FP", "F32.U32.RP", R(0), R(9)); b.A("FMUL", "RZ", R(1), R(5), F(0.15915494f)); b.A("FFMA", "RZ", R(2), R(5), F(1e-30f), R(6)); });
            Op("fmul", b => { int r = 0; foreach (string m in new[] { "", "M2", "M4", "M8", "D2", "D4", "D8", "SAT" }) b.A("FMUL", m, R(11 + r++), R(5), R(6));
                b.A("FADD", "", R(0), R(11), R(12)); b.A("FADD", "", R(1), R(13), R(14)); b.A("FADD", "", R(2), R(15), R(16)); b.A("FADD", "", R(3), R(17), R(18)); });
            Op("ffma", b => { b.A("FFMA", "", R(0), R(5), R(6), R(7)); b.A("FFMA", "SAT", R(1), NegR(5), F(3f), AbsR(7)); b.A("FFMA", "FTZ", R(2), R(5), C(3, 0x4), R(8)); });
            Op("fmnmx", b => { b.A("FMNMX", "", R(0), R(5), R(6), PT); b.A("FMNMX", "", R(1), R(5), F(1f), NPT); b.A("FMNMX", "", R(2), R(5), R(7), P(0)); });
            foreach (string cmp in new[] { "F", "LT", "EQ", "LE", "GT", "NE", "GE", "NUM", "NAN", "LTU", "EQU", "LEU", "GTU", "NEU", "GEU", "T" })
                Op("fsetp_" + cmp, b => { b.A("FSETP", cmp + ".AND", P(1), P(2), R(5), R(6), PT); b.A("FSETP", cmp + ".OR", P(3), PT, R(7), F(2f), P(1));
                    b.A("SEL", "", R(0), I(1), I(0), P(1)); b.A("SEL", "", R(1), I(1), I(0), P(2)); b.A("SEL", "", R(2), I(1), I(0), P(3)); });
            Op("fsetp_xor", b => { b.A("FSETP", "GT.XOR", P(1), P(2), R(5), R(6), P(0, true)); b.A("SEL", "", R(0), I(1), I(0), P(1)); b.A("SEL", "", R(1), I(1), I(0), P(2)); });
            Op("fsetp_nocmp", b => b.A("FSETP", "AND", P(1), PT, R(5), R(6), PT));
            Op("fsetp_nobop", b => b.A("FSETP", "GT", P(1), PT, R(5), R(6), PT));
            Op("fset", b => { b.A("FSET", "BF.LT.AND", R(0), R(5), R(6), PT); b.A("FSET", "NE.OR", R(1), R(5), F(1f), P(0)); b.A("FSET", "BF.GEU.XOR", R(2), AbsR(5), R(7), P(0, true)); });
            Op("frnd", b => { b.A("FRND", "", R(0), R(6)); b.A("FRND", "FLOOR", R(1), R(6)); b.A("FRND", "CEIL", R(2), R(6)); b.A("FRND", "TRUNC", R(3), NegR(6)); });
            Op("frnd_f64", b => b.A("FRND", "F64", R(0), R(6)));
            foreach (string f in new[] { "RCP", "RSQ", "SQRT", "EX2", "LG2", "SIN", "COS" })
                Op("mufu_" + f.ToLowerInvariant(), b => { b.A("MUFU", f, R(0), R(7)); b.A("MUFU", f, R(1), AbsR(8)); });
            Op("mufu_f16", b => { b.A("F2FP", "PACK_AB", R(11), R(6), R(7)); b.A("MUFU", "RCP.F16", R(0), R(11)); b.A("MUFU", "EX2.F16", R(1), RS(11, ".H1")); });
            Op("mufu_bad", b => b.A("MUFU", "TANH", R(0), R(7)));

            // ---- conversions
            foreach (string m in new[] { "TRUNC", "FLOOR", "CEIL", "", "U32.TRUNC", "U16.FLOOR", "U8", "S16.CEIL", "S8.TRUNC", "TRUNC.NTZ" })
                Op("f2i_" + (m == "" ? "rn" : m.Replace('.', '_').ToLowerInvariant()), b => { b.A("F2I", m, R(0), R(8)); b.A("F2I", m, R(1), F(300.5f)); b.A("I2F", "", R(2), R(0)); });
            Op("f2i_f16", b => { b.A("F2FP", "PACK_AB", R(11), R(6), R(8)); b.A("F2I", "F16.TRUNC", R(0), R(11)); b.A("F2I", "F16.U32", R(1), RS(11, ".H1")); });
            Op("f2i_u64", b => { b.A("F2I", "U64.TRUNC", R(0), R(7)); b.A("F2I", "U64.FLOOR", R(2), R(8)); });
            Op("f2i_f64", b => b.A("F2I", "F64.TRUNC", R(0), R(6)));
            Op("f2i_s64", b => b.A("F2I", "S64.TRUNC", R(0), R(6)));
            Op("f2i_int_imm", b => b.A("F2I", "TRUNC", R(0), I(5)));
            Op("i2f", b => { b.A("I2F", "", R(0), R(9)); b.A("I2F", "U32", R(1), R(10)); b.A("I2F", "U8", R(2), RS(10, ".B1")); b.A("I2F", "S16", R(3), RS(9, ".H1"));
                b.A("I2F", "S8", R(11), RS(9, ".B3")); b.A("I2F", "U16", R(12), RS(10, ".B2")); b.A("I2F", "", R(13), AbsR(9)); b.A("I2F", "", R(14), NegR(10)); b.A("I2F", "U8", R(15), R(9));
                b.A("FADD", "", R(0), R(0), R(11)); b.A("FADD", "", R(1), R(12), R(13)); b.A("FADD", "", R(2), R(14), R(15)); });
            foreach (string m in new[] { "U64", "S64", "U64.RP", "U64.RM", "S64.RZ", "S64.RP", "S64.RM", "U64.RZ" })
                Op("i2f_" + m.Replace('.', '_').ToLowerInvariant(), b => { b.A("MOV", "", R(12), R(9)); b.A("MOV", "", R(13), R(10)); b.A("I2F", m, R(0), R(12)); });
            Op("i2f_u64_imm", b => b.A("I2F", "U64", R(0), I(5)));
            Op("i2f_f64", b => b.A("I2F", "F64", R(0), R(9)));
            Op("i2f_f16", b => b.A("I2F", "F16", R(0), R(9)));
            Op("i2fp", b => { b.A("I2FP", "F32.U32", R(0), R(9)); b.A("I2FP", "F32.S32", R(1), NegR(10)); b.A("I2FP", "F32.S32.RZ", R(2), I(7)); });
            Op("i2fp_bad", b => b.A("I2FP", "F16.U32", R(0), R(9)));
            Op("f2f", b => { b.A("F2F", "F16.F32", R(11), R(6)); b.A("F2F", "F32.F16", R(0), R(11)); b.A("F2F", "F32.F16", R(1), RS(11, ".H1")); b.A("F2F", "F16.F32.RZ", R(2), F(1.5f)); });
            Op("f2f_f64", b => b.A("F2F", "F64.F32", R(0), R(6)));
            Op("f2f_bad", b => b.A("F2F", "F32", R(0), R(6)));
            Op("f2fp", b => { b.A("F2FP", "PACK_AB", R(0), R(5), R(6)); b.A("F2FP", "MERGE_C", R(1), R(7), R(10)); b.A("F2FP", "PACK_AB.RZ", R(2), RZr(), F(1f)); });
            Op("f2fp_bad", b => b.A("F2FP", "BF16.PACK", R(0), R(5), R(6)));

            // ---- half precision
            Action<B> halves = b => { b.A("F2FP", "PACK_AB", R(11), R(5), R(6)); b.A("F2FP", "PACK_AB", R(12), R(7), R(8)); b.A("F2FP", "PACK_AB", R(13), R(8), R(5)); };
            Op("hadd2", b => { halves(b); b.A("HADD2", "", R(0), R(11), R(12)); b.A("HADD2", "", R(1), RS(11, ".H0_H0"), RS(12, ".H1_H1")); b.A("HADD2", "SAT", R(2), new O(OperandKind.Reg, Reg: 11, Neg: true, Suffixes: new[] { ".H0_NH1" }), AbsR(12));
                b.A("HADD2", "F32", R(3), RS(11, ".H1_H1"), RS(5, ".F32")); });
            Op("hadd2_imm", b => { halves(b); b.A("HADD2", "", R(0), R(11), I(0x3c003c00)); b.A("HADD2", "", R(1), R(11), F(1f), F(-2f)); b.A("HADD2", "RELU", R(2), F(0.5f), F(0.25f), R(12)); });
            Op("hmul2", b => { halves(b); b.A("HMUL2", "", R(0), R(11), R(12)); b.A("HMUL2", "FTZ", R(1), RS(11, ".H0_NH1"), NegR(12)); b.A("HMUL2", "F32", R(2), R(11), R(13)); });
            Op("hfma2", b => { halves(b); b.A("HFMA2", "", R(0), R(11), R(12), R(13)); b.A("HFMA2", "MMA", R(1), R(11), I(0x40004000), R(13)); b.A("HFMA2", "SAT", R(2), RS(11, ".H1_H1"), R(12), NegR(13));
                b.A("HFMA2", "MMA", R(3), RZr(), RZr(), F(1f), F(2f)); });
            // ---- FMZ (TranslationFlags.Fmz, harness --fmz; ignored by default): FMUL and FFMA with register, immediate (the former
            // FMUL32I/FFMA32I forms) and constant operands, scale, SAT and negation; HMUL2 and HFMA2 packed (unsupported without
            // --fmz) and F32. --self-tests --fmz-check checks that --fmz changes exactly these programs.
            Op("fmz_fmul", b => { b.A("FMUL", "FMZ", R(0), R(5), R(6)); b.A("FMUL", "FMZ", R(1), R(8), F(0.5f)); b.A("FMUL", "FMZ.M2.SAT", R(2), NegR(5), C(3, 0x4));
                b.A("FMUL", "FMZ.D4", R(3), AbsR(6), R(7)); });
            Op("fmz_ffma", b => { b.A("FFMA", "FMZ", R(0), R(5), R(6), R(7)); b.A("FFMA", "FMZ.SAT", R(1), NegR(8), F(3f), AbsR(7)); b.A("FFMA", "FMZ", R(2), R(5), C(3, 0x4), NegR(8));
                b.A("FFMA", "FMZ", R(3), R(6), R(6), C(3, 0x8)); });
            Op("fmz_hmul2", b => { halves(b); b.A("HMUL2", "FMZ", R(0), R(11), R(12)); b.A("HMUL2", "FMZ.SAT", R(1), RS(11, ".H0_NH1"), NegR(12)); });
            Op("fmz_hfma2", b => { halves(b); b.A("HFMA2", "FMZ", R(0), R(11), R(12), R(13)); b.A("HFMA2", "MMA.FMZ", R(1), R(11), I(0x40004000), R(13)); });
            Op("fmz_half_f32", b => { halves(b); b.A("HMUL2", "F32.FMZ", R(0), R(11), R(13)); b.A("HFMA2", "F32.FMZ", R(1), R(11), R(12), R(13)); });
            Op("hmnmx2", b => { halves(b); b.A("HMNMX2", "", R(0), R(11), R(12), PT); b.A("HMNMX2", "", R(1), R(11), R(13), P(0)); });
            Op("hadd2_bad", b => { halves(b); b.A("HADD2", "BF16_V2", R(0), R(11), R(12)); });
            Op("hsetp2", b => { halves(b); b.A("HSETP2", "GT.AND", P(1), P(2), R(11), R(12), PT); b.A("HSETP2", "LE.H_AND", P(3), P(4), R(11), R(13), P(0)); b.A("HSETP2", "NE.OR", P(5), PT, RS(11, ".H1_H1"), F(1f), F(1f), PT);
                for (int p = 1; p <= 5; p++) b.A("SEL", "", R(p < 4 ? p - 1 : 14 + p), I(1), I(0), P(p)); b.A("IADD3", "", R(3), R(18), R(19), RZr()); });
            Op("hset2", b => { halves(b); b.A("HSET2", "BF.LT.AND", R(0), R(11), R(12), PT); b.A("HSET2", "EQU.OR", R(1), R(11), R(13), P(0)); });
            Op("hsetp2_nocmp", b => { halves(b); b.A("HSETP2", "AND", P(1), PT, R(11), R(12), PT); });

            // ---- integer arithmetic
            Op("iadd3", b => { b.A("IADD3", "", R(0), R(9), R(10), R(4)); b.A("IADD3", "", R(1), NegR(9), I(7), C(3, 0x10)); b.A("IADD3", "X", R(2), R(9), R(10), RZr(), P(0), PT); b.A("IADD3", "X", R(3), NotR(9), R(10), RZr(), P(0, true), P(0)); });
            Op("iadd3_carry", b => { b.Hi((1UL << 17) | (7UL << 20), "IADD3", "", R(0), P(1), R(9), NegR(10), R(4)); b.Hi((2UL << 17) | (3UL << 20), "IADD3", "", R(11), P(2), P(3), R(9), R(10), NegR(4));
                b.Hi((5UL << 17) | (7UL << 20), "IADD3", "X", R(1), P(5), R(9), R(10), RZr(), P(1), P(2)); b.Hi((7UL << 17) | (7UL << 20), "IADD3", "X", R(12), PT, R(9), NegR(10), RZr(), P(3), PT);
                b.A("SEL", "", R(2), R(11), R(12), P(5)); b.A("SEL", "", R(3), I(1), I(0), P(3)); });
            Op("imad", b => { b.A("IMAD", "", R(0), R(9), R(10), R(4)); b.A("IMAD", "MOV.U32", R(1), RZr(), RZr(), R(9)); b.A("IMAD", "SHL.U32", R(2), R(9), I(8), RZr()); b.A("IMAD", "IADD", R(3), R(9), I(1), R(10));
                b.A("IMAD", "", R(11), P(1), R(9), R(10), R(4)); b.A("IMAD", "X", R(12), R(9), R(10), R(4), P(1)); b.A("IMAD", "X", R(13), P(2), R(9), C(3, 0x4), R(4), P(1));
                b.A("SEL", "", R(14), R(11), R(12), P(2)); b.A("IADD3", "", R(0), R(0), R(13), R(14)); });
            Op("imad_wide", b => { b.A("MOV", "", R(16), R(9)); b.A("MOV", "", R(17), R(10)); b.A("IMAD", "WIDE", R(12), R(9), R(10), R(16)); b.A("IMAD", "WIDE.U32", R(14), P(1), R(9), I(0x10000), R(16));
                b.A("IMAD", "WIDE.U32", R(18), R(9), R(10), C(3, 0x8)); b.A("IADD3", "", R(0), R(12), R(13), R(14)); b.A("IADD3", "", R(1), R(15), R(18), R(19)); b.A("SEL", "", R(2), I(1), I(0), P(1)); });
            Op("imad_wide_neg", b => b.A("IMAD", "WIDE", R(12), R(9), R(10), NegR(16)));
            Op("imad_wide_x", b => b.A("IMAD", "WIDE.X", R(12), R(9), R(10), R(16), P(0)));
            Op("imad_hi", b => { b.A("MOV", "", R(16), R(9)); b.A("MOV", "", R(17), R(10)); b.A("IMAD", "HI.U32", R(0), R(9), R(10), R(16)); b.A("IMAD", "HI", R(1), P(1), R(9), I(0x10001), R(16));
                b.A("IMAD", "HI.U32.X", R(2), P(2), R(9), R(10), R(16), P(1), P(0)); b.A("SEL", "", R(3), I(1), I(0), P(2)); });
            Op("imad_hi_neg", b => b.A("IMAD", "HI", R(0), R(9), R(10), NegR(16)));
            Op("lea", b => { b.A("LEA", "", R(0), R(9), R(10), I(2)); b.A("LEA", "", R(11), P(1), R(9), R(10), I(4)); b.A("LEA", "X", R(12), P(2), R(9), R(10), I(3), P(1));
                b.A("LEA", "HI", R(1), R(9), R(10), R(4), I(2)); b.A("LEA", "HI", R(2), R(9), R(10), R(4), I(0)); b.A("LEA", "HI.X", R(13), R(9), R(10), R(4), I(5), P(2)); b.A("LEA", "HI.X", R(14), P(3), R(9), R(10), R(4), I(5), P(2));
                b.A("IADD3", "", R(3), R(11), R(12), R(13)); b.A("SEL", "", R(0), R(0), R(14), P(3)); });
            Op("lea_regshift", b => b.A("LEA", "", R(0), R(9), R(10), R(4)));
            Op("shf_imm", b => { int r = 11;
                foreach (string m in new[] { "L.U32", "L.U32.HI", "R.S32.HI", "R.U32.HI", "R.U32", "L.W.U32", "R.W.U32.HI", "L.U32.HI.W" })
                    foreach (uint s in new uint[] { 0, 5, 32, 40 })
                        b.A("SHF", m, R(r++), R(9), I(s), R(10));
                b.A("IADD3", "", R(0), R(11), R(12), R(13)); for (int k = 14; k < r; k += 3) b.A("IADD3", "", R(k % 3), R(k), R(k + 1), R(k + 2)); });
            Op("shf_reg", b => { b.A("SHF", "L.U32", R(0), R(9), R(4), R(10)); b.A("SHF", "L.U32.HI", R(1), R(9), R(4), R(10)); b.A("SHF", "R.S32.HI", R(2), R(9), R(4), R(10));
                b.A("SHF", "R.U32.HI", R(3), R(9), R(4), R(10)); b.A("SHF", "R.U32", R(11), R(9), R(4), R(10)); b.A("IADD3", "", R(0), R(0), R(11), RZr()); });
            Op("shf_u64", b => b.A("SHF", "R.U64", R(0), R(9), I(3), R(10)));
            Op("lop3", b => { b.A("LOP3", "LUT", R(0), R(9), R(10), R(4), I(0x96), NPT); b.A("LOP3", "LUT", P(1), R(1), R(9), I(0x2), RZr(), I(0xc0), NPT); b.A("LOP3", "LUT", P(2), RZr(), R(10), I(0x8), RZr(), I(0xc0), NPT);
                b.A("LOP3", "LUT", R(2), NotR(9), C(3, 0x0), R(10), I(0xe8), NPT); b.A("SEL", "", R(3), R(9), R(10), P(2)); });
            Op("lop3_pin", b => b.A("LOP3", "LUT", P(1), R(1), R(9), I(0x2), RZr(), I(0xc0), P(0)));
            Op("lop3_nolut", b => b.A("LOP3", "AND", R(0), R(9), R(10), R(4)));
            Op("plop3", b => { b.A("ISETP", "GT.AND", P(1), P(2), R(9), I(5), PT); b.A("PLOP3", "LUT", P(3), P(4), P(0), P(1), P(2, true), I(0x80), I(0x08)); b.A("PLOP3", "LUT", P(5), PT, P(1), PT, P(0), I(0xfe));
                b.A("UISETP", "GT.AND", UP(1), UP(7), U(4), I(5), UP(7)); b.A("UPLOP3", "LUT", UP(2), UP(7), UP(1), UP(7), UP(7), I(0x88), I(0)); b.A("PLOP3", "LUT", P(6), PT, UP(2), P(3), PT, I(0xc0), I(0));
                for (int p = 3; p <= 6; p++) b.A("SEL", "", R(p - 3), I(1), I(0), P(p)); });
            foreach (string cmp in new[] { "F", "LT", "EQ", "LE", "GT", "NE", "GE", "T" })
                Op("isetp_" + cmp, b => { b.A("ISETP", cmp + ".AND", P(1), P(2), R(9), R(10), PT); b.A("ISETP", cmp + ".U32.OR", P(3), PT, R(9), I(0x80000000), P(1)); b.A("ISETP", cmp + ".XOR", P(4), PT, R(9), C(3, 0), P(0, true));
                    for (int p = 1; p <= 4; p++) b.A("SEL", "", R(p - 1), I(1), I(0), P(p)); });
            Op("isetp_ex", b => { b.A("ISETP", "LT.U32.AND", P(1), PT, R(9), R(10), PT); b.A("ISETP", "LT.AND.EX", P(2), P(3), R(10), R(9), PT, P(1)); b.A("ISETP", "GE.U32.OR.EX", P(4), PT, R(10), R(4), P(0), P(1));
                b.A("SEL", "", R(0), I(1), I(0), P(2)); b.A("SEL", "", R(1), I(1), I(0), P(3)); b.A("SEL", "", R(2), I(1), I(0), P(4)); });
            Op("isetp_ex_nochain", b => b.A("ISETP", "LT.AND.EX", P(2), PT, R(10), R(9), PT));
            Op("isetp_nocmp", b => b.A("ISETP", "U32.AND", P(2), PT, R(10), R(9), PT));
            Op("imnmx", b => { b.A("IMNMX", "", R(0), R(9), R(10), PT); b.A("IMNMX", "U32", R(1), R(9), I(0x80000000), NPT); b.A("IMNMX", "", R(2), NegR(9), R(10), P(0)); });
            Op("int_unary", b => { b.A("IABS", "", R(0), NegR(9)); b.A("POPC", "", R(1), R(10)); b.A("BREV", "", R(2), R(9)); b.A("FLO", "U32", R(3), R(10)); b.A("FLO", "", R(11), NegR(9)); b.A("FLO", "U32.SH", R(12), R(9));
                b.A("SGXT", "", R(13), R(10), I(5)); b.A("SGXT", "U32", R(14), R(10), R(4)); b.A("POPC", "", R(15), NotR(10)); b.A("IADD3", "", R(0), R(0), R(11), R(12)); b.A("IADD3", "", R(1), R(1), R(13), R(14)); b.A("IADD3", "", R(2), R(2), R(15), RZr()); });
            Op("prmt", b => { b.A("PRMT", "", R(0), R(9), I(0x3210), R(10)); b.A("PRMT", "", R(1), R(9), I(0x7654), R(10)); b.A("PRMT", "", R(2), R(9), I(0x8888), R(10)); b.A("PRMT", "", R(3), R(9), I(0xb951), RZr()); });
            Op("prmt_mode", b => b.A("PRMT", "F4E", R(0), R(9), I(0x3210), R(10)));
            Op("prmt_regsel", b => b.A("PRMT", "", R(0), R(9), R(4), R(10)));
            OpS("uniform_ops", V.Compute, b => { b.A("S2UR", "", U(4), SR("SR_CTAID.X")); b.A("UMOV", "", U(5), I(3)); b.A("UIADD3", "", U(6), U(4), U(5), U(RZ - 192)); b.A("UIMAD", "", U(7), U(6), I(4), U(5)); b.A("USHF", "L.U32", U(8), U(7), I(2), U(63));
                b.A("ULEA", "", U(9), U(8), U(5), I(1)); b.A("ULOP3", "LUT", U(10), U(9), U(5), U(63), I(0x3c), UP(7, true)); b.A("UISETP", "GE.U32.AND", UP(1), UP(7), U(10), I(9), UP(7)); b.A("USEL", "", U(11), U(10), I(1), UP(1));
                b.A("UPRMT", "", U(12), U(11), I(0x0123), U(63)); b.A("UPOPC", "", U(13), U(12)); b.A("UFLO", "U32", U(14), U(12)); b.A("UBREV", "", U(15), U(13)); b.A("USGXT", "", U(16), U(15), I(8)); b.A("UIMNMX", "U32", U(17), U(16), U(14), UP(1));
                b.A("UPLOP3", "LUT", UP(2), UP(7), UP(1), UP(7), UP(7), I(0x33), I(0)); b.A("USEL", "", U(18), U(17), U(13), UP(2)); b.A("MOV", "", R(0), U(18)); b.A("IADD3", "", R(1), R(9), U(17), RZr()); });
            Op("vote", b => { b.A("VOTE", "ANY", R(0), P(1), P(0)); b.A("VOTE", "ALL", P(2), P(0, true)); b.A("VOTE", "EQ", PT, P(0)); b.A("VOTEU", "ANY", U(4), UP(1), P(0)); b.A("VOTEU", "ALL", UP(2), PT);
                b.A("SEL", "", R(1), I(1), I(0), P(1)); b.A("SEL", "", R(2), I(1), I(0), P(2)); b.A("MOV", "", R(3), U(4)); b.A("USEL", "", U(5), U(4), I(0), UP(2)); b.A("IADD3", "", R(3), R(3), U(5), RZr()); });
            Op("vote_bad", b => b.A("VOTE", "UNI", R(0), P(1), P(0)));
            Op("shfl_bad", b => b.A("SHFL", "XOR", P(1), R(0), R(4), I(1), I(0x1f)));
            Op("shfl_forms", b => { b.A("SHFL", "IDX", PT, R(0), R(9), R(10), I(0x1f)); b.A("SHFL", "BFLY", P(1), R(1), R(9), I(1), R(4)); b.A("SHFL", "UP", P(2), R(2), R(9), U(4), I(0)); b.A("SEL", "", R(3), I(1), I(0), P(2)); });
            Op("redux_bad", b => b.A("REDUX", "NAND", U(0), R(4)));
            Op("match_bad", b => b.A("MATCH", "NONE", R(0), R(4)));
            Op("match_src", b => b.A("MATCH", "ALL", P(1), R(0), U(4)));
            Op("match_rz", b => { b.A("MATCH", "ALL.U64", P(1), R(0), R(254)); b.A("MATCH", "ANY.U64", R(1), R(254)); });

            Op("operand_forms", b => { b.A("UISETP", "NE.AND", UP(1), UP(7), U(4), I(0), UP(7)); b.A("I2F", "", R(0), UP(1)); b.A("I2F", "", R(1), P(0)); b.A("IADD3", "", R(2), AbsR(9), R(10), RZr());
                b.A("UISETP", "NE.AND", UP(7), UP(2), U(4), I(0), UP(7)); b.A("ULDC", "64", U(62), C(3, 0x8)); b.A("LDC", "64", R(254), C(3, 0x8)); b.A("IADD3", "X", R(3), R(9), R(10), RZr(), I(0), P(0));
                b.Hi((1UL << 17) | (7UL << 20), "IADD3", "X", R(11), P(1), R(9), R(10), RZr(), I(0), P(0)); b.A("IMAD", "HI.X", R(12), R(9), R(10), R(16), I(0), P(0)); b.A("IMAD", "X", R(13), R(9), R(10), R(4), I(0), P(0));
                b.A("LEA", "X", R(14), R(9), R(10), I(3), I(0), P(1)); b.A("IADD3", "", R(3), R(11), R(12), R(13)); b.A("IADD3", "", R(3), R(3), R(14), RZr()); });
            Op("half_fimm", b => { b.A("MUFU", "RCP.F16", R(0), F(2f)); b.A("F2I", "F16.TRUNC", R(1), F(3.5f)); b.A("F2F", "F32.F16", R(2), F(0.5f)); });
            Op("hsetp2_hand", b => { b.A("F2FP", "PACK_AB", R(11), R(5), R(6)); b.A("HSETP2", "LE.H_AND.AND", P(3), P(4), R(11), R(12), P(0)); b.A("HSETP2", "GT.H_AND.OR", P(5), PT, R(11), R(13), PT);
                b.A("SEL", "", R(0), I(1), I(0), P(3)); b.A("SEL", "", R(1), I(1), I(0), P(4)); b.A("SEL", "", R(2), I(1), I(0), P(5)); });
            Op("match_all_nopred", b => b.A("MATCH", "ALL", R(0), R(4)));
            Op("cmp_const_first", b => { b.A("FSET", "LT.AND", R(11), R(5), R(6), PT); b.A("ISETP", "NE.U32.AND", P(1), PT, I(0), R(11), PT); b.A("ISETP", "NE.AND", P(2), PT, R(11), I(0), PT);
                b.A("SEL", "", R(0), I(1), I(0), P(1)); b.A("SEL", "", R(1), I(1), I(0), P(2)); });
            // XMAD-style 16-bit partial products (the IR shape the former XmadOptimizer folded; Ampere code reaches it only through registers)
            Op("xmad_shape", b => { b.A("LOP3", "LUT", R(11), R(9), I(0xffff), RZr(), I(0xc0), NPT); b.A("LOP3", "LUT", R(12), R(10), I(0xffff), RZr(), I(0xc0), NPT); b.A("IMAD", "", R(13), R(11), R(12), R(7));
                b.A("SHF", "R.U32.HI", R(14), RZr(), I(16), R(10)); b.A("IMAD", "", R(15), R(11), R(14), RZr()); b.A("LOP3", "LUT", R(16), R(15), I(0xffff), RZr(), I(0xc0), NPT); b.A("SHF", "L.U32", R(17), R(10), I(16), RZr());
                b.A("LOP3", "LUT", R(18), R(16), R(17), RZr(), I(0xfc), NPT); b.A("SHF", "R.U32.HI", R(19), RZr(), I(16), R(9)); b.A("SHF", "R.U32.HI", R(20), RZr(), I(16), R(18)); b.A("IMAD", "", R(21), R(19), R(20), RZr());
                b.A("SHF", "L.U32", R(22), R(21), I(16), RZr()); b.A("SHF", "L.U32", R(23), R(18), I(16), RZr()); b.A("IADD3", "", R(24), R(13), R(23), RZr()); b.A("IADD3", "", R(0), R(22), R(24), RZr());
                b.A("LOP3", "LUT", R(25), I(0x1234), I(0xffff), RZr(), I(0xc0), NPT); b.A("IMAD", "", R(26), R(11), R(25), RZr()); b.A("IMAD", "", R(27), R(19), R(25), RZr()); b.A("SHF", "L.U32", R(28), R(27), I(16), RZr()); b.A("IADD3", "", R(1), R(28), R(26), RZr()); });
            Op("tex_bindless_other", b => { co(b); b.A("R2UR", "", U(4), R(9)); b.A("TLD4", "R", R(2), R(0), R(12), U(4), I(0), X("2D"), I(0xf)); });
            Op("tex_bindless_txd", b => { co(b); b.Lo(0x36d, "TXD", "", R(2), R(0), R(12), R(14), X("2D"), I(0xf)); });
            Op("tex_onehandle", b => { co(b); b.A("TEX", "", R(2), R(0), R(12), I(TB), X("2D")); });
            Op("tex_1d_aoffi", b => { co(b); b.A("MOV", "", R(14), R(4)); b.A("TEX", "AOFFI", R(2), R(0), R(12), R(14), I(TB), I(0x10), X("1D"), I(0xf)); b.A("TEX", "F16", R(3), R(RZ), R(12), I(TB), I(0x10), X("2D"), I(0xf)); });

            // fine derivatives spelled as SHFL.BFLY (1: x, 2: y; clamp 0x1c03) + FSWZADD with the matching lane ops become OpDPdx/OpDPdy
            Op("ddx_ddy", b => { b.A("SHFL", "BFLY", PT, R(11), R(5), I(1), I(0x1c03)); b.Lo(0x66UL << 32, "FSWZADD", "", R(0), R(11), R(5)); b.A("SHFL", "BFLY", PT, R(12), R(6), I(2), I(0x1c03));
                b.Lo(0x5aUL << 32, "FSWZADD", "", R(1), R(12), R(6)); b.Lo(0x5aUL << 32, "FSWZADD", "", R(2), R(11), R(5)); b.Lo(0x66UL << 32, "FSWZADD", "", R(3), R(12), R(7)); b.A("SHFL", "BFLY", PT, R(13), R(7), I(1), I(0x1c1f));
                b.Lo(0x66UL << 32, "FSWZADD", "", R(14), R(13), R(7)); b.A("FADD", "", R(3), R(3), R(14)); });
            // IPA.PASS of a perspective input times 1 / w (Volta's attr/w) is the input again
            Op("perspective_roundtrip", b => { b.A("IPA", "PASS", R(16), A(0x7c)); b.A("IPA", "PASS", R(15), A(0x90)); b.A("MUFU", "RCP", R(16), R(16)); b.A("FMUL", "", R(0), R(15), R(16)); b.A("FMUL", "", R(1), R(16), R(15));
                b.A("IPA", "PASS", R(17), A(0x78)); b.A("MUFU", "RCP", R(17), R(17)); b.A("FMUL", "", R(2), R(15), R(17)); b.A("FMUL", "", R(3), R(15), R(5)); b.A("FMUL", "", R(3), R(3), R(16)); });
            // the same with the rounding mode the game's compiler writes: no rounding code may stay behind, in either operand order
            Op("perspective_roundtrip_rz", b => { b.A("IPA", "PASS", R(16), A(0x7c)); b.A("IPA", "PASS", R(15), A(0x90)); b.A("MUFU", "RCP", R(16), R(16)); b.A("FMUL", "FTZ.RZ", R(0), R(16), R(15)); b.A("FMUL", "RZ", R(1), R(15), R(16)); });
            // an FFMA's error calculation needs the rounded product itself, so that product is not folded
            Op("perspective_roundtrip_ffma", b => { b.A("IPA", "PASS", R(16), A(0x7c)); b.A("IPA", "PASS", R(15), A(0x90)); b.A("MUFU", "RCP", R(16), R(16)); b.A("FFMA", "RZ", R(0), R(16), R(15), R(5)); b.A("F2F", "F16.F32.FTZ.RP", R(1), R(5)); });
            Op("cmp_of_cmp", b => { b.A("FSETP", "GT.AND", P(1), PT, R(5), R(6), PT); b.A("ISETP", "NE.U32.AND", P(2), PT, P(1), RZr(), PT); b.A("ISETP", "NE.AND", P(3), PT, RZr(), P(1), PT);
                b.A("VOTE", "ALL", P(4), P(0)); b.A("ISETP", "NE.AND", P(5), PT, P(4), I(0), PT); for (int p = 2; p <= 5; p++) b.A("SEL", "", R(p - 2), I(1), I(0), P(p)); });
            Op("perspective_other", b => { b.A("IPA", "CONSTANT", R(15), A(0x90)); b.A("FMUL", "", R(16), R(15), R(5)); b.A("IPA", "PASS", R(17), A(0x7c)); b.A("MUFU", "RCP", R(17), R(17)); b.A("FMUL", "", R(0), R(16), R(17)); });
            Op("const_select", b => { b.A("ISETP", "LT.AND", P(1), PT, RZr(), I(5), PT); b.A("SEL", "", R(0), R(9), R(10), P(1)); b.A("FSETP", "GT.AND", P(2), PT, F(1f), F(2f), PT); b.A("FSEL", "", R(1), R(5), R(6), P(2));
                b.A("PLOP3", "LUT", P(3), PT, P(1), P(2), PT, I(0x80), I(0)); b.A("SEL", "", R(2), R(9), R(10), P(3)); });
            // guarded instructions: each guard is a branch around the instruction, so the address and the access sit in blocks entered
            // by falling through branches on the same condition (the storage-buffer and bindless passes follow phis through those)
            foreach (bool notGuard in new[] { false, true })
            {
                string tag = notGuard ? "_not" : "";
                OpS("guarded_global" + tag, V.Compute, b => { b.G(1, notGuard, "MOV", "", R(2), C(0, 0x110)); b.G(1, notGuard, "MOV", "", R(3), C(0, 0x114)); b.A("ISETP", "GT.AND", P(1), PT, R(9), I(4), PT);
                    b.G(1, notGuard, "MOV", "", R(2), C(0, 0x120)); b.G(1, notGuard, "MOV", "", R(3), C(0, 0x124)); b.G(1, notGuard, "LDG", "E", R(0), M(2)); b.G(1, notGuard, "STG", "E", M(2, 4), R(9)); b.A("LDG", "E", R(1), M(2, 8)); });
                OpS("guarded_global2" + tag, V.Compute, b => { b.A("ISETP", "GT.AND", P(1), PT, R(9), I(4), PT); b.G(1, notGuard, "MOV", "", R(2), C(0, 0x110)); b.G(1, notGuard, "MOV", "", R(3), C(0, 0x114));
                    b.G(1, !notGuard, "MOV", "", R(2), C(0, 0x120)); b.G(1, !notGuard, "MOV", "", R(3), C(0, 0x124)); b.G(1, notGuard, "LDG", "E", R(0), M(2)); b.G(1, !notGuard, "LDG", "E", R(1), M(2)); });
                Op("guarded_bindless" + tag, b => { co(b); b.A("ISETP", "GT.AND", P(1), PT, R(9), I(4), PT); b.G(1, notGuard, "ULDC", "", U(4), C(0, 0x200)); b.G(1, notGuard, "MOV", "", R(16), C(0, 0x208));
                    b.G(1, notGuard, "TEX", "", R(2), R(0), R(12), U(4), I(0), X("2D"), I(0xf)); b.G(1, notGuard, "R2UR", "", U(5), R(16)); b.G(1, notGuard, "TEX", "", R(RZ), R(3), R(12), U(5), I(0), X("2D"), I(0x1)); });
            }

            // ---- constant buffers
            Op("ldc", b => { b.A("IMAD", "SHL", R(11), R(4), I(4), RZr()); b.A("LDC", "", R(0), C(3, 0x10)); b.A("LDC", "", R(1), CI(3, 0x10, 11)); b.A("LDC", "64", R(2), CI(3, 0x20, 11));
                b.A("LDC", "U8", R(12), CI(3, 0x1, 11)); b.A("LDC", "S8", R(13), CI(3, 0x3, 11)); b.A("LDC", "U16", R(14), CI(3, 0x2, 11)); b.A("LDC", "S16", R(15), C(3, 0x6));
                b.A("IADD3", "", R(0), R(0), R(12), R(13)); b.A("IADD3", "", R(1), R(1), R(14), R(15)); });
            Op("ldc_ubank", b => { b.A("IMAD", "SHL", R(11), R(4), I(4), RZr()); b.A("S2UR", "", U(6), SR("SR_CTAID.X")); b.A("LDC", "", R(0), CU(6, 0x10)); b.A("LDC", "", R(1), CU(6, 0x10, 11)); b.A("LDC", "U16", R(2), CU(6, 0x12, 11));
                b.A("LDC", "", R(3), CIU(3, 0x40, 6)); b.A("MOV", "", R(12), CU(6, 0x20)); b.A("MOV", "", R(13), CIU(3, 0x20, 6)); b.A("IADD3", "", R(3), R(3), R(12), R(13)); });
            Op("ldc_is", b => { b.A("LEA", "", R(11), R(4), I(0x10000), I(3)); b.A("LDC", "64.IS", R(0), CI(0, 0x0, 11)); b.A("LDC", "ISL", R(2), CI(1, 0x8, 11)); b.A("LDC", "IS", R(3), CIU(1, 0x4, 6)); });
            Op("ldc_is_small", b => b.A("LDC", "U8.IS", R(0), CI(0, 0x0, 11)));
            Op("ldc_il", b => b.A("LDC", "IL", R(0), CI(0, 0x0, 11)));
            Op("ldc_src", b => b.A("LDC", "", R(0), R(11)));
            Op("ldc_unaligned", b => b.A("MOV", "", R(0), C(3, 0x6)));
            Op("uldc", b => { b.A("ULDC", "", U(4), C(3, 0x10)); b.A("ULDC", "64", U(6), C(0, 0x20)); b.A("ULDC", "U8", U(8), C(3, 0x11)); b.A("MOV", "", R(0), U(4)); b.A("IADD3", "", R(1), U(6), U(7), RZr()); b.A("MOV", "", R(2), U(8)); });

            // ---- shared and local memory
            foreach (string sz in new[] { "", "U8", "S8", "U16", "S16", "64", "128" })
                OpS("lds_" + (sz == "" ? "32" : sz.ToLowerInvariant()), V.Compute, b => { b.A("IMAD", "SHL", R(11), R(4), I(4), RZr()); b.A("STS", sz, MS(11, 0x10), R(12)); b.A("BAR", "SYNC", I(0)); b.A("LDS", sz, R(0), MS(11, 0x10)); b.A("LDS", sz, R(12), M(RZ, 0x40)); });
            OpS("lds_scaled", V.Compute, b => { b.A("STS", "", MS(4, 0x0, ".X4"), R(9)); b.A("LDS", "", R(0), MS(4, 0x4, ".X8")); b.A("LDS", "", R(1), MS(4, 0x8, ".X16")); b.A("S2UR", "", U(4), SR("SR_CTAID.X")); b.A("LDS", "", R(2), MU(4, 4, 0x10)); b.A("STS", "", MU(RZ, 4), R(9)); });
            OpS("lds_64addr", V.Compute, b => b.A("LDS", "", R(0), MS(4, 0, ".64")));
            OpS("lds_rz_data", V.Compute, b => b.A("STS", "", M(4), RZr()));
            OpS("lds_bad_data", V.Compute, b => b.A("STS", "", M(4), I(3)));
            OpS("lds_bad_mem", V.Compute, b => b.A("LDS", "", R(0), R(4)));
            Op("lds_fragment", b => b.A("LDS", "", R(0), M(4)));
            foreach (string sz in new[] { "", "U8", "S16", "64", "128" })
                OpS("ldl_" + (sz == "" ? "32" : sz.ToLowerInvariant()), V.Fragment, b => { b.A("IMAD", "SHL", R(11), R(4), I(4), RZr()); b.A("STL", sz, MS(11, 0x10), R(12)); b.A("LDL", sz, R(0), MS(11, 0x10)); b.A("LDL", sz, R(12), M(RZ, 0x40)); }, new Spec { LocalMemory = 0x400 });
            OpS("ldl_compute", V.Compute, b => { b.A("STL", "", M(RZ, 0x8), R(9)); b.A("LDL", "", R(0), M(RZ, 0x8)); });

            // ---- global memory and atomics
            Action<B> gbase = b => { b.A("MOV", "", R(2), C(0, 0x110)); b.A("MOV", "", R(3), C(0, 0x114)); };
            foreach (string sz in new[] { "", "U8", "S8", "U16", "S16", "64", "128" })
                OpS("ldg_" + (sz == "" ? "32" : sz.ToLowerInvariant()), V.Compute, b => { gbase(b); b.A("LDG", "E" + (sz == "" ? "" : "." + sz), R(12), M(2, 0x10)); b.A("STG", "E" + (sz == "" ? "" : "." + sz), M(2, 0x40), R(12)); b.A("MOV", "", R(0), R(12)); });
            OpS("ldg_forms", V.Compute, b => { gbase(b); b.A("ULDC", "64", U(4), C(0, 0x118)); b.A("LDG", "E", R(0), MU(RZ, 4, 0x8)); b.A("LDG", "E", R(1), MU(9, 4, 0x4)); b.A("LDG", "E", R(12), MS(9, -0x10, ".U32")); b.A("LDG", "E", R(13), M(2, -0x8));
                b.A("LDG", "E.64", R(2), M(2)); b.A("STG", "E", MU(9, 4), RZr()); b.A("LDG", "", R(14), MS(2, 0, ".64")); b.A("IADD3", "", R(1), R(1), R(12), R(13)); b.A("IADD3", "", R(1), R(1), R(14), RZr()); });
            OpS("ldg_rz_dest", V.Compute, b => { gbase(b); b.A("LDG", "E.64", R(254), M(2)); });
            OpS("ldg_bad_index", V.Compute, b => { gbase(b); b.A("LDG", "E", R(0), new O(OperandKind.Mem, Reg: 2, IndexReg: 9)); });
            OpS("ldg_bad_data", V.Compute, b => { gbase(b); b.A("STG", "E", M(2), I(1)); });
            OpS("ldg_bad_mem", V.Compute, b => { gbase(b); b.A("LDG", "E", R(0), R(2)); });
            foreach (string op in new[] { "ADD", "MIN.S32", "MAX", "INC", "DEC", "AND", "OR", "XOR", "EXCH", "MIN", "MAX.S32" })
                OpS("atoms_" + op.Replace('.', '_').ToLowerInvariant(), V.Compute, b => { b.A("IMAD", "SHL", R(11), R(4), I(2), RZr()); b.A("ATOMS", op, R(0), M(11, 0x10), R(9)); b.A("ATOMS", op, RZr(), MS(4, 0, ".X4"), I(3)); });
            OpS("atoms_cas", V.Compute, b => { b.A("ATOMS", "CAS", R(0), M(RZ, 0x4), R(9), R(10)); b.A("ATOMS", "CAST.SPIN", R(1), M(RZ, 0x8), R(9), R(10)); b.A("ATOMS", "POPC.INC.32", R(2), M(RZ, 0xc)); });
            OpS("atoms_64", V.Compute, b => b.A("ATOMS", "ADD.64", R(0), M(RZ, 0x4), R(9)));
            OpS("atoms_f32", V.Compute, b => b.A("ATOMS", "ADD.F32.FTZ.RN", R(0), M(RZ, 0x4), R(9)));
            OpS("atoms_noop", V.Compute, b => b.A("ATOMS", "SAFEADD", R(0), M(RZ, 0x4), R(9)));
            foreach (string op in new[] { "ADD", "MIN.S32", "MAX", "INC", "DEC", "AND", "OR", "XOR", "EXCH", "ADD.F32.FTZ.RN" })
                OpS("atomg_" + op.Replace('.', '_').ToLowerInvariant(), V.Compute, b => { gbase(b); b.A("ATOMG", "E." + op + ".STRONG.GPU", P(1), R(0), M(2, 0x8), R(9)); b.A("ATOMG", "E." + op + ".STRONG.GPU", R(1), M(2), R(10));
                    b.A("RED", "E." + op + ".STRONG.GPU", M(2, 0x10), R(9)); b.A("SEL", "", R(2), I(1), I(0), P(1)); });
            OpS("atomg_cas", V.Compute, b => { gbase(b); b.A("ATOMG", "E.CAS.STRONG.GPU", R(0), M(2), R(9), R(10)); });
            OpS("atomg_64", V.Compute, b => { gbase(b); b.A("ATOMG", "E.ADD.64.STRONG.GPU", R(0), M(2), R(9)); });
            OpS("red_cas", V.Compute, b => { gbase(b); b.A("RED", "E.CAS.STRONG.GPU", M(2), R(9)); });
            OpS("red_f16", V.Compute, b => { gbase(b); b.A("RED", "E.ADD.F16x2.RN.STRONG.GPU", M(2), R(9)); });

            // ---- textures: forms the tex group does not have
            Op("tex_f16", b => { co(b); b.A("TEX", "F16", R(2), R(0), R(12), I(TB), I(0x10), X("2D"), I(0xf)); b.A("TEX", "F16", R(RZ), R(1), R(12), I(TB), I(0x10), X("2D"), I(0x7)); b.A("TEX", "F16.LZ", R(3), R(3), R(12), I(TB), I(0x20), X("2D"), I(0x1)); });
            Op("tex_scr", b => { co(b); b.A("TEX", "SCR.LL", R(0), R(1), R(12), R(14), I(TB), I(0x10), X("2D"), I(0x3)); b.A("TEX", "SCR.DC", R(2), R(RZ), R(12), R(14), I(TB), I(0x10), X("2D"), I(0x1));
                b.A("TEX", "SCR", R(3), R(RZ), R(12), R(RZ), I(TB), I(0x10), X("1D"), I(0x1)); b.A("TEX", "SCR.LZ.AOFFI", R(11), R(RZ), R(12), R(14), I(TB), I(0x10), X("ARRAY_2D"), I(0x1)); b.A("FADD", "", R(3), R(3), R(11)); });
            Op("tld_scr", b => { b.A("MOV", "", R(12), I(3)); b.A("MOV", "", R(13), R(4)); b.A("MOV", "", R(14), R(9)); b.A("TLD", "SCR.LZ", R(0), R(2), R(12), R(14), I(TB), I(0x10), X("ARRAY_2D"), I(0xf));
                b.A("TLD", "SCR.MS", R(11), R(RZ), R(13), R(14), I(TB), I(0x20), X("2D"), I(0x1)); b.A("TLD", "SCR.LL", R(15), R(RZ), R(13), R(14), I(TB), I(0x30), X("2D"), I(0x1)); b.A("IADD3", "", R(3), R(11), R(15), RZr()); });
            Op("tex_shapes", b => { co(b); int r = 16; foreach (string d in new[] { "1D", "ARRAY_1D", "3D", "ARRAY_3D", "CUBE", "ARRAY_CUBE" }) b.A("TEX", "", R(RZ), R(r++), R(12), I(TB), I((uint)(0x10 + r * 4)), X(d), I(0x1));
                b.A("FADD", "", R(0), R(16), R(17)); b.A("FADD", "", R(1), R(18), R(19)); b.A("FADD", "", R(2), R(20), R(21)); });
            Op("tex_mods", b => { co(b); b.A("TEX", "B.NODEP.NDV.EF.EL.LU.EU.NA", R(2), R(0), R(12), I(TB), I(0x10), X("2D"), I(0xf)); b.A("TLD", "LL.NODEP", R(RZ), R(3), R(13), R(14), I(TB), I(0x20), X("1D"), I(0x1)); });
            Op("tex_rz", b => { co(b); b.A("TEX", "", R(RZ), R(RZ), R(12), I(TB), I(0x10), X("2D"), I(0xf)); b.A("TXD", "", R(RZ), R(RZ), R(12), R(14), I(TB), I(0x10), X("2D"), I(0xf));
                b.A("TLD4", "R", R(RZ), R(RZ), R(12), I(TB), I(0x10), X("2D"), I(0xf)); b.A("TMML", "", R(RZ), R(RZ), R(12), I(TB), I(0x10), X("2D"), I(0x3)); b.A("FADD", "", R(0), R(5), R(6)); });
            Op("tex_rz_coords", b => { b.A("TEX", "LL.AOFFI.DC", R(2), R(0), R(RZ), R(RZ), I(TB), I(0x10), X("2D"), I(0xf)); b.A("TXD", "AOFFI", R(RZ), R(1), R(RZ), R(RZ), I(TB), I(0x10), X("ARRAY_2D"), I(0x1));
                b.A("TMML", "", R(RZ), R(3), R(RZ), I(TB), I(0x10), X("ARRAY_2D"), I(0x1)); b.A("TLD4", "G", R(RZ), R(11), R(RZ), R(RZ), I(TB), I(0x10), X("2D"), I(0x1)); b.A("FADD", "", R(3), R(3), R(11)); });
            Op("tex_badmod", b => { co(b); b.A("TEX", "XYZ", R(2), R(0), R(12), I(TB), I(0x10), X("2D"), I(0xf)); });
            Op("tex_badshape", b => { co(b); b.A("TEX", "", R(2), R(0), R(12), I(TB), I(0x10), X("4D"), I(0xf)); });
            Op("tex_norb", b => { co(b); b.A("TEX", "LL", R(2), R(0), R(12), I(TB), I(0x10), X("2D"), I(0xf)); });
            Op("tex_fewregs", b => { co(b); b.A("TEX", "", R(2), R(12), I(TB), I(0x10), X("2D"), I(0xf)); });
            Op("tex_twopreds", b => { co(b); b.A("TMML", "", R(2), P(1), P(2), R(0), R(12), I(TB), I(0x10), X("2D"), I(0xf)); });
            Op("tex_texpred", b => { co(b); b.A("TEX", "", R(2), P(1), R(0), R(12), I(TB), I(0x10), X("2D"), I(0xf)); });
            Op("tex_nohandle", b => { co(b); b.A("TEX", "", R(2), R(0), R(12), I(TB), X("2D"), I(0xf)); });
            Op("tex_uhandle_off", b => { co(b); b.A("TEX", "", R(2), R(0), R(12), U(4), I(0x10), X("2D"), I(0xf)); });
            Op("tex_uhandle_end", b => { co(b); b.A("TEX", "", R(2), R(0), R(12), X("2D"), U(4)); });
            Op("tex_bindless_scr", b => { co(b); b.A("MOV", "", R(13), C(0, 0x200)); b.Lo(0x361, "TEX", "SCR", R(2), R(RZ), R(12), R(14), X("2D"), I(0x1)); b.Lo(0x361, "TEX", "SCR", R(3), R(RZ), R(12), R(13), X("CUBE"), I(0x1)); });
            Op("tex_bindless_scr_dc", b => { co(b); b.Lo(0x361, "TEX", "SCR.DC", R(2), R(RZ), R(12), R(14), X("2D"), I(0x1)); });
            Op("txd_forms", b => { co(b); b.A("MOV", "", R(16), F(0.1f)); b.A("MOV", "", R(17), F(0.2f)); b.A("TXD", "", R(2), R(0), R(12), R(16), I(TB), I(0x10), X("1D"), I(0x1));
                b.A("TXD", "AOFFI.NODEP", R(3), R(RZ), R(12), R(16), I(TB), I(0x10), X("ARRAY_1D"), I(0x1)); b.A("TXD", "", R(11), R(RZ), R(12), R(16), I(TB), I(0x10), X("3D"), I(0x1)); b.A("FADD", "", R(3), R(3), R(11)); });
            Op("txd_badmod", b => { co(b); b.A("TXD", "LZ", R(2), R(0), R(12), R(16), I(TB), I(0x10), X("2D"), I(0xf)); });
            Op("txd_norb", b => { co(b); b.A("TXD", "", R(2), R(0), R(12), I(TB), I(0x10), X("2D"), I(0xf)); });
            Op("tmml", b => { co(b); b.A("TMML", "", R(2), R(0), R(12), I(TB), I(0x10), X("2D"), I(0xf)); b.A("TMML", "NDV", R(RZ), P(1), R(3), R(12), I(TB), I(0x10), X("ARRAY_2D"), I(0x3)); b.A("TMML", "", R(RZ), R(11), R(12), I(TB), I(0x20), X("1D"), I(0x2));
                b.A("SEL", "", R(1), R(3), R(11), P(1)); });
            Op("tmml_badmod", b => { co(b); b.A("TMML", "LZ", R(2), R(0), R(12), I(TB), I(0x10), X("2D"), I(0xf)); });
            Op("tld4_forms", b => { co(b); b.A("TLD4", "B", R(2), R(0), R(12), I(TB), I(0x10), X("2D"), I(0xf)); b.A("TLD4", "SCR.G", R(16), R(18), R(12), R(14), I(TB), I(0x10), X("2D"), I(0xf));
                b.A("TLD4", "A.NODEP", R(20), R(22), R(12), I(TB), I(0x10), I(0xf)); b.A("FADD", "", R(0), R(0), R(16)); b.A("FADD", "", R(1), R(18), R(20)); });
            Op("tld4_badmod", b => { co(b); b.A("TLD4", "LZ", R(2), R(0), R(12), I(TB), I(0x10), X("2D"), I(0xf)); });
            Op("tld4_badshape", b => { co(b); b.A("TLD4", "R", R(2), R(0), R(12), I(TB), I(0x10), X("3D"), I(0xf)); });
            Op("tld4_arr_dc", b => { co(b); b.A("TLD4", "SCR.DC", R(2), R(0), R(12), R(14), I(TB), I(0x10), X("ARRAY_2D"), I(0xf)); });
            Op("txq", b => { b.A("MOV", "", R(12), I(0)); int r = 16; foreach (string d in new[] { "", "1D", "3D", "CUBE", "ARRAY_2D" }) { b.Lo(0, "TXQ", "", R(r), R(r + 2), R(12), X("TEX_HEADER_DIMENSION"), I(TB), I((uint)(0x10 + r)), I(0xf)); r += 4; }
                b.A("IADD3", "", R(0), R(16), R(17), R(18)); b.A("IADD3", "", R(1), R(20), R(24), R(28)); b.A("I2F", "", R(0), R(0)); b.A("I2F", "", R(1), R(1)); });
            Op("txq_forms", b => { b.A("MOV", "", R(12), R(4)); b.A("MOV", "", R(13), I(1)); b.Lo(0x370, "TXQ", "", R(16), R(18), R(12), X("TEX_HEADER_DIMENSION"), I(0x4)); b.Lo(0x370, "TXQ", "", R(20), R(RZ), R(12), X("TEX_HEADER_DIMENSION"));
                b.Lo(0, "TXQ", "", R(22), R(RZ), R(RZ), X("TEX_HEADER_DIMENSION"), I(TB), I(0x10)); b.Lo(0x370, "TXQ", "", R(24), R(RZ), R(RZ), X("TEX_HEADER_DIMENSION"), I(0x8)); b.A("IADD3", "", R(0), R(16), R(20), R(22)); b.A("MOV", "", R(1), R(24)); });
            Op("txq_bad", b => { b.A("MOV", "", R(12), I(0)); b.Lo(0, "TXQ", "", R(16), R(18), R(12), X("TEX_HEADER_SAMPLER_POS"), I(TB), I(0x10), I(0xf)); });
            Op("fswzadd", b => { b.A("SHFL", "BFLY", PT, R(11), R(5), I(1), I(0x1f)); b.Lo(0x99UL << 32, "FSWZADD", "", R(0), R(5), R(11)); b.Lo(0xe4UL << 32, "FSWZADD", "NDV", R(1), R(6), R(11)); b.Lo(0x00UL << 32, "FSWZADD", "", R(2), R(7), R(11)); });
            foreach (string d in new[] { "1D", "2D", "3D", "1D_BUFFER", "1D_ARRAY", "2D_ARRAY" })
                OpS("sust_" + d.ToLowerInvariant(), V.Compute, b => { b.A("MOV", "", R(12), R(4)); b.A("MOV", "", R(13), R(9)); b.A("MOV", "", R(14), R(10)); b.A("I2F", "", R(16), R(4));
                    b.A("SUST", "P." + d + ".IGN", M(12), R(16), I(TB), I(0x10)); b.A("SULD", "P." + d + ".IGN", R(0), M(12), I(TB), I(0x14)); b.A("SULD", "P." + d + ".RG.IGN", R(2), M(12), I(TB), I(0x14)); });
            OpS("suld_forms", V.Compute, b => { b.A("MOV", "", R(12), R(4)); b.A("MOV", "", R(13), R(9)); b.A("SULD", "P.2D.R.IGN", R(0), M(12), I(TB), I(0x10)); b.A("SULD", "P.2D.BA.IGN", R(1), M(12), I(TB), I(0x10)); b.A("SULD", "P.2D.IGN", R(RZ), M(12), I(TB), I(0x18)); });
            OpS("sust_subset", V.Compute, b => b.A("SUST", "P.2D.RG.IGN", M(12), R(16), I(TB), I(0x10)));
            OpS("sust_d", V.Compute, b => b.A("SUST", "D.2D.IGN", M(12), R(16), I(TB), I(0x10)));
            OpS("sust_noshape", V.Compute, b => b.A("SUST", "P.IGN", M(12), R(16), I(TB), I(0x10)));
            OpS("sust_addr", V.Compute, b => b.A("SUST", "P.2D.IGN", M(12, 4), R(16), I(TB), I(0x10)));
            OpS("suld_d", V.Compute, b => b.A("SULD", "D.2D.IGN", R(0), M(12), I(TB), I(0x10)));
            OpS("suld_lo", V.Compute, b => b.Lo(0x998, "SULD", "P.2D.IGN", R(0), M(12), I(TB), I(0x10)));
            OpS("suld_noshape", V.Compute, b => b.A("SULD", "P.IGN", R(0), M(12), I(TB), I(0x10)));
            OpS("suld_addr", V.Compute, b => b.A("SULD", "P.2D.IGN", R(0), MU(12, 4), I(TB), I(0x10)));
        }

        static O RZr() => R(RZ);

        /// A random branchy fragment body (deterministic for a seed: System.Random with a seed is the same on every .NET).
        static void RandomBody(B b, int seed)
        {
            var rnd = new Random(seed);
            int start = b.N, n = 10 + rnd.Next(30);
            var targets = new int[n];
            for (int k = 0; k < n; k++) targets[k] = start + rnd.Next(n + 1);
            for (int k = 0; k < n; k++)
            {
                int r = rnd.Next(100), p = rnd.Next(4);
                bool neg = rnd.Next(2) == 0;
                switch (r)
                {
                    case < 25: b.A("FADD", "", R(rnd.Next(4)), R(5 + rnd.Next(4)), R(rnd.Next(4))); break;
                    case < 35: b.A("IADD3", "", R(9 + rnd.Next(3)), R(9 + rnd.Next(3)), I((uint)rnd.Next(5)), RZr()); break;
                    case < 47: b.A("ISETP", new[] { "LT", "GT", "EQ", "NE" }[rnd.Next(4)] + ".AND", P(1 + rnd.Next(3)), PT, R(9 + rnd.Next(3)), I((uint)rnd.Next(64)), PT); break;
                    case < 72: b.G(p, neg, "BRA", "", L(targets[k])); break;
                    case < 78: b.A("BRA", "", L(targets[k])); break;
                    case < 83: b.G(p, neg, "EXIT", ""); break;
                    case < 86: b.G(1 + rnd.Next(3), neg, "KILL", ""); break;
                    case < 92: b.A("SEL", "", R(rnd.Next(4)), R(9), R(10), P(p, neg)); break;
                    default: b.G(p, neg, "MOV", "", R(rnd.Next(4)), R(5 + rnd.Next(4))); break;
                }
            }
        }

        // ---- sreg: every special register of AmpereEmit's table, as S2R in every stage and as S2UR in compute ----

        static readonly string[] SregNames =
        {
            "SR_LANEID", "SR_TID", "SR_TID.X", "SR_TID.Y", "SR_TID.Z", "SR_CTAID.X", "SR_CTAID.Y", "SR_CTAID.Z", "SR_EQMASK", "SR_LTMASK", "SR_LEMASK",
            "SR_GTMASK", "SR_GEMASK", "SR_INVOCATIONID", "SR_Y_DIRECTION", "SR_THREAD_KILL", "SR_INVOCATIONINFO", "SR_CLOCKLO", "SR_CLOCKHI",
            "SR_INVOCATION_ID", "SR_INVOCATION_INFO", "SR_SWINHI",
        };

        static void SregCases(List<Case> cases)
        {
            foreach (V st in AllStages)
            {
                foreach (string sr in SregNames)
                {
                    cases.Add(new Case($"sreg.{StageTag(st)}.{sr.ToLowerInvariant()}", Stage(st, b =>
                    {
                        b.A("S2R", "", R(11), SR(sr));
                        b.A("S2R", "", R(RZ), SR(sr));
                        b.A("IADD3", "", R(0), R(11), R(4), RZr());
                        if (st == V.Fragment) b.A("I2F", "U32", R(0), R(0));
                        else if (st != V.Compute) { b.A("AST", "", A(0x80), R(0)); VsOut(b); }
                    })));
                }
                cases.Add(new Case($"sreg.{StageTag(st)}.s2ur", Stage(st, b =>
                {
                    int u = 4;
                    foreach (string sr in new[] { "SR_TID.X", "SR_TID.Y", "SR_TID.Z", "SR_CTAID.X", "SR_CTAID.Y", "SR_CTAID.Z" }) b.A("S2UR", "", U(u++), SR(sr));
                    b.A("UIADD3", "", U(10), U(4), U(5), U(6)); b.A("UIADD3", "", U(11), U(7), U(8), U(9)); b.A("S2UR", "", U(RZ - 192), SR("SR_TID.X"));
                    b.A("IADD3", "", R(0), U(10), U(11), RZr());
                    if (st == V.Fragment) b.A("I2F", "U32", R(0), R(0));
                    else if (st != V.Compute) { b.A("AST", "", A(0x80), R(0)); VsOut(b); }
                })));
            }
            cases.Add(new Case("sreg.cs.s2ur_laneid", Stage(V.Compute, b => b.A("S2UR", "", U(4), SR("SR_LANEID")))));
            cases.Add(new Case("sreg.cs.unknown", Stage(V.Compute, b => b.A("S2R", "", R(0), SR("SR_NOSUCH")))));
        }

        // ---- attr: ALD/AST/IPA/OUT over the attribute space in every stage (AmpereEmit's EmitAttributes.cs) ----

        static void AttributeCases(List<Case> cases)
        {
            V[] vtg = { V.Vertex, V.TessellationControl, V.TessellationEvaluation, V.Geometry };
            foreach (V st in AllStages)
            {
                string t = StageTag(st);
                bool perVertexIn = st is V.TessellationControl or V.TessellationEvaluation or V.Geometry;
                for (int blk = 0; blk < 0x400; blk += 0x80)
                {
                    int b0 = blk;
                    cases.Add(new Case($"attr.{t}.ald_{b0:x3}", Stage(st, b =>
                    {
                        b.A("MOV", "", R(12), I(1));
                        for (int off = b0; off < b0 + 0x80; off += 4)
                        {
                            if (perVertexIn) b.A("ALD", "", R(11), A(off), R(12)); else b.A("ALD", "", R(11), A(off));
                            b.A("IADD3", "", R(0), R(0), R(11), RZr());
                        }
                        if (st == V.Fragment) b.A("I2F", "", R(0), R(0)); else if (st != V.Compute) b.A("AST", "", A(0x80), R(0));
                    })));
                    if (st == V.Fragment)
                    {
                        foreach (string mode in new[] { "PASS", "CONSTANT", "SC.CENTROID" })
                        {
                            cases.Add(new Case($"attr.fs.ipa_{mode.Replace('.', '_').ToLowerInvariant()}_{b0:x3}", Stage(st, b =>
                            {
                                for (int off = b0; off < b0 + 0x80; off += 4)
                                {
                                    b.A("IPA", mode, R(11), A(off), R(RZ));
                                    b.A("FADD", "", R(0), R(0), R(11));
                                }
                            })));
                        }
                    }
                    if (st != V.Fragment && st != V.Compute)
                    {
                        cases.Add(new Case($"attr.{t}.ast_{b0:x3}", Stage(st, b =>
                        {
                            for (int off = b0; off < b0 + 0x80; off += 4) b.A("AST", "", A(off), R(4));
                            if (st == V.Geometry) b.A("OUT", "EMIT", R(14), R(RZ), R(14));
                        })));
                    }
                }
                if (st == V.Compute) continue;
                // sizes, output reads, indexing, per patch
                cases.Add(new Case($"attr.{t}.ald_forms", Stage(st, b =>
                {
                    O vtx = perVertexIn ? R(12) : null;
                    O[] Ops(O d, O a) => vtx == null ? new[] { d, a } : new[] { d, a, vtx };
                    b.A("MOV", "", R(12), I(0));
                    b.A("ALD", "64", Ops(R(16), A(0x80))); b.A("ALD", "96", Ops(R(20), A(0x90))); b.A("ALD", "128", Ops(R(24), A(0xa0)));
                    b.A("IMAD", "SHL", R(13), R(4), I(4), RZr()); b.A("ALD", "", Ops(R(28), A(0, 13)));
                    if (st != V.Fragment) { b.A("ALD", "O", R(29), A(0x80)); b.A("ALD", "O.128", R(32), A(0x70)); b.A("ALD", "O", R(30), A(0, 13)); }
                    if (st is V.TessellationControl or V.TessellationEvaluation) { b.A("ALD", "P", R(31), A(0x20)); b.A("ALD", "P.64", R(36), A(0x18)); }
                    b.A("IADD3", "", R(0), R(16), R(17), R(20)); b.A("IADD3", "", R(1), R(22), R(24), R(27)); b.A("IADD3", "", R(2), R(28), R(29), R(30)); b.A("IADD3", "", R(3), R(31), R(32), R(37));
                    if (st == V.Fragment) { b.A("I2F", "", R(0), R(0)); b.A("I2F", "", R(1), R(1)); }
                    else
                    {
                        b.A("AST", "64", A(0x80), R(0)); b.A("AST", "96", A(0x90), R(1)); b.A("AST", "128", A(0xa0), R(0)); b.A("AST", "", A(0, 13), R(3));
                        if (st == V.TessellationControl) { b.A("AST", "P", A(0x30), R(2)); b.A("AST", "P.128", A(0x40), R(0)); b.A("AST", "P", A(0x0), R(1)); }
                        VsOut(b);
                        if (st == V.Geometry) b.A("OUT", "EMIT_THEN_CUT", R(14), R(RZ), R(14));
                    }
                })));
                cases.Add(new Case($"attr.{t}.bad_offset", Stage(st, b => b.A("ALD", "", R(11), A(0x800)))));
                cases.Add(new Case($"attr.{t}.bad_indexed", Stage(st, b => b.A("ALD", "", R(11), A(0x80, 4)))));
                cases.Add(new Case($"attr.{t}.bad_dest", Stage(st, b => b.A("ALD", "", U(4), A(0x80)))));
                cases.Add(new Case($"attr.{t}.bad_vertex", Stage(st, b => b.A("ALD", "", R(11), A(0x80), U(4)))));
                cases.Add(new Case($"attr.{t}.bad_operand", Stage(st, b => b.A("AST", "", M(4), R(4)))));
                cases.Add(new Case($"attr.{t}.out", Stage(st, b => { VsOut(b); b.A("OUT", "EMIT", R(14), R(RZ), R(14)); b.A("OUT", "CUT", R(RZ), R(14), R(RZ)); b.A("OUT", "EMIT_THEN_CUT", R(14), R(14), R(RZ)); })));
                // register edges: loads into RZ and across R254/RZ, stores from RZ and across R254/RZ, a vertex register where
                // the stage has no per-vertex inputs, per-patch with an index register
                cases.Add(new Case($"attr.{t}.reg_edges", Stage(st, b =>
                {
                    O vtx = perVertexIn ? R(12) : null;
                    O[] Ops(O d, O a) => vtx == null ? new[] { d, a } : new[] { d, a, vtx };
                    b.A("MOV", "", R(12), I(1)); b.A("IMAD", "SHL", R(13), R(4), I(4), RZr());
                    b.A("ALD", "", Ops(R(RZ), A(0x80))); b.A("ALD", "64", Ops(R(254), A(0x90))); b.A("ALD", "", R(11), A(0x84), R(12));
                    if (st is V.TessellationControl or V.TessellationEvaluation) b.A("ALD", "P", R(31), A(0, 13));
                    b.A("IADD3", "", R(0), R(11), R(254), R(31));
                    if (st == V.Fragment) b.A("I2F", "", R(0), R(0));
                    else
                    {
                        b.A("AST", "", A(0x80), R(RZ)); b.A("AST", "64", A(0x90), R(254)); b.A("AST", "", A(0x94), R(0), R(12));
                        if (st == V.TessellationControl) b.A("AST", "P", A(0, 13), R(0));
                        VsOut(b);
                    }
                })));
            }
            cases.Add(new Case("attr.fs.ipa_forms", Frag(b =>
            {
                b.A("IPA", "PASS.CENTROID", R(0), A(0x80), R(RZ)); b.A("IPA", "CONSTANT", R(1), A(0x94)); b.A("IPA", "SC", R(2), A(0x2c0), R(RZ)); b.A("IPA", "PASS", R(3), A(0x7c));
            }, new Spec { FragmentImap = 0x5a })));
            foreach (byte imap in new byte[] { 0x55, 0xff, 0x00, 0x08, 0x20, 0x80, 0xc0 })
                cases.Add(new Case($"attr.fs.ipa_imap_{imap:x2}", Frag(b => { b.A("IPA", "PASS", R(0), A(0x80)); b.A("IPA", "PASS", R(1), A(0x94)); b.A("IPA", "CONSTANT", R(2), A(0xa8)); b.A("IPA", "PASS", R(3), A(0xbc)); }, new Spec { FragmentImap = imap })));
            foreach (string m in new[] { "PASS.OFFSET", "PASS.SAT" })
                cases.Add(new Case($"attr.fs.ipa_{m.Replace('.', '_').ToLowerInvariant()}", Frag(b => b.A("IPA", m, R(0), A(0x80), R(RZ)))));
            cases.Add(new Case("attr.fs.ipa_pred", Frag(b => b.A("IPA", "PASS", R(0), P(1), A(0x80), R(RZ)))));
            cases.Add(new Case("attr.fs.ipa_dest", Frag(b => b.A("IPA", "PASS", U(4), A(0x80), R(RZ)))));
            cases.Add(new Case("attr.fs.ipa_indexed", Frag(b => b.A("IPA", "PASS", R(0), A(0, 4), R(RZ)))));
            cases.Add(new Case("attr.fs.ipa_offsetreg", Frag(b => b.A("IPA", "PASS", R(0), A(0x80), R(5)))));
            cases.Add(new Case("attr.fs.ipa_high", Frag(b => b.A("IPA", "PASS", R(0), A(0x400), R(RZ)))));
            foreach (V st in new[] { V.Fragment, V.Compute })
                cases.Add(new Case($"attr.{StageTag(st)}.ast_features", Stage(st, b => { foreach (int a in new[] { 0x064, 0x068, 0x2c0, 0x2dc, 0x3a0, 0x080 }) b.A("AST", "", A(a), R(4)); b.A("MOV", "", R(0), R(5)); })));
            cases.Add(new Case("attr.gs.out_bad", Stage(V.Geometry, b => b.A("OUT", "", R(14), R(RZ), R(14)))));
            cases.Add(new Case("attr.gs.out_short", Stage(V.Geometry, b => b.A("OUT", "EMIT", R(14), R(RZ)))));
            cases.Add(new Case("attr.gs.out_operand", Stage(V.Geometry, b => b.A("OUT", "EMIT", R(14), I(0), R(14)))));
            // feature scan: per-patch outputs, fixed-function inputs, layer / viewport / clip / viewport mask outputs in every stage
            foreach (V st in vtg.Append(V.Fragment))
                cases.Add(new Case($"attr.{StageTag(st)}.features", Stage(st, b =>
                {
                    foreach (int a in new[] { 0x2e8, 0x280, 0x2a0, 0x300, 0x070, 0x074, 0x2f8, 0x2fc }) { b.A("ALD", "", R(11), A(a)); b.A("IADD3", "", R(0), R(0), R(11), RZr()); }
                    if (st == V.Fragment) { b.A("I2F", "", R(0), R(0)); return; }
                    foreach (int a in new[] { 0x064, 0x068, 0x2c0, 0x2c4, 0x2dc, 0x3a0, 0x2e8, 0x280, 0x300 }) b.A("AST", "", A(a), R(4));
                    b.A("AST", "P", A(0x18), R(4)); b.A("AST", "P", A(0x1fc), R(4)); b.A("AST", "P", A(0x200), R(4)); b.A("ALD", "P", R(12), A(0x1c)); b.A("AST", "", A(0x84), R(12));
                    VsOut(b);
                })));
        }

        // ---- cf: branches with conditions, subroutines, jump tables, unreachable code ----

        static void ControlFlowCases(List<Case> cases)
        {
            void Cf(string name, Action<B> body, Spec s = null) => cases.Add(new Case("cf." + name, Frag(b => { In(b); body(b); }, s)));
            Cf("bra_cond", b => { b.G(0, false, "BRA", "", P(1), L(b.N + 3)); b.A("FADD", "", R(0), R(5), R(6)); b.A("BRA", "", P(2, true), L(b.N + 2)); b.A("FMUL", "", R(1), R(5), R(6)); b.A("MOV", "", R(2), R(7)); });
            Cf("bra_uniform", b => { b.A("UISETP", "NE.AND", UP(1), UP(7), U(4), I(0), UP(7)); b.A("BRA", "U", UP(1, true), L(b.N + 2)); b.A("FADD", "", R(0), R(5), R(6)); b.A("MOV", "", R(1), R(7)); });
            Cf("bra_pt", b => { b.A("BRA", "", PT, L(b.N + 2)); b.A("FADD", "", R(0), R(5), R(6)); b.A("MOV", "", R(1), R(7)); });
            Cf("bra_notarget", b => b.A("BRA", "", R(4)));
            Cf("loop", b => { int top = b.N; b.A("FADD", "", R(0), R(0), R(5)); b.A("IADD3", "", R(9), R(9), I(1), RZr()); b.A("ISETP", "LT.AND", P(1), PT, R(9), I(40), PT); b.G(1, false, "BRA", "", L(top)); });
            Cf("loop_nested", b => { int outer = b.N; b.A("MOV", "", R(11), I(0)); int inner = b.N; b.A("FADD", "", R(0), R(0), R(5)); b.A("IADD3", "", R(11), R(11), I(1), RZr()); b.A("ISETP", "LT.AND", P(1), PT, R(11), I(4), PT); b.G(1, false, "BRA", "", L(inner));
                b.A("IADD3", "", R(9), R(9), I(1), RZr()); b.A("ISETP", "LT.AND", P(2), PT, R(9), I(40), PT); b.G(2, false, "BRA", "", L(outer)); b.G(0, false, "BRA", "", L(b.N + 2)); b.A("MOV", "", R(1), R(7)); });
            Cf("loop_break", b => { int top = b.N; b.A("FADD", "", R(0), R(0), R(5)); b.A("ISETP", "GT.AND", P(2), PT, R(9), I(77), PT); b.G(2, false, "BRA", "", L(b.N + 4)); b.A("IADD3", "", R(9), R(9), I(1), RZr());
                b.A("ISETP", "LT.AND", P(1), PT, R(9), I(100), PT); b.G(1, false, "BRA", "", L(top)); b.A("MOV", "", R(1), R(9)); });
            Cf("exit_early", b => { b.G(0, false, "EXIT", ""); b.A("FADD", "", R(0), R(5), R(6)); b.G(0, true, "BRA", "", L(b.N + 2)); b.A("EXIT", ""); b.A("MOV", "", R(1), R(7)); });
            Cf("kill_branch", b => { b.G(0, false, "BRA", "", L(b.N + 2)); b.A("KILL", ""); b.A("MOV", "", R(1), R(7)); });
            Cf("unreachable", b => { b.A("BRA", "", L(b.N + 3)); b.A("FADD", "", R(0), R(5), R(6)); b.A("EXIT", ""); b.A("MOV", "", R(1), R(7)); });
            Cf("diamond_chain", b => { for (int k = 0; k < 6; k++) { b.G(k % 2, k % 3 == 0, "BRA", "", L(b.N + 3)); b.A("FADD", "", R(k % 4), R(5), R(6)); b.A("BRA", "", L(b.N + 2)); b.A("FMUL", "", R(k % 4), R(5), R(7)); b.A("ISETP", "GT.AND", P(1), PT, R(9), I((uint)k * 3), PT); } });
            // subroutines: "MOV Rx, <return address>; CALL target" with the callee ending in RET (inlined), nested, guarded
            Cf("call_sub", b =>
            {
                int call = b.N + 1;
                b.A("MOV", "", R(20), I((uint)((call + 1) * 16))); b.A("CALL", "REL.NOINC", L(call + 3)); b.A("FADD", "", R(0), R(0), R(1)); b.A("EXIT", "");
                b.A("FMUL", "", R(1), R(5), R(6)); b.G(0, false, "BRA", "", L(b.N + 2)); b.A("FADD", "", R(1), R(1), R(7)); b.G(0, true, "RET", "REL.NODEC", R(20), I(0)); b.A("MOV", "", R(2), R(7)); b.A("RET", "REL.NODEC", R(20), I(0));
            }, new Spec { });
            Cf("call_nested", b =>
            {
                b.A("MOV", "", R(20), I((uint)((b.N + 2) * 16))); b.A("CALL", "REL.NOINC", L(b.N + 3)); b.A("FADD", "", R(0), R(0), R(1)); b.A("EXIT", "");
                int f1 = b.N; b.A("MOV", "", R(21), I((uint)((f1 + 2) * 16))); b.A("CALL", "REL.NOINC", L(f1 + 4)); b.A("FADD", "", R(1), R(1), R(7)); b.A("RET", "REL.NODEC", R(20), I(0));
                b.A("FMUL", "", R(1), R(5), R(6)); b.A("RET", "REL.NODEC", R(21), I(0));
            });
            Cf("call_guarded", b =>
            {
                b.A("MOV", "", R(20), I((uint)((b.N + 2) * 16))); b.G(0, false, "CALL", "REL.NOINC", L(b.N + 3)); b.A("FADD", "", R(0), R(0), R(1)); b.A("EXIT", "");
                b.A("FMUL", "", R(1), R(5), R(6)); b.A("RET", "REL.NODEC", R(20), I(0));
            });
            Cf("call_deep", b =>
            {
                int n0 = b.N; b.A("MOV", "", R(20), I((uint)((n0 + 2) * 16))); b.A("CALL", "REL.NOINC", L(n0 + 3)); b.A("EXIT", "");
                for (int d = 0; d < 5; d++) { int s = b.N; b.A("MOV", "", R(21 + d), I((uint)((s + 2) * 16))); b.A("CALL", "REL.NOINC", L(s + 4)); b.A("FADD", "", R(0), R(0), R(5)); b.A("RET", "REL.NODEC", R(20 + d), I(0)); }
                b.A("RET", "REL.NODEC", R(25), I(0));
            });
            Cf("call_noreturnaddr", b => { b.A("CALL", "REL.NOINC", L(b.N + 2)); b.A("EXIT", ""); b.A("FMUL", "", R(1), R(5), R(6)); b.A("RET", "REL.NODEC", R(20), I(0)); });
            Cf("call_jump", b => { b.A("CALL", "REL.NOINC", L(b.N + 2)); b.A("FADD", "", R(0), R(5), R(6)); b.A("FMUL", "", R(1), R(5), R(6)); });
            Cf("call_out_of_sub", b =>
            {
                b.A("MOV", "", R(20), I((uint)((b.N + 2) * 16))); b.A("CALL", "REL.NOINC", L(b.N + 3)); b.A("FADD", "", R(0), R(0), R(1)); b.A("EXIT", "");
                b.A("FMUL", "", R(1), R(5), R(6)); b.G(0, false, "BRA", "", L(2)); b.A("RET", "REL.NODEC", R(20), I(0));
            });
            Cf("ret_main", b => { b.G(0, false, "RET", "REL.NODEC", R(20), I(0)); b.A("MOV", "", R(0), R(5)); });
            // BRX through a jump table in c[1]: bound by IMNMX.U32 or SEL, index by SHF.L or IMAD.SHL, through MOVs; targets relative to the BRX
            // entries are relative to the BRX's base address: its address + 0x10 + rel
            uint[] Table(int brx, int rel, params int[] targets) => targets.Select(t => (uint)(t * 16 - ((brx + 1) * 16 + rel))).ToArray();
            void Brx(string name, Action<B> sel, Func<int, uint[]> table, int rel = 0, bool text = false, bool knownTargets = false)
            {
                // layout: prefix (6) + In (6) = 12 instructions, sel, LDC, BRX, then three targets of two instructions each
                cases.Add(new Case("cf." + name, e =>
                {
                    var probe = new B(); for (int k = 0; k < 12; k++) probe.A("NOP", ""); sel(probe); int brx = probe.N + 1;
                    var spec = new Spec { Constants = table(brx).Concat(new uint[] { 0xffff0 }).ToArray() };
                    if (knownTargets) spec.IndirectTargets = new() { [brx * 16] = new[] { (brx + 1) * 16, (brx + 3) * 16 } };
                    int relv = rel == int.MinValue ? -(brx + 1) * 16 : rel;
                    e.Out("", e.Make(V.Fragment, b =>
                    {
                        In(b); sel(b);
                        b.A("LDC", "", R(13), CI(1, 0x0, 12));
                        O[] ops = text ? new[] { X($"R13 {(relv < 0 ? "-" : "")}0x{Math.Abs(relv):x}") } : new[] { IN(relv), R(13) };
                        b.L.Add(new SassInst(b.N * 16, 0, 0, 7, false, false, "BRX", Array.Empty<string>(), ops, 0, 0));
                        b.A("FADD", "", R(0), R(5), R(6)); b.A("EXIT", "");
                        b.A("FMUL", "", R(0), R(5), R(6)); b.A("EXIT", "");
                        b.A("MOV", "", R(0), R(7)); b.A("EXIT", "");
                    }, spec).Translate());
                }));
            }
            Brx("brx_imnmx", b => { b.A("IMNMX", "U32", R(11), R(9), I(2), PT); b.A("SHF", "L.U32", R(12), R(11), I(2), RZr()); }, n => Table(n, 0, n + 1, n + 3, n + 5));
            Brx("brx_sel", b => { b.A("ISETP", "GT.U32.AND", P(1), PT, R(9), I(2), PT); b.A("SEL", "", R(11), R(9), I(2), P(1)); b.A("MOV", "", R(14), R(11)); b.A("IMAD", "SHL", R(12), R(14), I(4), RZr()); }, n => Table(n, 0, n + 1, n + 3, n + 5));
            Brx("brx_unbounded", b => { b.A("SHF", "L.U32", R(12), R(9), I(2), RZr()); }, n => Table(n, 0, n + 1, n + 3, n + 5));
            Brx("brx_badentry", b => { b.A("IMNMX", "U32", R(11), R(9), I(2), PT); b.A("SHF", "L.U32", R(12), R(11), I(2), RZr()); }, n => Table(n, 0, n + 1, n + 3).Append(0x7000u).ToArray());
            Brx("brx_empty", b => { b.A("SHF", "L.U32", R(12), R(9), I(2), RZr()); }, n => new uint[] { 0x7000 });
            Brx("brx_text", b => { b.A("IMNMX", "U32", R(11), R(9), I(1), PT); b.A("SHF", "L.U32", R(12), R(11), I(2), RZr()); }, n => Table(n, -(n + 1) * 16, n + 1, n + 3), rel: int.MinValue, text: true);
            Brx("brx_negrel", b => { b.A("IMNMX", "U32", R(11), R(9), I(1), PT); b.A("MOV", "", R(15), R(11)); b.A("SHF", "L.U32", R(12), R(15), I(2), RZr()); }, n => Table(n, -(n + 1) * 16, n + 1, n + 3), rel: int.MinValue);
            Brx("brx_known", b => { b.A("MOV", "", R(12), I(0)); }, n => new uint[0], knownTargets: true);
            cases.Add(new Case("cf.brx_notable", Frag(b => { In(b); b.L.Add(new SassInst(b.N * 16, 0, 0, 7, false, false, "BRX", Array.Empty<string>(), new[] { IN(-0x100), R(9) }, 0, 0)); b.A("MOV", "", R(0), R(5)); })));
            cases.Add(new Case("cf.brxu_guarded", e =>
            {
                e.Out("", e.Make(V.Fragment, b =>
                {
                    In(b); b.A("R2UR", "", U(6), R(9)); b.A("UIMNMX", "U32", U(6), U(6), I(1), UP(7)); b.A("USHF", "L.U32", U(7), U(6), I(2), U(63)); b.A("ULDC", "", U(8), CIU(1, 0, 7));
                    int n = b.N; b.L.Add(new SassInst(n * 16, 0, 0, 0, false, false, "BRXU", Array.Empty<string>(), new[] { IN(0), U(8) }, 0, 0));
                    b.A("FADD", "", R(0), R(5), R(6)); b.A("EXIT", ""); b.A("FMUL", "", R(0), R(5), R(6)); b.A("EXIT", "");
                }, new Spec { Constants = new uint[] { 0x0, 0x20 } }).Translate());
            }));
            cases.Add(new Case("cf.brx_in_sub", e =>
            {
                e.Out("", e.Make(V.Fragment, b =>
                {
                    In(b); int n0 = b.N; b.A("MOV", "", R(20), I((uint)((n0 + 2) * 16))); b.A("CALL", "REL.NOINC", L(n0 + 4)); b.A("FADD", "", R(0), R(0), R(1)); b.A("EXIT", "");
                    b.A("IMNMX", "U32", R(11), R(9), I(1), PT); b.A("SHF", "L.U32", R(12), R(11), I(2), RZr()); b.A("LDC", "", R(13), CI(1, 0, 12));
                    int brx = b.N; b.L.Add(new SassInst(brx * 16, 0, 0, 0, false, false, "BRX", Array.Empty<string>(), new[] { IN(0), R(13) }, 0, 0));
                    b.A("FADD", "", R(1), R(5), R(6)); b.A("RET", "REL.NODEC", R(20), I(0)); b.A("FMUL", "", R(1), R(5), R(6)); b.A("RET", "REL.NODEC", R(20), I(0));
                }, new Spec { Constants = new uint[] { 0x0, 0x20 } }).Translate());
            }));
            // CUDA kernel flag (bank 0 is CUDA's), with a known BRX target table
            cases.Add(new Case("cf.cuda", e =>
            {
                e.Out("", e.Make(V.Compute, b =>
                {
                    In(b); int n = b.N; b.L.Add(new SassInst(n * 16, 0, 0, 7, false, false, "BRX", Array.Empty<string>(), new[] { IN(0), R(9) }, 0, 0));
                    b.A("FADD", "", R(0), R(5), R(6)); b.A("BRA", "", L(n + 3)); b.A("FMUL", "", R(0), R(5), R(6));
                    b.A("MOV", "", R(20), C(0, 0x160)); b.A("MOV", "", R(21), C(0, 0x164)); b.A("STG", "E", M(20), R(0)); b.A("EXIT", "");
                }, new Spec { Cuda = true, IndirectTargets = new() { [12 * 16] = new[] { 13 * 16, 15 * 16 } } }).Translate());
            }));
            // random branchy programs (fixed seeds): forward and backward conditional branches, unconditional jumps (also into loops),
            // guarded exits and kills; they reach the structurizer's goto elimination and the CFG cleanups the hand-written ones miss
            for (int seed = 0; seed < 200; seed++)
            {
                int sd = seed;
                cases.Add(new Case($"cf.random_{sd:d3}", Frag(b => { In(b); RandomBody(b, sd); })));
            }
            cases.Add(new Case("cf.brx_noops", Frag(b => { In(b); b.L.Add(new SassInst(b.N * 16, 0, 0, 7, false, false, "BRX", Array.Empty<string>(), Array.Empty<O>(), 0, 0)); b.A("MOV", "", R(0), R(5)); })));
            cases.Add(new Case("cf.brx_badtext", Frag(b => { In(b); b.L.Add(new SassInst(b.N * 16, 0, 0, 7, false, false, "BRX", Array.Empty<string>(), new[] { X("R13") }, 0, 0)); b.A("MOV", "", R(0), R(5)); })));
            cases.Add(new Case("cf.brx_movsel", Frag(b =>
            {
                In(b); b.A("IMNMX", "U32", R(11), R(9), I(1), PT); b.A("SHF", "L.U32", R(12), R(11), I(2), RZr()); b.A("LDC", "", R(13), CI(1, 0, 12)); b.A("MOV", "", R(16), R(13)); b.A("R2UR", "", U(5), R(16)); b.A("UMOV", "", U(6), U(5));
                int n = b.N; b.L.Add(new SassInst(n * 16, 0, 0, 7, false, false, "BRXU", Array.Empty<string>(), new[] { IN(0), U(6) }, 0, 0));
                b.A("FADD", "", R(0), R(5), R(6)); b.A("EXIT", ""); b.A("FMUL", "", R(0), R(5), R(6)); b.A("EXIT", "");
            }, new Spec { Constants = new uint[] { 0x0, 0x20 } })));
            // the instruction list ends without EXIT (falls off the end) and an empty program
            cases.Add(new Case("cf.no_exit", Frag(b => { In(b); b.A("FADD", "", R(0), R(5), R(6)); }, new Spec { NoPrefix = true })));
            cases.Add(new Case("cf.empty", Frag(b => { }, new Spec { NoPrefix = true })));
            cases.Add(new Case("cf.empty_compute", Stage(V.Compute, b => { }, new Spec { NoPrefix = true })));
        }
    }
}
