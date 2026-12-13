// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#pragma once

struct tlbs;

inline constexpr u32 CP0_STATUS_READ_MASK = 0xf0c79c1fu;

extern void WriteCP0Status(u32 value);
extern void WriteCP0Config(u32 value);
extern void cpuUpdateOperationMode();
extern void WriteTLB(int i);
extern void UnmapTLB(const tlbs& t, int i);
extern void MapTLB(const tlbs& t, int i);
extern void RebuildCachedTLBs();

// Derived from the current guest mappings. Keep the serialized PFN table
// separate because unmapped bus handlers receive physical addresses.
struct CachedVirtualPages
{
	alignas(16) u32 even[48];
	alignas(16) u32 odd[48];
	// Interpreter-only virtual page decisions. A zero tag means empty.
	alignas(16) u32 decisions[16]{};
};
extern CachedVirtualPages cachedVirtualPages;

extern void COP0_UpdatePCCR();
extern void COP0_DiagnosticPCCR();
