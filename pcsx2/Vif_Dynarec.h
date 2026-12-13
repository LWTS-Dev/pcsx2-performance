// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#pragma once

#include <algorithm>
#include <cstring>

#include "Vif.h"
#include "Vif_HashBucket.h"
#include "VU.h"

struct alignas(16) VifUnpackMask
{
	u32 input[4];
	u32 protect[4];
	u32 replacement[4];
};

using nVifCall = void (*)(void*, const void*, const VifUnpackMask*);
typedef void (*nVifrecCall)(uptr dest, uptr src);

extern void nVifUnpack(int idx, const u8* data, uint mode, bool isFill);
extern void dVifReset(int idx);
extern void dVifRelease(int idx);
extern void VifUnpackSSE_Init();

_vifT extern void dVifUnpack(const u8* data, bool isFill);

// Each mask byte controls one output cycle. The fourth repeats until
// WL resets the cycle, and a short UNPACK can finish before that.
PCSX2_FORCE_INLINE_ODR u32 VifMaskCoverage(const VIFregisters& regs)
{
	const u32 width = regs.cycle.wl ? regs.cycle.wl : 256u;
	const u32 count = regs.num ? regs.num : 256u;
	const u32 rows = std::min(width, count);
	return rows >= 4 ? 0xffffffffu : (1u << (rows * 8u)) - 1u;
}

PCSX2_FORCE_INLINE_ODR u32 ActiveUnpackMask(u32 command, const VIFregisters& regs)
{
	if (!(command & 0x10u))
	{
		return 0;
	}
	if (!regs.mask)
	{
		return 0;
	}

	return regs.mask & VifMaskCoverage(regs);
}

// Share generated code when only fields ignored by the unpack format differ.
// Keep packed word stores here to avoid partial-store stalls on the lookup.
PCSX2_FORCE_INLINE_ODR void SetVifUnpackKey(nVifBlock& block, const vifStruct& vif, const VIFregisters& regs)
{
	const u32 command = static_cast<u32>(vif.cmd);
	const u32 format = command & 15u;
	// Only byte and halfword inputs need sign or zero extension.
	const u32 usn = ((format & 3u) == 1 || (format & 3u) == 2) ? vif.usn : 0;
	const u32 mode = format == 15 ? 0u : (regs.mode & 3u);

	// V2-32, V3-32 and V3-8 use the packet parity. V3-16 needs the
	// complete position. Other formats do not inspect the alignment.
	u32 alignment = 0;
	if (format == 9)
	{
		alignment = vif.start_aligned & 0xffu;
	}
	else if (format == 4 || format == 8 || format == 10)
	{
		alignment = vif.start_aligned & 1u;
	}

	const u32 mask = ActiveUnpackMask(command, regs);
	block.hash_key = HashBucket::MakeKey(mask ? command : format, usn, regs.num);
	block.key0 = mask;
	// A command ending before its first skip or fill never observes
	// the cycle boundary. Without a mask, equal cycles always stream.
	const u32 width = regs.cycle.wl ? regs.cycle.wl : 256u;
	const u32 count = regs.num ? regs.num : 256u;
	const u32 cl = regs.cycle.cl;
	const bool one_run = count <= cl && count <= width;
	const bool linear = one_run || cl == width;
	u32 period = mask ? count : 1u;
	if (linear && mask)
	{
		// Equal masks can share one repeated row unless a lane uses COL,
		// which selects a different component on each cycle.
		const u32 first = mask & 0xffu;
		const bool uses_column = ((first >> 1) & ~first & 0x55u) != 0;
		if (!uses_column && mask == (first * 0x01010101u & VifMaskCoverage(regs)))
		{
			block.key0 = first;
			period = 1;
		}
		else if (!one_run)
		{
			period = width;
		}
	}
	const u32 cycles = linear ? (period & 0xffu) * 0x0101u : (static_cast<u32>(regs.cycle.wl) << 8) | cl;
	block.key1 = (cycles << 16) | (alignment << 8) | mode;
}

// NUM and WL encode 256 as zero. Only gaps before another vector count.
inline u16 VifUnpackWriteSpan(const nVifBlock& block)
{
	const u32 count = block.num ? block.num : 256u;
	const u32 width = block.wl ? block.wl : 256u;
	u32 span = count * 16u;
	if (block.cl > width)
	{
		const u32 gaps = (count - 1u) / width;
		span += gaps * (block.cl - width) * 16u;
	}

	// A saturated span always selects the wrapping interpreter on either VU.
	return static_cast<u16>(std::min(span, 0xffffu));
}

// Unmasked V4-32 in normal mode already has the VU memory layout.
PCSX2_FORCE_INLINE_ODR bool IsContiguousVifCopy(const vifStruct& vif, const VIFregisters& regs)
{
	const u32 command = static_cast<u32>(vif.cmd);
	if ((command & 0x6fu) != 0x6cu)
	{
		return false;
	}
	if (ActiveUnpackMask(command, regs))
	{
		return false;
	}
	if (regs.mode != 0)
	{
		return false;
	}

	const u32 count = regs.num ? regs.num : 256u;
	const u32 width = regs.cycle.wl ? regs.cycle.wl : 256u;
	if (regs.cycle.cl != width)
	{
		if (count > std::min<u32>(regs.cycle.cl, width))
		{
			return false;
		}
	}

	return count <= 256;
}

template <int idx>
PCSX2_FORCE_INLINE void CopyVifBytes(u32 address, const u8* data, u32 bytes)
{
	constexpr u32 capacity = idx ? 0x4000u : 0x1000u;
	const u32 offset = address & (capacity - 1u);
	const u32 first = std::min(bytes, capacity - offset);
	u8* const memory = vuRegs[idx].Mem;
	std::memcpy(memory + offset, data, first);
	if (first < bytes)
	{
		std::memcpy(memory, data + first, bytes - first);
	}
}


struct nVifStruct
{
	// Buffer for partial transfers (should always be first to ensure alignment)
	// Maximum buffer size is 256 (vifRegs.Num max range) * 16 (quadword)
	alignas(16) u8 buffer[256*16];
	u32            bSize; // Size of 'buffer'

	// VIF0 or VIF1 - provided for debugging helpfulness only, and is generally unused.
	// (templates are used for most or all VIF indexing)
	u32                     idx;

	u8*                     recWritePtr; // current write pos into the reserve
	u8*                     recEndPtr;

	HashBucket              vifBlocks;   // Vif Blocks


	nVifStruct() = default;
};

extern void resetNewVif(int idx);

alignas(16) extern nVifStruct nVif[2];
alignas(16) extern nVifCall nVifUpk[2 * 2 * 16]; // [USN][Masking][Unpack Type]

static constexpr bool newVifDynaRec = 1; // Use code in Vif_Dynarec.inl
