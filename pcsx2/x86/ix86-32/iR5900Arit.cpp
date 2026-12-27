// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "Common.h"
#include "R5900OpcodeTables.h"
#include "x86/iR5900.h"

using namespace x86Emitter;

namespace R5900::Dynarec::OpcodeImpl
{
	/*********************************************************
* Register arithmetic                                    *
* Format:  OP rd, rs, rt                                 *
*********************************************************/

	// TODO: overflow checks

#ifndef ARITHMETIC_RECOMPILE

	namespace Interp = R5900::Interpreter::OpcodeImpl;

	REC_FUNC_DEL(ADD, MIPS_Rd);
	REC_FUNC_DEL(ADDU, MIPS_Rd);
	REC_FUNC_DEL(DADD, MIPS_Rd);
	REC_FUNC_DEL(DADDU, MIPS_Rd);
	REC_FUNC_DEL(SUB, MIPS_Rd);
	REC_FUNC_DEL(SUBU, MIPS_Rd);
	REC_FUNC_DEL(DSUB, MIPS_Rd);
	REC_FUNC_DEL(DSUBU, MIPS_Rd);
	REC_FUNC_DEL(AND, MIPS_Rd);
	REC_FUNC_DEL(OR, MIPS_Rd);
	REC_FUNC_DEL(XOR, MIPS_Rd);
	REC_FUNC_DEL(NOR, MIPS_Rd);
	REC_FUNC_DEL(SLT, MIPS_Rd);
	REC_FUNC_DEL(SLTU, MIPS_Rd);

#else

	static void recMoveStoD(int info)
	{
		if (info & PROCESS_EE_S)
		{
			xMOV(xRegister32(EEREC_D), xRegister32(EEREC_S));
		}
		else
		{
			xMOV(xRegister32(EEREC_D), ptr32[&cpuRegs.GPR.r[MIPS_Rs].UL[0]]);
		}
	}

	static void recMoveStoD64(int info)
	{
		if (info & PROCESS_EE_S)
		{
			xMOV(xRegister64(EEREC_D), xRegister64(EEREC_S));
		}
		else
		{
			xMOV(xRegister64(EEREC_D), ptr64[&cpuRegs.GPR.r[MIPS_Rs].UD[0]]);
		}
	}

	static void recMoveTtoD(int info)
	{
		if (info & PROCESS_EE_T)
		{
			xMOV(xRegister32(EEREC_D), xRegister32(EEREC_T));
		}
		else
		{
			xMOV(xRegister32(EEREC_D), ptr32[&cpuRegs.GPR.r[MIPS_Rt].UL[0]]);
		}
	}

	static void recMoveTtoD64(int info)
	{
		if (info & PROCESS_EE_T)
		{
			xMOV(xRegister64(EEREC_D), xRegister64(EEREC_T));
		}
		else
		{
			xMOV(xRegister64(EEREC_D), ptr64[&cpuRegs.GPR.r[MIPS_Rt].UD[0]]);
		}
	}

	//// ADD
	static void recADD_const()
	{
		g_cpuConstRegs[MIPS_Rd].SD[0] = s64(s32(g_cpuConstRegs[MIPS_Rs].UL[0] + g_cpuConstRegs[MIPS_Rt].UL[0]));
	}

	// s is constant
	static void recADD_consts(int info)
	{
		pxAssert(!(info & PROCESS_EE_XMM));

		const s32 cval = g_cpuConstRegs[MIPS_Rs].SL[0];
		if (cval == 0)
		{
			EmitEESignedWord(EEREC_D, (info & PROCESS_EE_T) ? EEREC_T : -1, MIPS_Rt);
			return;
		}

		recMoveTtoD(info);
		xADD(xRegister32(EEREC_D), cval);
		xMOVSX(xRegister64(EEREC_D), xRegister32(EEREC_D));
		RecordEECompare(MIPS_Rd, Jcc_NotZero);
	}

