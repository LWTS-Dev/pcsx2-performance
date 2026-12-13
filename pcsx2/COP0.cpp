// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "Common.h"
#include "COP0.h"

#include <algorithm>
#include <bit>

// Updates the CPU's mode of operation (either, Kernel, Supervisor, or User modes).
// Currently the different modes are not implemented.
// Given this function is called so much, it's commented out for now. (rama)
PCSX2_RELEASE_INLINE void cpuUpdateOperationMode()
{

	//u32 value = cpuRegs.CP0.n.Status.val;

	//if (value & 0x06 ||
	//	(value & 0x18) == 0) { // Kernel Mode (KSU = 0 | EXL = 1 | ERL = 1)*/
	//	memSetKernelMode();	// Kernel memory always
	//} else { // User Mode
	//	memSetUserMode();
	//}
}

void WriteCP0Status(u32 value)
{
	COP0_UpdatePCCR();
	cpuRegs.CP0.n.Status.val = value;
	cpuSetNextEventDelta(4);
}

void WriteCP0Config(u32 value)
{
	// Protect the read-only ICacheSize (IC) and DataCacheSize (DC) bits
	cpuRegs.CP0.n.Config = value & ~0xFC0;
	cpuRegs.CP0.n.Config |= 0x440;
}

//////////////////////////////////////////////////////////////////////////////////////////
// Performance Counters Update Stuff!
//
// Note regarding updates of PERF and TIMR registers: never allow increment to be 0.
// That happens when a game loads the MFC0 twice in the same recompiled block (before the
// cpuRegs.cycles update), and can cause games to lock up since it's an unexpected result.
//
// PERF Overflow exceptions:  The exception is raised when the MSB of the Performance
// Counter Register is set.  I'm assuming the exception continues to re-raise until the
// app clears the bit manually (needs testing).
//
// PERF Events:
//  * Event 0 on PCR 0 is unused (counter disable)
//  * Event 16 is usable as a specific counter disable bit (since CTE affects both counters)
//  * Events 17-31 are reserved (act as counter disable)
//
// Most event mode aren't supported, and issue a warning and do a standard instruction
// count.  But only mode 1 (instruction counter) has been found to be used by games thus far.
//

static PCSX2_FORCE_INLINE bool PERF_ShouldCountEvent(uint evt)
{
	switch (evt)
	{
			// This is a rough table of actions for various PCR modes.  Some of these
			// can be implemented more accurately later.  Others (WBBs in particular)
			// probably cannot without some severe complications.

			// left sides are PCR0 / right sides are PCR1

		case 1: // cpu cycle counter.
		case 2: // single/dual instruction issued
		case 3: // Branch issued / Branch mispredicated
			return true;

		case 4: // BTAC/TLB miss
		case 5: // ITLB/DTLB miss
		case 6: // Data/Instruction cache miss
		case 7: // Access to DTLB / WBB single request fail
		case 8: // Non-blocking load / WBB burst request fail
		case 9:
		case 10:
		case 11: // CPU address bus busy / CPU data bus busy
			return false;

		case 12: // Instruction completed
		case 13: // non-delayslot instruction completed
		case 14: // COP2/COP1 instruction complete
		case 15: // Load/Store completed
			return true;
		default:
			return false;
	}
}

