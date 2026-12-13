// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "Common.h"

#include "SPR.h"
#include "VUmicro.h"
#include "MTVU.h"

static bool spr0finished = false;
static bool spr1finished = false;
static u32 mfifotransferred = 0; // FIXME: Remove next time someone bumps savestates, no longer required.

// Call after SPRdmaGetAddr, which already drains the MTVU queue for both
// VU1 banks. No new work can be submitted by the EE during this transfer.
static void SyncSprVU(u32 madr, bool write)
{
	if ((madr & 0x70000000u) == 0x70000000u)
	{
		return;
	}

	const u32 address = madr & 0x1ffffff0u;
	if (address < 0x11000000u || address >= 0x11010000u)
	{
		return;
	}

	if (address < 0x11008000u)
	{
		if (VU0.VI[REG_VPU_STAT].UL & 1u)
		{
			vu0FinishMicro();
			CpuVU1->ExecuteBlock(0);
		}
	}
	else if ((VU0.VI[REG_VPU_STAT].UL & 0x100u) && (!THREAD_VU1 || !write))
	{
		if (!THREAD_VU1)
		{
			CpuVU1->Execute(vu1RunCycles);
		}
		cpuRegs.cycle = VU1.cycle;
		CpuVU0->ExecuteBlock(0);
	}
}

static void WriteSprSpan(u32 madr, void* target, const void* source, u32 bytes)
{
	SyncSprVU(madr, true);
	const u32 bank = madr & 0x1fffc000u;
	if ((madr & 0x70000000u) != 0x70000000u && (bank == 0x11000000u || bank == 0x11008000u))
	{
		// Match MPG uploads, including VU0 mirrors and repeated code.
		(bank == 0x11000000u ? CpuVU0 : CpuVU1)->WriteMicroProgram(madr & ~15u, source, bytes);
		return;
	}
	std::memmove(target, source, bytes);
}

// Keep both ends inside their current physical mappings. VU0's 4 KiB
// mirrors and VU1's 16 KiB banks must be remapped independently of SADR.
static PCSX2_FORCE_INLINE u32 SprContiguousQwc(u32 madr, u32 requested)
{
	const u32 physical = madr & 0x1ffffff0u;
	if ((madr & 0x70000000u) == 0x70000000u)
	{
		return std::min(requested, (0x4000u - (physical & 0x3ff0u)) / 16u);
	}
	if (physical < Ps2MemSize::ExposedRam)
	{
		return std::min(requested, (Ps2MemSize::ExposedRam - physical) / 16u);
	}
	if (physical < 0x10000000u)
	{
		return std::min(requested, (0x10000000u - physical) / 16u);
	}
	const u32 mask = physical < 0x11008000u ? 0xfffu : 0x3fffu;
	return std::min(requested, (mask + 1u - (physical & mask)) / 16u);
}

// Main RAM and scratch are separate allocations. Keep the alias-aware
// path for SPR self-transfers, VU banks and unmapped addresses.
static PCSX2_FORCE_INLINE void CopyRamQwords(u8* dest, const u8* source, u32 count)
{
	if (count == 1)
	{
		std::memcpy(dest, source, 16);
	}
	else if (count == 2)
	{
		std::memcpy(dest, source, 32);
	}
	else if (count == 4)
	{
		std::memcpy(dest, source, 64);
	}
	else
	{
		std::memcpy(dest, source, count * 16u);
	}
}

static void memcpy_to_spr(u32 dst, const u8* src, size_t size)
{
	dst &= 0x3ff0u;
	const size_t first = std::min(size, static_cast<size_t>(Size16KiB - dst));
	std::memmove(&psSu128(dst), src, first);
	if (first < size)
	{
		std::memmove(&psSu128(0), src + first, size - first);
	}
}

