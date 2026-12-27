// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "Common.h"
#include "R5900OpcodeTables.h"
#include "x86/iR5900.h"

using namespace x86Emitter;

namespace R5900::Dynarec::OpcodeImpl
{
/*********************************************************
* Register branch logic                                  *
* Format:  OP rs, rt, offset                             *
*********************************************************/
#ifndef BRANCH_RECOMPILE

	namespace Interp = R5900::Interpreter::OpcodeImpl;

	REC_SYS(BEQ);
	REC_SYS(BEQL);
	REC_SYS(BNE);
	REC_SYS(BNEL);
	REC_SYS(BLTZ);
	REC_SYS(BGTZ);
	REC_SYS(BLEZ);
	REC_SYS(BGEZ);
	REC_SYS(BGTZL);
	REC_SYS(BLTZL);
	REC_SYS_DEL(BLTZAL, 31);
	REC_SYS_DEL(BLTZALL, 31);
	REC_SYS(BLEZL);
	REC_SYS(BGEZL);
	REC_SYS_DEL(BGEZAL, 31);
	REC_SYS_DEL(BGEZALL, 31);

#else

	enum class BranchCondition : u8
	{
		Equal,
		NotEqual
	};

	static int BranchOperand(int guest, const xRegister64& scratch)
	{
		const int reg = _checkX86reg(X86TYPE_GPR, guest, MODE_READ);
		if (reg >= 0)
		{
			return reg;
		}

		// Compare only the low 64 bits. Keep the full vector for the delay slot.
		const int xmm = _checkXMMreg(XMMTYPE_GPRREG, guest, MODE_READ);
		if (xmm >= 0)
		{
			xMOVD(scratch, xRegisterSSE(xmm));
			return scratch.GetId();
		}
		return -1;
	}

	static void CompareBranchImmediate(int guest, s64 value)
	{
		const int reg = BranchOperand(guest, rax);
		if (reg < 0)
		{
			xImm64Op(xCMP, ptr64[&cpuRegs.GPR.r[guest].UD[0]], rcx, value);
		}
		else if (value == 0)
		{
			xTEST(xRegister64(reg), xRegister64(reg));
		}
		else
		{
			xImm64Op(xCMP, xRegister64(reg), rcx, value);
		}
	}

	static bool FollowsUnsignedLoad(u32 guest)
	{
		return guest && g_eeUnsignedLoad.guest == guest && g_eeUnsignedLoad.end == x86Ptr &&
		       g_eeUnsignedLoad.instruction == g_pCurInstInfo - 1;
	}

	static bool HasResultFlags(u32 guest)
	{
		const EECompareFlags& flags = g_eeCompareFlags;
		return guest && flags.guest == guest && flags.end == x86Ptr &&
		       flags.instruction == g_pCurInstInfo - 1 && !GPR_IS_CONST1(guest);
	}

