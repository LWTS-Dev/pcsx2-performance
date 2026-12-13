// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "R3000A.h"
#include "Common.h"

#include "SIO/Sio0.h"
#include "Sif.h"
#include "DebugTools/Breakpoints.h"
#include "R5900OpcodeTables.h"
#include "IopCounters.h"
#include "IopBios.h"
#include "IopHw.h"
#include "IopDma.h"
#include "CDVD/Ps1CD.h"
#include "CDVD/CDVD.h"

#include <bit>

using namespace R3000A;

R3000Acpu* psxCpu;

// used for constant propagation
u32 g_psxConstRegs[32];
u32 g_psxHasConstReg, g_psxFlushedConstReg;

// Used to signal to the EE when important actions that need IOP-attention have
// happened (hsyncs, vsyncs, IOP exceptions, etc).  IOP runs code whenever this
// is true, even if it's already running ahead a bit.
bool iopEventAction = false;

static constexpr uint iopWaitCycles = 384; // Keep inline with EE wait cycle max.

bool iopEventTestIsActive = false;

alignas(16) psxRegisters psxRegs;
u32 iopClockPhase = 0;

void psxReset()
{
	iopClockPhase = 0;
	std::memset(&psxRegs, 0, sizeof(psxRegs));

	psxRegs.pc = 0xbfc00000; // Start in bootstrap
	psxRegs.CP0.n.Status = 0x00400000; // BEV = 1
	psxRegs.CP0.n.PRid = 0x0000001f; // PRevID = Revision ID, same as the IOP R3000A

	psxRegs.iopBreak = 0;
	psxRegs.iopCycleEE = -1;
	psxRegs.iopCycleEECarry = 0;
	psxRegs.iopNextEventCycle = psxRegs.cycle + 4;

	psxHwReset();
	PSXCLK = 36864000;
	ioman::reset();
	psxBiosReset();
}

void psxShutdown()
{
	//psxCpu->Shutdown();
}

void psxException(u32 code, u32 bd)
{
	//	PSXCPU_LOG("psxException %x: %x, %x", code, psxHu32(0x1070), psxHu32(0x1074));
	//Console.WriteLn("!! psxException %x: %x, %x", code, psxHu32(0x1070), psxHu32(0x1074));
	// BD describes this exception only. Preserve the pending IRQ bits.
	psxRegs.CP0.n.Cause = (psxRegs.CP0.n.Cause & ~0x8000007fu) | code;

	// Set the EPC & PC
	if (bd)
	{
		PSXCPU_LOG("bd set");
		psxRegs.CP0.n.Cause |= 0x80000000;
		psxRegs.CP0.n.EPC = (psxRegs.pc - 4);
	}
	else
		psxRegs.CP0.n.EPC = (psxRegs.pc);

	if (psxRegs.CP0.n.Status & 0x400000)
		psxRegs.pc = 0xbfc00180;
	else
		psxRegs.pc = 0x80000080;

	// Set the Status
	psxRegs.CP0.n.Status = (psxRegs.CP0.n.Status & ~0x3f) |
	                       ((psxRegs.CP0.n.Status & 0xf) << 2);

	/*if ((((PSXMu32(psxRegs.CP0.n.EPC) >> 24) & 0xfe) == 0x4a)) {
		// "hokuto no ken" / "Crash Bandicot 2" ... fix
		PSXMu32(psxRegs.CP0.n.EPC)&= ~0x02000000;
	}*/

	/*if (psxRegs.CP0.n.Cause == 0x400 && (!(psxHu32(0x1450) & 0x8))) {
		hwIntcIrq(INTC_SBUS);
	}*/
}

PCSX2_FORCE_INLINE void psxSetNextBranch(u64 startCycle, s32 delta)
{
	// typecast the conditional to signed so that things don't blow up
	// if startCycle is greater than our next branch cycle.

	if ((int)(psxRegs.iopNextEventCycle - startCycle) > delta)
		psxRegs.iopNextEventCycle = startCycle + delta;
}

PCSX2_FORCE_INLINE void psxSetNextBranchDelta(s32 delta)
{
	psxSetNextBranch(psxRegs.cycle, delta);
}

PCSX2_FORCE_INLINE int psxTestCycle(u64 startCycle, s32 delta)
{
	// typecast the conditional to signed so that things don't explode
	// if the startCycle is ahead of our current cpu cycle.

	return (int)(psxRegs.cycle - startCycle) >= delta;
}

PCSX2_FORCE_INLINE int psxRemainingCycles(IopEventId n)
{
	if (!(psxRegs.interrupt & (1u << n)))
	{
		return 0;
	}
	if (psxRegs.eCycle[n] <= 0)
	{
		return 0;
	}

	// A pending sector may already be due before its callback is dispatched.
	const u64 elapsed = psxRegs.cycle - psxRegs.sCycle[n];
	return elapsed < static_cast<u32>(psxRegs.eCycle[n]) ? psxRegs.eCycle[n] - static_cast<s32>(elapsed) : 0;
}