// Diagnostics for event modes that we just ignore for now.  Using these perf units could
// cause compat issues in some very odd/rare games, so if this msg comes up who knows,
// might save some debugging effort. :)
void COP0_DiagnosticPCCR()
{
	if (cpuRegs.PERF.n.pccr.b.Event0 >= 7 && cpuRegs.PERF.n.pccr.b.Event0 <= 10)
	{
		Console.Warning("PERF/PCR0 Unsupported Update Event Mode = 0x%x", cpuRegs.PERF.n.pccr.b.Event0);
	}

	if (cpuRegs.PERF.n.pccr.b.Event1 >= 7 && cpuRegs.PERF.n.pccr.b.Event1 <= 10)
	{
		Console.Warning("PERF/PCR1 Unsupported Update Event Mode = 0x%x", cpuRegs.PERF.n.pccr.b.Event1);
	}
}
extern int branch;
PCSX2_FORCE_INLINE void COP0_UpdatePCCR()
{
	// Counting and counter exceptions are not performed if we are currently executing a Level 2 exception (ERL)
	// or the counting function is not enabled (CTE)
	if (cpuRegs.CP0.n.Status.b.ERL || !cpuRegs.PERF.n.pccr.b.CTE)
	{
		cpuRegs.lastPERFCycle[0] = cpuRegs.cycle;
		cpuRegs.lastPERFCycle[1] = cpuRegs.lastPERFCycle[0];
		return;
	}

	// Implemented memory mode check (kernel/super/user)

	if (cpuRegs.PERF.n.pccr.val & ((1 << (cpuRegs.CP0.n.Status.b.KSU + 2)) | (cpuRegs.CP0.n.Status.b.EXL << 1)))
	{
		// ----------------------------------
		//    Update Performance Counter 0
		// ----------------------------------

		if (PERF_ShouldCountEvent(cpuRegs.PERF.n.pccr.b.Event0))
		{
			u32 incr = cpuRegs.cycle - cpuRegs.lastPERFCycle[0];
			if (incr == 0)
			{
				incr++;
			}

			// use prev/XOR method for one-time exceptions (but likely less correct)
			//u32 prev = cpuRegs.PERF.n.pcr0;
			cpuRegs.PERF.n.pcr0 += incr;
			//DevCon.Warning("PCR VAL %x", cpuRegs.PERF.n.pccr.val);
			//prev ^= (1UL<<31);		// XOR is fun!
			//if( (prev & cpuRegs.PERF.n.pcr0) & (1UL<<31) )
			if ((cpuRegs.PERF.n.pcr0 & 0x80000000))
			{
				// TODO: Vector to the appropriate exception here.
				// This code *should* be correct, but is untested (and other parts of the emu are
				// not prepared to handle proper Level 2 exception vectors yet)

				//branch == 1 is probably not the best way to check for the delay slot, but it beats nothing! (Refraction)
				/*	if( branch == 1 )
				{
					cpuRegs.CP0.n.ErrorEPC = cpuRegs.pc - 4;
					cpuRegs.CP0.n.Cause |= 0x40000000;
				}
				else
				{
					cpuRegs.CP0.n.ErrorEPC = cpuRegs.pc;
					cpuRegs.CP0.n.Cause &= ~0x40000000;
				}

				if( cpuRegs.CP0.n.Status.b.DEV )
				{
					// Bootstrap vector
					cpuRegs.pc = 0xbfc00280;
				}
				else
				{
					cpuRegs.pc = 0x80000080;
				}
				cpuRegs.CP0.n.Status.b.ERL = 1;
				cpuRegs.CP0.n.Cause |= 0x20000;*/
			}
		}
	}

	if (cpuRegs.PERF.n.pccr.val & ((1 << (cpuRegs.CP0.n.Status.b.KSU + 12)) | (cpuRegs.CP0.n.Status.b.EXL << 11)))
	{
		// ----------------------------------
		//    Update Performance Counter 1
		// ----------------------------------

		if (PERF_ShouldCountEvent(cpuRegs.PERF.n.pccr.b.Event1))
		{
			u32 incr = cpuRegs.cycle - cpuRegs.lastPERFCycle[1];
			if (incr == 0)
			{
				incr++;
			}

			cpuRegs.PERF.n.pcr1 += incr;

			if ((cpuRegs.PERF.n.pcr1 & 0x80000000))
			{
				// TODO: Vector to the appropriate exception here.
				// This code *should* be correct, but is untested (and other parts of the emu are
				// not prepared to handle proper Level 2 exception vectors yet)

				//branch == 1 is probably not the best way to check for the delay slot, but it beats nothing! (Refraction)

				/*if( branch == 1 )
				{
					cpuRegs.CP0.n.ErrorEPC = cpuRegs.pc - 4;
					cpuRegs.CP0.n.Cause |= 0x40000000;
				}
				else
				{
					cpuRegs.CP0.n.ErrorEPC = cpuRegs.pc;
					cpuRegs.CP0.n.Cause &= ~0x40000000;
				}

				if( cpuRegs.CP0.n.Status.b.DEV )
				{
					// Bootstrap vector
					cpuRegs.pc = 0xbfc00280;
				}
				else
				{
					cpuRegs.pc = 0x80000080;
				}
				cpuRegs.CP0.n.Status.b.ERL = 1;
				cpuRegs.CP0.n.Cause |= 0x20000;*/
			}
		}
	}
	cpuRegs.lastPERFCycle[0] = cpuRegs.cycle;
	cpuRegs.lastPERFCycle[1] = cpuRegs.cycle;
}

