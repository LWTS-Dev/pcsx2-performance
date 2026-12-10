// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "Common.h"
#include "Memory.h"
#include "R5900OpcodeTables.h"
#include "VU.h"
#include "VUmicro.h"
#include "vtlb.h"
#include "x86/iR5900.h"

using namespace x86Emitter;

////////////////////
// Code Templates //
////////////////////

void _eeOnWriteReg(int reg, int signext)
{
	GPR_DEL_CONST(reg);
}

void _deleteEEreg(int reg, int flush)
{
	if (!reg)
	{
		return;
	}
	if (flush && GPR_IS_CONST1(reg))
	{
		_flushConstReg(reg);
	}
	GPR_DEL_CONST(reg);
	_deleteGPRtoXMMreg(reg, flush ? DELETE_REG_FREE : DELETE_REG_FLUSH_AND_FREE);
	_deleteGPRtoX86reg(reg, flush ? DELETE_REG_FREE : DELETE_REG_FLUSH_AND_FREE);
}

void _deleteEEreg128(int reg)
{
	if (!reg)
	{
		return;
	}

	GPR_DEL_CONST(reg);
	_deleteGPRtoXMMreg(reg, DELETE_REG_FREE_NO_WRITEBACK);
	_deleteGPRtoX86reg(reg, DELETE_REG_FREE_NO_WRITEBACK);
}

void _flushEEreg(int reg, bool clear)
{
	if (!reg)
	{
		return;
	}

	if (GPR_IS_DIRTY_CONST(reg))
	{
		_flushConstReg(reg);
	}
	if (clear)
	{
		GPR_DEL_CONST(reg);
	}

	_deleteGPRtoXMMreg(reg, clear ? DELETE_REG_FLUSH_AND_FREE : DELETE_REG_FLUSH);
	_deleteGPRtoX86reg(reg, clear ? DELETE_REG_FLUSH_AND_FREE : DELETE_REG_FLUSH);
}

int _eeTryRenameReg(int to, int from, int fromx86, int other, int xmminfo)
{
	// can't rename when in form Rd = Rs op Rt and Rd == Rs or Rd == Rt
	if ((static_cast<u32>(xmminfo) & XMMINFO_NORENAME) || fromx86 < 0 || to == from || to == other || !EEINST_RENAMETEST(from))
	{
		return -1;
	}

	RALOG("Renaming %s to %s\n", R3000A::disRNameGPR[from], R3000A::disRNameGPR[to]);

	// flush back when it's been modified
	if (x86regs[fromx86].mode & MODE_WRITE && EEINST_LIVETEST(from))
	{
		_writebackX86Reg(fromx86);
	}

	// remove all references to renamed-to register
	_deleteGPRtoX86reg(to, DELETE_REG_FREE_NO_WRITEBACK);
	_deleteGPRtoXMMreg(to, DELETE_REG_FLUSH_AND_FREE);
	GPR_DEL_CONST(to);

	// and do the actual rename, new register has been modified.
	x86regs[fromx86].reg = static_cast<s8>(to);
	x86regs[fromx86].mode |= MODE_READ | MODE_WRITE;
	return fromx86;
}


static bool FitsInImmediate(int reg, int fprinfo)
{
	if (static_cast<u32>(fprinfo) & XMMINFO_64BITOP)
	{
		return (s32)g_cpuConstRegs[reg].SD[0] == g_cpuConstRegs[reg].SD[0];
	}
	else
	{
		return true; // all 32bit ops fit
	}
}