PCSX2_FORCE_INLINE void PSX_INT(IopEventId n, s32 ecycle)
{
	// 19 is CDVD read int, it's supposed to be high.
	//if (ecycle > 8192 && n != 19)
	//	DevCon.Warning( "IOP cycles high: %d, n %d", ecycle, n );

	psxRegs.interrupt |= 1 << n;

	psxRegs.sCycle[n] = psxRegs.cycle;
	psxRegs.eCycle[n] = ecycle;

	psxSetNextBranchDelta(ecycle);
	// Match psxSetNextBranch's signed cycle comparison. An overdue branch
	// must not wrap into a large positive delay before clock conversion.
	const s32 cycles = static_cast<s32>(psxRegs.iopNextEventCycle - psxRegs.cycle);
	s64 eeCycles = static_cast<s64>(cycles) * 8;
	if (PSXCLK != PS2CLK / 8u)
	{
		const float ratio = static_cast<float>(PS2CLK) / static_cast<float>(PSXCLK);
		eeCycles = static_cast<s64>(static_cast<float>(cycles) * ratio);
	}
	const s64 remaining = eeCycles - psxRegs.iopCycleEE;
	if (remaining > 0 && remaining < INT32_MAX)
	{
		cpuSetNextEventDelta(static_cast<s32>(remaining));
	}
}

static PCSX2_FORCE_INLINE void IopTestEvent(IopEventId n, void (*callback)())
{
	if (!(psxRegs.interrupt & (1 << n)))
		return;

	if (psxTestCycle(psxRegs.sCycle[n], psxRegs.eCycle[n]))
	{
		psxRegs.interrupt &= ~(1 << n);
		callback();
	}
	else
		psxSetNextBranch(psxRegs.sCycle[n], psxRegs.eCycle[n]);
}

static PCSX2_FORCE_INLINE void Sio0TestEvent(IopEventId n)
{
	if (!(psxRegs.interrupt & (1 << n)))
	{
		return;
	}

	if (psxTestCycle(psxRegs.sCycle[n], psxRegs.eCycle[n]))
	{
		psxRegs.interrupt &= ~(1 << n);
		g_Sio0.Interrupt(Sio0Interrupt::TEST_EVENT);
	}
	else
	{
		psxSetNextBranch(psxRegs.sCycle[n], psxRegs.eCycle[n]);
	}
}

static PCSX2_FORCE_INLINE bool ScheduleFutureIopEvents(u32 events)
{
	// A pending disc or peripheral event often spans many IOP slices.
	// Keep the ordered dispatch below for due events, as callbacks can
	// schedule or cancel other interrupts in the same pass.
	constexpr u32 disc_pair = (1u << IopEvt_CdvdSectorReady) | (1u << IopEvt_CdvdRead);
	if (events == disc_pair)
	{
		// A sector can become ready well before its DMA read. Preserve
		// ready-before-read ordering, including cancellation by the callback.
		const u64 ready = psxRegs.sCycle[IopEvt_CdvdSectorReady];
		const s32 ready_delay = psxRegs.eCycle[IopEvt_CdvdSectorReady];
		const u64 read = psxRegs.sCycle[IopEvt_CdvdRead];
		const s32 read_delay = psxRegs.eCycle[IopEvt_CdvdRead];
		const bool pending = !psxTestCycle(ready, ready_delay) && !psxTestCycle(read, read_delay);
		if (pending)
		{
			psxSetNextBranch(ready, ready_delay);
			psxSetNextBranch(read, read_delay);
			return true;
		}
		return false;
	}
	if (std::has_single_bit(events) && events <= (1u << IopEvt_USB))
	{
		const u32 index = std::countr_zero(events);
		const u64 start = psxRegs.sCycle[index];
		const s32 delay = psxRegs.eCycle[index];
		if (!psxTestCycle(start, delay))
		{
			psxSetNextBranch(start, delay);
			return true;
		}
	}
	return false;
}

