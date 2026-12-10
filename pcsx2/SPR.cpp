// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "Common.h"

#include "SPR.h"
#include "VUmicro.h"
#include "MTVU.h"

static bool spr0finished = false;
static bool spr1finished = false;
static u32 mfifotransferred = 0; // FIXME: Remove next time someone bumps savestates, no longer required.

static void TestClearVUs(u32 madr, u32 qwc, bool isWrite)
{
	if (madr >= 0x11000000 && (madr < 0x11010000))
	{
		// Access to VU memory is only allowed when the VU is stopped
		// Use Psychonauts for testing

		if ((madr < 0x11008000) && (VU0.VI[REG_VPU_STAT].UL & 0x1u))
		{
			vu0FinishMicro();
			//Catch up VU1 too
			CpuVU1->ExecuteBlock(0);
		}
		if ((madr >= 0x11008000) && (VU0.VI[REG_VPU_STAT].UL & 0x100u) && (!THREAD_VU1 || !isWrite))
		{
			if (THREAD_VU1)
			{
				vu1Thread.WaitVU();
			}
			else
			{
				CpuVU1->Execute(vu1RunCycles);
			}
			cpuRegs.cycle = VU1.cycle;
			//Catch up VU0 too
			CpuVU0->ExecuteBlock(0);
		}

		if (madr < 0x11004000)
		{
			if (isWrite)
			{
				DbgCon.Warning("scratch pad clearing vu0");

				CpuVU0->Clear(madr & 0xfffu, qwc * 16);
			}

			if (((madr & 0xff0u) + (qwc * 16)) > 0x1000)
			{
				DevCon.Warning("Warning! SPR%d Crossing in to VU0 Micro Mirror address! Start MADR = %x, End MADR = %x", isWrite ? 0 : 1, madr, madr + (qwc * 16));
			}
		}
		else if (madr >= 0x11008000 && madr < 0x1100c000)
		{
			if (isWrite)
			{
				DbgCon.Warning("scratch pad clearing vu1");

				CpuVU1->Clear(madr & 0x3fffu, qwc * 16);
			}
		}
		else if (madr >= 0x11004000 && madr < 0x11008000)
		{
			// SPR trying to write to to VU0 Mem mirror address.
			if (((madr & 0xff0u) + (qwc * 16)) > 0x1000)
			{
				DevCon.Warning("Warning! SPR%d Crossing in to VU0 Mem Mirror address! Start MADR = %x, End MADR = %x", isWrite ? 0 : 1, madr, madr + (qwc * 16));
			}
		}
	}
}

static void memcpy_to_spr(u32 dst, const u8* src, size_t size)
{
	dst &= static_cast<u32>(Size16KiB - 1);

	if (dst + size >= Size16KiB)
	{
		const size_t end = Size16KiB - dst;
		memcpy(&psSu128(dst), src, end);

		src += end;
		memcpy(&psSu128(0), src, size - end);
	}
	else
	{
		memcpy(&psSu128(dst), src, size);
	}
}

static void memcpy_from_spr(u8* dst, u32 src, size_t size)
{
	src &= static_cast<u32>(Size16KiB - 1);

	if (src + size >= Size16KiB)
	{
		const size_t end = Size16KiB - src;
		memcpy(dst, &psSu128(src), end);

		dst += end;
		memcpy(dst, &psSu128(0), size - end);
	}
	else
	{
		memcpy(dst, &psSu128(src), size);
	}
}

