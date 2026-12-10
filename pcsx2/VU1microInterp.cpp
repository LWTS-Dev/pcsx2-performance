// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "Common.h"

#include "VUmicro.h"
#include "GS.h"
#include "Gif_Unit.h"
#include "MTVU.h"

#include <bit>
#include <cfenv>

extern void vuFlushAll(VURegs* VU);

static void vu1ExecUpper(VURegs* VU, const u32* ptr)
{
	VU->code = ptr[1];
	IdebugUPPER(VU1);
	VU1_UPPER_OPCODE[VU->code & 0x3fu]();
}

static void vu1ExecLower(VURegs* VU, const u32* ptr)
{
	VU->code = ptr[0];
	IdebugLOWER(VU1);
	VU1_LOWER_OPCODE[VU->code >> 25u]();
}

int vu1branch = 0;

static void vu1ExecInstruction(VURegs* VU)
{
	VURegsNum lregs;
	VURegsNum uregs;
	u32* ptr;

	ptr = (u32*)&VU->Micro[VU->VI[REG_TPC].UL];
	VU->VI[REG_TPC].UL += 8;

	if (ptr[1] & 0x40000000u) // E flag
	{
		VU->ebit = 2;
	}
	if (ptr[1] & 0x10000000u) // D flag
	{
		if (VU0.VI[REG_FBRST].UL & 0x400u)
		{
			VU0.VI[REG_VPU_STAT].UL |= 0x200u;
			hwIntcIrq(INTC_VU1);
			VU->ebit = 1;
		}
	}
	if (ptr[1] & 0x08000000u) // T flag
	{
		if (VU0.VI[REG_FBRST].UL & 0x800u)
		{
			VU0.VI[REG_VPU_STAT].UL |= 0x400u;
			hwIntcIrq(INTC_VU1);
			VU->ebit = 1;
		}
	}

	//VUM_LOG("VU->cycle = %d (flags st=%x;mac=%x;clip=%x,q=%f)", VU->cycle, VU->statusflag, VU->macflag, VU->clipflag, VU->q.F);

	VU->code = ptr[1];
	VU1regs_UPPER_OPCODE[VU->code & 0x3fu](&uregs);

	const u32 cyclesBeforeOp = VU1.cycle - 1;

	vuTestUpperStalls(VU, &uregs);

	/* check upper flags */
	if (ptr[1] & 0x80000000u) // I Flag (Lower op is a float)
	{
		vuTestPipes(VU);

		if (VU->VIBackupCycles > 0)
		{
			VU->VIBackupCycles -= std::min((u8)(VU1.cycle - cyclesBeforeOp), VU->VIBackupCycles);
		}

		vu1ExecUpper(VU, ptr);

		VU->VI[REG_I].UL = ptr[0];
		//Lower not used, set to 0 to fill in the FMAC stall gap
		//Could probably get away with just running upper stalls, but lets not tempt fate.
		memset(&lregs, 0, sizeof(lregs));
	}
	else
	{
		VECTOR savedVF;
		VECTOR currentVF;
		REG_VI savedVI;
		REG_VI currentVI;
		int vfreg = 0;
		int vireg = 0;
		int discard = 0;

		VU->code = ptr[0];
		lregs.cycles = 0;
		VU1regs_LOWER_OPCODE[VU->code >> 25u](&lregs);

		vuTestLowerStalls(VU, &lregs);
		vuTestPipes(VU);

		if (VU->VIBackupCycles > 0)
		{
			VU->VIBackupCycles -= std::min((u8)(VU1.cycle - cyclesBeforeOp), VU->VIBackupCycles);
		}

		if (uregs.VFwrite)
		{
			if (lregs.VFwrite == uregs.VFwrite)
			{
				//Console.Warning("*PCSX2*: Warning, VF write to the same reg in both lower/upper cycle pc=%x", VU->VI[REG_TPC].UL);
				discard = 1;
			}
			if (lregs.VFread0 == uregs.VFwrite ||
				lregs.VFread1 == uregs.VFwrite)
			{
				//Console.WriteLn("saving reg %d at pc=%x", uregs.VFwrite, VU->VI[REG_TPC].UL);
				savedVF = VU->VF[uregs.VFwrite];
				vfreg = uregs.VFwrite;
			}
		}
		if (uregs.VIwrite & (1u << REG_CLIP_FLAG))
		{
			if (lregs.VIwrite & (1u << REG_CLIP_FLAG))
			{
				//Console.Warning("*PCSX2*: Warning, VI write to the same reg in both lower/upper cyclepc=%x", VU->VI[REG_TPC].UL);
				discard = 1;
			}
			if (lregs.VIread & (1u << REG_CLIP_FLAG))
			{
				//Console.Warning("*PCSX2*: Warning, VI read same cycle as write pc=%x", VU->VI[REG_TPC].UL);
				savedVI = VU->VI[REG_CLIP_FLAG];
				vireg = REG_CLIP_FLAG;
			}
		}

		vu1ExecUpper(VU, ptr);

		if (discard == 0)
		{
			if (vfreg)
			{
				currentVF = VU->VF[vfreg];
				VU->VF[vfreg] = savedVF;
			}
			if (vireg)
			{
				currentVI = VU->VI[vireg];
				VU->VI[vireg] = savedVI;
			}

			vu1ExecLower(VU, ptr);

			if (vfreg)
			{
				VU->VF[vfreg] = currentVF;
			}
			if (vireg)
			{
				VU->VI[vireg] = currentVI;
			}
		}
	}
	// Clear an FMAC read for use
	if (uregs.pipe == VUPIPE_FMAC || lregs.pipe == VUPIPE_FMAC)
	{
		vuClearFMAC(VU);
	}

	vuAddUpperStalls(VU, &uregs);
	vuAddLowerStalls(VU, &lregs);

	if (VU->branch > 0)
	{
		if (VU->branch-- == 1)
		{
			VU->VI[REG_TPC].UL = VU->branchpc;

			if (VU->takedelaybranch)
			{
				//DevCon.Warning("VU1 - Branch/Jump in Delay Slot");
				VU->branch = 1;
				VU->branchpc = VU->delaybranchpc;
				VU->takedelaybranch = false;
			}
		}
	}

	if (VU->ebit > 0)
	{
		if (VU->ebit-- == 1)
		{
			VU->VIBackupCycles = 0;
			vuFlushAll(VU);
			VU0.VI[REG_VPU_STAT].UL &= ~0x100u;
			vif1Regs.stat.VEW = false;

			if (VU1.xgkickenable)
			{
				vuXGKICKTransfer(0, true);
			}
			// In instant VU mode, VU1 goes WAY ahead of the CPU, making the XGKick fall way behind
			// We also have some code to update it in VIF Unpacks too, since in some games (Aggressive Inline) overwrite the XGKick data
			// VU currently flushes XGKICK on end, so this isn't needed, yet
			if (INSTANT_VU1)
			{
				VU1.xgkicklastcycle = cpuRegs.cycle;
			}
		}
	}

	// Progress the write position of the FMAC pipeline by one place
	if (uregs.pipe == VUPIPE_FMAC || lregs.pipe == VUPIPE_FMAC)
	{
		VU->fmacwritepos = (VU->fmacwritepos + 1) & 3u;
	}
}

