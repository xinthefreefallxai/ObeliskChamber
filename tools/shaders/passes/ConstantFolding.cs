// Constant folding: an operation whose sources are all constants becomes a copy of its result, computed here with the
// shader's 32-bit integer and float rules. A constant-buffer load at constant indices becomes the constant-buffer operand.
//
// Derived from Ryujinx's Translation/Optimizations/ConstantFolding (MIT, Copyright (c) Ryujinx Team and Contributors) with the
// same results, including where .NET throws (Math.Clamp with min > max, int.MinValue / -1): the translation then fails as before.
// One difference: the typed FP32 IsNan folds (Ryujinx's case matched the untyped op, which the emitter never makes).

using Ryujinx.Graphics.Shader.IntermediateRepresentation;
using Ryujinx.Graphics.Shader.Translation;
using System;
using System.Numerics;
using static Ryujinx.Graphics.Shader.IntermediateRepresentation.OperandHelper;
using IrOp = Ryujinx.Graphics.Shader.IntermediateRepresentation.Instruction;

namespace Nx.Shaders.Passes
{
    static class ConstantFolding
    {
        public static void RunPass(ResourceManager resourceManager, Operation operation)
        {
            if (!AllSourcesConstant(operation))
            {
                return;
            }

            if (operation.Inst == IrOp.Load)
            {
                FoldConstantBufferLoad(resourceManager, operation);
                return;
            }

            int? result = Evaluate(operation);

            if (result.HasValue)
            {
                operation.TurnIntoCopy(Const(result.Value));
            }
        }

        // The folded value as the 32 bits of the constant (floats as their bit pattern, comparisons as IrConsts.True/False),
        // or null for an instruction we don't fold.
        private static int? Evaluate(Operation op)
        {
            int I(int index) => op.GetSource(index).Value;
            uint U(int index) => (uint)op.GetSource(index).Value;
            float F(int index) => op.GetSource(index).AsFloat();

            return op.Inst switch
            {
                IrOp.Add => I(0) + I(1),
                IrOp.Subtract => I(0) - I(1),
                IrOp.Multiply => I(0) * I(1),
                IrOp.Divide => I(1) != 0 ? I(0) / I(1) : 0,
                IrOp.Negate => -I(0),
                IrOp.Minimum => Math.Min(I(0), I(1)),
                IrOp.Maximum => Math.Max(I(0), I(1)),
                IrOp.MinimumU32 => (int)Math.Min(U(0), U(1)),
                IrOp.MaximumU32 => (int)Math.Max(U(0), U(1)),
                IrOp.Clamp => Math.Clamp(I(0), I(1), I(2)),
                IrOp.ClampU32 => (int)Math.Clamp(U(0), U(1), U(2)),

                IrOp.BitCount => BitOperations.PopCount(U(0)),
                IrOp.BitwiseAnd => I(0) & I(1),
                IrOp.BitwiseOr => I(0) | I(1),
                IrOp.BitwiseExclusiveOr => I(0) ^ I(1),
                IrOp.BitwiseNot => ~I(0),
                IrOp.ShiftLeft => I(0) << I(1),
                IrOp.ShiftRightS32 => I(0) >> I(1),
                IrOp.ShiftRightU32 => (int)(U(0) >> I(1)),
                IrOp.BitfieldExtractU32 => ExtractBits(I(0), I(1), I(2)),
                IrOp.BitfieldExtractS32 => SignExtend(ExtractBits(I(0), I(1), I(2)), I(2)),

                IrOp.CompareEqual => Bool(I(0) == I(1)),
                IrOp.CompareNotEqual => Bool(I(0) != I(1)),
                IrOp.CompareLess => Bool(I(0) < I(1)),
                IrOp.CompareLessOrEqual => Bool(I(0) <= I(1)),
                IrOp.CompareGreater => Bool(I(0) > I(1)),
                IrOp.CompareGreaterOrEqual => Bool(I(0) >= I(1)),
                IrOp.CompareLessU32 => Bool(U(0) < U(1)),
                IrOp.CompareLessOrEqualU32 => Bool(U(0) <= U(1)),
                IrOp.CompareGreaterU32 => Bool(U(0) > U(1)),
                IrOp.CompareGreaterOrEqualU32 => Bool(U(0) >= U(1)),

                IrOp.FP32 | IrOp.Add => Bits(F(0) + F(1)),
                IrOp.FP32 | IrOp.Subtract => Bits(F(0) - F(1)),
                IrOp.FP32 | IrOp.Multiply => Bits(F(0) * F(1)),
                IrOp.FP32 | IrOp.Divide => Bits(F(0) / F(1)),
                IrOp.FP32 | IrOp.Negate => Bits(-F(0)),
                IrOp.FP32 | IrOp.Clamp => Bits(Math.Clamp(F(0), F(1), F(2))),

                IrOp.FP32 | IrOp.CompareEqual => Bool(F(0) == F(1)),
                IrOp.FP32 | IrOp.CompareNotEqual => Bool(F(0) != F(1)),
                IrOp.FP32 | IrOp.CompareLess => Bool(F(0) < F(1)),
                IrOp.FP32 | IrOp.CompareLessOrEqual => Bool(F(0) <= F(1)),
                IrOp.FP32 | IrOp.CompareGreater => Bool(F(0) > F(1)),
                IrOp.FP32 | IrOp.CompareGreaterOrEqual => Bool(F(0) >= F(1)),
                IrOp.FP32 | IrOp.IsNan => Bool(float.IsNaN(F(0))),   // the emitter always adds the type (EmitterInsts.IsNan)

                // One half of the packed pair, chosen by the operation's index, widened to float.
                IrOp.UnpackHalf2x16 => Bits((float)BitConverter.UInt16BitsToHalf((ushort)((I(0) >> op.Index * 16) & 0xffff))),

                _ => null,
            };
        }

        // A load from a bound constant buffer's first field at constant vector and element indices reads one known word.
        private static void FoldConstantBufferLoad(ResourceManager resourceManager, Operation operation)
        {
            if (operation.StorageKind != StorageKind.ConstantBuffer || operation.SourcesCount != 4)
            {
                return;
            }

            int binding = operation.GetSource(0).Value;
            int fieldIndex = operation.GetSource(1).Value;

            if (resourceManager.TryGetConstantBufferSlot(binding, out int slot) && fieldIndex == 0)
            {
                int vector = operation.GetSource(2).Value;
                int element = operation.GetSource(3).Value;

                operation.TurnIntoCopy(Cbuf(slot, vector * 4 + element));
            }
        }

        private static bool AllSourcesConstant(Operation operation)
        {
            for (int i = 0; i < operation.SourcesCount; i++)
            {
                if (operation.GetSource(i).Type != OperandType.Constant)
                {
                    return false;
                }
            }

            return true;
        }

        // Bits [lsb, lsb + length) of value, zero-extended. Both shift counts wrap at 32 as C# shifts do, so a length of 0
        // keeps every bit above lsb (the same as Ryujinx's BitfieldExtensions.Extract).
        private static int ExtractBits(int value, int lsb, int length)
        {
            return (int)(((uint)value >> lsb) & (uint.MaxValue >> (32 - length)));
        }

        // Sign-extends the low length bits (the shift count wraps at 32 too).
        private static int SignExtend(int value, int length)
        {
            int shift = 32 - length;

            return (value << shift) >> shift;
        }

        private static int Bool(bool value) => value ? IrConsts.True : IrConsts.False;

        private static int Bits(float value) => BitConverter.SingleToInt32Bits(value);
    }
}
