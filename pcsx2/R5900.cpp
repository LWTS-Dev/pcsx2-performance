// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "Common.h"

#include <bit>

#include "common/Path.h"
#include "common/StringUtil.h"
#include "ps2/BiosTools.h"
#include "R5900.h"
#include "R3000A.h"
#include "ps2/pgif.h" // pgif init
#include "VUmicro.h"
#include "COP0.h"
#include "MTVU.h"
#include "VMManager.h"

#include "Hardware.h"
#include "IPU/IPUdma.h"

#include "Elfheader.h"
#include "CDVD/CDVD.h"
#include "Patch.h"
#include "GameDatabase.h"
#include "GSDumpReplayer.h"

#include "DebugTools/Breakpoints.h"
#include "DebugTools/MIPSAnalyst.h"
#include "DebugTools/SymbolGuardian.h"
#include "R5900OpcodeTables.h"

#include "fmt/format.h"

using namespace R5900; // for R5900 disasm tools

s32 EEsCycle; // used to sync the IOP to the EE
u64 EEoCycle;

alignas(16) cpuRegistersPack cpuRegistersPackInstance;
alignas(16) tlbs tlb[48];
cachedTlbs_t cachedTlbs;

R5900cpu* Cpu = NULL;

static constexpr uint eeWaitCycles = 3072;

bool eeEventTestIsActive = false;
EE_intProcessStatus eeRunInterruptScan = INT_NOT_RUNNING;

u32 g_eeloadMain = 0, g_eeloadExec = 0, g_osdsys_str = 0;

/* I don't know how much space for args there is in the memory block used for args in full boot mode,
but in fast boot mode, the block we use can fit at least 16 argv pointers (varies with BIOS version).
The second EELOAD call during full boot has three built-in arguments ("EELOAD rom0:PS2LOGO <ELF>"),
meaning that only the first 13 game arguments supplied by the user can be added on and passed through.
In fast boot mode, 15 arguments can fit because the only call to EELOAD is "<ELF> <<args>>". */
const int kMaxArgs = 16;
uptr g_argPtrs[kMaxArgs];
#define DEBUG_LAUNCHARG 0 // show lots of helpful console messages as the launch arguments are passed to the game

EEBlockTiming ScaleEEBlockCycles(u32 fixed_cycles, s8 rate)
{
	// Both EE cores count instruction cost in eighths of an EE cycle.
	if (rate >= 4 && rate <= Pcsx2Config::SpeedhackOptions::MAX_EE_CYCLE_RATE)
	{
		const u32 divisor = 8u * static_cast<u32>(rate);
		// A short dispatch still consumes one tick. Its cost has already been charged.
		if (fixed_cycles < divisor)
		{
			return {1, 0};
		}
		return {fixed_cycles / divisor, fixed_cycles % divisor};
	}

	u32 elapsed = fixed_cycles >> 3u;
	if (fixed_cycles > 40)
	{
		switch (rate)
		{
			case -3:
			case -2:
				elapsed = ((5 + (-2 * (rate + 1))) * fixed_cycles) >> 5u;
				break;
			case -1:
				elapsed = (fixed_cycles <= 80 || fixed_cycles > 168 ? 5 : 7) * fixed_cycles / 32;
				break;
			case 1:
				elapsed = static_cast<u32>(static_cast<float>(elapsed) / 1.3f);
				break;
			case 2:
			case 3:
				elapsed = fixed_cycles >> static_cast<u32>(2 + rate);
				break;
			default:
				break;
		}
	}
	const u32 mask = (rate == 2 || rate == 3) ? (1u << static_cast<u32>(rate + 2)) - 1u : 7u;
	return {std::max(elapsed, 1u), fixed_cycles & mask};
}

void cpuReset()
{
	DmaProfile::Reset();
	std::memset(&cpuRegs, 0, sizeof(cpuRegs));
	std::memset(&fpuRegs, 0, sizeof(fpuRegs));
	std::memset(&tlb, 0, sizeof(tlb));
	cachedTlbs.count = 0;

	cpuRegs.pc = 0xbfc00000; //set pc reg to stack
	cpuRegs.CP0.n.Config = 0x440;
	cpuRegs.CP0.n.Status.val = 0x70400004; //0x10900000 <-- wrong; // COP0 enabled | BEV = 1 | TS = 1
	cpuRegs.CP0.n.PRid = 0x00002e20; // PRevID = Revision ID, same as R5900
	fpuRegs.fprc[0] = 0x00002e30; // fpu Revision..
	fpuRegs.fprc[31] = 0x01000001; // fpu Status/Control

	cpuRegs.nextEventCycle = cpuRegs.cycle + 4;
	EEsCycle = 0;
	EEoCycle = cpuRegs.cycle;

	psxReset();
	pgifInit();

	extern void Deci2Reset(); // lazy, no good header for it yet.
	Deci2Reset();

	AllowParams1 = !VMManager::Internal::IsFastBootInProgress();
	AllowParams2 = !VMManager::Internal::IsFastBootInProgress();
	ParamsRead = false;

	g_eeloadMain = 0;
	g_eeloadExec = 0;
	g_osdsys_str = 0;

	CBreakPoints::ClearSkipFirst();
}

