// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "Common.h"
#include "GS/MultiISA.h"
#include "R5900OpcodeTables.h"
#include "x86/iR5900.h"

using namespace x86Emitter;

namespace R5900::Dynarec::OpcodeImpl
{

/*********************************************************
* Shift arithmetic with constant shift                   *
* Format:  OP rd, rt, sa                                 *
*********************************************************/
#ifndef SHIFT_RECOMPILE

	namespace Interp = R5900::Interpreter::OpcodeImpl;

	REC_FUNC_DEL(SLL, MIPS_Rd);
	REC_FUNC_DEL(SRL, MIPS_Rd);
	REC_FUNC_DEL(SRA, MIPS_Rd);
	REC_FUNC_DEL(DSLL, MIPS_Rd);
	REC_FUNC_DEL(DSRL, MIPS_Rd);
	REC_FUNC_DEL(DSRA, MIPS_Rd);
	REC_FUNC_DEL(DSLL32, MIPS_Rd);
	REC_FUNC_DEL(DSRL32, MIPS_Rd);
	REC_FUNC_DEL(DSRA32, MIPS_Rd);

	REC_FUNC_DEL(SLLV, MIPS_Rd);
	REC_FUNC_DEL(SRLV, MIPS_Rd);
	REC_FUNC_DEL(SRAV, MIPS_Rd);
	REC_FUNC_DEL(DSLLV, MIPS_Rd);
	REC_FUNC_DEL(DSRLV, MIPS_Rd);
	REC_FUNC_DEL(DSRAV, MIPS_Rd);

#else

	static void recMoveTtoD(int info)
	{
		if (static_cast<u32>(info) & PROCESS_EE_T)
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
		if (static_cast<u32>(info) & PROCESS_EE_T)
		{
			xMOV(xRegister64(EEREC_D), xRegister64(EEREC_T));
		}
		else
		{
			xMOV(xRegister64(EEREC_D), ptr64[&cpuRegs.GPR.r[MIPS_Rt].UD[0]]);
		}
	}

	static void recMoveSToRCX(int info)
	{
		// load full 64-bits for store->load forwarding, since we always store >=64.
		if (static_cast<u32>(info) & PROCESS_EE_S)
		{
			xMOV(rcx, xRegister64(EEREC_S));
		}
		else
		{
			xMOV(rcx, ptr64[&cpuRegs.GPR.r[MIPS_Rs].UL[0]]);
		}
	}

	//// SLL
	static void recSLL_const()
	{
		g_cpuConstRegs[MIPS_Rd].SD[0] = (s32)(g_cpuConstRegs[MIPS_Rt].UL[0] << MIPS_Sa);
	}

	static void recSignExtendTtoD(int info)
	{
		EmitEESignedWord(EEREC_D, (static_cast<u32>(info) & PROCESS_EE_T) ? EEREC_T : -1, MIPS_Rt);
	}

	static void recSLLs_(int info, int sa)
	{
		pxAssert(!(info & PROCESS_EE_XMM));

		if (sa == 0)
		{
			recSignExtendTtoD(info);
			return;
		}

		u8* const move = x86Ptr;
		recMoveTtoD(info);
		u8* const shift = x86Ptr;
		xSHL(xRegister32(EEREC_D), sa);
		u8* const extend = x86Ptr;
		xMOVSX(xRegister64(EEREC_D), xRegister32(EEREC_D));
		// MOVSX preserves ZF. Only a nonzero shift updates it.
		RecordEECompare(MIPS_Rd, Jcc_NotZero);
		if (!g_recompilingDelaySlot)
		{
			// A memory source must still be loaded before the scaled add.
			const bool resident = (info & PROCESS_EE_T) != 0;
			g_eeCompareFlags.shift = {resident ? move : shift, extend, EEREC_D, resident ? EEREC_T : EEREC_D, sa};
		}
	}

	static void recSLL_(int info)
	{
		recSLLs_(info, MIPS_Sa);
	}

	EERECOMPILE_CODEX(eeRecompileCodeRC2, SLL, XMMINFO_WRITED | XMMINFO_READT);

	//// SRL
	static void recSRL_const()
	{
		g_cpuConstRegs[MIPS_Rd].SD[0] = (s32)(g_cpuConstRegs[MIPS_Rt].UL[0] >> MIPS_Sa);
	}

	static void recSRLs_(int info, int sa)
	{
		pxAssert(!(info & PROCESS_EE_XMM));

		if (sa == 0)
		{
			recSignExtendTtoD(info);
			return;
		}

		recMoveTtoD(info);
		xSHR(xRegister32(EEREC_D), sa);
		RecordEECompare(MIPS_Rd, Jcc_NotZero);
		// A nonzero logical right shift clears bit 31 and the upper word.
	}