int SPR0chainImpl()
{
	int partialqwc = 0;
	if (spr0ch.qwc == 0)
	{
		return 0;
	}
	const bool main_ram = spr0ch.madr < Ps2MemSize::ExposedRam;
	u8* const pMem = main_ram ? eeMem->Main + (spr0ch.madr & ~15u) :
	                            reinterpret_cast<u8*>(SPRdmaGetAddr(spr0ch.madr, true));
	if (!pMem)
	{
		throwBusError("SPR0 destination");
		spr0ch.qwc = 0;
		return 0;
	}

	if (spr0ch.madr >= dmacRegs.rbor.ADDR && spr0ch.madr < (dmacRegs.rbor.ADDR + dmacRegs.rbsr.RMSK + 16u))
	{
		if (dmacRegs.rbsr.RMSK == 0) // Shortcut when MFIFO isn't set up with a size (Hitman series)
		{
			spr0ch.madr += spr0ch.qwc << 4;
			spr0ch.sadr += spr0ch.qwc << 4;
			spr0ch.sadr &= 0x3FFFu; // Limited to 16K
			spr0ch.qwc = 0;
		}
		else
		{
			partialqwc = static_cast<int>(std::min(spr0ch.qwc, 0x400u - ((spr0ch.sadr & 0x3fffu) >> 4)));

			if ((spr0ch.madr & ~static_cast<u32>(dmacRegs.rbsr.RMSK)) != dmacRegs.rbor.ADDR)
			{
				Console.WriteLn("SPR MFIFO Write outside MFIFO area");
			}

			if (!hwMFIFOWrite(spr0ch.madr, &psSu128(spr0ch.sadr & 0x3ff0u), partialqwc))
			{
				spr0ch.qwc = 0;
				spr0finished = true;
				return 0;
			}
			spr0ch.madr += static_cast<u32>(partialqwc) << 4;
			spr0ch.madr = dmacRegs.rbor.ADDR + (spr0ch.madr & dmacRegs.rbsr.RMSK);
			spr0ch.sadr += static_cast<u32>(partialqwc) << 4;
			spr0ch.sadr &= 0x3FFFu; // Limited to 16K
			spr0ch.qwc -= partialqwc;
		}
		spr0finished = true;
	}
	else
	{

		// Taking an arbitary small value for games which like to check the QWC/MADR instead of STR, so get most of
		// the cycle delay out of the way before the end.
		const u32 available = std::min(spr0ch.qwc, 0x400u - ((spr0ch.sadr & 0x3fffu) >> 4));
		const u8* const source = eeMem->Scratch + (spr0ch.sadr & 0x3ff0u);
		if (main_ram)
		{
			const u32 limit = (Ps2MemSize::ExposedRam - (spr0ch.madr & ~15u)) / 16u;
			const u32 count = std::min(available, limit);
			CopyRamQwords(pMem, source, count);
			partialqwc = static_cast<int>(count);
		}
		else
		{
			partialqwc = static_cast<int>(SprContiguousQwc(spr0ch.madr, available));
			WriteSprSpan(spr0ch.madr, pMem, source, static_cast<u32>(partialqwc) * 16u);
		}

		spr0ch.madr += static_cast<u32>(partialqwc) << 4;
		spr0ch.sadr += static_cast<u32>(partialqwc) << 4;
		spr0ch.sadr &= 0x3FFFu; // Limited to 16K
		spr0ch.qwc -= partialqwc;
	}

	if (spr0ch.qwc == 0 && dmacRegs.ctrl.STS == STS_fromSPR)
	{
		if (spr0ch.chcr.MOD == NORMAL_MODE || spr0ch.chcr.tag().ID == TAG_CNTS)
		{
			//DevCon.Warning("SPR0 %s Stall Control", spr0ch.chcr.MOD == NORMAL_MODE ? "Normal" : "Chain");
			dmacRegs.stadr.ADDR = spr0ch.madr; // Copy MADR to DMAC_STADR stall addr register
		}
	}

	return (partialqwc); // Bus is 1/2 the ee speed
}

PCSX2_FORCE_INLINE void SPR0chain()
{
	const int cycles = SPR0chainImpl() * BIAS;
	CPU_INT(DMAC_FROM_SPR, cycles);
}

template <bool from_spr>
static bool CopySprSpan(u32 madr, u32 offset, u32 count, bool mfifo)
{
	if (mfifo)
	{
		return hwMFIFOWrite(madr, &psSu128(offset), count);
	}

	tDMA_TAG* const memory = SPRdmaGetAddr(madr, from_spr);
	if (!memory)
	{
		throwBusError("SPR interleave");
		return false;
	}
	if constexpr (from_spr)
	{
		WriteSprSpan(madr, memory, &psSu128(offset), count * 16u);
	}
	else
	{
		SyncSprVU(madr, false);
		std::memmove(&psSu128(offset), memory, count * 16u);
	}
	return true;
}

