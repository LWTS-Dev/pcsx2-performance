// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "Common.h"
#include "IPU/IPU.h"
#include "IPU/IPUdma.h"
#include "IPU/IPU_MultiISA.h"

#include <type_traits>

alignas(16) IPU_Fifo ipu_fifo;

void IPU_Fifo::init()
{
	out.readpos = 0;
	out.writepos = 0;
	in.readpos = 0;
	in.writepos = 0;
	std::memset(in.data, 0, sizeof(in.data));
	std::memset(out.data, 0, sizeof(out.data));
}

void IPU_Fifo_Input::clear()
{
	std::memset(data, 0, sizeof(data));
	g_BP.IFC = 0;
	ipuRegs.ctrl.IFC = 0;
	readpos = 0;
	writepos = 0;

	// Because the FIFO is drained it will request more data immediately
	IPUCoreStatus.DataRequested = true;

	if (ipu1ch.chcr.STR && cpuRegs.eCycle[4] == 0x9999)
	{
		CPU_INT(DMAC_TO_IPU, 4);
	}
}

void IPU_Fifo_Output::clear()
{
	std::memset(data, 0, sizeof(data));
	ipuRegs.ctrl.OFC = 0;
	readpos = 0;
	writepos = 0;
}

void IPU_Fifo::clear()
{
	in.clear();
	out.clear();
}

std::string IPU_Fifo_Input::desc() const
{
	return StringUtil::StdStringFromFormat("IPU Fifo Input: readpos = 0x%x, writepos = 0x%x, data = %p", readpos, writepos, data);
}

std::string IPU_Fifo_Output::desc() const
{
	return StringUtil::StdStringFromFormat("IPU Fifo Output: readpos = 0x%x, writepos = 0x%x, data = %p", readpos, writepos, data);
}

template <bool Write>
static inline void CopyFifoSpan(u32* ring, std::conditional_t<Write, const void*, void*> memory, u32 offset, u32 bytes)
{
	if constexpr (Write)
	{
		std::memcpy(ring, static_cast<const u8*>(memory) + offset, bytes);
	}
	else
	{
		std::memcpy(static_cast<u8*>(memory) + offset, ring, bytes);
	}
}

// One QWC for EE accesses, usually a full FIFO for macroblock DMA.
// Keep both sizes constant for the compiler and split only wrapped transfers.
template <bool Write>
static inline void TransferQwords(u32 (&ring)[32], int& pos, std::conditional_t<Write, const void*, void*> memory, u32 qwc)
{
	const u32 start = static_cast<u32>(pos) & 31u;
	const u32 words = qwc * 4u;
	if (qwc == 1 && start <= 28u)
	{
		CopyFifoSpan<Write>(&ring[start], memory, 0, 16);
	}
	else if (qwc == 8 && start == 0)
	{
		CopyFifoSpan<Write>(ring, memory, 0, 128);
	}
	else
	{
		const u32 first = std::min(32u - start, words);
		CopyFifoSpan<Write>(&ring[start], memory, 0, first * 4u);
		if (words > first)
		{
			CopyFifoSpan<Write>(ring, memory, first * 4u, (words - first) * 4u);
		}
	}
	pos = static_cast<int>((start + words) & 31u);
}

int IPU_Fifo_Input::write(const u32* pMem, int size)
{
	if (size <= 0)
	{
		return 0;
	}
	if (g_BP.IFC >= 8)
	{
		return 0;
	}
	const int transfer_size = std::min(size, 8 - static_cast<int>(g_BP.IFC));
	TransferQwords<true>(data, writepos, pMem, static_cast<u32>(transfer_size));

	g_BP.IFC += transfer_size;

	if (g_BP.IFC == 8)
	{
		IPUCoreStatus.DataRequested = false;
	}

	return transfer_size;
}

int IPU_Fifo_Input::read(void* value)
{
	// wait until enough data to ensure proper streaming.
	if (g_BP.IFC <= 1)
	{
		// IPU FIFO is empty and DMA is waiting so lets tell the DMA we are ready to put data in the FIFO
		IPUCoreStatus.DataRequested = true;

		if (ipu1ch.chcr.STR && cpuRegs.eCycle[4] == 0x9999)
		{
			CPU_INT(DMAC_TO_IPU, std::min(8U, ipu1ch.qwc));
		}

		if (g_BP.IFC == 0)
		{
			return 0;
		}
		pxAssert(g_BP.IFC > 0);
	}

	CopyQWC(value, &data[readpos]);

	readpos = (readpos + 4) & 31;
	g_BP.IFC--;
	return 1;
}

int IPU_Fifo_Output::write(const u32* value, uint size)
{
	pxAssertMsg(size > 0, "Invalid size==0 when calling IPU_Fifo_Output::write");

	if (!size)
	{
		return 0;
	}
	if (ipuRegs.ctrl.OFC >= 8)
	{
		return 0;
	}
	const u32 transfer_size = std::min(size, 8u - static_cast<u32>(ipuRegs.ctrl.OFC));
	TransferQwords<true>(data, writepos, value, transfer_size);

	ipuRegs.ctrl.OFC += transfer_size;

	if (ipu0ch.chcr.STR)
	{
		IPU_INT_FROM(1);
	}

	return static_cast<int>(transfer_size);
}

void IPU_Fifo_Output::read(void* value, uint size)
{
	pxAssert(ipuRegs.ctrl.OFC >= size);
	if (size == 0)
	{
		return;
	}
	if (size > std::min(8u, static_cast<u32>(ipuRegs.ctrl.OFC)))
	{
		return;
	}
	ipuRegs.ctrl.OFC -= size;
	TransferQwords<false>(data, readpos, value, size);
}

void ReadFIFO_IPUout(mem128_t* out)
{
	pxAssertMsg(ipuRegs.ctrl.OFC > 0, "Attempted read from IPUout's FIFO, but the FIFO is empty!");
	if (ipuRegs.ctrl.OFC == 0) [[unlikely]]
	{
		return;
	}
	ipu_fifo.out.read(out, 1);

	// Games should always check the fifo before reading from it -- so if the FIFO has no data
	// its either some glitchy game or a bug in pcsx2.
}

void WriteFIFO_IPUin(const mem128_t* value)
{
	IPU_LOG( "WriteFIFO/IPUin <- 0x%08X.%08X.%08X.%08X", value->_u32[0], value->_u32[1], value->_u32[2], value->_u32[3]);

	//committing every 16 bytes
	if( ipu_fifo.in.write(value->_u32, 1) > 0 )
	{
		if (ipuRegs.ctrl.BUSY /*&& IPUCoreStatus.WaitingOnIPUTo*/)
		{
			IPUCoreStatus.WaitingOnIPUFrom = false;
			IPUCoreStatus.WaitingOnIPUTo = false;
			IPU_INT_PROCESS(2 * BIAS);
		}
	}
}
