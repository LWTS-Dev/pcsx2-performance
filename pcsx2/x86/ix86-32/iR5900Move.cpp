// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "Common.h"
#include "R5900OpcodeTables.h"
#include "x86/iR5900.h"

using namespace x86Emitter;

namespace R5900::Dynarec::OpcodeImpl
{

/*********************************************************
* Shift arithmetic with constant shift                   *
* Format:  OP rd, rt, sa                                 *
*********************************************************/
#ifndef MOVE_RECOMPILE

namespace Interp = R5900::Interpreter::OpcodeImpl;

REC_FUNC_DEL(LUI, MIPS_Rt);
REC_FUNC_DEL(MFLO, MIPS_Rd);
REC_FUNC_DEL(MFHI, MIPS_Rd);
REC_FUNC(MTLO);
REC_FUNC(MTHI);

REC_FUNC_DEL(MFLO1, MIPS_Rd);
REC_FUNC_DEL(MFHI1, MIPS_Rd);
REC_FUNC(MTHI1);
REC_FUNC(MTLO1);

REC_FUNC_DEL(MOVZ, MIPS_Rd);
REC_FUNC_DEL(MOVN, MIPS_Rd);

#else

/*********************************************************
* Load higher 16 bits of the first word in GPR with imm  *
* Format:  OP rt, immediate                              *
*********************************************************/

//// LUI
void recLUI()
{
	if (!MIPS_Rt)
	{
		return;
	}

	const s64 value = static_cast<s32>(cpuRegs.code << 16u);
	if (GPR_IS_CONST1(MIPS_Rt) && g_cpuConstRegs[MIPS_Rt].SD[0] == value)
	{
		EE::Profiler.EmitOp(eeOpcode::LUI);
		return;
	}

	// need to flush the upper 64 bits for xmm
	GPR_DEL_CONST(MIPS_Rt);
	_deleteGPRtoX86reg(MIPS_Rt, DELETE_REG_FREE_NO_WRITEBACK);
	_deleteGPRtoXMMreg(MIPS_Rt, DELETE_REG_FLUSH_AND_FREE);

	if (EE_CONST_PROP)
	{
		GPR_SET_CONST(MIPS_Rt);
		g_cpuConstRegs[MIPS_Rt].SD[0] = value;
	}
	else
	{
		const int regt = _allocX86reg(X86TYPE_GPR, MIPS_Rt, MODE_WRITE);
		xMOV64(xRegister64(regt), value);
	}

	EE::Profiler.EmitOp(eeOpcode::LUI);
}

////////////////////////////////////////////////////
static void recMFHILO(bool hi, bool upper)
{
	if (!MIPS_Rd)
	{
		return;
	}

	// kill any constants on rd, lower 64 bits get written regardless of upper
	_eeOnWriteReg(MIPS_Rd, 0);

	const int reg = hi ? XMMGPR_HI : XMMGPR_LO;
	const int xmmd = EEINST_XMMUSEDTEST(MIPS_Rd) ? _allocGPRtoXMMreg(MIPS_Rd, MODE_READ | MODE_WRITE) : _checkXMMreg(XMMTYPE_GPRREG, MIPS_Rd, MODE_READ | MODE_WRITE);
	const int xmmhilo = EEINST_XMMUSEDTEST(reg) ? _allocGPRtoXMMreg(reg, MODE_READ) : _checkXMMreg(XMMTYPE_GPRREG, reg, MODE_READ);
	if (xmmd >= 0)
	{
		if (xmmhilo >= 0)
		{
			if (upper)
			{
				xMOVHL.PS(xRegisterSSE(xmmd), xRegisterSSE(xmmhilo));
			}
			else
			{
				xMOVSD(xRegisterSSE(xmmd), xRegisterSSE(xmmhilo));
			}
		}
		else
		{
			const int gprhilo = upper ? -1 : _allocIfUsedGPRtoX86(reg, MODE_READ);
			if (gprhilo >= 0)
			{
				xPINSR.Q(xRegisterSSE(xmmd), xRegister64(gprhilo), 0);
			}
			else
			{
				xPINSR.Q(xRegisterSSE(xmmd), ptr64[hi ? &cpuRegs.HI.UD[static_cast<u8>(upper)] : &cpuRegs.LO.UD[static_cast<u8>(upper)]], 0);
			}
		}
	}
	else
	{
		// try rename {hi,lo} -> rd
		const int gprreg = upper ? -1 : _checkX86reg(X86TYPE_GPR, reg, MODE_READ);
		if (gprreg >= 0 && _eeTryRenameReg(MIPS_Rd, reg, gprreg, -1, 0) >= 0)
		{
			return;
		}

		const int gprd = _allocIfUsedGPRtoX86(MIPS_Rd, MODE_WRITE);
		if (gprd >= 0 && xmmhilo >= 0)
		{
			pxAssert(gprreg < 0);
			if (upper)
			{
				xPEXTR.Q(xRegister64(gprd), xRegisterSSE(xmmhilo), 1);
			}
			else
			{
				xMOVD(xRegister64(gprd), xRegisterSSE(xmmhilo));
			}
		}
		else if (gprd < 0 && xmmhilo >= 0)
		{
			pxAssert(gprreg < 0);
			if (upper)
			{
				xPEXTR.Q(ptr64[&cpuRegs.GPR.r[MIPS_Rd].UD[0]], xRegisterSSE(xmmhilo), 1);
			}
			else
			{
				xMOVQ(ptr64[&cpuRegs.GPR.r[MIPS_Rd].UD[0]], xRegisterSSE(xmmhilo));
			}
		}
		else if (gprd >= 0)
		{
			if (gprreg >= 0)
			{
				xMOV(xRegister64(gprd), xRegister64(gprreg));
			}
			else
			{
				xMOV(xRegister64(gprd), ptr64[hi ? &cpuRegs.HI.UD[static_cast<u8>(upper)] : &cpuRegs.LO.UD[static_cast<u8>(upper)]]);
			}
		}
		else if (gprreg >= 0)
		{
			xMOV(ptr64[&cpuRegs.GPR.r[MIPS_Rd].UD[0]], xRegister64(gprreg));
		}
		else
		{
			xMOV(rax, ptr64[hi ? &cpuRegs.HI.UD[static_cast<u8>(upper)] : &cpuRegs.LO.UD[static_cast<u8>(upper)]]);
			xMOV(ptr64[&cpuRegs.GPR.r[MIPS_Rd].UD[0]], rax);
		}
	}
}

static void recMTHILO(bool hi, bool upper)
{
	const int reg = hi ? XMMGPR_HI : XMMGPR_LO;
	_eeOnWriteReg(reg, 0);

	const int xmms = EEINST_XMMUSEDTEST(MIPS_Rs) ? _allocGPRtoXMMreg(MIPS_Rs, MODE_READ) : _checkXMMreg(XMMTYPE_GPRREG, MIPS_Rs, MODE_READ);
	const int xmmhilo = EEINST_XMMUSEDTEST(reg) ? _allocGPRtoXMMreg(reg, MODE_READ | MODE_WRITE) : _checkXMMreg(XMMTYPE_GPRREG, reg, MODE_READ | MODE_WRITE);
	if (xmms >= 0)
	{
		if (xmmhilo >= 0)
		{
			if (upper)
			{
				xMOVLH.PS(xRegisterSSE(xmmhilo), xRegisterSSE(xmms));
			}
			else
			{
				xMOVSD(xRegisterSSE(xmmhilo), xRegisterSSE(xmms));
			}
		}
		else
		{
			const int gprhilo = upper ? -1 : _allocIfUsedGPRtoX86(reg, MODE_WRITE);
			if (gprhilo >= 0)
			{
				xMOVD(xRegister64(gprhilo), xRegisterSSE(xmms)); // actually movq
			}
			else
			{
				xMOVQ(ptr64[hi ? &cpuRegs.HI.UD[static_cast<u8>(upper)] : &cpuRegs.LO.UD[static_cast<u8>(upper)]], xRegisterSSE(xmms));
			}
		}
	}
	else
	{
		int gprs = _allocIfUsedGPRtoX86(MIPS_Rs, MODE_READ);

		if (xmmhilo >= 0)
		{
			if (gprs >= 0)
			{
				xPINSR.Q(xRegisterSSE(xmmhilo), xRegister64(gprs), static_cast<u8>(upper));
			}
			else if (GPR_IS_CONST1(MIPS_Rs))
			{
				// force it into a register, since we need to load the constant anyway
				gprs = _allocX86reg(X86TYPE_GPR, MIPS_Rs, MODE_READ);
				xPINSR.Q(xRegisterSSE(xmmhilo), xRegister64(gprs), static_cast<u8>(upper));
			}
			else
			{
				xPINSR.Q(xRegisterSSE(xmmhilo), ptr64[&cpuRegs.GPR.r[MIPS_Rs].UD[0]], static_cast<u8>(upper));
			}
		}
		else
		{
			// try rename rs -> {hi,lo}
			if (gprs >= 0 && !upper && _eeTryRenameReg(reg, MIPS_Rs, gprs, -1, 0) >= 0)
			{
				return;
			}

			const int gprreg = upper ? -1 : _allocIfUsedGPRtoX86(reg, MODE_WRITE);
			if (gprreg >= 0)
			{
				_eeMoveGPRtoR(xRegister64(gprreg), MIPS_Rs);
			}
			else
			{
				// force into a register, since we need to load it to write anyway
				gprs = _allocX86reg(X86TYPE_GPR, MIPS_Rs, MODE_READ);
				xMOV(ptr64[hi ? &cpuRegs.HI.UD[static_cast<u8>(upper)] : &cpuRegs.LO.UD[static_cast<u8>(upper)]], xRegister64(gprs));
			}
		}
	}
}


void recMFHI()
{
	recMFHILO(true, false);
	EE::Profiler.EmitOp(eeOpcode::MFHI);
}

void recMFLO()
{
	recMFHILO(false, false);
	EE::Profiler.EmitOp(eeOpcode::MFLO);
}

void recMTHI()
{
	recMTHILO(true, false);
	EE::Profiler.EmitOp(eeOpcode::MTHI);
}

void recMTLO()
{
	recMTHILO(false, false);
	EE::Profiler.EmitOp(eeOpcode::MTLO);
}

void recMFHI1()
{
	recMFHILO(true, true);
	EE::Profiler.EmitOp(eeOpcode::MFHI1);
}

void recMFLO1()
{
	recMFHILO(false, true);
	EE::Profiler.EmitOp(eeOpcode::MFLO1);
}

void recMTHI1()
{
	recMTHILO(true, true);
	EE::Profiler.EmitOp(eeOpcode::MTHI1);
}

void recMTLO1()
{
	recMTHILO(false, true);
	EE::Profiler.EmitOp(eeOpcode::MTLO1);
}

//// MOVZ
// if (rt == 0) then rd <- rs
static void recMOVZtemp_const()
{
	g_cpuConstRegs[MIPS_Rd].UD[0] = g_cpuConstRegs[MIPS_Rs].UD[0];
}

static void recMOVZtemp_consts(int info)
{
	// we need the constant anyway, so just force it into a register
	const int regs = (static_cast<u32>(info) & PROCESS_EE_S) ? EEREC_S : _allocX86reg(X86TYPE_GPR, MIPS_Rs, MODE_READ);
	if (static_cast<u32>(info) & PROCESS_EE_T)
	{
		xTEST(xRegister64(EEREC_T), xRegister64(EEREC_T));
	}
	else
	{
		xCMP(ptr64[&cpuRegs.GPR.r[MIPS_Rt].UD[0]], 0);
	}

	xCMOVE(xRegister64(EEREC_D), xRegister64(regs));
}

static void recMOVZtemp_constt(int info)
{
	if (static_cast<u32>(info) & PROCESS_EE_S)
	{
		xMOV(xRegister64(EEREC_D), xRegister64(EEREC_S));
	}
	else
	{
		xMOV(xRegister64(EEREC_D), ptr64[&cpuRegs.GPR.r[MIPS_Rs].UD[0]]);
	}
}

static void recMOVZtemp_(int info)
{
	if (static_cast<u32>(info) & PROCESS_EE_T)
	{
		xTEST(xRegister64(EEREC_T), xRegister64(EEREC_T));
	}
	else
	{
		xCMP(ptr64[&cpuRegs.GPR.r[MIPS_Rt].UD[0]], 0);
	}

	if (static_cast<u32>(info) & PROCESS_EE_S)
	{
		xCMOVE(xRegister64(EEREC_D), xRegister64(EEREC_S));
	}
	else
	{
		xCMOVE(xRegister64(EEREC_D), ptr64[&cpuRegs.GPR.r[MIPS_Rs].UD[0]]);
	}
}

// Specify READD here, because we might not write to it, and want to preserve the value.
static EERECOMPILE_CODERC0(MOVZtemp, XMMINFO_READS | XMMINFO_READT | XMMINFO_READD | XMMINFO_WRITED | XMMINFO_NORENAME);

void recMOVZ()
{
	if (MIPS_Rs == MIPS_Rd)
	{
		return;
	}

	if (GPR_IS_CONST1(MIPS_Rt) && g_cpuConstRegs[MIPS_Rt].UD[0] != 0)
	{
		return;
	}

	recMOVZtemp();
}

//// MOVN
static void recMOVNtemp_const()
{
	g_cpuConstRegs[MIPS_Rd].UD[0] = g_cpuConstRegs[MIPS_Rs].UD[0];
}

static void recMOVNtemp_consts(int info)
{
	// we need the constant anyway, so just force it into a register
	const int regs = (static_cast<u32>(info) & PROCESS_EE_S) ? EEREC_S : _allocX86reg(X86TYPE_GPR, MIPS_Rs, MODE_READ);
	if (static_cast<u32>(info) & PROCESS_EE_T)
	{
		xTEST(xRegister64(EEREC_T), xRegister64(EEREC_T));
	}
	else
	{
		xCMP(ptr64[&cpuRegs.GPR.r[MIPS_Rt].UD[0]], 0);
	}

	xCMOVNE(xRegister64(EEREC_D), xRegister64(regs));
}

static void recMOVNtemp_constt(int info)
{
	if (static_cast<u32>(info) & PROCESS_EE_S)
	{
		xMOV(xRegister64(EEREC_D), xRegister64(EEREC_S));
	}
	else
	{
		xMOV(xRegister64(EEREC_D), ptr64[&cpuRegs.GPR.r[MIPS_Rs].UD[0]]);
	}
}

static void recMOVNtemp_(int info)
{
	if (static_cast<u32>(info) & PROCESS_EE_T)
	{
		xTEST(xRegister64(EEREC_T), xRegister64(EEREC_T));
	}
	else
	{
		xCMP(ptr64[&cpuRegs.GPR.r[MIPS_Rt].UD[0]], 0);
	}

	if (static_cast<u32>(info) & PROCESS_EE_S)
	{
		xCMOVNE(xRegister64(EEREC_D), xRegister64(EEREC_S));
	}
	else
	{
		xCMOVNE(xRegister64(EEREC_D), ptr64[&cpuRegs.GPR.r[MIPS_Rs].UD[0]]);
	}
}

static EERECOMPILE_CODERC0(MOVNtemp, XMMINFO_READS | XMMINFO_READT | XMMINFO_READD | XMMINFO_WRITED | XMMINFO_NORENAME);

void recMOVN()
{
	if (MIPS_Rs == MIPS_Rd)
	{
		return;
	}

	if (GPR_IS_CONST1(MIPS_Rt) && g_cpuConstRegs[MIPS_Rt].UD[0] == 0)
	{
		return;
	}

	recMOVNtemp();
}

#endif

} // namespace R5900::Dynarec::OpcodeImpl