	// t is constant
	static void recADD_constt(int info)
	{
		pxAssert(!(info & PROCESS_EE_XMM));

		const s32 cval = g_cpuConstRegs[MIPS_Rt].SL[0];
		if (cval == 0)
		{
			EmitEESignedWord(EEREC_D, (info & PROCESS_EE_S) ? EEREC_S : -1, MIPS_Rs);
			return;
		}

		recMoveStoD(info);
		xADD(xRegister32(EEREC_D), cval);
		xMOVSX(xRegister64(EEREC_D), xRegister32(EEREC_D));
		RecordEECompare(MIPS_Rd, Jcc_NotZero);
	}

	// SLL followed by a word add uses only bits 0..31 of the shift.
	// Reuse the exact register mapping and instruction boundary. A spill,
	// reload or debug hook between the two leaves the original code intact.
	static bool TryAddShiftedWord(int info)
	{
		const EECompareFlags& prev = g_eeCompareFlags;
		const auto& shift = prev.shift;
		if (!shift.begin || prev.end != x86Ptr || prev.instruction != g_pCurInstInfo - 1 ||
			g_recompilingDelaySlot || prev.guest != MIPS_Rd || shift.dest != EEREC_D)
			return false;

		const bool from_s = MIPS_Rs == MIPS_Rd;
		if (MIPS_Rs == MIPS_Rt || (!from_s && MIPS_Rt != MIPS_Rd) ||
			!(info & (from_s ? PROCESS_EE_S : PROCESS_EE_T)) || (from_s ? EEREC_S : EEREC_T) != shift.dest)
			return false;

		if (shift.amount <= 3 && (info & (from_s ? PROCESS_EE_T : PROCESS_EE_S)))
		{
			const int base = from_s ? EEREC_T : EEREC_S;
			if (base == shift.dest)
				return false;

			xSetPtr(shift.begin);
			xLEA(xRegister32(EEREC_D), ptr[xAddressReg(shift.index) * (1 << shift.amount) + xAddressReg(base)], true);
			xMOVSX(xRegister64(EEREC_D), xRegister32(EEREC_D));
			// LEA leaves the flags unchanged. A following branch must compare.
			g_eeCompareFlags = {};
			return true;
		}

		// Keep the shift and let the normal ADD emitter sign-extend the sum.
		xSetPtr(shift.extend);
		return false;
	}

	// nothing is constant
	static void recADD_(int info)
	{
		pxAssert(!(info & PROCESS_EE_XMM));
		if (TryAddShiftedWord(info))
			return;

		if ((info & PROCESS_EE_S) && (info & PROCESS_EE_T))
		{
			if (EEREC_D == EEREC_S)
			{
				xADD(xRegister32(EEREC_D), xRegister32(EEREC_T));
			}
			else if (EEREC_D == EEREC_T)
			{
				xADD(xRegister32(EEREC_D), xRegister32(EEREC_S));
			}
			else
			{
				// LEA leaves flags unchanged. A following branch must compare the result.
				xLEA(xRegister32(EEREC_D), ptr[xAddressReg(EEREC_S) + xAddressReg(EEREC_T)], true);
				xMOVSX(xRegister64(EEREC_D), xRegister32(EEREC_D));
				return;
			}
		}
		else if (info & PROCESS_EE_S)
		{
			xMOV(xRegister32(EEREC_D), xRegister32(EEREC_S));
			xADD(xRegister32(EEREC_D), ptr32[&cpuRegs.GPR.r[MIPS_Rt].UD[0]]);
		}
		else if (info & PROCESS_EE_T)
		{
			xMOV(xRegister32(EEREC_D), xRegister32(EEREC_T));
			xADD(xRegister32(EEREC_D), ptr32[&cpuRegs.GPR.r[MIPS_Rs].UD[0]]);
		}
		else
		{
			xMOV(xRegister32(EEREC_D), ptr32[&cpuRegs.GPR.r[MIPS_Rs].UD[0]]);
			xADD(xRegister32(EEREC_D), ptr32[&cpuRegs.GPR.r[MIPS_Rt].UD[0]]);
		}

		xMOVSX(xRegister64(EEREC_D), xRegister32(EEREC_D));
		RecordEECompare(MIPS_Rd, Jcc_NotZero);
	}

	EERECOMPILE_CODERC0(ADD, XMMINFO_WRITED | XMMINFO_READS | XMMINFO_READT);

	//// ADDU
	void recADDU(void)
	{
		recADD();
	}

