using Ryujinx.Graphics.Shader.Decoders;
using Ryujinx.Graphics.Shader.IntermediateRepresentation;
using Ryujinx.Graphics.Shader.Translation;

using static Ryujinx.Graphics.Shader.Instructions.InstEmitAluHelper;
using static Ryujinx.Graphics.Shader.Instructions.InstEmitHelper;

namespace Ryujinx.Graphics.Shader.Instructions
{
    static partial class InstEmit
    {
        public static void DmnmxR(EmitterContext context)
        {
            InstDmnmxR op = context.GetOp<InstDmnmxR>();

            Operand srcA = GetSrcReg(context, op.SrcA, isFP64: true);
            Operand srcB = GetSrcReg(context, op.SrcB, isFP64: true);
            Operand srcPred = GetPredicate(context, op.SrcPred, op.SrcPredInv);

            EmitFmnmx(context, srcA, srcB, srcPred, op.Dest, op.AbsA, op.AbsB, op.NegA, op.NegB, op.WriteCC, isFP64: true);
        }

        public static void DmnmxI(EmitterContext context)
        {
            InstDmnmxI op = context.GetOp<InstDmnmxI>();

            Operand srcA = GetSrcReg(context, op.SrcA, isFP64: true);
            Operand srcB = GetSrcImm(context, Imm20ToFloat(op.Imm20), isFP64: true);
            Operand srcPred = GetPredicate(context, op.SrcPred, op.SrcPredInv);

            EmitFmnmx(context, srcA, srcB, srcPred, op.Dest, op.AbsA, op.AbsB, op.NegA, op.NegB, op.WriteCC, isFP64: true);
        }

        public static void DmnmxC(EmitterContext context)
        {
            InstDmnmxC op = context.GetOp<InstDmnmxC>();

            Operand srcA = GetSrcReg(context, op.SrcA, isFP64: true);
            Operand srcB = GetSrcCbuf(context, op.CbufSlot, op.CbufOffset, isFP64: true);
            Operand srcPred = GetPredicate(context, op.SrcPred, op.SrcPredInv);

            EmitFmnmx(context, srcA, srcB, srcPred, op.Dest, op.AbsA, op.AbsB, op.NegA, op.NegB, op.WriteCC, isFP64: true);
        }

        public static void FmnmxR(EmitterContext context)
        {
            InstFmnmxR op = context.GetOp<InstFmnmxR>();

            Operand srcA = GetSrcReg(context, op.SrcA);
            Operand srcB = GetSrcReg(context, op.SrcB);
            Operand srcPred = GetPredicate(context, op.SrcPred, op.SrcPredInv);

            EmitFmnmx(context, srcA, srcB, srcPred, op.Dest, op.AbsA, op.AbsB, op.NegA, op.NegB, op.WriteCC);
        }

        public static void FmnmxI(EmitterContext context)
        {
            InstFmnmxI op = context.GetOp<InstFmnmxI>();

            Operand srcA = GetSrcReg(context, op.SrcA);
            Operand srcB = GetSrcImm(context, Imm20ToFloat(op.Imm20));
            Operand srcPred = GetPredicate(context, op.SrcPred, op.SrcPredInv);

            EmitFmnmx(context, srcA, srcB, srcPred, op.Dest, op.AbsA, op.AbsB, op.NegA, op.NegB, op.WriteCC);
        }

        public static void FmnmxC(EmitterContext context)
        {
            InstFmnmxC op = context.GetOp<InstFmnmxC>();

            Operand srcA = GetSrcReg(context, op.SrcA);
            Operand srcB = GetSrcCbuf(context, op.CbufSlot, op.CbufOffset);
            Operand srcPred = GetPredicate(context, op.SrcPred, op.SrcPredInv);

            EmitFmnmx(context, srcA, srcB, srcPred, op.Dest, op.AbsA, op.AbsB, op.NegA, op.NegB, op.WriteCC);
        }

        private static void EmitFmnmx(
            EmitterContext context,
            Operand srcA,
            Operand srcB,
            Operand srcPred,
            int rd,
            bool absoluteA,
            bool absoluteB,
            bool negateA,
            bool negateB,
            bool writeCC,
            bool isFP64 = false)
        {
            Instruction fpType = isFP64 ? Instruction.FP64 : Instruction.FP32;

            srcA = context.FPAbsNeg(srcA, absoluteA, negateA, fpType);
            srcB = context.FPAbsNeg(srcB, absoluteB, negateB, fpType);

            Operand res = EmitFPMinMaxFolded(context, srcPred, srcA, srcB, fpType);

            SetDest(context, res, rd, isFP64);

            SetFPZnFlags(context, res, writeCC, fpType);
        }

        private static bool IsSameFloatOperand(Operand a, Operand b)
        {
            if (ReferenceEquals(a, b))
            {
                return true;
            }

            if (a.Type == OperandType.Constant && b.Type == OperandType.Constant)
            {
                return a.Value == b.Value;
            }

            return a.Type == OperandType.Register && b.Type == OperandType.Register && a.Value == b.Value;
        }

        private static bool TryUnwrapNeg(Operand operand, Instruction fpType, out Operand inner)
        {
            if (operand.AsgOp is Operation op && op.Inst == (fpType | Instruction.Negate))
            {
                inner = op.GetSource(0);
                return true;
            }

            inner = null;
            return false;
        }

        // Fold identical-operand FMNMX(x, x) -> x, opposite-sign FMNMX(x, -x) -> abs(x) / -abs(x),
        // and constant-predicate min/max without emitting both sides.
        internal static Operand EmitFPMinMaxFolded(EmitterContext context, Operand isMin, Operand a, Operand b, Instruction fpType)
        {
            bool hasConstPred = isMin.Type == OperandType.Constant;
            bool pickMin = hasConstPred && isMin.Value != 0;

            if (IsSameFloatOperand(a, b))
            {
                return a;
            }

            Operand oppBase = null;
            if (TryUnwrapNeg(b, fpType, out Operand nb) && IsSameFloatOperand(a, nb))
            {
                oppBase = a;
            }
            else if (TryUnwrapNeg(a, fpType, out Operand na) && IsSameFloatOperand(na, b))
            {
                oppBase = b;
            }

            if (oppBase != null)
            {
                Operand absVal = context.FPAbsolute(oppBase, fpType);
                if (hasConstPred)
                {
                    return pickMin ? context.FPNegate(absVal, fpType) : absVal;
                }

                return context.ConditionalSelect(isMin, context.FPNegate(absVal, fpType), absVal);
            }

            if (hasConstPred)
            {
                return pickMin ? context.FPMinimum(a, b, fpType) : context.FPMaximum(a, b, fpType);
            }

            return context.ConditionalSelect(isMin, context.FPMinimum(a, b, fpType), context.FPMaximum(a, b, fpType));
        }
    }
}
