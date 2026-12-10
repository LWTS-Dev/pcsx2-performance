// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "Common.h"
#include "VUops.h"
#include "GS.h"
#include "Gif_Unit.h"
#include "MTVU.h"

#include <bit>
#include <cmath>
u32 laststall = 0;
//Lower/Upper instructions can use that..
#define _Ft_ ((VU->code >> 16u) & 0x1Fu) // The rt part of the instruction register
#define _Fs_ ((VU->code >> 11u) & 0x1Fu) // The rd part of the instruction register
#define _Fd_ ((VU->code >> 6u) & 0x1Fu) // The sa part of the instruction register
#define _It_ (_Ft_ & 0xFu)
#define _Is_ (_Fs_ & 0xFu)
#define _Id_ (_Fd_ & 0xFu)

#define VU_X ((VU->code >> 24u) & 0x1u)
#define VU_Y ((VU->code >> 23u) & 0x1u)
#define VU_Z ((VU->code >> 22u) & 0x1u)
#define VU_W ((VU->code >> 21u) & 0x1u)

#define _XYZW ((VU->code >> 21u) & 0xFu)

#define _Fsf_ ((VU->code >> 21u) & 0x03u)
#define VU_FTF ((VU->code >> 23u) & 0x03u)

#define VU_IMM11 (static_cast<s32>(VU->code & 0x3ffu) - static_cast<s32>(VU->code & 0x400u))
#define VU_UIMM11 static_cast<s32>(VU->code & 0x7ffu)

#define VI_BACKUP

alignas(16) static VECTOR RDzero;

static PCSX2_RELEASE_INLINE bool vuFMACflush(VURegs* VU)
{
	bool didflush = false;

	VUM_LOG("Flushing FMACs");

	for (u32 i = VU->fmacreadpos; VU->fmaccount > 0; i = (i + 1u) & 3u)
	{
		if ((VU->cycle - VU->fmac[i].sCycle) < VU->fmac[i].Cycle)
		{
			VUM_LOG("Not flushing FMAC pipe[%u] (macflag=%x clipflag=%x statusflag=%x) r %u w %u", i, VU->fmac[i].macflag, VU->fmac[i].clipflag, VU->fmac[i].statusflag, VU->fmacreadpos, VU->fmacwritepos);
			return didflush;
		}

		VUM_LOG("flushing FMAC pipe[%u] (macflag=%x clipflag=%x statusflag=%x) r %u w %u", i, VU->fmac[i].macflag, VU->fmac[i].clipflag, VU->fmac[i].statusflag, VU->fmacreadpos, VU->fmacwritepos);

		// Clip flags (Affected by CLIP instruction)
		if (static_cast<u32>(VU->fmac[i].flagreg) & (1u << REG_CLIP_FLAG))
		{
			VU->VI[REG_CLIP_FLAG].UL = VU->fmac[i].clipflag;
		}

		// Normal FMAC instructoins only affectx Z/S/I/O, D/I are modified only by FDIV instructions
		// Sticky flags (Affected by FSSET)
		if (static_cast<u32>(VU->fmac[i].flagreg) & (1u << REG_STATUS_FLAG))
		{
			VU->VI[REG_STATUS_FLAG].UL = (VU->VI[REG_STATUS_FLAG].UL & 0x30u) | (VU->fmac[i].statusflag & 0xFC0u) | (VU->fmac[i].statusflag & 0xFu);
		}
		else
		{
			VU->VI[REG_STATUS_FLAG].UL = (VU->VI[REG_STATUS_FLAG].UL & 0xFF0u) | (VU->fmac[i].statusflag & 0xFu) | ((VU->fmac[i].statusflag & 0xFu) << 6u);
		}
		VU->VI[REG_MAC_FLAG].UL = VU->fmac[i].macflag;

		VU->fmacreadpos = (VU->fmacreadpos + 1) & 3u;
		VU->fmaccount--;

		didflush = true;
	}

	return didflush;
}

static PCSX2_RELEASE_INLINE bool vuIALUflush(VURegs* VU)
{
	bool didflush = false;

	VUM_LOG("Flushing ALU stalls");

	for (u32 i = VU->ialureadpos; VU->ialucount > 0; i = (i + 1u) & 3u)
	{
		if ((VU->cycle - VU->ialu[i].sCycle) < VU->ialu[i].Cycle)
		{
			return didflush;
		}

		VU->ialureadpos = (VU->ialureadpos + 1) & 3u;
		VU->ialucount--;
		didflush = true;
	}
	return didflush;
}

static PCSX2_RELEASE_INLINE bool vuFDIVflush(VURegs* VU)
{
	if (VU->fdiv.enable == 0)
	{
		return false;
	}

	if ((VU->cycle - VU->fdiv.sCycle) >= VU->fdiv.Cycle)
	{
		VUM_LOG("flushing FDIV pipe");

		VU->fdiv.enable = 0;
		VU->VI[REG_Q].UL = VU->fdiv.reg.UL;
		// FDIV only affects D/I
		VU->VI[REG_STATUS_FLAG].UL = (VU->VI[REG_STATUS_FLAG].UL & 0xFCFu) | (VU->fdiv.statusflag & 0xC30u);

		return true;
	}
	return false;
}

static PCSX2_RELEASE_INLINE bool vuEFUflush(VURegs* VU)
{
	if (VU->efu.enable == 0)
	{
		return false;
	}

	if ((VU->cycle - VU->efu.sCycle) >= VU->efu.Cycle)
	{
		VUM_LOG("flushing EFU pipe");

		VU->efu.enable = 0;
		VU->VI[REG_P].UL = VU->efu.reg.UL;

		return true;
	}

	return false;
}

// called at end of program
void vuFlushAll(VURegs* VU)
{
	u32 i = 0;

	if (VU->fdiv.enable)
	{
		VU->fdiv.enable = 0;
		VU->VI[REG_Q].UL = VU->fdiv.reg.UL;
		VU->VI[REG_STATUS_FLAG].UL = (VU->VI[REG_STATUS_FLAG].UL & 0xFCFu) | (VU->fdiv.statusflag & 0xC30u);

		if ((VU->cycle - VU->fdiv.sCycle) < VU->fdiv.Cycle)
		{
			VU->cycle = VU->fdiv.sCycle + VU->fdiv.Cycle;
		}
	}

	if (VU->efu.enable)
	{
		VU->efu.enable = 0;
		VU->VI[REG_P].UL = VU->efu.reg.UL;

		if ((VU->cycle - VU->efu.sCycle) < VU->efu.Cycle)
		{
			VU->cycle = VU->efu.sCycle + VU->efu.Cycle;
		}
	}

	for (i = VU->fmacreadpos; VU->fmaccount > 0; i = (i + 1u) & 3u)
	{
		VUM_LOG("flushing FMAC pipe[%u] (macflag=%x)", i, VU->fmac[i].macflag);

		// Clip flags (Affected by CLIP instruction)
		if (static_cast<u32>(VU->fmac[i].flagreg) & (1u << REG_CLIP_FLAG))
		{
			VU->VI[REG_CLIP_FLAG].UL = VU->fmac[i].clipflag;
		}

		// Normal FMAC instructoins only affectx Z/S/I/O, D/I are modified only by FDIV instructions
		// Sticky flags (Affected by FSSET)
		if (static_cast<u32>(VU->fmac[i].flagreg) & (1u << REG_STATUS_FLAG))
		{
			VU->VI[REG_STATUS_FLAG].UL = (VU->VI[REG_STATUS_FLAG].UL & 0x30u) | (VU->fmac[i].statusflag & 0xFC0u) | (VU->fmac[i].statusflag & 0xFu);
		}
		else
		{
			VU->VI[REG_STATUS_FLAG].UL = (VU->VI[REG_STATUS_FLAG].UL & 0xFF0u) | (VU->fmac[i].statusflag & 0xFu) | ((VU->fmac[i].statusflag & 0xFu) << 6u);
		}
		VU->VI[REG_MAC_FLAG].UL = VU->fmac[i].macflag;

		VU->fmacreadpos = (VU->fmacreadpos + 1) & 3u;

		if ((VU->cycle - VU->fmac[i].sCycle) < VU->fmac[i].Cycle)
		{
			VU->cycle = VU->fmac[i].sCycle + VU->fmac[i].Cycle;
		}

		VU->fmaccount--;
	}

	for (i = VU->ialureadpos; VU->ialucount > 0; i = (i + 1u) & 3u)
	{
		VU->ialureadpos = (VU->ialureadpos + 1) & 3u;

		if ((VU->cycle - VU->ialu[i].sCycle) < VU->ialu[i].Cycle)
		{
			VU->cycle = VU->ialu[i].sCycle + VU->ialu[i].Cycle;
		}

		VU->ialucount--;
	}
}

PCSX2_FORCE_INLINE void vuTestPipes(VURegs* VU)
{
	bool flushed;

	do
	{
		flushed = false;
		flushed |= vuFMACflush(VU);
		flushed |= vuFDIVflush(VU);
		flushed |= vuEFUflush(VU);
		flushed |= vuIALUflush(VU);
	} while (flushed == true);

	if (VU == &VU1)
	{
		if (VU1.xgkickenable)
		{
			vuXGKICKTransfer(std::bit_cast<s32>(static_cast<u32>((VU1.cycle - VU1.xgkicklastcycle) - 1u)), false);
		}
	}
}

static void vuFMACTestStall(VURegs* VU, u32 reg, u32 xyzw)
{
	u32 i = 0;

	for (u32 currentpipe = VU->fmacreadpos; i < VU->fmaccount; currentpipe = (currentpipe + 1u) & 3u, i++)
	{
		//Check if enough cycles have passed for this fmac position
		if ((VU->cycle - VU->fmac[currentpipe].sCycle) >= VU->fmac[currentpipe].Cycle)
		{
			continue;
		}

		// Check if the regs match
		if ((VU->fmac[currentpipe].regupper == reg && VU->fmac[currentpipe].xyzwupper & xyzw) || (VU->fmac[currentpipe].reglower == reg && VU->fmac[currentpipe].xyzwlower & xyzw))
		{
			u64 const newCycle = VU->fmac[currentpipe].Cycle + VU->fmac[currentpipe].sCycle;

			VUM_LOG("FMAC[%u] stall %d", currentpipe, newCycle - VU->cycle);
			if (newCycle > VU->cycle)
			{
				VU->cycle = newCycle;
			}
		}
	}
}

static PCSX2_FORCE_INLINE void vuTestFMACStalls(VURegs* VU, const VURegsNum* VUregsn)
{
	if (VUregsn->VFread0)
	{
		vuFMACTestStall(VU, VUregsn->VFread0, VUregsn->VFr0xyzw);
	}
	if (VUregsn->VFread1)
	{
		vuFMACTestStall(VU, VUregsn->VFread1, VUregsn->VFr1xyzw);
	}
}

static PCSX2_FORCE_INLINE void vuTestFDIVStalls(VURegs* VU, const VURegsNum* VUregsn)
{
	vuTestFMACStalls(VU, VUregsn);

	if (VU->fdiv.enable != 0)
	{
		u64 const newCycle = VU->fdiv.Cycle + VU->fdiv.sCycle;
		VUM_LOG("waiting FDIV pipe %d", newCycle - VU->cycle);
		if (newCycle > VU->cycle)
		{
			VU->cycle = newCycle;
		}
	}
}

static PCSX2_FORCE_INLINE void vuTestEFUStalls(VURegs* VU, const VURegsNum* VUregsn)
{
	vuTestFMACStalls(VU, VUregsn);

	if (VU->efu.enable == 0)
	{
		return;
	}

	// With EFU commands they have a throughput/latency that doesn't match, this means if a stall occurs
	// The stall is released 1 cycle before P is updated. However there is no other command that can read
	// P on the same cycle as the stall is released, and if the stall is caused by an EFU command other
	// than WAITP, we're going to overwrite the value in the pipeline, which will break everything.
	// So the TL;DR of this is that we should be safe to release 1 cycle early and write back P
	VU->efu.Cycle -= 1;
	u64 const newCycle = VU->efu.sCycle + VU->efu.Cycle;

	VUM_LOG("waiting EFU pipe %d", newCycle - VU->cycle);
	if (newCycle > VU->cycle)
	{
		VU->cycle = newCycle;
	}
}

static PCSX2_FORCE_INLINE void vuTestALUStalls(VURegs* VU, const VURegsNum* VUregsn)
{
	u32 i = 0;

	for (u32 currentpipe = VU->ialureadpos; i < VU->ialucount; currentpipe = (currentpipe + 1u) & 3u, i++)
	{
		if ((VU->cycle - VU->ialu[currentpipe].sCycle) >= VU->ialu[currentpipe].Cycle)
		{
			continue;
		}

		if (static_cast<u32>(VU->ialu[currentpipe].reg) & VUregsn->VIread) // Read and written VI regs share the same register
		{
			u64 const newCycle = VU->ialu[currentpipe].Cycle + VU->ialu[currentpipe].sCycle;

			VUM_LOG("ALU[%u] stall %d", currentpipe, newCycle - VU->cycle);
			if (newCycle > VU->cycle)
			{
				VU->cycle = newCycle;
			}
		}
	}
}

PCSX2_FORCE_INLINE void vuTestUpperStalls(VURegs* VU, const VURegsNum* VUregsn)
{
	switch (VUregsn->pipe)
	{
		case VUPIPE_FMAC:
			vuTestFMACStalls(VU, VUregsn);
			break;
		default:
			break;
	}
}


PCSX2_FORCE_INLINE void vuTestLowerStalls(VURegs* VU, const VURegsNum* VUregsn)
{
	switch (VUregsn->pipe)
	{
		case VUPIPE_FMAC:
			vuTestFMACStalls(VU, VUregsn);
			break;
		case VUPIPE_FDIV:
			vuTestFDIVStalls(VU, VUregsn);
			break;
		case VUPIPE_EFU:
			vuTestEFUStalls(VU, VUregsn);
			break;
		case VUPIPE_BRANCH:
			vuTestALUStalls(VU, VUregsn);
			break;
		default:
			break;
	}
}

PCSX2_FORCE_INLINE void vuClearFMAC(VURegs* VU)
{
	u32 const i = VU->fmacwritepos;

	memset(&VU->fmac[i], 0, sizeof(fmacPipe));
	VU->fmaccount++;
}

static PCSX2_RELEASE_INLINE void vuAddFMACStalls(VURegs* VU, const VURegsNum* VUregsn, bool isUpper)
{
	u32 const i = VU->fmacwritepos;

	VUM_LOG("adding FMAC %s pipe[%u]; reg=%x xyzw=%x flagreg=%x target=%x current %x", isUpper ? "Upper" : "Lower", i, VUregsn->VFwrite, VUregsn->VFwxyzw, VUregsn->VIwrite, VU->cycle + 4, VU->cycle);
	VU->fmac[i].sCycle = VU->cycle;
	VU->fmac[i].Cycle = 4;

	if (isUpper)
	{
		VU->fmac[i].regupper = VUregsn->VFwrite;
		VU->fmac[i].xyzwupper = VUregsn->VFwxyzw;
		VU->fmac[i].flagreg = std::bit_cast<int>(VUregsn->VIwrite);
	}
	else
	{
		VU->fmac[i].reglower = VUregsn->VFwrite;
		VU->fmac[i].xyzwlower = VUregsn->VFwxyzw;
		VU->fmac[i].flagreg = std::bit_cast<int>(std::bit_cast<u32>(VU->fmac[i].flagreg) | VUregsn->VIwrite);
	}

	VU->fmac[i].macflag = VU->macflag;
	VU->fmac[i].statusflag = VU->statusflag;
	VU->fmac[i].clipflag = VU->clipflag;
}


static PCSX2_RELEASE_INLINE void vuFDIVAdd(VURegs* VU, int cycles)
{
	VUM_LOG("adding FDIV pipe");

	VU->fdiv.enable = 1;
	VU->fdiv.sCycle = VU->cycle;
	VU->fdiv.Cycle = cycles;
	VU->fdiv.reg.F = VU->q.F;
	VU->fdiv.statusflag = VU->statusflag;
}

static PCSX2_RELEASE_INLINE void vuEFUAdd(VURegs* VU, int cycles)
{
	VUM_LOG("adding EFU pipe for %d cycles\n", cycles);

	VU->efu.enable = 1;
	VU->efu.sCycle = VU->cycle;
	VU->efu.Cycle = cycles;
	VU->efu.reg.F = VU->p.F;
}

static PCSX2_RELEASE_INLINE void vuAddIALUStalls(VURegs* VU, const VURegsNum* VUregsn)
{

	if (VUregsn->cycles == 0)
	{
		return;
	}

	u32 const i = VU->ialuwritepos;

	VUM_LOG("adding IALU pipe[%u]; reg=%x target=%x current %x", i, VUregsn->VIwrite, VU->cycle + VUregsn->cycles, VU->cycle);
	VU->ialu[i].sCycle = VU->cycle;
	VU->ialu[i].Cycle = VUregsn->cycles;
	VU->ialu[i].reg = std::bit_cast<int>(VUregsn->VIwrite);

	VU->ialuwritepos = (VU->ialuwritepos + 1) & 3u;
	VU->ialucount++;
}

static PCSX2_FORCE_INLINE void vuAddFDIVStalls(VURegs* VU, const VURegsNum* VUregsn)
{
	if (VUregsn->VIwrite & (1u << REG_Q))
	{
		vuFDIVAdd(VU, VUregsn->cycles);
	}
}

static PCSX2_FORCE_INLINE void vuAddEFUStalls(VURegs* VU, const VURegsNum* VUregsn)
{
	if (VUregsn->VIwrite & (1u << REG_P))
	{
		vuEFUAdd(VU, VUregsn->cycles);
	}
}

PCSX2_FORCE_INLINE void vuAddUpperStalls(VURegs* VU, const VURegsNum* VUregsn)
{
	switch (VUregsn->pipe)
	{
		case VUPIPE_FMAC:
			vuAddFMACStalls(VU, VUregsn, true);
			break;
		default:
			break;
	}
}

PCSX2_FORCE_INLINE void vuAddLowerStalls(VURegs* VU, const VURegsNum* VUregsn)
{
	switch (VUregsn->pipe)
	{
		case VUPIPE_FMAC:
			vuAddFMACStalls(VU, VUregsn, false);
			break;
		case VUPIPE_FDIV:
			vuAddFDIVStalls(VU, VUregsn);
			break;
		case VUPIPE_EFU:
			vuAddEFUStalls(VU, VUregsn);
			break;
		case VUPIPE_IALU:
			vuAddIALUStalls(VU, VUregsn);
			break;
		default:
			break;
	}
}

PCSX2_FORCE_INLINE void vuBackupVI(VURegs* VU, u32 reg)
{
#ifdef VI_BACKUP
	if (VU->VIBackupCycles && reg == VU->VIRegNumber)
	{
		//On repeat writes we need to remember the value from before the chain
		VU->VIBackupCycles = 2;
		return;
	}

	VU->VIBackupCycles = 2;
	VU->VIRegNumber = reg;
	VU->VIOldValue = VU->VI[reg].US[0];
#endif
}

/******************************/
/*   VU Upper instructions    */
/******************************/
#ifndef INT_VUDOUBLEHACK
static float vuDouble(u32 f)
{
	switch (f & 0x7f800000u)
	{
		case 0x0:
			f &= 0x80000000u;
			return *(float*)&f;
			break;
		case 0x7f800000:
			if (CHECK_VU_OVERFLOW(0))
			{
				u32 d = (f & 0x80000000u) | 0x7f7fffffu;
				return *(float*)&d;
			}
			break;
		default:
			break;
	}
	return *(float*)&f;
}
#else
static PCSX2_FORCE_INLINE float vuDouble(u32 f)
{
	return *(float*)&f;
}
#endif

static PCSX2_FORCE_INLINE float vuADD_TriAceHack(u32 a, u32 b)
{
	// On VU0 TriAce Games use ADDi and expects these bit-perfect results:
	//if (a == 0xb3e2a619 && b == 0x42546666) return vuDouble(0x42546666);
	//if (a == 0x8b5b19e9 && b == 0xc7f079b3) return vuDouble(0xc7f079b3);
	//if (a == 0x4b1ed4a8 && b == 0x43a02666) return vuDouble(0x4b1ed5e7);
	//if (a == 0x7d1ca47b && b == 0x42f23333) return vuDouble(0x7d1ca47b);

	// In the 3rd case, some other rounding error is giving us incorrect
	// operands ('a' is wrong); and therefor an incorrect result.
	// We're getting:        0x4b1ed4a8 + 0x43a02666 = 0x4b1ed5e8
	// We should be getting: 0x4b1ed4a7 + 0x43a02666 = 0x4b1ed5e7
	// microVU gets the correct operands and result. The interps likely
	// don't get it due to rounding towards nearest in other calculations.

	// microVU uses something like this to get TriAce games working,
	// but VU interpreters don't seem to need it currently:

	// Update Sept 2021, now the interpreters don't suck, they do - Refraction
	s32 const aExp = static_cast<s32>((a >> 23u) & 0xffu);
	s32 const bExp = static_cast<s32>((b >> 23u) & 0xffu);
	if (aExp - bExp >= 25)
	{
		b &= 0x80000000;
	}
	if (aExp - bExp <= -25)
	{
		a &= 0x80000000;
	}
	float const ret = vuDouble(a) + vuDouble(b);
	//DevCon.WriteLn("aExp = %d, bExp = %d", aExp, bExp);
	//DevCon.WriteLn("0x%08x + 0x%08x = 0x%08x", a, b, (u32&)ret);
	//DevCon.WriteLn("%f + %f = %f", vuDouble(a), vuDouble(b), ret);
	return ret;
}

template <u32 (*Fn)(u32)>
void PCSX2_FORCE_INLINE applyUnaryFunction(VURegs* VU)
{
	if (_Ft_ == 0)
	{
		return;
	}

	if (VU_X)
	{
		VU->VF[_Ft_].i.x = Fn(VU->VF[_Fs_].i.x);
	}
	if (VU_Y)
	{
		VU->VF[_Ft_].i.y = Fn(VU->VF[_Fs_].i.y);
	}
	if (VU_Z)
	{
		VU->VF[_Ft_].i.z = Fn(VU->VF[_Fs_].i.z);
	}
	if (VU_W)
	{
		VU->VF[_Ft_].i.w = Fn(VU->VF[_Fs_].i.w);
	}
}

u32 PCSX2_FORCE_INLINE vuOpABS(u32 fs)
{
	return fs & 0x7fffffffu;
}

void PCSX2_FORCE_INLINE vuABS(VURegs* VU)
{
	return applyUnaryFunction<vuOpABS>(VU);
}

enum class MACOpDst : u8
{
	Fd,
	Acc
};

template <MACOpDst Dst>
static PCSX2_FORCE_INLINE VECTOR* vuGetDst(VURegs* VU)
{
	if (Dst == MACOpDst::Acc)
	{
		return &VU->ACC;
	}
	else if (_Fd_ == 0)
	{
		return &RDzero;
	}
	else
	{
		return &VU->VF[_Fd_];
	}
}

template <float (*Fn)(u32, u32), MACOpDst Dst>
static PCSX2_FORCE_INLINE void applyBinaryMACOp(VURegs* VU)
{
	VECTOR* dst = vuGetDst<Dst>(VU);
	if (VU_X)
	{
		dst->i.x = VU_MACx_UPDATE(VU, Fn(VU->VF[_Fs_].i.x, VU->VF[_Ft_].i.x));
	}
	else
	{
		VU_MACx_CLEAR(VU);
	}
	if (VU_Y)
	{
		dst->i.y = VU_MACy_UPDATE(VU, Fn(VU->VF[_Fs_].i.y, VU->VF[_Ft_].i.y));
	}
	else
	{
		VU_MACy_CLEAR(VU);
	}
	if (VU_Z)
	{
		dst->i.z = VU_MACz_UPDATE(VU, Fn(VU->VF[_Fs_].i.z, VU->VF[_Ft_].i.z));
	}
	else
	{
		VU_MACz_CLEAR(VU);
	}
	if (VU_W)
	{
		dst->i.w = VU_MACw_UPDATE(VU, Fn(VU->VF[_Fs_].i.w, VU->VF[_Ft_].i.w));
	}
	else
	{
		VU_MACw_CLEAR(VU);
	}
	VU_STAT_UPDATE(VU);
}

template <float (*Fn)(u32, u32), MACOpDst Dst>
static PCSX2_FORCE_INLINE void applyBinaryMACOpBroadcast(VURegs* VU, u32 bc)
{
	VECTOR* dst = vuGetDst<Dst>(VU);
	if (VU_X)
	{
		dst->i.x = VU_MACx_UPDATE(VU, Fn(VU->VF[_Fs_].i.x, bc));
	}
	else
	{
		VU_MACx_CLEAR(VU);
	}
	if (VU_Y)
	{
		dst->i.y = VU_MACy_UPDATE(VU, Fn(VU->VF[_Fs_].i.y, bc));
	}
	else
	{
		VU_MACy_CLEAR(VU);
	}
	if (VU_Z)
	{
		dst->i.z = VU_MACz_UPDATE(VU, Fn(VU->VF[_Fs_].i.z, bc));
	}
	else
	{
		VU_MACz_CLEAR(VU);
	}
	if (VU_W)
	{
		dst->i.w = VU_MACw_UPDATE(VU, Fn(VU->VF[_Fs_].i.w, bc));
	}
	else
	{
		VU_MACw_CLEAR(VU);
	}
	VU_STAT_UPDATE(VU);
}

static PCSX2_FORCE_INLINE float vuOpADD(u32 fs, u32 ft)
{
	return vuDouble(fs) + vuDouble(ft);
}

static PCSX2_FORCE_INLINE void vuADD(VURegs* VU)
{
	applyBinaryMACOp<vuOpADD, MACOpDst::Fd>(VU);
}

static PCSX2_FORCE_INLINE void vuADDbc(VURegs* VU, u32 bc)
{
	applyBinaryMACOpBroadcast<vuOpADD, MACOpDst::Fd>(VU, bc);
}

static PCSX2_FORCE_INLINE void vuADDbc_addsubhack(VURegs* VU, u32 bc)
{
	if (CHECK_VUADDSUBHACK)
	{
		applyBinaryMACOpBroadcast<vuADD_TriAceHack, MACOpDst::Fd>(VU, bc);
	}
	else
	{
		applyBinaryMACOpBroadcast<vuOpADD, MACOpDst::Fd>(VU, bc);
	}
}

static PCSX2_FORCE_INLINE void vuADDi(VURegs* VU)
{
	vuADDbc_addsubhack(VU, VU->VI[REG_I].UL);
}

static PCSX2_FORCE_INLINE void vuADDq(VURegs* VU) { vuADDbc(VU, VU->VI[REG_Q].UL); }
static PCSX2_FORCE_INLINE void vuADDx(VURegs* VU) { vuADDbc(VU, VU->VF[_Ft_].i.x); }
static PCSX2_FORCE_INLINE void vuADDy(VURegs* VU) { vuADDbc(VU, VU->VF[_Ft_].i.y); }
static PCSX2_FORCE_INLINE void vuADDz(VURegs* VU) { vuADDbc(VU, VU->VF[_Ft_].i.z); }
static PCSX2_FORCE_INLINE void vuADDw(VURegs* VU) { vuADDbc(VU, VU->VF[_Ft_].i.w); }

static PCSX2_FORCE_INLINE void vuADDA(VURegs* VU)
{
	applyBinaryMACOp<vuOpADD, MACOpDst::Acc>(VU);
}

static PCSX2_FORCE_INLINE void vuADDAbc(VURegs* VU, u32 bc)
{
	applyBinaryMACOpBroadcast<vuOpADD, MACOpDst::Acc>(VU, bc);
}

static PCSX2_FORCE_INLINE void vuADDAi(VURegs* VU) { vuADDAbc(VU, VU->VI[REG_I].UL); }
static PCSX2_FORCE_INLINE void vuADDAq(VURegs* VU) { vuADDAbc(VU, VU->VI[REG_Q].UL); }
static PCSX2_FORCE_INLINE void vuADDAx(VURegs* VU) { vuADDAbc(VU, VU->VF[_Ft_].i.x); }
static PCSX2_FORCE_INLINE void vuADDAy(VURegs* VU) { vuADDAbc(VU, VU->VF[_Ft_].i.y); }
static PCSX2_FORCE_INLINE void vuADDAz(VURegs* VU) { vuADDAbc(VU, VU->VF[_Ft_].i.z); }
static PCSX2_FORCE_INLINE void vuADDAw(VURegs* VU) { vuADDAbc(VU, VU->VF[_Ft_].i.w); }

static PCSX2_FORCE_INLINE float vuOpSUB(u32 fs, u32 ft)
{
	return vuDouble(fs) - vuDouble(ft);
}

static PCSX2_FORCE_INLINE void vuSUB(VURegs* VU)
{
	applyBinaryMACOp<vuOpSUB, MACOpDst::Fd>(VU);
}

static PCSX2_FORCE_INLINE void vuSUBbc(VURegs* VU, u32 bc)
{
	applyBinaryMACOpBroadcast<vuOpSUB, MACOpDst::Fd>(VU, bc);
}

static PCSX2_FORCE_INLINE void vuSUBi(VURegs* VU) { vuSUBbc(VU, VU->VI[REG_I].UL); }
static PCSX2_FORCE_INLINE void vuSUBq(VURegs* VU) { vuSUBbc(VU, VU->VI[REG_Q].UL); }
static PCSX2_FORCE_INLINE void vuSUBx(VURegs* VU) { vuSUBbc(VU, VU->VF[_Ft_].i.x); }
static PCSX2_FORCE_INLINE void vuSUBy(VURegs* VU) { vuSUBbc(VU, VU->VF[_Ft_].i.y); }
static PCSX2_FORCE_INLINE void vuSUBz(VURegs* VU) { vuSUBbc(VU, VU->VF[_Ft_].i.z); }
static PCSX2_FORCE_INLINE void vuSUBw(VURegs* VU) { vuSUBbc(VU, VU->VF[_Ft_].i.w); }

static PCSX2_FORCE_INLINE void vuSUBA(VURegs* VU)
{
	applyBinaryMACOp<vuOpSUB, MACOpDst::Acc>(VU);
}