static PCSX2_FORCE_INLINE void DispatchIopEvents()
{
	const u32 events = psxRegs.interrupt;
	if (ScheduleFutureIopEvents(events))
	{
		return;
	}

	iopEventTestIsActive = true;
	constexpr u32 interfaces = (1u << IopEvt_SIF0) | (1u << IopEvt_SIF1) | (1u << IopEvt_SIF2) | (1u << IopEvt_SIO);
	if (events & interfaces)
	{
		IopTestEvent(IopEvt_SIF0, sif0Interrupt);
		IopTestEvent(IopEvt_SIF1, sif1Interrupt);
		IopTestEvent(IopEvt_SIF2, sif2Interrupt);
		Sio0TestEvent(IopEvt_SIO);
	}
	IopTestEvent(IopEvt_CdvdSectorReady, cdvdSectorReady);
	IopTestEvent(IopEvt_CdvdRead, cdvdReadInterrupt);

	// Profile-guided Optimization (sorta)
	// The following ints are rarely called.  Encasing them in a conditional
	// as follows helps speed up most games.

	if (psxRegs.interrupt & ((1 << IopEvt_Cdvd) | (1 << IopEvt_Dma11) | (1 << IopEvt_Dma12) | (1 << IopEvt_Cdrom) | (1 << IopEvt_CdromRead) | (1 << IopEvt_DEV9) | (1 << IopEvt_USB)))
	{
		IopTestEvent(IopEvt_Cdvd, cdvdActionInterrupt);
		IopTestEvent(IopEvt_Dma11, psxDMA11Interrupt); // SIO2
		IopTestEvent(IopEvt_Dma12, psxDMA12Interrupt); // SIO2
		IopTestEvent(IopEvt_Cdrom, cdrInterrupt);
		IopTestEvent(IopEvt_CdromRead, cdrReadInterrupt);
		IopTestEvent(IopEvt_DEV9, dev9Interrupt);
		IopTestEvent(IopEvt_USB, usbInterrupt);
	}
	iopEventTestIsActive = false;
}

PCSX2_RELEASE_INLINE void iopEventTest()
{
	psxRegs.iopNextEventCycle = psxRegs.cycle + iopWaitCycles;

	if (psxTestCycle(psxNextStartCounter, psxNextDeltaCounter))
	{
		psxRcntUpdate();
		iopEventAction = true;
	}
	else
	{
		// start the next branch at the next counter event by default
		// the interrupt code below will assign nearer branches if needed.
		if (psxNextDeltaCounter < static_cast<s32>(psxRegs.iopNextEventCycle - psxNextStartCounter))
			psxRegs.iopNextEventCycle = psxNextStartCounter + psxNextDeltaCounter;
	}

	if (psxRegs.interrupt)
	{
		DispatchIopEvents();
	}

	// The interrupt controller drives IP2. A higher enabled interrupt
	// mask cannot substitute for IM2 or for the current interrupt enable.
	constexpr u32 controller_enable = 0x401u;
	if ((psxRegs.CP0.n.Status & controller_enable) != controller_enable)
	{
		return;
	}
	if (psxHu32(HW_ICTRL) == 0)
	{
		return;
	}
	const u32 pending = psxHu32(HW_ISTAT);
	const u32 enabled = psxHu32(HW_IMASK);
	if (pending & enabled)
	{
		PSXCPU_LOG("Interrupt: %x  %x", pending, enabled);
		psxException(0, 0);
		iopEventAction = true;
	}
}

void iopTestIntc()
{
	if (psxHu32(HW_ICTRL) == 0)
		return;
	if ((psxHu32(HW_ISTAT) & psxHu32(HW_IMASK)) == 0)
		return;

	if (!eeEventTestIsActive)
	{
		// An iop exception has occurred while the EE is running code.
		// Inform the EE to branch so the IOP can handle it promptly:

		cpuSetNextEventDelta(16);
		iopEventAction = true;
		//Console.Error( "** IOP Needs an EE EventText, kthx **  %d", iopCycleEE );

		// Note: No need to set the iop's branch delta here, since the EE
		// will run an IOP branch test regardless.
	}
	else if (!iopEventTestIsActive)
		psxSetNextBranchDelta(2);
}

inline bool psxIsBranchOrJump(u32 addr)
{
	u32 op = iopMemRead32(addr);
	const R5900::OPCODE& opcode = R5900::GetInstruction(op);

	return (opcode.flags & IS_BRANCH) != 0;
}

// The next two functions return 0 if no breakpoint is needed,
// 1 if it's needed on the current pc, 2 if it's needed in the delay slot
// 3 if needed in both

int psxIsBreakpointNeeded(u32 addr)
{
	int bpFlags = 0;
	if (CBreakPoints::IsAddressBreakPoint(BREAKPOINT_IOP, addr))
		bpFlags += 1;

	// there may be a breakpoint in the delay slot
	if (psxIsBranchOrJump(addr) && CBreakPoints::IsAddressBreakPoint(BREAKPOINT_IOP, addr + 4))
		bpFlags += 2;

	return bpFlags;
}

int psxIsMemcheckNeeded(u32 pc)
{
	if (CBreakPoints::GetNumMemchecks() == 0)
		return 0;

	u32 addr = pc;
	if (psxIsBranchOrJump(addr))
		addr += 4;

	u32 op = iopMemRead32(addr);
	const R5900::OPCODE& opcode = R5900::GetInstruction(op);

	if (opcode.flags & IS_MEMORY)
		return addr == pc ? 1 : 2;

	return 0;
}
