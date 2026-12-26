// Our IR passes: the optimizer the translator runs on each function in SSA form. A fixed-point loop of constant folding,
// algebraic simplification, copy and phi propagation, pack/unpack folding, derivative matching and dead-code and redundant-branch
// removal, around the passes that look for patterns once (global memory to storage buffers, bindless to bound textures,
// perspective-divide removal, doubles to floats where the host has none).
//
// Derived from Ryujinx's Translation/Optimizations/Optimizer (MIT, Copyright (c) Ryujinx Team and Contributors) with the same
// results, including our former ampere-no-bindless-to-array change (fine derivatives from NVN2's SHFL.BFLY + FSWZADD become
// Ddx/Ddy). The IR (Operation, Operand, BasicBlock) is still Ryujinx's. Same results needs the same order of every IR change:
// operands' use lists are hash sets whose order follows insertion, and later passes walk them.

using Ryujinx.Graphics.Shader;
using Ryujinx.Graphics.Shader.IntermediateRepresentation;
using Ryujinx.Graphics.Shader.Translation;
using System.Collections.Generic;
using System.Diagnostics;
using System.Linq;
using IrOp = Ryujinx.Graphics.Shader.IntermediateRepresentation.Instruction;

namespace Nx.Shaders.Passes
{
    static class Optimizer
    {
        public static void RunPass(TransformContext context)
        {
            BasicBlock[] blocks = context.Blocks;

            Simplify(blocks, context.ResourceManager);

            GlobalToStorage.RunPass(context.Hfm, blocks, context.ResourceManager, context.GpuAccessor);

            bool hostHasFloat64 = context.GpuAccessor.QueryHostSupportsShaderFloat64();

            foreach (BasicBlock block in blocks)
            {
                if (context.TargetApi == TargetApi.OpenGL)
                {
                    BindlessToArray.RunPassOgl(block, context.ResourceManager);
                }

                BindlessElimination.RunPass(block, context.ResourceManager, context.GpuAccessor);

                if (context.Stage == ShaderStage.Fragment)
                {
                    RemovePerspectiveDivideRoundTrip(block);
                }

                if (!hostHasFloat64)
                {
                    DoubleToFloat.RunPass(context.Hfm, block);
                }
            }

            // Once more, for what the passes above made simpler.
            Simplify(blocks, context.ResourceManager);
        }

        /// <summary>Runs the local rewrites over all blocks until nothing changes.</summary>
        private static void Simplify(BasicBlock[] blocks, ResourceManager resources)
        {
            bool changed;

            do
            {
                changed = false;

                foreach (BasicBlock block in blocks)
                {
                    LinkedListNode<INode> node = block.Operations.First;

                    while (node != null)
                    {
                        LinkedListNode<INode> next = node.Next;
                        bool unused = IsUnused(node.Value);

                        if (node.Value is not Operation operation || unused)
                        {
                            if (!unused && node.Value is PhiNode phi)
                            {
                                unused = PropagatePhi(phi);
                            }

                            if (unused)
                            {
                                RemoveNode(block, node);
                                changed = true;
                            }

                            node = next;
                            continue;
                        }

                        ConstantFolding.RunPass(resources, operation);
                        Simplification.RunPass(operation);

                        if (DestIsLocalVar(operation))
                        {
                            if (operation.Inst == IrOp.Copy)
                            {
                                ReplaceUses(operation.Dest, operation.GetSource(0));
                                RemoveNode(block, node);
                                changed = true;
                            }
                            else if ((operation.Inst == IrOp.PackHalf2x16 && FoldUnpacks(operation)) ||
                                     (operation.Inst == IrOp.ShuffleXor && MatchDdxOrDdy(operation)))
                            {
                                if (DestHasNoUses(operation))
                                {
                                    RemoveNode(block, node);
                                }

                                changed = true;
                            }
                        }

                        node = next;
                    }

                    if (BranchElimination.RunPass(block))
                    {
                        RemoveNode(block, block.Operations.Last);
                        changed = true;
                    }
                }
            }
            while (changed);
        }

        private static void ReplaceUses(Operand value, Operand replacement)
        {
            foreach (INode use in value.UseOps.ToArray())
            {
                for (int i = 0; i < use.SourcesCount; i++)
                {
                    if (use.GetSource(i) == value)
                    {
                        use.SetSource(i, replacement);
                    }
                }
            }
        }

