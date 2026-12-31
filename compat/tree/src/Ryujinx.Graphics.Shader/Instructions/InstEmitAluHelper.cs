using Ryujinx.Graphics.Shader.Decoders;
using Ryujinx.Graphics.Shader.IntermediateRepresentation;
using Ryujinx.Graphics.Shader.Translation;
using System;
using static Ryujinx.Graphics.Shader.Instructions.InstEmitHelper;
using static Ryujinx.Graphics.Shader.IntermediateRepresentation.OperandHelper;

namespace Ryujinx.Graphics.Shader.Instructions
{
    static class InstEmitAluHelper
    {
        // S2Arm: packed half arithmetic (Half2Add / Half2Multiply / Half2FusedMultiplyAdd / Half2Minimum / Half2Maximum): the sources and the result are the 32-bit
        // registers, the operation works on native fp16 pairs. Only where the host says so (IGpuAccessor.QueryHostSupportsFloat16). The last source is a constant:
        // bits 4n..4n+3 are source n's swizzle (0 the pair, 2 the low half twice, 3 the high half twice), absolute value (bit 2) and negation (bit 3), then:
        public const int Half2Saturate = 1 << 12;
        public const int Half2Relu = 1 << 13;
        public const int Half2RotateB = 1 << 14;   // HFMA2 .H0_NH1: B becomes (-B.high, B.low)

        public static bool UseHalf2(EmitterContext context)
        {
            return context.TranslatorContext != null && context.TranslatorContext.GpuAccessor.QueryHostSupportsFloat16();
        }

        public static int Half2Source(int index, int swizzle, bool absolute, bool negate)
        {
            return ((swizzle & 3) | (absolute ? 4 : 0) | (negate ? 8 : 0)) << (index * 4);
        }

        public static Operand Half2(EmitterContext context, Instruction inst, int flags, params Operand[] sources)
        {
            return context.Add(inst, Local(), [.. sources, Const(flags)]);
        }

        // S2Arm: an fp32 denormal becomes 0 (.FTZ of a comparison). Translation.Optimizations.FlushDenormalElimination recognizes these three operations.
        public static Operand FlushDenormal(EmitterContext context, Operand v)
        {
            Operand denormal = context.FPCompareLess(context.FPAbsolute(v), ConstF(1.17549435e-38f));

            return context.ConditionalSelect(denormal, ConstF(0), v);
        }

        public static bool TryUnwrapFlushDenormal(Operand operand, out Operand inner)
        {
            inner = null;

            if (operand.AsgOp is not Operation { Inst: Instruction.ConditionalSelect } select ||
                !IsConst(select.GetSource(1), 0) ||
                select.GetSource(0).AsgOp is not Operation { Inst: Instruction.FP32 | Instruction.CompareLess } less ||
                !IsConst(less.GetSource(1), 0x00800000) ||
                less.GetSource(0).AsgOp is not Operation { Inst: Instruction.FP32 | Instruction.Absolute } abs)
            {
                return false;
            }

            Operand tested = abs.GetSource(0);
            Operand value = select.GetSource(2);

            // Constants and constant buffer words are a new operand at every use.
            if (tested != value &&
                !(tested.Type == value.Type && tested.Value == value.Value && value.Type is OperandType.Constant or OperandType.ConstantBuffer))
            {
                return false;
            }

            inner = value;
            return true;
        }

        private static bool IsConst(Operand operand, int value)
        {
            return operand.Type == OperandType.Constant && operand.Value == value;
        }

        // A normal non-zero number or an infinity.
        public static bool IsNormalNonZeroConstF32(Operand v)
        {
            return v.Type == OperandType.Constant && (v.Value & 0x7f800000) != 0 && (v.Value & 0x7fffffff) <= 0x7f800000;
        }