//////////////////////////////////////////////////////////////////////////////////////////
//


template <bool map>
static void UpdateTLBHalf(const tlbs& t, u32 start, u32 physical)
{
	const u32 pages = t.Mask() + 1u;
	if (!std::has_single_bit(pages)) [[unlikely]]
	{
		// Non-contiguous masks require the original per-page match.
		const u32 mask = ((~t.Mask()) << 1) & 0xfffffu;
		for (u32 page = 0; page < pages; page++)
		{
			const u32 address = start + (page << 12);
			if (((address ^ t.VPN2()) >> 12) & mask)
			{
				continue;
			}
			if constexpr (map)
			{
				memSetPageAddr(address, physical + (page << 12));
			}
			else
			{
				memClearPageAddr(address);
			}
			Cpu->Clear(address, 0x400);
		}
		return;
	}

	const u32 bytes = pages << 12;
	if constexpr (map)
	{
		vtlb_VMap(start, physical, bytes);
	}
	else
	{
		vtlb_VMapUnmap(start, bytes);
	}

	// A recompiler lookup entry covers 64 KiB. Larger TLB pages may
	// cross into a different physical alias or an unmapped entry.
	const u32 chunk = std::min(bytes, 0x10000u);
	for (u32 offset = 0; offset < bytes; offset += chunk)
	{
		Cpu->Clear(start + offset, chunk / sizeof(u32));
	}
}

template <bool map>
static void UpdateTLBPages(const tlbs& t)
{
	if (t.EntryLo0.V)
	{
		UpdateTLBHalf<map>(t, t.VPN2(), t.PFN0());
	}
	if (t.EntryLo1.V)
	{
		UpdateTLBHalf<map>(t, t.VPN2() + ((t.Mask() + 1u) << 12), t.PFN1());
	}
}

void MapTLB(const tlbs& t, int i)
{
	COP0_LOG("MAP TLB %d: 0x%08X-> [0x%08X 0x%08X] S=%d G=%d ASID=%d Mask=0x%03X EntryLo0 PFN=%x EntryLo0 Cache=%x EntryLo1 PFN=%x EntryLo1 Cache=%x VPN2=%x",
		i, t.VPN2(), t.PFN0(), t.PFN1(), t.isSPR() >> 31, t.isGlobal(), t.EntryHi.ASID,
		t.Mask(), t.EntryLo0.PFN, t.EntryLo0.C, t.EntryLo1.PFN, t.EntryLo1.C, t.VPN2());

	// According to the manual
	// 'It [SPR] must be mapped into a contiguous 16 KB of virtual address space that is
	// aligned on a 16KB boundary.Results are not guaranteed if this restriction is not followed.'
	// Assume that the game isn't doing anything less-than-ideal with the scratchpad mapping and map it directly to eeMem->Scratch.
	if (t.isSPR())
	{
		if (t.VPN2() != 0x70000000)
		{
			Console.Warning("COP0: Mapping Scratchpad to non-default address 0x%08X", t.VPN2());
		}

		vtlb_VMapBuffer(t.VPN2(), eeMem->Scratch, Ps2MemSize::Scratch);
	}
	else
	{
		UpdateTLBPages<true>(t);
	}
}

CachedVirtualPages cachedVirtualPages;
static u8 s_cached_slots[48];