PCSX2_RELEASE_INLINE void cpuException(u32 code, u32 bd)
{
	bool errLevel2, checkStatus;
	u32 offset = 0;

	cpuRegs.branch = 0; // Tells the interpreter that an exception occurred during a branch.
	cpuRegs.CP0.n.Cause = code & 0xffffu;

	if (cpuRegs.CP0.n.Status.b.ERL == 0)
	{
		//Error Level 0-1
		errLevel2 = false;
		checkStatus = (cpuRegs.CP0.n.Status.b.BEV == 0); //  for TLB/general exceptions

		if (((code & 0x7Cu) >= 0x8) && ((code & 0x7Cu) <= 0xC))
		{
			offset = 0x0; //TLB Refill
		}
		else if ((code & 0x7Cu) == 0x0)
		{
			offset = 0x200; //Interrupt
		}
		else
		{
			offset = 0x180; // Everything else
		}
	}
	else
	{
		//Error Level 2
		errLevel2 = true;
		checkStatus = (cpuRegs.CP0.n.Status.b.DEV == 0); // for perf/debug exceptions

		Console.Error("*PCSX2* FIX ME: Level 2 cpuException");
		if ((code & 0x38000u) <= 0x8000)
		{
			//Reset / NMI
			cpuRegs.pc = 0xBFC00000;
			Console.Warning("Reset request");
			cpuUpdateOperationMode();
			return;
		}
		else if ((code & 0x38000u) == 0x10000)
		{
			offset = 0x80; //Performance Counter
		}
		else if ((code & 0x38000u) == 0x18000)
		{
			offset = 0x100; //Debug
		}
		else
		{
			Console.Error("Unknown Level 2 Exception!! Cause %x", code);
		}
	}

	if (cpuRegs.CP0.n.Status.b.EXL == 0)
	{
		cpuRegs.CP0.n.Status.b.EXL = 1;
		if (bd)
		{
			Console.Warning("branch delay!!");
			cpuRegs.CP0.n.EPC = cpuRegs.pc - 4;
			cpuRegs.CP0.n.Cause |= 0x80000000;
		}
		else
		{
			cpuRegs.CP0.n.EPC = cpuRegs.pc;
			cpuRegs.CP0.n.Cause &= ~0x80000000;
		}
	}
	else
	{
		offset = 0x180; //Override the cause
		if (errLevel2)
		{
			Console.Warning("cpuException: Status.EXL = 1 cause %x", code);
		}
	}

	if (checkStatus)
	{
		cpuRegs.pc = 0x80000000 + offset;
	}
	else
	{
		cpuRegs.pc = 0xBFC00200 + offset;
	}

	cpuUpdateOperationMode();
}

void cpuTlbMiss(u32 addr, u32 bd, u32 excode)
{
	// Avoid too much spamming on the interpreter
	if (Cpu != &intCpu || IsDebugBuild)
	{
		Console.Error("cpuTlbMiss pc:%x, cycl:%llx, addr: %x, status=%x, code=%x",
			cpuRegs.pc, cpuRegs.cycle, addr, cpuRegs.CP0.n.Status.val, excode);
	}

	cpuRegs.CP0.n.BadVAddr = addr;
	cpuRegs.CP0.n.Context &= 0xFF80000F;
	cpuRegs.CP0.n.Context |= (addr >> 9u) & 0x007FFFF0u;
	cpuRegs.CP0.n.EntryHi = (addr & 0xFFFFE000) | (cpuRegs.CP0.n.EntryHi & 0x1FFFu);

	cpuRegs.pc -= 4;
	cpuException(excode, bd);
}

void cpuTlbMissR(u32 addr, u32 bd)
{
	cpuTlbMiss(addr, bd, EXC_CODE_TLBL);
}

void cpuTlbMissW(u32 addr, u32 bd)
{
	cpuTlbMiss(addr, bd, EXC_CODE_TLBS);
}

// sets a branch test to occur some time from an arbitrary starting point.
PCSX2_FORCE_INLINE void cpuSetNextEvent(u64 startCycle, s32 delta)
{
	// typecast the conditional to signed so that things don't blow up
	// if startCycle is greater than our next branch cycle.

	if ((int)(cpuRegs.nextEventCycle - startCycle) > delta)
	{
		cpuRegs.nextEventCycle = startCycle + delta;
	}
}

// sets a branch to occur some time from the current cycle
PCSX2_FORCE_INLINE void cpuSetNextEventDelta(s32 delta)
{
	cpuSetNextEvent(cpuRegs.cycle, delta);
}

PCSX2_FORCE_INLINE int cpuGetCycles(int interrupt)
{
	if (interrupt == VU_MTVU_BUSY && (!THREAD_VU1 || INSTANT_VU1))
	{
		return 1;
	}
	else
	{
		const int cycles = (cpuRegs.sCycle[interrupt] + cpuRegs.eCycle[interrupt]) - cpuRegs.cycle;
		return std::max(1, cycles);
	}
}

// tests the cpu cycle against the given start and delta values.
// Returns true if the delta time has passed.
PCSX2_FORCE_INLINE int cpuTestCycle(u64 startCycle, s32 delta)
{
	// typecast the conditional to signed so that things don't explode
	// if the startCycle is ahead of our current cpu cycle.

	return (int)(cpuRegs.cycle - startCycle) >= delta;
}

// tells the EE to run the branch test the next time it gets a chance.
PCSX2_FORCE_INLINE void cpuSetEvent()
{
	cpuRegs.nextEventCycle = cpuRegs.cycle;
}

