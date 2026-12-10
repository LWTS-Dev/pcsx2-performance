// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "SPU2/defs.h"
#include "SPU2/Debug.h"
#include "SPU2/Dma.h"
#include "SPU2/spu2.h"
#include "R3000A.h"
#include "IopHw.h"
#include "IopMem.h"
#include "IopDma.h"
#ifdef PCSX2_DEVBUILD
#include "Config.h"
#endif
#include "common/Console.h"

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <limits>
#include <span>

static constexpr int CYCLES_PER_WORD = 24;
static constexpr u32 SPU2_DMA_RAM_WORDS = 0x100000u;
static constexpr u32 DMA_COUNTER_MAX_WORDS = static_cast<u32>(std::numeric_limits<s32>::max() / CYCLES_PER_WORD);
static_assert(std::size(_spu2mem) == SPU2_DMA_RAM_WORDS);
static_assert(std::size(pcm_cache_data) * pcm_WordsPerBlock == SPU2_DMA_RAM_WORDS);
static_assert(SPU2_DMA_RAM_WORDS * 2u <= DMA_COUNTER_MAX_WORDS);

// A sample RAM segment fits in the smallest IOP window. Both sides can wrap independently.
static_assert(sizeof(_spu2mem) <= Ps2MemSize::IopRam);
static std::span<u8> IopDmaTail(const u16* cursor, uptr extra_words = 0)
{
	const uptr base = reinterpret_cast<uptr>(iopMem->Main);
	const uptr byte_offset = reinterpret_cast<uptr>(cursor) - base + extra_words * sizeof(u16);
	return std::span<u8>(iopMem->Main, Ps2MemSize::ExposedIopRam).subspan(byte_offset & (Ps2MemSize::ExposedIopRam - 1u));
}

static void ReadIopSamples(u32 spu_address, std::span<const u8> tail, size_t bytes)
{
	u8* const dest = reinterpret_cast<u8*>(GetMemPtr(spu_address));
	const size_t first = std::min(bytes, tail.size());
	std::memcpy(dest, tail.data(), first);
	if (first < bytes)
	{
		std::memcpy(dest + first, iopMem->Main, bytes - first);
	}
}

static void WriteIopSamples(std::span<u8> tail, std::span<const s16> samples)
{
	if (samples.empty())
	{
		return;
	}
	const u8* const source = reinterpret_cast<const u8*>(samples.data());
	const u32 bytes = static_cast<u32>(samples.size_bytes());
	const u32 first = std::min(bytes, static_cast<u32>(tail.size()));
	std::memcpy(tail.data(), source, first);
	iopInvalidateDmaRange(static_cast<u32>(tail.data() - iopMem->Main), first);
	if (first < bytes)
	{
		std::memcpy(iopMem->Main, source + first, bytes - first);
		iopInvalidateDmaRange(0, bytes - first);
	}
}

static void LogIopSamples(FILE* file, std::span<const u8> tail, size_t bytes)
{
	while (bytes > tail.size())
	{
		std::fwrite(tail.data(), 1, tail.size(), file);
		bytes -= tail.size();
		tail = {iopMem->Main, Ps2MemSize::ExposedIopRam};
	}
	std::fwrite(tail.data(), 1, bytes, file);
}

#ifdef PCSX2_DEVBUILD

#define safe_fclose(ptr) \
	((void)((((ptr) != nullptr) && (std::fclose(ptr), !!0)), (ptr) = nullptr))

static FILE* DMA4LogFile = nullptr;
static FILE* DMA7LogFile = nullptr;
static FILE* ADMA4LogFile = nullptr;
static FILE* ADMA7LogFile = nullptr;
static FILE* ADMAOutLogFile = nullptr;

static FILE* REGWRTLogFile[2] = {0, 0};