void eeRecompileCodeRC0(R5900FNPTR constcode, R5900FNPTR_INFO constscode, R5900FNPTR_INFO consttcode, R5900FNPTR_INFO noconstcode, int xmminfo)
{
	if (!MIPS_Rd && (xmminfo & XMMINFO_WRITED))
	{
		return;
	}

	if (GPR_IS_CONST2(MIPS_Rs, MIPS_Rt))
	{
		if (MIPS_Rd && (xmminfo & XMMINFO_WRITED))
		{
			_deleteGPRtoX86reg(MIPS_Rd, DELETE_REG_FREE_NO_WRITEBACK);
			_deleteGPRtoXMMreg(MIPS_Rd, DELETE_REG_FLUSH_AND_FREE);
			GPR_SET_CONST(MIPS_Rd);
		}
		constcode();
		return;
	}

	// this function should not be used for lo/hi.
	pxAssert(!(xmminfo & (XMMINFO_READLO | XMMINFO_READHI | XMMINFO_WRITELO | XMMINFO_WRITEHI)));

	// we have to put these up here, because the register allocator below will wipe out const flags
	// for the destination register when/if it switches it to write mode.
	const bool s_is_const = GPR_IS_CONST1(MIPS_Rs);
	const bool t_is_const = GPR_IS_CONST1(MIPS_Rt);
	const bool d_is_const = GPR_IS_CONST1(MIPS_Rd);
	const bool s_is_used = EEINST_USEDTEST(MIPS_Rs);
	const bool t_is_used = EEINST_USEDTEST(MIPS_Rt);
	const bool s_in_xmm = _hasXMMreg(XMMTYPE_GPRREG, MIPS_Rs);
	const bool t_in_xmm = _hasXMMreg(XMMTYPE_GPRREG, MIPS_Rt);

	// regular x86
	if ((xmminfo & XMMINFO_READS) && !s_is_const)
	{
		_addNeededGPRtoX86reg(MIPS_Rs);
	}
	if ((xmminfo & XMMINFO_READT) && !t_is_const)
	{
		_addNeededGPRtoX86reg(MIPS_Rt);
	}
	if ((xmminfo & XMMINFO_READD) && !d_is_const)
	{
		_addNeededGPRtoX86reg(MIPS_Rd);
	}

	// when it doesn't fit in an immediate, we'll flush it to a reg early to save code
	u32 info = 0;
	int regs = -1, regt = -1;
	if (xmminfo & XMMINFO_READS)
	{
		regs = _checkX86reg(X86TYPE_GPR, MIPS_Rs, MODE_READ);
		if (regs < 0 && (!s_is_const || !FitsInImmediate(MIPS_Rs, xmminfo)) && (s_is_used || s_in_xmm || ((xmminfo & XMMINFO_WRITED) && MIPS_Rd == MIPS_Rs) || (xmminfo & XMMINFO_FORCEREGS)))
		{
			regs = _allocX86reg(X86TYPE_GPR, MIPS_Rs, MODE_READ);
		}
		if (regs >= 0)
		{
			info |= PROCESS_EE_SET_S(regs);
		}
	}

	if (xmminfo & XMMINFO_READT)
	{
		regt = _checkX86reg(X86TYPE_GPR, MIPS_Rt, MODE_READ);
		if (regt < 0 && (!t_is_const || !FitsInImmediate(MIPS_Rt, xmminfo)) && (t_is_used || t_in_xmm || ((xmminfo & XMMINFO_WRITED) && MIPS_Rd == MIPS_Rt) || (xmminfo & XMMINFO_FORCEREGT)))
		{
			regt = _allocX86reg(X86TYPE_GPR, MIPS_Rt, MODE_READ);
		}
		if (regt >= 0)
		{
			info |= PROCESS_EE_SET_T(regt);
		}
	}

	if (xmminfo & (XMMINFO_WRITED | XMMINFO_READD))
	{
		// _eeTryRenameReg() sets READ | WRITE already, so this is only needed when allocating.
		const int moded = static_cast<int>(((xmminfo & XMMINFO_WRITED) ? MODE_WRITE : 0) | ((xmminfo & XMMINFO_READD) ? MODE_READ : 0));

		// If S is no longer live, swap D for S. Saves the move.
		int regd = (MIPS_Rd && xmminfo & XMMINFO_WRITED) ? _eeTryRenameReg(MIPS_Rd, (xmminfo & XMMINFO_READS) ? static_cast<int>(MIPS_Rs) : 0, regs, (xmminfo & XMMINFO_READT) ? static_cast<int>(MIPS_Rt) : 0, xmminfo) : 0;
		if (regd < 0)
		{
			regd = _allocX86reg(X86TYPE_GPR, MIPS_Rd, moded);
		}

		pxAssert(regd >= 0);
		info |= PROCESS_EE_SET_D(regd);
	}

	if (xmminfo & XMMINFO_WRITED)
	{
		GPR_DEL_CONST(MIPS_Rd);
	}

	_validateRegs();

	if (s_is_const && regs < 0)
	{
		constscode(static_cast<int>(info) /*| PROCESS_CONSTS*/);
		return;
	}

	if (t_is_const && regt < 0)
	{
		consttcode(static_cast<int>(info) /*| PROCESS_CONSTT*/);
		return;
	}

	noconstcode(static_cast<int>(info));
}