        /// <summary>A phi whose sources are all the same operand is that operand.</summary>
        private static bool PropagatePhi(PhiNode phi)
        {
            if (!IrUtil.AreAllSourcesTheSameOperand(phi))
            {
                return false;
            }

            ReplaceUses(phi.Dest, phi.GetSource(0));
            return true;
        }

        /// <summary>
        /// UnpackHalf2x16 of a PackHalf2x16 is the packed source it selects, when that source is a half-precision value already. The
        /// pair rounds a float to half precision (GLSL.std.450 PackHalf2x16), so for any other float the fold would drop that rounding:
        /// a TEX .F16 result of a 32-bit float texture is rounded on the console (a value below the smallest half reads as zero).
        /// </summary>
        private static bool FoldUnpacks(Operation pack)
        {
            bool changed = false;
            Operand dest = pack.Dest;
            Operand low = pack.GetSource(0);
            Operand high = pack.GetSource(1);

            foreach (INode use in dest.UseOps.ToArray())
            {
                if (use is Operation { Inst: IrOp.UnpackHalf2x16 } unpack && unpack.GetSource(0) == dest)
                {
                    Operand half = unpack.Index == 1 ? high : low;
                    if (!IsHalfExact(half, 4))
                    {
                        continue;
                    }

                    unpack.TurnIntoCopy(half);
                    changed = true;
                }
            }

            return changed;
        }

        /// <summary>
        /// The float is a half-precision value (packing it to half and back gives the same bits): a constant that is one, the result
        /// of an UnpackHalf2x16, or a select between such values. depth bounds the walk through selects.
        /// </summary>
        private static bool IsHalfExact(Operand value, int depth)
        {
            if (value.Type == OperandType.Constant)
            {
                float f = value.AsFloat();
                return float.IsNaN(f) || (float)(System.Half)f == f;
            }

            return value.AsgOp switch
            {
                Operation { Inst: IrOp.UnpackHalf2x16 } => true,
                Operation { Inst: IrOp.ConditionalSelect } sel => depth > 0 && IsHalfExact(sel.GetSource(1), depth - 1) && IsHalfExact(sel.GetSource(2), depth - 1),
                _ => false,
            };
        }

        /// <summary>
        /// Fine derivatives as NVN2 compiles them: SHFL.BFLY by 1 (x) or 2 (y) with clamp 0x1c03, then FSWZADD of (shuffled, own)
        /// with mask 0x66 (x) or 0x5a (y): neighbour minus own on one side of the quad, own minus neighbour on the other. Each such
        /// FSWZADD becomes Ddx/Ddy of the shuffle's source. <paramref name="shuffle"/> must be a ShuffleXor.
        /// </summary>
        public static bool MatchDdxOrDdy(Operation shuffle)
        {
            Debug.Assert(shuffle.Inst == IrOp.ShuffleXor);

            Operand lanes = shuffle.GetSource(1);
            Operand clamp = shuffle.GetSource(2);

            if (lanes.Type != OperandType.Constant || (lanes.Value != 1 && lanes.Value != 2) ||
                clamp.Type != OperandType.Constant || clamp.Value != 0x1c03)
            {
                return false;
            }

            bool isDdx = lanes.Value == 1;
            int wantedMask = isDdx ? 0b01100110 : 0b01011010;
            bool changed = false;

            foreach (INode use in shuffle.Dest.UseOps.ToArray())
            {
                if (use is not Operation { Inst: IrOp.SwizzleAdd } swizzleAdd)
                {
                    continue;
                }

                Operand mask = swizzleAdd.GetSource(2);

                if (swizzleAdd.GetSource(0) != shuffle.Dest ||
                    swizzleAdd.GetSource(1) != shuffle.GetSource(0) ||
                    mask.Type != OperandType.Constant ||
                    mask.Value != wantedMask)
                {
                    continue;
                }

                swizzleAdd.TurnInto(isDdx ? IrOp.Ddx : IrOp.Ddy, swizzleAdd.GetSource(1));
                changed = true;
            }

            return changed;
        }