	//// DADD
	void recDADD_const(void)
	{
		g_cpuConstRegs[MIPS_Rd].UD[0] = g_cpuConstRegs[MIPS_Rs].UD[0] + g_cpuConstRegs[MIPS_Rt].UD[0];
	}

	// s is constant
	static void recDADD_consts(int info)
	{
		pxAssert(!(info & PROCESS_EE_XMM));

		const s64 cval = g_cpuConstRegs[MIPS_Rs].SD[0];
		recMoveTtoD64(info);
		if (cval != 0)
		{
			xImm64Op(xADD, xRegister64(EEREC_D), rax, cval);
			RecordEECompare(MIPS_Rd, Jcc_NotZero);
		}
	}

	// t is constant
	static void recDADD_constt(int info)
	{
		pxAssert(!(info & PROCESS_EE_XMM));

		const s64 cval = g_cpuConstRegs[MIPS_Rt].SD[0];
		recMoveStoD64(info);
		if (cval != 0)
		{
			xImm64Op(xADD, xRegister64(EEREC_D), rax, cval);
			RecordEECompare(MIPS_Rd, Jcc_NotZero);
		}
	}

	// nothing is constant
	static void recDADD_(int info)
	{
		pxAssert(!(info & PROCESS_EE_XMM));

		if ((info & PROCESS_EE_S) && (info & PROCESS_EE_T))
		{
			if (EEREC_D == EEREC_S)
			{
				xADD(xRegister64(EEREC_D), xRegister64(EEREC_T));
			}
			else if (EEREC_D == EEREC_T)
			{
				xADD(xRegister64(EEREC_D), xRegister64(EEREC_S));
			}
			else
			{
				// LEA leaves flags unchanged. A following branch must compare the result.
				xLEA(xRegister64(EEREC_D), ptr[xAddressReg(EEREC_S) + xAddressReg(EEREC_T)], true);
				return;
			}
		}
		else if (info & PROCESS_EE_S)
		{
			xMOV(xRegister64(EEREC_D), xRegister64(EEREC_S));
			xADD(xRegister64(EEREC_D), ptr64[&cpuRegs.GPR.r[MIPS_Rt].UD[0]]);
		}
		else if (info & PROCESS_EE_T)
		{
			xMOV(xRegister64(EEREC_D), xRegister64(EEREC_T));
			xADD(xRegister64(EEREC_D), ptr64[&cpuRegs.GPR.r[MIPS_Rs].UD[0]]);
		}
		else
		{
			xMOV(xRegister64(EEREC_D), ptr64[&cpuRegs.GPR.r[MIPS_Rs].UD[0]]);
			xADD(xRegister64(EEREC_D), ptr64[&cpuRegs.GPR.r[MIPS_Rt].UD[0]]);
		}
		RecordEECompare(MIPS_Rd, Jcc_NotZero);
	}

	EERECOMPILE_CODERC0(DADD, XMMINFO_WRITED | XMMINFO_READS | XMMINFO_READT | XMMINFO_64BITOP);

	//// DADDU
	void recDADDU(void)
	{
		recDADD();
	}

	//// SUB

	static void recSUB_const()
	{
		g_cpuConstRegs[MIPS_Rd].SD[0] = s64(s32(g_cpuConstRegs[MIPS_Rs].UL[0] - g_cpuConstRegs[MIPS_Rt].UL[0]));
	}

	static void recSUB_consts(int info)
	{
		pxAssert(!(info & PROCESS_EE_XMM));

		const s32 sval = g_cpuConstRegs[MIPS_Rs].SL[0];
		if (sval == 0)
		{
			recMoveTtoD(info);
			xNEG(xRegister32(EEREC_D));
			xMOVSX(xRegister64(EEREC_D), xRegister32(EEREC_D));
			RecordEECompare(MIPS_Rd, Jcc_NotZero);
			return;
		}
		xMOV(eax, sval);

		if (info & PROCESS_EE_T)
		{
			xSUB(eax, xRegister32(EEREC_T));
		}
		else
		{
			xSUB(eax, ptr32[&cpuRegs.GPR.r[MIPS_Rt].SL[0]]);
		}

		xMOVSX(xRegister64(EEREC_D), eax);
		RecordEECompare(MIPS_Rd, Jcc_NotZero);
	}