static PCSX2_FORCE_INLINE void vuSUBAbc(VURegs* VU, u32 bc)
{
	applyBinaryMACOpBroadcast<vuOpSUB, MACOpDst::Acc>(VU, bc);
}

static PCSX2_FORCE_INLINE void vuSUBAi(VURegs* VU) { vuSUBAbc(VU, VU->VI[REG_I].UL); }
static PCSX2_FORCE_INLINE void vuSUBAq(VURegs* VU) { vuSUBAbc(VU, VU->VI[REG_Q].UL); }
static PCSX2_FORCE_INLINE void vuSUBAx(VURegs* VU) { vuSUBAbc(VU, VU->VF[_Ft_].i.x); }
static PCSX2_FORCE_INLINE void vuSUBAy(VURegs* VU) { vuSUBAbc(VU, VU->VF[_Ft_].i.y); }
static PCSX2_FORCE_INLINE void vuSUBAz(VURegs* VU) { vuSUBAbc(VU, VU->VF[_Ft_].i.z); }
static PCSX2_FORCE_INLINE void vuSUBAw(VURegs* VU) { vuSUBAbc(VU, VU->VF[_Ft_].i.w); }

static PCSX2_FORCE_INLINE float vuOpMUL(u32 fs, u32 ft)
{
	return vuDouble(fs) * vuDouble(ft);
}

static PCSX2_FORCE_INLINE void vuMUL(VURegs* VU)
{
	applyBinaryMACOp<vuOpMUL, MACOpDst::Fd>(VU);
}

static PCSX2_FORCE_INLINE void vuMULbc(VURegs* VU, u32 bc)
{
	applyBinaryMACOpBroadcast<vuOpMUL, MACOpDst::Fd>(VU, bc);
}

static PCSX2_FORCE_INLINE void vuMULi(VURegs* VU) { vuMULbc(VU, VU->VI[REG_I].UL); }
static PCSX2_FORCE_INLINE void vuMULq(VURegs* VU) { vuMULbc(VU, VU->VI[REG_Q].UL); }
static PCSX2_FORCE_INLINE void vuMULx(VURegs* VU) { vuMULbc(VU, VU->VF[_Ft_].i.x); }
static PCSX2_FORCE_INLINE void vuMULy(VURegs* VU) { vuMULbc(VU, VU->VF[_Ft_].i.y); }
static PCSX2_FORCE_INLINE void vuMULz(VURegs* VU) { vuMULbc(VU, VU->VF[_Ft_].i.z); }
static PCSX2_FORCE_INLINE void vuMULw(VURegs* VU) { vuMULbc(VU, VU->VF[_Ft_].i.w); }


static PCSX2_FORCE_INLINE void vuMULA(VURegs* VU)
{
	applyBinaryMACOp<vuOpMUL, MACOpDst::Acc>(VU);
}

static PCSX2_FORCE_INLINE void vuMULAbc(VURegs* VU, u32 bc)
{
	applyBinaryMACOpBroadcast<vuOpMUL, MACOpDst::Acc>(VU, bc);
}

static PCSX2_FORCE_INLINE void vuMULAi(VURegs* VU) { vuMULAbc(VU, VU->VI[REG_I].UL); }
static PCSX2_FORCE_INLINE void vuMULAq(VURegs* VU) { vuMULAbc(VU, VU->VI[REG_Q].UL); }
static PCSX2_FORCE_INLINE void vuMULAx(VURegs* VU) { vuMULAbc(VU, VU->VF[_Ft_].i.x); }
static PCSX2_FORCE_INLINE void vuMULAy(VURegs* VU) { vuMULAbc(VU, VU->VF[_Ft_].i.y); }
static PCSX2_FORCE_INLINE void vuMULAz(VURegs* VU) { vuMULAbc(VU, VU->VF[_Ft_].i.z); }
static PCSX2_FORCE_INLINE void vuMULAw(VURegs* VU) { vuMULAbc(VU, VU->VF[_Ft_].i.w); }

template <float (*Fn)(u32, u32, u32), MACOpDst Dst>
static PCSX2_FORCE_INLINE void applyTernaryMACOp(VURegs* VU)
{
	VECTOR* dst = vuGetDst<Dst>(VU);
	if (VU_X)
	{
		dst->i.x = VU_MACx_UPDATE(VU, Fn(VU->ACC.i.x, VU->VF[_Fs_].i.x, VU->VF[_Ft_].i.x));
	}
	else
	{
		VU_MACx_CLEAR(VU);
	}
	if (VU_Y)
	{
		dst->i.y = VU_MACy_UPDATE(VU, Fn(VU->ACC.i.y, VU->VF[_Fs_].i.y, VU->VF[_Ft_].i.y));
	}
	else
	{
		VU_MACy_CLEAR(VU);
	}
	if (VU_Z)
	{
		dst->i.z = VU_MACz_UPDATE(VU, Fn(VU->ACC.i.z, VU->VF[_Fs_].i.z, VU->VF[_Ft_].i.z));
	}
	else
	{
		VU_MACz_CLEAR(VU);
	}
	if (VU_W)
	{
		dst->i.w = VU_MACw_UPDATE(VU, Fn(VU->ACC.i.w, VU->VF[_Fs_].i.w, VU->VF[_Ft_].i.w));
	}
	else
	{
		VU_MACw_CLEAR(VU);
	}
	VU_STAT_UPDATE(VU);
}

template <float (*Fn)(u32, u32, u32), MACOpDst Dst>
static PCSX2_FORCE_INLINE void applyTernaryMACOpBroadcast(VURegs* VU, u32 bc)
{
	VECTOR* dst = vuGetDst<Dst>(VU);
	if (VU_X)
	{
		dst->i.x = VU_MACx_UPDATE(VU, Fn(VU->ACC.i.x, VU->VF[_Fs_].i.x, bc));
	}
	else
	{
		VU_MACx_CLEAR(VU);
	}
	if (VU_Y)
	{
		dst->i.y = VU_MACy_UPDATE(VU, Fn(VU->ACC.i.y, VU->VF[_Fs_].i.y, bc));
	}
	else
	{
		VU_MACy_CLEAR(VU);
	}
	if (VU_Z)
	{
		dst->i.z = VU_MACz_UPDATE(VU, Fn(VU->ACC.i.z, VU->VF[_Fs_].i.z, bc));
	}
	else
	{
		VU_MACz_CLEAR(VU);
	}
	if (VU_W)
	{
		dst->i.w = VU_MACw_UPDATE(VU, Fn(VU->ACC.i.w, VU->VF[_Fs_].i.w, bc));
	}
	else
	{
		VU_MACw_CLEAR(VU);
	}
	VU_STAT_UPDATE(VU);
}

static PCSX2_FORCE_INLINE float vuOpMADD(u32 acc, u32 fs, u32 ft)
{
	return vuDouble(acc) + vuDouble(fs) * vuDouble(ft);
}

static PCSX2_FORCE_INLINE void vuMADD(VURegs* VU)
{
	applyTernaryMACOp<vuOpMADD, MACOpDst::Fd>(VU);
}

static PCSX2_FORCE_INLINE void vuMADDbc(VURegs* VU, u32 bc)
{
	applyTernaryMACOpBroadcast<vuOpMADD, MACOpDst::Fd>(VU, bc);
}

static PCSX2_FORCE_INLINE void vuMADDi(VURegs* VU) { vuMADDbc(VU, VU->VI[REG_I].UL); }
static PCSX2_FORCE_INLINE void vuMADDq(VURegs* VU) { vuMADDbc(VU, VU->VI[REG_Q].UL); }
static PCSX2_FORCE_INLINE void vuMADDx(VURegs* VU) { vuMADDbc(VU, VU->VF[_Ft_].i.x); }
static PCSX2_FORCE_INLINE void vuMADDy(VURegs* VU) { vuMADDbc(VU, VU->VF[_Ft_].i.y); }
static PCSX2_FORCE_INLINE void vuMADDz(VURegs* VU) { vuMADDbc(VU, VU->VF[_Ft_].i.z); }
static PCSX2_FORCE_INLINE void vuMADDw(VURegs* VU) { vuMADDbc(VU, VU->VF[_Ft_].i.w); }

static PCSX2_FORCE_INLINE void vuMADDA(VURegs* VU)
{
	applyTernaryMACOp<vuOpMADD, MACOpDst::Acc>(VU);
}

static PCSX2_FORCE_INLINE void vuMADDAbc(VURegs* VU, u32 bc)
{
	applyTernaryMACOpBroadcast<vuOpMADD, MACOpDst::Acc>(VU, bc);
}

static PCSX2_FORCE_INLINE void vuMADDAi(VURegs* VU) { vuMADDAbc(VU, VU->VI[REG_I].UL); }
static PCSX2_FORCE_INLINE void vuMADDAq(VURegs* VU) { vuMADDAbc(VU, VU->VI[REG_Q].UL); }
static PCSX2_FORCE_INLINE void vuMADDAx(VURegs* VU) { vuMADDAbc(VU, VU->VF[_Ft_].i.x); }
static PCSX2_FORCE_INLINE void vuMADDAy(VURegs* VU) { vuMADDAbc(VU, VU->VF[_Ft_].i.y); }
static PCSX2_FORCE_INLINE void vuMADDAz(VURegs* VU) { vuMADDAbc(VU, VU->VF[_Ft_].i.z); }
static PCSX2_FORCE_INLINE void vuMADDAw(VURegs* VU) { vuMADDAbc(VU, VU->VF[_Ft_].i.w); }

static PCSX2_FORCE_INLINE float vuOpMSUB(u32 acc, u32 fs, u32 ft)
{
	return vuDouble(acc) - vuDouble(fs) * vuDouble(ft);
}

static PCSX2_FORCE_INLINE void vuMSUB(VURegs* VU)
{
	applyTernaryMACOp<vuOpMSUB, MACOpDst::Fd>(VU);
}

static PCSX2_FORCE_INLINE void vuMSUBbc(VURegs* VU, u32 bc)
{
	applyTernaryMACOpBroadcast<vuOpMSUB, MACOpDst::Fd>(VU, bc);
}

static PCSX2_FORCE_INLINE void vuMSUBi(VURegs* VU) { vuMSUBbc(VU, VU->VI[REG_I].UL); }
static PCSX2_FORCE_INLINE void vuMSUBq(VURegs* VU) { vuMSUBbc(VU, VU->VI[REG_Q].UL); }
static PCSX2_FORCE_INLINE void vuMSUBx(VURegs* VU) { vuMSUBbc(VU, VU->VF[_Ft_].i.x); }
static PCSX2_FORCE_INLINE void vuMSUBy(VURegs* VU) { vuMSUBbc(VU, VU->VF[_Ft_].i.y); }
static PCSX2_FORCE_INLINE void vuMSUBz(VURegs* VU) { vuMSUBbc(VU, VU->VF[_Ft_].i.z); }
static PCSX2_FORCE_INLINE void vuMSUBw(VURegs* VU) { vuMSUBbc(VU, VU->VF[_Ft_].i.w); }

static PCSX2_FORCE_INLINE void vuMSUBA(VURegs* VU)
{
	applyTernaryMACOp<vuOpMSUB, MACOpDst::Acc>(VU);
}

static PCSX2_FORCE_INLINE void vuMSUBAbc(VURegs* VU, u32 bc)
{
	applyTernaryMACOpBroadcast<vuOpMSUB, MACOpDst::Acc>(VU, bc);
}

static PCSX2_FORCE_INLINE void vuMSUBAi(VURegs* VU) { vuMSUBAbc(VU, VU->VI[REG_I].UL); }
static PCSX2_FORCE_INLINE void vuMSUBAq(VURegs* VU) { vuMSUBAbc(VU, VU->VI[REG_Q].UL); }
static PCSX2_FORCE_INLINE void vuMSUBAx(VURegs* VU) { vuMSUBAbc(VU, VU->VF[_Ft_].i.x); }
static PCSX2_FORCE_INLINE void vuMSUBAy(VURegs* VU) { vuMSUBAbc(VU, VU->VF[_Ft_].i.y); }
static PCSX2_FORCE_INLINE void vuMSUBAz(VURegs* VU) { vuMSUBAbc(VU, VU->VF[_Ft_].i.z); }
static PCSX2_FORCE_INLINE void vuMSUBAw(VURegs* VU) { vuMSUBAbc(VU, VU->VF[_Ft_].i.w); }

// The functions below are floating point semantics min/max on integer representations to get
// the effect of a floating point min/max without issues with denormal and special numbers.

static PCSX2_FORCE_INLINE u32 fp_max(u32 a, u32 b)
{
	const s32 signedA = std::bit_cast<s32>(a);
	const s32 signedB = std::bit_cast<s32>(b);
	return std::bit_cast<u32>((signedA < 0 && signedB < 0) ? std::min(signedA, signedB) : std::max(signedA, signedB));
}

static PCSX2_FORCE_INLINE u32 fp_min(u32 a, u32 b)
{
	const s32 signedA = std::bit_cast<s32>(a);
	const s32 signedB = std::bit_cast<s32>(b);
	return std::bit_cast<u32>((signedA < 0 && signedB < 0) ? std::max(signedA, signedB) : std::min(signedA, signedB));
}

template <u32 (*Fn)(u32, u32)>
static PCSX2_FORCE_INLINE void applyMinMax(VURegs* VU)
{
	if (_Fd_ == 0)
	{
		return;
	}

	if (VU_X)
	{
		VU->VF[_Fd_].i.x = Fn(VU->VF[_Fs_].i.x, VU->VF[_Ft_].i.x);
	}
	if (VU_Y)
	{
		VU->VF[_Fd_].i.y = Fn(VU->VF[_Fs_].i.y, VU->VF[_Ft_].i.y);
	}
	if (VU_Z)
	{
		VU->VF[_Fd_].i.z = Fn(VU->VF[_Fs_].i.z, VU->VF[_Ft_].i.z);
	}
	if (VU_W)
	{
		VU->VF[_Fd_].i.w = Fn(VU->VF[_Fs_].i.w, VU->VF[_Ft_].i.w);
	}
}

template <u32 (*Fn)(u32, u32)>
static PCSX2_FORCE_INLINE void applyMinMaxBroadcast(VURegs* VU, u32 bc)
{
	if (_Fd_ == 0)
	{
		return;
	}

	if (VU_X)
	{
		VU->VF[_Fd_].i.x = Fn(VU->VF[_Fs_].i.x, bc);
	}
	if (VU_Y)
	{
		VU->VF[_Fd_].i.y = Fn(VU->VF[_Fs_].i.y, bc);
	}
	if (VU_Z)
	{
		VU->VF[_Fd_].i.z = Fn(VU->VF[_Fs_].i.z, bc);
	}
	if (VU_W)
	{
		VU->VF[_Fd_].i.w = Fn(VU->VF[_Fs_].i.w, bc);
	}
}

static PCSX2_FORCE_INLINE void vuMAX(VURegs* VU)
{
	applyMinMax<fp_max>(VU);
}

static PCSX2_FORCE_INLINE void vuMAXi(VURegs* VU) { applyMinMaxBroadcast<fp_max>(VU, VU->VI[REG_I].UL); }
static PCSX2_FORCE_INLINE void vuMAXx(VURegs* VU) { applyMinMaxBroadcast<fp_max>(VU, VU->VF[_Ft_].i.x); }
static PCSX2_FORCE_INLINE void vuMAXy(VURegs* VU) { applyMinMaxBroadcast<fp_max>(VU, VU->VF[_Ft_].i.y); }
static PCSX2_FORCE_INLINE void vuMAXz(VURegs* VU) { applyMinMaxBroadcast<fp_max>(VU, VU->VF[_Ft_].i.z); }
static PCSX2_FORCE_INLINE void vuMAXw(VURegs* VU) { applyMinMaxBroadcast<fp_max>(VU, VU->VF[_Ft_].i.w); }

static PCSX2_FORCE_INLINE void vuMINI(VURegs* VU)
{
	applyMinMax<fp_min>(VU);
}

static PCSX2_FORCE_INLINE void vuMINIi(VURegs* VU) { applyMinMaxBroadcast<fp_min>(VU, VU->VI[REG_I].UL); }
static PCSX2_FORCE_INLINE void vuMINIx(VURegs* VU) { applyMinMaxBroadcast<fp_min>(VU, VU->VF[_Ft_].i.x); }
static PCSX2_FORCE_INLINE void vuMINIy(VURegs* VU) { applyMinMaxBroadcast<fp_min>(VU, VU->VF[_Ft_].i.y); }
static PCSX2_FORCE_INLINE void vuMINIz(VURegs* VU) { applyMinMaxBroadcast<fp_min>(VU, VU->VF[_Ft_].i.z); }
static PCSX2_FORCE_INLINE void vuMINIw(VURegs* VU) { applyMinMaxBroadcast<fp_min>(VU, VU->VF[_Ft_].i.w); }

static PCSX2_FORCE_INLINE void vuOPMULA(VURegs* VU)
{
	VU->ACC.i.x = VU_MACx_UPDATE(VU, vuDouble(VU->VF[_Fs_].i.y) * vuDouble(VU->VF[_Ft_].i.z));
	VU->ACC.i.y = VU_MACy_UPDATE(VU, vuDouble(VU->VF[_Fs_].i.z) * vuDouble(VU->VF[_Ft_].i.x));
	VU->ACC.i.z = VU_MACz_UPDATE(VU, vuDouble(VU->VF[_Fs_].i.x) * vuDouble(VU->VF[_Ft_].i.y));
	VU_STAT_UPDATE(VU);
}

static PCSX2_FORCE_INLINE void vuOPMSUB(VURegs* VU)
{
	VECTOR* dst;
	float ftx, fty, ftz;
	float fsx, fsy, fsz;
	if (_Fd_ == 0)
	{
		dst = &RDzero;
	}
	else
	{
		dst = &VU->VF[_Fd_];
	}

	ftx = vuDouble(VU->VF[_Ft_].i.x);
	fty = vuDouble(VU->VF[_Ft_].i.y);
	ftz = vuDouble(VU->VF[_Ft_].i.z);
	fsx = vuDouble(VU->VF[_Fs_].i.x);
	fsy = vuDouble(VU->VF[_Fs_].i.y);
	fsz = vuDouble(VU->VF[_Fs_].i.z);

	dst->i.x = VU_MACx_UPDATE(VU, vuDouble(VU->ACC.i.x) - fsy * ftz);
	dst->i.y = VU_MACy_UPDATE(VU, vuDouble(VU->ACC.i.y) - fsz * ftx);
	dst->i.z = VU_MACz_UPDATE(VU, vuDouble(VU->ACC.i.z) - fsx * fty);
	VU_STAT_UPDATE(VU);
}

static PCSX2_FORCE_INLINE void vuNOP(const VURegs* VU)
{
}

template <u32 Offset>
static PCSX2_FORCE_INLINE u32 floatToInt(u32 uvalue)
{
	float fvalue = std::bit_cast<float>(uvalue);
	if (Offset)
	{
		fvalue *= std::bit_cast<float>(0x3f800000 + (Offset << 23u));
	}
	uvalue = std::bit_cast<u32>(fvalue);

	if ((uvalue & 0x7f800000u) >= 0x4f000000)
	{
		return (uvalue & 0x80000000u) ? 0x80000000 : 0x7fffffff;
	}
	else
	{
		return static_cast<u32>(static_cast<s32>(fvalue));
	}
}

static PCSX2_FORCE_INLINE void vuFTOI0(VURegs* VU) { applyUnaryFunction<floatToInt<0>>(VU); }
static PCSX2_FORCE_INLINE void vuFTOI4(VURegs* VU) { applyUnaryFunction<floatToInt<4>>(VU); }
static PCSX2_FORCE_INLINE void vuFTOI12(VURegs* VU) { applyUnaryFunction<floatToInt<12>>(VU); }
static PCSX2_FORCE_INLINE void vuFTOI15(VURegs* VU) { applyUnaryFunction<floatToInt<15>>(VU); }

template <u32 Offset>
static PCSX2_FORCE_INLINE u32 intToFloat(u32 uvalue)
{
	float fvalue = static_cast<float>(static_cast<s32>(uvalue));
	if (Offset)
	{
		fvalue *= std::bit_cast<float>(0x3f800000 - (Offset << 23u));
	}
	return std::bit_cast<u32>(fvalue);
}

static PCSX2_FORCE_INLINE void vuITOF0(VURegs* VU) { applyUnaryFunction<intToFloat<0>>(VU); }
static PCSX2_FORCE_INLINE void vuITOF4(VURegs* VU) { applyUnaryFunction<intToFloat<4>>(VU); }
static PCSX2_FORCE_INLINE void vuITOF12(VURegs* VU) { applyUnaryFunction<intToFloat<12>>(VU); }
static PCSX2_FORCE_INLINE void vuITOF15(VURegs* VU) { applyUnaryFunction<intToFloat<15>>(VU); }

static PCSX2_FORCE_INLINE void vuCLIP(VURegs* VU)
{
	const u32 bits = VU->VF[_Ft_].i.w;
	// If denormal, set to the highest possible denormal value so only non-denormals compare higher
	const s32 value = static_cast<s32>((bits & 0x7f800000u) ? bits & 0x7fffffffu : 0x007fffffu);
	const u32 pos = 0x00000000;
	const u32 neg = 0x80000000;

	VU->clipflag <<= 6u;
	if (static_cast<s32>(VU->VF[_Fs_].i.x ^ pos) > value)
	{
		VU->clipflag |= 0x01u;
	}
	if (static_cast<s32>(VU->VF[_Fs_].i.x ^ neg) > value)
	{
		VU->clipflag |= 0x02u;
	}
	if (static_cast<s32>(VU->VF[_Fs_].i.y ^ pos) > value)
	{
		VU->clipflag |= 0x04u;
	}
	if (static_cast<s32>(VU->VF[_Fs_].i.y ^ neg) > value)
	{
		VU->clipflag |= 0x08u;
	}
	if (static_cast<s32>(VU->VF[_Fs_].i.z ^ pos) > value)
	{
		VU->clipflag |= 0x10u;
	}
	if (static_cast<s32>(VU->VF[_Fs_].i.z ^ neg) > value)
	{
		VU->clipflag |= 0x20u;
	}
	VU->clipflag = VU->clipflag & 0xFFFFFFu;
}

/******************************/
/*   VU Lower instructions    */
/******************************/

static PCSX2_FORCE_INLINE void vuDIV(VURegs* VU)
{
	float const ft = vuDouble(VU->VF[_Ft_].UL[VU_FTF]);
	float const fs = vuDouble(VU->VF[_Fs_].UL[_Fsf_]);

	VU->statusflag &= ~0x30u;

	if (ft == 0.0)
	{
		if (fs == 0.0)
		{
			VU->statusflag |= 0x10u;
		}
		else
		{
			VU->statusflag |= 0x20u;
		}

		if ((VU->VF[_Ft_].UL[VU_FTF] & 0x80000000u) ^
			(VU->VF[_Fs_].UL[_Fsf_] & 0x80000000u))
		{
			VU->q.UL = 0xFF7FFFFF;
		}
		else
		{
			VU->q.UL = 0x7F7FFFFF;
		}
	}
	else
	{
		VU->q.F = fs / ft;
		VU->q.F = vuDouble(VU->q.UL);
	}
}

static PCSX2_FORCE_INLINE void vuSQRT(VURegs* VU)
{
	float const ft = vuDouble(VU->VF[_Ft_].UL[VU_FTF]);

	VU->statusflag &= ~0x30u;

	if (ft < 0.0)
	{
		VU->statusflag |= 0x10u;
	}
	VU->q.F = sqrt(fabs(ft));
	VU->q.F = vuDouble(VU->q.UL);
}

static PCSX2_FORCE_INLINE void vuRSQRT(VURegs* VU)
{
	float const ft = vuDouble(VU->VF[_Ft_].UL[VU_FTF]);
	float const fs = vuDouble(VU->VF[_Fs_].UL[_Fsf_]);
	float temp;

	VU->statusflag &= ~0x30u;

	if (ft == 0.0)
	{
		VU->statusflag |= 0x20u;

		if (fs != 0)
		{
			if ((VU->VF[_Ft_].UL[VU_FTF] & 0x80000000u) ^
				(VU->VF[_Fs_].UL[_Fsf_] & 0x80000000u))
			{
				VU->q.UL = 0xFF7FFFFF;
			}
			else
			{
				VU->q.UL = 0x7F7FFFFF;
			}
		}
		else
		{
			if ((VU->VF[_Ft_].UL[VU_FTF] & 0x80000000u) ^
				(VU->VF[_Fs_].UL[_Fsf_] & 0x80000000u))
			{
				VU->q.UL = 0x80000000;
			}
			else
			{
				VU->q.UL = 0;
			}

			VU->statusflag |= 0x10u;
		}
	}
	else
	{
		if (ft < 0.0)
		{
			VU->statusflag |= 0x10u;
		}

		temp = sqrt(fabs(ft));
		VU->q.F = fs / temp;
		VU->q.F = vuDouble(VU->q.UL);
	}
}

static PCSX2_FORCE_INLINE void vuIADDI(VURegs* VU)
{
	const u32 bits = (VU->code >> 6u) & 0x1fu;
	const s32 imm = static_cast<s32>(bits & 0x0fu) - static_cast<s32>(bits & 0x10u);
	if (_It_ == 0)
	{
		return;
	}

	vuBackupVI(VU, _It_);

	VU->VI[_It_].US[0] = static_cast<u16>(VU->VI[_Is_].US[0] + imm);
}

static PCSX2_FORCE_INLINE void vuIADDIU(VURegs* VU)
{
	if (_It_ == 0)
	{
		return;
	}

	vuBackupVI(VU, _It_);

	VU->VI[_It_].US[0] = static_cast<u16>(VU->VI[_Is_].US[0] + (((VU->code >> 10u) & 0x7800u) | (VU->code & 0x7ffu)));
}

static PCSX2_FORCE_INLINE void vuIADD(VURegs* VU)
{
	if (_Id_ == 0)
	{
		return;
	}

	vuBackupVI(VU, _Id_);

	VU->VI[_Id_].US[0] = static_cast<u16>(VU->VI[_Is_].US[0] + VU->VI[_It_].US[0]);
}

static PCSX2_FORCE_INLINE void vuIAND(VURegs* VU)
{
	if (_Id_ == 0)
	{
		return;
	}

	vuBackupVI(VU, _Id_);

	VU->VI[_Id_].US[0] = VU->VI[_Is_].US[0] & VU->VI[_It_].US[0];
}

static PCSX2_FORCE_INLINE void vuIOR(VURegs* VU)
{
	if (_Id_ == 0)
	{
		return;
	}

	vuBackupVI(VU, _Id_);

	VU->VI[_Id_].US[0] = VU->VI[_Is_].US[0] | VU->VI[_It_].US[0];
}

static PCSX2_FORCE_INLINE void vuISUB(VURegs* VU)
{
	if (_Id_ == 0)
	{
		return;
	}

	vuBackupVI(VU, _Id_);

	VU->VI[_Id_].US[0] = static_cast<u16>(VU->VI[_Is_].US[0] - VU->VI[_It_].US[0]);
}

static PCSX2_FORCE_INLINE void vuISUBIU(VURegs* VU)
{
	if (_It_ == 0)
	{
		return;
	}

	vuBackupVI(VU, _It_);

	VU->VI[_It_].US[0] = static_cast<u16>(VU->VI[_Is_].US[0] - (((VU->code >> 10u) & 0x7800u) | (VU->code & 0x7ffu)));
}

static PCSX2_FORCE_INLINE void vuMOVE(VURegs* VU)
{
	if (_Ft_ == 0)
	{
		return;
	}

	if (VU_X)
	{
		VU->VF[_Ft_].UL[0] = VU->VF[_Fs_].UL[0];
	}
	if (VU_Y)
	{
		VU->VF[_Ft_].UL[1] = VU->VF[_Fs_].UL[1];
	}
	if (VU_Z)
	{
		VU->VF[_Ft_].UL[2] = VU->VF[_Fs_].UL[2];
	}
	if (VU_W)
	{
		VU->VF[_Ft_].UL[3] = VU->VF[_Fs_].UL[3];
	}
}

static PCSX2_FORCE_INLINE void vuMFIR(VURegs* VU)
{
	if (_Ft_ == 0)
	{
		return;
	}

	if (VU_X)
	{
		VU->VF[_Ft_].SL[0] = (s32)VU->VI[_Is_].SS[0];
	}
	if (VU_Y)
	{
		VU->VF[_Ft_].SL[1] = (s32)VU->VI[_Is_].SS[0];
	}
	if (VU_Z)
	{
		VU->VF[_Ft_].SL[2] = (s32)VU->VI[_Is_].SS[0];
	}
	if (VU_W)
	{
		VU->VF[_Ft_].SL[3] = (s32)VU->VI[_Is_].SS[0];
	}
}

static PCSX2_FORCE_INLINE void vuMTIR(VURegs* VU)
{
	if (_It_ == 0)
	{
		return;
	}

	vuBackupVI(VU, _It_);

	VU->VI[_It_].US[0] = *(u16*)&VU->VF[_Fs_].F[_Fsf_];
}

static PCSX2_FORCE_INLINE void vuMR32(VURegs* VU)
{
	u32 tx;
	if (_Ft_ == 0)
	{
		return;
	}

	tx = VU->VF[_Fs_].i.x;
	if (VU_X)
	{
		VU->VF[_Ft_].i.x = VU->VF[_Fs_].i.y;
	}
	if (VU_Y)
	{
		VU->VF[_Ft_].i.y = VU->VF[_Fs_].i.z;
	}
	if (VU_Z)
	{
		VU->VF[_Ft_].i.z = VU->VF[_Fs_].i.w;
	}
	if (VU_W)
	{
		VU->VF[_Ft_].i.w = tx;
	}
}

// --------------------------------------------------------------------------------------
//  Load / Store Instructions (VU Interpreter)
// --------------------------------------------------------------------------------------

