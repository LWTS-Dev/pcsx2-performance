// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#define MIPS_PC // disables MIPS opcode macros.

#include "R3000A.h"
#include "Common.h"
#include "Sif.h"
#include "IopDma.h"
#include "IopMem.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <span>
#include <type_traits>

namespace
{
	std::span<u8> GetSifIopRam()
	{
		return {iopMem->Main, Ps2MemSize::ExposedIopRam};
	}

	// Either ring can wrap first, including in the middle of an unaligned IOP word.
	void CopySifBytes(std::span<u8> dest, size_t destOffset, std::span<const u8> src, size_t srcOffset, size_t bytes)
	{
		for (;;)
		{
			const size_t chunk = std::min(dest.size() - destOffset, src.size() - srcOffset);
			if (bytes <= chunk)
			{
				std::memcpy(dest.data() + destOffset, src.data() + srcOffset, bytes);
				return;
			}
			std::memcpy(dest.data() + destOffset, src.data() + srcOffset, chunk);
			bytes -= chunk;
			destOffset += chunk;
			srcOffset += chunk;
			if (destOffset == dest.size())
			{
				destOffset = 0;
			}
			if (srcOffset == src.size())
			{
				srcOffset = 0;
			}
		}
	}

} // namespace

void sifFifo::writeFromIop(u32& address, int words)
{
	if (words <= 0)
	{
		return;
	}
	if (sif_free() < words)
	{
		DevCon.Warning("Not enough space in SIF FIFO!");
	}
	const std::span<const u8> ram = GetSifIopRam();
	const u32 start = static_cast<u32>(writePos);
	const u32 count = static_cast<u32>(words);
	CopySifBytes({reinterpret_cast<u8*>(data), sizeof(data)}, start * sizeof(u32), ram,
		address & (ram.size() - 1u), count * sizeof(u32));
	writePos = static_cast<s32>((start + count) & (FIFO_SIF_W - 1));
	size += words;
	address += count * 4u;
	SIF_LOG("  SIF + %d = %d (pos=%d)", words, size, writePos);
}

void sifFifo::readToIop(u32& address, int words)
{
	if (words <= 0)
	{
		return;
	}
	const std::span<u8> ram = GetSifIopRam();
	const u32 ramSize = static_cast<u32>(ram.size());
	const u32 offset = address & (ramSize - 1u);
	const u32 start = static_cast<u32>(readPos);
	const u32 count = static_cast<u32>(words);
	const u32 bytes = count * 4u;
	CopySifBytes(ram, offset, {reinterpret_cast<const u8*>(data), sizeof(data)}, start * sizeof(u32), bytes);
	readPos = static_cast<s32>((start + count) & (FIFO_SIF_W - 1));
	size -= words;
	SIF_LOG("  SIF - %d = %d (pos=%d)", words, size, readPos);

	// One FIFO burst fits in IOP RAM. Invalidate every touched instruction on each side of a mirror.
	static_assert(sizeof(data) <= Ps2MemSize::IopRam);
	const u32 first = std::min(bytes, ramSize - offset);
	iopInvalidateDmaRange(offset, first);
	if (first < bytes)
	{
		iopInvalidateDmaRange(0, bytes - first);
	}
	address += bytes;
}

void sifFifo::queueIopTag(u32 address, sifData& tag)
{
	// The EE receives the high half of this tag and the low half of the following tag.
	static_assert(std::is_trivially_copyable_v<sifData> && sizeof(sifData) == 4 * sizeof(u32));
	static_assert(offsetof(sifData, tag_lo) == 2 * sizeof(u32));
	const std::span<const u8> ram = GetSifIopRam();
	const size_t offset = address & (ram.size() - 1u);
	constexpr size_t packet_bytes = 6 * sizeof(u32);
	if (offset <= ram.size() - packet_bytes) [[likely]]
	{
		// Tags can be unaligned. Read the two overlapping quadwords
		// directly, without staging the six words on the stack.
		const u8* const source = ram.data() + offset;
		std::memcpy(&tag, source, sizeof(tag));
		write(source + offsetof(sifData, tag_lo), 4);
		return;
	}

	std::array<u32, 6> packet;
	CopySifBytes({reinterpret_cast<u8*>(packet.data()), sizeof(packet)}, 0, ram, offset, sizeof(packet));
	std::memcpy(&tag, packet.data(), sizeof(tag));
	write(packet.data() + 2, 4);
}

void sifReset()
{
	std::memset(&sif0, 0, sizeof(sif0));
	std::memset(&sif1, 0, sizeof(sif1));
	std::memset(&sif2, 0, sizeof(sif2));
}

static bool ValidSifFifo(const sifFifo& fifo)
{
	return static_cast<u32>(fifo.readPos) < FIFO_SIF_W &&
	       static_cast<u32>(fifo.writePos) < FIFO_SIF_W &&
	       static_cast<u32>(fifo.size) <= FIFO_SIF_W &&
	       ((fifo.readPos + fifo.size) & (FIFO_SIF_W - 1)) == fifo.writePos;
}

bool SaveStateBase::sifFreeze()
{
	if (!FreezeTag("SIFdma"))
	{
		return false;
	}

	Freeze(sif0);
	Freeze(sif1);
	if (m_version & STATE_HAS_SIF2)
	{
		Freeze(sif2);
	}
	if (!(m_version & STATE_HAS_SIF2) && !IsSaving())
	{
		// Legacy and idle snapshots have no SIF2 payload. Never inherit
		// buffered GPU words or DMA activity from the previous timeline.
		sif2 = {};
	}

	if (!IsOkay())
	{
		return false;
	}
	for (const sifFifo* fifo : {&sif0.fifo, &sif1.fifo, &sif2.fifo})
	{
		if (!ValidSifFifo(*fifo))
		{
			SetError("Invalid SIF FIFO position or size.");
			return false;
		}
	}
	return true;
}