// A strided group is contiguous in both memories until a scratch
// wrap or the end of mapped RAM. Keep the cursors local and let the
// normal path handle the final partial group and split transfers.
template <bool from_spr, u32 Group>
static void CopyStridedRam(DMACh& channel, u32 sqwc)
{
	constexpr u32 bytes = Group * 16u;
	const u32 stride = bytes + sqwc * 16u;
	const u32 last = Ps2MemSize::ExposedRam - bytes;
	u32 address = channel.madr;
	u32 offset = channel.sadr & 0x3ff0u;
	u32 remaining = channel.qwc;
	while (remaining >= Group && (address & ~15u) <= last)
	{
		u8* const ram = eeMem->Main + (address & ~15u);
		u8* const scratch = eeMem->Scratch + offset;
		if constexpr (Group > 1)
		{
			if (offset > Ps2MemSize::Scratch - bytes)
			{
				break;
			}
		}
		if constexpr (from_spr)
		{
			std::memcpy(ram, scratch, bytes);
		}
		else
		{
			std::memcpy(scratch, ram, bytes);
		}
		address += stride;
		offset = (offset + bytes) & 0x3ff0u;
		remaining -= Group;
	}
	if (remaining != channel.qwc)
	{
		channel.madr = address;
		channel.sadr = offset;
		channel.qwc = remaining;
	}
}

template <bool from_spr>
static void CopyRamGroups(DMACh& channel, u32 tqwc, u32 sqwc)
{
	if (sqwc != 0)
	{
		switch (tqwc)
		{
			case 1:
				return CopyStridedRam<from_spr, 1>(channel, sqwc);
			case 2:
				return CopyStridedRam<from_spr, 2>(channel, sqwc);
			case 4:
				return CopyStridedRam<from_spr, 4>(channel, sqwc);
			default:
				break;
		}
	}
	while (channel.qwc != 0 && channel.madr < Ps2MemSize::ExposedRam)
	{
		const u32 ram = channel.madr & ~15u;
		const u32 scratch = channel.sadr & 0x3ff0u;
		const u32 available = std::min(Ps2MemSize::ExposedRam - ram, 0x4000u - scratch) / 16u;
		const u32 count = sqwc == 0 ? std::min(channel.qwc, available) : std::min(channel.qwc, tqwc);
		if (count > available)
		{
			// The slow path splits this group and applies its skip just once.
			return;
		}

		u8* const main_ptr = eeMem->Main + ram;
		u8* const scratch_ptr = eeMem->Scratch + scratch;
		u8* const dest = from_spr ? main_ptr : scratch_ptr;
		const u8* const source = from_spr ? scratch_ptr : main_ptr;
		CopyRamQwords(dest, source, count);

		channel.madr += (count + sqwc) * 16u;
		channel.sadr = (scratch + count * 16u) & 0x3fffu;
		channel.qwc -= count;
	}
}

template <bool from_spr>
static void TransferSprInterleave(DMACh& channel, u32 tqwc, u32 sqwc)
{
	const bool mfifo = from_spr && (dmacRegs.ctrl.MFD == MFD_VIF1 || dmacRegs.ctrl.MFD == MFD_GIF);
	while (channel.qwc != 0)
	{
		// A scratch wrap can split a group. Resume the RAM path on the
		// next group instead of remapping every remaining transfer.
		if (!mfifo && channel.madr < Ps2MemSize::ExposedRam)
		{
			CopyRamGroups<from_spr>(channel, tqwc, sqwc);
			if (!channel.qwc)
			{
				break;
			}
		}
		u32 remaining = std::min(tqwc, channel.qwc);
		while (remaining != 0)
		{
			const u32 offset = channel.sadr & 0x3ff0u;
			const u32 available = std::min(remaining, (0x4000u - offset) / 16u);
			const u32 count = mfifo ? available : SprContiguousQwc(channel.madr, available);
			if (!CopySprSpan<from_spr>(channel.madr, offset, count, mfifo))
			{
				channel.qwc = 0;
				return;
			}
			channel.sadr = (offset + count * 16u) & 0x3fffu;
			channel.madr += count * 16u;
			channel.qwc -= count;
			remaining -= count;
		}
		// Apply the skip once per interleave group, including split groups.
		channel.madr += sqwc * 16u;
	}
}