	static void recSetBranchEQ(BranchCondition bne, int process, bool swapped = false)
	{
		// With separate delay paths each exit commits its own register state.
		// A swapped slot has one shared writeback before the split.
		const bool reuse = (!MIPS_Rt || !MIPS_Rs) && HasResultFlags(MIPS_Rs | MIPS_Rt);
		if (swapped)
		{
			_eeFlushAllDirty();
		}
		if (reuse)
		{
			// The jump skips the taken path, so BEQ jumps on a true SLT.
			const JccComparisonType cond = g_eeCompareFlags.nonzero;
			j32Ptr[0] = reinterpret_cast<u32*>(xJcc32(bne == BranchCondition::Equal ? cond : xInvertCond(cond)));
			return;
		}
		if (static_cast<u32>(process) & static_cast<u32>(PROCESS_CONSTS))
		{
			CompareBranchImmediate(MIPS_Rt, g_cpuConstRegs[MIPS_Rs].SD[0]);
		}
		else if (static_cast<u32>(process) & static_cast<u32>(PROCESS_CONSTT))
		{
			CompareBranchImmediate(MIPS_Rs, g_cpuConstRegs[MIPS_Rt].SD[0]);
		}
		else
		{
			const int s = BranchOperand(MIPS_Rs, rax);
			const int t = BranchOperand(MIPS_Rt, rcx);
			if (s >= 0 && t >= 0)
			{
				xCMP(xRegister64(s), xRegister64(t));
			}
			else if (t >= 0)
			{
				xCMP(xRegister64(t), ptr64[&cpuRegs.GPR.r[MIPS_Rs]]);
			}
			else
			{
				if (s < 0)
				{
					xMOV(rax, ptr64[&cpuRegs.GPR.r[MIPS_Rs]]);
				}
				xCMP(xRegister64(s < 0 ? rax.GetId() : s), ptr64[&cpuRegs.GPR.r[MIPS_Rt]]);
			}
		}

		if (bne == BranchCondition::NotEqual)
		{
			j32Ptr[0] = JE32(0);
		}
		else
		{
			j32Ptr[0] = JNE32(0);
		}
	}

	static void SetConditionalLink()
	{
		// The interpreter installs RA even if a link branch is not taken.
		_deleteEEreg(31, 0);
		if (EE_CONST_PROP)
		{
			GPR_SET_CONST(31);
			g_cpuConstRegs[31].UD[0] = pc + 4u;
		}
		else
		{
			xMOV(eax, pc + 4u);
			xMOV(ptr64[&cpuRegs.GPR.n.ra.UD[0]], rax);
		}
	}

	static void recSetBranchL(int ltz, bool swapped = false)
	{
		const bool reuse = HasResultFlags(MIPS_Rs) && g_eeCompareFlags.nonzero == Jcc_NotZero;
		if (swapped)
		{
			_eeFlushAllDirty();
		}
		if (reuse)
		{
			// Test the sign of the wrapped result. ADD/SUB may have set OF.
			j32Ptr[0] = ltz ? JNS32(0) : JS32(0);
			return;
		}
		const int regs = _checkX86reg(X86TYPE_GPR, MIPS_Rs, MODE_READ);
		const int regsxmm = regs < 0 ? _checkXMMreg(XMMTYPE_GPRREG, MIPS_Rs, MODE_READ) : -1;

		if (regsxmm >= 0)
		{
			xMOVMSKPS(eax, xRegisterSSE(regsxmm));
			xTEST(al, 2);

			if (ltz)
			{
				j32Ptr[0] = JZ32(0);
			}
			else
			{
				j32Ptr[0] = JNZ32(0);
			}

			return;
		}

		if (regs >= 0)
		{
			xTEST(xRegister64(regs), xRegister64(regs));
		}
		else
		{
			xCMP(ptr64[&cpuRegs.GPR.r[MIPS_Rs].UD[0]], 0);
		}

		if (ltz)
		{
			j32Ptr[0] = JGE32(0);
		}
		else
		{
			j32Ptr[0] = JL32(0);
		}
	}

	//// BEQ
	static void recBEQ_const()
	{
		u32 branchTo;

		if (g_cpuConstRegs[MIPS_Rs].SD[0] == g_cpuConstRegs[MIPS_Rt].SD[0])
		{
			branchTo = ((s32)MIPS_Imm * 4) + pc;
		}
		else
		{
			branchTo = pc + 4;
		}

		recompileNextInstruction(true, false);
		SetBranchImm(branchTo);
	}