void vu1Exec(VURegs* VU)
{
	VU->cycle++;
	vu1ExecInstruction(VU);

	if (VU->VI[0].UL != 0)
	{
		DbgCon.Error("VI[0] != 0!!!!\n");
	}
	if (VU->VF[0].f.x != 0.0f)
	{
		DbgCon.Error("VF[0].x != 0.0!!!!\n");
	}
	if (VU->VF[0].f.y != 0.0f)
	{
		DbgCon.Error("VF[0].y != 0.0!!!!\n");
	}
	if (VU->VF[0].f.z != 0.0f)
	{
		DbgCon.Error("VF[0].z != 0.0!!!!\n");
	}
	if (VU->VF[0].f.w != 1.0f)
	{
		DbgCon.Error("VF[0].w != 1.0!!!!\n");
	}
}

InterpVU1 CpuIntVU1;

InterpVU1::InterpVU1()
{
	m_Idx = 1;
	IsInterpreter = true;
}

void InterpVU1::Reset()
{
	DevCon.Warning("VU1 Int Reset");
	VU1.fmacwritepos = 0;
	VU1.fmacreadpos = 0;
	VU1.fmaccount = 0;
	VU1.ialuwritepos = 0;
	VU1.ialureadpos = 0;
	VU1.ialucount = 0;
}

void InterpVU1::SetStartPC(u32 startPC)
{
	VU1.start_pc = startPC;
}

void InterpVU1::Step()
{
	VU1.VI[REG_TPC].UL &= VU1_PROGMASK;
	vu1Exec(&VU1);
}

void InterpVU1::Execute(u32 cycles)
{
	const FPControlRegisterBackup fpcr_backup(EmuConfig.Cpu.VU1FPCR);

	VU1.VI[REG_TPC].UL <<= 3u;
	const u64 startcycles = VU1.cycle;

	while ((VU1.cycle - startcycles) < cycles)
	{
		if (!(VU0.VI[REG_VPU_STAT].UL & 0x100u))
		{
			if (VU1.branch == 1)
			{
				VU1.VI[REG_TPC].UL = VU1.branchpc;
				VU1.branch = 0;
			}
			break;
		}
		Step();
	}
	VU1.VI[REG_TPC].UL >>= 3u;
	VU1.nextBlockCycles = std::bit_cast<s64>((VU1.cycle - cpuRegs.cycle) + 1u);
}