static void AddCachedTLB(const tlbs& t, int slot)
{
	if (t.isSPR())
	{
		return;
	}
	const bool even = t.EntryLo0.V && t.EntryLo0.isCached();
	const bool odd = t.EntryLo1.V && t.EntryLo1.isCached();
	const bool cacheable = even || odd;
	if (!cacheable)
	{
		return;
	}

	std::fill_n(cachedVirtualPages.decisions, std::size(cachedVirtualPages.decisions), 0u);
	const size_t idx = cachedTlbs.count++;
	pxAssert(idx < std::size(s_cached_slots));
	const u32 page_size = (t.Mask() + 1u) << 12;
	s_cached_slots[idx] = static_cast<u8>(slot);
	cachedVirtualPages.even[idx] = t.VPN2();
	cachedVirtualPages.odd[idx] = t.VPN2() + page_size;
	cachedTlbs.CacheEnabled0[idx] = even ? ~0u : 0u;
	cachedTlbs.CacheEnabled1[idx] = odd ? ~0u : 0u;
	cachedTlbs.PFN0s[idx] = t.PFN0();
	cachedTlbs.PFN1s[idx] = t.PFN1();
	cachedTlbs.PageMasks[idx] = page_size - 1u;
}

void RebuildCachedTLBs()
{
	cachedTlbs.count = 0;
	for (int slot = 0; slot < 48; slot++)
	{
		AddCachedTLB(tlb[slot], slot);
	}
}

static void RemoveCachedTLB(int slot)
{
	// The slot identifies the mapping even when two aliases have identical PFNs.
	for (size_t idx = 0; idx < cachedTlbs.count; idx++)
	{
		if (s_cached_slots[idx] != slot)
		{
			continue;
		}
		std::fill_n(cachedVirtualPages.decisions, std::size(cachedVirtualPages.decisions), 0u);
		const size_t last = --cachedTlbs.count;
		s_cached_slots[idx] = s_cached_slots[last];
		cachedVirtualPages.even[idx] = cachedVirtualPages.even[last];
		cachedVirtualPages.odd[idx] = cachedVirtualPages.odd[last];
		cachedTlbs.CacheEnabled0[idx] = cachedTlbs.CacheEnabled0[last];
		cachedTlbs.CacheEnabled1[idx] = cachedTlbs.CacheEnabled1[last];
		cachedTlbs.PFN0s[idx] = cachedTlbs.PFN0s[last];
		cachedTlbs.PFN1s[idx] = cachedTlbs.PFN1s[last];
		cachedTlbs.PageMasks[idx] = cachedTlbs.PageMasks[last];
		break;
	}
}

void UnmapTLB(const tlbs& t, int i)
{
	if (t.isSPR())
	{
		vtlb_VMapUnmap(t.VPN2(), Ps2MemSize::Scratch);
		return;
	}

	UpdateTLBPages<false>(t);
	RemoveCachedTLB(i);
}

// VMap replaces existing mappings, retaining an identical fastmem view.
// Only unmap halves which the replacement will no longer cover. MapTLB
// still refreshes translation metadata and invalidates compiled code.
static void RetireTLBMapping(const tlbs& old, const tlbs& replacement, int slot)
{
	const bool same_range = old.VPN2() == replacement.VPN2() && old.Mask() == replacement.Mask();
	if (!same_range || old.isSPR() || replacement.isSPR())
	{
		UnmapTLB(old, slot);
		return;
	}

	if (old.EntryLo0.V && !replacement.EntryLo0.V)
	{
		UpdateTLBHalf<false>(old, old.VPN2(), old.PFN0());
	}
	if (old.EntryLo1.V && !replacement.EntryLo1.V)
	{
		UpdateTLBHalf<false>(old, old.VPN2() + ((old.Mask() + 1u) << 12), old.PFN1());
	}
	RemoveCachedTLB(slot);
}

void WriteTLB(int i)
{
	const tlbs old = tlb[i];
	tlb[i].PageMask.UL = cpuRegs.CP0.n.PageMask;
	tlb[i].EntryHi.UL = cpuRegs.CP0.n.EntryHi;
	tlb[i].EntryLo0.UL = cpuRegs.CP0.n.EntryLo0;
	tlb[i].EntryLo1.UL = cpuRegs.CP0.n.EntryLo1;

	// Setting the cache mode to reserved values is vaguely defined in the manual.
	// I found that SPR is set to cached regardless.
	// Non-SPR entries default to uncached on reserved cache modes.
	if (tlb[i].isSPR())
	{
		tlb[i].EntryLo0.C = 3;
		tlb[i].EntryLo1.C = 3;
	}
	else
	{
		if (!tlb[i].EntryLo0.isValidCacheMode())
		{
			tlb[i].EntryLo0.C = 2;
		}
		if (!tlb[i].EntryLo1.isValidCacheMode())
		{
			tlb[i].EntryLo1.C = 2;
		}
	}

	RetireTLBMapping(old, tlb[i], i);
	AddCachedTLB(tlb[i], i);
	MapTLB(tlb[i], i);
}