void SPR0interleave()
{
	int qwc = spr0ch.qwc;
	int tqwc = dmacRegs.sqwc.TQWC;
	const int sqwc = static_cast<int>(dmacRegs.sqwc.SQWC);

	if (tqwc == 0)
	{
		tqwc = qwc;
	}
	//Console.WriteLn("dmaSPR0 interleave");
	SPR_LOG("SPR0 interleave size=%d, tqwc=%d, sqwc=%d, addr=%lx sadr=%lx",
		spr0ch.qwc, tqwc, sqwc, spr0ch.madr, spr0ch.sadr);

	CPU_INT(DMAC_FROM_SPR, qwc * BIAS);

	TransferSprInterleave<true>(spr0ch, tqwc, sqwc);
	if (dmacRegs.ctrl.STS == STS_fromSPR)
	{
		//DevCon.Warning("SPR0 Interleave Stall Control");
		dmacRegs.stadr.ADDR = spr0ch.madr; // Copy MADR to DMAC_STADR stall addr register
	}
	spr0ch.qwc = 0;
}

static PCSX2_FORCE_INLINE void dmaSPR0Impl()
{
	// Transfer Dn_QWC from SPR to Dn_MADR
	switch (spr0ch.chcr.MOD)
	{
		case NORMAL_MODE:
		{
			if (dmacRegs.ctrl.STS == STS_fromSPR) // STS == fromSPR
			{
				dmacRegs.stadr.ADDR = spr0ch.madr;
			}
			SPR0chain();
			spr0finished = true;
			return;
		}
		case CHAIN_MODE:
		{
			bool done = false;

			if (spr0ch.qwc > 0)
			{
				SPR0chain();
				return;
			}
			// Latch the aligned header before a self-transfer can overwrite it.
			tDMA_TAG ptag[2];
			const u32 offset = spr0ch.sadr & 0x3ff0u;
			std::memcpy(ptag, eeMem->Scratch + offset, sizeof(ptag));
			spr0ch.sadr = (offset + 16u) & 0x3fffu;

			spr0ch.unsafeTransfer(ptag);

			spr0ch.madr = ptag[1]._u32; // MADR = ADDR field + SPR

			SPR_LOG("spr0 dmaChain %8.8x_%8.8x size=%d, id=%d, addr=%lx spr=%lx",
				ptag[1]._u32, ptag[0]._u32, spr0ch.qwc, ptag->ID, spr0ch.madr, spr0ch.sadr);

			switch (ptag->ID)
			{
				case TAG_CNTS: // CNTS - Transfer QWC following the tag (Stall Control)
					if (dmacRegs.ctrl.STS == STS_fromSPR) // STS == fromSPR - Initial Value
					{
						dmacRegs.stadr.ADDR = spr0ch.madr;
					}
					break;

				case TAG_CNT: // CNT - Transfer QWC following the tag.
					done = false;
					break;

				case TAG_END: // End - Transfer QWC following the tag
					done = true;
					break;

				default:
					break;
			}

			SPR0chain();

			if (spr0ch.chcr.TIE && ptag->IRQ) // Check TIE bit of CHCR and IRQ bit of tag
			{
				//Console.WriteLn("SPR0 TIE");
				done = true;
			}

			spr0finished = done;
			SPR_LOG("spr0 dmaChain complete %8.8x_%8.8x size=%d, id=%d, addr=%lx spr=%lx",
				ptag[1]._u32, ptag[0]._u32, spr0ch.qwc, ptag->ID, spr0ch.madr);
			break;
		}
		//case INTERLEAVE_MODE:
		default:
		{
			SPR0interleave();
			spr0finished = true;
			break;
		}
	}
}