PCSX2_FORCE_INLINE void cpuClearInt(uint i)
{
	pxAssume(i < 32);
	cpuRegs.interrupt &= ~(1 << i);
	cpuRegs.dmastall &= ~(1 << i);
}

static PCSX2_FORCE_INLINE void TESTINT(u8 n, void (*callback)())
{
	if (!(cpuRegs.interrupt & (1 << n)))
	{
		return;
	}

	if (CHECK_INSTANTDMAHACK || cpuTestCycle(cpuRegs.sCycle[n], cpuRegs.eCycle[n]))
	{
		if (DmaProfile::enabled && n <= DMAC_MFIFO_GIF)
		{
			DmaProfile::Dispatch(n);
		}
		cpuClearInt(n);
		callback();
	}
	else
	{
		cpuSetNextEvent(cpuRegs.sCycle[n], cpuRegs.eCycle[n]);
	}
}

// [TODO] move this function to Dmac.cpp, and remove most of the DMAC-related headers from
// being included into R5900.cpp.
// Only DMA channels with completion callbacks may request another instant pass.
static constexpr u32 DMA_COMPLETION_MASK = (1u << (DMAC_MFIFO_GIF + 1)) - 1u;

// Publish deadlines only after checking the entire group. A due
// callback may cancel or replace a later event in the same scan.
template <EE_EventType... Channels>
static PCSX2_FORCE_INLINE bool ScheduleFutureChannels()
{
	const bool due = (cpuTestCycle(cpuRegs.sCycle[Channels], static_cast<s32>(cpuRegs.eCycle[Channels])) || ...);
	if (due)
	{
		return false;
	}
	(cpuSetNextEvent(cpuRegs.sCycle[Channels], static_cast<s32>(cpuRegs.eCycle[Channels])), ...);
	return true;
}

static PCSX2_FORCE_INLINE bool ScheduleFutureDma(u32 events)
{
	if (std::has_single_bit(events))
	{
		const u32 index = std::countr_zero(events);
		const u64 start = cpuRegs.sCycle[index];
		const s32 delay = static_cast<s32>(cpuRegs.eCycle[index]);
		if (cpuTestCycle(start, delay))
		{
			return false;
		}
		cpuSetNextEvent(start, delay);
		return true;
	}

	constexpr u32 vif = 1u << DMAC_VIF1;
	constexpr u32 gif = 1u << DMAC_GIF;
	constexpr u32 vu = 1u << VU_MTVU_BUSY;
	switch (events)
	{
		case vif | gif:
			return ScheduleFutureChannels<DMAC_VIF1, DMAC_GIF>();
		case vu | vif:
			return ScheduleFutureChannels<VU_MTVU_BUSY, DMAC_VIF1>();
		case vu | gif:
			return ScheduleFutureChannels<VU_MTVU_BUSY, DMAC_GIF>();
		case vu | vif | gif:
			return ScheduleFutureChannels<VU_MTVU_BUSY, DMAC_VIF1, DMAC_GIF>();
		case (1u << DMAC_MFIFO_VIF) | (1u << DMAC_MFIFO_GIF):
			return ScheduleFutureChannels<DMAC_MFIFO_VIF, DMAC_MFIFO_GIF>();
		default:
			return false;
	}
}

static PCSX2_FORCE_INLINE void DispatchDmaEvents()
{
	eeRunInterruptScan = INT_RUNNING;

	while (eeRunInterruptScan == INT_RUNNING)
	{
		/* These are 'pcsx2 interrupts', they handle asynchronous stuff
		   that depends on the cycle timings */
		TESTINT(VU_MTVU_BUSY, MTVUInterrupt);
		TESTINT(DMAC_VIF1, vif1Interrupt);
		TESTINT(DMAC_GIF, gifInterrupt);
		TESTINT(DMAC_SIF0, EEsif0Interrupt);
		TESTINT(DMAC_SIF1, EEsif1Interrupt);
		// Profile-guided Optimization (sorta)
		// The following ints are rarely called.  Encasing them in a conditional
		// as follows helps speed up most games.

		constexpr u32 secondary_events = (1u << DMAC_SIF2) | (1u << DMAC_VIF0) | (1u << DMAC_FROM_IPU) |
		                                 (1u << DMAC_TO_IPU) | (1u << DMAC_FROM_SPR) | (1u << DMAC_TO_SPR) | (1u << DMAC_MFIFO_VIF) |
		                                 (1u << DMAC_MFIFO_GIF) | (1u << VIF_VU0_FINISH) | (1u << VIF_VU1_FINISH) | (1u << IPU_PROCESS);
		if (cpuRegs.interrupt & secondary_events)
		{
			TESTINT(DMAC_SIF2, EEsif2Interrupt);
			TESTINT(DMAC_VIF0, vif0Interrupt);

			TESTINT(DMAC_FROM_IPU, ipu0Interrupt);
			TESTINT(DMAC_TO_IPU, ipu1Interrupt);
			TESTINT(IPU_PROCESS, ipuCMDProcess);

			TESTINT(DMAC_FROM_SPR, SPRFROMinterrupt);
			TESTINT(DMAC_TO_SPR, SPRTOinterrupt);

			TESTINT(DMAC_MFIFO_VIF, vifMFIFOInterrupt);
			TESTINT(DMAC_MFIFO_GIF, gifMFIFOInterrupt);

			TESTINT(VIF_VU0_FINISH, vif0VUFinish);
			TESTINT(VIF_VU1_FINISH, vif1VUFinish);
		}

		if (eeRunInterruptScan == INT_REQ_LOOP)
		{
			eeRunInterruptScan = INT_RUNNING;
		}
		else
		{
			break;
		}
	}

	eeRunInterruptScan = INT_NOT_RUNNING;
}