namespace R5900
{
	namespace Interpreter
	{
		namespace OpcodeImpl
		{
			namespace COP0
			{

				void TLBR()
				{
					COP0_LOG("COP0_TLBR %d:%x,%x,%x,%x",
						cpuRegs.CP0.n.Index, cpuRegs.CP0.n.PageMask, cpuRegs.CP0.n.EntryHi,
						cpuRegs.CP0.n.EntryLo0, cpuRegs.CP0.n.EntryLo1);

					const u8 i = cpuRegs.CP0.n.Index & 0x3f;

					if (i > 47)
					{
						Console.Warning("TLBR with index > 47! (%d)", i);
						return;
					}

					cpuRegs.CP0.n.PageMask = tlb[i].PageMask.Mask << 13;
					cpuRegs.CP0.n.EntryHi = tlb[i].EntryHi.UL & ~((tlb[i].PageMask.Mask << 13) | 0x1f00);
					cpuRegs.CP0.n.EntryLo0 = tlb[i].EntryLo0.UL & ~(0xFC000000) & ~1;
					cpuRegs.CP0.n.EntryLo1 = tlb[i].EntryLo1.UL & ~(0x7C000000) & ~1;
					// "If both the Global bit of EntryLo0 and EntryLo1 are set to 1, the processor ignores the ASID during TLB lookup."
					// This is reflected during TLBR, where G is only set if both EntryLo0 and EntryLo1 are global.
					cpuRegs.CP0.n.EntryLo0 |= (tlb[i].EntryLo0.UL & 1) & (tlb[i].EntryLo1.UL & 1);
					cpuRegs.CP0.n.EntryLo1 |= (tlb[i].EntryLo0.UL & 1) & (tlb[i].EntryLo1.UL & 1);
				}

				void TLBWI()
				{
					const u8 j = cpuRegs.CP0.n.Index & 0x3f;

					if (j > 47)
					{
						Console.Warning("TLBWI with index > 47! (%d)", j);
						return;
					}

					COP0_LOG("COP0_TLBWI %d:%x,%x,%x,%x",
						cpuRegs.CP0.n.Index, cpuRegs.CP0.n.PageMask, cpuRegs.CP0.n.EntryHi,
						cpuRegs.CP0.n.EntryLo0, cpuRegs.CP0.n.EntryLo1);

					WriteTLB(j);
				}

				void TLBWR()
				{
					const u8 j = cpuRegs.CP0.n.Random & 0x3f;

					if (j > 47)
					{
						Console.Warning("TLBWR with random > 47! (%d)", j);
						return;
					}

					DevCon.Warning("COP0_TLBWR %d:%x,%x,%x,%x\n",
						cpuRegs.CP0.n.Random, cpuRegs.CP0.n.PageMask, cpuRegs.CP0.n.EntryHi,
						cpuRegs.CP0.n.EntryLo0, cpuRegs.CP0.n.EntryLo1);

					WriteTLB(j);
				}

				void TLBP()
				{
					int i;

					union
					{
						struct
						{
							u32 VPN2 : 19;
							u32 VPN2X : 2;
							u32 G : 3;
							u32 ASID : 8;
						} s;
						u32 u;
					} EntryHi32;

					EntryHi32.u = cpuRegs.CP0.n.EntryHi;

					cpuRegs.CP0.n.Index = 0xFFFFFFFF;
					for (i = 0; i < 48; i++)
					{
						if (tlb[i].VPN2() == ((~tlb[i].Mask()) & (EntryHi32.s.VPN2)) && ((tlb[i].isGlobal()) || ((tlb[i].EntryHi.ASID & 0xff) == EntryHi32.s.ASID)))
						{
							cpuRegs.CP0.n.Index = i;
							break;
						}
					}
					if (cpuRegs.CP0.n.Index == 0xFFFFFFFF)
					{
						cpuRegs.CP0.n.Index = 0x80000000;
					}
				}