void eeRecompileCodeRC1(R5900FNPTR constcode, R5900FNPTR_INFO noconstcode, int xmminfo)
{
	pxAssert((xmminfo & (XMMINFO_READS | XMMINFO_WRITET)) == (XMMINFO_READS | XMMINFO_WRITET));

	if (!MIPS_Rt)
	{
		return;
	}

	if (GPR_IS_CONST1(MIPS_Rs))
	{
		_deleteGPRtoXMMreg(MIPS_Rt, DELETE_REG_FLUSH_AND_FREE);
		_deleteGPRtoX86reg(MIPS_Rt, DELETE_REG_FREE_NO_WRITEBACK);
		GPR_SET_CONST(MIPS_Rt);
		constcode();
		return;
	}

	const bool s_is_used = EEINST_USEDTEST(MIPS_Rs);
	const bool s_in_xmm = _hasXMMreg(XMMTYPE_GPRREG, MIPS_Rs);

	u32 info = 0;
	int regs = _checkX86reg(X86TYPE_GPR, MIPS_Rs, MODE_READ);
	if (regs < 0 && (s_is_used || s_in_xmm || MIPS_Rt == MIPS_Rs || (xmminfo & XMMINFO_FORCEREGS)))
	{
		regs = _allocX86reg(X86TYPE_GPR, MIPS_Rs, MODE_READ);
	}
	if (regs >= 0)
	{
		info |= PROCESS_EE_SET_S(regs);
	}

	// If S is no longer live, swap D for S. Saves the move.
	int regt = _eeTryRenameReg(MIPS_Rt, MIPS_Rs, regs, 0, xmminfo);
	if (regt < 0)
	{
		regt = _allocX86reg(X86TYPE_GPR, MIPS_Rt, MODE_WRITE);
	}

	info |= PROCESS_EE_SET_T(regt);
	_validateRegs();

	GPR_DEL_CONST(MIPS_Rt);
	noconstcode(static_cast<int>(info));
}

// rd = rt op sa
void eeRecompileCodeRC2(R5900FNPTR constcode, R5900FNPTR_INFO noconstcode, int xmminfo)
{
	pxAssert((xmminfo & (XMMINFO_READT | XMMINFO_WRITED)) == (XMMINFO_READT | XMMINFO_WRITED));

	if (!MIPS_Rd)
	{
		return;
	}

	if (GPR_IS_CONST1(MIPS_Rt))
	{
		_deleteGPRtoXMMreg(MIPS_Rd, DELETE_REG_FLUSH_AND_FREE);
		_deleteGPRtoX86reg(MIPS_Rd, DELETE_REG_FREE_NO_WRITEBACK);
		GPR_SET_CONST(MIPS_Rd);
		constcode();
		return;
	}

	const bool t_is_used = EEINST_USEDTEST(MIPS_Rt);
	const bool t_in_xmm = _hasXMMreg(XMMTYPE_GPRREG, MIPS_Rt);

	u32 info = 0;
	int regt = _checkX86reg(X86TYPE_GPR, MIPS_Rt, MODE_READ);
	if (regt < 0 && (t_is_used || t_in_xmm || (MIPS_Rd == MIPS_Rt) || (xmminfo & XMMINFO_FORCEREGT)))
	{
		regt = _allocX86reg(X86TYPE_GPR, MIPS_Rt, MODE_READ);
	}
	if (regt >= 0)
	{
		info |= PROCESS_EE_SET_T(regt);
	}

	// If S is no longer live, swap D for T. Saves the move.
	int regd = _eeTryRenameReg(MIPS_Rd, MIPS_Rt, regt, 0, xmminfo);
	if (regd < 0)
	{
		regd = _allocX86reg(X86TYPE_GPR, MIPS_Rd, MODE_WRITE);
	}

	info |= PROCESS_EE_SET_D(regd);
	_validateRegs();

	GPR_DEL_CONST(MIPS_Rd);
	noconstcode(static_cast<int>(info));
}

