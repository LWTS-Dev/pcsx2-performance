// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

/* TODO
 -Fix the flags Proper as they aren't handle now..
 -Add BC Table opcodes
 -Add Interlock in QMFC2,QMTC2,CFC2,CTC2
 -Finish instruction set
 -Bug Fixes!!!
*/

#include "Common.h"

#include <cmath>

#include "R5900OpcodeTables.h"
#include "VUmicro.h"
#include "Vif_Dma.h"
#include "MTVU.h"

#define VU0_Ft MIPS_Rt
#define VU0_Fs MIPS_Rd
#define VU0_Fd MIPS_Sa

#define VU0_Fsf ((cpuRegs.code >> 21u) & 0x03u)
#define VU0_Ftf ((cpuRegs.code >> 23u) & 0x03u)

using namespace R5900;

void COP2_BC2() { Int_COP2BC2PrintTable[MIPS_Rt](); }
void COP2_SPECIAL()
{
	vu0FinishMicro();
	Int_COP2SPECIAL1PrintTable[MIPS_Funct]();
}

void COP2_SPECIAL2()
{
	Int_COP2SPECIAL2PrintTable[(cpuRegs.code & 0x3u) | ((cpuRegs.code >> 4u) & 0x7cu)]();
}

void COP2_Unknown()
{
	CPU_LOG("Unknown COP2 opcode called");
}

//****************************************************************************

PCSX2_FORCE_INLINE void vu0RunInternal(bool breakOnMbit, bool addCycles, bool sync_only)
{

	if (!(VU0.VI[REG_VPU_STAT].UL & 1u))
	{
		return;
	}

	//VU0 is ahead of the EE and M-Bit is already encountered, so no need to wait for it, just catch up the EE
	if ((VU0.flags & static_cast<u32>(VUFLAG_MFLAGSET)) && breakOnMbit && (s64)(cpuRegs.cycle - VU0.cycle) <= 0)
	{
		cpuRegs.cycle = VU0.cycle;
		return;
	}

	if (!EmuConfig.Cpu.Recompiler.EnableEE)
	{
		intUpdateCPUCycles();
	}

	u64 const startcycle = cpuRegs.cycle;
	s32 runCycles = 0x7fffffff;

	if (sync_only)
	{
		runCycles = (s64)(cpuRegs.cycle - VU0.cycle);

		if (runCycles < 0)
		{
			return;
		}
	}

	do
	{ // Run VU until it finishes or M-Bit
		CpuVU0->Execute(runCycles);
	} while ((VU0.VI[REG_VPU_STAT].UL & 1u) // E-bit Termination
	         && !sync_only && (!breakOnMbit || (!(VU0.flags & static_cast<u32>(VUFLAG_MFLAGSET)) && (s32)(cpuRegs.cycle - VU0.cycle) > 0))); // M-bit Break

	// Add cycles if called from EE's COP2
	if (addCycles)
	{
		cpuRegs.cycle += (VU0.cycle - startcycle);
		CpuVU1->ExecuteBlock(0); // Catch up VU1 as it's likely fallen behind

		if (VU0.VI[REG_VPU_STAT].UL & 1u)
		{
			cpuSetNextEventDelta(4);
		}
	}
}

void _vu0WaitMicro() { vu0RunInternal(1, 1, 0); } // Runs VU0 Micro Until E-bit or M-Bit End
void vu0FinishMicro() { vu0RunInternal(0, 1, 0); } // Runs VU0 Micro Until E-Bit End
void vu0Finish() { vu0RunInternal(0, 0, 0); } // Runs VU0 Micro Until E-Bit End (doesn't stall EE)
void vu0Sync() { vu0RunInternal(0, 0, 1); } // Runs VU0 until it catches up

namespace R5900
{
	namespace Interpreter
	{
		namespace OpcodeImpl
		{
			void LQC2()
			{
				vu0Sync();
				u32 const addr = cpuRegs.GPR.r[MIPS_Rs].UL[0] + (s16)cpuRegs.code;
				if (VU0_Ft)
				{
					memRead128(addr, VU0.VF[VU0_Ft].UQ);
				}
				else
				{
					u128 val;
					memRead128(addr, val);
				}
			}

