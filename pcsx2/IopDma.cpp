// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "R3000A.h"
#include "Common.h" // IWYU pragma: keep
#include "MemoryTypes.h"
#include "SPU2/spu2.h"
#include "IopHw.h"
#include "IopDma.h"
#include "IopMem.h"
#include "SIO/Sio2.h"

#include "Sif.h"
#include "DEV9/DEV9.h"
#include "common/Console.h"

#include <cstddef>
#include <cstring>
#include <limits>
#include <optional>
#include <span>

using namespace R3000A;

// Dma0/1   in Mdec.c
// Dma3     in CdRom.c
// Dma8     in PsxSpd.c
// Dma11/12 in PsxSio2.c

namespace
{
	enum class SpuCore : u8
	{
		First,
		Second,
	};

	struct IopDmaTransfer
	{
		u8* memory;
		size_t bytes;
		u32 words;
	};

	// Preserve the request-size limit that predates compact IOP backing.
	constexpr size_t IOP_DMA_REQUEST_WINDOW = 128u * Size1MiB;
	static_assert(IOP_DMA_REQUEST_WINDOW <= std::numeric_limits<int>::max());

	static_assert(sizeof(u32) == 4 && sizeof(u16) == 2);
	static_assert(sizeof(iopMem->Main) >= sizeof(u32));
	static_assert(sizeof(iopMem->Main) <= static_cast<size_t>(std::numeric_limits<int>::max()));
	static_assert(static_cast<u64>(std::numeric_limits<u16>::max()) * std::numeric_limits<u16>::max() <= std::numeric_limits<u32>::max());
	static_assert(std::numeric_limits<u32>::max() / 4u <= static_cast<u32>(std::numeric_limits<s32>::max()));

	[[nodiscard]] u32 GetDmaWordCount(u32 bcr)
	{
		return (bcr >> 16u) * (bcr & 0xffffu);
	}

	[[nodiscard]] std::optional<std::span<u8>> ResolveIopDmaMemory()
	{
		IopVM_MemoryAllocMess* const mappedMemory = iopMem;
		if (!mappedMemory)
		{
			Console.Error("Cannot start IOP DMA: RAM is unavailable.");
			return std::nullopt;
		}
		const std::span<u8> memory(mappedMemory->Main);
		const u32 exposedBytes = Ps2MemSize::ExposedIopRam;
		if (exposedBytes == 0)
		{
			Console.Error("Cannot start IOP DMA: the exposed RAM size is zero.");
			return std::nullopt;
		}
		if (exposedBytes > Ps2MemSize::TotalIopRam)
		{
			Console.Error("Cannot start IOP DMA: the exposed RAM exceeds the native allocation.");
			return std::nullopt;
		}
		return memory.first(exposedBytes);
	}