PCSX2_FORCE_INLINE u32* GET_VU_MEM(const VURegs* VU, u32 addr) // non-static, also used by sVU for now.
{
	if (VU == &vuRegs[1])
	{
		return (u32*)(vuRegs[1].Mem + (addr & 0x3fffu));
	}
	else if (addr & 0x4000u)
	{
		return (u32*)((u8*)vuRegs[1].VF + (addr & 0x3ffu)); // get VF and VI regs (they're mapped to 0x4xx0 in VU0 mem!)
	}
	else
	{
		return (u32*)(vuRegs[0].Mem + (addr & 0xfffu)); // for addr 0x0000 to 0x4000 just wrap around
	}
}

static PCSX2_RELEASE_INLINE void vuLQ(VURegs* VU)
{
	if (_Ft_ == 0)
	{
		return;
	}

	s32 const imm = VU_IMM11;
	u16 const addr = static_cast<u16>((imm + VU->VI[_Is_].SS[0]) * 16);

	const u32* ptr = (u32*)GET_VU_MEM(VU, addr);
	if (VU_X)
	{
		VU->VF[_Ft_].UL[0] = ptr[0];
	}
	if (VU_Y)
	{
		VU->VF[_Ft_].UL[1] = ptr[1];
	}
	if (VU_Z)
	{
		VU->VF[_Ft_].UL[2] = ptr[2];
	}
	if (VU_W)
	{
		VU->VF[_Ft_].UL[3] = ptr[3];
	}
}

static PCSX2_RELEASE_INLINE void vuLQD(VURegs* VU)
{
	vuBackupVI(VU, _Is_);
	if (_Is_ != 0)
	{
		VU->VI[_Is_].US[0]--;
	}
	if (_Ft_ == 0)
	{
		return;
	}

	u32 const addr = (VU->VI[_Is_].US[0] * 16);
	const u32* ptr = (u32*)GET_VU_MEM(VU, addr);
	if (VU_X)
	{
		VU->VF[_Ft_].UL[0] = ptr[0];
	}
	if (VU_Y)
	{
		VU->VF[_Ft_].UL[1] = ptr[1];
	}
	if (VU_Z)
	{
		VU->VF[_Ft_].UL[2] = ptr[2];
	}
	if (VU_W)
	{
		VU->VF[_Ft_].UL[3] = ptr[3];
	}
}

static PCSX2_RELEASE_INLINE void vuLQI(VURegs* VU)
{
	vuBackupVI(VU, _Is_);
	if (_Ft_)
	{
		u32 const addr = (VU->VI[_Is_].US[0] * 16);
		const u32* ptr = (u32*)GET_VU_MEM(VU, addr);
		if (VU_X)
		{
			VU->VF[_Ft_].UL[0] = ptr[0];
		}
		if (VU_Y)
		{
			VU->VF[_Ft_].UL[1] = ptr[1];
		}
		if (VU_Z)
		{
			VU->VF[_Ft_].UL[2] = ptr[2];
		}
		if (VU_W)
		{
			VU->VF[_Ft_].UL[3] = ptr[3];
		}
	}
	if (_Fs_ != 0)
	{
		VU->VI[_Is_].US[0]++;
	}
}

static PCSX2_RELEASE_INLINE void vuSQ(const VURegs* VU)
{
	s32 const imm = VU_IMM11;
	u16 const addr = static_cast<u16>((imm + VU->VI[_It_].SS[0]) * 16);
	u32* ptr = (u32*)GET_VU_MEM(VU, addr);
	if (VU_X)
	{
		ptr[0] = VU->VF[_Fs_].UL[0];
	}
	if (VU_Y)
	{
		ptr[1] = VU->VF[_Fs_].UL[1];
	}
	if (VU_Z)
	{
		ptr[2] = VU->VF[_Fs_].UL[2];
	}
	if (VU_W)
	{
		ptr[3] = VU->VF[_Fs_].UL[3];
	}
}

static PCSX2_RELEASE_INLINE void vuSQD(VURegs* VU)
{
	vuBackupVI(VU, _It_);
	if (_Ft_ != 0)
	{
		VU->VI[_It_].US[0]--;
	}
	u32 const addr = (VU->VI[_It_].US[0] * 16);
	u32* ptr = (u32*)GET_VU_MEM(VU, addr);
	if (VU_X)
	{
		ptr[0] = VU->VF[_Fs_].UL[0];
	}
	if (VU_Y)
	{
		ptr[1] = VU->VF[_Fs_].UL[1];
	}
	if (VU_Z)
	{
		ptr[2] = VU->VF[_Fs_].UL[2];
	}
	if (VU_W)
	{
		ptr[3] = VU->VF[_Fs_].UL[3];
	}
}

static PCSX2_RELEASE_INLINE void vuSQI(VURegs* VU)
{
	vuBackupVI(VU, _It_);
	u32 const addr = (VU->VI[_It_].US[0] * 16);
	u32* ptr = (u32*)GET_VU_MEM(VU, addr);
	if (VU_X)
	{
		ptr[0] = VU->VF[_Fs_].UL[0];
	}
	if (VU_Y)
	{
		ptr[1] = VU->VF[_Fs_].UL[1];
	}
	if (VU_Z)
	{
		ptr[2] = VU->VF[_Fs_].UL[2];
	}
	if (VU_W)
	{
		ptr[3] = VU->VF[_Fs_].UL[3];
	}
	if (_Ft_ != 0)
	{
		VU->VI[_It_].US[0]++;
	}
}

static PCSX2_RELEASE_INLINE void vuILW(VURegs* VU)
{
	if (_It_ == 0)
	{
		return;
	}

	s32 const imm = VU_IMM11;
	u16 const addr = static_cast<u16>((imm + VU->VI[_Is_].SS[0]) * 16);
	const u16* ptr = (u16*)GET_VU_MEM(VU, addr);

	if (VU_X)
	{
		VU->VI[_It_].US[0] = ptr[0];
	}
	if (VU_Y)
	{
		VU->VI[_It_].US[0] = ptr[2];
	}
	if (VU_Z)
	{
		VU->VI[_It_].US[0] = ptr[4];
	}
	if (VU_W)
	{
		VU->VI[_It_].US[0] = ptr[6];
	}
}

static PCSX2_FORCE_INLINE void vuISW(const VURegs* VU)
{
	s32 const imm = VU_IMM11;
	u16 const addr = static_cast<u16>((imm + VU->VI[_Is_].SS[0]) * 16);
	u16* ptr = (u16*)GET_VU_MEM(VU, addr);
	if (VU_X)
	{
		ptr[0] = VU->VI[_It_].US[0];
		ptr[1] = 0;
	}
	if (VU_Y)
	{
		ptr[2] = VU->VI[_It_].US[0];
		ptr[3] = 0;
	}
	if (VU_Z)
	{
		ptr[4] = VU->VI[_It_].US[0];
		ptr[5] = 0;
	}
	if (VU_W)
	{
		ptr[6] = VU->VI[_It_].US[0];
		ptr[7] = 0;
	}
}

static PCSX2_RELEASE_INLINE void vuILWR(VURegs* VU)
{
	if (_It_ == 0)
	{
		return;
	}

	u32 const addr = (VU->VI[_Is_].US[0] * 16);
	const u16* ptr = (u16*)GET_VU_MEM(VU, addr);

	if (VU_X)
	{
		VU->VI[_It_].US[0] = ptr[0];
	}
	if (VU_Y)
	{
		VU->VI[_It_].US[0] = ptr[2];
	}
	if (VU_Z)
	{
		VU->VI[_It_].US[0] = ptr[4];
	}
	if (VU_W)
	{
		VU->VI[_It_].US[0] = ptr[6];
	}
}

static PCSX2_RELEASE_INLINE void vuISWR(const VURegs* VU)
{
	u32 const addr = (VU->VI[_Is_].US[0] * 16);
	u16* ptr = (u16*)GET_VU_MEM(VU, addr);
	if (VU_X)
	{
		ptr[0] = VU->VI[_It_].US[0];
		ptr[1] = 0;
	}
	if (VU_Y)
	{
		ptr[2] = VU->VI[_It_].US[0];
		ptr[3] = 0;
	}
	if (VU_Z)
	{
		ptr[4] = VU->VI[_It_].US[0];
		ptr[5] = 0;
	}
	if (VU_W)
	{
		ptr[6] = VU->VI[_It_].US[0];
		ptr[7] = 0;
	}
}

/* code contributed by _Riff_

The following code implements a Galois form M-series LFSR that can be configured to have a width from 0 to 32.
A Galois field can be represented as G(X) = g_m * X^m + g_(m-1) * X^(m-1) + ... + g_1 * X^1 + g0.
A Galois form M-Series LFSR represents a Galois field where g0 = g_m = 1 and the generated set contains 2^M - 1 values.
In modulo-2 arithmetic, addition is replaced by XOR and multiplication is replaced by AND.
The code is written in such a way that the polynomial lsb (g0) should be set to 0 and g_m is not represented.
As an example for setting the polynomial variable correctly, the 23-bit M-series generating polynomial X^23+X^14
  would be specified as (1u << 14).
*/

// Unused
#if 0
//The two-tap 23 stage M-series polynomials are x23+x18 and x23+x14 ((1 << 18) and (1 << 14), respectively).
//The reverse sequences can be generated by x23+x(23-18) and x23+x(23-14) ((1 << 9) and (1 << 5), respectively)
static u32 poly = 1u << 5;

static PCSX2_RELEASE_INLINE void SetPoly(u32 newPoly)
{
	poly = poly & ~1;
}
#endif

static PCSX2_RELEASE_INLINE void AdvanceLFSR(VURegs* VU)
{
	// code from www.project-fao.org (which is no longer there)
	u32 const x = (VU->VI[REG_R].UL >> 4u) & 1u;
	u32 const y = (VU->VI[REG_R].UL >> 22u) & 1u;
	VU->VI[REG_R].UL <<= 1u;
	VU->VI[REG_R].UL ^= x ^ y;
	VU->VI[REG_R].UL = (VU->VI[REG_R].UL & 0x7fffffu) | 0x3f800000u;
}

static PCSX2_RELEASE_INLINE void vuRINIT(VURegs* VU)
{
	VU->VI[REG_R].UL = 0x3F800000u | (VU->VF[_Fs_].UL[_Fsf_] & 0x007FFFFFu);
}

static PCSX2_RELEASE_INLINE void vuRGET(VURegs* VU)
{
	if (_Ft_ == 0)
	{
		return;
	}

	if (VU_X)
	{
		VU->VF[_Ft_].UL[0] = VU->VI[REG_R].UL;
	}
	if (VU_Y)
	{
		VU->VF[_Ft_].UL[1] = VU->VI[REG_R].UL;
	}
	if (VU_Z)
	{
		VU->VF[_Ft_].UL[2] = VU->VI[REG_R].UL;
	}
	if (VU_W)
	{
		VU->VF[_Ft_].UL[3] = VU->VI[REG_R].UL;
	}
}

static PCSX2_RELEASE_INLINE void vuRNEXT(VURegs* VU)
{
	if (_Ft_ == 0)
	{
		return;
	}

	AdvanceLFSR(VU);
	if (VU_X)
	{
		VU->VF[_Ft_].UL[0] = VU->VI[REG_R].UL;
	}
	if (VU_Y)
	{
		VU->VF[_Ft_].UL[1] = VU->VI[REG_R].UL;
	}
	if (VU_Z)
	{
		VU->VF[_Ft_].UL[2] = VU->VI[REG_R].UL;
	}
	if (VU_W)
	{
		VU->VF[_Ft_].UL[3] = VU->VI[REG_R].UL;
	}
}

static PCSX2_RELEASE_INLINE void vuRXOR(VURegs* VU)
{
	VU->VI[REG_R].UL = 0x3F800000u | ((VU->VI[REG_R].UL ^ VU->VF[_Fs_].UL[_Fsf_]) & 0x007FFFFFu);
}

static PCSX2_RELEASE_INLINE void vuWAITQ(const VURegs* VU)
{
}

static PCSX2_RELEASE_INLINE void vuFSAND(VURegs* VU)
{
	u16 imm;

	imm = (((VU->code >> 21u) & 0x1u) << 11u) | (VU->code & 0x7ffu);
	if (_It_ == 0)
	{
		return;
	}

	VU->VI[_It_].US[0] = (VU->VI[REG_STATUS_FLAG].US[0] & 0xFFFu) & imm;
}

static PCSX2_RELEASE_INLINE void vuFSEQ(VURegs* VU)
{
	u16 imm;

	imm = (((VU->code >> 21u) & 0x1u) << 11u) | (VU->code & 0x7ffu);
	if (_It_ == 0)
	{
		return;
	}

	if ((VU->VI[REG_STATUS_FLAG].US[0] & 0xFFFu) == imm)
	{
		VU->VI[_It_].US[0] = 1;
	}
	else
	{
		VU->VI[_It_].US[0] = 0;
	}
}

static PCSX2_RELEASE_INLINE void vuFSOR(VURegs* VU)
{
	u16 imm;

	imm = (((VU->code >> 21u) & 0x1u) << 11u) | (VU->code & 0x7ffu);
	if (_It_ == 0)
	{
		return;
	}
	VU->VI[_It_].US[0] = (VU->VI[REG_STATUS_FLAG].US[0] & 0xFFFu) | imm;
}

static PCSX2_RELEASE_INLINE void vuFSSET(VURegs* VU)
{
	u16 imm = 0;

	imm = (((VU->code >> 21u) & 0x1u) << 11u) | (VU->code & 0x7FFu);
	VU->statusflag = (imm & 0xFC0u) | (VU->statusflag & 0x3Fu);
}

static PCSX2_RELEASE_INLINE void vuFMAND(VURegs* VU)
{
	if (_It_ == 0)
	{
		return;
	}

	VU->VI[_It_].US[0] = VU->VI[_Is_].US[0] & (VU->VI[REG_MAC_FLAG].UL & 0xFFFFu);
}

static PCSX2_FORCE_INLINE void vuFMEQ(VURegs* VU)
{
	if (_It_ == 0)
	{
		return;
	}

	if ((VU->VI[REG_MAC_FLAG].UL & 0xFFFFu) == VU->VI[_Is_].US[0])
	{
		VU->VI[_It_].US[0] = 1;
	}
	else
	{
		VU->VI[_It_].US[0] = 0;
	}
}

static PCSX2_FORCE_INLINE void vuFMOR(VURegs* VU)
{
	if (_It_ == 0)
	{
		return;
	}

	VU->VI[_It_].US[0] = (VU->VI[REG_MAC_FLAG].UL & 0xFFFFu) | VU->VI[_Is_].US[0];
}

static PCSX2_FORCE_INLINE void vuFCAND(VURegs* VU)
{
	if ((VU->VI[REG_CLIP_FLAG].UL & 0xFFFFFFu) & (VU->code & 0xFFFFFFu))
	{
		VU->VI[1].US[0] = 1;
	}
	else
	{
		VU->VI[1].US[0] = 0;
	}
}

static PCSX2_FORCE_INLINE void vuFCEQ(VURegs* VU)
{
	if ((VU->VI[REG_CLIP_FLAG].UL & 0xFFFFFFu) == (VU->code & 0xFFFFFFu))
	{
		VU->VI[1].US[0] = 1;
	}
	else
	{
		VU->VI[1].US[0] = 0;
	}
}

static PCSX2_FORCE_INLINE void vuFCOR(VURegs* VU)
{
	u32 const hold = (VU->VI[REG_CLIP_FLAG].UL & 0xFFFFFFu) | (VU->code & 0xFFFFFFu);
	if (hold == 0xFFFFFF)
	{
		VU->VI[1].US[0] = 1;
	}
	else
	{
		VU->VI[1].US[0] = 0;
	}
}

static PCSX2_FORCE_INLINE void vuFCSET(VURegs* VU)
{
	VU->clipflag = (u32)(VU->code & 0xFFFFFFu);
}

static PCSX2_FORCE_INLINE void vuFCGET(VURegs* VU)
{
	if (_It_ == 0)
	{
		return;
	}

	VU->VI[_It_].US[0] = VU->VI[REG_CLIP_FLAG].UL & 0x0FFFu;
}

static s32 vuBranchAddr(const VURegs* VU)
{
	s32 bpc = VU->VI[REG_TPC].SL + (VU_IMM11 * 8);
	bpc = static_cast<s32>(std::bit_cast<u32>(bpc) & ((VU == &VU1) ? 0x3fffu : 0x0fffu));
	return bpc;
}

static PCSX2_FORCE_INLINE void vuSetBranch(VURegs* VU, u32 bpc)
{
	if (VU->branch == 1)
	{
		//DevCon.Warning("Branch in Branch Delay slot!");
		VU->delaybranchpc = bpc;
		VU->takedelaybranch = true;
	}
	else
	{
		VU->branch = 2;
		VU->branchpc = bpc;
	}
}

static PCSX2_RELEASE_INLINE void vuIBEQ(VURegs* VU)
{
	s16 dest = std::bit_cast<s16>(VU->VI[_It_].US[0]);
	s16 src = std::bit_cast<s16>(VU->VI[_Is_].US[0]);
#ifdef VI_BACKUP
	if (VU->VIBackupCycles > 0)
	{
		if (VU->VIRegNumber == _It_)
		{
			dest = std::bit_cast<s16>(static_cast<u16>(VU->VIOldValue));
		}

		if (VU->VIRegNumber == _Is_)
		{
			src = std::bit_cast<s16>(static_cast<u16>(VU->VIOldValue));
		}
	}
#endif
	if (dest == src)
	{
		s32 const bpc = vuBranchAddr(VU);
		vuSetBranch(VU, bpc);
	}
}

static PCSX2_RELEASE_INLINE void vuIBGEZ(VURegs* VU)
{
	s16 src = std::bit_cast<s16>(VU->VI[_Is_].US[0]);
#ifdef VI_BACKUP
	if (VU->VIBackupCycles > 0)
	{
		if (VU->VIRegNumber == _Is_)
		{
			src = std::bit_cast<s16>(static_cast<u16>(VU->VIOldValue));
		}
	}
#endif
	if (src >= 0)
	{
		s32 const bpc = vuBranchAddr(VU);
		vuSetBranch(VU, bpc);
	}
}

static PCSX2_RELEASE_INLINE void vuIBGTZ(VURegs* VU)
{
	s16 src = std::bit_cast<s16>(VU->VI[_Is_].US[0]);
#ifdef VI_BACKUP
	if (VU->VIBackupCycles > 0)
	{
		if (VU->VIRegNumber == _Is_)
		{
			src = std::bit_cast<s16>(static_cast<u16>(VU->VIOldValue));
		}
	}
#endif

	if (src > 0)
	{
		s32 const bpc = vuBranchAddr(VU);
		vuSetBranch(VU, bpc);
	}
}

static PCSX2_RELEASE_INLINE void vuIBLEZ(VURegs* VU)
{
	s16 src = std::bit_cast<s16>(VU->VI[_Is_].US[0]);
#ifdef VI_BACKUP
	if (VU->VIBackupCycles > 0)
	{
		if (VU->VIRegNumber == _Is_)
		{
			src = std::bit_cast<s16>(static_cast<u16>(VU->VIOldValue));
		}
	}
#endif
	if (src <= 0)
	{
		s32 const bpc = vuBranchAddr(VU);
		vuSetBranch(VU, bpc);
	}
}

static PCSX2_RELEASE_INLINE void vuIBLTZ(VURegs* VU)
{
	s16 src = std::bit_cast<s16>(VU->VI[_Is_].US[0]);
#ifdef VI_BACKUP
	if (VU->VIBackupCycles > 0)
	{
		if (VU->VIRegNumber == _Is_)
		{
			src = std::bit_cast<s16>(static_cast<u16>(VU->VIOldValue));
		}
	}
#endif
	if (src < 0)
	{
		s32 const bpc = vuBranchAddr(VU);
		vuSetBranch(VU, bpc);
	}
}

static PCSX2_RELEASE_INLINE void vuIBNE(VURegs* VU)
{
	s16 dest = std::bit_cast<s16>(VU->VI[_It_].US[0]);
	s16 src = std::bit_cast<s16>(VU->VI[_Is_].US[0]);
#ifdef VI_BACKUP
	if (VU->VIBackupCycles > 0)
	{
		if (VU->VIRegNumber == _It_)
		{
			dest = std::bit_cast<s16>(static_cast<u16>(VU->VIOldValue));
		}

		if (VU->VIRegNumber == _Is_)
		{
			src = std::bit_cast<s16>(static_cast<u16>(VU->VIOldValue));
		}
	}
#endif
	if (dest != src)
	{
		s32 const bpc = vuBranchAddr(VU);
		vuSetBranch(VU, bpc);
	}
}

static PCSX2_RELEASE_INLINE void vuB(VURegs* VU)
{
	s32 const bpc = vuBranchAddr(VU);
	vuSetBranch(VU, bpc);
}

static PCSX2_RELEASE_INLINE void vuBAL(VURegs* VU)
{
	s32 const bpc = vuBranchAddr(VU);


	if (_It_)
	{
		//If we are in the branch delay slot, the instruction after the first
		//instruction in the first branches target becomes the linked reg.
		if (VU->branch == 1)
		{
			VU->VI[_It_].US[0] = (VU->branchpc + 8) / 8;
		}
		else
		{
			VU->VI[_It_].US[0] = (VU->VI[REG_TPC].UL + 8) / 8;
		}
	}

	vuSetBranch(VU, bpc);
}

static PCSX2_RELEASE_INLINE void vuJR(VURegs* VU)
{
	u32 const bpc = VU->VI[_Is_].US[0] * 8;
	vuSetBranch(VU, bpc);
}

//If this is in a branch delay, the jump isn't taken ( Evil Dead - Fistfull of Boomstick )
static PCSX2_RELEASE_INLINE void vuJALR(VURegs* VU)
{
	u32 const bpc = VU->VI[_Is_].US[0] * 8;

	if (_It_)
	{
		//If we are in the branch delay slot, the instruction after the first
		//instruction in the first branches target becomes the linked reg.
		if (VU->branch == 1)
		{
			VU->VI[_It_].US[0] = (VU->branchpc + 8) / 8;
		}
		else
		{
			VU->VI[_It_].US[0] = (VU->VI[REG_TPC].UL + 8) / 8;
		}
	}

	vuSetBranch(VU, bpc);
}

static PCSX2_RELEASE_INLINE void vuMFP(VURegs* VU)
{
	if (_Ft_ == 0)
	{
		return;
	}

	if (VU_X)
	{
		VU->VF[_Ft_].i.x = VU->VI[REG_P].UL;
	}
	if (VU_Y)
	{
		VU->VF[_Ft_].i.y = VU->VI[REG_P].UL;
	}
	if (VU_Z)
	{
		VU->VF[_Ft_].i.z = VU->VI[REG_P].UL;
	}
	if (VU_W)
	{
		VU->VF[_Ft_].i.w = VU->VI[REG_P].UL;
	}
}

static PCSX2_RELEASE_INLINE void vuWAITP(const VURegs* VU)
{
}

static PCSX2_RELEASE_INLINE void vuESADD(VURegs* VU)
{
	float const p = vuDouble(VU->VF[_Fs_].i.x) * vuDouble(VU->VF[_Fs_].i.x) + vuDouble(VU->VF[_Fs_].i.y) * vuDouble(VU->VF[_Fs_].i.y) + vuDouble(VU->VF[_Fs_].i.z) * vuDouble(VU->VF[_Fs_].i.z);

	VU->p.F = p;
}

static PCSX2_RELEASE_INLINE void vuERSADD(VURegs* VU)
{
	float p = (vuDouble(VU->VF[_Fs_].i.x) * vuDouble(VU->VF[_Fs_].i.x)) + (vuDouble(VU->VF[_Fs_].i.y) * vuDouble(VU->VF[_Fs_].i.y)) + (vuDouble(VU->VF[_Fs_].i.z) * vuDouble(VU->VF[_Fs_].i.z));

	if (p != 0.0)
	{
		p = 1.0f / p;
	}

	VU->p.F = p;
}

static PCSX2_RELEASE_INLINE void vuELENG(VURegs* VU)
{
	float p = vuDouble(VU->VF[_Fs_].i.x) * vuDouble(VU->VF[_Fs_].i.x) + vuDouble(VU->VF[_Fs_].i.y) * vuDouble(VU->VF[_Fs_].i.y) + vuDouble(VU->VF[_Fs_].i.z) * vuDouble(VU->VF[_Fs_].i.z);

	if (p >= 0)
	{
		p = sqrt(p);
	}
	VU->p.F = p;
}

static PCSX2_RELEASE_INLINE void vuERLENG(VURegs* VU)
{
	float p = vuDouble(VU->VF[_Fs_].i.x) * vuDouble(VU->VF[_Fs_].i.x) + vuDouble(VU->VF[_Fs_].i.y) * vuDouble(VU->VF[_Fs_].i.y) + vuDouble(VU->VF[_Fs_].i.z) * vuDouble(VU->VF[_Fs_].i.z);

	if (p >= 0)
	{
		p = sqrt(p);
		if (p != 0)
		{
			p = 1.0f / p;
		}
	}
	VU->p.F = p;
}


static PCSX2_RELEASE_INLINE float vuCalculateEATAN(float inputvalue)
{
	float const eatanconst[9] = {0.999999344348907f, -0.333298563957214f, 0.199465364217758f, -0.139085337519646f,
		0.096420042216778f, -0.055909886956215f, 0.021861229091883f, -0.004054057877511f,
		0.785398185253143f};

	float result = static_cast<float>((eatanconst[0] * inputvalue) + (eatanconst[1] * pow(inputvalue, 3)) + (eatanconst[2] * pow(inputvalue, 5)) + (eatanconst[3] * pow(inputvalue, 7)) + (eatanconst[4] * pow(inputvalue, 9)) + (eatanconst[5] * pow(inputvalue, 11)) + (eatanconst[6] * pow(inputvalue, 13)) + (eatanconst[7] * pow(inputvalue, 15)));

	result += eatanconst[8];

	result = vuDouble(*(u32*)&result);

	return result;
}

static PCSX2_RELEASE_INLINE void vuEATAN(VURegs* VU)
{
	float const p = vuCalculateEATAN(vuDouble(VU->VF[_Fs_].UL[_Fsf_]));
	VU->p.F = p;
}

static PCSX2_RELEASE_INLINE void vuEATANxy(VURegs* VU)
{
	float p = 0;
	if (vuDouble(VU->VF[_Fs_].i.x) != 0)
	{
		p = vuCalculateEATAN(vuDouble(VU->VF[_Fs_].i.y) / vuDouble(VU->VF[_Fs_].i.x));
	}
	VU->p.F = p;
}

static PCSX2_RELEASE_INLINE void vuEATANxz(VURegs* VU)
{
	float p = 0;
	if (vuDouble(VU->VF[_Fs_].i.x) != 0)
	{
		p = vuCalculateEATAN(vuDouble(VU->VF[_Fs_].i.z) / vuDouble(VU->VF[_Fs_].i.x));
	}
	VU->p.F = p;
}

static PCSX2_RELEASE_INLINE void vuESUM(VURegs* VU)
{
	float const p = vuDouble(VU->VF[_Fs_].i.x) + vuDouble(VU->VF[_Fs_].i.y) + vuDouble(VU->VF[_Fs_].i.z) + vuDouble(VU->VF[_Fs_].i.w);
	VU->p.F = p;
}

static PCSX2_RELEASE_INLINE void vuERCPR(VURegs* VU)
{
	float p = vuDouble(VU->VF[_Fs_].UL[_Fsf_]);

	if (p != 0)
	{
		p = static_cast<float>(1.0 / p);
	}

	VU->p.F = p;
}

static PCSX2_RELEASE_INLINE void vuESQRT(VURegs* VU)
{
	float p = vuDouble(VU->VF[_Fs_].UL[_Fsf_]);

	if (p >= 0)
	{
		p = sqrt(p);
	}

	VU->p.F = p;
}

static PCSX2_RELEASE_INLINE void vuERSQRT(VURegs* VU)
{
	float p = vuDouble(VU->VF[_Fs_].UL[_Fsf_]);

	if (p >= 0)
	{
		p = sqrt(p);
		if (p != 0.0f)
		{
			p = 1.0f / p;
		}
	}

	VU->p.F = p;
}

static PCSX2_RELEASE_INLINE void vuESIN(VURegs* VU)
{
	float const sinconsts[5] = {1.0f, -0.166666567325592f, 0.008333025500178f, -0.000198074136279f, 0.000002601886990f};
	float p = vuDouble(VU->VF[_Fs_].UL[_Fsf_]);

	p = static_cast<float>((sinconsts[0] * p) + (sinconsts[1] * pow(p, 3)) + (sinconsts[2] * pow(p, 5)) + (sinconsts[3] * pow(p, 7)) + (sinconsts[4] * pow(p, 9)));
	VU->p.F = vuDouble(*(u32*)&p);
}

static PCSX2_RELEASE_INLINE void vuEEXP(VURegs* VU)
{
	float const consts[6] = {0.249998688697815f, 0.031257584691048f, 0.002591371303424f,
		0.000171562001924f, 0.000005430199963f, 0.000000690600018f};
	float p = vuDouble(VU->VF[_Fs_].UL[_Fsf_]);

	p = static_cast<float>(1.0f + (consts[0] * p) + (consts[1] * pow(p, 2)) + (consts[2] * pow(p, 3)) + (consts[3] * pow(p, 4)) + (consts[4] * pow(p, 5)) + (consts[5] * pow(p, 6)));
	p = static_cast<float>(pow(p, 4));
	p = vuDouble(*(u32*)&p);
	p = 1 / p;

	VU->p.F = p;
}

static PCSX2_RELEASE_INLINE void vuXITOP(VURegs* VU)
{
	if (_It_ == 0)
	{
		return;
	}

	if (VU == &VU1 && THREAD_VU1)
	{
		VU->VI[_It_].US[0] = vu1Thread.vifRegs.itop;
	}
	else
	{
		VU->VI[_It_].US[0] = VU->GetVifRegs().itop;
	}
}

