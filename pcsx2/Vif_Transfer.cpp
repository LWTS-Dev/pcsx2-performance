// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "Common.h"
#include "MTVU.h"
#include "Vif_Dma.h"
#include "Vif_Dynarec.h"

//------------------------------------------------------------------
// VifCode Transfer Interpreter (Vif0/Vif1)
//------------------------------------------------------------------

// Leave the last NOP before MSKPATH3 to the handler for its timing stall.
static PCSX2_FORCE_INLINE u32 CountVifPadding(const u32* data, u32 size)
{
	u32 count = 1;
	// NUM and IMM are ignored on NOP. Stop at an IRQ even when masked.
	while (count < size && (data[count] >> 24) == 0)
	{
		++count;
	}
	if (count < size && (data[count] & 0x7f000001u) == 0x06000001u)
	{
		--count;
	}
	return count;
}

// Setup writes and padding can share one dispatch. Preserve interrupts,
// queued program execution, MSKPATH3 stalls and split payload boundaries.
template <int idx>
static PCSX2_FORCE_INLINE u32 ContinueVifSetup(vifStruct& vif, const u32* data, u32 used)
{
	if (vif.irq)
	{
		return used;
	}

	while (used < vif.vifpacketsize)
	{
		const u32 code = data[used];
		if (!(code >> 24) && !vif.queued_program)
		{
			const u32 padding = CountVifPadding(data + used, vif.vifpacketsize - used);
			if (!padding)
			{
				break;
			}
			used += padding;
			vifXRegs.code = data[used - 1];
			continue;
		}
		const u32 cmd = code >> 24;
		if (cmd == 0x20 && vif.vifpacketsize - used >= 2)
		{
			vifXRegs.code = code;
			ApplyVifMask(vifXRegs, vif, data[used + 1]);
			used += 2;
			continue;
		}

		// A complete STROW or STCOL can follow STCYCL/STMASK in the same
		// DMA span. Leave threaded mask notification and split transfers to
		// the regular handler. A high IRQ bit never matches this command.
		if ((cmd == 0x30 || cmd == 0x31) && vif.vifpacketsize - used >= 5 &&
			!vif.queued_program && (!idx || !THREAD_VU1))
		{
			u128& mask = cmd == 0x30 ? vif.MaskRow : vif.MaskCol;
			std::memcpy(&mask, data + used + 1, sizeof(mask));
			vifXRegs.code = code;
			vif.tag.addr = 4;
			vif.tag.size = 0;
			used += 5;
			continue;
		}

		// STCYCL, OFFSET, BASE, ITOP, STMOD and MARK. VIF0 lacks OFFSET/BASE.
		constexpr u32 commands = idx ? 0xbeu : 0xb2u;
		if (cmd > 7 || !(commands & (1u << cmd)))
		{
			break;
		}
		vifXRegs.code = code;
		ApplyVifSetup<idx>(vifXRegs, vif, cmd);
		++used;
	}
	return used;
}

// Return the words consumed inline, or zero to dispatch this command.
template <int idx>
static PCSX2_FORCE_INLINE u32 BeginVifCommand(vifStruct& vifX, const u32* data, u32 code)
{
	vifXRegs.code = code;
	vifX.cmd = code >> 24;
	const u32 command = vifX.cmd & 0x7fu;
	if (!IsDevBuild && command <= 0x20)
	{
		const bool padding = vifX.cmd == 0 && !vifX.queued_program && !vifX.pass && !vifX.irq;
		if (padding)
		{
			const u32 used = CountVifPadding(data, vifX.vifpacketsize);
			if (!used)
			{
				return 0;
			}
			vifXRegs.code = data[used - 1];
			return ContinueVifSetup<idx>(vifX, data, used);
		}

		if (command <= 7 && !vifX.pass && ApplyVifSetup<idx>(vifXRegs, vifX, command))
		{
			return ContinueVifSetup<idx>(vifX, data, 1);
		}
		if (command == 0x20 && !vifX.pass && vifX.vifpacketsize >= 2)
		{
			ApplyVifMask(vifXRegs, vifX, data[1]);
			return ContinueVifSetup<idx>(vifX, data, 2);
		}
	}
	VIF_LOG("New VifCMD %x tagsize %x irq %d", vifX.cmd, vifX.tag.size, vifX.irq);
	if (IsDevBuild && TraceLogging.EE.VIFcode.IsActive())
	{
		vifCmdHandler[idx][vifX.cmd & 0x7f](2, data);
	}
	return 0;
}