static PCSX2_FORCE_INLINE bool cpuTestInterrupts()
{
	const bool suspended = !dmacRegs.ctrl.DMAE || (psHu32(DMAC_ENABLER) & DMAC_SUSPEND_MASK);
	if (suspended)
	{
		return false;
	}

	// Future completions need only a deadline update. Keep the full ordered
	// scan whenever a callback could run and change another channel.
	constexpr u32 callbacks = DMA_COMPLETION_MASK | (1u << VIF_VU0_FINISH) | (1u << VIF_VU1_FINISH) |
	                          (1u << IPU_PROCESS) | (1u << VU_MTVU_BUSY);
	const u32 events = cpuRegs.interrupt & callbacks;
	if (!events)
	{
		return false;
	}

	const bool deferred = !CHECK_INSTANTDMAHACK && ScheduleFutureDma(events);
	if (deferred)
	{
		return (events & DMA_COMPLETION_MASK & ~cpuRegs.dmastall) != 0;
	}

	DispatchDmaEvents();

	return (cpuRegs.interrupt & DMA_COMPLETION_MASK & ~cpuRegs.dmastall) != 0;
}

static PCSX2_FORCE_INLINE void cpuTestTIMR()
{
	cpuRegs.CP0.n.Count += cpuRegs.cycle - cpuRegs.lastCOP0Cycle;
	cpuRegs.lastCOP0Cycle = cpuRegs.cycle;

	// fixme: this looks like a hack to make up for the fact that the TIMR
	// doesn't yet have a proper mechanism for setting itself up on a nextEventCycle.
	// A proper fix would schedule the TIMR to trigger at a specific cycle anytime
	// the Count or Compare registers are modified.

	// Measure the existing interrupt window modulo 2^32. Compare + 1000
	// wraps near the end of the counter and would suppress the entire window.
	if ((cpuRegs.CP0.n.Status.val & 0x8000) && (cpuRegs.CP0.n.Count - cpuRegs.CP0.n.Compare) < 1000u)
	{
		Console.WriteLn(Color_Magenta, "timr intr: %x, %x", cpuRegs.CP0.n.Count, cpuRegs.CP0.n.Compare);
		cpuException(0x808000, cpuRegs.branch);
	}
}

static PCSX2_FORCE_INLINE void cpuTestPERF()
{
	// Perfs are updated when read by games (COP0's MFC0/MTC0 instructions), so we need
	// only update them at semi-regular intervals to keep cpuRegs.cycle from wrapping
	// around twice on us btween updates.  Hence this function is called from the cpu's
	// Counters update.

	COP0_UpdatePCCR();
}

// Checks the COP0.Status for exception enablings.
// Exception handling for certain modes is *not* currently supported, this function filters
// them out.  Exceptions while the exception handler is active (EIE), or exceptions of any
// level other than 0 are ignored here.

static bool cpuIntsEnabled(int Interrupt)
{
	const bool IntType = !!(cpuRegs.CP0.n.Status.val & Interrupt); //Choose either INTC or DMAC, depending on what called it

	return IntType && cpuRegs.CP0.n.Status.b.EIE && cpuRegs.CP0.n.Status.b.IE &&
	       !cpuRegs.CP0.n.Status.b.EXL && (cpuRegs.CP0.n.Status.b.ERL == 0);
}

// Shared portion of the branch test, called from both the Interpreter
// and the recompiler.  (moved here to help alleviate redundant code)
static PCSX2_FORCE_INLINE void SyncActiveVectorUnits()
{
	if (VU0.VI[REG_VPU_STAT].UL & 1u)
	{
		CpuVU0->ExecuteBlock();
	}

	// Threaded VU1 can publish interrupts after the running bit clears.
	if (THREAD_VU1)
	{
		vu1Thread.Get_MTVUChanges();
	}
	else
	{
		if (VU0.VI[REG_VPU_STAT].UL & 0x100u)
		{
			CpuVU1->ExecuteBlock();
		}
	}
}

static PCSX2_FORCE_INLINE void ScheduleIopEvent()
{
	if (psxRegs.iopNextEventCycle < psxRegs.cycle)
	{
		cpuSetNextEventDelta(48);
		return;
	}

	const u64 cycles = psxRegs.iopNextEventCycle - psxRegs.cycle;
	// The normal PS2 ratio is exactly eight even beyond this event window.
	// A horizon beyond INT32_MAX IOP ticks cannot affect the current EE slice.
	if (PSXCLK == PS2CLK / 8u)
	{
		if (cycles > INT32_MAX)
		{
			return;
		}
		const s64 remaining = static_cast<s64>(cycles * 8u) - EEsCycle;
		if (remaining <= 0)
		{
			cpuSetNextEventDelta(48);
			return;
		}
		if (remaining < static_cast<s64>(INT32_MAX))
		{
			cpuSetNextEventDelta(static_cast<s32>(remaining));
		}
		return;
	}

	// PS1 mode has a fractional ratio.
	const float ratio = static_cast<float>(PS2CLK) / static_cast<float>(PSXCLK);
	const float remaining = static_cast<float>(cycles) * ratio - static_cast<float>(EEsCycle);
	if (remaining < 1.0f)
	{
		cpuSetNextEventDelta(48);
		return;
	}
	if (remaining < static_cast<float>(INT32_MAX))
	{
		cpuSetNextEventDelta(static_cast<s32>(remaining));
	}
}