	[[nodiscard]] std::optional<IopDmaTransfer> ResolveIopDmaTransfer(const dma_mbc& request)
	{
		const std::optional<std::span<u8>> checked = ResolveIopDmaMemory();
		if (!checked.has_value())
			return std::nullopt;
		const std::span<u8> memory = checked.value();
		const size_t offset = request.madr & (memory.size() - 1u);
		const u32 words = GetDmaWordCount(request.bcr);
		const u64 bytes = static_cast<u64>(words) * sizeof(u32);
		if (bytes > IOP_DMA_REQUEST_WINDOW - offset)
		{
			Console.Error("Cannot start IOP DMA: the transfer exceeds the supported DMA request window.");
			return std::nullopt;
		}
		return IopDmaTransfer{.memory = memory.data() + offset, .bytes = static_cast<size_t>(bytes), .words = words};
	}

#ifndef DISABLE_PSX_GPU_DMAS
	[[nodiscard]] bool WriteIopOtc(const dma_mbc& request)
	{
		const std::optional<std::span<u8>> checked = ResolveIopDmaMemory();
		if (!checked.has_value())
			return false;
		const std::span<u8> memory = checked.value();
		size_t offset = request.madr & (memory.size() - 1u);
		const u64 rewindBytes = (request.bcr == 0) ? 0 : (static_cast<u64>(request.bcr) - 1u) * sizeof(u32);
		if (rewindBytes > offset)
		{
			Console.Error("Cannot start IOP OTC DMA: the descending range crosses the native RAM start.");
			return false;
		}
		const std::span<u8> ram = memory;
		const size_t mask = memory.size() - 1u;
		if (request.bcr == 0)
			offset = (offset + sizeof(u32)) & mask;

		const size_t firstOffset = offset - static_cast<size_t>(rewindBytes);
		const size_t written = static_cast<size_t>(rewindBytes) + sizeof(u32);
		u32 address = request.madr;
		for (u32 remaining = std::max(request.bcr, 1u);; --remaining)
		{
			const u32 link = (remaining == 1) ? 0xffffffu : ((address - 4u) & 0xffffffu);
			const size_t tail = ram.size() - offset;
			if (tail >= sizeof(link))
			{
				std::memcpy(ram.data() + offset, &link, sizeof(link));
			}
			else
			{
				const auto* bytes = reinterpret_cast<const u8*>(&link);
				std::memcpy(ram.data() + offset, bytes, tail);
				std::memcpy(ram.data(), bytes + tail, sizeof(link) - tail);
			}
			if (remaining == 1)
				break;

			offset -= sizeof(u32);
			address -= 4u;
		}

		const size_t first = std::min(written, ram.size() - firstOffset);
		iopInvalidateDmaRange(static_cast<u32>(firstOffset), static_cast<u32>(first));
		if (first < written)
			iopInvalidateDmaRange(0, static_cast<u32>(written - first));
		return true;
	}
#endif
} // namespace

static void psxDmaGeneric(const dma_mbc& request, SpuCore spuCore)
{
	const int dmaNum = (spuCore == SpuCore::Second) ? 7 : 4;

	/*if (chcr & 0x400) DevCon.Status("SPU 2 DMA %c linked list chain mode! chcr = %x madr = %x bcr = %x\n", dmaNum, chcr, madr, bcr);
	if (chcr & 0x40000000) DevCon.Warning("SPU 2 DMA %c Unusual bit set on 'to' direction chcr = %x madr = %x bcr = %x\n", dmaNum, chcr, madr, bcr);
	if ((chcr & 0x1) == 0) DevCon.Status("SPU 2 DMA %c loading from spu2 memory chcr = %x madr = %x bcr = %x\n", dmaNum, chcr, madr, bcr);*/

	switch (request.chcr)
	{
		case 0x01000201: //cpu to spu2 transfer
		{
			const std::optional<IopDmaTransfer> checked = ResolveIopDmaTransfer(request);
			if (!checked.has_value())
				return;
			const IopDmaTransfer& transfer = checked.value();
			PSXDMA_LOG("*** DMA %d - mem2spu *** %x addr = %x size = %x", dmaNum, request.chcr, request.madr, request.bcr);
			if (spuCore == SpuCore::Second)
				SPU2writeDMA7Mem(reinterpret_cast<u16*>(transfer.memory), transfer.words * 2u);
			else
				SPU2writeDMA4Mem(reinterpret_cast<u16*>(transfer.memory), transfer.words * 2u);
			break;
		}

		case 0x01000200: //spu2 to cpu transfer
		{
			const std::optional<IopDmaTransfer> checked = ResolveIopDmaTransfer(request);
			if (!checked.has_value())
				return;
			const IopDmaTransfer& transfer = checked.value();
			PSXDMA_LOG("*** DMA %d - spu2mem *** %x addr = %x size = %x", dmaNum, request.chcr, request.madr, request.bcr);
			if (spuCore == SpuCore::Second)
				SPU2readDMA7Mem(reinterpret_cast<u16*>(transfer.memory), transfer.words * 2u);
			else
				SPU2readDMA4Mem(reinterpret_cast<u16*>(transfer.memory), transfer.words * 2u);
			break;
		}

		default:
			Console.Error("*** DMA %d - SPU unknown *** %x addr = %x size = %x", dmaNum, request.chcr, request.madr, request.bcr);
			break;
	}
}

