// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "Common.h"

#include "Gif_Unit.h"
#include "Vif_Dma.h"
#include "MTVU.h"

Gif_Unit gifUnit;

static u64 ReadGifPayload(const u8* packet)
{
	u64 value;
	std::memcpy(&value, packet, sizeof(value));
	return value;
}

static void SetGifDownloadSize()
{
	// The low three format bits select the transfer depth. Keep the
	// 32-bit fallback for uninitialized or unsupported source formats.
	static constexpr u8 depths[] = {32, 24, 16, 8, 4, 32, 32, 32};
	const u32 index = vif1.BITBLTBUF.SPSM & 7u;
	if (index > 4) [[unlikely]]
	{
		Console.Error("Illegal format for GS download: SPSM=0%02o", vif1.BITBLTBUF.SPSM);
	}
	const u32 pixels = static_cast<u32>(vif1.TRXREG.RRW) * static_cast<u32>(vif1.TRXREG.RRH);
	vif1.GSLastDownloadSize = (pixels * depths[index]) >> 7;
}

// Returns true on stalling SIGNAL
bool Gif_HandlerAD(u8* pMem, u8 reg)
{
	const u64 payload = ReadGifPayload(pMem);
	const u32 value = static_cast<u32>(payload);
	const u32 mask = static_cast<u32>(payload >> 32);
	const u32 transfer_index = static_cast<u32>(reg) - GIF_A_D_REG_BITBLTBUF;
	if (transfer_index <= GIF_A_D_REG_TRXREG - GIF_A_D_REG_BITBLTBUF)
	{
		vif1.transfer_registers[transfer_index] = payload;
		return false;
	}
	if (reg == GIF_A_D_REG_TRXDIR)
	{
		if ((value & 3u) == 1u)
		{
			SetGifDownloadSize();
		}
		return false;
	}
	if (reg == GIF_A_D_REG_SIGNAL)
	{ // SIGNAL
		if (CSRreg.SIGNAL)
		{ // Time to ignore all subsequent drawing operations.
			GUNIT_WARN(Color_Orange, "GIF Handler - Stalling SIGNAL");
			if (!gifUnit.gsSIGNAL.queued)
			{
				gifUnit.gsSIGNAL.queued = true;
				gifUnit.gsSIGNAL.data[0] = value;
				gifUnit.gsSIGNAL.data[1] = mask;
				return true; // Stalling SIGNAL
			}
		}
		else
		{
			GUNIT_WARN("GIF Handler - SIGNAL");
			GSSIGLBLID.SIGID = (GSSIGLBLID.SIGID & ~mask) | (value & mask);
			if (!GSIMR.SIGMSK)
			{
				gsIrq();
			}
			CSRreg.SIGNAL = true;
		}
		return false;
	}
	if (reg == GIF_A_D_REG_FINISH)
	{ // FINISH
		GUNIT_WARN("GIF Handler - FINISH");
		gifUnit.gsFINISH.gsFINISHFired = false;
		gifUnit.gsFINISH.gsFINISHPending = true;
		return false;
	}
	if (reg == GIF_A_D_REG_LABEL)
	{ // LABEL
		GUNIT_WARN("GIF Handler - LABEL");
		GSSIGLBLID.LBLID = (GSSIGLBLID.LBLID & ~mask) | (value & mask);
	}
	return false;
}