	static void recSUB_constt(int info)
	{
		pxAssert(!(info & PROCESS_EE_XMM));

		const s32 tval = g_cpuConstRegs[MIPS_Rt].SL[0];
		if (tval == 0)
		{
			EmitEESignedWord(EEREC_D, (info & PROCESS_EE_S) ? EEREC_S : -1, MIPS_Rs);
			return;
		}

		recMoveStoD(info);
		xSUB(xRegister32(EEREC_D), tval);
		xMOVSX(xRegister64(EEREC_D), xRegister32(EEREC_D));
		RecordEECompare(MIPS_Rd, Jcc_NotZero);
	}

	static void recSUB_(int info)
	{
		pxAssert(!(info & PROCESS_EE_XMM));

		if (MIPS_Rs == MIPS_Rt)
		{
			xXOR(xRegister32(EEREC_D), xRegister32(EEREC_D));
			return;
		}

		// a bit messier here because it's not commutative..
		if ((info & PROCESS_EE_S) && (info & PROCESS_EE_T))
		{
			if (EEREC_D == EEREC_S)
			{
				xSUB(xRegister32(EEREC_D), xRegister32(EEREC_T));
				xMOVSX(xRegister64(EEREC_D), xRegister32(EEREC_D));
			}
			else if (EEREC_D == EEREC_T)
			{
				// D might equal T
				xMOV(eax, xRegister32(EEREC_S));
				xSUB(eax, xRegister32(EEREC_T));
				xMOVSX(xRegister64(EEREC_D), eax);
			}
			else
			{
				xMOV(xRegister32(EEREC_D), xRegister32(EEREC_S));
				xSUB(xRegister32(EEREC_D), xRegister32(EEREC_T));
				xMOVSX(xRegister64(EEREC_D), xRegister32(EEREC_D));
			}
		}
		else if (info & PROCESS_EE_S)
		{
			xMOV(xRegister32(EEREC_D), xRegister32(EEREC_S));
			xSUB(xRegister32(EEREC_D), ptr32[&cpuRegs.GPR.r[MIPS_Rt].UL[0]]);
			xMOVSX(xRegister64(EEREC_D), xRegister32(EEREC_D));
		}
		else if (info & PROCESS_EE_T)
		{
			// D might equal T
			xMOV(eax, ptr32[&cpuRegs.GPR.r[MIPS_Rs].UL[0]]);
			xSUB(eax, xRegister32(EEREC_T));
			xMOVSX(xRegister64(EEREC_D), eax);
		}
		else
		{
			xMOV(xRegister32(EEREC_D), ptr32[&cpuRegs.GPR.r[MIPS_Rs].UL[0]]);
			xSUB(xRegister32(EEREC_D), ptr32[&cpuRegs.GPR.r[MIPS_Rt].UL[0]]);
			xMOVSX(xRegister64(EEREC_D), xRegister32(EEREC_D));
		}
		RecordEECompare(MIPS_Rd, Jcc_NotZero);
	}

	EERECOMPILE_CODERC0(SUB, XMMINFO_READS | XMMINFO_READT | XMMINFO_WRITED);

	//// SUBU
	void recSUBU(void)
	{
		recSUB();
	}

	//// DSUB
	static void recDSUB_const()
	{
		g_cpuConstRegs[MIPS_Rd].UD[0] = g_cpuConstRegs[MIPS_Rs].UD[0] - g_cpuConstRegs[MIPS_Rt].UD[0];
	}

	static void recDSUB_consts(int info)
	{
		pxAssert(!(info & PROCESS_EE_XMM));

		// gross, because if d == t, we can't destroy t
		const s64 sval = g_cpuConstRegs[MIPS_Rs].SD[0];
		if (sval == 0)
		{
			recMoveTtoD64(info);
			xNEG(xRegister64(EEREC_D));
			RecordEECompare(MIPS_Rd, Jcc_NotZero);
			return;
		}
		const xRegister64 regd((info & PROCESS_EE_T && EEREC_D == EEREC_T) ? rax.GetId() : EEREC_D);
		xMOV64(regd, sval);

		if (info & PROCESS_EE_T)
		{
			xSUB(regd, xRegister64(EEREC_T));
		}
		else
		{
			xSUB(regd, ptr64[&cpuRegs.GPR.r[MIPS_Rt].SD[0]]);
		}

		// emitter will eliminate redundant moves.
		xMOV(xRegister64(EEREC_D), regd);
		RecordEECompare(MIPS_Rd, Jcc_NotZero);
	}

