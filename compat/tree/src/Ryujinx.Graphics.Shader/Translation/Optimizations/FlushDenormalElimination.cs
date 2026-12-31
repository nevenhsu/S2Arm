using Ryujinx.Graphics.Shader.Instructions;
using Ryujinx.Graphics.Shader.IntermediateRepresentation;
using System.Collections.Generic;
using System.Linq;

namespace Ryujinx.Graphics.Shader.Translation.Optimizations
{
    // S2Arm: removes the explicit .FTZ flushes (InstEmitAluHelper.FlushDenormal: |x| < FLT_MIN ? 0 : x) that cannot change a result, after copies and constants
    // have been propagated (the emitter sees registers, not values). Idea ported from nxnative b39bfa851 (MIT); the walk up the dominator chain replaces
    // its recursion over the dominator tree, which is as deep as the shader is long.
    // 1. isnan(ftz(x)) is isnan(x).
    // 2. A comparison with a normal, non-zero constant orders a subnormal exactly as it orders 0.
    // 3. A value that cannot be subnormal needs no flush where it is only compared (elsewhere the flush also turns -0 into +0).
    // 4. The same value flushed twice, one flush dominating the other, is flushed once.
    static class FlushDenormalElimination
    {
        public static bool RunPass(BasicBlock[] blocks)
        {
            List<(BasicBlock Block, Operation Flush, Operand Value)> flushes = null;
            bool modified = false;

            for (int blkIndex = 0; blkIndex < blocks.Length; blkIndex++)
            {
                BasicBlock block = blocks[blkIndex];

                for (LinkedListNode<INode> node = block.Operations.First; node != null; node = node.Next)
                {
                    if (node.Value is not Operation { Inst: Instruction.ConditionalSelect, Dest: not null } flush ||
                        !InstEmitAluHelper.TryUnwrapFlushDenormal(flush.Dest, out Operand value))
                    {
                        continue;
                    }

                    modified |= BypassInUses(flush.Dest, value);

                    if (flush.Dest.UseOps.Count == 0)
                    {
                        continue;
                    }

                    if (InstEmitAluHelper.IsProvablyNonSubnormalF32(value) && flush.Dest.UseOps.All(IsComparison))
                    {
                        flush.TurnIntoCopy(value);
                        modified = true;
                        continue;
                    }

                    (flushes ??= []).Add((block, flush, value));
                }
            }

            return (flushes != null && flushes.Count > 1 && ShareDominatingFlushes(flushes)) || modified;
        }

        private static bool BypassInUses(Operand flushed, Operand value)
        {
            bool modified = false;

            foreach (INode node in flushed.UseOps.ToArray())
            {
                if (node is not Operation use)
                {
                    continue;
                }

                if (use.Inst == (Instruction.FP32 | Instruction.IsNan))
                {
                    use.SetSource(0, value);
                    modified = true;
                }
                else if (IsComparison(use))
                {
                    for (int index = 0; index < 2; index++)
                    {
                        if (use.GetSource(index) == flushed && InstEmitAluHelper.IsNormalNonZeroConstF32(use.GetSource(index ^ 1)))
                        {
                            use.SetSource(index, value);
                            modified = true;
                        }
                    }
                }
            }

            return modified;
        }

        private static bool ShareDominatingFlushes(List<(BasicBlock Block, Operation Flush, Operand Value)> flushes)
        {
            bool modified = false;

            foreach (var group in flushes.GroupBy(x => Key(x.Value)).Where(x => x.Skip(1).Any()))
            {
                // The first flush of each block; the list is in block order, and in program order inside a block.
                Dictionary<BasicBlock, Operation> firstInBlock = [];

                foreach ((BasicBlock block, Operation flush, _) in group)
                {
                    firstInBlock.TryAdd(block, flush);
                }

                foreach ((BasicBlock block, Operation flush, _) in group)
                {
                    // Taking the outermost dominating flush keeps every replacement pointing at one that stays.
                    Operation dominating = firstInBlock[block] != flush ? firstInBlock[block] : null;
                    BasicBlock current = block;

                    while (current.ImmediateDominator != null && current.ImmediateDominator != current)
                    {
                        current = current.ImmediateDominator;

                        if (firstInBlock.TryGetValue(current, out Operation candidate))
                        {
                            dominating = candidate;
                        }
                    }

                    if (dominating != null)
                    {
                        flush.TurnIntoCopy(dominating.Dest);
                        modified = true;
                    }
                }
            }

            return modified;
        }

        // Constants and constant buffer words are a new operand at every use; anything else is the one operand of its assignment.
        private static (OperandType, int, Operand) Key(Operand value)
        {
            return value.Type is OperandType.Constant or OperandType.ConstantBuffer
                ? (value.Type, value.Value, null)
                : (value.Type, 0, value);
        }

        private static bool IsComparison(INode node)
        {
            return node is Operation { SourcesCount: 2 } operation &&
                   (operation.Inst & ~Instruction.Mask) == Instruction.FP32 &&
                   (operation.Inst & Instruction.Mask) is Instruction.CompareEqual or Instruction.CompareNotEqual or
                       Instruction.CompareLess or Instruction.CompareLessOrEqual or
                       Instruction.CompareGreater or Instruction.CompareGreaterOrEqual;
        }
    }
}