void SPRFROMinterrupt()
{

	if (!spr0finished || spr0ch.qwc > 0)
	{
		dmaSPR0Impl();

		// The qwc check is simply because having data still to transfer from the packet can freak games out if they do a d.tadr == s.madr check
		// and there is still data to come over (FF12 ingame menu)
		if (spr0ch.qwc == 0)
		{
			switch (dmacRegs.ctrl.MFD)
			{
				case MFD_VIF1: // Most common case.
				case MFD_GIF:
					hwMFIFOResume();
					break;
				default:
					break;
			}
		}

		return;
	}

	spr0ch.chcr.STR = false;
	hwDmacIrq(DMAC_FROM_SPR);
	DMA_LOG("SPR0 DMA End");
}

void dmaSPR0() // fromSPR
{
	SPR_LOG("dmaSPR0 chcr = %lx, madr = %lx, qwc  = %lx, sadr = %lx",
		spr0ch.chcr._u32, spr0ch.madr, spr0ch.qwc, spr0ch.sadr);


	spr0finished = false; //Init

	if (spr0ch.chcr.MOD == CHAIN_MODE && spr0ch.qwc > 0)
	{
		//DevCon.Warning(L"SPR0 QWC on Chain " + spr0ch.chcr.desc());
		if (spr0ch.chcr.tag().ID == TAG_END) // But not TAG_REFE?
		{ // correct not REFE, Destination Chain doesnt have REFE!
			spr0finished = true;
		}
	}

	SPRFROMinterrupt();
}

PCSX2_FORCE_INLINE static void SPR1transfer(const void* data, int qwc)
{
	memcpy_to_spr(spr1ch.sadr, static_cast<const u8*>(data), static_cast<size_t>(qwc) * 16u);
	spr1ch.sadr += qwc * 16;
	spr1ch.sadr &= 0x3ff0u; // Quadword-aligned within the scratchpad.
}



int SPR1chainImpl()
{
	if (spr1ch.qwc == 0)
	{
		return 0;
	}

	// Keep a single DMA event across scratch wrap. Games may poll MADR/QWC
	// before STR clears, so only advance one scratchpad's worth per event.
	u32 count = std::min(spr1ch.qwc, 0x400u);
	if (spr1ch.madr < Ps2MemSize::ExposedRam)
	{
		const u32 ram = spr1ch.madr & ~15u;
		const u32 scratch = spr1ch.sadr & 0x3ff0u;
		count = std::min(count, (Ps2MemSize::ExposedRam - ram) / 16u);
		const u32 first = std::min(count, (0x4000u - scratch) / 16u);
		CopyRamQwords(eeMem->Scratch + scratch, eeMem->Main + ram, first);
		if (first < count)
		{
			CopyRamQwords(eeMem->Scratch, eeMem->Main + ram + first * 16u, count - first);
		}
		spr1ch.sadr = (scratch + count * 16u) & 0x3ff0u;
	}
	else
	{
		const tDMA_TAG* const source = SPRdmaGetAddr(spr1ch.madr, false);
		if (!source)
		{
			throwBusError("SPR1 source");
			spr1ch.qwc = 0;
			return 0;
		}
		count = SprContiguousQwc(spr1ch.madr, count);
		SyncSprVU(spr1ch.madr, false);
		SPR1transfer(source, static_cast<int>(count));
	}
	spr1ch.madr += count * 16u;
	spr1ch.qwc -= count;
	hwDmacSrcTadrInc(spr1ch);
	return static_cast<int>(count);
}

PCSX2_FORCE_INLINE void SPR1chain()
{
	int cycles = 0;
	cycles = SPR1chainImpl() * BIAS;
	CPU_INT(DMAC_TO_SPR, cycles);
}

void SPR1interleave()
{
	int qwc = spr1ch.qwc;
	int tqwc = dmacRegs.sqwc.TQWC;
	const int sqwc = static_cast<int>(dmacRegs.sqwc.SQWC);

	if (tqwc == 0)
	{
		tqwc = qwc;
	}
	SPR_LOG("SPR1 interleave size=%d, tqwc=%d, sqwc=%d, addr=%lx sadr=%lx",
		spr1ch.qwc, tqwc, sqwc, spr1ch.madr, spr1ch.sadr);
	CPU_INT(DMAC_TO_SPR, qwc * BIAS);
	TransferSprInterleave<false>(spr1ch, tqwc, sqwc);
}