int SPR0chainImpl()
{
	tDMA_TAG* pMem;
	int partialqwc = 0;
	if (spr0ch.qwc == 0)
	{
		return 0;
	}
	pMem = SPRdmaGetAddr(spr0ch.madr, true);
	if (pMem == NULL)
	{
		return -1;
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

			hwMFIFOWrite(spr0ch.madr, &psSu128(spr0ch.sadr), partialqwc);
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
		partialqwc = static_cast<int>(std::min(spr0ch.qwc, 0x400u - ((spr0ch.sadr & 0x3fffu) >> 4)));
		memcpy_from_spr((u8*)pMem, spr0ch.sadr, static_cast<size_t>(partialqwc) * 16);

		// Clear VU mem also!
		TestClearVUs(spr0ch.madr, partialqwc, true);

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

void SPR0interleave()
{
	int qwc = spr0ch.qwc;
	int tqwc = dmacRegs.sqwc.TQWC;
	const int sqwc = static_cast<int>(dmacRegs.sqwc.SQWC);
	tDMA_TAG* pMem;

	if (tqwc == 0)
	{
		tqwc = qwc;
	}
	//Console.WriteLn("dmaSPR0 interleave");
	SPR_LOG("SPR0 interleave size=%d, tqwc=%d, sqwc=%d, addr=%lx sadr=%lx",
		spr0ch.qwc, tqwc, sqwc, spr0ch.madr, spr0ch.sadr);

	CPU_INT(DMAC_FROM_SPR, qwc * BIAS);

	while (qwc > 0)
	{
		spr0ch.qwc = std::min(tqwc, qwc);
		qwc -= spr0ch.qwc;
		pMem = SPRdmaGetAddr(spr0ch.madr, true);

		if (spr0ch.qwc > (0x400u - ((spr0ch.sadr & 0x3fffu) >> 4)))
		{
			DevCon.Warning("Warning! Interleave on SPR0 going outside of SPR memory!");
		}

		switch (dmacRegs.ctrl.MFD)
		{
			case MFD_VIF1:
			case MFD_GIF:
				hwMFIFOWrite(spr0ch.madr, &psSu128(spr0ch.sadr), spr0ch.qwc);
				break;

			case NO_MFD:
			case MFD_RESERVED:
				// Clear VU mem also!
				TestClearVUs(spr0ch.madr, spr0ch.qwc, true);
				memcpy_from_spr((u8*)pMem, spr0ch.sadr, spr0ch.qwc * 16);
				break;
			default:
				break;
		}
		spr0ch.sadr += spr0ch.qwc * 16;
		spr0ch.sadr &= 0x3FFFu; // Limited to 16K
		spr0ch.madr += (sqwc + spr0ch.qwc) * 16;
	}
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
			tDMA_TAG* ptag;
			bool done = false;

			if (spr0ch.qwc > 0)
			{
				SPR0chain();
				return;
			}
			// Destination Chain Mode
			ptag = (tDMA_TAG*)&psSu32(spr0ch.sadr);
			spr0ch.sadr += 16;
			spr0ch.sadr &= 0x3FFFu; // Limited to 16K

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
	if ((spr1ch.madr >= 0x11000000) && (spr1ch.madr < 0x11010000))
	{
		TestClearVUs(spr1ch.madr, spr1ch.qwc, false);
	}

	memcpy_to_spr(spr1ch.sadr, (u8*)data, qwc * 16);
	spr1ch.sadr += qwc * 16;
	spr1ch.sadr &= 0x3FFFu; // Limited to 16K
}



int SPR1chainImpl()
{
	tDMA_TAG* pMem;

	if (spr1ch.qwc == 0)
	{
		return 0;
	}

	pMem = SPRdmaGetAddr(spr1ch.madr, false);
	if (pMem == NULL)
	{
		return -1;
	}
	int partialqwc = 0;
	// Taking an arbitary small value for games which like to check the QWC/MADR instead of STR, so get most of
	// the cycle delay out of the way before the end.
	partialqwc = static_cast<int>(std::min(spr1ch.qwc, 0x400u));

	SPR1transfer(pMem, partialqwc);
	spr1ch.madr += partialqwc * 16;
	spr1ch.qwc -= partialqwc;

	hwDmacSrcTadrInc(spr1ch);

	return (partialqwc);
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
	tDMA_TAG* pMem;

	if (tqwc == 0)
	{
		tqwc = qwc;
	}
	SPR_LOG("SPR1 interleave size=%d, tqwc=%d, sqwc=%d, addr=%lx sadr=%lx",
		spr1ch.qwc, tqwc, sqwc, spr1ch.madr, spr1ch.sadr);
	CPU_INT(DMAC_TO_SPR, qwc * BIAS);
	while (qwc > 0)
	{
		spr1ch.qwc = std::min(tqwc, qwc);
		qwc -= spr1ch.qwc;
		pMem = SPRdmaGetAddr(spr1ch.madr, false);
		memcpy_to_spr(spr1ch.sadr, (u8*)pMem, spr1ch.qwc * 16);
		spr1ch.sadr += spr1ch.qwc * 16;
		spr1ch.sadr &= 0x3FFFu; // Limited to 16K
		spr1ch.madr += (sqwc + spr1ch.qwc) * 16;
	}

	spr1ch.qwc = 0;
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

			ptag = SPRdmaGetAddr(spr1ch.tadr, false); // Set memory pointer to TADR

			if (!spr1ch.transfer("SPR1 Tag", ptag))
			{
				done = true;
				spr1finished = done;
			}

			spr1ch.madr = ptag[1]._u32; // MADR = ADDR field + SPR

			// Transfer dma tag if tte is set
			if (spr1ch.chcr.TTE)
			{
				SPR_LOG("SPR TTE: %x_%x\n", ptag[3]._u32, ptag[2]._u32);
				SPR1transfer(ptag, 1); // Transfer Tag
			}

			SPR_LOG("spr1 dmaChain %8.8x_%8.8x size=%d, id=%d, addr=%lx taddr=%lx saddr=%lx",
				ptag[1]._u32, ptag[0]._u32, spr1ch.qwc, ptag->ID, spr1ch.madr, spr1ch.tadr, spr1ch.sadr);

			done = hwDmacSrcChain(spr1ch, ptag->ID);
			SPR1chain(); // Transfers the data set by the switch

			if (spr1ch.chcr.TIE && ptag->IRQ) // Check TIE bit of CHCR and IRQ bit of tag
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
