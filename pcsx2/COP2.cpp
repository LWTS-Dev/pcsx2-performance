// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "Common.h"

#include "R5900OpcodeTables.h"
#include "VUmicro.h"

using namespace R5900;
using namespace R5900::Interpreter;
#define CP2COND (((static_cast<u32>(VU0.VI[REG_VPU_STAT].US[0]) >> 8u) & 1u))
//#define CP2COND (vif1Regs.stat.VEW)

//Run the FINISH either side of the VCALL's as we have no control over it past here.
void VCALLMS()
{
	vu0FinishMicro();
	vu0ExecMicro(((cpuRegs.code >> 6u) & 0x7FFFu));
	//vif0Regs.stat.VEW = false;
}

void VCALLMSR()
{
	vu0FinishMicro();
	vu0ExecMicro(VU0.VI[REG_CMSAR0].US[0]);
	//vif0Regs.stat.VEW = false;
}

void BC2F()
{
	if (CP2COND == 0)
	{
		Console.WriteLn("VU0 Macro Branch");
		intDoBranch(MIPS_BranchTarget);
	}
}
void BC2T()
{
	if (CP2COND == 1)
	{
		Console.WriteLn("VU0 Macro Branch");
		intDoBranch(MIPS_BranchTarget);
	}
}

void BC2FL()
{
	if (CP2COND == 0)
	{
		Console.WriteLn("VU0 Macro Branch");
		intDoBranch(MIPS_BranchTarget);
	}
	else
	{
		cpuRegs.pc += 4;
	}
}
void BC2TL()
{
	if (CP2COND == 1)
	{
		Console.WriteLn("VU0 Macro Branch");
		intDoBranch(MIPS_BranchTarget);
	}
	else
	{
		cpuRegs.pc += 4;
	}
}
