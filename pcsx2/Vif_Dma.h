// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#pragma once

#include "Vif.h"
#include "Vif_Unpack.h"

struct vifCode
{
	u32 addr;
	u32 size;
	u32 cmd;
	u16 wl;
	u16 cl;
};

union tBITBLTBUF
{
	u64 _u64;
	struct
	{
		u32 SBP : 14;
		u32 _pad14 : 2;
		u32 SBW : 6;
		u32 _pad22 : 2;
		u32 SPSM : 6;
		u32 _pad30 : 2;
		u32 DBP : 14;
		u32 _pad46 : 2;
		u32 DBW : 6;
		u32 _pad54 : 2;
		u32 DPSM : 6;
		u32 _pad62 : 2;
	};
};

union tTRXPOS
{
	u64 _u64;
	struct
	{
		u32 SSAX : 11;
		u32 pad1 : 5;
		u32 SSAY : 11;
		u32 pad2 : 5;
		u32 DSAX : 11;
		u32 pad3 : 5;
		u32 DSAY : 11;
		u32 DIRY : 1;
		u32 DIRX : 1;
		u32 pad4 : 3;
	};
};

union tTRXREG
{
	u64 _u64;
	struct
	{
		u32 RRW : 12;
		u32 _pad12 : 20;
		u32 RRH : 12;
		u32 _pad44 : 20;
	};
};

struct tVIF_CTRL
{
	bool enabled;
	u32 value;
};

// NOTE, if debugging vif stalls, use sega classics, spyro, gt4, and taito
struct vifStruct
{
	alignas(16) u128 MaskRow;
	alignas(16) u128 MaskCol;

	struct
	{ // Preserve the serialized VIF layout.
		vifCode tag;
		int cmd;
		int pass;
		int cl;
		u8 usn;
		u8 start_aligned;
		u8 StructEnd; // Legacy save-state padding
	};

	int irq;

	bool done;
	tVIF_CTRL vifstalled;
	bool stallontag;
	bool waitforvu;
	int unpackcalls;
	// GS registers used for calculating the size of the last local->host transfer initiated on the GS
	// Transfer size calculation should be restricted to GS emulation in the future
	union
	{
		struct
		{
			tBITBLTBUF BITBLTBUF;
			tTRXPOS TRXPOS;
			tTRXREG TRXREG;
		};
		u64 transfer_registers[3];
	};

	u32 GSLastDownloadSize;

	tVIF_CTRL irqoffset; // 32bit offset where next vif code is
	u32 vifpacketsize;
	u8 inprogress;
	u8 dmamode;

	bool queued_program;
	u32 queued_pc;
	bool queued_gif_wait;
};

alignas(16) extern vifStruct vif0, vif1;

_vifT extern u32 vifRead32(u32 mem);
_vifT extern bool vifWrite32(u32 mem, u32 value);
extern void vif0Interrupt();
extern void vif0VUFinish();
extern void vif0Reset();

extern void vif1Interrupt();
extern void vif1VUFinish();
extern void vif1Reset();

typedef int FnType_VifCmdHandler(int pass, const u32* data);
typedef FnType_VifCmdHandler* Fnptr_VifCmdHandler;

alignas(16) extern const Fnptr_VifCmdHandler vifCmdHandler[2][128];

// These commands have no payload and complete on the first pass.
// The normal handlers use the same updates when command tracing is active.
template <int idx>
static PCSX2_FORCE_INLINE bool ApplyVifSetup(VIFregisters& regs, vifStruct& vif, u32 command)
{
	switch (command)
	{
		case 0x01: // STCYCL
			regs.cycle.cl = static_cast<u8>(regs.code);
			regs.cycle.wl = static_cast<u8>(regs.code >> 8u);
			break;
		case 0x02: // OFFSET
			if constexpr (!idx)
			{
				return false;
			}
			regs.stat.DBF = false;
			regs.ofst = regs.code & 0x3ffu;
			regs.tops = regs.base;
			break;
		case 0x03: // BASE
			if constexpr (!idx)
			{
				return false;
			}
			regs.base = regs.code & 0x3ffu;
			break;
		case 0x04: // ITOP
			regs.itops = regs.code & 0x3ffu;
			break;
		case 0x05: // STMOD
			regs.mode = regs.code & 3u;
			break;
		case 0x07: // MARK
			regs.mark = static_cast<u16>(regs.code);
			regs.stat.MRK = true;
			break;
		default:
			return false;
	}
	vif.cmd = 0;
	vif.pass = 0;
	return true;
}

static PCSX2_FORCE_INLINE void ApplyVifMask(VIFregisters& regs, vifStruct& vif, u32 mask)
{
	regs.mask = mask;
	vif.tag.size = 0;
	vif.cmd = 0;
	vif.pass = 0;
}

PCSX2_FORCE_INLINE static int vifLimit(int a, int max)
{
	return ((a > max) ? max : a);
}

enum VifModes : u8
{
	VIF_NORMAL_TO_MEM_MODE = 0,
	VIF_NORMAL_FROM_MEM_MODE = 1,
	VIF_CHAIN_MODE = 2
};

// Generic constants
static const unsigned int VIF0intc = 4;
static const unsigned int VIF1intc = 5;

extern u32 g_vif0Cycles;
extern u32 g_vif1Cycles;

extern void vif0FLUSH();
extern void vif1FLUSH();

extern void vifExecQueue(int idx);