void iopInvalidateDmaRange(u32 offset, u32 bytes)
{
	const u32 aligned = offset & ~3u;
	psxCpu->Clear(aligned, (offset - aligned + bytes + 3u) / 4u);
}

void psxDma4(u32 madr, u32 bcr, u32 chcr) // SPU2's Core 0
{
	psxDmaGeneric(dma_mbc{.madr = madr, .bcr = bcr, .chcr = chcr}, SpuCore::First);
}

int psxDma4Interrupt()
{
#ifdef SPU2IRQTEST
	Console.Warning("psxDma4Interrupt()");
#endif
	HW_DMA4_CHCR &= ~0x01000000u;
	psxDmaInterrupt(4);
	iopIntcIrq(9);
	return 1;
}

void spu2DMA4Irq()
{
#ifdef SPU2IRQTEST
	Console.Warning("spu2DMA4Irq()");
#endif
	SPU2interruptDMA4();
	if (HW_DMA4_CHCR & 0x01000000u)
	{
		HW_DMA4_CHCR &= ~0x01000000u;
		psxDmaInterrupt(4);
	}
}

void psxDma7(u32 madr, u32 bcr, u32 chcr) // SPU2's Core 1
{
	psxDmaGeneric(dma_mbc{.madr = madr, .bcr = bcr, .chcr = chcr}, SpuCore::Second);
}

int psxDma7Interrupt()
{
#ifdef SPU2IRQTEST
	Console.Warning("psxDma7Interrupt()");
#endif
	HW_DMA7_CHCR &= ~0x01000000u;
	psxDmaInterrupt2(0);
	return 1;
}

void spu2DMA7Irq()
{
#ifdef SPU2IRQTEST
	Console.Warning("spu2DMA7Irq()");
#endif
	SPU2interruptDMA7();
	if (HW_DMA7_CHCR & 0x01000000u)
	{
		HW_DMA7_CHCR &= ~0x01000000u;
		psxDmaInterrupt2(0);
	}
}

#ifndef DISABLE_PSX_GPU_DMAS
void psxDma2(u32, u32, u32) // GPU
{
	//DevCon.Warning("SIF2 IOP CHCR = %x MADR = %x BCR = %x first 16bits %x", chcr, madr, bcr, iopMemRead16(madr));
	sif2.iop.busy = true;
	sif2.iop.end = false;
	//SIF2Dma();
	// todo: psxmode: dmaSIF2 appears to interface with PGPU but everything is already handled without it.
	// it slows down psxmode if it's run.
	//dmaSIF2();
}

void psxDma6(u32 madr, u32 bcr, u32 chcr)
{
	PSXDMA_LOG("*** DMA 6 - OT *** %x addr = %x size = %x", chcr, madr, bcr);

	if (chcr == 0x11000002)
	{
		if (!WriteIopOtc(dma_mbc{.madr = madr, .bcr = bcr, .chcr = chcr}))
			return;
	}
	else
	{
		// Unknown option
		PSXDMA_LOG("*** DMA 6 - OT unknown *** %x addr = %x size = %x", chcr, madr, bcr);
	}
	HW_DMA6_CHCR &= ~0x01000000u;
	psxDmaInterrupt(6);
}
#endif

void psxDma8(u32 madr, u32 bcr, u32 chcr)
{
	const dma_mbc request{.madr = madr, .bcr = bcr, .chcr = chcr};

	switch (chcr & 0x01000201u)
	{
		case 0x01000201: //cpu to dev9 transfer
		{
			const std::optional<IopDmaTransfer> checked = ResolveIopDmaTransfer(request);
			if (!checked.has_value())
			{
				return;
			}
			const IopDmaTransfer& transfer = checked.value();
			PSXDMA_LOG("*** DMA 8 - DEV9 mem2dev9 *** %x addr = %x size = %x", chcr, madr, bcr);
			DEV9writeDMA8Mem({.address = madr, .bytes = static_cast<int>(transfer.bytes)});
			break;
		}

		case 0x01000200: //dev9 to cpu transfer
		{
			const std::optional<IopDmaTransfer> checked = ResolveIopDmaTransfer(request);
			if (!checked.has_value())
			{
				return;
			}
			const IopDmaTransfer& transfer = checked.value();
			PSXDMA_LOG("*** DMA 8 - DEV9 dev9mem *** %x addr = %x size = %x", chcr, madr, bcr);
			DEV9readDMA8Mem({.address = madr, .bytes = static_cast<int>(transfer.bytes)});
			break;
		}

		default:
			PSXDMA_LOG("*** DMA 8 - DEV9 unknown *** %x addr = %x size = %x", chcr, madr, bcr);
			break;
	}
}