			// Asadr.Changed
			//TODO: check this
			// HUH why ? doesn't make any sense ...
			void SQC2()
			{
				vu0Sync();
				u32 const addr = MIPS_Imm + cpuRegs.GPR.r[MIPS_Rs].UL[0];
				memWrite128(addr, VU0.VF[VU0_Ft].UQ);
			}
		} // namespace OpcodeImpl
	} // namespace Interpreter
} // namespace R5900


void QMFC2()
{
	vu0Sync();

	if (cpuRegs.code & 1u)
	{
		vu0FinishMicro();
	}

	if (MIPS_Rt == 0)
	{
		return;
	}
	cpuRegs.GPR.r[MIPS_Rt].UD[0] = VU0.VF[VU0_Fs].UD[0];
	cpuRegs.GPR.r[MIPS_Rt].UD[1] = VU0.VF[VU0_Fs].UD[1];
}

void QMTC2()
{
	vu0Sync();

	if (cpuRegs.code & 1u)
	{
		_vu0WaitMicro();
	}

	if (VU0_Fs == 0)
	{
		return;
	}
	VU0.VF[VU0_Fs].UD[0] = cpuRegs.GPR.r[MIPS_Rt].UD[0];
	VU0.VF[VU0_Fs].UD[1] = cpuRegs.GPR.r[MIPS_Rt].UD[1];
}

void CFC2()
{
	vu0Sync();

	if (cpuRegs.code & 1u)
	{
		vu0FinishMicro();
	}

	if (MIPS_Rt == 0)
	{
		return;
	}

	if (VU0_Fs == REG_R)
	{
		cpuRegs.GPR.r[MIPS_Rt].UL[0] = VU0.VI[REG_R].UL & 0x7FFFFFu;
	}
	else
	{
		cpuRegs.GPR.r[MIPS_Rt].UL[0] = VU0.VI[VU0_Fs].UL;

		if (VU0.VI[VU0_Fs].UL & 0x80000000)
		{
			cpuRegs.GPR.r[MIPS_Rt].UL[1] = 0xffffffff;
		}
		else
		{
			cpuRegs.GPR.r[MIPS_Rt].UL[1] = 0;
		}
	}
}

void CTC2()
{
	vu0Sync();

	if (cpuRegs.code & 1u)
	{
		_vu0WaitMicro();
	}

	if (VU0_Fs == 0)
	{
		return;
	}

	switch (VU0_Fs)
	{
		case REG_MAC_FLAG: // read-only
		case REG_TPC: // read-only
		case REG_VPU_STAT: // read-only
			break;
		case REG_R:
			VU0.VI[REG_R].UL = ((cpuRegs.GPR.r[MIPS_Rt].UL[0] & 0x7FFFFFu) | 0x3F800000u);
			break;
		case REG_FBRST:
			VU0.VI[REG_FBRST].UL = cpuRegs.GPR.r[MIPS_Rt].UL[0] & 0x0C0Cu;
			if (cpuRegs.GPR.r[MIPS_Rt].UL[0] & 0x1u)
			{ // VU0 Force Break
				Console.Error("fixme: VU0 Force Break");
			}
			if (cpuRegs.GPR.r[MIPS_Rt].UL[0] & 0x2u)
			{ // VU0 Reset
				//Console.WriteLn("fixme: VU0 Reset");
				vu0ResetRegs();
			}
			if (cpuRegs.GPR.r[MIPS_Rt].UL[0] & 0x100u)
			{ // VU1 Force Break
				Console.Error("fixme: VU1 Force Break");
			}
			if (cpuRegs.GPR.r[MIPS_Rt].UL[0] & 0x200u)
			{ // VU1 Reset
				//				Console.WriteLn("fixme: VU1 Reset");
				vu1ResetRegs();
			}
			break;
		case REG_CMSAR1: // REG_CMSAR1
			vu1Finish(true);
			vu1ExecMicro(cpuRegs.GPR.r[MIPS_Rt].US[0]); // Execute VU1 Micro SubRoutine
			break;
		case REG_CLIP_FLAG:
			VU0.clipflag = cpuRegs.GPR.r[MIPS_Rt].UL[0];
		default:
			VU0.VI[VU0_Fs].UL = cpuRegs.GPR.r[MIPS_Rt].UL[0];
			break;
	}
}