void dmaSPR1Impl() // toSPR work function
{
	switch (spr1ch.chcr.MOD)
	{
		case NORMAL_MODE:
		{
			//int cycles = 0;
			// Transfer Dn_QWC from Dn_MADR to SPR1
			SPR1chain();
			spr1finished = true;
			return;
		}
		case CHAIN_MODE:
		{
			tDMA_TAG* ptag;
			bool done = false;

			if (spr1ch.qwc > 0)
			{
				SPR_LOG("spr1 Normal or in Progress size=%d, addr=%lx taddr=%lx saddr=%lx", spr1ch.qwc, spr1ch.madr, spr1ch.tadr, spr1ch.sadr);
				// Transfer Dn_QWC from Dn_MADR to SPR1
				SPR1chain();
				return;
			}
			// Chain Mode

			// Synchronize the tag source before decoding it, even with TTE off.
			ptag = SPRdmaGetAddr(spr1ch.tadr, false);
			SyncSprVU(spr1ch.tadr, false);

			if (!spr1ch.transfer("SPR1 Tag", ptag))
			{
				spr1finished = true;
				spr1ch.chcr.STR = false;
				return;
			}

			const tDMA_TAG tag = ptag[0];
			spr1ch.madr = ptag[1]._u32; // MADR = ADDR field + SPR

			// Transfer dma tag if tte is set
			if (spr1ch.chcr.TTE)
			{
				SPR_LOG("SPR TTE: %x_%x\n", ptag[3]._u32, ptag[2]._u32);
				SPR1transfer(ptag, 1); // Transfer Tag
			}

			SPR_LOG("spr1 dmaChain %8.8x_%8.8x size=%d, id=%d, addr=%lx taddr=%lx saddr=%lx",
				ptag[1]._u32, ptag[0]._u32, spr1ch.qwc, ptag->ID, spr1ch.madr, spr1ch.tadr, spr1ch.sadr);

			done = hwDmacSrcChain(spr1ch, tag.ID);
			SPR1chain(); // Transfers the data set by the switch

			if (spr1ch.chcr.TIE && tag.IRQ) // Check TIE bit of CHCR and IRQ bit of tag
			{
				SPR_LOG("dmaIrq Set");

				//Console.WriteLn("SPR1 TIE");
				done = true;
			}

			spr1finished = done;
			break;
		}
		//case INTERLEAVE_MODE:
		default:
		{
			SPR1interleave();
			spr1finished = true;
			break;
		}
	}
}

void dmaSPR1() // toSPR
{
	SPR_LOG("dmaSPR1 chcr = 0x%x, madr = 0x%x, qwc  = 0x%x\n"
			"        tadr = 0x%x, sadr = 0x%x",
		spr1ch.chcr._u32, spr1ch.madr, spr1ch.qwc,
		spr1ch.tadr, spr1ch.sadr);

	spr1finished = false; // Init

	if (spr1ch.chcr.MOD == CHAIN_MODE && spr1ch.qwc > 0)
	{
		//DevCon.Warning(L"SPR1 QWC on Chain " + spr1ch.chcr.desc());
		if ((spr1ch.chcr.tag().ID == TAG_END) || (spr1ch.chcr.tag().ID == TAG_REFE) || (spr1ch.chcr.tag().IRQ && spr1ch.chcr.TIE))
		{
			spr1finished = true;
		}
	}

	SPRTOinterrupt();
}

void SPRTOinterrupt()
{
	SPR_LOG("SPR1 Interrupt");
	if (!spr1finished || spr1ch.qwc > 0)
	{
		dmaSPR1Impl();
		return;
	}

	DMA_LOG("SPR1 DMA End");
	spr1ch.chcr.STR = false;
	hwDmacIrq(DMAC_TO_SPR);
}

bool SaveStateBase::sprFreeze()
{
	if (!FreezeTag("SPRdma"))
	{
		return false;
	}

	Freeze(spr0finished);
	Freeze(spr1finished);
	Freeze(mfifotransferred);

	return IsOkay();
}