void vuXGKICKTransfer(s32 cycles, bool flush)
{
	if (!VU1.xgkickenable)
	{
		return;
	}

	VU1.xgkickcyclecount += cycles;
	VU1.xgkicklastcycle += cycles;

	VUM_LOG("Adding %d cycles, total XGKick cycles to run now %d flush %d enabled %d", cycles, VU1.xgkickcyclecount, flush, VU1.xgkickenable);

	while (VU1.xgkickenable && (flush || VU1.xgkickcyclecount >= 2))
	{
		u32 transfersize = 0;

		if (VU1.xgkicksizeremaining == 0)
		{
			VUM_LOG("XGKICK reading new tag from %x", VU1.xgkickaddr);
			u32 const size = gifUnit.GetGSPacketSize(GIF_PATH_1, vuRegs[1].Mem, {.offset = VU1.xgkickaddr}, flush);
			VU1.xgkicksizeremaining = size & 0xFFFFu;
			VU1.xgkickendpacket = size >> 31u;
			VU1.xgkickdiff = 0x4000 - VU1.xgkickaddr;

			if (VU1.xgkicksizeremaining == 0)
			{
				VUM_LOG("Invalid GS packet size returned, cancelling XGKick");
				VU1.xgkickenable = false;
				break;
			}
			else
			{
				VUM_LOG("XGKICK New tag size %d bytes EOP %d", VU1.xgkicksizeremaining, VU1.xgkickendpacket);
			}
		}

		if (!flush)
		{
			transfersize = std::min(VU1.xgkicksizeremaining / 0x10, VU1.xgkickcyclecount / 2);
			transfersize = std::min(transfersize, VU1.xgkickdiff / 0x10);
		}
		else
		{
			transfersize = VU1.xgkicksizeremaining / 0x10;
			transfersize = std::min(transfersize, VU1.xgkickdiff / 0x10);
		}

		VUM_LOG("XGKICK Transferring %x bytes from %x size %x", transfersize * 0x10, VU1.xgkickaddr, VU1.xgkicksizeremaining);

		// Would be "nicer" to do the copy until it's all up, however this really screws up PATH3 masking stuff
		// So lets just do it the other way :)
		/*if (THREAD_VU1)
		{
			if ((transfersize * 0x10) < VU1.xgkicksizeremaining)
				gifUnit.gifPath[GIF_PATH_1].CopyGSPacketData(&VU1.Mem[VU1.xgkickaddr], transfersize * 0x10, true);
			else
				gifUnit.TransferGSPacketData(GIF_TRANS_XGKICK, &vuRegs[1].Mem[VU1.xgkickaddr], transfersize * 0x10, true);
		}
		else*/
		//{
		gifUnit.TransferGSPacketData(GIF_TRANS_XGKICK, &vuRegs[1].Mem[VU1.xgkickaddr], transfersize * 0x10, true);
		//}

		if ((VU0.VI[REG_VPU_STAT].UL & 0x100u) && flush)
		{
			// Preserve the 32-bit product before adding it to the cycle counter.
			VU1.cycle += static_cast<u64>(transfersize * 2u);
		}

		VU1.xgkickcyclecount -= transfersize * 2;

		VU1.xgkickaddr = (VU1.xgkickaddr + (transfersize * 0x10)) & 0x3FFFu;
		VU1.xgkicksizeremaining -= (transfersize * 0x10);
		VU1.xgkickdiff = 0x4000 - VU1.xgkickaddr;

		if (VU1.xgkicksizeremaining || !VU1.xgkickendpacket)
		{
			VUM_LOG("XGKICK next addr %x left size %x", VU1.xgkickaddr, VU1.xgkicksizeremaining);
		}
		else
		{
			VUM_LOG("XGKICK transfer finished");
			VU1.xgkickenable = false;
			VU0.VI[REG_VPU_STAT].UL &= ~(1u << 12u);
			// Check if VIF is waiting for the GIF to not be busy
			if (vif1Regs.stat.VGW)
			{
				vif1Regs.stat.VGW = false;
				CPU_INT(DMAC_VIF1, 8);
			}
		}
	}
	if (flush)
	{
		VUM_LOG("Disabling XGKICK");
		vuTestPipes(&VU1);
	}
	VUM_LOG("XGKick run complete Enabled %d", VU1.xgkickenable);
}

static PCSX2_RELEASE_INLINE void vuXGKICK(VURegs* VU)
{
	if (VU->xgkickenable)
	{
		vuXGKICKTransfer(0, true);
	}

	u32 const addr = (VU->VI[_Is_].US[0] & 0x3ffu) * 16;
	u32 const diff = 0x4000 - addr;

	VU->xgkickenable = true;
	VU->xgkickaddr = addr;
	VU->xgkickdiff = diff;
	VU->xgkicksizeremaining = 0;
	VU->xgkickendpacket = false;
	VU->xgkicklastcycle = VU->cycle;
	// XGKick command counts as one cycle for the transfer.
	// Can be tested with Resident Evil: Outbreak, Kingdom Hearts, CART Fury.
	VU->xgkickcyclecount = 1;
	VU0.VI[REG_VPU_STAT].UL |= (1u << 12u);
	VUM_LOG("XGKICK addr %x", addr);
}

static PCSX2_RELEASE_INLINE void vuXTOP(VURegs* VU)
{
	if (_It_ == 0)
	{
		return;
	}

	if (VU == &VU1 && THREAD_VU1)
	{
		VU->VI[_It_].US[0] = (u16)vu1Thread.vifRegs.top;
	}
	else
	{
		VU->VI[_It_].US[0] = (u16)VU->GetVifRegs().top;
	}
}

#define GET_VF0_FLAG(reg) (((reg) == 0) ? (1u << REG_VF0_FLAG) : 0)

#define VUREGS_FDFSI(OP, ACC) \
	static PCSX2_RELEASE_INLINE void _vuRegs##OP(const VURegs* VU, VURegsNum* VUregsn) \
	{ \
		VUregsn->pipe = VUPIPE_FMAC; \
		VUregsn->VFwrite = _Fd_; \
		VUregsn->VFwxyzw = _XYZW; \
		VUregsn->VFread0 = _Fs_; \
		VUregsn->VFr0xyzw = _XYZW; \
		VUregsn->VFread1 = 0; \
		VUregsn->VIwrite = 0; \
		VUregsn->VIread = (1u << REG_I) | ((ACC) ? (1u << REG_ACC_FLAG) : 0) | GET_VF0_FLAG(_Fs_); \
	}

#define VUREGS_FDFSQ(OP, ACC) \
	static PCSX2_RELEASE_INLINE void _vuRegs##OP(const VURegs* VU, VURegsNum* VUregsn) \
	{ \
		VUregsn->pipe = VUPIPE_FMAC; \
		VUregsn->VFwrite = _Fd_; \
		VUregsn->VFwxyzw = _XYZW; \
		VUregsn->VFread0 = _Fs_; \
		VUregsn->VFr0xyzw = _XYZW; \
		VUregsn->VFread1 = 0; \
		VUregsn->VIwrite = 0; \
		VUregsn->VIread = (1u << REG_Q) | ((ACC) ? (1u << REG_ACC_FLAG) : 0) | GET_VF0_FLAG(_Fs_); \
	}

#define VUREGS_FDFSFT(OP, ACC) \
	static PCSX2_RELEASE_INLINE void _vuRegs##OP(const VURegs* VU, VURegsNum* VUregsn) \
	{ \
		VUregsn->pipe = VUPIPE_FMAC; \
		VUregsn->VFwrite = _Fd_; \
		VUregsn->VFwxyzw = _XYZW; \
		VUregsn->VFread0 = _Fs_; \
		VUregsn->VFr0xyzw = _XYZW; \
		VUregsn->VFread1 = _Ft_; \
		VUregsn->VFr1xyzw = _XYZW; \
		VUregsn->VIwrite = 0; \
		VUregsn->VIread = ((ACC) ? (1u << REG_ACC_FLAG) : 0) | GET_VF0_FLAG(_Fs_) | GET_VF0_FLAG(_Ft_); \
	}

#define VUREGS_FDFSFTxyzw(OP, xyzw, ACC) \
	static PCSX2_RELEASE_INLINE void _vuRegs##OP(const VURegs* VU, VURegsNum* VUregsn) \
	{ \
		VUregsn->pipe = VUPIPE_FMAC; \
		VUregsn->VFwrite = _Fd_; \
		VUregsn->VFwxyzw = _XYZW; \
		VUregsn->VFread0 = _Fs_; \
		VUregsn->VFr0xyzw = _XYZW; \
		VUregsn->VFread1 = _Ft_; \
		VUregsn->VFr1xyzw = xyzw; \
		VUregsn->VIwrite = 0; \
		VUregsn->VIread = ((ACC) ? (1u << REG_ACC_FLAG) : 0) | GET_VF0_FLAG(_Fs_) | GET_VF0_FLAG(_Ft_); \
	}

#define VUREGS_FDFSFTx(OP, ACC) VUREGS_FDFSFTxyzw(OP, 8, ACC)
#define VUREGS_FDFSFTy(OP, ACC) VUREGS_FDFSFTxyzw(OP, 4, ACC)
#define VUREGS_FDFSFTz(OP, ACC) VUREGS_FDFSFTxyzw(OP, 2, ACC)
#define VUREGS_FDFSFTw(OP, ACC) VUREGS_FDFSFTxyzw(OP, 1, ACC)


#define VUREGS_ACCFSI(OP, readacc) \
	static PCSX2_RELEASE_INLINE void _vuRegs##OP(const VURegs* VU, VURegsNum* VUregsn) \
	{ \
		VUregsn->pipe = VUPIPE_FMAC; \
		VUregsn->VFwrite = 0; \
		VUregsn->VFwxyzw = _XYZW; \
		VUregsn->VFread0 = _Fs_; \
		VUregsn->VFr0xyzw = _XYZW; \
		VUregsn->VFread1 = 0; \
		VUregsn->VIwrite = (1u << REG_ACC_FLAG); \
		VUregsn->VIread = (1u << REG_I) | GET_VF0_FLAG(_Fs_) | (((readacc) || _XYZW != 15) ? (1u << REG_ACC_FLAG) : 0); \
	}

#define VUREGS_ACCFSQ(OP, readacc) \
	static PCSX2_RELEASE_INLINE void _vuRegs##OP(const VURegs* VU, VURegsNum* VUregsn) \
	{ \
		VUregsn->pipe = VUPIPE_FMAC; \
		VUregsn->VFwrite = 0; \
		VUregsn->VFwxyzw = _XYZW; \
		VUregsn->VFread0 = _Fs_; \
		VUregsn->VFr0xyzw = _XYZW; \
		VUregsn->VFread1 = 0; \
		VUregsn->VIwrite = (1u << REG_ACC_FLAG); \
		VUregsn->VIread = (1u << REG_Q) | GET_VF0_FLAG(_Fs_) | (((readacc) || _XYZW != 15) ? (1u << REG_ACC_FLAG) : 0); \
	}

#define VUREGS_ACCFSFT(OP, readacc) \
	static PCSX2_RELEASE_INLINE void _vuRegs##OP(const VURegs* VU, VURegsNum* VUregsn) \
	{ \
		VUregsn->pipe = VUPIPE_FMAC; \
		VUregsn->VFwrite = 0; \
		VUregsn->VFwxyzw = _XYZW; \
		VUregsn->VFread0 = _Fs_; \
		VUregsn->VFr0xyzw = _XYZW; \
		VUregsn->VFread1 = _Ft_; \
		VUregsn->VFr1xyzw = _XYZW; \
		VUregsn->VIwrite = (1u << REG_ACC_FLAG); \
		VUregsn->VIread = GET_VF0_FLAG(_Fs_) | GET_VF0_FLAG(_Ft_) | (((readacc) || _XYZW != 15) ? (1u << REG_ACC_FLAG) : 0); \
	}

#define VUREGS_ACCFSFTxyzw(OP, xyzw, readacc) \
	static PCSX2_RELEASE_INLINE void _vuRegs##OP(const VURegs* VU, VURegsNum* VUregsn) \
	{ \
		VUregsn->pipe = VUPIPE_FMAC; \
		VUregsn->VFwrite = 0; \
		VUregsn->VFwxyzw = _XYZW; \
		VUregsn->VFread0 = _Fs_; \
		VUregsn->VFr0xyzw = _XYZW; \
		VUregsn->VFread1 = _Ft_; \
		VUregsn->VFr1xyzw = xyzw; \
		VUregsn->VIwrite = (1u << REG_ACC_FLAG); \
		VUregsn->VIread = GET_VF0_FLAG(_Fs_) | GET_VF0_FLAG(_Ft_) | (((readacc) || _XYZW != 15) ? (1u << REG_ACC_FLAG) : 0); \
	}

#define VUREGS_ACCFSFTx(OP, readacc) VUREGS_ACCFSFTxyzw(OP, 8, readacc)
#define VUREGS_ACCFSFTy(OP, readacc) VUREGS_ACCFSFTxyzw(OP, 4, readacc)
#define VUREGS_ACCFSFTz(OP, readacc) VUREGS_ACCFSFTxyzw(OP, 2, readacc)
#define VUREGS_ACCFSFTw(OP, readacc) VUREGS_ACCFSFTxyzw(OP, 1, readacc)

#define VUREGS_FTFS(OP) \
	static PCSX2_RELEASE_INLINE void _vuRegs##OP(const VURegs* VU, VURegsNum* VUregsn) \
	{ \
		VUregsn->pipe = VUPIPE_FMAC; \
		VUregsn->VFwrite = _Ft_; \
		VUregsn->VFwxyzw = _XYZW; \
		VUregsn->VFread0 = _Fs_; \
		VUregsn->VFr0xyzw = _XYZW; \
		VUregsn->VFread1 = 0; \
		VUregsn->VFr1xyzw = 0xff; \
		VUregsn->VIwrite = 0; \
		VUregsn->VIread = (_Ft_ ? GET_VF0_FLAG(_Fs_) : 0); \
	}

#define VUREGS_IDISIT(OP) \
	static PCSX2_RELEASE_INLINE void _vuRegs##OP(const VURegs* VU, VURegsNum* VUregsn) \
	{ \
		VUregsn->pipe = VUPIPE_IALU; \
		VUregsn->VFwrite = 0; \
		VUregsn->VFread0 = 0; \
		VUregsn->VFread1 = 0; \
		VUregsn->VIwrite = 1u << _Id_; \
		VUregsn->VIread = (1u << _Is_) | (1u << _It_); \
		VUregsn->cycles = 0; \
	}

#define VUREGS_ITIS(OP) \
	static PCSX2_RELEASE_INLINE void _vuRegs##OP(const VURegs* VU, VURegsNum* VUregsn) \
	{ \
		VUregsn->pipe = VUPIPE_IALU; \
		VUregsn->VFwrite = 0; \
		VUregsn->VFread0 = 0; \
		VUregsn->VFread1 = 0; \
		VUregsn->VIwrite = 1u << _It_; \
		VUregsn->VIread = 1u << _Is_; \
		VUregsn->cycles = 0; \
	}

#define VUREGS_PFS_xyzw(OP, _cycles) \
	static PCSX2_RELEASE_INLINE void _vuRegs##OP(const VURegs* VU, VURegsNum* VUregsn) \
	{ \
		VUregsn->pipe = VUPIPE_EFU; \
		VUregsn->VFwrite = 0; \
		VUregsn->VFread0 = _Fs_; \
		VUregsn->VFr0xyzw = _XYZW; \
		VUregsn->VFread1 = 0; \
		VUregsn->VIwrite = 1u << REG_P; \
		VUregsn->VIread = GET_VF0_FLAG(_Fs_); \
		VUregsn->cycles = _cycles; \
	}

#define VUREGS_PFS_fsf(OP, _cycles) \
	static PCSX2_RELEASE_INLINE void _vuRegs##OP(const VURegs* VU, VURegsNum* VUregsn) \
	{ \
		VUregsn->pipe = VUPIPE_EFU; \
		VUregsn->VFwrite = 0; \
		VUregsn->VFread0 = _Fs_; \
		VUregsn->VFr0xyzw = 1u << (3u - _Fsf_); \
		VUregsn->VFread1 = 0; \
		VUregsn->VIwrite = 1u << REG_P; \
		VUregsn->VIread = GET_VF0_FLAG(_Fs_); \
		VUregsn->cycles = _cycles; \
	}

VUREGS_FTFS(ABS);

VUREGS_FDFSFT(ADD, 0);
VUREGS_FDFSI(ADDi, 0);
VUREGS_FDFSQ(ADDq, 0);
VUREGS_FDFSFTx(ADDx, 0);
VUREGS_FDFSFTy(ADDy, 0);
VUREGS_FDFSFTz(ADDz, 0);
VUREGS_FDFSFTw(ADDw, 0);

VUREGS_ACCFSFT(ADDA, 0);
VUREGS_ACCFSI(ADDAi, 0);
VUREGS_ACCFSQ(ADDAq, 0);
VUREGS_ACCFSFTx(ADDAx, 0);
VUREGS_ACCFSFTy(ADDAy, 0);
VUREGS_ACCFSFTz(ADDAz, 0);
VUREGS_ACCFSFTw(ADDAw, 0);

VUREGS_FDFSFT(SUB, 0);
VUREGS_FDFSI(SUBi, 0);
VUREGS_FDFSQ(SUBq, 0);
VUREGS_FDFSFTx(SUBx, 0);
VUREGS_FDFSFTy(SUBy, 0);
VUREGS_FDFSFTz(SUBz, 0);
VUREGS_FDFSFTw(SUBw, 0);

VUREGS_ACCFSFT(SUBA, 0);
VUREGS_ACCFSI(SUBAi, 0);
VUREGS_ACCFSQ(SUBAq, 0);
VUREGS_ACCFSFTx(SUBAx, 0);
VUREGS_ACCFSFTy(SUBAy, 0);
VUREGS_ACCFSFTz(SUBAz, 0);
VUREGS_ACCFSFTw(SUBAw, 0);

#define VUREGS_FDFSFTxyzw_MUL(OP, ACC, xyzw) \
	static PCSX2_RELEASE_INLINE void _vuRegs##OP(const VURegs* VU, VURegsNum* VUregsn) \
	{ \
		VUregsn->pipe = VUPIPE_FMAC; \
		VUregsn->VFwrite = (ACC) ? 0 : _Fd_; \
		VUregsn->VFwxyzw = _XYZW; \
		VUregsn->VFread0 = _Fs_; \
		VUregsn->VFr0xyzw = _XYZW; \
		VUregsn->VFread1 = _Ft_; \
		VUregsn->VFr1xyzw = xyzw; \
		VUregsn->VIwrite = ((ACC) ? (1u << REG_ACC_FLAG) : 0); \
		VUregsn->VIread = GET_VF0_FLAG(_Fs_) | (((ACC) && (_XYZW != 15)) ? (1u << REG_ACC_FLAG) : 0); \
	}

VUREGS_FDFSFT(MUL, 0);
VUREGS_FDFSI(MULi, 0);
VUREGS_FDFSQ(MULq, 0);
VUREGS_FDFSFTxyzw_MUL(MULx, 0, 8);
VUREGS_FDFSFTxyzw_MUL(MULy, 0, 4);
VUREGS_FDFSFTxyzw_MUL(MULz, 0, 2);
VUREGS_FDFSFTxyzw_MUL(MULw, 0, 1);

VUREGS_ACCFSFT(MULA, 0);
VUREGS_ACCFSI(MULAi, 0);
VUREGS_ACCFSQ(MULAq, 0);
VUREGS_FDFSFTxyzw_MUL(MULAx, 1, 8);
VUREGS_FDFSFTxyzw_MUL(MULAy, 1, 4);
VUREGS_FDFSFTxyzw_MUL(MULAz, 1, 2);
VUREGS_FDFSFTxyzw_MUL(MULAw, 1, 1);

VUREGS_FDFSFT(MADD, 1);
VUREGS_FDFSI(MADDi, 1);
VUREGS_FDFSQ(MADDq, 1);

#define VUREGS_FDFSFT_0_xyzw(OP, xyzw) \
	static PCSX2_RELEASE_INLINE void _vuRegs##OP(const VURegs* VU, VURegsNum* VUregsn) \
	{ \
		VUregsn->pipe = VUPIPE_FMAC; \
		VUregsn->VFwrite = _Fd_; \
		VUregsn->VFwxyzw = _XYZW; \
		VUregsn->VFread0 = _Fs_; \
		VUregsn->VFr0xyzw = _XYZW; \
		VUregsn->VFread1 = _Ft_; \
		VUregsn->VFr1xyzw = xyzw; \
		VUregsn->VIwrite = 0; \
		VUregsn->VIread = (1u << REG_ACC_FLAG) | (_Ft_ ? GET_VF0_FLAG(_Fs_) : 0); \
	}

VUREGS_FDFSFT_0_xyzw(MADDx, 8);
VUREGS_FDFSFT_0_xyzw(MADDy, 4);
VUREGS_FDFSFT_0_xyzw(MADDz, 2);

static PCSX2_RELEASE_INLINE void vuRegsMADDw(const VURegs* VU, VURegsNum* VUregsn)
{
	VUregsn->pipe = VUPIPE_FMAC;
	VUregsn->VFwrite = _Fd_;
	VUregsn->VFwxyzw = _XYZW;
	VUregsn->VFread0 = _Fs_;
	VUregsn->VFr0xyzw = _XYZW;
	VUregsn->VFread1 = _Ft_;
	VUregsn->VFr1xyzw = 1;
	VUregsn->VIwrite = 0;
	VUregsn->VIread = (1u << REG_ACC_FLAG) | GET_VF0_FLAG(_Fs_);
}

VUREGS_ACCFSFT(MADDA, 1);
VUREGS_ACCFSI(MADDAi, 1);
VUREGS_ACCFSQ(MADDAq, 1);
VUREGS_ACCFSFTx(MADDAx, 1);
VUREGS_ACCFSFTy(MADDAy, 1);
VUREGS_ACCFSFTz(MADDAz, 1);
VUREGS_ACCFSFTw(MADDAw, 1);

VUREGS_FDFSFT(MSUB, 1);
VUREGS_FDFSI(MSUBi, 1);
VUREGS_FDFSQ(MSUBq, 1);
VUREGS_FDFSFTx(MSUBx, 1);
VUREGS_FDFSFTy(MSUBy, 1);
VUREGS_FDFSFTz(MSUBz, 1);
VUREGS_FDFSFTw(MSUBw, 1);

VUREGS_ACCFSFT(MSUBA, 1);
VUREGS_ACCFSI(MSUBAi, 1);
VUREGS_ACCFSQ(MSUBAq, 1);
VUREGS_ACCFSFTx(MSUBAx, 1);
VUREGS_ACCFSFTy(MSUBAy, 1);
VUREGS_ACCFSFTz(MSUBAz, 1);
VUREGS_ACCFSFTw(MSUBAw, 1);

VUREGS_FDFSFT(MAX, 0);
VUREGS_FDFSI(MAXi, 0);
VUREGS_FDFSFTx(MAXx_, 0);
VUREGS_FDFSFTy(MAXy_, 0);
VUREGS_FDFSFTz(MAXz_, 0);
VUREGS_FDFSFTw(MAXw_, 0);

static PCSX2_RELEASE_INLINE void vuRegsMAXx(const VURegs* VU, VURegsNum* VUregsn)
{
	_vuRegsMAXx_(VU, VUregsn);
}
static PCSX2_RELEASE_INLINE void vuRegsMAXy(const VURegs* VU, VURegsNum* VUregsn)
{
	_vuRegsMAXy_(VU, VUregsn);
}
static PCSX2_RELEASE_INLINE void vuRegsMAXz(const VURegs* VU, VURegsNum* VUregsn)
{
	_vuRegsMAXz_(VU, VUregsn);
}
static PCSX2_RELEASE_INLINE void vuRegsMAXw(const VURegs* VU, VURegsNum* VUregsn)
{
	_vuRegsMAXw_(VU, VUregsn);
}

VUREGS_FDFSFT(MINI, 0);
VUREGS_FDFSI(MINIi, 0);
VUREGS_FDFSFTx(MINIx, 0);
VUREGS_FDFSFTy(MINIy, 0);
VUREGS_FDFSFTz(MINIz, 0);
VUREGS_FDFSFTw(MINIw, 0);

static PCSX2_RELEASE_INLINE void vuRegsOPMULA(const VURegs* VU, VURegsNum* VUregsn)
{
	VUregsn->pipe = VUPIPE_FMAC;
	VUregsn->VFwrite = 0;
	VUregsn->VFwxyzw = 0xE;
	VUregsn->VFread0 = _Fs_;
	VUregsn->VFr0xyzw = 0xE;
	VUregsn->VFread1 = _Ft_;
	VUregsn->VFr1xyzw = 0xE;
	VUregsn->VIwrite = 1u << REG_ACC_FLAG;
	VUregsn->VIread = GET_VF0_FLAG(_Fs_) | GET_VF0_FLAG(_Ft_) | (1u << REG_ACC_FLAG);
}

static PCSX2_RELEASE_INLINE void vuRegsOPMSUB(const VURegs* VU, VURegsNum* VUregsn)
{
	VUregsn->pipe = VUPIPE_FMAC;
	VUregsn->VFwrite = _Fd_;
	VUregsn->VFwxyzw = 0xE;
	VUregsn->VFread0 = _Fs_;
	VUregsn->VFr0xyzw = 0xE;
	VUregsn->VFread1 = _Ft_;
	VUregsn->VFr1xyzw = 0xE;
	VUregsn->VIwrite = 0;
	VUregsn->VIread = GET_VF0_FLAG(_Fs_) | GET_VF0_FLAG(_Ft_) | (1u << REG_ACC_FLAG);
}

static PCSX2_RELEASE_INLINE void vuRegsNOP(const VURegs* VU, VURegsNum* VUregsn)
{
	VUregsn->pipe = VUPIPE_NONE;
	VUregsn->VFwrite = 0;
	VUregsn->VFread0 = 0;
	VUregsn->VFread1 = 0;
	VUregsn->VIwrite = 0;
	VUregsn->VIread = 0;
}

VUREGS_FTFS(FTOI0);
VUREGS_FTFS(FTOI4);
VUREGS_FTFS(FTOI12);
VUREGS_FTFS(FTOI15);
VUREGS_FTFS(ITOF0);
VUREGS_FTFS(ITOF4);
VUREGS_FTFS(ITOF12);
VUREGS_FTFS(ITOF15);

static PCSX2_RELEASE_INLINE void vuRegsCLIP(const VURegs* VU, VURegsNum* VUregsn)
{
	VUregsn->pipe = VUPIPE_FMAC;
	VUregsn->VFwrite = 0;
	VUregsn->VFread0 = _Fs_;
	VUregsn->VFr0xyzw = 0xE;
	VUregsn->VFread1 = _Ft_;
	VUregsn->VFr1xyzw = 0x1;
	VUregsn->VIwrite = 1u << REG_CLIP_FLAG;
	VUregsn->VIread = GET_VF0_FLAG(_Fs_) | GET_VF0_FLAG(_Ft_) | (1u << REG_CLIP_FLAG);
}

/******************************/
/*   VU Lower instructions    */
/******************************/

static PCSX2_RELEASE_INLINE void vuRegsDIV(const VURegs* VU, VURegsNum* VUregsn)
{
	VUregsn->pipe = VUPIPE_FDIV;
	VUregsn->VFwrite = 0;
	VUregsn->VFread0 = _Fs_;
	VUregsn->VFr0xyzw = 1u << (3u - _Fsf_);
	VUregsn->VFread1 = _Ft_;
	VUregsn->VFr1xyzw = 1u << (3u - VU_FTF);
	VUregsn->VIwrite = 1u << REG_Q;
	VUregsn->VIread = GET_VF0_FLAG(_Fs_) | GET_VF0_FLAG(_Ft_);
	VUregsn->cycles = 7;
}

static PCSX2_RELEASE_INLINE void vuRegsSQRT(const VURegs* VU, VURegsNum* VUregsn)
{
	VUregsn->pipe = VUPIPE_FDIV;
	VUregsn->VFwrite = 0;
	VUregsn->VFread0 = 0;
	VUregsn->VFr0xyzw = 0;
	VUregsn->VFread1 = _Ft_;
	VUregsn->VFr1xyzw = 1u << (3u - VU_FTF);
	VUregsn->VIwrite = 1u << REG_Q;
	VUregsn->VIread = GET_VF0_FLAG(_Ft_);
	VUregsn->cycles = 7;
}

static PCSX2_RELEASE_INLINE void vuRegsRSQRT(const VURegs* VU, VURegsNum* VUregsn)
{
	VUregsn->pipe = VUPIPE_FDIV;
	VUregsn->VFwrite = 0;
	VUregsn->VFread0 = _Fs_;
	VUregsn->VFr0xyzw = 1u << (3u - _Fsf_);
	VUregsn->VFread1 = _Ft_;
	VUregsn->VFr1xyzw = 1u << (3u - VU_FTF);
	VUregsn->VIwrite = 1u << REG_Q;
	VUregsn->VIread = GET_VF0_FLAG(_Fs_) | GET_VF0_FLAG(_Ft_);
	VUregsn->cycles = 13;
}

VUREGS_ITIS(IADDI);
VUREGS_ITIS(IADDIU);
VUREGS_IDISIT(IADD);
VUREGS_IDISIT(IAND);
VUREGS_IDISIT(IOR);
VUREGS_IDISIT(ISUB);
VUREGS_ITIS(ISUBIU);

static PCSX2_RELEASE_INLINE void vuRegsMOVE(const VURegs* VU, VURegsNum* VUregsn)
{
	VUregsn->pipe = _Ft_ == 0 ? VUPIPE_NONE : VUPIPE_FMAC;
	VUregsn->VFwrite = _Ft_;
	VUregsn->VFwxyzw = _XYZW;
	VUregsn->VFread0 = _Fs_;
	VUregsn->VFr0xyzw = _XYZW;
	VUregsn->VFread1 = 0;
	VUregsn->VFr1xyzw = 0;
	VUregsn->VIwrite = 0;
	VUregsn->VIread = (_Ft_ ? GET_VF0_FLAG(_Fs_) : 0);
}
static PCSX2_RELEASE_INLINE void vuRegsMFIR(const VURegs* VU, VURegsNum* VUregsn)
{
	VUregsn->pipe = VUPIPE_FMAC;
	VUregsn->VFwrite = _Ft_;
	VUregsn->VFwxyzw = _XYZW;
	VUregsn->VFread0 = 0;
	VUregsn->VFread1 = 0;
	VUregsn->VIwrite = 0;
	VUregsn->VIread = 1u << _Is_;
}