	static void recBEQ_process(int process)
	{
		u32 const branchTo = ((s32)MIPS_Imm * 4) + pc;

		if (MIPS_Rs == MIPS_Rt)
		{
			recompileNextInstruction(true, false);
			SetBranchImm(branchTo);
		}
		else
		{
			const bool swap = TrySwapDelaySlot(MIPS_Rs, MIPS_Rt, 0, true);

			recSetBranchEQ(BranchCondition::Equal, process, swap);

			if (!swap)
			{
				SaveBranchState();
				recompileNextInstruction(true, false);
			}

			SetBranchImm(branchTo);

			x86SetJ32(j32Ptr[0]);

			if (!swap)
			{
				// recopy the next inst
				pc -= 4;
				LoadBranchState();
				recompileNextInstruction(true, false);
			}

			SetBranchImm(pc);
		}
	}

	void recBEQ()
	{
		// prefer using the host register over an immediate, it'll be smaller code.
		if (GPR_IS_CONST2(MIPS_Rs, MIPS_Rt))
		{
			recBEQ_const();
		}
		else if (GPR_IS_CONST1(MIPS_Rs) && _checkX86reg(X86TYPE_GPR, MIPS_Rs, MODE_READ) < 0)
		{
			recBEQ_process(PROCESS_CONSTS);
		}
		else if (GPR_IS_CONST1(MIPS_Rt) && _checkX86reg(X86TYPE_GPR, MIPS_Rt, MODE_READ) < 0)
		{
			recBEQ_process(PROCESS_CONSTT);
		}
		else
		{
			recBEQ_process(0);
		}
	}

	//// BNE
	static void recBNE_const()
	{
		u32 branchTo;

		if (g_cpuConstRegs[MIPS_Rs].SD[0] != g_cpuConstRegs[MIPS_Rt].SD[0])
		{
			branchTo = ((s32)MIPS_Imm * 4) + pc;
		}
		else
		{
			branchTo = pc + 4;
		}

		recompileNextInstruction(true, false);
		SetBranchImm(branchTo);
	}

	static void recBNE_process(int process)
	{
		u32 const branchTo = ((s32)MIPS_Imm * 4) + pc;

		if (MIPS_Rs == MIPS_Rt)
		{
			recompileNextInstruction(true, false);
			SetBranchImm(pc);
			return;
		}

		const bool swap = TrySwapDelaySlot(MIPS_Rs, MIPS_Rt, 0, true);

		recSetBranchEQ(BranchCondition::NotEqual, process, swap);

		if (!swap)
		{
			SaveBranchState();
			recompileNextInstruction(true, false);
		}

		SetBranchImm(branchTo);

		x86SetJ32(j32Ptr[0]);

		if (!swap)
		{
			// recopy the next inst
			pc -= 4;
			LoadBranchState();
			recompileNextInstruction(true, false);
		}

		SetBranchImm(pc);
	}

	void recBNE()
	{
		if (GPR_IS_CONST2(MIPS_Rs, MIPS_Rt))
		{
			recBNE_const();
		}
		else if (GPR_IS_CONST1(MIPS_Rs) && _checkX86reg(X86TYPE_GPR, MIPS_Rs, MODE_READ) < 0)
		{
			recBNE_process(PROCESS_CONSTS);
		}
		else if (GPR_IS_CONST1(MIPS_Rt) && _checkX86reg(X86TYPE_GPR, MIPS_Rt, MODE_READ) < 0)
		{
			recBNE_process(PROCESS_CONSTT);
		}
		else
		{
			recBNE_process(0);
		}
	}

	//// BEQL
	static void recBEQL_const()
	{
		if (g_cpuConstRegs[MIPS_Rs].SD[0] == g_cpuConstRegs[MIPS_Rt].SD[0])
		{
			u32 const branchTo = ((s32)MIPS_Imm * 4) + pc;
			recompileNextInstruction(true, false);
			SetBranchImm(branchTo);
		}
		else
		{
			SetBranchImm(pc + 4);
		}
	}

	static void recBEQL_process(int process)
	{
		u32 const branchTo = ((s32)MIPS_Imm * 4) + pc;
		recSetBranchEQ(BranchCondition::Equal, process);

		SaveBranchState();
		recompileNextInstruction(true, false);
		SetBranchImm(branchTo);

		x86SetJ32(j32Ptr[0]);

		LoadBranchState();
		SetBranchImm(pc);
	}