// Interprets packet
template <int idx>
void vifTransferLoop(u32* data)
{
	vifStruct& vifX = GetVifX;

	u32& pSize = vifX.vifpacketsize;

	int ret = 0;

	vifXRegs.stat.VPS |= VPS_TRANSFERRING;
	vifXRegs.stat.ER1 = false;
	while (pSize > 0 && !vifX.vifstalled.enabled)
	{
		if (!vifX.cmd)
		{
			// MII only matters for a pending interrupt or a header requesting one.
			if (vifX.irq && !vifXRegs.err.MII && !CHECK_VIF1STALLHACK)
			{
				break;
			}
			const u32 code = data[0];
			if ((code & 0x80000000u) && !vifXRegs.err.MII)
			{
				vifX.irq |= 1;
			}

			const u32 consumed = BeginVifCommand<idx>(vifX, data, code);
			if (consumed)
			{
				data += consumed;
				pSize -= consumed;
				continue;
			}
		}

		// UNPACK covers 60-7F, except S/V2/V3 with VL=3. V4-5 is valid.
		// Skip the indirect handler lookup for both new and split payloads.
		const u32 cmd = vifX.cmd & 0x7fu;
		const bool unpack = cmd >= 0x60 && ((cmd & 3u) != 3u || (cmd & 15u) == 15u);
		if (unpack && static_cast<u32>(vifX.pass) <= 1u)
		{
			ret = vifUnpackCommand<idx>(vifX.pass, data);
		}
		else
		{
			ret = vifCmdHandler[idx][cmd](vifX.pass, data);
		}
		data += ret;
		pSize -= ret;
		if (vifX.vifstalled.enabled)
		{
			const int current_STR = idx ? vif1ch.chcr.STR : vif0ch.chcr.STR;
			if (!current_STR)
			{
				DevCon.Warning("Warning! VIF%d stalled during FIFO transfer!", idx);
			}
		}
	}
}

_vifT static PCSX2_FORCE_INLINE bool vifTransfer(u32* data, int size, bool TTE, bool dma_payload)
{
	vifStruct& vifX = GetVifX;

	// irqoffset necessary to add up the right qws, or else will spin (spiderman)
	int transferred = vifX.irqoffset.enabled ? vifX.irqoffset.value : 0;

	vifX.vifpacketsize = size;
	const bool batch = idx == 1 && THREAD_VU1;
	if (batch)
	{
		vu1Thread.BeginVifTransfer();
	}
	vifTransferLoop<idx>(data);
	if (batch)
	{
		vu1Thread.EndVifTransfer();
	}

	transferred += size - vifX.vifpacketsize;

	//Make this a minimum of 1 cycle so if it's the end of the packet it doesnt just fall through.
	//Metal Saga can do this, just to be safe :)
	const u32 cycles = std::max(1u, (transferred * BIAS) >> 2);
	if (!idx)
		g_vif0Cycles += cycles;
	else
		g_vif1Cycles += dma_payload ? EmuConfig.Speedhacks.GraphicsDmaCycles(cycles) : cycles;

	vifX.irqoffset.value = transferred % 4; // cannot lose the offset

	if (vifX.irq && vifX.cmd == 0)
	{
		VIF_LOG("Vif%d IRQ Triggering", idx);
		//Always needs to be set to return to the correct offset if there is data left.
		vifX.vifstalled.enabled = VifStallEnable(vifXch);
		vifX.vifstalled.value = VIF_IRQ_STALL;
	}

	if (!TTE) // *WARNING* - Tags CAN have interrupts! so lets just ignore the dma modifying stuffs (GT4)
	{
		transferred = transferred >> 2;
		transferred = std::min((int)vifXch.qwc, transferred);
		vifXch.madr += (transferred << 4);
		vifXch.qwc -= transferred;

		hwDmacSrcTadrInc(vifXch);

		vifX.irqoffset.enabled = false;

		if (!vifXch.qwc)
			vifX.inprogress &= ~0x1;
		else if (vifX.irqoffset.value != 0)
			vifX.irqoffset.enabled = true;
	}
	else
	{
		if (vifX.irqoffset.value != 0)
		{
			vifX.irqoffset.enabled = true;
		}
		else
			vifX.irqoffset.enabled = false;
	}

	vifExecQueue(idx);

	return !vifX.vifstalled.enabled;
}

// When TTE is set to 1, MADR and QWC are not updated as part of the transfer.
bool VIF0transfer(u32* data, int size, bool TTE)
{
	return vifTransfer<0>(data, size, TTE, false);
}
void VIF1writeFifo(u32* data)
{
	vifTransfer<1>(data, 4, false, false);
}

bool VIF1transfer(u32* data, int size, bool TTE)
{
	const bool result = vifTransfer<1>(data, size, TTE, !TTE);
	if (DmaProfile::enabled && !TTE)
		DmaProfile::Payload(dmacRegs.ctrl.MFD == MFD_VIF1 ? DMAC_MFIFO_VIF : DMAC_VIF1, (size - vif1.vifpacketsize) * 4);
	return result;
}
