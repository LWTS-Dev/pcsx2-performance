// SPDX-License-Identifier: GPL-3.0+

#pragma once

#include "Memory.h"
#include "vtlb.h"

// The MFIFO readers and writer use linear host copies. Validate the entire
// span, including page transitions for mappings outside contiguous EE RAM.
static inline void* MapMFifoMemory(u32 address, u32 qwc)
{
	const u32 base = address & 0x1fffffffu;
	if (base < Ps2MemSize::ExposedRam)
	{
		if (qwc > (Ps2MemSize::ExposedRam - base) / 16u)
		{
			return nullptr;
		}
		return &eeMem->Main[base];
	}
	if (qwc > (0x20000000u - base) / 16u)
	{
		return nullptr;
	}
	void* const start = vtlb_GetPhyPtr(base);
	if (!start)
	{
		return nullptr;
	}
	constexpr u32 page_size = vtlb_private::VTLB_PAGE_SIZE;
	const u32 first = page_size - (base & (page_size - 1u));
	for (u32 offset = first; offset < qwc * 16u; offset += page_size)
	{
		if (reinterpret_cast<uptr>(vtlb_GetPhyPtr(base + offset)) != reinterpret_cast<uptr>(start) + offset)
		{
			return nullptr;
		}
	}
	return start;
}