	void recBEQL()
	{
		if (MIPS_Rs == MIPS_Rt)
		{
			const u32 target = pc + static_cast<s32>(MIPS_Imm) * 4;
			recompileNextInstruction(true, false);
			SetBranchImm(target);
			return;
		}
		if (GPR_IS_CONST2(MIPS_Rs, MIPS_Rt))
		{
			recBEQL_const();
		}
		else if (GPR_IS_CONST1(MIPS_Rs) && _checkX86reg(X86TYPE_GPR, MIPS_Rs, MODE_READ) < 0)
		{
			recBEQL_process(PROCESS_CONSTS);
		}
		else if (GPR_IS_CONST1(MIPS_Rt) && _checkX86reg(X86TYPE_GPR, MIPS_Rt, MODE_READ) < 0)
		{
			recBEQL_process(PROCESS_CONSTT);
		}
		else
		{
			recBEQL_process(0);
		}
	}

	//// BNEL
	static void recBNEL_const()
	{
		if (g_cpuConstRegs[MIPS_Rs].SD[0] != g_cpuConstRegs[MIPS_Rt].SD[0])
		{
			u32 const branchTo = ((s32)MIPS_Imm * 4) + pc;
			recompileNextInstruction(true, false);
			SetBranchImm(branchTo);
		}
		else
		{
			SetBranchImm(pc + 4);
		}
	}

	static void recBNEL_process(int process)
	{
		u32 const branchTo = ((s32)MIPS_Imm * 4) + pc;

		recSetBranchEQ(BranchCondition::Equal, process);

		SaveBranchState();
		SetBranchImm(pc + 4);

		x86SetJ32(j32Ptr[0]);

		// recopy the next inst
		LoadBranchState();
		recompileNextInstruction(true, false);
		SetBranchImm(branchTo);
	}

	void recBNEL()
	{
		if (MIPS_Rs == MIPS_Rt)
		{
			// A false branch-likely annuls its delay slot.
			SetBranchImm(pc + 4);
			return;
		}
		if (GPR_IS_CONST2(MIPS_Rs, MIPS_Rt))
		{
			recBNEL_const();
		}
		else if (GPR_IS_CONST1(MIPS_Rs) && _checkX86reg(X86TYPE_GPR, MIPS_Rs, MODE_READ) < 0)
		{
			recBNEL_process(PROCESS_CONSTS);
		}
		else if (GPR_IS_CONST1(MIPS_Rt) && _checkX86reg(X86TYPE_GPR, MIPS_Rt, MODE_READ) < 0)
		{
			recBNEL_process(PROCESS_CONSTT);
		}
		else
		{
			recBNEL_process(0);
		}
	}

	/*********************************************************
* Register branch logic                                  *
* Format:  OP rs, offset                                 *
*********************************************************/

	////////////////////////////////////////////////////
	//void recBLTZAL()
	//{
	//	Console.WriteLn("BLTZAL");
	//	_eeFlushAllUnused();
	//	xMOV(ptr32[(u32*)((int)&cpuRegs.code)], cpuRegs.code );
	//	xMOV(ptr32[(u32*)((int)&cpuRegs.pc)], pc );
	//	iFlushCall(FLUSH_EVERYTHING);
	//	xFastCall((void*)(int)BLTZAL );
	//	branch = 2;
	//}