	static void recSRL_(int info)
	{
		recSRLs_(info, MIPS_Sa);
	}

	EERECOMPILE_CODEX(eeRecompileCodeRC2, SRL, XMMINFO_WRITED | XMMINFO_READT);

	//// SRA
	static void recSRA_const()
	{
		g_cpuConstRegs[MIPS_Rd].SD[0] = (s32)(g_cpuConstRegs[MIPS_Rt].SL[0] >> MIPS_Sa);
	}

	static void recSRAs_(int info, int sa)
	{
		pxAssert(!(info & PROCESS_EE_XMM));

		// Extending before the arithmetic shift also folds a memory source.
		recSignExtendTtoD(info);
		if (sa != 0)
		{
			xSAR(xRegister64(EEREC_D), sa);
			RecordEECompare(MIPS_Rd, Jcc_NotZero);
		}
	}

	static void recSRA_(int info)
	{
		recSRAs_(info, MIPS_Sa);
	}

	EERECOMPILE_CODEX(eeRecompileCodeRC2, SRA, XMMINFO_WRITED | XMMINFO_READT);

	////////////////////////////////////////////////////
	static void recDSLL_const()
	{
		g_cpuConstRegs[MIPS_Rd].UD[0] = (u64)(g_cpuConstRegs[MIPS_Rt].UD[0] << MIPS_Sa);
	}

	static void recDSLLs_(int info, int sa)
	{
		pxAssert(!(info & PROCESS_EE_XMM));

		recMoveTtoD64(info);
		if (sa != 0)
		{
			xSHL(xRegister64(EEREC_D), sa);
			RecordEECompare(MIPS_Rd, Jcc_NotZero);
		}
	}

	static void recDSLL_(int info)
	{
		recDSLLs_(info, MIPS_Sa);
	}

	EERECOMPILE_CODEX(eeRecompileCodeRC2, DSLL, XMMINFO_WRITED | XMMINFO_READT | XMMINFO_64BITOP);

	////////////////////////////////////////////////////
	static void recDSRL_const()
	{
		g_cpuConstRegs[MIPS_Rd].UD[0] = (u64)(g_cpuConstRegs[MIPS_Rt].UD[0] >> MIPS_Sa);
	}

	static void recDSRLs_(int info, int sa)
	{
		pxAssert(!(info & PROCESS_EE_XMM));

		recMoveTtoD64(info);
		if (sa != 0)
		{
			xSHR(xRegister64(EEREC_D), sa);
			RecordEECompare(MIPS_Rd, Jcc_NotZero);
		}
	}

	static void recDSRL_(int info)
	{
		recDSRLs_(info, MIPS_Sa);
	}

	EERECOMPILE_CODEX(eeRecompileCodeRC2, DSRL, XMMINFO_WRITED | XMMINFO_READT | XMMINFO_64BITOP);

	//// DSRA
	static void recDSRA_const()
	{
		g_cpuConstRegs[MIPS_Rd].SD[0] = (g_cpuConstRegs[MIPS_Rt].SD[0] >> MIPS_Sa);
	}

	static void recDSRAs_(int info, int sa)
	{
		pxAssert(!(info & PROCESS_EE_XMM));

		recMoveTtoD64(info);
		if (sa != 0)
		{
			xSAR(xRegister64(EEREC_D), sa);
			RecordEECompare(MIPS_Rd, Jcc_NotZero);
		}
	}

	static void recDSRA_(int info)
	{
		recDSRAs_(info, MIPS_Sa);
	}

	EERECOMPILE_CODEX(eeRecompileCodeRC2, DSRA, XMMINFO_WRITED | XMMINFO_READT | XMMINFO_64BITOP);

	///// DSLL32
	static void recDSLL32_const()
	{
		g_cpuConstRegs[MIPS_Rd].UD[0] = (u64)(g_cpuConstRegs[MIPS_Rt].UD[0] << (MIPS_Sa + 32));
	}

	static void recDSLL32_(int info)
	{
		recDSLLs_(info, MIPS_Sa + 32);
	}

	EERECOMPILE_CODEX(eeRecompileCodeRC2, DSLL32, XMMINFO_WRITED | XMMINFO_READT | XMMINFO_64BITOP);

	//// DSRL32
	static void recDSRL32_const()
	{
		g_cpuConstRegs[MIPS_Rd].UD[0] = (u64)(g_cpuConstRegs[MIPS_Rt].UD[0] >> (MIPS_Sa + 32));
	}

	static void recDSRL32_(int info)
	{
		recDSRLs_(info, MIPS_Sa + 32);
	}