static PCSX2_FORCE_INLINE u32 PendingDmaInterrupts()
{
	// D_STAT packs channel flags below their masks. Bus errors are unmaskable.
	const u32 status = psHu32(DMAC_STAT);
	return status & ((status >> 16u) | 0x8000u);
}

static PCSX2_FORCE_INLINE u32 PendingCpuInterrupts()
{
	u32 mask = 0;
	const u32 status = psHu32(INTC_STAT);
	const u32 pending = status & psHu32(INTC_MASK);
	if (pending)
	{
		HW_LOG("intcInterrupt %x", pending);
		// Latch even when COP0 masks delivery of the exception.
		if (status & 2u)
		{
			counters[0].hold = rcntRcount(0);
			counters[1].hold = rcntRcount(1);
		}
		mask = 0x400u;
	}
	const u32 dma = PendingDmaInterrupts();
	if (dma && dmacRegs.ctrl.DMAE && !(psHu32(DMAC_ENABLER) & DMAC_SUSPEND_MASK))
	{
		DMA_LOG("dmacInterrupt %x", dma);
		mask |= 0x800u;
	}
	return mask;
}

PCSX2_FORCE_INLINE void cpuEventTest_Shared()
{
	eeEventTestIsActive = true;
	cpuRegs.nextEventCycle = cpuRegs.cycle + eeWaitCycles;
	cpuRegs.lastEventCycle = cpuRegs.cycle;
	// ---- INTC / DMAC (CPU-level Exceptions) -----------------
	// Done first because exceptions raised during event tests need to be postponed a few
	// cycles (fixes Grandia II [PAL], which does a spin loop on a vsync and expects to
	// be able to read the value before the exception handler clears it).

	const u32 mask = PendingCpuInterrupts();
	if (cpuIntsEnabled(mask))
	{
		cpuException(mask, cpuRegs.branch);
	}

	// ---- IOP -------------
	// * It's important to run a iopEventTest before calling ExecuteBlock. This
	//   is because the IOP does not always perform branch tests before returning
	//   (during the prev branch) and also so it can act on the state the EE has
	//   given it before executing any code.
	//
	// * The IOP cannot always be run.  If we run IOP code every time through the
	//   cpuEventTest, the IOP generally starts to run way ahead of the EE.

	// It's also important to sync up the IOP before updating the timers, since gates will depend on starting/stopping in the right place!
	EEsCycle += cpuRegs.cycle - EEoCycle;
	EEoCycle = cpuRegs.cycle;

	if (EEsCycle > 0)
	{
		iopEventAction = true;
	}

	if (iopEventAction)
	{
		//if( EEsCycle < -450 )
		//	Console.WriteLn( " IOP ahead by: %d cycles", -EEsCycle );

		EEsCycle = psxCpu->ExecuteBlock(EEsCycle);

		iopEventAction = false;
	}

	iopEventTest();

	if (cpuTestCycle(nextStartCounter, nextDeltaCounter))
	{
		rcntUpdate();
		cpuTestPERF();
	}

	cpuTestTIMR();

	// ---- Interrupts -------------
	// These are basically just DMAC-related events, which also piggy-back the same bits as
	// the PS2's own DMA channel IRQs and IRQ Masks.

	if (cpuRegs.interrupt)
	{
		// This is a BIOS hack because the coding in the BIOS is terrible but the bug is masked by Data Cache
		// where a DMA buffer is overwritten without waiting for the transfer to end, which causes the fonts to get all messed up
		// so to fix it, we run all the DMA's instantly when in the BIOS.
		// cpuTestInterrupts already checks DMA enable, suspension and pending stalls.
		if (CHECK_INSTANTDMAHACK && (cpuRegs.interrupt & DMA_COMPLETION_MASK))
		{
			while (cpuTestInterrupts())
			{
				;
			}
		}
		else
		{
			cpuTestInterrupts();
		}
	}

	// ---- VU Sync -------------
	// We're in a EventTest.  All dynarec registers are flushed
	// so there is no need to freeze registers here.
	SyncActiveVectorUnits();
	ScheduleIopEvent();

	// Apply vsync and other counter nextCycles
	cpuSetNextEvent(nextStartCounter, nextDeltaCounter);

	eeEventTestIsActive = false;
}

PCSX2_RELEASE_INLINE void cpuTestINTCInts()
{
	// Check the COP0's Status register for general interrupt disables, and the 0x400
	// bit (which is INTC master toggle).
	if (!cpuIntsEnabled(0x400))
	{
		return;
	}

	if ((psHu32(INTC_STAT) & psHu32(INTC_MASK)) == 0)
	{
		return;
	}

	cpuSetNextEventDelta(4);
	if (eeEventTestIsActive && (psxRegs.iopCycleEE > 0))
	{
		psxRegs.iopBreak += psxRegs.iopCycleEE; // record the number of cycles the IOP didn't run.
		psxRegs.iopCycleEE = 0;
	}
}