// EE XMM allocation code
int eeRecompileCodeXMM(int xmminfo)
{
	int info = PROCESS_EE_XMM;

	// add needed
	if (xmminfo & (XMMINFO_READLO | XMMINFO_WRITELO))
	{
		_addNeededGPRtoXMMreg(XMMGPR_LO);
	}
	if (xmminfo & (XMMINFO_READHI | XMMINFO_WRITEHI))
	{
		_addNeededGPRtoXMMreg(XMMGPR_HI);
	}
	if (xmminfo & XMMINFO_READS)
	{
		_addNeededGPRtoXMMreg(MIPS_Rs);
	}
	if (xmminfo & XMMINFO_READT)
	{
		_addNeededGPRtoXMMreg(MIPS_Rt);
	}
	if (xmminfo & XMMINFO_WRITED)
	{
		_addNeededGPRtoXMMreg(MIPS_Rd);
	}

	// TODO: we could do memory operands here if not live. but the MMI implementations aren't hooked up to that at the moment.
	if (xmminfo & XMMINFO_READS)
	{
		const int reg = _allocGPRtoXMMreg(MIPS_Rs, MODE_READ);
		info |= static_cast<int>(PROCESS_EE_SET_S(reg));
	}
	if (xmminfo & XMMINFO_READT)
	{
		const int reg = _allocGPRtoXMMreg(MIPS_Rt, MODE_READ);
		info |= static_cast<int>(PROCESS_EE_SET_T(reg));
	}

	if (xmminfo & XMMINFO_WRITED)
	{
		const int readd = MODE_WRITE | ((xmminfo & XMMINFO_READD) ? MODE_READ : 0);

		int regd = _checkXMMreg(XMMTYPE_GPRREG, MIPS_Rd, readd);

		if (regd < 0)
		{
			if (!(xmminfo & XMMINFO_READD) && (xmminfo & XMMINFO_READT) && EEINST_RENAMETEST(MIPS_Rt))
			{
				_deleteEEreg128(MIPS_Rd);
				_reallocateXMMreg(EEREC_T, XMMTYPE_GPRREG, MIPS_Rd, readd, EEINST_LIVETEST(MIPS_Rt));
				regd = EEREC_T;
			}
			else if (!(xmminfo & XMMINFO_READD) && (xmminfo & XMMINFO_READS) && EEINST_RENAMETEST(MIPS_Rs))
			{
				_deleteEEreg128(MIPS_Rd);
				_reallocateXMMreg(EEREC_S, XMMTYPE_GPRREG, MIPS_Rd, readd, EEINST_LIVETEST(MIPS_Rs));
				regd = EEREC_S;
			}
			else
			{
				regd = _allocGPRtoXMMreg(MIPS_Rd, readd);
			}
		}

		info |= static_cast<int>(PROCESS_EE_SET_D(regd));
	}
	if (xmminfo & (XMMINFO_READLO | XMMINFO_WRITELO))
	{
		info |= static_cast<int>(PROCESS_EE_SET_LO(_allocGPRtoXMMreg(XMMGPR_LO, ((xmminfo & XMMINFO_READLO) ? MODE_READ : 0) | ((xmminfo & XMMINFO_WRITELO) ? MODE_WRITE : 0))));
	}
	if (xmminfo & (XMMINFO_READHI | XMMINFO_WRITEHI))
	{
		info |= static_cast<int>(PROCESS_EE_SET_HI(_allocGPRtoXMMreg(XMMGPR_HI, ((xmminfo & XMMINFO_READHI) ? MODE_READ : 0) | ((xmminfo & XMMINFO_WRITEHI) ? MODE_WRITE : 0))));
	}

	if (xmminfo & XMMINFO_WRITED)
	{
		GPR_DEL_CONST(MIPS_Rd);
	}

	_validateRegs();
	return info;
}

