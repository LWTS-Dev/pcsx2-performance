// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#pragma once
#include "common/Pcsx2Defs.h"

namespace Ps2MemSize
{
	static constexpr u32 MainRam = Size32MiB; // 32 MB main memory.
	static constexpr u32 ExtraRam = Size1MiB * 96; // 32+96 MB devkit memory.
	static constexpr u32 TotalRam = Size1MiB * 128; // 128 MB total memory.
	static constexpr u32 Rom = Size1MiB * 4; // 4 MB main rom
	static constexpr u32 Rom1 = Size1MiB * 4; // DVD player
	static constexpr u32 Rom2 = Size1MiB * 4; // Chinese rom extension
	static constexpr u32 Hardware = Size64KiB;
	static constexpr u32 Scratch = Size16KiB;

	static constexpr u32 IopRam = Size1MiB * 2; // 2MB main ram on the IOP.
	static constexpr u32 ExtraIopRam = Size1MiB * 6;
	static constexpr u32 TotalIopRam = IopRam + ExtraIopRam;
	static constexpr u32 IopHardware = Size64KiB;

	static constexpr u32 GSregs = 0x00002000; // 8k for the GS registers and stuff.

	extern u32 ExposedRam;
	extern u32 ExposedIopRam;
} // namespace Ps2MemSize

typedef u8 mem8_t;
typedef u16 mem16_t;
typedef u32 mem32_t;
typedef u64 mem64_t;
typedef u128 mem128_t;

// Needs to fit within EEmemSize of Memory.h
struct EEVM_MemoryAllocMess
{
	u8 Main[Ps2MemSize::TotalRam]; // Main memory
	u8 Scratch[Ps2MemSize::Scratch]; // Scratchpad!
	u8 ROM[Ps2MemSize::Rom]; // Boot rom (4MB)
	u8 ROM1[Ps2MemSize::Rom1]; // DVD player (4MB)
	u8 ROM2[Ps2MemSize::Rom2]; // Chinese extensions

	// Two 1 megabyte (max DMA) buffers for reading and writing to high memory (>32MB).
	// Such accesses are not documented as causing bus errors but as the memory does
	// not exist, reads should continue to return 0 and writes should be discarded.
	// Probably.

	u8 ZeroRead[Size1MiB];
	u8 ZeroWrite[Size1MiB];
};

// Needs to fit within IOPmemSize of Memory.h
struct IopVM_MemoryAllocMess
{
	// Keep unaligned native word loads at the last guest byte inside Main and P page-aligned.
	u8 Main[Ps2MemSize::TotalIopRam + PageAlignmentSize];
	u8 P[Size64KiB]; // I really have no idea what this is... --air
	u8 Sif[0x100]; // a few special SIF/SBUS registers (likely not needed)
};


// DevNote: EE and IOP hardware registers are done as a static array instead of a pointer in
// order to allow for simpler macros and reference handles to be defined  (we can safely use
// compile-time references to registers instead of having to use instance variables).

alignas(PageAlignmentSize) extern u8 eeHw[Ps2MemSize::Hardware];
alignas(PageAlignmentSize) extern u8 iopHw[Ps2MemSize::IopHardware];


extern EEVM_MemoryAllocMess* eeMem;
extern IopVM_MemoryAllocMess* iopMem;