	////////////////////////////////////////////////////
	void recBLTZAL()
	{
		EE::Profiler.EmitOp(eeOpcode::BLTZAL);

		u32 branchTo = ((s32)MIPS_Imm * 4) + pc;

		SetConditionalLink();

		if (GPR_IS_CONST1(MIPS_Rs))
		{
			if (!(g_cpuConstRegs[MIPS_Rs].SD[0] < 0))
			{
				branchTo = pc + 4;
			}

			recompileNextInstruction(true, false);
			SetBranchImm(branchTo);
			return;
		}

		const bool swap = TrySwapDelaySlot(MIPS_Rs, 0, 0, true);

		recSetBranchL(1, swap);

		if (!swap)
		{
			SaveBranchState();
			recompileNextInstruction(true, false);
		}

		SetBranchImm(branchTo);

		x86SetJ32(j32Ptr[0]);

		if (!swap)
		{
			// recopy the next inst
			pc -= 4;
			LoadBranchState();
			recompileNextInstruction(true, false);
		}

		SetBranchImm(pc);
	}

	////////////////////////////////////////////////////
	void recBGEZAL()
	{
		EE::Profiler.EmitOp(eeOpcode::BGEZAL);

		u32 branchTo = ((s32)MIPS_Imm * 4) + pc;

		SetConditionalLink();

		if (GPR_IS_CONST1(MIPS_Rs))
		{
			if (!(g_cpuConstRegs[MIPS_Rs].SD[0] >= 0))
			{
				branchTo = pc + 4;
			}

			recompileNextInstruction(true, false);
			SetBranchImm(branchTo);
			return;
		}

		const bool swap = TrySwapDelaySlot(MIPS_Rs, 0, 0, true);

		recSetBranchL(0, swap);

		if (!swap)
		{
			SaveBranchState();
			recompileNextInstruction(true, false);
		}

		SetBranchImm(branchTo);

		x86SetJ32(j32Ptr[0]);

		if (!swap)
		{
			// recopy the next inst
			pc -= 4;
			LoadBranchState();
			recompileNextInstruction(true, false);
		}

		SetBranchImm(pc);
	}

	////////////////////////////////////////////////////
	void recBLTZALL()
	{
		EE::Profiler.EmitOp(eeOpcode::BLTZALL);

		u32 const branchTo = ((s32)MIPS_Imm * 4) + pc;

		SetConditionalLink();

		if (GPR_IS_CONST1(MIPS_Rs))
		{
			if (!(g_cpuConstRegs[MIPS_Rs].SD[0] < 0))
			{
				SetBranchImm(pc + 4);
			}
			else
			{
				recompileNextInstruction(true, false);
				SetBranchImm(branchTo);
			}
			return;
		}

		recSetBranchL(1);

		SaveBranchState();
		recompileNextInstruction(true, false);
		SetBranchImm(branchTo);

		x86SetJ32(j32Ptr[0]);

		LoadBranchState();
		SetBranchImm(pc);
	}

	////////////////////////////////////////////////////
	void recBGEZALL()
	{
		EE::Profiler.EmitOp(eeOpcode::BGEZALL);

		u32 const branchTo = ((s32)MIPS_Imm * 4) + pc;

		SetConditionalLink();

		if (GPR_IS_CONST1(MIPS_Rs))
		{
			if (!(g_cpuConstRegs[MIPS_Rs].SD[0] >= 0))
			{
				SetBranchImm(pc + 4);
			}
			else
			{
				recompileNextInstruction(true, false);
				SetBranchImm(branchTo);
			}
			return;
		}

		recSetBranchL(0);

		SaveBranchState();
		recompileNextInstruction(true, false);
		SetBranchImm(branchTo);

		x86SetJ32(j32Ptr[0]);

		LoadBranchState();
		SetBranchImm(pc);
	}