PCSX2_FORCE_INLINE void cpuTestDMACInts()
{
	// Check the COP0's Status register for general interrupt disables, and the 0x800
	// bit (which is the DMAC master toggle).
	if (!cpuIntsEnabled(0x800))
	{
		return;
	}

	if (!PendingDmaInterrupts())
	{
		return;
	}

	cpuSetNextEventDelta(4);
	if (eeEventTestIsActive && (psxRegs.iopCycleEE > 0))
	{
		psxRegs.iopBreak += psxRegs.iopCycleEE; // record the number of cycles the IOP didn't run.
		psxRegs.iopCycleEE = 0;
	}
}

PCSX2_FORCE_INLINE void cpuTestTIMRInts()
{
	if ((cpuRegs.CP0.n.Status.val & 0x10007) == 0x10001)
	{
		cpuTestPERF();
		cpuTestTIMR();
	}
}

PCSX2_FORCE_INLINE void cpuTestHwInts()
{
	cpuTestINTCInts();
	cpuTestDMACInts();
	cpuTestTIMRInts();
}

PCSX2_FORCE_INLINE void CPU_SET_DMASTALL(EE_EventType n, bool set)
{
	if (set)
	{
		cpuRegs.dmastall |= 1 << n;
	}
	else
	{
		cpuRegs.dmastall &= ~(1 << n);
	}
}

PCSX2_FORCE_INLINE void CPU_INT(EE_EventType n, s32 ecycle)
{
	// If it's retunning too quick, just rerun the DMA, there's no point in running the EE for < 4 cycles.
	// This causes a huge uplift in performance for ONI FMV's.
	if (ecycle < 4 && !(cpuRegs.dmastall & (1 << n)) && eeRunInterruptScan != INT_NOT_RUNNING)
	{
		// A doubled graphics bus can bring a deferred transfer under this threshold.
		// Keep its positive delay so it cannot retire in the same interrupt scan.
		const bool timed_graphics = ecycle > 0 && EmuConfig.Speedhacks.FastGraphicsDMA &&
		                            (n == DMAC_VIF1 || n == DMAC_GIF || n == DMAC_MFIFO_VIF || n == DMAC_MFIFO_GIF);
		if (!timed_graphics)
		{
			eeRunInterruptScan = INT_REQ_LOOP;
			cpuRegs.interrupt |= 1 << n;
			cpuRegs.sCycle[n] = cpuRegs.cycle;
			cpuRegs.eCycle[n] = 0;
			return;
		}
	}

	// EE events happen 8 cycles in the future instead of whatever was requested.
	// This can be used on games with PATH3 masking issues for example, or when
	// some FMV look bad.
	if (CHECK_EETIMINGHACK && n < VIF_VU0_FINISH)
	{
		ecycle = 8;
	}

	cpuRegs.interrupt |= 1 << n;
	cpuRegs.sCycle[n] = cpuRegs.cycle;
	cpuRegs.eCycle[n] = ecycle;

	// Interrupt is happening soon: make sure both EE and IOP are aware.

	if (ecycle <= 28 && psxRegs.iopCycleEE > 0)
	{
		// If running in the IOP, force it to break immediately into the EE.
		// the EE's branch test is due to run.

		psxRegs.iopBreak += psxRegs.iopCycleEE; // record the number of cycles the IOP didn't run.
		psxRegs.iopCycleEE = 0;
	}

	cpuSetNextEventDelta(cpuRegs.eCycle[n]);
}

// Count arguments, save their starting locations, and replace the space separators with null terminators so they're separate strings
int ParseArgumentString(u32 arg_block)
{
	if (!arg_block)
	{
		return 0;
	}

	int argc = 0;
	bool wasSpace = true; // status of last char. scanned
	const int args_len = strlen((char*)PSM(arg_block));
	for (int i = 0; i < args_len; i++)
	{
		const char curchar = *(char*)PSM(arg_block + i);
		if (curchar == '\0')
		{
			break; // should never reach this
		}

		const bool isSpace = (curchar == ' ');
		if (isSpace)
		{
			memset(PSM(arg_block + i), 0, 1);
		}
		else if (wasSpace) // then we're at a new arg
		{
			if (argc < kMaxArgs)
			{
				g_argPtrs[argc] = arg_block + i;
				argc++;
			}
			else
			{
				Console.WriteLn("ParseArgumentString: Discarded additional arguments beyond the maximum of %d.", kMaxArgs);
				break;
			}
		}
		wasSpace = isSpace;
	}
#if DEBUG_LAUNCHARG
	// Check our args block
	Console.WriteLn("ParseArgumentString: Saving these strings:");
	for (int a = 0; a < argc; a++)
	{
		Console.WriteLn("%p -> '%s'.", g_argPtrs[a], (char*)PSM(g_argPtrs[a]));
	}
#endif
	return argc;
}