				void MFC0()
				{
					// Note on _Rd_ Condition 9: CP0.Count should be updated even if _Rt_ is 0.
					if ((MIPS_Rd != 9) && !MIPS_Rt)
					{
						return;
					}

					//if(bExecBIOS == FALSE && _Rd_ == 25) Console.WriteLn("MFC0 _Rd_ %x = %x", _Rd_, cpuRegs.CP0.r[_Rd_]);
					switch (MIPS_Rd)
					{
						case 12:
							cpuRegs.GPR.r[MIPS_Rt].SD[0] = std::bit_cast<s32>(cpuRegs.CP0.r[MIPS_Rd] & CP0_STATUS_READ_MASK);
							break;

						case 25:
							if (0 == (MIPS_Imm & 1)) // MFPS, register value ignored
							{
								cpuRegs.GPR.r[MIPS_Rt].SD[0] = (s32)cpuRegs.PERF.n.pccr.val;
							}
							else if (0 == (MIPS_Imm & 2)) // MFPC 0, only LSB of register matters
							{
								COP0_UpdatePCCR();
								cpuRegs.GPR.r[MIPS_Rt].SD[0] = (s32)cpuRegs.PERF.n.pcr0;
							}
							else // MFPC 1
							{
								COP0_UpdatePCCR();
								cpuRegs.GPR.r[MIPS_Rt].SD[0] = (s32)cpuRegs.PERF.n.pcr1;
							}
							/*Console.WriteLn("MFC0 PCCR = %x PCR0 = %x PCR1 = %x IMM= %x",  params
cpuRegs.PERF.n.pccr, cpuRegs.PERF.n.pcr0, cpuRegs.PERF.n.pcr1, _Imm_ & 0x3F);*/
							break;

						case 24:
							COP0_LOG("MFC0 Breakpoint debug Registers code = %x", cpuRegs.code & 0x3FF);
							break;

						case 9:
						{
							const u64 elapsed = cpuRegs.cycle - cpuRegs.lastCOP0Cycle;
							cpuRegs.CP0.n.Count += elapsed ? static_cast<u32>(elapsed) : 1u;
							cpuRegs.lastCOP0Cycle = cpuRegs.cycle;
							if (!MIPS_Rt)
							{
								break;
							}
						}
							[[fallthrough]];

						default:
							cpuRegs.GPR.r[MIPS_Rt].SD[0] = (s32)cpuRegs.CP0.r[MIPS_Rd];
					}
				}

				void MTC0()
				{
					//if(bExecBIOS == FALSE && _Rd_ == 25) Console.WriteLn("MTC0 _Rd_ %x = %x", _Rd_, cpuRegs.CP0.r[_Rd_]);
					switch (MIPS_Rd)
					{
						case 9:
							cpuRegs.lastCOP0Cycle = cpuRegs.cycle;
							cpuRegs.CP0.r[9] = cpuRegs.GPR.r[MIPS_Rt].UL[0];
							break;

						case 12:
							WriteCP0Status(cpuRegs.GPR.r[MIPS_Rt].UL[0]);
							break;

						case 16:
							WriteCP0Config(cpuRegs.GPR.r[MIPS_Rt].UL[0]);
							break;

						case 24:
							COP0_LOG("MTC0 Breakpoint debug Registers code = %x", cpuRegs.code & 0x3FF);
							break;

						case 25:
							/*if(bExecBIOS == FALSE && _Rd_ == 25) Console.WriteLn("MTC0 PCCR = %x PCR0 = %x PCR1 = %x IMM= %x", params
	cpuRegs.PERF.n.pccr, cpuRegs.PERF.n.pcr0, cpuRegs.PERF.n.pcr1, _Imm_ & 0x3F);*/
							if (0 == (MIPS_Imm & 1)) // MTPS
							{
								if (0 != (MIPS_Imm & 0x3E))
								{ // only effective when the register is 0
									break;
								}
								// Updates PCRs and sets the PCCR.
								COP0_UpdatePCCR();
								cpuRegs.PERF.n.pccr.val = cpuRegs.GPR.r[MIPS_Rt].UL[0];
								COP0_DiagnosticPCCR();
							}
							else if (0 == (MIPS_Imm & 2)) // MTPC 0, only LSB of register matters
							{
								cpuRegs.PERF.n.pcr0 = cpuRegs.GPR.r[MIPS_Rt].UL[0];
								cpuRegs.lastPERFCycle[0] = cpuRegs.cycle;
							}
							else // MTPC 1
							{
								cpuRegs.PERF.n.pcr1 = cpuRegs.GPR.r[MIPS_Rt].UL[0];
								cpuRegs.lastPERFCycle[1] = cpuRegs.cycle;
							}
							break;

						default:
							cpuRegs.CP0.r[MIPS_Rd] = cpuRegs.GPR.r[MIPS_Rt].UL[0];
							break;
					}
				}