void DMALogOpen()
{
	if (!SPU2::DMALog())
		return;
	DMA4LogFile = EmuFolders::OpenLogFile("SPU2dma4.dat", "wb");
	DMA7LogFile = EmuFolders::OpenLogFile("SPU2dma7.dat", "wb");
	ADMA4LogFile = EmuFolders::OpenLogFile("adma4.raw", "wb");
	ADMA7LogFile = EmuFolders::OpenLogFile("adma7.raw", "wb");
	ADMAOutLogFile = EmuFolders::OpenLogFile("admaOut.raw", "wb");
}

void DMA4LogWrite(void* lpData, u32 ulSize)
{
	if (!SPU2::DMALog())
		return;
	if (!DMA4LogFile)
		return;
	LogIopSamples(DMA4LogFile, IopDmaTail(static_cast<const u16*>(lpData)), ulSize);
}

void DMA7LogWrite(void* lpData, u32 ulSize)
{
	if (!SPU2::DMALog())
		return;
	if (!DMA7LogFile)
		return;
	LogIopSamples(DMA7LogFile, IopDmaTail(static_cast<const u16*>(lpData)), ulSize);
}

void ADMAOutLogWrite(void* lpData, u32 ulSize)
{
	if (!SPU2::DMALog())
		return;
	if (!ADMAOutLogFile)
		return;
	fwrite(lpData, ulSize, 1, ADMAOutLogFile);
}

void RegWriteLog(u32 core, u16 value)
{
	if (!SPU2::DMALog())
		return;
	if (!REGWRTLogFile[core])
		return;
	fwrite(&value, 2, 1, REGWRTLogFile[core]);
}

void DMALogClose()
{
	safe_fclose(DMA4LogFile);
	safe_fclose(DMA7LogFile);
	safe_fclose(REGWRTLogFile[0]);
	safe_fclose(REGWRTLogFile[1]);
	safe_fclose(ADMA4LogFile);
	safe_fclose(ADMA7LogFile);
	safe_fclose(ADMAOutLogFile);
}

#endif

void V_Core::LogAutoDMA(FILE* fp)
{
	if (!SPU2::DMALog() || !fp || !DMAPtr)
		return;
	LogIopSamples(fp, IopDmaTail(DMAPtr, InputDataProgress), std::min(InputDataLeft, 0x200u) * sizeof(u16));
}

void V_Core::AutoDMAReadBuffer(int mode) //mode: 0= split stereo; 1 = do not split stereo
{
	u32 spos = InputPosWrite & 0x100u; // Starting position passed by TSA
	bool leftbuffer = !(InputPosWrite & 0x80u);

	if (InputPosWrite == 0xFFFF) // Data request not made yet
		return;

	AutoDMACtrl &= 0x3u;

	u32 size = std::min(InputDataLeft, 0x200u);
	if (!mode)
		size -= size % 0x100u;
	if (!leftbuffer)
		size = std::min(size, 0x100u);
#ifdef PCSX2_DEVBUILD
	LogAutoDMA(Index ? ADMA7LogFile : ADMA4LogFile);
#endif
	//ConLog("Refilling ADMA buffer at %x OutPos %x with %x\n", spos, OutPos, size);
	// A state may have no latched source. Resume from the current DMA address in that case.
	if (DMAPtr == nullptr)
	{
		DMAPtr = reinterpret_cast<u16*>(iopPhysMem(MADR));
		InputDataProgress = 0;
	}

	if (mode)
	{
		const u32 address = 0x2000u + (Index << 10u) + spos;
		ReadIopSamples(address, IopDmaTail(DMAPtr, InputDataProgress), size);
		MADR += size;
		const u32 consumed = std::min(InputDataLeft, 0x200u);
		InputDataLeft -= consumed;
		InputDataProgress += consumed;
	}
	else
	{
		while (size)
		{
			if (!leftbuffer)
				spos |= 0x200u;
			else
				spos &= ~0x200u;

			const u32 address = 0x2000u + (Index << 10u) + spos;
			ReadIopSamples(address, IopDmaTail(DMAPtr, InputDataProgress), 0x200u);
			InputDataTransferred += 0x200;
			InputDataLeft -= 0x100;
			InputDataProgress += 0x100;
			leftbuffer = !leftbuffer;
			size -= 0x100;
			InputPosWrite += 0x80;
		}
	}
	if (!(InputPosWrite & 0x80u))
		InputPosWrite = 0xFFFF;
}