	static void recDSUB_constt(int info)
	{
		pxAssert(!(info & PROCESS_EE_XMM));

		const s64 tval = g_cpuConstRegs[MIPS_Rt].SD[0];
		recMoveStoD64(info);
		if (tval != 0)
		{
			xImm64Op(xSUB, xRegister64(EEREC_D), rax, tval);
			RecordEECompare(MIPS_Rd, Jcc_NotZero);
		}
	}

	static void recDSUB_(int info)
	{
		pxAssert(!(info & PROCESS_EE_XMM));

		if (MIPS_Rs == MIPS_Rt)
		{
			xXOR(xRegister32(EEREC_D), xRegister32(EEREC_D));
			return;
		}

		// a bit messier here because it's not commutative..
		if ((info & PROCESS_EE_S) && (info & PROCESS_EE_T))
		{
			// D might equal T
			const xRegister64 regd(EEREC_D == EEREC_T ? rax.GetId() : EEREC_D);
			xMOV(regd, xRegister64(EEREC_S));
			xSUB(regd, xRegister64(EEREC_T));
			xMOV(xRegister64(EEREC_D), regd);
		}
		else if (info & PROCESS_EE_S)
		{
			xMOV(xRegister64(EEREC_D), xRegister64(EEREC_S));
			xSUB(xRegister64(EEREC_D), ptr64[&cpuRegs.GPR.r[MIPS_Rt].UD[0]]);
		}
		else if (info & PROCESS_EE_T)
		{
			// D might equal T
			const xRegister64 regd(EEREC_D == EEREC_T ? rax.GetId() : EEREC_D);
			xMOV(regd, ptr64[&cpuRegs.GPR.r[MIPS_Rs].UD[0]]);
			xSUB(regd, xRegister64(EEREC_T));
			xMOV(xRegister64(EEREC_D), regd);
		}
		else
		{
			xMOV(xRegister64(EEREC_D), ptr64[&cpuRegs.GPR.r[MIPS_Rs].UD[0]]);
			xSUB(xRegister64(EEREC_D), ptr64[&cpuRegs.GPR.r[MIPS_Rt].UD[0]]);
		}
		RecordEECompare(MIPS_Rd, Jcc_NotZero);
	}

	EERECOMPILE_CODERC0(DSUB, XMMINFO_READS | XMMINFO_READT | XMMINFO_WRITED | XMMINFO_64BITOP);

	//// DSUBU
	void recDSUBU(void)
	{
		recDSUB();
	}

	namespace
	{
		enum class LogicalOp
		{
			AND,
			OR,
			XOR,
			NOR
		};
	} // namespace

	static void EmitWordMask(int info, u32 vreg, int regv, u32 mask)
	{
		// A 32-bit write clears the upper half. MOVZX also preserves that
		// effect when the allocator reuses the source register for Rd.
		const xRegister32 dest(EEREC_D);

		if (mask == 0xffu)
		{
			if (regv >= 0)
			{
				xMOVZX(dest, xRegister8(xRegister32(regv)));
			}
			else
			{
				xMOVZX(dest, ptr8[&cpuRegs.GPR.r[vreg].UC[0]]);
			}
		}
		else if (mask == 0xffffu)
		{
			if (regv >= 0)
			{
				xMOVZX(dest, xRegister16(regv));
			}
			else
			{
				xMOVZX(dest, ptr16[&cpuRegs.GPR.r[vreg].US[0]]);
			}
		}
		else if (mask == 0xffffffffu)
		{
			if (regv >= 0)
			{
				xMOVZX(xRegister64(EEREC_D), xRegister32(regv));
			}
			else
			{
				xMOV(dest, ptr32[&cpuRegs.GPR.r[vreg].UL[0]]);
			}
		}
		else
		{
			if (regv >= 0)
			{
				xMOV(dest, xRegister32(regv));
			}
			else
			{
				xMOV(dest, ptr32[&cpuRegs.GPR.r[vreg].UL[0]]);
			}
			xAND(dest, static_cast<s32>(mask));
		}
	}