void psxDMA8Interrupt()
{
	if (HW_DMA8_CHCR & 0x01000000u)
	{
		HW_DMA8_CHCR &= ~0x01000000u;
		psxDmaInterrupt2(1);
	}
}

void psxDma9(u32 madr, u32 bcr, u32 chcr)
{
	SIF_LOG("IOP: dmaSIF0 chcr = %x, madr = %x, bcr = %x, tadr = %x", chcr, madr, bcr, HW_DMA9_TADR);

	sif0.iop.busy = true;
	sif0.iop.end = false;

	SIF0Dma();
}

void psxDma10(u32 madr, u32 bcr, u32 chcr)
{
	SIF_LOG("IOP: dmaSIF1 chcr = %x, madr = %x, bcr = %x", chcr, madr, bcr);

	sif1.iop.busy = true;
	sif1.iop.end = false;

	SIF1Dma();
}

void psxDma11(u32 madr, u32 bcr, u32 chcr)
{
	if (chcr != 0x01000201)
		return;
	const u32 words = GetDmaWordCount(bcr);
	const u32 blocks = bcr >> 16u;
	const size_t blockBytes = static_cast<size_t>(bcr & 0xffffu) * sizeof(u32);
	PSXDMA_LOG("*** DMA 11 - SIO2 in *** %x addr = %x size = %x", chcr, madr, bcr);
	// Set dmaBlockSize, so SIO2 knows to count based on the DMA block rather than SEND3 length.
	// When SEND3 is written, SIO2 will automatically reset this to zero.
	g_Sio2.dmaBlockSize = blockBytes;

	for (u32 i = 0; i < blocks; i++)
	{
		for (size_t j = 0; j < blockBytes; j++)
		{
			const u8 data = iopMemRead8(madr);
			g_Sio2.Write(data);
			madr++;
		}
	}

	HW_DMA11_MADR = madr;
	PSX_INT(IopEvt_Dma11, static_cast<s32>(words / 4u));
}

void psxDMA11Interrupt()
{
	if (HW_DMA11_CHCR & 0x01000000u)
	{
		HW_DMA11_CHCR &= ~0x01000000u;
		psxDmaInterrupt2(4);
	}
}

void psxDma12(u32 madr, u32 bcr, u32 chcr)
{
	const dma_mbc request{.madr = madr, .bcr = bcr, .chcr = chcr};
	if (request.chcr != 0x41000200)
		return;
	const u32 words = GetDmaWordCount(request.bcr);
	if (words > static_cast<u32>(std::numeric_limits<s32>::max()))
	{
		Console.Error("Cannot start SIO2 output DMA: the event delay exceeds its signed range.");
		return;
	}
	const u64 bytes = static_cast<u64>(words) * sizeof(u32);
	PSXDMA_LOG("*** DMA 12 - SIO2 out *** %x addr = %x size = %llx", request.chcr, request.madr, static_cast<unsigned long long>(bytes));

	for (u64 remaining = bytes; remaining > 0; remaining--)
	{
		const u8 data = g_Sio2.Read();
		iopMemWrite8(madr, data);
		madr++;
	}

	HW_DMA12_MADR = madr;
	PSX_INT(IopEvt_Dma12, static_cast<s32>(words));
}

void psxDMA12Interrupt()
{
	if (HW_DMA12_CHCR & 0x01000000u)
	{
		HW_DMA12_CHCR &= ~0x01000000u;
		psxDmaInterrupt2(5);
	}
}