void V_Core::StartADMAWrite(u16* pMem, u32 sz)
{
	if (sz > DMA_COUNTER_MAX_WORDS)
	{
		Console.Error("Cannot start SPU2 AutoDMA: transfer exceeds the counter range.");
		return;
	}
	const u32 size = sz;

	TimeUpdate(psxRegs.cycle);

	if (SPU2::MsgAutoDMA())
	{
		SPU2::ConLog("* SPU2: DMA%c AutoDMA Transfer of %u bytes to %x (%02x %x %04x).OutPos %x\n",
			GetDmaIndexChar(), size << 1u, ActiveTSA, DMABits, AutoDMACtrl, (~static_cast<u32>(Regs.ATTR)) & 0xffffu, OutPos);
	}

	InputDataProgress = 0;
	TADR = MADR + (size << 1u);
	if ((AutoDMACtrl & (Index + 1)) == 0)
	{
		ActiveTSA = 0x2000u + (Index << 10u);
		DMAICounter = static_cast<s32>(size * static_cast<u32>(CYCLES_PER_WORD));
		LastClock = psxRegs.cycle;
	}
	else if (size >= 256)
	{
		InputDataLeft = size;
		if (InputPosWrite != 0xFFFF)
		{
#ifdef PCM24_S1_INTERLEAVE
			if ((Index == 1) && ((PlayMode & 8) == 8))
			{
				AutoDMAReadBuffer(1);
			}
			else
			{
				AutoDMAReadBuffer(0);
			}
#else
			AutoDMAReadBuffer(0);
#endif
		}
		AdmaInProgress = 1;
	}
	else
	{
		if (SPU2::MsgToConsole())
			SPU2::ConLog("ADMA%c Error Size of %x too small\n", GetDmaIndexChar(), size);
		InputDataLeft = 0;
		DMAICounter = static_cast<s32>(size * static_cast<u32>(CYCLES_PER_WORD));
		LastClock = psxRegs.cycle;
	}
}

void V_Core::PlainDMAWrite(u16* pMem, u32 size)
{
	if (SPU2::MsgToConsole())
	{
		// Don't need this anymore. Target may still be good to know though.
		/*if((uptr)pMem & 15)
		{
			ConLog("* SPU2 DMA Write > Misaligned source. Core: %d  IOP: %p  TSA: 0x%x  Size: 0x%x\n", Index, (void*)pMem, TSA, size);
		}*/

		if (ActiveTSA & 7u)
		{
			SPU2::ConLog("* SPU2 DMA Write > Misaligned target. Core: %d  IOP: %p  TSA: 0x%x  Size: 0x%x\n", Index, static_cast<void*>(DMAPtr), ActiveTSA, ReadSize);
		}
	}

	TimeUpdate(psxRegs.cycle);

	ReadSize = size;
	IsDMARead = false;
	DMAICounter = 0;
	LastClock = psxRegs.cycle;
	Regs.STATX &= ~0x80u;
	Regs.STATX |= 0x400u;
	TADR = MADR + (size << 1u);

	if (SPU2::MsgDMA())
	{
		SPU2::ConLog("* SPU2: DMA%c Write Transfer of %u bytes to %x (%02x %x %04x). IRQE = %d IRQA = %x \n",
			GetDmaIndexChar(), size << 1u, ActiveTSA, DMABits, AutoDMACtrl, Regs.ATTR & 0xffffu,
			Cores[Index].IRQEnable, Cores[Index].IRQA);
	}

	FinishDMAwrite();
}