static PCSX2_RELEASE_INLINE void vuRegsMTIR(const VURegs* VU, VURegsNum* VUregsn)
{
	VUregsn->pipe = VUPIPE_FMAC;
	VUregsn->VFwrite = 0;
	VUregsn->VFread0 = _Fs_;
	VUregsn->VFr0xyzw = 1u << (3u - _Fsf_);
	VUregsn->VFread1 = 0;
	VUregsn->VIwrite = 1u << _It_;
	VUregsn->VIread = GET_VF0_FLAG(_Fs_);
}

static PCSX2_RELEASE_INLINE void vuRegsMR32(const VURegs* VU, VURegsNum* VUregsn)
{
	VUregsn->pipe = VUPIPE_FMAC;
	VUregsn->VFwrite = _Ft_;
	VUregsn->VFwxyzw = _XYZW;
	VUregsn->VFread0 = _Fs_;
	VUregsn->VFr0xyzw = (_XYZW >> 1u) | ((_XYZW << 3u) & 0x8u); //rotate
	VUregsn->VFread1 = 0;
	VUregsn->VFr1xyzw = 0xff;
	VUregsn->VIwrite = 0;
	VUregsn->VIread = (_Ft_ ? GET_VF0_FLAG(_Fs_) : 0);
}

static PCSX2_RELEASE_INLINE void vuRegsLQ(const VURegs* VU, VURegsNum* VUregsn)
{
	VUregsn->pipe = VUPIPE_FMAC;
	VUregsn->VFwrite = _Ft_;
	VUregsn->VFwxyzw = _XYZW;
	VUregsn->VFread0 = 0;
	VUregsn->VFread1 = 0;
	VUregsn->VIwrite = 0;
	VUregsn->VIread = 1u << _Is_;
}

static PCSX2_RELEASE_INLINE void vuRegsLQD(const VURegs* VU, VURegsNum* VUregsn)
{
	VUregsn->pipe = VUPIPE_FMAC;
	VUregsn->VFwrite = _Ft_;
	VUregsn->VFwxyzw = _XYZW;
	VUregsn->VFread0 = 0;
	VUregsn->VFread1 = 0;
	VUregsn->VIwrite = 1u << _Is_;
	VUregsn->VIread = 1u << _Is_;
}

static PCSX2_RELEASE_INLINE void vuRegsLQI(const VURegs* VU, VURegsNum* VUregsn)
{
	VUregsn->pipe = VUPIPE_FMAC;
	VUregsn->VFwrite = _Ft_;
	VUregsn->VFwxyzw = _XYZW;
	VUregsn->VFread0 = 0;
	VUregsn->VFread1 = 0;
	VUregsn->VIwrite = 1u << _Is_;
	VUregsn->VIread = 1u << _Is_;
}

static PCSX2_RELEASE_INLINE void vuRegsSQ(const VURegs* VU, VURegsNum* VUregsn)
{
	VUregsn->pipe = VUPIPE_FMAC;
	VUregsn->VFwrite = 0;
	VUregsn->VFread0 = _Fs_;
	VUregsn->VFr0xyzw = _XYZW;
	VUregsn->VFread1 = 0;
	VUregsn->VIwrite = 0;
	VUregsn->VIread = 1u << _It_;
}

static PCSX2_RELEASE_INLINE void vuRegsSQD(const VURegs* VU, VURegsNum* VUregsn)
{
	VUregsn->pipe = VUPIPE_FMAC;
	VUregsn->VFwrite = 0;
	VUregsn->VFread0 = _Fs_;
	VUregsn->VFr0xyzw = _XYZW;
	VUregsn->VFread1 = 0;
	VUregsn->VIwrite = 1u << _It_;
	VUregsn->VIread = 1u << _It_;
}

static PCSX2_RELEASE_INLINE void vuRegsSQI(const VURegs* VU, VURegsNum* VUregsn)
{
	VUregsn->pipe = VUPIPE_FMAC;
	VUregsn->VFwrite = 0;
	VUregsn->VFread0 = _Fs_;
	VUregsn->VFr0xyzw = _XYZW;
	VUregsn->VFread1 = 0;
	VUregsn->VIwrite = 1u << _It_;
	VUregsn->VIread = 1u << _It_;
}

static PCSX2_RELEASE_INLINE void vuRegsILW(const VURegs* VU, VURegsNum* VUregsn)
{
	VUregsn->pipe = VUPIPE_IALU;
	VUregsn->VFwrite = 0;
	VUregsn->VFread0 = 0;
	VUregsn->VFread1 = 0;
	VUregsn->VIwrite = 1u << _It_;
	VUregsn->VIread = 1u << _Is_;
	VUregsn->cycles = 4;
}

static PCSX2_RELEASE_INLINE void vuRegsISW(const VURegs* VU, VURegsNum* VUregsn)
{
	VUregsn->pipe = VUPIPE_IALU;
	VUregsn->VFwrite = 0;
	VUregsn->VFread0 = 0;
	VUregsn->VFread1 = 0;
	VUregsn->VIwrite = 0;
	VUregsn->VIread = (1u << _Is_) | (1u << _It_);
}

static PCSX2_RELEASE_INLINE void vuRegsILWR(const VURegs* VU, VURegsNum* VUregsn)
{
	VUregsn->pipe = VUPIPE_IALU;
	VUregsn->VFwrite = 0;
	VUregsn->VFread0 = 0;
	VUregsn->VFread1 = 0;
	VUregsn->VIwrite = (1u << _It_);
	VUregsn->VIread = (1u << _Is_);
	VUregsn->cycles = 4;
}

static PCSX2_RELEASE_INLINE void vuRegsISWR(const VURegs* VU, VURegsNum* VUregsn)
{
	VUregsn->pipe = VUPIPE_IALU;
	VUregsn->VFwrite = 0;
	VUregsn->VFread0 = 0;
	VUregsn->VFread1 = 0;
	VUregsn->VIwrite = 0;
	VUregsn->VIread = (1u << _Is_) | (1u << _It_);
}

static PCSX2_RELEASE_INLINE void vuRegsRINIT(const VURegs* VU, VURegsNum* VUregsn)
{
	VUregsn->pipe = VUPIPE_FMAC;
	VUregsn->VFwrite = 0;
	VUregsn->VFread0 = _Fs_;
	VUregsn->VFr0xyzw = 1u << (3u - _Fsf_);
	VUregsn->VFread1 = 0;
	VUregsn->VIwrite = 1u << REG_R;
	VUregsn->VIread = GET_VF0_FLAG(_Fs_);
}

static PCSX2_RELEASE_INLINE void vuRegsRGET(const VURegs* VU, VURegsNum* VUregsn)
{
	VUregsn->pipe = VUPIPE_FMAC;
	VUregsn->VFwrite = _Ft_;
	VUregsn->VFwxyzw = _XYZW;
	VUregsn->VFread0 = 0;
	VUregsn->VFread1 = 0;
	VUregsn->VIwrite = 0;
	VUregsn->VIread = 1u << REG_R;
}

static PCSX2_RELEASE_INLINE void vuRegsRNEXT(const VURegs* VU, VURegsNum* VUregsn)
{
	VUregsn->pipe = VUPIPE_FMAC;
	VUregsn->VFwrite = _Ft_;
	VUregsn->VFwxyzw = _XYZW;
	VUregsn->VFread0 = 0;
	VUregsn->VFread1 = 0;
	VUregsn->VIwrite = 1u << REG_R;
	VUregsn->VIread = 1u << REG_R;
}

static PCSX2_RELEASE_INLINE void vuRegsRXOR(const VURegs* VU, VURegsNum* VUregsn)
{
	VUregsn->pipe = VUPIPE_FMAC;
	VUregsn->VFwrite = 0;
	VUregsn->VFread0 = _Fs_;
	VUregsn->VFr0xyzw = 1u << (3u - _Fsf_);
	VUregsn->VFread1 = 0;
	VUregsn->VIwrite = 1u << REG_R;
	VUregsn->VIread = (1u << REG_R) | GET_VF0_FLAG(_Fs_);
}

static PCSX2_RELEASE_INLINE void vuRegsWAITQ(const VURegs* VU, VURegsNum* VUregsn)
{
	VUregsn->pipe = VUPIPE_FDIV;
	VUregsn->VFwrite = 0;
	VUregsn->VFread0 = 0;
	VUregsn->VFread1 = 0;
	VUregsn->VIwrite = 0;
	VUregsn->VIread = 0;
}

static PCSX2_RELEASE_INLINE void vuRegsFSAND(const VURegs* VU, VURegsNum* VUregsn)
{
	VUregsn->pipe = VUPIPE_FMAC;
	VUregsn->VFwrite = 0;
	VUregsn->VFread0 = 0;
	VUregsn->VFread1 = 0;
	VUregsn->VIwrite = 1u << _It_;
	VUregsn->VIread = 1u << REG_STATUS_FLAG;
}

static PCSX2_RELEASE_INLINE void vuRegsFSEQ(const VURegs* VU, VURegsNum* VUregsn)
{
	VUregsn->pipe = VUPIPE_FMAC;
	VUregsn->VFwrite = 0;
	VUregsn->VFread0 = 0;
	VUregsn->VFread1 = 0;
	VUregsn->VIwrite = 1u << _It_;
	VUregsn->VIread = 1u << REG_STATUS_FLAG;
}

static PCSX2_RELEASE_INLINE void vuRegsFSOR(const VURegs* VU, VURegsNum* VUregsn)
{
	VUregsn->pipe = VUPIPE_FMAC;
	VUregsn->VFwrite = 0;
	VUregsn->VFread0 = 0;
	VUregsn->VFread1 = 0;
	VUregsn->VIwrite = 1u << _It_;
	VUregsn->VIread = 1u << REG_STATUS_FLAG;
}

static PCSX2_RELEASE_INLINE void vuRegsFSSET(const VURegs* VU, VURegsNum* VUregsn)
{
	VUregsn->pipe = VUPIPE_FMAC;
	VUregsn->VFwrite = 0;
	VUregsn->VFread0 = 0;
	VUregsn->VFread1 = 0;
	VUregsn->VIwrite = 1u << REG_STATUS_FLAG;
	VUregsn->VIread = 0;
}

static PCSX2_RELEASE_INLINE void vuRegsFMAND(const VURegs* VU, VURegsNum* VUregsn)
{
	VUregsn->pipe = VUPIPE_FMAC;
	VUregsn->VFwrite = 0;
	VUregsn->VFread0 = 0;
	VUregsn->VFread1 = 0;
	VUregsn->VIwrite = 1u << _It_;
	VUregsn->VIread = (1u << REG_MAC_FLAG) | (1u << _Is_);
}

static PCSX2_RELEASE_INLINE void vuRegsFMEQ(const VURegs* VU, VURegsNum* VUregsn)
{
	VUregsn->pipe = VUPIPE_FMAC;
	VUregsn->VFwrite = 0;
	VUregsn->VFread0 = 0;
	VUregsn->VFread1 = 0;
	VUregsn->VIwrite = 1u << _It_;
	VUregsn->VIread = (1u << REG_MAC_FLAG) | (1u << _Is_);
}

static PCSX2_RELEASE_INLINE void vuRegsFMOR(const VURegs* VU, VURegsNum* VUregsn)
{
	VUregsn->pipe = VUPIPE_FMAC;
	VUregsn->VFwrite = 0;
	VUregsn->VFread0 = 0;
	VUregsn->VFread1 = 0;
	VUregsn->VIwrite = 1u << _It_;
	VUregsn->VIread = (1u << REG_MAC_FLAG) | (1u << _Is_);
}

static PCSX2_RELEASE_INLINE void vuRegsFCAND(const VURegs* VU, VURegsNum* VUregsn)
{
	VUregsn->pipe = VUPIPE_FMAC;
	VUregsn->VFwrite = 0;
	VUregsn->VFread0 = 0;
	VUregsn->VFread1 = 0;
	VUregsn->VIwrite = 1u << 1u;
	VUregsn->VIread = 1u << REG_CLIP_FLAG;
}

static PCSX2_RELEASE_INLINE void vuRegsFCEQ(const VURegs* VU, VURegsNum* VUregsn)
{
	VUregsn->pipe = VUPIPE_FMAC;
	VUregsn->VFwrite = 0;
	VUregsn->VFread0 = 0;
	VUregsn->VFread1 = 0;
	VUregsn->VIwrite = 1u << 1u;
	VUregsn->VIread = 1u << REG_CLIP_FLAG;
}

static PCSX2_RELEASE_INLINE void vuRegsFCOR(const VURegs* VU, VURegsNum* VUregsn)
{
	VUregsn->pipe = VUPIPE_FMAC;
	VUregsn->VFwrite = 0;
	VUregsn->VFread0 = 0;
	VUregsn->VFread1 = 0;
	VUregsn->VIwrite = 1u << 1u;
	VUregsn->VIread = 1u << REG_CLIP_FLAG;
}

static PCSX2_RELEASE_INLINE void vuRegsFCSET(const VURegs* VU, VURegsNum* VUregsn)
{
	VUregsn->pipe = VUPIPE_FMAC;
	VUregsn->VFwrite = 0;
	VUregsn->VFread0 = 0;
	VUregsn->VFread1 = 0;
	VUregsn->VIwrite = 1u << REG_CLIP_FLAG;
	VUregsn->VIread = 0;
}

static PCSX2_RELEASE_INLINE void vuRegsFCGET(const VURegs* VU, VURegsNum* VUregsn)
{
	VUregsn->pipe = VUPIPE_FMAC;
	VUregsn->VFwrite = 0;
	VUregsn->VFread0 = 0;
	VUregsn->VFread1 = 0;
	VUregsn->VIwrite = 1u << _It_;
	VUregsn->VIread = 1u << REG_CLIP_FLAG;
}

static PCSX2_RELEASE_INLINE void vuRegsIBEQ(const VURegs* VU, VURegsNum* VUregsn)
{
	VUregsn->pipe = VUPIPE_BRANCH;
	VUregsn->VFwrite = 0;
	VUregsn->VFread0 = 0;
	VUregsn->VFread1 = 0;
	VUregsn->VIwrite = 0;
	VUregsn->VIread = (1u << _Is_) | (1u << _It_);
}

static PCSX2_RELEASE_INLINE void vuRegsIBGEZ(const VURegs* VU, VURegsNum* VUregsn)
{
	VUregsn->pipe = VUPIPE_BRANCH;
	VUregsn->VFwrite = 0;
	VUregsn->VFread0 = 0;
	VUregsn->VFread1 = 0;
	VUregsn->VIwrite = 0;
	VUregsn->VIread = 1u << _Is_;
}

static PCSX2_RELEASE_INLINE void vuRegsIBGTZ(const VURegs* VU, VURegsNum* VUregsn)
{
	VUregsn->pipe = VUPIPE_BRANCH;
	VUregsn->VFwrite = 0;
	VUregsn->VFread0 = 0;
	VUregsn->VFread1 = 0;
	VUregsn->VIwrite = 0;
	VUregsn->VIread = 1u << _Is_;
}

static PCSX2_RELEASE_INLINE void vuRegsIBLEZ(const VURegs* VU, VURegsNum* VUregsn)
{
	VUregsn->pipe = VUPIPE_BRANCH;
	VUregsn->VFwrite = 0;
	VUregsn->VFread0 = 0;
	VUregsn->VFread1 = 0;
	VUregsn->VIwrite = 0;
	VUregsn->VIread = 1u << _Is_;
}

static PCSX2_RELEASE_INLINE void vuRegsIBLTZ(const VURegs* VU, VURegsNum* VUregsn)
{
	VUregsn->pipe = VUPIPE_BRANCH;
	VUregsn->VFwrite = 0;
	VUregsn->VFread0 = 0;
	VUregsn->VFread1 = 0;
	VUregsn->VIwrite = 0;
	VUregsn->VIread = 1u << _Is_;
}

static PCSX2_RELEASE_INLINE void vuRegsIBNE(const VURegs* VU, VURegsNum* VUregsn)
{
	VUregsn->pipe = VUPIPE_BRANCH;
	VUregsn->VFwrite = 0;
	VUregsn->VFread0 = 0;
	VUregsn->VFread1 = 0;
	VUregsn->VIwrite = 0;
	VUregsn->VIread = (1u << _Is_) | (1u << _It_);
}

static PCSX2_RELEASE_INLINE void vuRegsB(const VURegs* VU, VURegsNum* VUregsn)
{
	VUregsn->pipe = VUPIPE_BRANCH;
	VUregsn->VFwrite = 0;
	VUregsn->VFread0 = 0;
	VUregsn->VFread1 = 0;
	VUregsn->VIwrite = 0;
	VUregsn->VIread = 0;
}

static PCSX2_RELEASE_INLINE void vuRegsBAL(const VURegs* VU, VURegsNum* VUregsn)
{
	VUregsn->pipe = VUPIPE_BRANCH;
	VUregsn->VFwrite = 0;
	VUregsn->VFread0 = 0;
	VUregsn->VFread1 = 0;
	VUregsn->VIwrite = 1u << _It_;
	VUregsn->VIread = 0;
}

static PCSX2_RELEASE_INLINE void vuRegsJR(const VURegs* VU, VURegsNum* VUregsn)
{
	VUregsn->pipe = VUPIPE_BRANCH;
	VUregsn->VFwrite = 0;
	VUregsn->VFread0 = 0;
	VUregsn->VFread1 = 0;
	VUregsn->VIwrite = 0;
	VUregsn->VIread = 1u << _Is_;
}

static PCSX2_RELEASE_INLINE void vuRegsJALR(const VURegs* VU, VURegsNum* VUregsn)
{
	VUregsn->pipe = VUPIPE_BRANCH;
	VUregsn->VFwrite = 0;
	VUregsn->VFread0 = 0;
	VUregsn->VFread1 = 0;
	VUregsn->VIwrite = 1u << _It_;
	VUregsn->VIread = 1u << _Is_;
}

static PCSX2_RELEASE_INLINE void vuRegsMFP(const VURegs* VU, VURegsNum* VUregsn)
{
	VUregsn->pipe = VUPIPE_FMAC;
	VUregsn->VFwrite = _Ft_;
	VUregsn->VFwxyzw = _XYZW;
	VUregsn->VFread0 = 0;
	VUregsn->VFread1 = 0;
	VUregsn->VIwrite = 0;
	VUregsn->VIread = 1u << REG_P;
}

static PCSX2_RELEASE_INLINE void vuRegsWAITP(const VURegs* VU, VURegsNum* VUregsn)
{
	VUregsn->pipe = VUPIPE_EFU;
	VUregsn->VFwrite = 0;
	VUregsn->VFread0 = 0;
	VUregsn->VFread1 = 0;
	VUregsn->VIwrite = 0;
	VUregsn->VIread = 0;
	VUregsn->cycles = 0;
}

VUREGS_PFS_xyzw(ESADD, 11);
VUREGS_PFS_xyzw(ERSADD, 18);
VUREGS_PFS_xyzw(ELENG, 18);
VUREGS_PFS_xyzw(ERLENG, 24);
VUREGS_PFS_xyzw(EATANxy, 54);
VUREGS_PFS_xyzw(EATANxz, 54);
VUREGS_PFS_xyzw(ESUM, 12);
VUREGS_PFS_fsf(ERCPR, 12);
VUREGS_PFS_fsf(ESQRT, 12);
VUREGS_PFS_fsf(ERSQRT, 18);
VUREGS_PFS_fsf(ESIN, 29);
VUREGS_PFS_fsf(EATAN, 54);
VUREGS_PFS_fsf(EEXP, 44);

static PCSX2_RELEASE_INLINE void vuRegsXITOP(const VURegs* VU, VURegsNum* VUregsn)
{
	VUregsn->pipe = VUPIPE_IALU;
	VUregsn->VFwrite = 0;
	VUregsn->VFread0 = 0;
	VUregsn->VFread1 = 0;
	VUregsn->VIwrite = 1u << _It_;
	VUregsn->VIread = 0;
	VUregsn->cycles = 0;
}

static PCSX2_RELEASE_INLINE void vuRegsXGKICK(const VURegs* VU, VURegsNum* VUregsn)
{
	VUregsn->pipe = VUPIPE_XGKICK;
	VUregsn->VFwrite = 0;
	VUregsn->VFread0 = 0;
	VUregsn->VFread1 = 0;
	VUregsn->VIwrite = 0;
	VUregsn->VIread = 1u << _Is_;
}

static PCSX2_RELEASE_INLINE void vuRegsXTOP(const VURegs* VU, VURegsNum* VUregsn)
{
	VUregsn->pipe = VUPIPE_IALU;
	VUregsn->VFwrite = 0;
	VUregsn->VFread0 = 0;
	VUregsn->VFread1 = 0;
	VUregsn->VIwrite = 1u << _It_;
	VUregsn->VIread = 0;
	VUregsn->cycles = 0;
}

// --------------------------------------------------------------------------------------
//  VU0
// --------------------------------------------------------------------------------------

/****************************************/
/*   VU Micromode Upper instructions    */
/****************************************/

static void VU0MI_ABS() { vuABS(&VU0); }
static void VU0MI_ADD() { vuADD(&VU0); }
static void VU0MI_ADDi() { vuADDi(&VU0); }
static void VU0MI_ADDq() { vuADDq(&VU0); }
static void VU0MI_ADDx() { vuADDx(&VU0); }
static void VU0MI_ADDy() { vuADDy(&VU0); }
static void VU0MI_ADDz() { vuADDz(&VU0); }
static void VU0MI_ADDw() { vuADDw(&VU0); }
static void VU0MI_ADDA() { vuADDA(&VU0); }
static void VU0MI_ADDAi() { vuADDAi(&VU0); }
static void VU0MI_ADDAq() { vuADDAq(&VU0); }
static void VU0MI_ADDAx() { vuADDAx(&VU0); }
static void VU0MI_ADDAy() { vuADDAy(&VU0); }
static void VU0MI_ADDAz() { vuADDAz(&VU0); }
static void VU0MI_ADDAw() { vuADDAw(&VU0); }
static void VU0MI_SUB() { vuSUB(&VU0); }
static void VU0MI_SUBi() { vuSUBi(&VU0); }
static void VU0MI_SUBq() { vuSUBq(&VU0); }
static void VU0MI_SUBx() { vuSUBx(&VU0); }
static void VU0MI_SUBy() { vuSUBy(&VU0); }
static void VU0MI_SUBz() { vuSUBz(&VU0); }
static void VU0MI_SUBw() { vuSUBw(&VU0); }
static void VU0MI_SUBA() { vuSUBA(&VU0); }
static void VU0MI_SUBAi() { vuSUBAi(&VU0); }
static void VU0MI_SUBAq() { vuSUBAq(&VU0); }
static void VU0MI_SUBAx() { vuSUBAx(&VU0); }
static void VU0MI_SUBAy() { vuSUBAy(&VU0); }
static void VU0MI_SUBAz() { vuSUBAz(&VU0); }
static void VU0MI_SUBAw() { vuSUBAw(&VU0); }
static void VU0MI_MUL() { vuMUL(&VU0); }
static void VU0MI_MULi() { vuMULi(&VU0); }
static void VU0MI_MULq() { vuMULq(&VU0); }
static void VU0MI_MULx() { vuMULx(&VU0); }
static void VU0MI_MULy() { vuMULy(&VU0); }
static void VU0MI_MULz() { vuMULz(&VU0); }
static void VU0MI_MULw() { vuMULw(&VU0); }
static void VU0MI_MULA() { vuMULA(&VU0); }
static void VU0MI_MULAi() { vuMULAi(&VU0); }
static void VU0MI_MULAq() { vuMULAq(&VU0); }
static void VU0MI_MULAx() { vuMULAx(&VU0); }
static void VU0MI_MULAy() { vuMULAy(&VU0); }
static void VU0MI_MULAz() { vuMULAz(&VU0); }
static void VU0MI_MULAw() { vuMULAw(&VU0); }
static void VU0MI_MADD() { vuMADD(&VU0); }
static void VU0MI_MADDi() { vuMADDi(&VU0); }
static void VU0MI_MADDq() { vuMADDq(&VU0); }
static void VU0MI_MADDx() { vuMADDx(&VU0); }
static void VU0MI_MADDy() { vuMADDy(&VU0); }
static void VU0MI_MADDz() { vuMADDz(&VU0); }
static void VU0MI_MADDw() { vuMADDw(&VU0); }
static void VU0MI_MADDA() { vuMADDA(&VU0); }
static void VU0MI_MADDAi() { vuMADDAi(&VU0); }
static void VU0MI_MADDAq() { vuMADDAq(&VU0); }
static void VU0MI_MADDAx() { vuMADDAx(&VU0); }
static void VU0MI_MADDAy() { vuMADDAy(&VU0); }
static void VU0MI_MADDAz() { vuMADDAz(&VU0); }
static void VU0MI_MADDAw() { vuMADDAw(&VU0); }
static void VU0MI_MSUB() { vuMSUB(&VU0); }
static void VU0MI_MSUBi() { vuMSUBi(&VU0); }
static void VU0MI_MSUBq() { vuMSUBq(&VU0); }
static void VU0MI_MSUBx() { vuMSUBx(&VU0); }
static void VU0MI_MSUBy() { vuMSUBy(&VU0); }
static void VU0MI_MSUBz() { vuMSUBz(&VU0); }
static void VU0MI_MSUBw() { vuMSUBw(&VU0); }
static void VU0MI_MSUBA() { vuMSUBA(&VU0); }
static void VU0MI_MSUBAi() { vuMSUBAi(&VU0); }
static void VU0MI_MSUBAq() { vuMSUBAq(&VU0); }
static void VU0MI_MSUBAx() { vuMSUBAx(&VU0); }
static void VU0MI_MSUBAy() { vuMSUBAy(&VU0); }
static void VU0MI_MSUBAz() { vuMSUBAz(&VU0); }
static void VU0MI_MSUBAw() { vuMSUBAw(&VU0); }
static void VU0MI_MAX() { vuMAX(&VU0); }
static void VU0MI_MAXi() { vuMAXi(&VU0); }
static void VU0MI_MAXx() { vuMAXx(&VU0); }
static void VU0MI_MAXy() { vuMAXy(&VU0); }
static void VU0MI_MAXz() { vuMAXz(&VU0); }
static void VU0MI_MAXw() { vuMAXw(&VU0); }
static void VU0MI_MINI() { vuMINI(&VU0); }
static void VU0MI_MINIi() { vuMINIi(&VU0); }
static void VU0MI_MINIx() { vuMINIx(&VU0); }
static void VU0MI_MINIy() { vuMINIy(&VU0); }
static void VU0MI_MINIz() { vuMINIz(&VU0); }
static void VU0MI_MINIw() { vuMINIw(&VU0); }
static void VU0MI_OPMULA() { vuOPMULA(&VU0); }
static void VU0MI_OPMSUB() { vuOPMSUB(&VU0); }
static void VU0MI_NOP() { vuNOP(&VU0); }
static void VU0MI_FTOI0() { vuFTOI0(&VU0); }
static void VU0MI_FTOI4() { vuFTOI4(&VU0); }
static void VU0MI_FTOI12() { vuFTOI12(&VU0); }
static void VU0MI_FTOI15() { vuFTOI15(&VU0); }
static void VU0MI_ITOF0() { vuITOF0(&VU0); }
static void VU0MI_ITOF4() { vuITOF4(&VU0); }
static void VU0MI_ITOF12() { vuITOF12(&VU0); }
static void VU0MI_ITOF15() { vuITOF15(&VU0); }
static void VU0MI_CLIP() { vuCLIP(&VU0); }

/*****************************************/
/*   VU Micromode Lower instructions    */
/*****************************************/

static void VU0MI_DIV() { vuDIV(&VU0); }
static void VU0MI_SQRT() { vuSQRT(&VU0); }
static void VU0MI_RSQRT() { vuRSQRT(&VU0); }
static void VU0MI_IADD() { vuIADD(&VU0); }
static void VU0MI_IADDI() { vuIADDI(&VU0); }
static void VU0MI_IADDIU() { vuIADDIU(&VU0); }
static void VU0MI_IAND() { vuIAND(&VU0); }
static void VU0MI_IOR() { vuIOR(&VU0); }
static void VU0MI_ISUB() { vuISUB(&VU0); }
static void VU0MI_ISUBIU() { vuISUBIU(&VU0); }
static void VU0MI_MOVE() { vuMOVE(&VU0); }
static void VU0MI_MFIR() { vuMFIR(&VU0); }
static void VU0MI_MTIR() { vuMTIR(&VU0); }
static void VU0MI_MR32() { vuMR32(&VU0); }
static void VU0MI_LQ() { vuLQ(&VU0); }
static void VU0MI_LQD() { vuLQD(&VU0); }
static void VU0MI_LQI() { vuLQI(&VU0); }
static void VU0MI_SQ() { vuSQ(&VU0); }
static void VU0MI_SQD() { vuSQD(&VU0); }
static void VU0MI_SQI() { vuSQI(&VU0); }
static void VU0MI_ILW() { vuILW(&VU0); }
static void VU0MI_ISW() { vuISW(&VU0); }
static void VU0MI_ILWR() { vuILWR(&VU0); }
static void VU0MI_ISWR() { vuISWR(&VU0); }
static void VU0MI_RINIT() { vuRINIT(&VU0); }
static void VU0MI_RGET() { vuRGET(&VU0); }
static void VU0MI_RNEXT() { vuRNEXT(&VU0); }
static void VU0MI_RXOR() { vuRXOR(&VU0); }
static void VU0MI_WAITQ() { vuWAITQ(&VU0); }
static void VU0MI_FSAND() { vuFSAND(&VU0); }
static void VU0MI_FSEQ() { vuFSEQ(&VU0); }
static void VU0MI_FSOR() { vuFSOR(&VU0); }
static void VU0MI_FSSET() { vuFSSET(&VU0); }
static void VU0MI_FMAND() { vuFMAND(&VU0); }
static void VU0MI_FMEQ() { vuFMEQ(&VU0); }
static void VU0MI_FMOR() { vuFMOR(&VU0); }
static void VU0MI_FCAND() { vuFCAND(&VU0); }
static void VU0MI_FCEQ() { vuFCEQ(&VU0); }
static void VU0MI_FCOR() { vuFCOR(&VU0); }
static void VU0MI_FCSET() { vuFCSET(&VU0); }
static void VU0MI_FCGET() { vuFCGET(&VU0); }
static void VU0MI_IBEQ() { vuIBEQ(&VU0); }
static void VU0MI_IBGEZ() { vuIBGEZ(&VU0); }
static void VU0MI_IBGTZ() { vuIBGTZ(&VU0); }
static void VU0MI_IBLTZ() { vuIBLTZ(&VU0); }
static void VU0MI_IBLEZ() { vuIBLEZ(&VU0); }
static void VU0MI_IBNE() { vuIBNE(&VU0); }
static void VU0MI_B() { vuB(&VU0); }
static void VU0MI_BAL() { vuBAL(&VU0); }
static void VU0MI_JR() { vuJR(&VU0); }
static void VU0MI_JALR() { vuJALR(&VU0); }
static void VU0MI_MFP() { vuMFP(&VU0); }
static void VU0MI_WAITP() { vuWAITP(&VU0); }
static void VU0MI_ESADD() { vuESADD(&VU0); }
static void VU0MI_ERSADD() { vuERSADD(&VU0); }
static void VU0MI_ELENG() { vuELENG(&VU0); }
static void VU0MI_ERLENG() { vuERLENG(&VU0); }
static void VU0MI_EATANxy() { vuEATANxy(&VU0); }
static void VU0MI_EATANxz() { vuEATANxz(&VU0); }
static void VU0MI_ESUM() { vuESUM(&VU0); }
static void VU0MI_ERCPR() { vuERCPR(&VU0); }
static void VU0MI_ESQRT() { vuESQRT(&VU0); }
static void VU0MI_ERSQRT() { vuERSQRT(&VU0); }
static void VU0MI_ESIN() { vuESIN(&VU0); }
static void VU0MI_EATAN() { vuEATAN(&VU0); }
static void VU0MI_EEXP() { vuEEXP(&VU0); }
static void VU0MI_XITOP() { vuXITOP(&VU0); }
static void VU0MI_XGKICK() {}
static void VU0MI_XTOP() {}