	//// BLEZ
	void recBLEZ()
	{
		EE::Profiler.EmitOp(eeOpcode::BLEZ);

		u32 branchTo = ((s32)MIPS_Imm * 4) + pc;

		if (GPR_IS_CONST1(MIPS_Rs))
		{
			if (!(g_cpuConstRegs[MIPS_Rs].SD[0] <= 0))
			{
				branchTo = pc + 4;
			}

			recompileNextInstruction(true, false);
			SetBranchImm(branchTo);
			return;
		}

		const bool swap = TrySwapDelaySlot(MIPS_Rs, 0, 0, true);
		if (swap)
		{
			_eeFlushAllDirty();
		}
		CompareBranchImmediate(MIPS_Rs, 0);

		j32Ptr[0] = JG32(0);

		if (!swap)
		{
			SaveBranchState();
			recompileNextInstruction(true, false);
		}

		SetBranchImm(branchTo);

		x86SetJ32(j32Ptr[0]);

		if (!swap)
		{
			// recopy the next inst
			pc -= 4;
			LoadBranchState();
			recompileNextInstruction(true, false);
		}

		SetBranchImm(pc);
	}

	//// BGTZ
	void recBGTZ()
	{
		EE::Profiler.EmitOp(eeOpcode::BGTZ);

		u32 branchTo = ((s32)MIPS_Imm * 4) + pc;

		if (GPR_IS_CONST1(MIPS_Rs))
		{
			if (!(g_cpuConstRegs[MIPS_Rs].SD[0] > 0))
			{
				branchTo = pc + 4;
			}

			recompileNextInstruction(true, false);
			SetBranchImm(branchTo);
			return;
		}

		const bool swap = TrySwapDelaySlot(MIPS_Rs, 0, 0, true);
		if (swap)
		{
			_eeFlushAllDirty();
		}
		CompareBranchImmediate(MIPS_Rs, 0);

		j32Ptr[0] = JLE32(0);

		if (!swap)
		{
			SaveBranchState();
			recompileNextInstruction(true, false);
		}

		SetBranchImm(branchTo);

		x86SetJ32(j32Ptr[0]);

		if (!swap)
		{
			// recopy the next inst
			pc -= 4;
			LoadBranchState();
			recompileNextInstruction(true, false);
		}

		SetBranchImm(pc);
	}

	////////////////////////////////////////////////////
	void recBLTZ()
	{
		EE::Profiler.EmitOp(eeOpcode::BLTZ);

		u32 branchTo = ((s32)MIPS_Imm * 4) + pc;

		const bool nonnegative = FollowsUnsignedLoad(MIPS_Rs);
		if (nonnegative || GPR_IS_CONST1(MIPS_Rs))
		{
			if (nonnegative || g_cpuConstRegs[MIPS_Rs].SD[0] >= 0)
			{
				branchTo = pc + 4;
			}

			recompileNextInstruction(true, false);
			SetBranchImm(branchTo);
			return;
		}

		const bool swap = TrySwapDelaySlot(MIPS_Rs, 0, 0, true);
		recSetBranchL(1, swap);

		if (!swap)
		{
			SaveBranchState();
			recompileNextInstruction(true, false);
		}

		SetBranchImm(branchTo);

		x86SetJ32(j32Ptr[0]);

		if (!swap)
		{
			// recopy the next inst
			pc -= 4;
			LoadBranchState();
			recompileNextInstruction(true, false);
		}

		SetBranchImm(pc);
	}

	////////////////////////////////////////////////////
	void recBGEZ()
	{
		EE::Profiler.EmitOp(eeOpcode::BGEZ);

		u32 branchTo = ((s32)MIPS_Imm * 4) + pc;

		const bool nonnegative = FollowsUnsignedLoad(MIPS_Rs);
		if (nonnegative || GPR_IS_CONST1(MIPS_Rs))
		{
			if (!nonnegative && g_cpuConstRegs[MIPS_Rs].SD[0] < 0)
			{
				branchTo = pc + 4;
			}

			recompileNextInstruction(true, false);
			SetBranchImm(branchTo);
			return;
		}

		const bool swap = TrySwapDelaySlot(MIPS_Rs, 0, 0, true);
		recSetBranchL(0, swap);

		if (!swap)
		{
			SaveBranchState();
			recompileNextInstruction(true, false);
		}

		SetBranchImm(branchTo);

		x86SetJ32(j32Ptr[0]);

		if (!swap)
		{
			// recopy the next inst
			pc -= 4;
			LoadBranchState();
			recompileNextInstruction(true, false);
		}

		SetBranchImm(pc);
	}