// Called from recompilers; define is mandatory.
void eeloadHook()
{
	std::string elfname;
	int argc = cpuRegs.GPR.n.a0.SD[0];
	if (argc) // calls to EELOAD *after* the first one during the startup process will come here
	{
#if DEBUG_LAUNCHARG
		Console.WriteLn("eeloadHook: EELOAD was called with %d arguments according to $a0 and %d according to vargs block:",
			argc, memRead32(cpuRegs.GPR.n.a1.UD[0] - 4));
		for (int a = 0; a < argc; a++)
		{
			Console.WriteLn("argv[%d]: %p -> %p -> '%s'", a, cpuRegs.GPR.n.a1.UL[0] + (a * 4),
				memRead32(cpuRegs.GPR.n.a1.UD[0] + (a * 4)), (char*)PSM(memRead32(cpuRegs.GPR.n.a1.UD[0] + (a * 4))));
		}
#endif
		if (argc > 1)
		{
			elfname = (char*)PSM(memRead32(cpuRegs.GPR.n.a1.UD[0] + 4)); // argv[1] in OSDSYS's invocation "EELOAD <game ELF>"
		}

		// This code fires if the user chooses "full boot". First the Sony Computer Entertainment screen appears. This is the result
		// of an EELOAD call that does not want to accept launch arguments (but we patch it to do so in eeloadHook2() in fast boot
		// mode). Then EELOAD is called with the argument "rom0:PS2LOGO". At this point, we do not need any additional tricks
		// because EELOAD is now ready to accept launch arguments. So in full-boot mode, we simply wait for PS2LOGO to be called,
		// then we add the desired launch arguments. PS2LOGO passes those on to the game itself as it calls EELOAD a third time.
		if (!EmuConfig.CurrentGameArgs.empty() && elfname == "rom0:PS2LOGO")
		{
			const char* argString = EmuConfig.CurrentGameArgs.c_str();
			Console.WriteLn("eeloadHook: Supplying launch argument(s) '%s' to module '%s'...", argString, elfname.c_str());

			// Join all arguments by space characters so they can be processed as one string by ParseArgumentString(), then add the
			// user's launch arguments onto the end
			u32 arg_ptr = 0;
			int arg_len = 0;
			for (int a = 0; a < argc; a++)
			{
				arg_ptr = memRead32(cpuRegs.GPR.n.a1.UD[0] + (a * 4));
				arg_len = strlen((char*)PSM(arg_ptr));
				memset(PSM(arg_ptr + arg_len), 0x20, 1);
			}
			strcpy((char*)PSM(arg_ptr + arg_len + 1), EmuConfig.CurrentGameArgs.c_str());
			const u32 first_arg_ptr = memRead32(cpuRegs.GPR.n.a1.UD[0]);
#if DEBUG_LAUNCHARG
			Console.WriteLn("eeloadHook: arg block is '%s'.", (char*)PSM(first_arg_ptr));
#endif
			argc = ParseArgumentString(first_arg_ptr);

			// Write pointer to next slot in $a1
			for (int a = 0; a < argc; a++)
			{
				memWrite32(cpuRegs.GPR.n.a1.UD[0] + (a * 4), g_argPtrs[a]);
			}
			cpuRegs.GPR.n.a0.SD[0] = argc;
#if DEBUG_LAUNCHARG
			// Check our work
			Console.WriteLn("eeloadHook: New arguments are:");
			for (int a = 0; a < argc; a++)
			{
				Console.WriteLn("argv[%d]: %p -> '%s'", a, memRead32(cpuRegs.GPR.n.a1.UD[0] + (a * 4)),
					(char*)PSM(memRead32(cpuRegs.GPR.n.a1.UD[0] + (a * 4))));
			}
#endif
		}
		// else it's presumed that the invocation is "EELOAD <game ELF> <<launch args>>", coming from PS2LOGO, and we needn't do
		// anything more
	}
#if DEBUG_LAUNCHARG
	// This code fires in full/fast boot mode when EELOAD is called the first/only time. When EELOAD is not given any arguments,
	// it calls rom0:OSDSYS by default, which displays the Sony Computer Entertainment screen. OSDSYS then calls "EELOAD
	// rom0:PS2LOGO" and we end up above.
	else
	{
		Console.WriteLn("eeloadHook: EELOAD was called with no arguments.");
	}
#endif

	// If "fast boot" was chosen, then on EELOAD's first call we won't yet know what the game's ELF is. Find the name and write it
	// into EELOAD's memory.
	if (VMManager::Internal::IsFastBootInProgress() && elfname.empty())
	{
		const std::string& elf_override = VMManager::Internal::GetELFOverride();
		if (!elf_override.empty())
		{
			// The host: root should be directory containg the elf, so get only the filename part
			elfname = fmt::format("host:{}", Path::GetFileName(elf_override));
		}
		else
		{
			CDVDDiscType disc_type;
			std::string disc_elf;
			cdvdGetDiscInfo(nullptr, &disc_elf, nullptr, nullptr, nullptr, &disc_type);
			if (disc_type == CDVDDiscType::PS2Disc)
			{
				// only allow fast boot for PS2 games
				elfname = std::move(disc_elf);
			}
			else
			{
				Console.Warning(fmt::format("Not allowing fast boot for non-PS2 ELF {}", disc_elf));
			}
		}

		// When fast-booting, we insert the game's ELF name into EELOAD so that the game is called instead of the default call of
		// "rom0:OSDSYS"; any launch arguments supplied by the user will be inserted into EELOAD later by eeloadHook2()
		if (!elfname.empty())
		{
			// Find and save location of default/fallback call "rom0:OSDSYS"; to be used later by eeloadHook2()
			for (g_osdsys_str = EELOAD_START; g_osdsys_str < EELOAD_START + EELOAD_SIZE; g_osdsys_str += 8) // strings are 64-bit aligned
			{
				if (!strcmp((char*)PSM(g_osdsys_str), "rom0:OSDSYS"))
				{
					// Overwrite OSDSYS with game's ELF name
					strcpy((char*)PSM(g_osdsys_str), elfname.c_str());
					break;
				}
			}
		}
		else
		{
			// Stop fast forwarding if we're doing that for boot.
			VMManager::Internal::DisableFastBoot();
			AllowParams1 = true;
			AllowParams2 = true;
		}
	}

	VMManager::Internal::ELFLoadingOnCPUThread(std::move(elfname));

	if (CHECK_EXTRAMEM)
	{
		// Map extra memory.
		vtlb_VMap(Ps2MemSize::MainRam, Ps2MemSize::MainRam, Ps2MemSize::ExtraRam);

		// Map RAM mirrors for extra memory.
		vtlb_VMap(0x20000000 | Ps2MemSize::MainRam, Ps2MemSize::MainRam, Ps2MemSize::ExtraRam);
		vtlb_VMap(0x30000000 | Ps2MemSize::MainRam, Ps2MemSize::MainRam, Ps2MemSize::ExtraRam);
	}
}