/****************************************/
/*   VU Micromode Upper instructions    */
/****************************************/

static void VU0regsMI_ABS(VURegsNum* VUregsn) { _vuRegsABS(&VU0, VUregsn); }
static void VU0regsMI_ADD(VURegsNum* VUregsn) { _vuRegsADD(&VU0, VUregsn); }
static void VU0regsMI_ADDi(VURegsNum* VUregsn) { _vuRegsADDi(&VU0, VUregsn); }
static void VU0regsMI_ADDq(VURegsNum* VUregsn) { _vuRegsADDq(&VU0, VUregsn); }
static void VU0regsMI_ADDx(VURegsNum* VUregsn) { _vuRegsADDx(&VU0, VUregsn); }
static void VU0regsMI_ADDy(VURegsNum* VUregsn) { _vuRegsADDy(&VU0, VUregsn); }
static void VU0regsMI_ADDz(VURegsNum* VUregsn) { _vuRegsADDz(&VU0, VUregsn); }
static void VU0regsMI_ADDw(VURegsNum* VUregsn) { _vuRegsADDw(&VU0, VUregsn); }
static void VU0regsMI_ADDA(VURegsNum* VUregsn) { _vuRegsADDA(&VU0, VUregsn); }
static void VU0regsMI_ADDAi(VURegsNum* VUregsn) { _vuRegsADDAi(&VU0, VUregsn); }
static void VU0regsMI_ADDAq(VURegsNum* VUregsn) { _vuRegsADDAq(&VU0, VUregsn); }
static void VU0regsMI_ADDAx(VURegsNum* VUregsn) { _vuRegsADDAx(&VU0, VUregsn); }
static void VU0regsMI_ADDAy(VURegsNum* VUregsn) { _vuRegsADDAy(&VU0, VUregsn); }
static void VU0regsMI_ADDAz(VURegsNum* VUregsn) { _vuRegsADDAz(&VU0, VUregsn); }
static void VU0regsMI_ADDAw(VURegsNum* VUregsn) { _vuRegsADDAw(&VU0, VUregsn); }
static void VU0regsMI_SUB(VURegsNum* VUregsn) { _vuRegsSUB(&VU0, VUregsn); }
static void VU0regsMI_SUBi(VURegsNum* VUregsn) { _vuRegsSUBi(&VU0, VUregsn); }
static void VU0regsMI_SUBq(VURegsNum* VUregsn) { _vuRegsSUBq(&VU0, VUregsn); }
static void VU0regsMI_SUBx(VURegsNum* VUregsn) { _vuRegsSUBx(&VU0, VUregsn); }
static void VU0regsMI_SUBy(VURegsNum* VUregsn) { _vuRegsSUBy(&VU0, VUregsn); }
static void VU0regsMI_SUBz(VURegsNum* VUregsn) { _vuRegsSUBz(&VU0, VUregsn); }
static void VU0regsMI_SUBw(VURegsNum* VUregsn) { _vuRegsSUBw(&VU0, VUregsn); }
static void VU0regsMI_SUBA(VURegsNum* VUregsn) { _vuRegsSUBA(&VU0, VUregsn); }
static void VU0regsMI_SUBAi(VURegsNum* VUregsn) { _vuRegsSUBAi(&VU0, VUregsn); }
static void VU0regsMI_SUBAq(VURegsNum* VUregsn) { _vuRegsSUBAq(&VU0, VUregsn); }
static void VU0regsMI_SUBAx(VURegsNum* VUregsn) { _vuRegsSUBAx(&VU0, VUregsn); }
static void VU0regsMI_SUBAy(VURegsNum* VUregsn) { _vuRegsSUBAy(&VU0, VUregsn); }
static void VU0regsMI_SUBAz(VURegsNum* VUregsn) { _vuRegsSUBAz(&VU0, VUregsn); }
static void VU0regsMI_SUBAw(VURegsNum* VUregsn) { _vuRegsSUBAw(&VU0, VUregsn); }
static void VU0regsMI_MUL(VURegsNum* VUregsn) { _vuRegsMUL(&VU0, VUregsn); }
static void VU0regsMI_MULi(VURegsNum* VUregsn) { _vuRegsMULi(&VU0, VUregsn); }
static void VU0regsMI_MULq(VURegsNum* VUregsn) { _vuRegsMULq(&VU0, VUregsn); }
static void VU0regsMI_MULx(VURegsNum* VUregsn) { _vuRegsMULx(&VU0, VUregsn); }
static void VU0regsMI_MULy(VURegsNum* VUregsn) { _vuRegsMULy(&VU0, VUregsn); }
static void VU0regsMI_MULz(VURegsNum* VUregsn) { _vuRegsMULz(&VU0, VUregsn); }
static void VU0regsMI_MULw(VURegsNum* VUregsn) { _vuRegsMULw(&VU0, VUregsn); }
static void VU0regsMI_MULA(VURegsNum* VUregsn) { _vuRegsMULA(&VU0, VUregsn); }
static void VU0regsMI_MULAi(VURegsNum* VUregsn) { _vuRegsMULAi(&VU0, VUregsn); }
static void VU0regsMI_MULAq(VURegsNum* VUregsn) { _vuRegsMULAq(&VU0, VUregsn); }
static void VU0regsMI_MULAx(VURegsNum* VUregsn) { _vuRegsMULAx(&VU0, VUregsn); }
static void VU0regsMI_MULAy(VURegsNum* VUregsn) { _vuRegsMULAy(&VU0, VUregsn); }
static void VU0regsMI_MULAz(VURegsNum* VUregsn) { _vuRegsMULAz(&VU0, VUregsn); }
static void VU0regsMI_MULAw(VURegsNum* VUregsn) { _vuRegsMULAw(&VU0, VUregsn); }
static void VU0regsMI_MADD(VURegsNum* VUregsn) { _vuRegsMADD(&VU0, VUregsn); }
static void VU0regsMI_MADDi(VURegsNum* VUregsn) { _vuRegsMADDi(&VU0, VUregsn); }
static void VU0regsMI_MADDq(VURegsNum* VUregsn) { _vuRegsMADDq(&VU0, VUregsn); }
static void VU0regsMI_MADDx(VURegsNum* VUregsn) { _vuRegsMADDx(&VU0, VUregsn); }
static void VU0regsMI_MADDy(VURegsNum* VUregsn) { _vuRegsMADDy(&VU0, VUregsn); }
static void VU0regsMI_MADDz(VURegsNum* VUregsn) { _vuRegsMADDz(&VU0, VUregsn); }
static void VU0regsMI_MADDw(VURegsNum* VUregsn) { vuRegsMADDw(&VU0, VUregsn); }
static void VU0regsMI_MADDA(VURegsNum* VUregsn) { _vuRegsMADDA(&VU0, VUregsn); }
static void VU0regsMI_MADDAi(VURegsNum* VUregsn) { _vuRegsMADDAi(&VU0, VUregsn); }
static void VU0regsMI_MADDAq(VURegsNum* VUregsn) { _vuRegsMADDAq(&VU0, VUregsn); }
static void VU0regsMI_MADDAx(VURegsNum* VUregsn) { _vuRegsMADDAx(&VU0, VUregsn); }
static void VU0regsMI_MADDAy(VURegsNum* VUregsn) { _vuRegsMADDAy(&VU0, VUregsn); }
static void VU0regsMI_MADDAz(VURegsNum* VUregsn) { _vuRegsMADDAz(&VU0, VUregsn); }
static void VU0regsMI_MADDAw(VURegsNum* VUregsn) { _vuRegsMADDAw(&VU0, VUregsn); }
static void VU0regsMI_MSUB(VURegsNum* VUregsn) { _vuRegsMSUB(&VU0, VUregsn); }
static void VU0regsMI_MSUBi(VURegsNum* VUregsn) { _vuRegsMSUBi(&VU0, VUregsn); }
static void VU0regsMI_MSUBq(VURegsNum* VUregsn) { _vuRegsMSUBq(&VU0, VUregsn); }
static void VU0regsMI_MSUBx(VURegsNum* VUregsn) { _vuRegsMSUBx(&VU0, VUregsn); }
static void VU0regsMI_MSUBy(VURegsNum* VUregsn) { _vuRegsMSUBy(&VU0, VUregsn); }
static void VU0regsMI_MSUBz(VURegsNum* VUregsn) { _vuRegsMSUBz(&VU0, VUregsn); }
static void VU0regsMI_MSUBw(VURegsNum* VUregsn) { _vuRegsMSUBw(&VU0, VUregsn); }
static void VU0regsMI_MSUBA(VURegsNum* VUregsn) { _vuRegsMSUBA(&VU0, VUregsn); }
static void VU0regsMI_MSUBAi(VURegsNum* VUregsn) { _vuRegsMSUBAi(&VU0, VUregsn); }
static void VU0regsMI_MSUBAq(VURegsNum* VUregsn) { _vuRegsMSUBAq(&VU0, VUregsn); }
static void VU0regsMI_MSUBAx(VURegsNum* VUregsn) { _vuRegsMSUBAx(&VU0, VUregsn); }
static void VU0regsMI_MSUBAy(VURegsNum* VUregsn) { _vuRegsMSUBAy(&VU0, VUregsn); }
static void VU0regsMI_MSUBAz(VURegsNum* VUregsn) { _vuRegsMSUBAz(&VU0, VUregsn); }
static void VU0regsMI_MSUBAw(VURegsNum* VUregsn) { _vuRegsMSUBAw(&VU0, VUregsn); }
static void VU0regsMI_MAX(VURegsNum* VUregsn) { _vuRegsMAX(&VU0, VUregsn); }
static void VU0regsMI_MAXi(VURegsNum* VUregsn) { _vuRegsMAXi(&VU0, VUregsn); }
static void VU0regsMI_MAXx(VURegsNum* VUregsn) { vuRegsMAXx(&VU0, VUregsn); }
static void VU0regsMI_MAXy(VURegsNum* VUregsn) { vuRegsMAXy(&VU0, VUregsn); }
static void VU0regsMI_MAXz(VURegsNum* VUregsn) { vuRegsMAXz(&VU0, VUregsn); }
static void VU0regsMI_MAXw(VURegsNum* VUregsn) { vuRegsMAXw(&VU0, VUregsn); }
static void VU0regsMI_MINI(VURegsNum* VUregsn) { _vuRegsMINI(&VU0, VUregsn); }
static void VU0regsMI_MINIi(VURegsNum* VUregsn) { _vuRegsMINIi(&VU0, VUregsn); }
static void VU0regsMI_MINIx(VURegsNum* VUregsn) { _vuRegsMINIx(&VU0, VUregsn); }
static void VU0regsMI_MINIy(VURegsNum* VUregsn) { _vuRegsMINIy(&VU0, VUregsn); }
static void VU0regsMI_MINIz(VURegsNum* VUregsn) { _vuRegsMINIz(&VU0, VUregsn); }
static void VU0regsMI_MINIw(VURegsNum* VUregsn) { _vuRegsMINIw(&VU0, VUregsn); }
static void VU0regsMI_OPMULA(VURegsNum* VUregsn) { vuRegsOPMULA(&VU0, VUregsn); }
static void VU0regsMI_OPMSUB(VURegsNum* VUregsn) { vuRegsOPMSUB(&VU0, VUregsn); }
static void VU0regsMI_NOP(VURegsNum* VUregsn) { vuRegsNOP(&VU0, VUregsn); }
static void VU0regsMI_FTOI0(VURegsNum* VUregsn) { _vuRegsFTOI0(&VU0, VUregsn); }
static void VU0regsMI_FTOI4(VURegsNum* VUregsn) { _vuRegsFTOI4(&VU0, VUregsn); }
static void VU0regsMI_FTOI12(VURegsNum* VUregsn) { _vuRegsFTOI12(&VU0, VUregsn); }
static void VU0regsMI_FTOI15(VURegsNum* VUregsn) { _vuRegsFTOI15(&VU0, VUregsn); }
static void VU0regsMI_ITOF0(VURegsNum* VUregsn) { _vuRegsITOF0(&VU0, VUregsn); }
static void VU0regsMI_ITOF4(VURegsNum* VUregsn) { _vuRegsITOF4(&VU0, VUregsn); }
static void VU0regsMI_ITOF12(VURegsNum* VUregsn) { _vuRegsITOF12(&VU0, VUregsn); }
static void VU0regsMI_ITOF15(VURegsNum* VUregsn) { _vuRegsITOF15(&VU0, VUregsn); }
static void VU0regsMI_CLIP(VURegsNum* VUregsn) { vuRegsCLIP(&VU0, VUregsn); }

/*****************************************/
/*   VU Micromode Lower instructions    */
/*****************************************/

static void VU0regsMI_DIV(VURegsNum* VUregsn) { vuRegsDIV(&VU0, VUregsn); }
static void VU0regsMI_SQRT(VURegsNum* VUregsn) { vuRegsSQRT(&VU0, VUregsn); }
static void VU0regsMI_RSQRT(VURegsNum* VUregsn) { vuRegsRSQRT(&VU0, VUregsn); }
static void VU0regsMI_IADD(VURegsNum* VUregsn) { _vuRegsIADD(&VU0, VUregsn); }
static void VU0regsMI_IADDI(VURegsNum* VUregsn) { _vuRegsIADDI(&VU0, VUregsn); }
static void VU0regsMI_IADDIU(VURegsNum* VUregsn) { _vuRegsIADDIU(&VU0, VUregsn); }
static void VU0regsMI_IAND(VURegsNum* VUregsn) { _vuRegsIAND(&VU0, VUregsn); }
static void VU0regsMI_IOR(VURegsNum* VUregsn) { _vuRegsIOR(&VU0, VUregsn); }
static void VU0regsMI_ISUB(VURegsNum* VUregsn) { _vuRegsISUB(&VU0, VUregsn); }
static void VU0regsMI_ISUBIU(VURegsNum* VUregsn) { _vuRegsISUBIU(&VU0, VUregsn); }
static void VU0regsMI_MOVE(VURegsNum* VUregsn) { vuRegsMOVE(&VU0, VUregsn); }
static void VU0regsMI_MFIR(VURegsNum* VUregsn) { vuRegsMFIR(&VU0, VUregsn); }
static void VU0regsMI_MTIR(VURegsNum* VUregsn) { vuRegsMTIR(&VU0, VUregsn); }
static void VU0regsMI_MR32(VURegsNum* VUregsn) { vuRegsMR32(&VU0, VUregsn); }
static void VU0regsMI_LQ(VURegsNum* VUregsn) { vuRegsLQ(&VU0, VUregsn); }
static void VU0regsMI_LQD(VURegsNum* VUregsn) { vuRegsLQD(&VU0, VUregsn); }
static void VU0regsMI_LQI(VURegsNum* VUregsn) { vuRegsLQI(&VU0, VUregsn); }
static void VU0regsMI_SQ(VURegsNum* VUregsn) { vuRegsSQ(&VU0, VUregsn); }
static void VU0regsMI_SQD(VURegsNum* VUregsn) { vuRegsSQD(&VU0, VUregsn); }
static void VU0regsMI_SQI(VURegsNum* VUregsn) { vuRegsSQI(&VU0, VUregsn); }
static void VU0regsMI_ILW(VURegsNum* VUregsn) { vuRegsILW(&VU0, VUregsn); }
static void VU0regsMI_ISW(VURegsNum* VUregsn) { vuRegsISW(&VU0, VUregsn); }
static void VU0regsMI_ILWR(VURegsNum* VUregsn) { vuRegsILWR(&VU0, VUregsn); }
static void VU0regsMI_ISWR(VURegsNum* VUregsn) { vuRegsISWR(&VU0, VUregsn); }
static void VU0regsMI_RINIT(VURegsNum* VUregsn) { vuRegsRINIT(&VU0, VUregsn); }
static void VU0regsMI_RGET(VURegsNum* VUregsn) { vuRegsRGET(&VU0, VUregsn); }
static void VU0regsMI_RNEXT(VURegsNum* VUregsn) { vuRegsRNEXT(&VU0, VUregsn); }
static void VU0regsMI_RXOR(VURegsNum* VUregsn) { vuRegsRXOR(&VU0, VUregsn); }
static void VU0regsMI_WAITQ(VURegsNum* VUregsn) { vuRegsWAITQ(&VU0, VUregsn); }
static void VU0regsMI_FSAND(VURegsNum* VUregsn) { vuRegsFSAND(&VU0, VUregsn); }
static void VU0regsMI_FSEQ(VURegsNum* VUregsn) { vuRegsFSEQ(&VU0, VUregsn); }
static void VU0regsMI_FSOR(VURegsNum* VUregsn) { vuRegsFSOR(&VU0, VUregsn); }
static void VU0regsMI_FSSET(VURegsNum* VUregsn) { vuRegsFSSET(&VU0, VUregsn); }
static void VU0regsMI_FMAND(VURegsNum* VUregsn) { vuRegsFMAND(&VU0, VUregsn); }
static void VU0regsMI_FMEQ(VURegsNum* VUregsn) { vuRegsFMEQ(&VU0, VUregsn); }
static void VU0regsMI_FMOR(VURegsNum* VUregsn) { vuRegsFMOR(&VU0, VUregsn); }
static void VU0regsMI_FCAND(VURegsNum* VUregsn) { vuRegsFCAND(&VU0, VUregsn); }
static void VU0regsMI_FCEQ(VURegsNum* VUregsn) { vuRegsFCEQ(&VU0, VUregsn); }
static void VU0regsMI_FCOR(VURegsNum* VUregsn) { vuRegsFCOR(&VU0, VUregsn); }
static void VU0regsMI_FCSET(VURegsNum* VUregsn) { vuRegsFCSET(&VU0, VUregsn); }
static void VU0regsMI_FCGET(VURegsNum* VUregsn) { vuRegsFCGET(&VU0, VUregsn); }
static void VU0regsMI_IBEQ(VURegsNum* VUregsn) { vuRegsIBEQ(&VU0, VUregsn); }
static void VU0regsMI_IBGEZ(VURegsNum* VUregsn) { vuRegsIBGEZ(&VU0, VUregsn); }
static void VU0regsMI_IBGTZ(VURegsNum* VUregsn) { vuRegsIBGTZ(&VU0, VUregsn); }
static void VU0regsMI_IBLTZ(VURegsNum* VUregsn) { vuRegsIBLTZ(&VU0, VUregsn); }
static void VU0regsMI_IBLEZ(VURegsNum* VUregsn) { vuRegsIBLEZ(&VU0, VUregsn); }
static void VU0regsMI_IBNE(VURegsNum* VUregsn) { vuRegsIBNE(&VU0, VUregsn); }
static void VU0regsMI_B(VURegsNum* VUregsn) { vuRegsB(&VU0, VUregsn); }
static void VU0regsMI_BAL(VURegsNum* VUregsn) { vuRegsBAL(&VU0, VUregsn); }
static void VU0regsMI_JR(VURegsNum* VUregsn) { vuRegsJR(&VU0, VUregsn); }
static void VU0regsMI_JALR(VURegsNum* VUregsn) { vuRegsJALR(&VU0, VUregsn); }
static void VU0regsMI_MFP(VURegsNum* VUregsn) { vuRegsMFP(&VU0, VUregsn); }
static void VU0regsMI_WAITP(VURegsNum* VUregsn) { vuRegsWAITP(&VU0, VUregsn); }
static void VU0regsMI_ESADD(VURegsNum* VUregsn) { _vuRegsESADD(&VU0, VUregsn); }
static void VU0regsMI_ERSADD(VURegsNum* VUregsn) { _vuRegsERSADD(&VU0, VUregsn); }
static void VU0regsMI_ELENG(VURegsNum* VUregsn) { _vuRegsELENG(&VU0, VUregsn); }
static void VU0regsMI_ERLENG(VURegsNum* VUregsn) { _vuRegsERLENG(&VU0, VUregsn); }
static void VU0regsMI_EATANxy(VURegsNum* VUregsn) { _vuRegsEATANxy(&VU0, VUregsn); }
static void VU0regsMI_EATANxz(VURegsNum* VUregsn) { _vuRegsEATANxz(&VU0, VUregsn); }
static void VU0regsMI_ESUM(VURegsNum* VUregsn) { _vuRegsESUM(&VU0, VUregsn); }
static void VU0regsMI_ERCPR(VURegsNum* VUregsn) { _vuRegsERCPR(&VU0, VUregsn); }
static void VU0regsMI_ESQRT(VURegsNum* VUregsn) { _vuRegsESQRT(&VU0, VUregsn); }
static void VU0regsMI_ERSQRT(VURegsNum* VUregsn) { _vuRegsERSQRT(&VU0, VUregsn); }
static void VU0regsMI_ESIN(VURegsNum* VUregsn) { _vuRegsESIN(&VU0, VUregsn); }
static void VU0regsMI_EATAN(VURegsNum* VUregsn) { _vuRegsEATAN(&VU0, VUregsn); }
static void VU0regsMI_EEXP(VURegsNum* VUregsn) { _vuRegsEEXP(&VU0, VUregsn); }
static void VU0regsMI_XITOP(VURegsNum* VUregsn) { vuRegsXITOP(&VU0, VUregsn); }
static void VU0regsMI_XGKICK(VURegsNum* VUregsn) { vuRegsXGKICK(&VU0, VUregsn); }
static void VU0regsMI_XTOP(VURegsNum* VUregsn) { vuRegsXTOP(&VU0, VUregsn); }

void VU0unknown()
{
	pxFail("Unknown VU micromode opcode called");
	CPU_LOG("Unknown VU micromode opcode called");
}

static void VU0regsunknown(VURegsNum*)
{
	pxFail("Unknown VU micromode opcode called");
	CPU_LOG("Unknown VU micromode opcode called");
}

// --------------------------------------------------------------------------------------
//  VU1
// --------------------------------------------------------------------------------------

/****************************************/
/*   VU Micromode Upper instructions    */
/****************************************/

static void VU1MI_ABS() { vuABS(&VU1); }
static void VU1MI_ADD() { vuADD(&VU1); }
static void VU1MI_ADDi() { vuADDi(&VU1); }
static void VU1MI_ADDq() { vuADDq(&VU1); }
static void VU1MI_ADDx() { vuADDx(&VU1); }
static void VU1MI_ADDy() { vuADDy(&VU1); }
static void VU1MI_ADDz() { vuADDz(&VU1); }
static void VU1MI_ADDw() { vuADDw(&VU1); }
static void VU1MI_ADDA() { vuADDA(&VU1); }
static void VU1MI_ADDAi() { vuADDAi(&VU1); }
static void VU1MI_ADDAq() { vuADDAq(&VU1); }
static void VU1MI_ADDAx() { vuADDAx(&VU1); }
static void VU1MI_ADDAy() { vuADDAy(&VU1); }
static void VU1MI_ADDAz() { vuADDAz(&VU1); }
static void VU1MI_ADDAw() { vuADDAw(&VU1); }
static void VU1MI_SUB() { vuSUB(&VU1); }
static void VU1MI_SUBi() { vuSUBi(&VU1); }
static void VU1MI_SUBq() { vuSUBq(&VU1); }
static void VU1MI_SUBx() { vuSUBx(&VU1); }
static void VU1MI_SUBy() { vuSUBy(&VU1); }
static void VU1MI_SUBz() { vuSUBz(&VU1); }
static void VU1MI_SUBw() { vuSUBw(&VU1); }
static void VU1MI_SUBA() { vuSUBA(&VU1); }
static void VU1MI_SUBAi() { vuSUBAi(&VU1); }
static void VU1MI_SUBAq() { vuSUBAq(&VU1); }
static void VU1MI_SUBAx() { vuSUBAx(&VU1); }
static void VU1MI_SUBAy() { vuSUBAy(&VU1); }
static void VU1MI_SUBAz() { vuSUBAz(&VU1); }
static void VU1MI_SUBAw() { vuSUBAw(&VU1); }
static void VU1MI_MUL() { vuMUL(&VU1); }
static void VU1MI_MULi() { vuMULi(&VU1); }
static void VU1MI_MULq() { vuMULq(&VU1); }
static void VU1MI_MULx() { vuMULx(&VU1); }
static void VU1MI_MULy() { vuMULy(&VU1); }
static void VU1MI_MULz() { vuMULz(&VU1); }
static void VU1MI_MULw() { vuMULw(&VU1); }
static void VU1MI_MULA() { vuMULA(&VU1); }
static void VU1MI_MULAi() { vuMULAi(&VU1); }
static void VU1MI_MULAq() { vuMULAq(&VU1); }
static void VU1MI_MULAx() { vuMULAx(&VU1); }
static void VU1MI_MULAy() { vuMULAy(&VU1); }
static void VU1MI_MULAz() { vuMULAz(&VU1); }
static void VU1MI_MULAw() { vuMULAw(&VU1); }
static void VU1MI_MADD() { vuMADD(&VU1); }
static void VU1MI_MADDi() { vuMADDi(&VU1); }
static void VU1MI_MADDq() { vuMADDq(&VU1); }
static void VU1MI_MADDx() { vuMADDx(&VU1); }
static void VU1MI_MADDy() { vuMADDy(&VU1); }
static void VU1MI_MADDz() { vuMADDz(&VU1); }
static void VU1MI_MADDw() { vuMADDw(&VU1); }
static void VU1MI_MADDA() { vuMADDA(&VU1); }
static void VU1MI_MADDAi() { vuMADDAi(&VU1); }
static void VU1MI_MADDAq() { vuMADDAq(&VU1); }
static void VU1MI_MADDAx() { vuMADDAx(&VU1); }
static void VU1MI_MADDAy() { vuMADDAy(&VU1); }
static void VU1MI_MADDAz() { vuMADDAz(&VU1); }
static void VU1MI_MADDAw() { vuMADDAw(&VU1); }
static void VU1MI_MSUB() { vuMSUB(&VU1); }
static void VU1MI_MSUBi() { vuMSUBi(&VU1); }
static void VU1MI_MSUBq() { vuMSUBq(&VU1); }
static void VU1MI_MSUBx() { vuMSUBx(&VU1); }
static void VU1MI_MSUBy() { vuMSUBy(&VU1); }
static void VU1MI_MSUBz() { vuMSUBz(&VU1); }
static void VU1MI_MSUBw() { vuMSUBw(&VU1); }
static void VU1MI_MSUBA() { vuMSUBA(&VU1); }
static void VU1MI_MSUBAi() { vuMSUBAi(&VU1); }
static void VU1MI_MSUBAq() { vuMSUBAq(&VU1); }
static void VU1MI_MSUBAx() { vuMSUBAx(&VU1); }
static void VU1MI_MSUBAy() { vuMSUBAy(&VU1); }
static void VU1MI_MSUBAz() { vuMSUBAz(&VU1); }
static void VU1MI_MSUBAw() { vuMSUBAw(&VU1); }
static void VU1MI_MAX() { vuMAX(&VU1); }
static void VU1MI_MAXi() { vuMAXi(&VU1); }
static void VU1MI_MAXx() { vuMAXx(&VU1); }
static void VU1MI_MAXy() { vuMAXy(&VU1); }
static void VU1MI_MAXz() { vuMAXz(&VU1); }
static void VU1MI_MAXw() { vuMAXw(&VU1); }
static void VU1MI_MINI() { vuMINI(&VU1); }
static void VU1MI_MINIi() { vuMINIi(&VU1); }
static void VU1MI_MINIx() { vuMINIx(&VU1); }
static void VU1MI_MINIy() { vuMINIy(&VU1); }
static void VU1MI_MINIz() { vuMINIz(&VU1); }
static void VU1MI_MINIw() { vuMINIw(&VU1); }
static void VU1MI_OPMULA() { vuOPMULA(&VU1); }
static void VU1MI_OPMSUB() { vuOPMSUB(&VU1); }
static void VU1MI_NOP() { vuNOP(&VU1); }
static void VU1MI_FTOI0() { vuFTOI0(&VU1); }
static void VU1MI_FTOI4() { vuFTOI4(&VU1); }
static void VU1MI_FTOI12() { vuFTOI12(&VU1); }
static void VU1MI_FTOI15() { vuFTOI15(&VU1); }
static void VU1MI_ITOF0() { vuITOF0(&VU1); }
static void VU1MI_ITOF4() { vuITOF4(&VU1); }
static void VU1MI_ITOF12() { vuITOF12(&VU1); }
static void VU1MI_ITOF15() { vuITOF15(&VU1); }
static void VU1MI_CLIP() { vuCLIP(&VU1); }