void V_Core::FinishDMAwrite()
{
	if (ReadSize == 0)
		return;
	if (ActiveTSA >= SPU2_DMA_RAM_WORDS)
	{
		Console.Error("Cannot finish SPU2 DMA write: the sample address is out of range.");
		return;
	}
	if (ReadSize > static_cast<u32>(std::numeric_limits<s32>::max()))
	{
		Console.Error("Cannot finish SPU2 DMA write: the transfer exceeds the counter range.");
		return;
	}
	u32 buff1end = ActiveTSA + std::min(ReadSize, 0x100u + ReadSize / static_cast<u32>(CYCLES_PER_WORD));
	u32 buff2end = 0;
	if (buff1end > SPU2_DMA_RAM_WORDS)
	{
		buff2end = buff1end - SPU2_DMA_RAM_WORDS;
		buff1end = SPU2_DMA_RAM_WORDS;
	}
	if (buff2end > SPU2_DMA_RAM_WORDS)
	{
		Console.Error("Cannot finish SPU2 DMA write: the wrapped sample range is too large.");
		return;
	}
	if (DMAPtr == nullptr)
		DMAPtr = reinterpret_cast<u16*>(iopPhysMem(MADR));
	DMAICounter = static_cast<s32>(ReadSize);

#ifdef PCSX2_DEVBUILD
	if (Index == 0)
		DMA4LogWrite(DMAPtr, ReadSize << 1u);
	else
		DMA7LogWrite(DMAPtr, ReadSize << 1u);
#endif

	const size_t cacheIdxStart = ActiveTSA / static_cast<u32>(pcm_WordsPerBlock);
	const size_t cacheIdxEnd = (static_cast<size_t>(buff1end) + pcm_WordsPerBlock - 1u) / pcm_WordsPerBlock;
	for (size_t cacheIdx = cacheIdxStart; cacheIdx < cacheIdxEnd; cacheIdx++)
		pcm_cache_data[cacheIdx].Validated = false;
	const size_t cacheIdxWrapEnd = (static_cast<size_t>(buff2end) + pcm_WordsPerBlock - 1u) / pcm_WordsPerBlock;
	for (size_t cacheIdx = 0; cacheIdx < cacheIdxWrapEnd; cacheIdx++)
		pcm_cache_data[cacheIdx].Validated = false;

	//ConLog( "* SPU2: Cache Clear Range!  TSA=0x%x, TDA=0x%x (low8=0x%x, high8=0x%x, len=0x%x)\n",
	//	ActiveTSA, buff1end, flagTSA, flagTDA, clearLen );


	// First Branch needs cleared:
	// It starts at TSA and goes to buff1end.

	const u32 buff1size = (buff1end - ActiveTSA);
	ReadIopSamples(ActiveTSA, IopDmaTail(DMAPtr), static_cast<size_t>(buff1size) * sizeof(u16));

	u32 TDA;

	if (buff2end > 0)
	{
		// second branch needs copied:
		// It starts at the beginning of memory and moves forward to buff2end

		const u32 start = ActiveTSA;
		TDA = buff1end;

		DMAPtr = reinterpret_cast<u16*>(IopDmaTail(DMAPtr, TDA - ActiveTSA).data());
		ReadSize -= TDA - ActiveTSA;
		ActiveTSA = 0;
		// Emulation Grayarea: Should addresses wrap around to zero, or wrap around to
		// 0x2800?  Hard to know for sure (almost no games depend on this)
		ReadIopSamples(0, IopDmaTail(DMAPtr), static_cast<size_t>(buff2end) * sizeof(u16));
		TDA = buff2end & 0xfffffu;

		// Flag interrupt?  If IRQA occurs between start and dest, flag it.
		// Important: Test both core IRQ settings for either DMA!
		// Note: Because this buffer wraps, we use || instead of &&

		for (int i = 0; i < 2; i++)
		{
			// Start is exclusive and end is inclusive... maybe? The end is documented to be inclusive,
			// which suggests that memory access doesn't trigger interrupts, incrementing registers does
			// (which would mean that if TSA=IRQA an interrupt doesn't fire... I guess?)
			// Chaos Legion uses interrupt addresses set to the beginning of the two buffers in a double
			// buffer scheme and sets LSA of one of the voices to the start of the opposite buffer.
			// However it transfers to the same address right after setting IRQA, which by our previous
			// understanding would trigger the interrupt early causing it to switch buffers again immediately
			// and an interrupt never fires again, leaving the voices looping the same samples forever.

			if (Cores[i].IRQEnable && (Cores[i].IRQA > start || Cores[i].IRQA < TDA))
			{
				//ConLog("DMAwrite Core %d: IRQ Called (IRQ passed). IRQA = %x Cycles = %d\n", i, Cores[i].IRQA, Cycles );
				SetIrqCallDMA(i);
			}
		}
	}
	else
	{
		// Buffer doesn't wrap/overflow!
		// Just set the TDA and check for an IRQ...

		TDA = buff1end;

		// Flag interrupt?  If IRQA occurs between start and dest, flag it.
		// Important: Test both core IRQ settings for either DMA!
		for (int i = 0; i < 2; i++)
		{
			if (Cores[i].IRQEnable && (Cores[i].IRQA > ActiveTSA && Cores[i].IRQA < TDA))
			{
				//ConLog("DMAwrite Core %d: IRQ Called (IRQ passed). IRQA = %x Cycles = %d\n", i, Cores[i].IRQA, Cycles );
				SetIrqCallDMA(i);
			}
		}
	}

	const u32 remainingChunkWords = (buff2end > 0) ? buff2end : buff1size;
	DMAPtr = reinterpret_cast<u16*>(IopDmaTail(DMAPtr, remainingChunkWords).data());
	ReadSize -= remainingChunkWords;

	const u32 transferredWords = buff1size + buff2end;
	DMAICounter = static_cast<s32>(transferredWords * static_cast<u32>(CYCLES_PER_WORD));

	CounterUpdate(DMAICounter);

	ActiveTSA = TDA;
	ActiveTSA &= 0xfffffu;
	TSA = ActiveTSA;
}