// Called from recompilers; define is mandatory.
// Only called if g_SkipBiosHack is true
void eeloadHook2()
{
	if (EmuConfig.CurrentGameArgs.empty())
	{
		return;
	}

	if (!g_osdsys_str)
	{
		Console.WriteLn("eeloadHook2: Called before \"rom0:OSDSYS\" was found by eeloadHook()!");
		return;
	}

	const char* argString = EmuConfig.CurrentGameArgs.c_str();
	Console.WriteLn("eeloadHook2: Supplying launch argument(s) '%s' to ELF '%s'.", argString, (char*)PSM(g_osdsys_str));

	// Add args string after game's ELF name that was written over "rom0:OSDSYS" by eeloadHook(). In between the ELF name and args
	// string we insert a space character so that ParseArgumentString() has one continuous string to process.
	const int game_len = strlen((char*)PSM(g_osdsys_str));
	memset(PSM(g_osdsys_str + game_len), 0x20, 1);
	strcpy((char*)PSM(g_osdsys_str + game_len + 1), EmuConfig.CurrentGameArgs.c_str());
#if DEBUG_LAUNCHARG
	Console.WriteLn("eeloadHook2: arg block is '%s'.", (char*)PSM(g_osdsys_str));
#endif
	const int argc = ParseArgumentString(g_osdsys_str);

	// Back up 4 bytes from start of args block for every arg + 4 bytes for start of argv pointer block, write pointers
	const uptr block_start = g_osdsys_str - (argc * 4);
	for (int a = 0; a < argc; a++)
	{
#if DEBUG_LAUNCHARG
		Console.WriteLn("eeloadHook2: Writing address %p to location %p.", g_argPtrs[a], block_start + (a * 4));
#endif
		memWrite32(block_start + (a * 4), g_argPtrs[a]);
	}

	// Save argc and argv as incoming arguments for EELOAD function which calls ExecPS2()
#if DEBUG_LAUNCHARG
	Console.WriteLn("eeloadHook2: Saving %d and %p in $a0 and $a1.", argc, block_start);
#endif
	cpuRegs.GPR.n.a0.SD[0] = argc;
	cpuRegs.GPR.n.a1.UD[0] = block_start;
}

inline bool isBranchOrJump(u32 addr)
{
	const u32 op = memRead32(addr);
	const OPCODE& opcode = GetInstruction(op);

	// Return false for eret & syscall as they are branch type in pcsx2 debugging tools,
	// but shouldn't have delay slot in isBreakpointNeeded/isMemcheckNeeded.
	if ((opcode.flags == (IS_BRANCH | BRANCHTYPE_SYSCALL)) || (opcode.flags == (IS_BRANCH | BRANCHTYPE_ERET)))
	{
		return false;
	}

	return (opcode.flags & IS_BRANCH) != 0;
}

// The next two functions return 0 if no breakpoint is needed,
// 1 if it's needed on the current pc, 2 if it's needed in the delay slot
// 3 if needed in both

int isBreakpointNeeded(u32 addr)
{
	int bpFlags = 0;
	if (CBreakPoints::IsAddressBreakPoint(BREAKPOINT_EE, addr))
	{
		bpFlags += 1;
	}

	// there may be a breakpoint in the delay slot
	if (isBranchOrJump(addr) && CBreakPoints::IsAddressBreakPoint(BREAKPOINT_EE, addr + 4))
	{
		bpFlags += 2;
	}

	return bpFlags;
}

int isMemcheckNeeded(u32 pc)
{
	if (CBreakPoints::GetNumMemchecks() == 0)
	{
		return 0;
	}

	u32 addr = pc;
	if (isBranchOrJump(addr))
	{
		addr += 4;
	}

	const u32 op = memRead32(addr);
	const OPCODE& opcode = GetInstruction(op);

	if (opcode.flags & IS_MEMORY)
	{
		return addr == pc ? 1 : 2;
	}

	return 0;
}