	////////////////////////////////////////////////////
	void recBLTZL()
	{
		EE::Profiler.EmitOp(eeOpcode::BLTZL);

		const u32 branchTo = ((s32)MIPS_Imm * 4) + pc;

		if (GPR_IS_CONST1(MIPS_Rs))
		{
			if (!(g_cpuConstRegs[MIPS_Rs].SD[0] < 0))
			{
				SetBranchImm(pc + 4);
			}
			else
			{
				recompileNextInstruction(true, false);
				SetBranchImm(branchTo);
			}
			return;
		}

		recSetBranchL(1);

		SaveBranchState();
		recompileNextInstruction(true, false);
		SetBranchImm(branchTo);

		x86SetJ32(j32Ptr[0]);

		LoadBranchState();
		SetBranchImm(pc);
	}


	////////////////////////////////////////////////////
	void recBGEZL()
	{
		EE::Profiler.EmitOp(eeOpcode::BGEZL);

		const u32 branchTo = ((s32)MIPS_Imm * 4) + pc;

		if (GPR_IS_CONST1(MIPS_Rs))
		{
			if (!(g_cpuConstRegs[MIPS_Rs].SD[0] >= 0))
			{
				SetBranchImm(pc + 4);
			}
			else
			{
				recompileNextInstruction(true, false);
				SetBranchImm(branchTo);
			}
			return;
		}

		recSetBranchL(0);

		SaveBranchState();
		recompileNextInstruction(true, false);
		SetBranchImm(branchTo);

		x86SetJ32(j32Ptr[0]);

		LoadBranchState();
		SetBranchImm(pc);
	}



	/*********************************************************
* Register branch logic  Likely                          *
* Format:  OP rs, offset                                 *
*********************************************************/

	////////////////////////////////////////////////////
	void recBLEZL()
	{
		EE::Profiler.EmitOp(eeOpcode::BLEZL);

		const u32 branchTo = ((s32)MIPS_Imm * 4) + pc;

		if (GPR_IS_CONST1(MIPS_Rs))
		{
			if (!(g_cpuConstRegs[MIPS_Rs].SD[0] <= 0))
			{
				SetBranchImm(pc + 4);
			}
			else
			{
				recompileNextInstruction(true, false);
				SetBranchImm(branchTo);
			}
			return;
		}

		CompareBranchImmediate(MIPS_Rs, 0);

		j32Ptr[0] = JG32(0);

		SaveBranchState();
		recompileNextInstruction(true, false);
		SetBranchImm(branchTo);

		x86SetJ32(j32Ptr[0]);

		LoadBranchState();
		SetBranchImm(pc);
	}

	////////////////////////////////////////////////////
	void recBGTZL()
	{
		EE::Profiler.EmitOp(eeOpcode::BGTZL);

		const u32 branchTo = ((s32)MIPS_Imm * 4) + pc;

		if (GPR_IS_CONST1(MIPS_Rs))
		{
			if (!(g_cpuConstRegs[MIPS_Rs].SD[0] > 0))
			{
				SetBranchImm(pc + 4);
			}
			else
			{
				_clearNeededXMMregs();
				recompileNextInstruction(true, false);
				SetBranchImm(branchTo);
			}
			return;
		}

		CompareBranchImmediate(MIPS_Rs, 0);

		j32Ptr[0] = JLE32(0);

		SaveBranchState();
		recompileNextInstruction(true, false);
		SetBranchImm(branchTo);

		x86SetJ32(j32Ptr[0]);

		LoadBranchState();
		SetBranchImm(pc);
	}

#endif

} // namespace R5900::Dynarec::OpcodeImpl