/*****************************************/
/*   VU Micromode Lower instructions    */
/*****************************************/

static void VU1MI_DIV() { vuDIV(&VU1); }
static void VU1MI_SQRT() { vuSQRT(&VU1); }
static void VU1MI_RSQRT() { vuRSQRT(&VU1); }
static void VU1MI_IADD() { vuIADD(&VU1); }
static void VU1MI_IADDI() { vuIADDI(&VU1); }
static void VU1MI_IADDIU() { vuIADDIU(&VU1); }
static void VU1MI_IAND() { vuIAND(&VU1); }
static void VU1MI_IOR() { vuIOR(&VU1); }
static void VU1MI_ISUB() { vuISUB(&VU1); }
static void VU1MI_ISUBIU() { vuISUBIU(&VU1); }
static void VU1MI_MOVE() { vuMOVE(&VU1); }
static void VU1MI_MFIR() { vuMFIR(&VU1); }
static void VU1MI_MTIR() { vuMTIR(&VU1); }
static void VU1MI_MR32() { vuMR32(&VU1); }
static void VU1MI_LQ() { vuLQ(&VU1); }
static void VU1MI_LQD() { vuLQD(&VU1); }
static void VU1MI_LQI() { vuLQI(&VU1); }
static void VU1MI_SQ() { vuSQ(&VU1); }
static void VU1MI_SQD() { vuSQD(&VU1); }
static void VU1MI_SQI() { vuSQI(&VU1); }
static void VU1MI_ILW() { vuILW(&VU1); }
static void VU1MI_ISW() { vuISW(&VU1); }
static void VU1MI_ILWR() { vuILWR(&VU1); }
static void VU1MI_ISWR() { vuISWR(&VU1); }
static void VU1MI_RINIT() { vuRINIT(&VU1); }
static void VU1MI_RGET() { vuRGET(&VU1); }
static void VU1MI_RNEXT() { vuRNEXT(&VU1); }
static void VU1MI_RXOR() { vuRXOR(&VU1); }
static void VU1MI_WAITQ() { vuWAITQ(&VU1); }
static void VU1MI_FSAND() { vuFSAND(&VU1); }
static void VU1MI_FSEQ() { vuFSEQ(&VU1); }
static void VU1MI_FSOR() { vuFSOR(&VU1); }
static void VU1MI_FSSET() { vuFSSET(&VU1); }
static void VU1MI_FMAND() { vuFMAND(&VU1); }
static void VU1MI_FMEQ() { vuFMEQ(&VU1); }
static void VU1MI_FMOR() { vuFMOR(&VU1); }
static void VU1MI_FCAND() { vuFCAND(&VU1); }
static void VU1MI_FCEQ() { vuFCEQ(&VU1); }
static void VU1MI_FCOR() { vuFCOR(&VU1); }
static void VU1MI_FCSET() { vuFCSET(&VU1); }
static void VU1MI_FCGET() { vuFCGET(&VU1); }
static void VU1MI_IBEQ() { vuIBEQ(&VU1); }
static void VU1MI_IBGEZ() { vuIBGEZ(&VU1); }
static void VU1MI_IBGTZ() { vuIBGTZ(&VU1); }
static void VU1MI_IBLTZ() { vuIBLTZ(&VU1); }
static void VU1MI_IBLEZ() { vuIBLEZ(&VU1); }
static void VU1MI_IBNE() { vuIBNE(&VU1); }
static void VU1MI_B() { vuB(&VU1); }
static void VU1MI_BAL() { vuBAL(&VU1); }
static void VU1MI_JR() { vuJR(&VU1); }
static void VU1MI_JALR() { vuJALR(&VU1); }
static void VU1MI_MFP() { vuMFP(&VU1); }
static void VU1MI_WAITP() { vuWAITP(&VU1); }
static void VU1MI_ESADD() { vuESADD(&VU1); }
static void VU1MI_ERSADD() { vuERSADD(&VU1); }
static void VU1MI_ELENG() { vuELENG(&VU1); }
static void VU1MI_ERLENG() { vuERLENG(&VU1); }
static void VU1MI_EATANxy() { vuEATANxy(&VU1); }
static void VU1MI_EATANxz() { vuEATANxz(&VU1); }
static void VU1MI_ESUM() { vuESUM(&VU1); }
static void VU1MI_ERCPR() { vuERCPR(&VU1); }
static void VU1MI_ESQRT() { vuESQRT(&VU1); }
static void VU1MI_ERSQRT() { vuERSQRT(&VU1); }
static void VU1MI_ESIN() { vuESIN(&VU1); }
static void VU1MI_EATAN() { vuEATAN(&VU1); }
static void VU1MI_EEXP() { vuEEXP(&VU1); }
static void VU1MI_XITOP() { vuXITOP(&VU1); }
static void VU1MI_XGKICK() { vuXGKICK(&VU1); }
static void VU1MI_XTOP() { vuXTOP(&VU1); }



/****************************************/
/*   VU Micromode Upper instructions    */
/****************************************/

static void VU1regsMI_ABS(VURegsNum* VUregsn) { _vuRegsABS(&VU1, VUregsn); }
static void VU1regsMI_ADD(VURegsNum* VUregsn) { _vuRegsADD(&VU1, VUregsn); }
static void VU1regsMI_ADDi(VURegsNum* VUregsn) { _vuRegsADDi(&VU1, VUregsn); }
static void VU1regsMI_ADDq(VURegsNum* VUregsn) { _vuRegsADDq(&VU1, VUregsn); }
static void VU1regsMI_ADDx(VURegsNum* VUregsn) { _vuRegsADDx(&VU1, VUregsn); }
static void VU1regsMI_ADDy(VURegsNum* VUregsn) { _vuRegsADDy(&VU1, VUregsn); }
static void VU1regsMI_ADDz(VURegsNum* VUregsn) { _vuRegsADDz(&VU1, VUregsn); }
static void VU1regsMI_ADDw(VURegsNum* VUregsn) { _vuRegsADDw(&VU1, VUregsn); }
static void VU1regsMI_ADDA(VURegsNum* VUregsn) { _vuRegsADDA(&VU1, VUregsn); }
static void VU1regsMI_ADDAi(VURegsNum* VUregsn) { _vuRegsADDAi(&VU1, VUregsn); }
static void VU1regsMI_ADDAq(VURegsNum* VUregsn) { _vuRegsADDAq(&VU1, VUregsn); }
static void VU1regsMI_ADDAx(VURegsNum* VUregsn) { _vuRegsADDAx(&VU1, VUregsn); }
static void VU1regsMI_ADDAy(VURegsNum* VUregsn) { _vuRegsADDAy(&VU1, VUregsn); }
static void VU1regsMI_ADDAz(VURegsNum* VUregsn) { _vuRegsADDAz(&VU1, VUregsn); }
static void VU1regsMI_ADDAw(VURegsNum* VUregsn) { _vuRegsADDAw(&VU1, VUregsn); }
static void VU1regsMI_SUB(VURegsNum* VUregsn) { _vuRegsSUB(&VU1, VUregsn); }
static void VU1regsMI_SUBi(VURegsNum* VUregsn) { _vuRegsSUBi(&VU1, VUregsn); }
static void VU1regsMI_SUBq(VURegsNum* VUregsn) { _vuRegsSUBq(&VU1, VUregsn); }
static void VU1regsMI_SUBx(VURegsNum* VUregsn) { _vuRegsSUBx(&VU1, VUregsn); }
static void VU1regsMI_SUBy(VURegsNum* VUregsn) { _vuRegsSUBy(&VU1, VUregsn); }
static void VU1regsMI_SUBz(VURegsNum* VUregsn) { _vuRegsSUBz(&VU1, VUregsn); }
static void VU1regsMI_SUBw(VURegsNum* VUregsn) { _vuRegsSUBw(&VU1, VUregsn); }
static void VU1regsMI_SUBA(VURegsNum* VUregsn) { _vuRegsSUBA(&VU1, VUregsn); }
static void VU1regsMI_SUBAi(VURegsNum* VUregsn) { _vuRegsSUBAi(&VU1, VUregsn); }
static void VU1regsMI_SUBAq(VURegsNum* VUregsn) { _vuRegsSUBAq(&VU1, VUregsn); }
static void VU1regsMI_SUBAx(VURegsNum* VUregsn) { _vuRegsSUBAx(&VU1, VUregsn); }
static void VU1regsMI_SUBAy(VURegsNum* VUregsn) { _vuRegsSUBAy(&VU1, VUregsn); }
static void VU1regsMI_SUBAz(VURegsNum* VUregsn) { _vuRegsSUBAz(&VU1, VUregsn); }
static void VU1regsMI_SUBAw(VURegsNum* VUregsn) { _vuRegsSUBAw(&VU1, VUregsn); }
static void VU1regsMI_MUL(VURegsNum* VUregsn) { _vuRegsMUL(&VU1, VUregsn); }
static void VU1regsMI_MULi(VURegsNum* VUregsn) { _vuRegsMULi(&VU1, VUregsn); }
static void VU1regsMI_MULq(VURegsNum* VUregsn) { _vuRegsMULq(&VU1, VUregsn); }
static void VU1regsMI_MULx(VURegsNum* VUregsn) { _vuRegsMULx(&VU1, VUregsn); }
static void VU1regsMI_MULy(VURegsNum* VUregsn) { _vuRegsMULy(&VU1, VUregsn); }
static void VU1regsMI_MULz(VURegsNum* VUregsn) { _vuRegsMULz(&VU1, VUregsn); }
static void VU1regsMI_MULw(VURegsNum* VUregsn) { _vuRegsMULw(&VU1, VUregsn); }
static void VU1regsMI_MULA(VURegsNum* VUregsn) { _vuRegsMULA(&VU1, VUregsn); }
static void VU1regsMI_MULAi(VURegsNum* VUregsn) { _vuRegsMULAi(&VU1, VUregsn); }
static void VU1regsMI_MULAq(VURegsNum* VUregsn) { _vuRegsMULAq(&VU1, VUregsn); }
static void VU1regsMI_MULAx(VURegsNum* VUregsn) { _vuRegsMULAx(&VU1, VUregsn); }
static void VU1regsMI_MULAy(VURegsNum* VUregsn) { _vuRegsMULAy(&VU1, VUregsn); }
static void VU1regsMI_MULAz(VURegsNum* VUregsn) { _vuRegsMULAz(&VU1, VUregsn); }
static void VU1regsMI_MULAw(VURegsNum* VUregsn) { _vuRegsMULAw(&VU1, VUregsn); }
static void VU1regsMI_MADD(VURegsNum* VUregsn) { _vuRegsMADD(&VU1, VUregsn); }
static void VU1regsMI_MADDi(VURegsNum* VUregsn) { _vuRegsMADDi(&VU1, VUregsn); }
static void VU1regsMI_MADDq(VURegsNum* VUregsn) { _vuRegsMADDq(&VU1, VUregsn); }
static void VU1regsMI_MADDx(VURegsNum* VUregsn) { _vuRegsMADDx(&VU1, VUregsn); }
static void VU1regsMI_MADDy(VURegsNum* VUregsn) { _vuRegsMADDy(&VU1, VUregsn); }
static void VU1regsMI_MADDz(VURegsNum* VUregsn) { _vuRegsMADDz(&VU1, VUregsn); }
static void VU1regsMI_MADDw(VURegsNum* VUregsn) { vuRegsMADDw(&VU1, VUregsn); }
static void VU1regsMI_MADDA(VURegsNum* VUregsn) { _vuRegsMADDA(&VU1, VUregsn); }
static void VU1regsMI_MADDAi(VURegsNum* VUregsn) { _vuRegsMADDAi(&VU1, VUregsn); }
static void VU1regsMI_MADDAq(VURegsNum* VUregsn) { _vuRegsMADDAq(&VU1, VUregsn); }
static void VU1regsMI_MADDAx(VURegsNum* VUregsn) { _vuRegsMADDAx(&VU1, VUregsn); }
static void VU1regsMI_MADDAy(VURegsNum* VUregsn) { _vuRegsMADDAy(&VU1, VUregsn); }
static void VU1regsMI_MADDAz(VURegsNum* VUregsn) { _vuRegsMADDAz(&VU1, VUregsn); }
static void VU1regsMI_MADDAw(VURegsNum* VUregsn) { _vuRegsMADDAw(&VU1, VUregsn); }
static void VU1regsMI_MSUB(VURegsNum* VUregsn) { _vuRegsMSUB(&VU1, VUregsn); }
static void VU1regsMI_MSUBi(VURegsNum* VUregsn) { _vuRegsMSUBi(&VU1, VUregsn); }
static void VU1regsMI_MSUBq(VURegsNum* VUregsn) { _vuRegsMSUBq(&VU1, VUregsn); }
static void VU1regsMI_MSUBx(VURegsNum* VUregsn) { _vuRegsMSUBx(&VU1, VUregsn); }
static void VU1regsMI_MSUBy(VURegsNum* VUregsn) { _vuRegsMSUBy(&VU1, VUregsn); }
static void VU1regsMI_MSUBz(VURegsNum* VUregsn) { _vuRegsMSUBz(&VU1, VUregsn); }
static void VU1regsMI_MSUBw(VURegsNum* VUregsn) { _vuRegsMSUBw(&VU1, VUregsn); }
static void VU1regsMI_MSUBA(VURegsNum* VUregsn) { _vuRegsMSUBA(&VU1, VUregsn); }
static void VU1regsMI_MSUBAi(VURegsNum* VUregsn) { _vuRegsMSUBAi(&VU1, VUregsn); }
static void VU1regsMI_MSUBAq(VURegsNum* VUregsn) { _vuRegsMSUBAq(&VU1, VUregsn); }
static void VU1regsMI_MSUBAx(VURegsNum* VUregsn) { _vuRegsMSUBAx(&VU1, VUregsn); }
static void VU1regsMI_MSUBAy(VURegsNum* VUregsn) { _vuRegsMSUBAy(&VU1, VUregsn); }
static void VU1regsMI_MSUBAz(VURegsNum* VUregsn) { _vuRegsMSUBAz(&VU1, VUregsn); }
static void VU1regsMI_MSUBAw(VURegsNum* VUregsn) { _vuRegsMSUBAw(&VU1, VUregsn); }
static void VU1regsMI_MAX(VURegsNum* VUregsn) { _vuRegsMAX(&VU1, VUregsn); }
static void VU1regsMI_MAXi(VURegsNum* VUregsn) { _vuRegsMAXi(&VU1, VUregsn); }
static void VU1regsMI_MAXx(VURegsNum* VUregsn) { vuRegsMAXx(&VU1, VUregsn); }
static void VU1regsMI_MAXy(VURegsNum* VUregsn) { vuRegsMAXy(&VU1, VUregsn); }
static void VU1regsMI_MAXz(VURegsNum* VUregsn) { vuRegsMAXz(&VU1, VUregsn); }
static void VU1regsMI_MAXw(VURegsNum* VUregsn) { vuRegsMAXw(&VU1, VUregsn); }
static void VU1regsMI_MINI(VURegsNum* VUregsn) { _vuRegsMINI(&VU1, VUregsn); }
static void VU1regsMI_MINIi(VURegsNum* VUregsn) { _vuRegsMINIi(&VU1, VUregsn); }
static void VU1regsMI_MINIx(VURegsNum* VUregsn) { _vuRegsMINIx(&VU1, VUregsn); }
static void VU1regsMI_MINIy(VURegsNum* VUregsn) { _vuRegsMINIy(&VU1, VUregsn); }
static void VU1regsMI_MINIz(VURegsNum* VUregsn) { _vuRegsMINIz(&VU1, VUregsn); }
static void VU1regsMI_MINIw(VURegsNum* VUregsn) { _vuRegsMINIw(&VU1, VUregsn); }
static void VU1regsMI_OPMULA(VURegsNum* VUregsn) { vuRegsOPMULA(&VU1, VUregsn); }
static void VU1regsMI_OPMSUB(VURegsNum* VUregsn) { vuRegsOPMSUB(&VU1, VUregsn); }
static void VU1regsMI_NOP(VURegsNum* VUregsn) { vuRegsNOP(&VU1, VUregsn); }
static void VU1regsMI_FTOI0(VURegsNum* VUregsn) { _vuRegsFTOI0(&VU1, VUregsn); }
static void VU1regsMI_FTOI4(VURegsNum* VUregsn) { _vuRegsFTOI4(&VU1, VUregsn); }
static void VU1regsMI_FTOI12(VURegsNum* VUregsn) { _vuRegsFTOI12(&VU1, VUregsn); }
static void VU1regsMI_FTOI15(VURegsNum* VUregsn) { _vuRegsFTOI15(&VU1, VUregsn); }
static void VU1regsMI_ITOF0(VURegsNum* VUregsn) { _vuRegsITOF0(&VU1, VUregsn); }
static void VU1regsMI_ITOF4(VURegsNum* VUregsn) { _vuRegsITOF4(&VU1, VUregsn); }
static void VU1regsMI_ITOF12(VURegsNum* VUregsn) { _vuRegsITOF12(&VU1, VUregsn); }
static void VU1regsMI_ITOF15(VURegsNum* VUregsn) { _vuRegsITOF15(&VU1, VUregsn); }
static void VU1regsMI_CLIP(VURegsNum* VUregsn) { vuRegsCLIP(&VU1, VUregsn); }

/*****************************************/
/*   VU Micromode Lower instructions    */
/*****************************************/

static void VU1regsMI_DIV(VURegsNum* VUregsn) { vuRegsDIV(&VU1, VUregsn); }
static void VU1regsMI_SQRT(VURegsNum* VUregsn) { vuRegsSQRT(&VU1, VUregsn); }
static void VU1regsMI_RSQRT(VURegsNum* VUregsn) { vuRegsRSQRT(&VU1, VUregsn); }
static void VU1regsMI_IADD(VURegsNum* VUregsn) { _vuRegsIADD(&VU1, VUregsn); }
static void VU1regsMI_IADDI(VURegsNum* VUregsn) { _vuRegsIADDI(&VU1, VUregsn); }
static void VU1regsMI_IADDIU(VURegsNum* VUregsn) { _vuRegsIADDIU(&VU1, VUregsn); }
static void VU1regsMI_IAND(VURegsNum* VUregsn) { _vuRegsIAND(&VU1, VUregsn); }
static void VU1regsMI_IOR(VURegsNum* VUregsn) { _vuRegsIOR(&VU1, VUregsn); }
static void VU1regsMI_ISUB(VURegsNum* VUregsn) { _vuRegsISUB(&VU1, VUregsn); }
static void VU1regsMI_ISUBIU(VURegsNum* VUregsn) { _vuRegsISUBIU(&VU1, VUregsn); }
static void VU1regsMI_MOVE(VURegsNum* VUregsn) { vuRegsMOVE(&VU1, VUregsn); }
static void VU1regsMI_MFIR(VURegsNum* VUregsn) { vuRegsMFIR(&VU1, VUregsn); }
static void VU1regsMI_MTIR(VURegsNum* VUregsn) { vuRegsMTIR(&VU1, VUregsn); }
static void VU1regsMI_MR32(VURegsNum* VUregsn) { vuRegsMR32(&VU1, VUregsn); }
static void VU1regsMI_LQ(VURegsNum* VUregsn) { vuRegsLQ(&VU1, VUregsn); }
static void VU1regsMI_LQD(VURegsNum* VUregsn) { vuRegsLQD(&VU1, VUregsn); }
static void VU1regsMI_LQI(VURegsNum* VUregsn) { vuRegsLQI(&VU1, VUregsn); }
static void VU1regsMI_SQ(VURegsNum* VUregsn) { vuRegsSQ(&VU1, VUregsn); }
static void VU1regsMI_SQD(VURegsNum* VUregsn) { vuRegsSQD(&VU1, VUregsn); }
static void VU1regsMI_SQI(VURegsNum* VUregsn) { vuRegsSQI(&VU1, VUregsn); }
static void VU1regsMI_ILW(VURegsNum* VUregsn) { vuRegsILW(&VU1, VUregsn); }
static void VU1regsMI_ISW(VURegsNum* VUregsn) { vuRegsISW(&VU1, VUregsn); }
static void VU1regsMI_ILWR(VURegsNum* VUregsn) { vuRegsILWR(&VU1, VUregsn); }
static void VU1regsMI_ISWR(VURegsNum* VUregsn) { vuRegsISWR(&VU1, VUregsn); }
static void VU1regsMI_RINIT(VURegsNum* VUregsn) { vuRegsRINIT(&VU1, VUregsn); }
static void VU1regsMI_RGET(VURegsNum* VUregsn) { vuRegsRGET(&VU1, VUregsn); }
static void VU1regsMI_RNEXT(VURegsNum* VUregsn) { vuRegsRNEXT(&VU1, VUregsn); }
static void VU1regsMI_RXOR(VURegsNum* VUregsn) { vuRegsRXOR(&VU1, VUregsn); }
static void VU1regsMI_WAITQ(VURegsNum* VUregsn) { vuRegsWAITQ(&VU1, VUregsn); }
static void VU1regsMI_FSAND(VURegsNum* VUregsn) { vuRegsFSAND(&VU1, VUregsn); }
static void VU1regsMI_FSEQ(VURegsNum* VUregsn) { vuRegsFSEQ(&VU1, VUregsn); }
static void VU1regsMI_FSOR(VURegsNum* VUregsn) { vuRegsFSOR(&VU1, VUregsn); }
static void VU1regsMI_FSSET(VURegsNum* VUregsn) { vuRegsFSSET(&VU1, VUregsn); }
static void VU1regsMI_FMAND(VURegsNum* VUregsn) { vuRegsFMAND(&VU1, VUregsn); }
static void VU1regsMI_FMEQ(VURegsNum* VUregsn) { vuRegsFMEQ(&VU1, VUregsn); }
static void VU1regsMI_FMOR(VURegsNum* VUregsn) { vuRegsFMOR(&VU1, VUregsn); }
static void VU1regsMI_FCAND(VURegsNum* VUregsn) { vuRegsFCAND(&VU1, VUregsn); }
static void VU1regsMI_FCEQ(VURegsNum* VUregsn) { vuRegsFCEQ(&VU1, VUregsn); }
static void VU1regsMI_FCOR(VURegsNum* VUregsn) { vuRegsFCOR(&VU1, VUregsn); }
static void VU1regsMI_FCSET(VURegsNum* VUregsn) { vuRegsFCSET(&VU1, VUregsn); }
static void VU1regsMI_FCGET(VURegsNum* VUregsn) { vuRegsFCGET(&VU1, VUregsn); }
static void VU1regsMI_IBEQ(VURegsNum* VUregsn) { vuRegsIBEQ(&VU1, VUregsn); }
static void VU1regsMI_IBGEZ(VURegsNum* VUregsn) { vuRegsIBGEZ(&VU1, VUregsn); }
static void VU1regsMI_IBGTZ(VURegsNum* VUregsn) { vuRegsIBGTZ(&VU1, VUregsn); }
static void VU1regsMI_IBLTZ(VURegsNum* VUregsn) { vuRegsIBLTZ(&VU1, VUregsn); }
static void VU1regsMI_IBLEZ(VURegsNum* VUregsn) { vuRegsIBLEZ(&VU1, VUregsn); }
static void VU1regsMI_IBNE(VURegsNum* VUregsn) { vuRegsIBNE(&VU1, VUregsn); }
static void VU1regsMI_B(VURegsNum* VUregsn) { vuRegsB(&VU1, VUregsn); }
static void VU1regsMI_BAL(VURegsNum* VUregsn) { vuRegsBAL(&VU1, VUregsn); }
static void VU1regsMI_JR(VURegsNum* VUregsn) { vuRegsJR(&VU1, VUregsn); }
static void VU1regsMI_JALR(VURegsNum* VUregsn) { vuRegsJALR(&VU1, VUregsn); }
static void VU1regsMI_MFP(VURegsNum* VUregsn) { vuRegsMFP(&VU1, VUregsn); }
static void VU1regsMI_WAITP(VURegsNum* VUregsn) { vuRegsWAITP(&VU1, VUregsn); }
static void VU1regsMI_ESADD(VURegsNum* VUregsn) { _vuRegsESADD(&VU1, VUregsn); }
static void VU1regsMI_ERSADD(VURegsNum* VUregsn) { _vuRegsERSADD(&VU1, VUregsn); }
static void VU1regsMI_ELENG(VURegsNum* VUregsn) { _vuRegsELENG(&VU1, VUregsn); }
static void VU1regsMI_ERLENG(VURegsNum* VUregsn) { _vuRegsERLENG(&VU1, VUregsn); }
static void VU1regsMI_EATANxy(VURegsNum* VUregsn) { _vuRegsEATANxy(&VU1, VUregsn); }
static void VU1regsMI_EATANxz(VURegsNum* VUregsn) { _vuRegsEATANxz(&VU1, VUregsn); }
static void VU1regsMI_ESUM(VURegsNum* VUregsn) { _vuRegsESUM(&VU1, VUregsn); }
static void VU1regsMI_ERCPR(VURegsNum* VUregsn) { _vuRegsERCPR(&VU1, VUregsn); }
static void VU1regsMI_ESQRT(VURegsNum* VUregsn) { _vuRegsESQRT(&VU1, VUregsn); }
static void VU1regsMI_ERSQRT(VURegsNum* VUregsn) { _vuRegsERSQRT(&VU1, VUregsn); }
static void VU1regsMI_ESIN(VURegsNum* VUregsn) { _vuRegsESIN(&VU1, VUregsn); }
static void VU1regsMI_EATAN(VURegsNum* VUregsn) { _vuRegsEATAN(&VU1, VUregsn); }
static void VU1regsMI_EEXP(VURegsNum* VUregsn) { _vuRegsEEXP(&VU1, VUregsn); }
static void VU1regsMI_XITOP(VURegsNum* VUregsn) { vuRegsXITOP(&VU1, VUregsn); }
static void VU1regsMI_XGKICK(VURegsNum* VUregsn) { vuRegsXGKICK(&VU1, VUregsn); }
static void VU1regsMI_XTOP(VURegsNum* VUregsn) { vuRegsXTOP(&VU1, VUregsn); }

static void VU1unknown()
{
	pxFail("Unknown VU micromode opcode called");
	CPU_LOG("Unknown VU micromode opcode called");
}

static void VU1regsunknown(VURegsNum*)
{
	pxFail("Unknown VU micromode opcode called");
	CPU_LOG("Unknown VU micromode opcode called");
}



// --------------------------------------------------------------------------------------
//  VU Micromode Tables/Opcodes defs macros
// --------------------------------------------------------------------------------------

#define _vuTablesMess(PREFIX, FNTYPE) \
	alignas(16) static const FNTYPE PREFIX##LowerOP_T3_00_OPCODE[32] = { \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##MI_MOVE, \
		PREFIX##MI_LQI, \
		PREFIX##MI_DIV, \
		PREFIX##MI_MTIR, \
		PREFIX##MI_RNEXT, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, /* 0x10 */ \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##MI_MFP, \
		PREFIX##MI_XTOP, \
		PREFIX##MI_XGKICK, \
		PREFIX##MI_ESADD, \
		PREFIX##MI_EATANxy, \
		PREFIX##MI_ESQRT, \
		PREFIX##MI_ESIN, \
	}; \
\
	alignas(16) static const FNTYPE PREFIX##LowerOP_T3_01_OPCODE[32] = { \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##MI_MR32, \
		PREFIX##MI_SQI, \
		PREFIX##MI_SQRT, \
		PREFIX##MI_MFIR, \
		PREFIX##MI_RGET, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, /* 0x10 */ \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##MI_XITOP, \
		PREFIX##unknown, \
		PREFIX##MI_ERSADD, \
		PREFIX##MI_EATANxz, \
		PREFIX##MI_ERSQRT, \
		PREFIX##MI_EATAN, \
	}; \
\
	alignas(16) static const FNTYPE PREFIX##LowerOP_T3_10_OPCODE[32] = { \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##MI_LQD, \
		PREFIX##MI_RSQRT, \
		PREFIX##MI_ILWR, \
		PREFIX##MI_RINIT, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, /* 0x10 */ \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##MI_ELENG, \
		PREFIX##MI_ESUM, \
		PREFIX##MI_ERCPR, \
		PREFIX##MI_EEXP, \
	}; \
\
	alignas(16) static const FNTYPE PREFIX##LowerOP_T3_11_OPCODE[32] = { \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##MI_SQD, \
		PREFIX##MI_WAITQ, \
		PREFIX##MI_ISWR, \
		PREFIX##MI_RXOR, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, /* 0x10 */ \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##MI_ERLENG, \
		PREFIX##unknown, \
		PREFIX##MI_WAITP, \
		PREFIX##unknown, \
	}; \
\
	alignas(16) static const FNTYPE PREFIX##LowerOP_OPCODE[64] = { \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, /* 0x10 */ \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, /* 0x20 */ \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##MI_IADD, \
		PREFIX##MI_ISUB, \
		PREFIX##MI_IADDI, \
		PREFIX##unknown, /* 0x30 */ \
		PREFIX##MI_IAND, \
		PREFIX##MI_IOR, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##LowerOP_T3_00, \
		PREFIX##LowerOP_T3_01, \
		PREFIX##LowerOP_T3_10, \
		PREFIX##LowerOP_T3_11, \
	}; \