        // Whether an fp32 value is known not to be a denormal: a zero, a normal number, an infinity or a NaN.
        public static bool IsProvablyNonSubnormalF32(Operand v, int depth = 0)
        {
            if (v.Type == OperandType.Constant)
            {
                return (v.Value & 0x7f800000) != 0 || (v.Value & 0x7fffffff) == 0;
            }

            if (depth > 8 || v.AsgOp is not Operation op)
            {
                return false;
            }

            switch (op.Inst)
            {
                // The smallest half is 2^-24. The other results are 0, at least 1, or (square roots, logarithm) far above the smallest normal number.
                case Instruction.UnpackHalf2x16:
                case Instruction.ConvertS32ToFP32:
                case Instruction.ConvertU32ToFP32:
                case Instruction.FP32 | Instruction.Floor:
                case Instruction.FP32 | Instruction.Ceiling:
                case Instruction.FP32 | Instruction.Truncate:
                case Instruction.FP32 | Instruction.Round:
                case Instruction.FP32 | Instruction.SquareRoot:
                case Instruction.FP32 | Instruction.ReciprocalSquareRoot:
                case Instruction.FP32 | Instruction.LogarithmB2:
                    return true;

                case Instruction.Copy:
                case Instruction.FP32 | Instruction.Absolute:
                case Instruction.FP32 | Instruction.Negate:
                    return IsProvablyNonSubnormalF32(op.GetSource(0), depth + 1);

                // The result is one of the operands.
                case Instruction.FP32 | Instruction.Minimum:
                case Instruction.FP32 | Instruction.Maximum:
                    return IsProvablyNonSubnormalF32(op.GetSource(0), depth + 1) &&
                           IsProvablyNonSubnormalF32(op.GetSource(1), depth + 1);

                case Instruction.FP32 | Instruction.Clamp:
                    return IsProvablyNonSubnormalF32(op.GetSource(0), depth + 1) &&
                           IsProvablyNonSubnormalF32(op.GetSource(1), depth + 1) &&
                           IsProvablyNonSubnormalF32(op.GetSource(2), depth + 1);

                case Instruction.ConditionalSelect:
                    return TryUnwrapFlushDenormal(v, out _) ||
                           (IsProvablyNonSubnormalF32(op.GetSource(1), depth + 1) &&
                            IsProvablyNonSubnormalF32(op.GetSource(2), depth + 1));
            }

            return false;
        }

        public static long GetIntMin(IDstFmt type)
        {
            return type switch
            {
                IDstFmt.U16 => ushort.MinValue,
                IDstFmt.S16 => short.MinValue,
                IDstFmt.U32 => uint.MinValue,
                IDstFmt.S32 => int.MinValue,
                _ => throw new ArgumentException($"The type \"{type}\" is not a supported integer type."),
            };
        }

        public static long GetIntMax(IDstFmt type)
        {
            return type switch
            {
                IDstFmt.U16 => ushort.MaxValue,
                IDstFmt.S16 => short.MaxValue,
                IDstFmt.U32 => uint.MaxValue,
                IDstFmt.S32 => int.MaxValue,
                _ => throw new ArgumentException($"The type \"{type}\" is not a supported integer type."),
            };
        }

        public static long GetIntMin(ISrcDstFmt type)
        {
            return type switch
            {
                ISrcDstFmt.U8 => byte.MinValue,
                ISrcDstFmt.S8 => sbyte.MinValue,
                ISrcDstFmt.U16 => ushort.MinValue,
                ISrcDstFmt.S16 => short.MinValue,
                ISrcDstFmt.U32 => uint.MinValue,
                ISrcDstFmt.S32 => int.MinValue,
                _ => throw new ArgumentException($"The type \"{type}\" is not a supported integer type."),
            };
        }

        public static long GetIntMax(ISrcDstFmt type)
        {
            return type switch
            {
                ISrcDstFmt.U8 => byte.MaxValue,
                ISrcDstFmt.S8 => sbyte.MaxValue,
                ISrcDstFmt.U16 => ushort.MaxValue,
                ISrcDstFmt.S16 => short.MaxValue,
                ISrcDstFmt.U32 => uint.MaxValue,
                ISrcDstFmt.S32 => int.MaxValue,
                _ => throw new ArgumentException($"The type \"{type}\" is not a supported integer type."),
            };
        }