// EE COP1(FPU) XMM allocation code
#define FpuFt MIPS_Rt
#define FpuFs MIPS_Rd
#define FpuFd MIPS_Sa

// rd = rs op rt
void eeFPURecompileCode(R5900FNPTR_INFO xmmcode, R5900FNPTR fpucode, int xmminfo)
{
	int mmregs = -1, mmregt = -1, mmregd = -1, mmregacc = -1;
	int info = PROCESS_EE_XMM;

	if (xmminfo & XMMINFO_READS)
	{
		_addNeededFPtoXMMreg(FpuFs);
	}
	if (xmminfo & XMMINFO_READT)
	{
		_addNeededFPtoXMMreg(FpuFt);
	}
	if (xmminfo & (XMMINFO_WRITED | XMMINFO_READD))
	{
		_addNeededFPtoXMMreg(FpuFd);
	}
	if (xmminfo & (XMMINFO_WRITEACC | XMMINFO_READACC))
	{
		_addNeededFPACCtoXMMreg();
	}

	if (xmminfo & XMMINFO_READT)
	{
		if (g_pCurInstInfo->fpuregs[FpuFt] & EEINST_LASTUSE)
		{
			mmregt = _checkXMMreg(XMMTYPE_FPREG, FpuFt, MODE_READ);
		}
		else
		{
			mmregt = _allocFPtoXMMreg(FpuFt, MODE_READ);
		}
	}

	if (xmminfo & XMMINFO_READS)
	{
		if ((!(xmminfo & XMMINFO_READT) || (mmregt >= 0)) && (g_pCurInstInfo->fpuregs[FpuFs] & EEINST_LASTUSE))
		{
			mmregs = _checkXMMreg(XMMTYPE_FPREG, FpuFs, MODE_READ);
		}
		else
		{
			mmregs = _allocFPtoXMMreg(FpuFs, MODE_READ);

			// if we just allocated S and Fs == Ft, share it
			if ((xmminfo & XMMINFO_READT) && FpuFs == FpuFt)
			{
				mmregt = mmregs;
			}
		}
	}

	if (xmminfo & XMMINFO_READD)
	{
		pxAssert(xmminfo & XMMINFO_WRITED);
		mmregd = _allocFPtoXMMreg(FpuFd, MODE_READ);
	}

	if (xmminfo & XMMINFO_READACC)
	{
		if (!(xmminfo & XMMINFO_WRITEACC) && (g_pCurInstInfo->fpuregs[XMMFPU_ACC] & EEINST_LASTUSE))
		{
			mmregacc = _checkXMMreg(XMMTYPE_FPACC, 0, MODE_READ);
		}
		else
		{
			mmregacc = _allocFPACCtoXMMreg(MODE_READ);
		}
	}

	if (xmminfo & XMMINFO_WRITEACC)
	{

		// check for last used, if so don't alloc a new XMM reg
		const int readacc = MODE_WRITE | ((xmminfo & XMMINFO_READACC) ? MODE_READ : 0);

		mmregacc = _checkXMMreg(XMMTYPE_FPACC, 0, readacc);

		if (mmregacc < 0)
		{
			if ((xmminfo & XMMINFO_READT) && mmregt >= 0 && FPUINST_RENAMETEST(FpuFt))
			{
				if (EE_WRITE_DEAD_VALUES && xmmregs[mmregt].mode & MODE_WRITE)
				{
					_writebackXMMreg(mmregt);
				}

				xmmregs[mmregt].reg = 0;
				xmmregs[mmregt].mode = readacc;
				xmmregs[mmregt].type = XMMTYPE_FPACC;
				mmregacc = mmregt;
			}
			else if ((xmminfo & XMMINFO_READS) && mmregs >= 0 && FPUINST_RENAMETEST(FpuFs))
			{
				if (EE_WRITE_DEAD_VALUES && xmmregs[mmregs].mode & MODE_WRITE)
				{
					_writebackXMMreg(mmregs);
				}

				xmmregs[mmregs].reg = 0;
				xmmregs[mmregs].mode = readacc;
				xmmregs[mmregs].type = XMMTYPE_FPACC;
				mmregacc = mmregs;
			}
			else
			{
				mmregacc = _allocFPACCtoXMMreg(readacc);
			}
		}

		xmmregs[mmregacc].mode |= MODE_WRITE;
	}
	else if (xmminfo & XMMINFO_WRITED)
	{
		// check for last used, if so don't alloc a new XMM reg
		const int readd = MODE_WRITE | ((xmminfo & XMMINFO_READD) ? MODE_READ : 0);
		if (xmminfo & XMMINFO_READD)
		{
			mmregd = _allocFPtoXMMreg(FpuFd, readd);
		}
		else
		{
			mmregd = _checkXMMreg(XMMTYPE_FPREG, FpuFd, readd);
		}

		if (mmregd < 0)
		{
			if ((xmminfo & XMMINFO_READT) && mmregt >= 0 && FPUINST_RENAMETEST(FpuFt))
			{
				if (EE_WRITE_DEAD_VALUES && xmmregs[mmregt].mode & MODE_WRITE)
				{
					_writebackXMMreg(mmregt);
				}

				xmmregs[mmregt].reg = FpuFd;
				xmmregs[mmregt].mode = readd;
				mmregd = mmregt;
			}
			else if ((xmminfo & XMMINFO_READS) && mmregs >= 0 && FPUINST_RENAMETEST(FpuFs))
			{
				if (EE_WRITE_DEAD_VALUES && xmmregs[mmregs].mode & MODE_WRITE)
				{
					_writebackXMMreg(mmregs);
				}

				xmmregs[mmregs].inuse = 1;
				xmmregs[mmregs].reg = FpuFd;
				xmmregs[mmregs].mode = readd;
				mmregd = mmregs;
			}
			else if ((xmminfo & XMMINFO_READACC) && mmregacc >= 0 && FPUINST_RENAMETEST(XMMFPU_ACC))
			{
				if (EE_WRITE_DEAD_VALUES && xmmregs[mmregacc].mode & MODE_WRITE)
				{
					_writebackXMMreg(mmregacc);
				}

				xmmregs[mmregacc].reg = FpuFd;
				xmmregs[mmregacc].mode = readd;
				xmmregs[mmregacc].type = XMMTYPE_FPREG;
				mmregd = mmregacc;
			}
			else
			{
				mmregd = _allocFPtoXMMreg(FpuFd, readd);
			}
		}
	}

	pxAssert(mmregs >= 0 || mmregt >= 0 || mmregd >= 0 || mmregacc >= 0);

	if (xmminfo & XMMINFO_WRITED)
	{
		pxAssert(mmregd >= 0);
		info |= static_cast<int>(PROCESS_EE_SET_D(mmregd));
	}
	if (xmminfo & (XMMINFO_WRITEACC | XMMINFO_READACC))
	{
		if (mmregacc >= 0)
		{
			info |= static_cast<int>(PROCESS_EE_SET_ACC(mmregacc) | PROCESS_EE_ACC);
		}
		else
		{
			pxAssert(!(xmminfo & XMMINFO_WRITEACC));
		}
	}

	if (xmminfo & XMMINFO_READS)
	{
		if (mmregs >= 0)
		{
			info |= static_cast<int>(PROCESS_EE_SET_S(mmregs));
		}
	}
	if (xmminfo & XMMINFO_READT)
	{
		if (mmregt >= 0)
		{
			info |= static_cast<int>(PROCESS_EE_SET_T(mmregt));
		}
	}

	// at least one must be in xmm
	if ((xmminfo & (XMMINFO_READS | XMMINFO_READT)) == (XMMINFO_READS | XMMINFO_READT))
	{
		pxAssert(mmregs >= 0 || mmregt >= 0);
	}

	xmmcode(info);
}