void V_Core::FinishDMAread()
{
	if (ActiveTSA >= SPU2_DMA_RAM_WORDS)
	{
		Console.Error("Cannot finish SPU2 DMA read: the sample address is out of range.");
		return;
	}
	const u32 delayedWords = static_cast<u32>(std::abs(DMAICounter / CYCLES_PER_WORD));
	u32 buff1end = ActiveTSA + std::min(ReadSize, 0x100u + delayedWords);
	u32 buff2end = 0;

	if (buff1end > SPU2_DMA_RAM_WORDS)
	{
		buff2end = buff1end - SPU2_DMA_RAM_WORDS;
		buff1end = SPU2_DMA_RAM_WORDS;
	}
	if (buff2end > SPU2_DMA_RAM_WORDS)
	{
		Console.Error("Cannot finish SPU2 DMA read: the wrapped sample range is too large.");
		return;
	}

	if (DMARPtr == nullptr)
	{
		DMARPtr = reinterpret_cast<u16*>(iopPhysMem(MADR));
	}

	const u32 buff1size = (buff1end - ActiveTSA);
	WriteIopSamples(IopDmaTail(DMARPtr), {GetMemPtr(ActiveTSA), buff1size});
	// Note on TSA's position after our copy finishes:
	// IRQA should be measured by the end of the writepos+0x20.  But the TDA
	// should be written back at the precise endpoint of the xfer.
	u32 TDA;

	if (buff2end > 0)
	{
		const u32 start = ActiveTSA;
		TDA = buff1end;

		DMARPtr = reinterpret_cast<u16*>(IopDmaTail(DMARPtr, TDA - ActiveTSA).data());
		ReadSize -= TDA - ActiveTSA;
		ActiveTSA = 0;

		// second branch needs cleared:
		// It starts at the beginning of memory and moves forward to buff2end
		WriteIopSamples(IopDmaTail(DMARPtr), {GetMemPtr(0), buff2end});

		TDA = buff2end & 0xfffffu;

		// Flag interrupt?  If IRQA occurs between start and dest, flag it.
		// Important: Test both core IRQ settings for either DMA!
		// Note: Because this buffer wraps, we use || instead of &&

		for (int i = 0; i < 2; i++)
		{
			if (Cores[i].IRQEnable && (Cores[i].IRQA > start || Cores[i].IRQA < TDA))
			{
				SetIrqCallDMA(i);
			}
		}
	}
	else
	{
		// Buffer doesn't wrap/overflow!
		// Just set the TDA and check for an IRQ...

		TDA = buff1end;

		// Flag interrupt?  If IRQA occurs between start and dest, flag it.
		// Important: Test both core IRQ settings for either DMA!

		for (int i = 0; i < 2; i++)
		{
			if (Cores[i].IRQEnable && (Cores[i].IRQA > ActiveTSA && Cores[i].IRQA < TDA))
			{
				SetIrqCallDMA(i);
			}
		}
	}

	const u32 remainingChunkWords = (buff2end > 0) ? buff2end : buff1size;
	DMARPtr = reinterpret_cast<u16*>(IopDmaTail(DMARPtr, remainingChunkWords).data());
	ReadSize -= remainingChunkWords;

	// DMA Reads are done AFTER the delay, so to get the timing right we need to scheule one last DMA to catch IRQ's
	if (ReadSize)
		DMAICounter = static_cast<s32>(std::min(ReadSize, 0x100u) * static_cast<u32>(CYCLES_PER_WORD));
	else
		DMAICounter = CYCLES_PER_WORD;

	CounterUpdate(DMAICounter);

	ActiveTSA = TDA;
	ActiveTSA &= 0xfffffu;
	TSA = ActiveTSA;
}

