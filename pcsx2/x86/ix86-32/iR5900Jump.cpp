// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "Common.h"
#include "MemoryTypes.h"
#include "R5900OpcodeTables.h"
#include "x86/iR5900.h"

using namespace x86Emitter;

namespace R5900::Dynarec::OpcodeImpl
{

/*********************************************************
* Jump to target                                         *
* Format:  OP target                                     *
*********************************************************/
#ifndef JUMP_RECOMPILE

	namespace Interp = R5900::Interpreter::OpcodeImpl;

	REC_SYS(J);
	REC_SYS_DEL(JAL, 31);
	REC_SYS(JR);
	REC_SYS_DEL(JALR, MIPS_Rd);

#else

	////////////////////////////////////////////////////
	void recJ()
	{
		EE::Profiler.EmitOp(eeOpcode::J);

		// SET_FPUSTATE;
		const u32 newpc = (MIPS_InstrucTarget << 2u) + (pc & 0xf0000000);
		recompileNextInstruction(true, false);
		if (EmuConfig.Gamefixes.GoemonTlbHack)
		{
			SetBranchImm(vtlb_V2P(newpc));
		}
		else
		{
			SetBranchImm(newpc);
		}
	}

	////////////////////////////////////////////////////
	void recJAL()
	{
		EE::Profiler.EmitOp(eeOpcode::JAL);

		const u32 newpc = (MIPS_InstrucTarget << 2u) + (pc & 0xf0000000);
		_deleteEEreg(31, 0);
		if (EE_CONST_PROP)
		{
			GPR_SET_CONST(31);
			g_cpuConstRegs[31].UL[0] = pc + 4;
			g_cpuConstRegs[31].UL[1] = 0;
		}
		else
		{
			xMOV(ptr32[&cpuRegs.GPR.r[31].UL[0]], pc + 4);
			xMOV(ptr32[&cpuRegs.GPR.r[31].UL[1]], 0);
		}

		recompileNextInstruction(true, false);
		if (EmuConfig.Gamefixes.GoemonTlbHack)
		{
			SetBranchImm(vtlb_V2P(newpc));
		}
		else
		{
			SetBranchImm(newpc);
		}
	}

	/*********************************************************
* Register jump                                          *
* Format:  OP rs, rd                                     *
*********************************************************/

	////////////////////////////////////////////////////
	// Resolve a known register jump before the delay slot or link write
	// can change its source. Leave translation and alignment faults dynamic.
	static u32 DirectJumpTarget()
	{
		if (EmuConfig.Gamefixes.GoemonTlbHack)
		{
			return 0;
		}
		if (!GPR_IS_CONST1(MIPS_Rs))
		{
			return 0;
		}
		const u32 target = g_cpuConstRegs[MIPS_Rs].UL[0];
		return (target < Ps2MemSize::ExposedRam && !(target & 3u)) ? target : 0;
	}

	static int SaveJumpTarget()
	{
		const int wbreg = _allocX86reg(X86TYPE_PCWRITEBACK, 0, MODE_WRITE | MODE_CALLEESAVED);
		_eeMoveGPRtoR(xRegister32(wbreg), MIPS_Rs);
		if (EmuConfig.Gamefixes.GoemonTlbHack)
		{
			xMOV(ecx, xRegister32(wbreg));
			vtlb_DynV2P();
			xMOV(xRegister32(wbreg), eax);
		}
		return wbreg;
	}

	static void EmitRegisterJump(u32 link)
	{
		const u32 newpc = pc + 4;
		const u32 target = DirectJumpTarget();
		const bool swap = !target && !EmuConfig.Gamefixes.GoemonTlbHack && link != MIPS_Rs &&
		                  TrySwapDelaySlot(MIPS_Rs, 0, link, true);
		const int wbreg = (!target && !swap) ? SaveJumpTarget() : -1;

		if (link)
		{
			_deleteEEreg(link, 0);
			if (EE_CONST_PROP)
			{
				GPR_SET_CONST(link);
				g_cpuConstRegs[link].UD[0] = newpc;
			}
			else
			{
				xWriteImm64ToMem(&cpuRegs.GPR.r[link].UD[0], rax, newpc);
			}
		}

		if (target)
		{
			recompileNextInstruction(true, false);
			SetBranchImm(target);
			return;
		}
		if (!swap)
		{
			recompileNextInstruction(true, false);
			// A call in the delay slot can spill the saved target.
			if (x86regs[wbreg].inuse && x86regs[wbreg].type == X86TYPE_PCWRITEBACK)
			{
				xMOV(edx, xRegister32(wbreg));
				x86regs[wbreg].inuse = 0;
			}
			else
			{
				xMOV(edx, ptr[&cpuRegs.pcWriteback]);
			}
		}
		else
		{
			_eeMoveGPRtoR(edx, MIPS_Rs, false);
		}
		SetBranchReg();
	}

	void recJR()
	{
		EE::Profiler.EmitOp(eeOpcode::JR);
		EmitRegisterJump(0);
	}

	void recJALR()
	{
		EE::Profiler.EmitOp(eeOpcode::JALR);
		EmitRegisterJump(MIPS_Rd);
	}

#endif

} // namespace R5900::Dynarec::OpcodeImpl