void Gif_HandlerAD_MTVU(u8* pMem, u8 reg)
{
	// The EE consumes these flags in VU_Thread::ProcessInterrupts.
	if (reg == GIF_A_D_REG_SIGNAL)
	{ // SIGNAL
		GUNIT_WARN("GIF Handler - SIGNAL");
		if (vu1Thread.mtvuInterrupts.load(std::memory_order_acquire) & VU_Thread::InterruptFlagSignal)
		{
			Console.Error("GIF Handler MTVU - Double SIGNAL Not Handled");
		}
		vu1Thread.gsSignal.store(ReadGifPayload(pMem), std::memory_order_relaxed);
		vu1Thread.mtvuInterrupts.fetch_or(VU_Thread::InterruptFlagSignal, std::memory_order_release);
		return;
	}
	if (reg == GIF_A_D_REG_FINISH)
	{ // FINISH
		GUNIT_WARN("GIF Handler - FINISH");
		u32 old = vu1Thread.mtvuInterrupts.fetch_or(VU_Thread::InterruptFlagFinish, std::memory_order_relaxed);
		if (old & VU_Thread::InterruptFlagFinish)
		{
			Console.Error("GIF Handler MTVU - Double FINISH Not Handled");
		}
		return;
	}
	if (reg == GIF_A_D_REG_LABEL)
	{ // LABEL
		GUNIT_WARN("GIF Handler - LABEL");
		// It's okay to coalesce label updates
		const u64 payload = ReadGifPayload(pMem);
		const u32 mask = static_cast<u32>(payload >> 32);
		if (!mask)
		{
			return;
		}
		// A full mask supersedes all pending bits. Retry partial updates
		// only if the EE consumed the previous value concurrently.
		if (mask == 0xffffffffu)
		{
			vu1Thread.gsLabel.store(payload, std::memory_order_relaxed);
		}
		else
		{
			const u64 bits = (static_cast<u64>(mask) << 32) | (static_cast<u32>(payload) & mask);
			u64 previous = vu1Thread.gsLabel.load(std::memory_order_relaxed);
			u64 combined;
			do
			{
				combined = (previous & ~static_cast<u64>(mask)) | bits;
			} while (!vu1Thread.gsLabel.compare_exchange_weak(previous, combined, std::memory_order_relaxed));
		}
		vu1Thread.mtvuInterrupts.fetch_or(VU_Thread::InterruptFlagLabel, std::memory_order_release);
		return;
	}
	if (reg >= 0x63 && reg != 0x7f)
	{
		DevCon.Warning("GIF Handler Debug - Write to unknown register! [reg=%x]", reg);
	}
}

// Returns true if pcsx2 needed to process the packet...
bool Gif_HandlerAD_Debug(u8* pMem)
{
	const u8 reg = pMem[8] & 0x7f;
	if (reg == 0x50)
	{
		Console.Error("GIF Handler Debug - BITBLTBUF");
		return 1;
	}
	if (reg == 0x52)
	{
		Console.Error("GIF Handler Debug - TRXREG");
		return 1;
	}
	if (reg == 0x53)
	{
		Console.Error("GIF Handler Debug - TRXDIR");
		return 1;
	}
	if (reg == 0x60)
	{
		Console.Error("GIF Handler Debug - SIGNAL");
		return 1;
	}
	if (reg == 0x61)
	{
		Console.Error("GIF Handler Debug - FINISH");
		return 1;
	}
	if (reg == 0x62)
	{
		Console.Error("GIF Handler Debug - LABEL");
		return 1;
	}
	if (reg >= 0x63 && reg != 0x7f)
	{
		DevCon.Warning("GIF Handler Debug - Write to unknown register! [reg=%x]", reg);
	}
	return 0;
}

void Gif_FinishIRQ()
{
	if (gifUnit.gsFINISH.gsFINISHPending)
	{
		CSRreg.FINISH = true;
		gifUnit.gsFINISH.gsFINISHPending = false;
	}
	if (CSRreg.FINISH && !GSIMR.FINISHMSK && !gifUnit.gsFINISH.gsFINISHFired)
	{
		gsIrq();
		gifUnit.gsFINISH.gsFINISHFired = true;
	}
}