	EERECOMPILE_CODEX(eeRecompileCodeRC2, DSRL32, XMMINFO_WRITED | XMMINFO_READT);

	//// DSRA32
	static void recDSRA32_const()
	{
		g_cpuConstRegs[MIPS_Rd].SD[0] = (g_cpuConstRegs[MIPS_Rt].SD[0] >> (MIPS_Sa + 32));
	}

	static void recDSRA32_(int info)
	{
		recDSRAs_(info, MIPS_Sa + 32);
	}

	EERECOMPILE_CODEX(eeRecompileCodeRC2, DSRA32, XMMINFO_WRITED | XMMINFO_READT | XMMINFO_64BITOP);

	/*********************************************************
* Shift arithmetic with variant register shift           *
* Format:  OP rd, rt, rs                                 *
*********************************************************/

	static void recShiftV_constt(int info, const xImpl_Group2& shift)
	{
		pxAssert(MIPS_Rs != 0);
		recMoveSToRCX(info);
		const u32 value = g_cpuConstRegs[MIPS_Rt].UL[0];
		xMOV(xRegister32(EEREC_D), value);
		shift(xRegister32(EEREC_D), cl);
		if (&shift == &xSHL || (value & 0x80000000u))
		{
			xMOVSX(xRegister64(EEREC_D), xRegister32(EEREC_D));
		}
	}

	// BMI2 encodes the count in VEX.vvvv and the value in r/m. The emitter
	// takes encoding order, so pass the count before the value. Both operands
	// are read before Rd is written, including when Rd aliases Rs or Rt.
	template <typename Reg>
	static void EmitVariableShift(int info, const xImpl_Group2& shift)
	{
		static constexpr xImplBMI_RVM shlx{0x66, 0x38, 0xF7};
		static constexpr xImplBMI_RVM shrx{0xF2, 0x38, 0xF7};
		static constexpr xImplBMI_RVM sarx{0xF3, 0x38, 0xF7};
		const xImplBMI_RVM& emit = &shift == &xSHL ? shlx : (&shift == &xSHR ? shrx : sarx);
		const bool count_in_reg = (static_cast<u32>(info) & PROCESS_EE_S) != 0;
		if (!count_in_reg)
		{
			recMoveSToRCX(info);
		}

		const Reg count(count_in_reg ? EEREC_S : ecx.GetId());
		const Reg dest(EEREC_D);
		if (static_cast<u32>(info) & PROCESS_EE_T)
		{
			emit(dest, count, Reg(EEREC_T));
		}
		else if constexpr (std::is_same_v<Reg, xRegister64>)
		{
			emit(dest, count, ptr64[&cpuRegs.GPR.r[MIPS_Rt].UD[0]]);
		}
		else
		{
			emit(dest, count, ptr32[&cpuRegs.GPR.r[MIPS_Rt].UL[0]]);
		}
	}

	static void recShiftV(int info, const xImpl_Group2& shift)
	{
		pxAssert(MIPS_Rs != 0);

		if (g_cpu.hasBMI2)
		{
			EmitVariableShift<xRegister32>(info, shift);
		}
		else
		{
			recMoveSToRCX(info);
			recMoveTtoD(info);
			shift(xRegister32(EEREC_D), cl);
		}
		xMOVSX(xRegister64(EEREC_D), xRegister32(EEREC_D));
	}

	static void recDShiftV_constt(int info, const xImpl_Group2& shift)
	{
		pxAssert(MIPS_Rs != 0);
		recMoveSToRCX(info);
		xMOV64(xRegister64(EEREC_D), g_cpuConstRegs[MIPS_Rt].SD[0]);
		shift(xRegister64(EEREC_D), cl);
	}

	static void recDShiftV(int info, const xImpl_Group2& shift)
	{
		pxAssert(MIPS_Rs != 0);
		if (g_cpu.hasBMI2)
		{
			EmitVariableShift<xRegister64>(info, shift);
			return;
		}
		recMoveSToRCX(info);
		recMoveTtoD64(info);
		shift(xRegister64(EEREC_D), cl);
	}

	//// SLLV
	static void recSLLV_const()
	{
		g_cpuConstRegs[MIPS_Rd].SD[0] = (s32)(g_cpuConstRegs[MIPS_Rt].UL[0] << (g_cpuConstRegs[MIPS_Rs].UL[0] & 0x1fu));
	}

	static void recSLLV_consts(int info)
	{
		recSLLs_(info, static_cast<int>(g_cpuConstRegs[MIPS_Rs].UL[0] & 0x1fu));
	}

	static void recSLLV_constt(int info)
	{
		recShiftV_constt(info, xSHL);
	}