        public static Operand GetPredLogicalOp(EmitterContext context, BoolOp logicOp, Operand input, Operand pred)
        {
            return logicOp switch
            {
                BoolOp.And => context.BitwiseAnd(input, pred),
                BoolOp.Or => context.BitwiseOr(input, pred),
                BoolOp.Xor => context.BitwiseExclusiveOr(input, pred),
                _ => input,
            };
        }

        public static Operand Extend(EmitterContext context, Operand src, VectorSelect type)
        {
            return type switch
            {
                VectorSelect.U8B0 => ZeroExtendTo32(context, context.ShiftRightU32(src, Const(0)), 8),
                VectorSelect.U8B1 => ZeroExtendTo32(context, context.ShiftRightU32(src, Const(8)), 8),
                VectorSelect.U8B2 => ZeroExtendTo32(context, context.ShiftRightU32(src, Const(16)), 8),
                VectorSelect.U8B3 => ZeroExtendTo32(context, context.ShiftRightU32(src, Const(24)), 8),
                VectorSelect.U16H0 => ZeroExtendTo32(context, context.ShiftRightU32(src, Const(0)), 16),
                VectorSelect.U16H1 => ZeroExtendTo32(context, context.ShiftRightU32(src, Const(16)), 16),
                VectorSelect.S8B0 => SignExtendTo32(context, context.ShiftRightU32(src, Const(0)), 8),
                VectorSelect.S8B1 => SignExtendTo32(context, context.ShiftRightU32(src, Const(8)), 8),
                VectorSelect.S8B2 => SignExtendTo32(context, context.ShiftRightU32(src, Const(16)), 8),
                VectorSelect.S8B3 => SignExtendTo32(context, context.ShiftRightU32(src, Const(24)), 8),
                VectorSelect.S16H0 => SignExtendTo32(context, context.ShiftRightU32(src, Const(0)), 16),
                VectorSelect.S16H1 => SignExtendTo32(context, context.ShiftRightU32(src, Const(16)), 16),
                _ => src,
            };
        }

        public static void SetZnFlags(EmitterContext context, Operand dest, bool setCC, bool extended = false)
        {
            if (!setCC)
            {
                return;
            }

            if (extended)
            {
                // When the operation is extended, it means we are doing
                // the operation on a long word with any number of bits,
                // so we need to AND the zero flag from result with the
                // previous result when extended is specified, to ensure
                // we have ZF set only if all words are zero, and not just
                // the last one.
                Operand oldZF = GetZF();

                Operand res = context.BitwiseAnd(context.ICompareEqual(dest, Const(0)), oldZF);

                context.Copy(GetZF(), res);
            }
            else
            {
                context.Copy(GetZF(), context.ICompareEqual(dest, Const(0)));
            }

            context.Copy(GetNF(), context.ICompareLess(dest, Const(0)));
        }

        public static void SetFPZnFlags(EmitterContext context, Operand dest, bool setCC, Instruction fpType = Instruction.FP32)
        {
            if (setCC)
            {
                Operand zero = ConstF(0);

                if (fpType == Instruction.FP64)
                {
                    zero = context.FP32ConvertToFP64(zero);
                }

                context.Copy(GetZF(), context.FPCompareEqual(dest, zero, fpType));
                context.Copy(GetNF(), context.FPCompareLess(dest, zero, fpType));
            }
        }

        public static (Operand, Operand) NegateLong(EmitterContext context, Operand low, Operand high)
        {
            low = context.BitwiseNot(low);
            high = context.BitwiseNot(high);
            low = AddWithCarry(context, low, Const(1), out Operand carryOut);
            high = context.IAdd(high, carryOut);
            return (low, high);
        }

        public static Operand AddWithCarry(EmitterContext context, Operand lhs, Operand rhs, out Operand carryOut)
        {
            Operand result = context.IAdd(lhs, rhs);

            // C = Rd < Rn
            carryOut = context.INegate(context.ICompareLessUnsigned(result, lhs));

            return result;
        }
    }
}