// Match the legacy path prefix without serializing a host pointer or
// restoring allocation limits from a file. Keep the MTVU queue out of it.
struct alignas(Gif_Path_MTVU) GifPathState
{
	u32 retired;
	uptr unused_pointer;
	u32 capacity;
	u32 limit;
	u32 size;
	u32 cursor;
	u32 rewind;
	Gif_Tag tag;
	GS_Packet packet;
	s32 index;
	s32 state;
};
static_assert(sizeof(GifPathState) == sizeof(Gif_Path) - sizeof(Gif_Path_MTVU));
static_assert(offsetof(GifPathState, size) == offsetof(Gif_Path, curSize));
static_assert(offsetof(GifPathState, tag) == offsetof(Gif_Path, gifTag));
static_assert(offsetof(GifPathState, packet) == offsetof(Gif_Path, gsPack));
static_assert(offsetof(GifPathState, state) == offsetof(Gif_Path, state));

static bool ValidGifPathState(const GifPathState& saved, const Gif_Path& path)
{
	if (saved.size > path.buffSize || saved.cursor > saved.size)
	{
		return false;
	}
	if (saved.packet.size > saved.cursor || saved.packet.offset > saved.size - saved.packet.size)
	{
		return false;
	}
	if (saved.tag.isValid && saved.tag.hasAD)
	{
		return saved.tag.nRegs > 0 && saved.tag.nRegs <= 16 && saved.tag.nRegIdx < saved.tag.nRegs;
	}
	return true;
}

bool SaveStateBase::gifPathFreeze(u32 path)
{
	Gif_Path& live = gifUnit.gifPath[path];
	pxAssert(!live.getReadAmount());
	pxAssert(!live.GetPendingGSPackets());
	u32 fake_packets = live.mtvu.fakePackets;
	GifPathState saved{};
	u32 start = 0;
	if (IsSaving())
	{
		saved.capacity = live.buffSize;
		saved.limit = live.buffLimit;
		saved.size = live.curSize;
		saved.cursor = live.curOffset;
		saved.rewind = live.dmaRewind;
		saved.tag = live.gifTag;
		saved.packet = live.gsPack;
		saved.index = live.idx;
		saved.state = live.state;
		// After WaitGS the prefix before the pending packet is retired.
		// Rebase the serialized copy without moving the live ring or
		// submitting a blank packet to adjust the reader's position.
		if (saved.cursor >= saved.packet.size && saved.cursor <= saved.size && saved.size <= live.buffSize)
		{
			start = saved.cursor - saved.packet.size;
			saved.size -= start;
			saved.cursor -= start;
			saved.packet.offset = 0;
			saved.packet.readAmount = 0;
		}
	}
	Freeze(fake_packets);
	Freeze(saved);
	if (!IsOkay() || !ValidGifPathState(saved, live))
	{
		SetError("Invalid GIF path packet range.");
		return false;
	}
	FreezeMem(live.buffer + start, static_cast<int>(saved.size));
	if (!IsSaving() && IsOkay())
	{
		live.mtvu.fakePackets = fake_packets;
		live.curSize = saved.size;
		live.curOffset = saved.cursor;
		live.dmaRewind = saved.rewind;
		live.gifTag = saved.tag;
		live.gsPack = saved.packet;
		live.state = saved.state;
		live.ResetReadAmount();
		live.gsPack.readAmount = 0;
	}
	return IsOkay();
}


bool SaveStateBase::gifFreeze()
{
	bool mtvuMode = THREAD_VU1;
	pxAssert(vu1Thread.IsDone());
	MTGS::WaitGS();
	if (!FreezeTag("Gif Unit"))
	{
		return false;
	}

	Freeze(mtvuMode);
	Freeze(gifUnit.stat);
	Freeze(gifUnit.gsSIGNAL);
	Freeze(gifUnit.gsFINISH);
	Freeze(gifUnit.lastTranType);
	if (!gifPathFreeze(GIF_PATH_1) || !gifPathFreeze(GIF_PATH_2) || !gifPathFreeze(GIF_PATH_3))
		return false;
	if (!IsSaving())
	{
		if (mtvuMode != THREAD_VU1)
		{
			DevCon.Warning("gifUnit: MTVU Mode has switched between save/load state");
			// ToDo: gifUnit.SwitchMTVU(mtvuMode);
		}
	}

	return true;
}