	static void recLogicalOp_constv(LogicalOp op, int info, int creg, u32 vreg, int regv)
	{
		pxAssert(!(info & PROCESS_EE_XMM));

		const xImpl_G1Logic& xOP = op == LogicalOp::AND ? xAND : (op == LogicalOp::XOR ? xXOR : xOR);
		const GPR_reg64 cval = g_cpuConstRegs[creg];
		const s64 identityInput = op == LogicalOp::AND ? -1 : 0;
		const bool zero = op == LogicalOp::AND && cval.UD[0] == 0;
		const bool all_bits = (op == LogicalOp::OR || op == LogicalOp::NOR) && cval.SD[0] == -1;
		if (zero || all_bits)
		{
			xMOV64(xRegister64(EEREC_D), op == LogicalOp::OR ? -1 : 0);
		}
		else if (op == LogicalOp::AND && cval.UD[0] <= 0xffffffffu)
		{
			EmitWordMask(info, vreg, regv, cval.UL[0]);
		}
		else
		{
			if (regv >= 0)
			{
				xMOV(xRegister64(EEREC_D), xRegister64(regv));
			}
			else
			{
				xMOV(xRegister64(EEREC_D), ptr64[&cpuRegs.GPR.r[vreg].UD[0]]);
			}
			if (cval.SD[0] != identityInput)
			{
				xImm64Op(xOP, xRegister64(EEREC_D), rax, cval.UD[0]);
				if (op != LogicalOp::NOR)
				{
					RecordEECompare(MIPS_Rd, Jcc_NotZero);
				}
			}
			if (op == LogicalOp::NOR)
			{
				xNOT(xRegister64(EEREC_D));
			}
		}
	}

	static void recLogicalOp(LogicalOp op, int info)
	{
		pxAssert(!(info & PROCESS_EE_XMM));

		const xImpl_G1Logic& xOP = op == LogicalOp::AND ? xAND : (op == LogicalOp::XOR ? xXOR : xOR);

		// swap because it's commutative and Rd might be Rt
		u32 rs = MIPS_Rs, rt = MIPS_Rt;
		int regs = (info & PROCESS_EE_S) ? EEREC_S : -1, regt = (info & PROCESS_EE_T) ? EEREC_T : -1;
		if (MIPS_Rd == MIPS_Rt)
		{
			std::swap(rs, rt);
			std::swap(regs, regt);
		}

		if (op == LogicalOp::XOR && rs == rt)
		{
			xXOR(xRegister32(EEREC_D), xRegister32(EEREC_D));
		}
		else
		{
			if (regs >= 0)
			{
				xMOV(xRegister64(EEREC_D), xRegister64(regs));
			}
			else
			{
				xMOV(xRegister64(EEREC_D), ptr64[&cpuRegs.GPR.r[rs].UD[0]]);
			}

			// XOR of identical inputs was handled above. AND/OR are identities,
			// and NOR only needs the inversion below.
			if (rs != rt)
			{
				if (regt >= 0)
				{
					xOP(xRegister64(EEREC_D), xRegister64(regt));
				}
				else
				{
					xOP(xRegister64(EEREC_D), ptr64[&cpuRegs.GPR.r[rt].UD[0]]);
				}
			}

			if (op == LogicalOp::NOR)
			{
				xNOT(xRegister64(EEREC_D));
			}
		}
		if (op != LogicalOp::NOR && rs != rt)
		{
			RecordEECompare(MIPS_Rd, Jcc_NotZero);
		}
	}

	//// AND
	static void recAND_const()
	{
		g_cpuConstRegs[MIPS_Rd].UD[0] = g_cpuConstRegs[MIPS_Rs].UD[0] & g_cpuConstRegs[MIPS_Rt].UD[0];
	}

	static void recAND_consts(int info)
	{
		recLogicalOp_constv(LogicalOp::AND, info, MIPS_Rs, MIPS_Rt, (info & PROCESS_EE_T) ? EEREC_T : -1);
	}