	static void recSLLV_(int info)
	{
		recShiftV(info, xSHL);
	}

	EERECOMPILE_CODERC0(SLLV, XMMINFO_READS | XMMINFO_READT | XMMINFO_WRITED);

	//// SRLV
	static void recSRLV_const()
	{
		g_cpuConstRegs[MIPS_Rd].SD[0] = (s32)(g_cpuConstRegs[MIPS_Rt].UL[0] >> (g_cpuConstRegs[MIPS_Rs].UL[0] & 0x1fu));
	}

	static void recSRLV_consts(int info)
	{
		recSRLs_(info, static_cast<int>(g_cpuConstRegs[MIPS_Rs].UL[0] & 0x1fu));
	}

	static void recSRLV_constt(int info)
	{
		recShiftV_constt(info, xSHR);
	}

	static void recSRLV_(int info)
	{
		recShiftV(info, xSHR);
	}

	EERECOMPILE_CODERC0(SRLV, XMMINFO_READS | XMMINFO_READT | XMMINFO_WRITED);

	//// SRAV
	static void recSRAV_const()
	{
		g_cpuConstRegs[MIPS_Rd].SD[0] = (s32)(g_cpuConstRegs[MIPS_Rt].SL[0] >> (g_cpuConstRegs[MIPS_Rs].UL[0] & 0x1fu));
	}

	static void recSRAV_consts(int info)
	{
		recSRAs_(info, static_cast<int>(g_cpuConstRegs[MIPS_Rs].UL[0] & 0x1fu));
	}

	static void recSRAV_constt(int info)
	{
		recShiftV_constt(info, xSAR);
	}

	static void recSRAV_(int info)
	{
		recShiftV(info, xSAR);
	}

	EERECOMPILE_CODERC0(SRAV, XMMINFO_READS | XMMINFO_READT | XMMINFO_WRITED);

	//// DSLLV
	static void recDSLLV_const()
	{
		g_cpuConstRegs[MIPS_Rd].UD[0] = (u64)(g_cpuConstRegs[MIPS_Rt].UD[0] << (g_cpuConstRegs[MIPS_Rs].UL[0] & 0x3fu));
	}

	static void recDSLLV_consts(int info)
	{
		int const sa = static_cast<int>(g_cpuConstRegs[MIPS_Rs].UL[0] & 0x3fu);
		recDSLLs_(info, sa);
	}

	static void recDSLLV_constt(int info)
	{
		recDShiftV_constt(info, xSHL);
	}

	static void recDSLLV_(int info)
	{
		recDShiftV(info, xSHL);
	}

	EERECOMPILE_CODERC0(DSLLV, XMMINFO_READS | XMMINFO_READT | XMMINFO_WRITED | XMMINFO_64BITOP);

	//// DSRLV
	static void recDSRLV_const()
	{
		g_cpuConstRegs[MIPS_Rd].UD[0] = (u64)(g_cpuConstRegs[MIPS_Rt].UD[0] >> (g_cpuConstRegs[MIPS_Rs].UL[0] & 0x3fu));
	}

	static void recDSRLV_consts(int info)
	{
		int const sa = static_cast<int>(g_cpuConstRegs[MIPS_Rs].UL[0] & 0x3fu);
		recDSRLs_(info, sa);
	}

	static void recDSRLV_constt(int info)
	{
		recDShiftV_constt(info, xSHR);
	}

	static void recDSRLV_(int info)
	{
		recDShiftV(info, xSHR);
	}

	EERECOMPILE_CODERC0(DSRLV, XMMINFO_READS | XMMINFO_READT | XMMINFO_WRITED | XMMINFO_64BITOP);

	//// DSRAV
	static void recDSRAV_const()
	{
		g_cpuConstRegs[MIPS_Rd].SD[0] = (s64)(g_cpuConstRegs[MIPS_Rt].SD[0] >> (g_cpuConstRegs[MIPS_Rs].UL[0] & 0x3fu));
	}

	static void recDSRAV_consts(int info)
	{
		int const sa = static_cast<int>(g_cpuConstRegs[MIPS_Rs].UL[0] & 0x3fu);
		recDSRAs_(info, sa);
	}

	static void recDSRAV_constt(int info)
	{
		recDShiftV_constt(info, xSAR);
	}

	static void recDSRAV_(int info)
	{
		recDShiftV(info, xSAR);
	}

	EERECOMPILE_CODERC0(DSRAV, XMMINFO_READS | XMMINFO_READT | XMMINFO_WRITED | XMMINFO_64BITOP);

#endif

} // namespace R5900::Dynarec::OpcodeImpl