\
	alignas(16) const FNTYPE PREFIX##_LOWER_OPCODE[128] = { \
		PREFIX##MI_LQ, \
		PREFIX##MI_SQ, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##MI_ILW, \
		PREFIX##MI_ISW, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##MI_IADDIU, \
		PREFIX##MI_ISUBIU, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##MI_FCEQ, \
		PREFIX##MI_FCSET, \
		PREFIX##MI_FCAND, \
		PREFIX##MI_FCOR, /* 0x10 */ \
		PREFIX##MI_FSEQ, \
		PREFIX##MI_FSSET, \
		PREFIX##MI_FSAND, \
		PREFIX##MI_FSOR, \
		PREFIX##MI_FMEQ, \
		PREFIX##unknown, \
		PREFIX##MI_FMAND, \
		PREFIX##MI_FMOR, \
		PREFIX##MI_FCGET, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##MI_B, \
		PREFIX##MI_BAL, \
		PREFIX##unknown, \
		PREFIX##unknown, /* 0x20 */ \
		PREFIX##MI_JR, \
		PREFIX##MI_JALR, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##MI_IBEQ, \
		PREFIX##MI_IBNE, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##MI_IBLTZ, \
		PREFIX##MI_IBGTZ, \
		PREFIX##MI_IBLEZ, \
		PREFIX##MI_IBGEZ, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, /* 0x30 */ \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##LowerOP, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, /* 0x40*/ \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, /* 0x50 */ \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, /* 0x60 */ \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, /* 0x70 */ \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
	}; \
\
	alignas(16) static const FNTYPE PREFIX##_UPPER_FD_00_TABLE[32] = { \
		PREFIX##MI_ADDAx, \
		PREFIX##MI_SUBAx, \
		PREFIX##MI_MADDAx, \
		PREFIX##MI_MSUBAx, \
		PREFIX##MI_ITOF0, \
		PREFIX##MI_FTOI0, \
		PREFIX##MI_MULAx, \
		PREFIX##MI_MULAq, \
		PREFIX##MI_ADDAq, \
		PREFIX##MI_SUBAq, \
		PREFIX##MI_ADDA, \
		PREFIX##MI_SUBA, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
	}; \
\
	alignas(16) static const FNTYPE PREFIX##_UPPER_FD_01_TABLE[32] = { \
		PREFIX##MI_ADDAy, \
		PREFIX##MI_SUBAy, \
		PREFIX##MI_MADDAy, \
		PREFIX##MI_MSUBAy, \
		PREFIX##MI_ITOF4, \
		PREFIX##MI_FTOI4, \
		PREFIX##MI_MULAy, \
		PREFIX##MI_ABS, \
		PREFIX##MI_MADDAq, \
		PREFIX##MI_MSUBAq, \
		PREFIX##MI_MADDA, \
		PREFIX##MI_MSUBA, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
	}; \
\
	alignas(16) static const FNTYPE PREFIX##_UPPER_FD_10_TABLE[32] = { \
		PREFIX##MI_ADDAz, \
		PREFIX##MI_SUBAz, \
		PREFIX##MI_MADDAz, \
		PREFIX##MI_MSUBAz, \
		PREFIX##MI_ITOF12, \
		PREFIX##MI_FTOI12, \
		PREFIX##MI_MULAz, \
		PREFIX##MI_MULAi, \
		PREFIX##MI_ADDAi, \
		PREFIX##MI_SUBAi, \
		PREFIX##MI_MULA, \
		PREFIX##MI_OPMULA, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
	}; \
\
	alignas(16) static const FNTYPE PREFIX##_UPPER_FD_11_TABLE[32] = { \
		PREFIX##MI_ADDAw, \
		PREFIX##MI_SUBAw, \
		PREFIX##MI_MADDAw, \
		PREFIX##MI_MSUBAw, \
		PREFIX##MI_ITOF15, \
		PREFIX##MI_FTOI15, \
		PREFIX##MI_MULAw, \
		PREFIX##MI_CLIP, \
		PREFIX##MI_MADDAi, \
		PREFIX##MI_MSUBAi, \
		PREFIX##unknown, \
		PREFIX##MI_NOP, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
	}; \
\
	alignas(16) const FNTYPE PREFIX##_UPPER_OPCODE[64] = { \
		PREFIX##MI_ADDx, \
		PREFIX##MI_ADDy, \
		PREFIX##MI_ADDz, \
		PREFIX##MI_ADDw, \
		PREFIX##MI_SUBx, \
		PREFIX##MI_SUBy, \
		PREFIX##MI_SUBz, \
		PREFIX##MI_SUBw, \
		PREFIX##MI_MADDx, \
		PREFIX##MI_MADDy, \
		PREFIX##MI_MADDz, \
		PREFIX##MI_MADDw, \
		PREFIX##MI_MSUBx, \
		PREFIX##MI_MSUBy, \
		PREFIX##MI_MSUBz, \
		PREFIX##MI_MSUBw, \
		PREFIX##MI_MAXx, \
		PREFIX##MI_MAXy, \
		PREFIX##MI_MAXz, \
		PREFIX##MI_MAXw, /* 0x10 */ \
		PREFIX##MI_MINIx, \
		PREFIX##MI_MINIy, \
		PREFIX##MI_MINIz, \
		PREFIX##MI_MINIw, \
		PREFIX##MI_MULx, \
		PREFIX##MI_MULy, \
		PREFIX##MI_MULz, \
		PREFIX##MI_MULw, \
		PREFIX##MI_MULq, \
		PREFIX##MI_MAXi, \
		PREFIX##MI_MULi, \
		PREFIX##MI_MINIi, \
		PREFIX##MI_ADDq, \
		PREFIX##MI_MADDq, \
		PREFIX##MI_ADDi, \
		PREFIX##MI_MADDi, /* 0x20 */ \
		PREFIX##MI_SUBq, \
		PREFIX##MI_MSUBq, \
		PREFIX##MI_SUBi, \
		PREFIX##MI_MSUBi, \
		PREFIX##MI_ADD, \
		PREFIX##MI_MADD, \
		PREFIX##MI_MUL, \
		PREFIX##MI_MAX, \
		PREFIX##MI_SUB, \
		PREFIX##MI_MSUB, \
		PREFIX##MI_OPMSUB, \
		PREFIX##MI_MINI, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, /* 0x30 */ \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##unknown, \
		PREFIX##_UPPER_FD_00, \
		PREFIX##_UPPER_FD_01, \
		PREFIX##_UPPER_FD_10, \
		PREFIX##_UPPER_FD_11, \
	};


#define _vuTablesPre(VU, PREFIX) \
\
	static void PREFIX##_UPPER_FD_00(); \
	static void PREFIX##_UPPER_FD_01(); \
	static void PREFIX##_UPPER_FD_10(); \
	static void PREFIX##_UPPER_FD_11(); \
	static void PREFIX##LowerOP(); \
	static void PREFIX##LowerOP_T3_00(); \
	static void PREFIX##LowerOP_T3_01(); \
	static void PREFIX##LowerOP_T3_10(); \
	static void PREFIX##LowerOP_T3_11();

#define _vuTablesPost(VU, PREFIX) \
\
	static void PREFIX##_UPPER_FD_00() \
	{ \
		PREFIX##_UPPER_FD_00_TABLE[((VU).code >> 6u) & 0x1fu](); \
	} \
\
	static void PREFIX##_UPPER_FD_01() \
	{ \
		PREFIX##_UPPER_FD_01_TABLE[((VU).code >> 6u) & 0x1fu](); \
	} \
\
	static void PREFIX##_UPPER_FD_10() \
	{ \
		PREFIX##_UPPER_FD_10_TABLE[((VU).code >> 6u) & 0x1fu](); \
	} \
\
	static void PREFIX##_UPPER_FD_11() \
	{ \
		PREFIX##_UPPER_FD_11_TABLE[((VU).code >> 6u) & 0x1fu](); \
	} \
\
	static void PREFIX##LowerOP() \
	{ \
		PREFIX##LowerOP_OPCODE[(VU).code & 0x3fu](); \
	} \
\
	static void PREFIX##LowerOP_T3_00() \
	{ \
		PREFIX##LowerOP_T3_00_OPCODE[((VU).code >> 6u) & 0x1fu](); \
	} \
\
	static void PREFIX##LowerOP_T3_01() \
	{ \
		PREFIX##LowerOP_T3_01_OPCODE[((VU).code >> 6u) & 0x1fu](); \
	} \
\
	static void PREFIX##LowerOP_T3_10() \
	{ \
		PREFIX##LowerOP_T3_10_OPCODE[((VU).code >> 6u) & 0x1fu](); \
	} \
\
	static void PREFIX##LowerOP_T3_11() \
	{ \
		PREFIX##LowerOP_T3_11_OPCODE[((VU).code >> 6u) & 0x1fu](); \
	}


// --------------------------------------------------------------------------------------
//  VuRegsN Tables
// --------------------------------------------------------------------------------------

#define _vuRegsTables(VU, PREFIX, FNTYPE) \
	static void PREFIX##_UPPER_FD_00(VURegsNum* VUregsn); \
	static void PREFIX##_UPPER_FD_01(VURegsNum* VUregsn); \
	static void PREFIX##_UPPER_FD_10(VURegsNum* VUregsn); \
	static void PREFIX##_UPPER_FD_11(VURegsNum* VUregsn); \
	static void PREFIX##LowerOP(VURegsNum* VUregsn); \
	static void PREFIX##LowerOP_T3_00(VURegsNum* VUregsn); \
	static void PREFIX##LowerOP_T3_01(VURegsNum* VUregsn); \
	static void PREFIX##LowerOP_T3_10(VURegsNum* VUregsn); \
	static void PREFIX##LowerOP_T3_11(VURegsNum* VUregsn); \
\
	_vuTablesMess(PREFIX, FNTYPE) \
\
		static void \
		PREFIX##_UPPER_FD_00(VURegsNum* VUregsn) \
	{ \
		PREFIX##_UPPER_FD_00_TABLE[((VU).code >> 6u) & 0x1fu](VUregsn); \
	} \
\
	static void PREFIX##_UPPER_FD_01(VURegsNum* VUregsn) \
	{ \
		PREFIX##_UPPER_FD_01_TABLE[((VU).code >> 6u) & 0x1fu](VUregsn); \
	} \
\
	static void PREFIX##_UPPER_FD_10(VURegsNum* VUregsn) \
	{ \
		PREFIX##_UPPER_FD_10_TABLE[((VU).code >> 6u) & 0x1fu](VUregsn); \
	} \
\
	static void PREFIX##_UPPER_FD_11(VURegsNum* VUregsn) \
	{ \
		PREFIX##_UPPER_FD_11_TABLE[((VU).code >> 6u) & 0x1fu](VUregsn); \
	} \
\
	static void PREFIX##LowerOP(VURegsNum* VUregsn) \
	{ \
		PREFIX##LowerOP_OPCODE[(VU).code & 0x3fu](VUregsn); \
	} \
\
	static void PREFIX##LowerOP_T3_00(VURegsNum* VUregsn) \
	{ \
		PREFIX##LowerOP_T3_00_OPCODE[((VU).code >> 6u) & 0x1fu](VUregsn); \
	} \
\
	static void PREFIX##LowerOP_T3_01(VURegsNum* VUregsn) \
	{ \
		PREFIX##LowerOP_T3_01_OPCODE[((VU).code >> 6u) & 0x1fu](VUregsn); \
	} \
\
	static void PREFIX##LowerOP_T3_10(VURegsNum* VUregsn) \
	{ \
		PREFIX##LowerOP_T3_10_OPCODE[((VU).code >> 6u) & 0x1fu](VUregsn); \
	} \
\
	static void PREFIX##LowerOP_T3_11(VURegsNum* VUregsn) \
	{ \
		PREFIX##LowerOP_T3_11_OPCODE[((VU).code >> 6u) & 0x1fu](VUregsn); \
	}

_vuTablesPre(VU0, VU0)
	_vuTablesMess(VU0, FnPtr_VuVoid)
		_vuTablesPost(VU0, VU0)

			_vuTablesPre(VU1, VU1)
				_vuTablesMess(VU1, FnPtr_VuVoid)
					_vuTablesPost(VU1, VU1)

						_vuRegsTables(VU0, VU0regs, FnPtr_VuRegsN)
							_vuRegsTables(VU1, VU1regs, FnPtr_VuRegsN)


	// --------------------------------------------------------------------------------------
	//  VU0macro (COP2)
	// --------------------------------------------------------------------------------------

	static PCSX2_FORCE_INLINE void SYNCMSFLAGS()
{
	VU0.VI[REG_STATUS_FLAG].UL = (VU0.VI[REG_STATUS_FLAG].UL & 0xFC0u) | (VU0.statusflag & 0xFu) | ((VU0.statusflag & 0xFu) << 6u);
	VU0.VI[REG_MAC_FLAG].UL = VU0.macflag;
}

static PCSX2_FORCE_INLINE void SYNCCLIPFLAG()
{
	VU0.VI[REG_CLIP_FLAG].UL = VU0.clipflag;
}

static PCSX2_FORCE_INLINE void SYNCSTATUSFLAG()
{
	VU0.VI[REG_STATUS_FLAG].UL = (VU0.VI[REG_STATUS_FLAG].UL & 0xFC0u) | (VU0.statusflag & 0xFu) | ((VU0.statusflag & 0xFu) << 6u);
}

static PCSX2_FORCE_INLINE void SYNCFDIV()
{
	VU0.VI[REG_Q].UL = VU0.q.UL;
	VU0.VI[REG_STATUS_FLAG].UL = (VU0.VI[REG_STATUS_FLAG].UL & 0x3CFu) | (VU0.statusflag & 0x30u) | ((VU0.statusflag & 0x30u) << 6u);
}

void VABS()
{
	VU0.code = cpuRegs.code;
	vuABS(&VU0);
}
void VADD()
{
	VU0.code = cpuRegs.code;
	vuADD(&VU0);
	SYNCMSFLAGS();
}
void VADDi()
{
	VU0.code = cpuRegs.code;
	vuADDi(&VU0);
	SYNCMSFLAGS();
}
void VADDq()
{
	VU0.code = cpuRegs.code;
	vuADDq(&VU0);
	SYNCMSFLAGS();
}
void VADDx()
{
	VU0.code = cpuRegs.code;
	vuADDx(&VU0);
	SYNCMSFLAGS();
}
void VADDy()
{
	VU0.code = cpuRegs.code;
	vuADDy(&VU0);
	SYNCMSFLAGS();
}
void VADDz()
{
	VU0.code = cpuRegs.code;
	vuADDz(&VU0);
	SYNCMSFLAGS();
}
void VADDw()
{
	VU0.code = cpuRegs.code;
	vuADDw(&VU0);
	SYNCMSFLAGS();
}
void VADDA()
{
	VU0.code = cpuRegs.code;
	vuADDA(&VU0);
	SYNCMSFLAGS();
}
void VADDAi()
{
	VU0.code = cpuRegs.code;
	vuADDAi(&VU0);
	SYNCMSFLAGS();
}
void VADDAq()
{
	VU0.code = cpuRegs.code;
	vuADDAq(&VU0);
	SYNCMSFLAGS();
}
void VADDAx()
{
	VU0.code = cpuRegs.code;
	vuADDAx(&VU0);
	SYNCMSFLAGS();
}
void VADDAy()
{
	VU0.code = cpuRegs.code;
	vuADDAy(&VU0);
	SYNCMSFLAGS();
}
void VADDAz()
{
	VU0.code = cpuRegs.code;
	vuADDAz(&VU0);
	SYNCMSFLAGS();
}
void VADDAw()
{
	VU0.code = cpuRegs.code;
	vuADDAw(&VU0);
	SYNCMSFLAGS();
}
void VSUB()
{
	VU0.code = cpuRegs.code;
	vuSUB(&VU0);
	SYNCMSFLAGS();
}
void VSUBi()
{
	VU0.code = cpuRegs.code;
	vuSUBi(&VU0);
	SYNCMSFLAGS();
}
void VSUBq()
{
	VU0.code = cpuRegs.code;
	vuSUBq(&VU0);
	SYNCMSFLAGS();
}
void VSUBx()
{
	VU0.code = cpuRegs.code;
	vuSUBx(&VU0);
	SYNCMSFLAGS();
}
void VSUBy()
{
	VU0.code = cpuRegs.code;
	vuSUBy(&VU0);
	SYNCMSFLAGS();
}
void VSUBz()
{
	VU0.code = cpuRegs.code;
	vuSUBz(&VU0);
	SYNCMSFLAGS();
}
void VSUBw()
{
	VU0.code = cpuRegs.code;
	vuSUBw(&VU0);
	SYNCMSFLAGS();
}
void VSUBA()
{
	VU0.code = cpuRegs.code;
	vuSUBA(&VU0);
	SYNCMSFLAGS();
}
void VSUBAi()
{
	VU0.code = cpuRegs.code;
	vuSUBAi(&VU0);
	SYNCMSFLAGS();
}
void VSUBAq()
{
	VU0.code = cpuRegs.code;
	vuSUBAq(&VU0);
	SYNCMSFLAGS();
}
void VSUBAx()
{
	VU0.code = cpuRegs.code;
	vuSUBAx(&VU0);
	SYNCMSFLAGS();
}
void VSUBAy()
{
	VU0.code = cpuRegs.code;
	vuSUBAy(&VU0);
	SYNCMSFLAGS();
}
void VSUBAz()
{
	VU0.code = cpuRegs.code;
	vuSUBAz(&VU0);
	SYNCMSFLAGS();
}
void VSUBAw()
{
	VU0.code = cpuRegs.code;
	vuSUBAw(&VU0);
	SYNCMSFLAGS();
}
void VMUL()
{
	VU0.code = cpuRegs.code;
	vuMUL(&VU0);
	SYNCMSFLAGS();
}
void VMULi()
{
	VU0.code = cpuRegs.code;
	vuMULi(&VU0);
	SYNCMSFLAGS();
}
void VMULq()
{
	VU0.code = cpuRegs.code;
	vuMULq(&VU0);
	SYNCMSFLAGS();
}
void VMULx()
{
	VU0.code = cpuRegs.code;
	vuMULx(&VU0);
	SYNCMSFLAGS();
}
void VMULy()
{
	VU0.code = cpuRegs.code;
	vuMULy(&VU0);
	SYNCMSFLAGS();
}
void VMULz()
{
	VU0.code = cpuRegs.code;
	vuMULz(&VU0);
	SYNCMSFLAGS();
}
void VMULw()
{
	VU0.code = cpuRegs.code;
	vuMULw(&VU0);
	SYNCMSFLAGS();
}
void VMULA()
{
	VU0.code = cpuRegs.code;
	vuMULA(&VU0);
	SYNCMSFLAGS();
}
void VMULAi()
{
	VU0.code = cpuRegs.code;
	vuMULAi(&VU0);
	SYNCMSFLAGS();
}
void VMULAq()
{
	VU0.code = cpuRegs.code;
	vuMULAq(&VU0);
	SYNCMSFLAGS();
}
void VMULAx()
{
	VU0.code = cpuRegs.code;
	vuMULAx(&VU0);
	SYNCMSFLAGS();
}
void VMULAy()
{
	VU0.code = cpuRegs.code;
	vuMULAy(&VU0);
	SYNCMSFLAGS();
}
void VMULAz()
{
	VU0.code = cpuRegs.code;
	vuMULAz(&VU0);
	SYNCMSFLAGS();
}
void VMULAw()
{
	VU0.code = cpuRegs.code;
	vuMULAw(&VU0);
	SYNCMSFLAGS();
}
void VMADD()
{
	VU0.code = cpuRegs.code;
	vuMADD(&VU0);
	SYNCMSFLAGS();
}
void VMADDi()
{
	VU0.code = cpuRegs.code;
	vuMADDi(&VU0);
	SYNCMSFLAGS();
}
void VMADDq()
{
	VU0.code = cpuRegs.code;
	vuMADDq(&VU0);
	SYNCMSFLAGS();
}
void VMADDx()
{
	VU0.code = cpuRegs.code;
	vuMADDx(&VU0);
	SYNCMSFLAGS();
}
void VMADDy()
{
	VU0.code = cpuRegs.code;
	vuMADDy(&VU0);
	SYNCMSFLAGS();
}
void VMADDz()
{
	VU0.code = cpuRegs.code;
	vuMADDz(&VU0);
	SYNCMSFLAGS();
}
void VMADDw()
{
	VU0.code = cpuRegs.code;
	vuMADDw(&VU0);
	SYNCMSFLAGS();
}
void VMADDA()
{
	VU0.code = cpuRegs.code;
	vuMADDA(&VU0);
	SYNCMSFLAGS();
}
void VMADDAi()
{
	VU0.code = cpuRegs.code;
	vuMADDAi(&VU0);
	SYNCMSFLAGS();
}
void VMADDAq()
{
	VU0.code = cpuRegs.code;
	vuMADDAq(&VU0);
	SYNCMSFLAGS();
}
void VMADDAx()
{
	VU0.code = cpuRegs.code;
	vuMADDAx(&VU0);
	SYNCMSFLAGS();
}
void VMADDAy()
{
	VU0.code = cpuRegs.code;
	vuMADDAy(&VU0);
	SYNCMSFLAGS();
}
void VMADDAz()
{
	VU0.code = cpuRegs.code;
	vuMADDAz(&VU0);
	SYNCMSFLAGS();
}
void VMADDAw()
{
	VU0.code = cpuRegs.code;
	vuMADDAw(&VU0);
	SYNCMSFLAGS();
}
void VMSUB()
{
	VU0.code = cpuRegs.code;
	vuMSUB(&VU0);
	SYNCMSFLAGS();
}
void VMSUBi()
{
	VU0.code = cpuRegs.code;
	vuMSUBi(&VU0);
	SYNCMSFLAGS();
}
void VMSUBq()
{
	VU0.code = cpuRegs.code;
	vuMSUBq(&VU0);
	SYNCMSFLAGS();
}
void VMSUBx()
{
	VU0.code = cpuRegs.code;
	vuMSUBx(&VU0);
	SYNCMSFLAGS();
}
void VMSUBy()
{
	VU0.code = cpuRegs.code;
	vuMSUBy(&VU0);
	SYNCMSFLAGS();
}
void VMSUBz()
{
	VU0.code = cpuRegs.code;
	vuMSUBz(&VU0);
	SYNCMSFLAGS();
}
void VMSUBw()
{
	VU0.code = cpuRegs.code;
	vuMSUBw(&VU0);
	SYNCMSFLAGS();
}
void VMSUBA()
{
	VU0.code = cpuRegs.code;
	vuMSUBA(&VU0);
	SYNCMSFLAGS();
}
void VMSUBAi()
{
	VU0.code = cpuRegs.code;
	vuMSUBAi(&VU0);
	SYNCMSFLAGS();
}
void VMSUBAq()
{
	VU0.code = cpuRegs.code;
	vuMSUBAq(&VU0);
	SYNCMSFLAGS();
}
void VMSUBAx()
{
	VU0.code = cpuRegs.code;
	vuMSUBAx(&VU0);
	SYNCMSFLAGS();
}
void VMSUBAy()
{
	VU0.code = cpuRegs.code;
	vuMSUBAy(&VU0);
	SYNCMSFLAGS();
}
void VMSUBAz()
{
	VU0.code = cpuRegs.code;
	vuMSUBAz(&VU0);
	SYNCMSFLAGS();
}
void VMSUBAw()
{
	VU0.code = cpuRegs.code;
	vuMSUBAw(&VU0);
	SYNCMSFLAGS();
}
void VMAX()
{
	VU0.code = cpuRegs.code;
	vuMAX(&VU0);
}
void VMAXi()
{
	VU0.code = cpuRegs.code;
	vuMAXi(&VU0);
}
void VMAXx()
{
	VU0.code = cpuRegs.code;
	vuMAXx(&VU0);
}
void VMAXy()
{
	VU0.code = cpuRegs.code;
	vuMAXy(&VU0);
}
void VMAXz()
{
	VU0.code = cpuRegs.code;
	vuMAXz(&VU0);
}
void VMAXw()
{
	VU0.code = cpuRegs.code;
	vuMAXw(&VU0);
}
void VMINI()
{
	VU0.code = cpuRegs.code;
	vuMINI(&VU0);
}
void VMINIi()
{
	VU0.code = cpuRegs.code;
	vuMINIi(&VU0);
}
void VMINIx()
{
	VU0.code = cpuRegs.code;
	vuMINIx(&VU0);
}
void VMINIy()
{
	VU0.code = cpuRegs.code;
	vuMINIy(&VU0);
}
void VMINIz()
{
	VU0.code = cpuRegs.code;
	vuMINIz(&VU0);
}
void VMINIw()
{
	VU0.code = cpuRegs.code;
	vuMINIw(&VU0);
}
void VOPMULA()
{
	VU0.code = cpuRegs.code;
	vuOPMULA(&VU0);
	SYNCMSFLAGS();
}
void VOPMSUB()
{
	VU0.code = cpuRegs.code;
	vuOPMSUB(&VU0);
	SYNCMSFLAGS();
}
void VNOP()
{
	VU0.code = cpuRegs.code;
	vuNOP(&VU0);
}
void VFTOI0()
{
	VU0.code = cpuRegs.code;
	vuFTOI0(&VU0);
}
void VFTOI4()
{
	VU0.code = cpuRegs.code;
	vuFTOI4(&VU0);
}
void VFTOI12()
{
	VU0.code = cpuRegs.code;
	vuFTOI12(&VU0);
}
void VFTOI15()
{
	VU0.code = cpuRegs.code;
	vuFTOI15(&VU0);
}
void VITOF0()
{
	VU0.code = cpuRegs.code;
	vuITOF0(&VU0);
}
void VITOF4()
{
	VU0.code = cpuRegs.code;
	vuITOF4(&VU0);
}
void VITOF12()
{
	VU0.code = cpuRegs.code;
	vuITOF12(&VU0);
}
void VITOF15()
{
	VU0.code = cpuRegs.code;
	vuITOF15(&VU0);
}
void VCLIPw()
{
	VU0.code = cpuRegs.code;
	vuCLIP(&VU0);
	SYNCCLIPFLAG();
}

void VDIV()
{
	VU0.code = cpuRegs.code;
	vuDIV(&VU0);
	SYNCFDIV();
}
void VSQRT()
{
	VU0.code = cpuRegs.code;
	vuSQRT(&VU0);
	SYNCFDIV();
}
void VRSQRT()
{
	VU0.code = cpuRegs.code;
	vuRSQRT(&VU0);
	SYNCFDIV();
}
void VIADD()
{
	VU0.code = cpuRegs.code;
	vuIADD(&VU0);
}
void VIADDI()
{
	VU0.code = cpuRegs.code;
	vuIADDI(&VU0);
}
void VIADDIU()
{
	VU0.code = cpuRegs.code;
	vuIADDIU(&VU0);
}
void VIAND()
{
	VU0.code = cpuRegs.code;
	vuIAND(&VU0);
}
void VIOR()
{
	VU0.code = cpuRegs.code;
	vuIOR(&VU0);
}
void VISUB()
{
	VU0.code = cpuRegs.code;
	vuISUB(&VU0);
}
void VISUBIU()
{
	VU0.code = cpuRegs.code;
	vuISUBIU(&VU0);
}
void VMOVE()
{
	VU0.code = cpuRegs.code;
	vuMOVE(&VU0);
}
void VMFIR()
{
	VU0.code = cpuRegs.code;
	vuMFIR(&VU0);
}
void VMTIR()
{
	VU0.code = cpuRegs.code;
	vuMTIR(&VU0);
}
void VMR32()
{
	VU0.code = cpuRegs.code;
	vuMR32(&VU0);
}
void VLQ()
{
	VU0.code = cpuRegs.code;
	vuLQ(&VU0);
}
void VLQD()
{
	VU0.code = cpuRegs.code;
	vuLQD(&VU0);
}
void VLQI()
{
	VU0.code = cpuRegs.code;
	vuLQI(&VU0);
}
void VSQ()
{
	VU0.code = cpuRegs.code;
	vuSQ(&VU0);
}
void VSQD()
{
	VU0.code = cpuRegs.code;
	vuSQD(&VU0);
}
void VSQI()
{
	VU0.code = cpuRegs.code;
	vuSQI(&VU0);
}
void VILW()
{
	VU0.code = cpuRegs.code;
	vuILW(&VU0);
}
void VISW()
{
	VU0.code = cpuRegs.code;
	vuISW(&VU0);
}
void VILWR()
{
	VU0.code = cpuRegs.code;
	vuILWR(&VU0);
}
void VISWR()
{
	VU0.code = cpuRegs.code;
	vuISWR(&VU0);
}
void VRINIT()
{
	VU0.code = cpuRegs.code;
	vuRINIT(&VU0);
}
void VRGET()
{
	VU0.code = cpuRegs.code;
	vuRGET(&VU0);
}
void VRNEXT()
{
	VU0.code = cpuRegs.code;
	vuRNEXT(&VU0);
}
void VRXOR()
{
	VU0.code = cpuRegs.code;
	vuRXOR(&VU0);
}
void VWAITQ()
{
	VU0.code = cpuRegs.code;
	vuWAITQ(&VU0);
}
void VFSAND()
{
	VU0.code = cpuRegs.code;
	vuFSAND(&VU0);
}
void VFSEQ()
{
	VU0.code = cpuRegs.code;
	vuFSEQ(&VU0);
}
void VFSOR()
{
	VU0.code = cpuRegs.code;
	vuFSOR(&VU0);
}
void VFSSET()
{
	VU0.code = cpuRegs.code;
	vuFSSET(&VU0);
	SYNCSTATUSFLAG();
}
void VFMAND()
{
	VU0.code = cpuRegs.code;
	vuFMAND(&VU0);
}
void VFMEQ()
{
	VU0.code = cpuRegs.code;
	vuFMEQ(&VU0);
}
void VFMOR()
{
	VU0.code = cpuRegs.code;
	vuFMOR(&VU0);
}
void VFCAND()
{
	VU0.code = cpuRegs.code;
	vuFCAND(&VU0);
}
void VFCEQ()
{
	VU0.code = cpuRegs.code;
	vuFCEQ(&VU0);
}
void VFCOR()
{
	VU0.code = cpuRegs.code;
	vuFCOR(&VU0);
}
void VFCSET()
{
	VU0.code = cpuRegs.code;
	vuFCSET(&VU0);
	SYNCCLIPFLAG();
}
void VFCGET()
{
	VU0.code = cpuRegs.code;
	vuFCGET(&VU0);
}
void VXITOP()
{
	VU0.code = cpuRegs.code;
	vuXITOP(&VU0);
}