void V_Core::DoDMAread(u16* pMem, u32 size)
{
	TimeUpdate(psxRegs.cycle);

	DMARPtr = pMem;
	ActiveTSA = TSA & 0xfffffu;
	ReadSize = size;
	IsDMARead = true;
	LastClock = psxRegs.cycle;
	DMAICounter = static_cast<s32>(std::min(ReadSize, 0x100u) * static_cast<u32>(CYCLES_PER_WORD));
	Regs.STATX &= ~0x80u;
	Regs.STATX |= 0x400u;
	//Regs.ATTR |= 0x30;
	TADR = MADR + (size << 1u);

	CounterUpdate(DMAICounter);

	if (SPU2::MsgDMA())
	{
		SPU2::ConLog("* SPU2: DMA%c Read Transfer of %u bytes from %x (%02x %x %04x). IRQE = %d IRQA = %x \n",
			GetDmaIndexChar(), size << 1u, ActiveTSA, DMABits, AutoDMACtrl, Regs.ATTR & 0xffffu,
			Cores[Index].IRQEnable, Cores[Index].IRQA);
	}
}

void V_Core::DoDMAwrite(u16* pMem, u32 size)
{
	DMAPtr = pMem;

	if (size < 2)
	{
		Regs.STATX &= ~0x80u;
		//Regs.ATTR |= 0x30;
		DMAICounter = 1 * CYCLES_PER_WORD;
		LastClock = psxRegs.cycle;
		return;
	}

	if (IsDevBuild)
	{
		DebugCores[Index].lastsize = size;
		DebugCores[Index].dmaFlag = 2;
	}

	if (SPU2::MsgToConsole())
	{
		if (TSA > 0xfffff)
		{
			SPU2::ConLog("* SPU2: Transfer Start Address out of bounds. TSA is %x\n", TSA);
		}
	}

	ActiveTSA = TSA & 0xfffffu;

	const bool adma_enable = ((AutoDMACtrl & (Index + 1)) == (Index + 1));

	if (adma_enable)
	{
		StartADMAWrite(pMem, size);
	}
	else
	{
		PlainDMAWrite(pMem, size);
		Regs.STATX &= ~0x80u;
		Regs.STATX |= 0x400u;
	}
}