				int CPCOND0()
				{
					return (((dmacRegs.stat.CIS | ~dmacRegs.pcr.CPC) & 0x3FF) == 0x3ff);
				}

				//#define CPCOND0	1

				void BC0F()
				{
					if (CPCOND0() == 0)
					{
						intDoBranch(MIPS_BranchTarget);
					}
				}

				void BC0T()
				{
					if (CPCOND0() == 1)
					{
						intDoBranch(MIPS_BranchTarget);
					}
				}

				void BC0FL()
				{
					if (CPCOND0() == 0)
					{
						intDoBranch(MIPS_BranchTarget);
					}
					else
					{
						cpuRegs.pc += 4;
					}
				}

				void BC0TL()
				{
					if (CPCOND0() == 1)
					{
						intDoBranch(MIPS_BranchTarget);
					}
					else
					{
						cpuRegs.pc += 4;
					}
				}

				void ERET()
				{
#ifdef ENABLE_VTUNE
					// Allow to stop vtune in a predictable way to compare runs
					// Of course, the limit will depend on the game.
					const u32 million = 1000 * 1000;
					static u32 vtune = 0;
					vtune++;

					// quick_exit vs exit: quick_exit won't call static storage destructor (OS will manage). It helps
					// avoiding the race condition between threads destruction.
					if (vtune > 30 * million)
					{
						Console.WriteLn("VTUNE: quick_exit");
						std::quick_exit(EXIT_SUCCESS);
					}
					else if (!(vtune % million))
					{
						Console.WriteLn("VTUNE: ERET was called %uM times", vtune / million);
					}

#endif

					if (cpuRegs.CP0.n.Status.b.ERL)
					{
						cpuRegs.pc = cpuRegs.CP0.n.ErrorEPC;
						cpuRegs.CP0.n.Status.b.ERL = 0;
					}
					else
					{
						cpuRegs.pc = cpuRegs.CP0.n.EPC;
						cpuRegs.CP0.n.Status.b.EXL = 0;
					}
					cpuUpdateOperationMode();
					cpuSetNextEventDelta(4);
					intSetBranch();
				}

				void DI()
				{
					if (cpuRegs.CP0.n.Status.b.EDI || cpuRegs.CP0.n.Status.b.EXL ||
						cpuRegs.CP0.n.Status.b.ERL || (cpuRegs.CP0.n.Status.b.KSU == 0))
					{
						cpuRegs.CP0.n.Status.b.EIE = 0;
						// IRQs are disabled so no need to do a cpu exception/event test...
						//cpuSetNextEventDelta();
					}
				}

				void EI()
				{
					if (cpuRegs.CP0.n.Status.b.EDI || cpuRegs.CP0.n.Status.b.EXL ||
						cpuRegs.CP0.n.Status.b.ERL || (cpuRegs.CP0.n.Status.b.KSU == 0))
					{
						cpuRegs.CP0.n.Status.b.EIE = 1;
						// schedule an event test, which will check for and raise pending IRQs.
						cpuSetNextEventDelta(4);
					}
				}

			} // namespace COP0
		} // namespace OpcodeImpl
	} // namespace Interpreter
} // namespace R5900