	static void recAND_constt(int info)
	{
		recLogicalOp_constv(LogicalOp::AND, info, MIPS_Rt, MIPS_Rs, (info & PROCESS_EE_S) ? EEREC_S : -1);
	}

	static void recAND_(int info)
	{
		recLogicalOp(LogicalOp::AND, info);
	}

	EERECOMPILE_CODERC0(AND, XMMINFO_READS | XMMINFO_READT | XMMINFO_WRITED | XMMINFO_64BITOP);

	//// OR
	static void recOR_const()
	{
		g_cpuConstRegs[MIPS_Rd].UD[0] = g_cpuConstRegs[MIPS_Rs].UD[0] | g_cpuConstRegs[MIPS_Rt].UD[0];
	}

	static void recOR_consts(int info)
	{
		recLogicalOp_constv(LogicalOp::OR, info, MIPS_Rs, MIPS_Rt, (info & PROCESS_EE_T) ? EEREC_T : -1);
	}

	static void recOR_constt(int info)
	{
		recLogicalOp_constv(LogicalOp::OR, info, MIPS_Rt, MIPS_Rs, (info & PROCESS_EE_S) ? EEREC_S : -1);
	}

	static void recOR_(int info)
	{
		recLogicalOp(LogicalOp::OR, info);
	}

	EERECOMPILE_CODERC0(OR, XMMINFO_READS | XMMINFO_READT | XMMINFO_WRITED | XMMINFO_64BITOP);

	//// XOR
	static void recXOR_const()
	{
		g_cpuConstRegs[MIPS_Rd].UD[0] = g_cpuConstRegs[MIPS_Rs].UD[0] ^ g_cpuConstRegs[MIPS_Rt].UD[0];
	}

	static void recXOR_consts(int info)
	{
		recLogicalOp_constv(LogicalOp::XOR, info, MIPS_Rs, MIPS_Rt, (info & PROCESS_EE_T) ? EEREC_T : -1);
	}

	static void recXOR_constt(int info)
	{
		recLogicalOp_constv(LogicalOp::XOR, info, MIPS_Rt, MIPS_Rs, (info & PROCESS_EE_S) ? EEREC_S : -1);
	}

	static void recXOR_(int info)
	{
		recLogicalOp(LogicalOp::XOR, info);
	}

	EERECOMPILE_CODERC0(XOR, XMMINFO_READS | XMMINFO_READT | XMMINFO_WRITED | XMMINFO_64BITOP);

	//// NOR
	static void recNOR_const()
	{
		g_cpuConstRegs[MIPS_Rd].UD[0] = ~(g_cpuConstRegs[MIPS_Rs].UD[0] | g_cpuConstRegs[MIPS_Rt].UD[0]);
	}

	static void recNOR_consts(int info)
	{
		recLogicalOp_constv(LogicalOp::NOR, info, MIPS_Rs, MIPS_Rt, (info & PROCESS_EE_T) ? EEREC_T : -1);
	}

	static void recNOR_constt(int info)
	{
		recLogicalOp_constv(LogicalOp::NOR, info, MIPS_Rt, MIPS_Rs, (info & PROCESS_EE_S) ? EEREC_S : -1);
	}

	static void recNOR_(int info)
	{
		recLogicalOp(LogicalOp::NOR, info);
	}

	EERECOMPILE_CODERC0(NOR, XMMINFO_READS | XMMINFO_READT | XMMINFO_WRITED | XMMINFO_64BITOP);

	//// SLT - test with silent hill, lemans
	static void recSLT_const()
	{
		g_cpuConstRegs[MIPS_Rd].UD[0] = g_cpuConstRegs[MIPS_Rs].SD[0] < g_cpuConstRegs[MIPS_Rt].SD[0];
	}