        /// <summary>
        /// "(input * gl_FragCoord.w) * (1.0 / gl_FragCoord.w)" (perspective correction undone), in either order, becomes the input. With
        /// a rounding mode (the game's compiler writes FMUL.RZ) the rounded result becomes the input as well: the product stands for
        /// the console's own interpolation, and there is no rounding error left to correct.
        /// </summary>
        private static void RemovePerspectiveDivideRoundTrip(BasicBlock block)
        {
            foreach (INode node in block.Operations)
            {
                if (node is not Operation { Inst: IrOp.FP32 | IrOp.Multiply, KeepProduct: false } operation)
                {
                    continue;
                }

                Operand input = PerspectiveRoundTripInput(operation.GetSource(0), operation.GetSource(1)) ??
                                PerspectiveRoundTripInput(operation.GetSource(1), operation.GetSource(0));

                if (input == null)
                {
                    continue;
                }

                // unused: an earlier sweep may have unlinked it already
                if (operation.RoundedResult is Operation rounded && !DestHasNoUses(rounded))
                {
                    rounded.TurnIntoCopy(input);
                }

                operation.TurnIntoCopy(input);
            }
        }

        /// <summary>The input, when the factors are "input * gl_FragCoord.w" and "1.0 / gl_FragCoord.w"; otherwise null.</summary>
        private static Operand PerspectiveRoundTripInput(Operand product, Operand inverse)
        {
            if (product.AsgOp is not Operation { Inst: IrOp.FP32 | IrOp.Multiply } inputTimesW ||
                inverse.AsgOp is not Operation { Inst: IrOp.FP32 | IrOp.Divide } reciprocal)
            {
                return null;
            }

            Operand input = inputTimesW.GetSource(0);
            Operand one = reciprocal.GetSource(0);

            return IrUtil.IsInputLoad(input.AsgOp) &&
                   IrUtil.IsInputLoad(inputTimesW.GetSource(1).AsgOp, IoVariable.FragmentCoord, 3) &&
                   one.Type == OperandType.Constant && one.AsFloat() == 1.0f &&
                   IrUtil.IsInputLoad(reciprocal.GetSource(1).AsgOp, IoVariable.FragmentCoord, 3)
                ? input
                : null;
        }

        /// <summary>Unlinks the node from its block and clears its sources; source nodes left without uses lose their use-list
        /// entries transitively but stay in their blocks until a later dead-code sweep removes them.</summary>
        public static void RemoveNode(BasicBlock block, LinkedListNode<INode> llNode)
        {
            block.Operations.Remove(llNode);

            Queue<INode> pending = new();
            pending.Enqueue(llNode.Value);

            while (pending.TryDequeue(out INode node))
            {
                for (int i = 0; i < node.SourcesCount; i++)
                {
                    Operand source = node.GetSource(i);

                    if (source.Type == OperandType.LocalVariable && source.UseOps.Remove(node) && source.UseOps.Count == 0)
                    {
                        Debug.Assert(source.AsgOp != null);
                        pending.Enqueue(source.AsgOp);
                    }
                }
            }
        }

        private static bool IsUnused(INode node) => !HasSideEffects(node) && DestIsLocalVar(node) && DestHasNoUses(node);

        private static bool HasSideEffects(INode node) => node is Operation operation && (operation.Inst & IrOp.Mask) is
            IrOp.AtomicAdd or IrOp.AtomicAnd or IrOp.AtomicCompareAndSwap or IrOp.AtomicMaxS32 or IrOp.AtomicMaxU32 or
            IrOp.AtomicMinS32 or IrOp.AtomicMinU32 or IrOp.AtomicOr or IrOp.AtomicSwap or IrOp.AtomicXor or IrOp.Call or
            IrOp.ImageAtomic;

        private static bool DestIsLocalVar(INode node)
        {
            if (node.DestsCount == 0)
            {
                return false;
            }

            for (int i = 0; i < node.DestsCount; i++)
            {
                Operand dest = node.GetDest(i);

                if (dest != null && dest.Type != OperandType.LocalVariable)
                {
                    return false;
                }
            }

            return true;
        }

        private static bool DestHasNoUses(INode node)
        {
            for (int i = 0; i < node.DestsCount; i++)
            {
                Operand dest = node.GetDest(i);

                if (dest != null && dest.UseOps.Count != 0)
                {
                    return false;
                }
            }

            return true;
        }
    }
}