	static void recSLTs_const(int info, int sign, int st)
	{
		pxAssert(!(info & PROCESS_EE_XMM));
		const s64 cval = g_cpuConstRegs[st ? MIPS_Rt : MIPS_Rs].SD[0];
		const int regs = st ? ((info & PROCESS_EE_S) ? EEREC_S : -1) : ((info & PROCESS_EE_T) ? EEREC_T : -1);
		const xRegister32 dst(EEREC_D);
		const bool compare_with_zero = st && cval == 0;
		if (compare_with_zero)
		{
			if (!sign)
			{
				xXOR(dst, dst);
				return;
			}
			const xRegister64 result(EEREC_D);
			if (regs >= 0)
			{
				xMOV(result, xRegister64(regs));
			}
			else
			{
				xMOV(result, ptr64[&cpuRegs.GPR.r[MIPS_Rs].UD[0]]);
			}
			xSHR(result, 63);
			RecordEECompare(MIPS_Rd, Jcc_NotZero);
			return;
		}

		if (regs != EEREC_D)
		{
			xXOR(dst, dst);
		}
		if (regs >= 0)
		{
			xImm64Op(xCMP, xRegister64(regs), rcx, cval);
		}
		else
		{
			xImm64Op(xCMP, ptr64[&cpuRegs.GPR.r[st ? MIPS_Rs : MIPS_Rt].UD[0]], rcx, cval);
		}
		const xImpl_Set& set = st ? (sign ? xSETL : xSETB) : (sign ? xSETG : xSETA);
		set(xRegister8(dst));
		if (regs == EEREC_D)
		{
			xMOVZX(dst, xRegister8(dst));
		}
		RecordEECompare(MIPS_Rd, st ? (sign ? Jcc_Less : Jcc_Below) : (sign ? Jcc_Greater : Jcc_Above));
	}

	static void recSLTs_(int info, int sign)
	{
		pxAssert(!(info & PROCESS_EE_XMM));
		const xRegister32 dst(EEREC_D);
		if (MIPS_Rs == MIPS_Rt)
		{
			xXOR(dst, dst);
			return;
		}

		const bool has_s = (info & PROCESS_EE_S) != 0;
		const bool has_t = (info & PROCESS_EE_T) != 0;
		// When neither operand is cached, the destination can hold the first input.
		const bool overlaps = (!has_s && !has_t) || (has_s && EEREC_S == EEREC_D) || (has_t && EEREC_T == EEREC_D);
		if (!overlaps)
		{
			xXOR(dst, dst);
		}
		if (has_s && has_t)
		{
			xCMP(xRegister64(EEREC_S), xRegister64(EEREC_T));
		}
		else if (has_t)
		{
			xCMP(ptr64[&cpuRegs.GPR.r[MIPS_Rs].UD[0]], xRegister64(EEREC_T));
		}
		else
		{
			const int regs = has_s ? EEREC_S : EEREC_D;
			if (!has_s)
			{
				xMOV(xRegister64(regs), ptr64[&cpuRegs.GPR.r[MIPS_Rs].UD[0]]);
			}
			xCMP(xRegister64(regs), ptr64[&cpuRegs.GPR.r[MIPS_Rt].UD[0]]);
		}

		const xImpl_Set& set = sign ? xSETL : xSETB;
		set(xRegister8(dst));
		if (overlaps)
		{
			xMOVZX(dst, xRegister8(dst));
		}
		RecordEECompare(MIPS_Rd, sign ? Jcc_Less : Jcc_Below);
	}

	static void recSLT_consts(int info)
	{
		recSLTs_const(info, 1, 0);
	}

	static void recSLT_constt(int info)
	{
		recSLTs_const(info, 1, 1);
	}

	static void recSLT_(int info)
	{
		recSLTs_(info, 1);
	}

	EERECOMPILE_CODERC0(SLT, XMMINFO_READS | XMMINFO_READT | XMMINFO_WRITED | XMMINFO_NORENAME);

	// SLTU - test with silent hill, lemans
	static void recSLTU_const()
	{
		g_cpuConstRegs[MIPS_Rd].UD[0] = g_cpuConstRegs[MIPS_Rs].UD[0] < g_cpuConstRegs[MIPS_Rt].UD[0];
	}

	static void recSLTU_consts(int info)
	{
		recSLTs_const(info, 0, 0);
	}

	static void recSLTU_constt(int info)
	{
		recSLTs_const(info, 0, 1);
	}

	static void recSLTU_(int info)
	{
		recSLTs_(info, 0);
	}

	EERECOMPILE_CODERC0(SLTU, XMMINFO_READS | XMMINFO_READT | XMMINFO_WRITED | XMMINFO_NORENAME);

#endif

} // namespace R5900::Dynarec::OpcodeImpl
