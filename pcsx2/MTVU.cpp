// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "Common.h"
#include "Gif_Unit.h"
#include "MTVU.h"
#include "VMManager.h"
#include "Vif_Dynarec.h"

#include <thread>

VU_Thread vu1Thread;

#define MTVU_ALWAYS_KICK 0
#define MTVU_SYNC_MODE 0

// Rounds up a size in bytes for size in u32's
static constexpr u32 size_u32(u32 x) { return (x + 3u) >> 2u; }

static constexpr s32 VIF_UNPACK_PAYLOAD_WORD = 1 + size_u32(sizeof(VIFregistersMTVU));

enum MTVU_EVENT
{
	MTVU_VU_EXECUTE, // Execute VU program
	MTVU_VU_WRITE_MICRO, // Write to VU micro-mem
	MTVU_VU_WRITE_DATA, // Write to VU data-mem
	MTVU_VIF_WRITE_COL, // Write to Vif col reg
	MTVU_VIF_WRITE_ROW, // Write to Vif row reg
	MTVU_VIF_WRITE_MASKS, // Adjacent STROW and STCOL
	MTVU_VIF_WRITE_LANE, // Single MMIO row/column component
	MTVU_VIF_UNPACK, // Execute Vif Unpack
	MTVU_VIF_COPY, // Native layout, no masking, conversion or gaps
	MTVU_NULL_PACKET, // Go back to beginning of buffer
	MTVU_RESET
};

// Calls the vif unpack functions from the MTVU thread
static void MTVU_Unpack(const void* data, const VIFregisters& vifRegs)
{
	const u16 wl = vifRegs.cycle.wl > 0 ? vifRegs.cycle.wl : 256;
	const bool isFill = vifRegs.cycle.cl < wl;
	if (newVifDynaRec)
	{
		dVifUnpack<1>(static_cast<const u8*>(data), isFill);
	}
	else
	{
		nVifUnpack(1, static_cast<const u8*>(data), vifRegs.mode, isFill);
	}
}

// Called on Saving/Loading states...
bool SaveStateBase::mtvuFreeze()
{
	if (!FreezeTag("MTVU"))
	{
		return false;
	}

	pxAssert(vu1Thread.IsDone());
	if (!IsSaving())
	{
		vu1Thread.Reset();
		// The worker is idle and the VU code cache was reset before loading.
		// VU1 registers are shared. The archive restores RAM and microcode
		// after this block, so queuing copies here could replay stale bytes.
		std::memcpy(&vu1Thread.vif.MaskCol, &vif1.MaskCol, sizeof(vif1.MaskCol));
		std::memcpy(&vu1Thread.vif.MaskRow, &vif1.MaskRow, sizeof(vif1.MaskRow));
	}
	Freeze(vu1Thread.vuCycles);

	u32 gsInterrupts = vu1Thread.mtvuInterrupts.load();
	Freeze(gsInterrupts);
	u64 gsSignal = vu1Thread.gsSignal.load();
	Freeze(gsSignal);
	u64 gsLabel = vu1Thread.gsLabel.load();
	Freeze(gsLabel);
	if (!IsSaving() && IsOkay())
	{
		vu1Thread.gsSignal.store(gsSignal, std::memory_order_relaxed);
		vu1Thread.gsLabel.store(gsLabel, std::memory_order_relaxed);
		vu1Thread.mtvuInterrupts.store(gsInterrupts, std::memory_order_release);
	}

	Freeze(vu1Thread.vuCycleIdx);
	if (!IsSaving())
	{
		vu1Thread.vuCycleIdx &= 3u;
		// The sum is derived state. Older archives contain only the four samples.
		u32 sum = 0;
		for (const u32 cycles : vu1Thread.vuCycles)
			sum += cycles;
		vu1Thread.vuCycleSum.store(sum, std::memory_order_release);
	}
	return IsOkay();
}

VU_Thread::VU_Thread()
{
	Reset();
}

VU_Thread::~VU_Thread()
{
	Close();
}

void VU_Thread::Open()
{
	if (IsOpen())
	{
		return;
	}

	Reset();
	m_worker.work.Reset();
	m_worker.shutdown.store(false, std::memory_order_release);
	m_worker.thread.SetStackSize(VMManager::EMU_THREAD_STACK_SIZE);
	m_worker.thread.Start([this]() { ExecuteRingBuffer(); });
}

void VU_Thread::Close()
{
	if (!IsOpen())
	{
		return;
	}

	m_worker.shutdown.store(true, std::memory_order_release);
	m_worker.work.NotifyOfWork();
	m_worker.thread.Join();
}

void VU_Thread::Reset()
{
	vuCycleIdx = 0;
	m_ato_write_pos.position = 0;
	m_write_pos = {};
	m_ato_read_pos.position = 0;
	m_read_pos.position = 0;
	std::memset(&vif, 0, sizeof(vif));
	std::memset(&vifRegs, 0, sizeof(vifRegs));
	std::memset(vuCycles, 0, sizeof(vuCycles));
	vuCycleSum.store(0, std::memory_order_relaxed);
	// A masked LABEL merges with the previous pending value. Clearing only
	// the flag would carry stale masked bits into the first post-reset write.
	gsLabel.store(0, std::memory_order_relaxed);
	gsSignal.store(0, std::memory_order_relaxed);
	mtvuInterrupts.store(0, std::memory_order_release);
}

void VU_Thread::ExecuteRingBuffer()
{
	Threading::SetNameOfCurrentThread("MTVU");

	for (;;)
	{
		m_worker.work.WaitForWork();
		if (m_worker.shutdown.load(std::memory_order_acquire))
		{
			break;
		}

		// Each published boundary follows a complete packet. Acquire once
		// per batch and keep publishing progress for a blocked producer.
		for (s32 end = GetWritePos(); end != m_read_pos.position; end = GetWritePos())
		{
			DrainPackets(end);
		}
	}

	m_worker.work.Kill();
}

PCSX2_RELEASE_INLINE void VU_Thread::DrainPackets(const s32 end)
{
	do
	{
		const u32 tag = Read();
		switch (tag)
		{
			case MTVU_VU_EXECUTE:
			{
				VU1.cycle = 0;
				const s32 addr = Read();
				vifRegs.top = Read();
				vifRegs.itop = Read();
				vuFBRST = Read();
				if (addr != -1)
				{
					VU1.VI[REG_TPC].UL = addr & 0x7FFu;
				}
				CpuVU1->SetStartPC(VU1.VI[REG_TPC].UL << 3u);
				CpuVU1->Execute(vu1RunCycles);
				gifUnit.gifPath[GIF_PATH_1].FinishGSPacketMTVU();
				semaXGkick.Post(); // Tell MTGS a path1 packet is complete
				// Single writer. Keep the original unsigned arithmetic and publish
				// after replacing the oldest sample, even when VU1 is instant.
				const u32 sum = vuCycleSum.load(std::memory_order_relaxed) - vuCycles[vuCycleIdx] + VU1.cycle;
				vuCycles[vuCycleIdx] = VU1.cycle;
				vuCycleIdx = (vuCycleIdx + 1) & 3u;
				vuCycleSum.store(sum, std::memory_order_release);
				break;
			}
			case MTVU_VU_WRITE_MICRO:
			{
				const u32 range = Read();
				const u32 size = range >> 16;
				CpuVU1->WriteMicroProgram(range & 0x3fffu, &buffer[m_read_pos.position], size);
				m_read_pos.position += size_u32(size);
				break;
			}
			case MTVU_VU_WRITE_DATA:
			{
				const u32 range = Read();
				const u32 size = range >> 16;
				CopyVifBytes<1>(range & 0x3fffu, reinterpret_cast<const u8*>(&buffer[m_read_pos.position]), size);
				m_read_pos.position += size_u32(size);
				break;
			}
			case MTVU_VIF_WRITE_COL:
				Read(&vif.MaskCol, sizeof(vif.MaskCol));
				break;
			case MTVU_VIF_WRITE_ROW:
				Read(&vif.MaskRow, sizeof(vif.MaskRow));
				break;
			case MTVU_VIF_WRITE_MASKS:
				Read(&vif.MaskRow, sizeof(vif.MaskRow));
				Read(&vif.MaskCol, sizeof(vif.MaskCol));
				break;
			case MTVU_VIF_WRITE_LANE:
			{
				const u32 lane = Read();
				u128& mask = lane < 4 ? vif.MaskRow : vif.MaskCol;
				mask._u32[lane & 3u] = Read();
				break;
			}
			case MTVU_VIF_COPY:
			{
				const u32 range = Read();
				vifRegs.itop = Read();
				vifRegs.top = Read();
				const u32 bytes = range >> 16;
				CopyVifBytes<1>(range & 0xffffu, reinterpret_cast<const u8*>(&buffer[m_read_pos.position]), bytes);
				m_read_pos.position += bytes / 4;
				break;
			}
			case MTVU_VIF_UNPACK:
				ReadUnpackPacket();
				break;
			case MTVU_NULL_PACKET:
				m_read_pos.position = 0;
				break;
				jNO_DEFAULT;
		}

		// Publish progress between programs and at wrap. A batch of small
		// writes can share one release without delaying a subsequent program.
		if (tag == MTVU_VU_EXECUTE || tag == MTVU_NULL_PACKET || m_read_pos.position == end)
		{
			CommitReadPos();
		}
	} while (m_read_pos.position != end);
}


// Should only be called by ReserveSpace()
PCSX2_RELEASE_INLINE void VU_Thread::WaitOnSize(s32 size)
{
	for (;;)
	{
		const s32 readPos = GetReadPos();
		if (readPos <= m_write_pos.position)
		{
			m_write_pos.limit = buffer_size - 1;
			break;
		}
		// Preserve the existing guard in words. A stale bound only makes the
		// producer refresh sooner as the consumer advances.
		if (readPos > m_write_pos.position + size + Size4KiB)
		{
			m_write_pos.limit = readPos - Size4KiB - 1;
			break;
		}
		{ // Let MTVU run to free up buffer space
			KickStart();
			// Locking might trigger a full flush of the ring buffer. Yield
			// will be more aggressive, and only flush the minimal size.
			// Performance will be smoother but it will consume extra CPU cycle
			// on the EE thread (not an issue on 4 cores).
			std::this_thread::yield();
		}
	}
}

// Makes sure theres enough room in the ring buffer
// to write a continuous 'size * sizeof(u32)' bytes
void VU_Thread::ReserveSpace(s32 size)
{
	pxAssert(m_write_pos.position < buffer_size);
	pxAssert(size < buffer_size);
	pxAssert(size > 0);

	if (m_write_pos.position + size <= m_write_pos.limit)
	{
		return;
	}

	if (m_write_pos.position + size > (buffer_size - 1))
	{
		// Publishing zero while the reader is still at zero would make a
		// full queue appear empty. First let it reach this lap and leave zero.
		s32 read_pos = GetReadPos();
		while (read_pos == 0 || read_pos > m_write_pos.position)
		{
			KickStart();
			std::this_thread::yield();
			read_pos = GetReadPos();
		}
		Write(MTVU_NULL_PACKET);
		m_write_pos.position = 0;
		m_write_pos.limit = 0;
		CommitWritePos();
		KickStart();
	}

	WaitOnSize(size);
}

// Use this when reading read_pos from ee thread
PCSX2_FORCE_INLINE s32 VU_Thread::GetReadPos()
{
	return m_ato_read_pos.position.load(std::memory_order_acquire);
}

// Use this when reading write_pos from vu thread
PCSX2_FORCE_INLINE s32 VU_Thread::GetWritePos()
{
	return m_ato_write_pos.position.load(std::memory_order_acquire);
}

// Gets the effective write pointer after
PCSX2_FORCE_INLINE u32* VU_Thread::GetWritePtr()
{
	pxAssert(m_write_pos.position < buffer_size);
	return &buffer[m_write_pos.position];
}

PCSX2_FORCE_INLINE void VU_Thread::CommitWritePos()
{
	m_ato_write_pos.position.store(m_write_pos.position, std::memory_order_release);

	if (MTVU_ALWAYS_KICK || MTVU_SYNC_MODE)
	{
		KickStart();
	}
	if (MTVU_SYNC_MODE)
	{
		WaitVU();
	}
}

PCSX2_FORCE_INLINE void VU_Thread::CommitVifWrite(u32 writes)
{
	CommitWritePos();
	if (MTVU_ALWAYS_KICK || MTVU_SYNC_MODE)
	{
		return;
	}
	// Bound start latency on large DMA chains even without an MSCAL.
	if (!m_write_pos.batch_depth || (m_write_pos.pending_writes += writes) >= 8)
	{
		KickStart();
	}
}

PCSX2_FORCE_INLINE void VU_Thread::CommitReadPos()
{
	m_ato_read_pos.position.store(m_read_pos.position, std::memory_order_release);
}

PCSX2_FORCE_INLINE u32 VU_Thread::Read()
{
	const u32 ret = buffer[m_read_pos.position];
	m_read_pos.position++;
	return ret;
}

PCSX2_FORCE_INLINE void VU_Thread::Read(void* dest, u32 size)
{
	memcpy(dest, &buffer[m_read_pos.position], size);
	m_read_pos.position += size_u32(size);
}

void VU_Thread::ReadUnpackPacket()
{
	// Read() consumed the command word. ReserveSpace keeps the complete packet contiguous.
	const s32 start = m_read_pos.position - 1;
	u32* const packet = &buffer[start];
	VIFregistersMTVU regs;
	std::memcpy(&regs, packet + 1, sizeof(regs));
	vif.tag.addr = regs.address;
	vif.cmd = regs.command;
	vif.usn = regs.usn;
	vif.start_aligned = regs.start_aligned;
	vif.cl = 0;
	vifRegs.cycle = {regs.cl, regs.wl, {}};
	vifRegs.mode = regs.mode;
	vifRegs.num = regs.num;
	vifRegs.mask = regs.mask;
	vifRegs.itop = regs.itop;
	vifRegs.top = regs.top;
	const s32 next = start + VIF_UNPACK_PAYLOAD_WORD + static_cast<s32>(size_u32(regs.payload_bytes));
	MTVU_Unpack(packet + VIF_UNPACK_PAYLOAD_WORD, vifRegs);
	m_read_pos.position = next;
}

PCSX2_FORCE_INLINE void VU_Thread::Write(u32 val)
{
	GetWritePtr()[0] = val;
	m_write_pos.position += 1;
}

PCSX2_FORCE_INLINE void VU_Thread::Write(const void* src, u32 size)
{
	memcpy(GetWritePtr(), src, size);
	m_write_pos.position += size_u32(size);
}

u32 VU_Thread::Get_vuCycles()
{
	return vuCycleSum.load(std::memory_order_acquire) >> 2u;
}

void VU_Thread::ProcessSignal()
{
	// Pairs with the flag updates in Gif_HandlerAD_MTVU.
	std::atomic_thread_fence(std::memory_order_acquire);
	const u64 signal = gsSignal.load(std::memory_order_relaxed);
	// If load of signal was moved after clearing the flag, the other thread could write a new value before we load without noticing the double signal
	// Prevent that with release semantics
	mtvuInterrupts.fetch_and(~InterruptFlagSignal, std::memory_order_release);
	GUNIT_WARN("SIGNAL firing");
	const u32 signalMsk = static_cast<u32>(signal >> 32u);
	const u32 signalData = static_cast<u32>(signal);
	if (CSRreg.SIGNAL)
	{
		GUNIT_WARN("Queue SIGNAL");
		gifUnit.gsSIGNAL.queued = true;
		//DevCon.Warning("Firing pending signal");
		gifUnit.gsSIGNAL.data[0] = signalData;
		gifUnit.gsSIGNAL.data[1] = signalMsk;
	}
	else
	{
		CSRreg.SIGNAL = true;
		GSSIGLBLID.SIGID = (GSSIGLBLID.SIGID & ~signalMsk) | (signalData & signalMsk);

		if (!GSIMR.SIGMSK)
		{
			gsIrq();
		}
	}
}

void VU_Thread::ProcessInterrupts(const u32 interrupts)
{
	if (interrupts & InterruptFlagSignal)
	{
		ProcessSignal();
	}
	if (interrupts & InterruptFlagFinish)
	{
		mtvuInterrupts.fetch_and(~InterruptFlagFinish, std::memory_order_relaxed);
		GUNIT_WARN("Finish firing");
		gifUnit.gsFINISH.gsFINISHFired = false;
		gifUnit.gsFINISH.gsFINISHPending = true;

		if (!gifUnit.checkPaths(false, true, true, true))
		{
			Gif_FinishIRQ();
		}
	}
	if (interrupts & InterruptFlagLabel)
	{
		mtvuInterrupts.fetch_and(~InterruptFlagLabel, std::memory_order_acquire);
		// If other thread updates gsLabel for a second interrupt, that's okay.  Worst case we think there's a label interrupt but gsLabel is 0
		// We do not want the exchange of gsLabel to move ahead of clearing the flag, or the other thread could add more work before we clear the flag, resulting in an update with the flag unset
		// acquire semantics should supply that guarantee
		const u64 label = gsLabel.exchange(0, std::memory_order_relaxed);
		GUNIT_WARN("LABEL firing");
		const u32 labelMsk = static_cast<u32>(label >> 32u);
		const u32 labelData = static_cast<u32>(label);
		GSSIGLBLID.LBLID = (GSSIGLBLID.LBLID & ~labelMsk) | (labelData & labelMsk);
	}
	if (interrupts & InterruptFlagVUEBit)
	{
		mtvuInterrupts.fetch_and(~InterruptFlagVUEBit, std::memory_order_relaxed);

		if (INSTANT_VU1)
		{
			VU0.VI[REG_VPU_STAT].UL &= ~0xFF00u;
		}
		//DevCon.Warning("E-Bit registered %x", VU0.VI[REG_VPU_STAT].UL);
	}
	if (interrupts & InterruptFlagVUTBit)
	{
		mtvuInterrupts.fetch_and(~InterruptFlagVUTBit, std::memory_order_relaxed);
		VU0.VI[REG_VPU_STAT].UL &= ~0xFF00u;
		VU0.VI[REG_VPU_STAT].UL |= 0x0400;
		//DevCon.Warning("T-Bit registered %x", VU0.VI[REG_VPU_STAT].UL);
		hwIntcIrq(7);
	}
}

void VU_Thread::KickStart()
{
	m_write_pos.pending_writes = 0;
	m_worker.work.NotifyOfWork();
}

bool VU_Thread::IsDone()
{
	return GetReadPos() == GetWritePos();
}

void VU_Thread::WaitVU()
{
	MTVU_LOG("MTVU - WaitVU!");
	if (m_write_pos.pending_writes)
	{
		KickStart();
	}
	m_worker.work.WaitForEmpty();
}

void VU_Thread::ExecuteVU(u32 vu_addr, u32 vif_top, u32 vif_itop, u32 fbrst)
{
	MTVU_LOG("MTVU - ExecuteVU!");
	Get_MTVUChanges(); // Clear any pending interrupts
	ReserveSpace(5);
	u32* const packet = GetWritePtr();
	packet[0] = MTVU_VU_EXECUTE;
	packet[1] = vu_addr;
	packet[2] = vif_top;
	packet[3] = vif_itop;
	packet[4] = fbrst;
	m_write_pos.position += 5;
	CommitWritePos();
	gifUnit.TransferGSPacketData(GIF_TRANS_MTVU, NULL, 0);
	KickStart();
	// Instant VU1 without cycle stealing has no timer to schedule. Avoid
	// reading the worker's four cycle samples on every dispatch.
	const u32 skip = EmuConfig.Speedhacks.EECycleSkip;
	const u32 cycles = (!INSTANT_VU1 || skip != 0) ? std::max(Get_vuCycles(), 4u) : 0u;
	if (skip != 0)
	{
		const u32 elapsed = std::min(cycles, 3000u) * skip;
		cpuRegs.cycle += elapsed;
		VU0.cycle += elapsed;
	}
	Get_MTVUChanges();

	if (!INSTANT_VU1)
	{
		VU0.VI[REG_VPU_STAT].UL |= 0x100;
		CPU_INT(VU_MTVU_BUSY, cycles);
	}
}

void VU_Thread::VifUnpack(vifStruct& _vif, VIFregisters& _vifRegs, const u8* data, u32 size,
	const u8* prefix, u32 prefix_size, u32 padding, bool copy)
{
	MTVU_LOG("MTVU - VifUnpack!");
	const u32 total = prefix_size + size + padding;
	pxAssert(!copy || (!padding && total == _vifRegs.num * 16u && IsContiguousVifCopy(_vif, _vifRegs)));
	const s32 header = copy ? 4 : VIF_UNPACK_PAYLOAD_WORD;
	const s32 words = header + static_cast<s32>(size_u32(total));
	ReserveSpace(words);
	// Use the reader's offsets and advance once for the complete packet.
	u32* const packet = GetWritePtr();
	pxAssert(total <= 4096 && _vif.tag.addr < 0x4000 && _vifRegs.num <= 256 && _vif.cl == 0);
	if (copy)
	{
		packet[0] = MTVU_VIF_COPY;
		packet[1] = (total << 16) | (_vif.tag.addr & 0x3ff0u);
		packet[2] = _vifRegs.itop;
		packet[3] = _vifRegs.top;
	}
	else
	{
		packet[0] = MTVU_VIF_UNPACK;
		const VIFregistersMTVU regs{
			static_cast<u16>(_vif.tag.addr), static_cast<u16>(total), static_cast<u8>(_vif.cmd),
			_vif.usn, _vif.start_aligned, 0, static_cast<u16>(_vifRegs.num), _vifRegs.cycle.cl,
			_vifRegs.cycle.wl, _vifRegs.mode, _vifRegs.mask, _vifRegs.itop, _vifRegs.top};
		std::memcpy(packet + 1, &regs, sizeof(regs));
	}
	u8* const payload = reinterpret_cast<u8*>(packet + header);
	if (prefix_size)
	{
		std::memcpy(payload, prefix, prefix_size);
	}
	std::memcpy(payload + prefix_size, data, size);
	if (padding)
	{
		std::memset(payload + prefix_size + size, 0, padding);
	}
	m_write_pos.position += words;
	CommitVifWrite();
}

void VU_Thread::WriteMicroMem(u32 vu_micro_addr, const void* data, u32 size)
{
	MTVU_LOG("MTVU - WriteMicroMem!");
	pxAssert(size <= 0xffffu);
	ReserveSpace(2 + size_u32(size));
	Write(MTVU_VU_WRITE_MICRO);
	Write((size << 16) | (vu_micro_addr & 0x3fffu));
	Write(data, size);
	CommitVifWrite();
}

void VU_Thread::WriteDataMem(u32 vu_data_addr, const void* data, u32 size)
{
	MTVU_LOG("MTVU - WriteDataMem!");
	pxAssert(size <= 0xffffu);
	ReserveSpace(2 + size_u32(size));
	Write(MTVU_VU_WRITE_DATA);
	Write((size << 16) | (vu_data_addr & 0x3fffu));
	Write(data, size);
	CommitWritePos();
	KickStart();
}

// A mode-2/3 unpack can change the worker's ROW without updating
// the EE shadow. Queue only the lane written by the CPU.
void VU_Thread::WriteMaskLane(u32 lane, u32 value)
{
	pxAssert(lane < 8u);
	ReserveSpace(3);
	Write(MTVU_VIF_WRITE_LANE);
	Write(lane);
	Write(value);
	CommitWritePos();
	KickStart();
}

void VU_Thread::SyncVifMasks(bool to_worker)
{
	WaitVU();
	if (to_worker)
	{
		vif.MaskRow = vif1.MaskRow;
		vif.MaskCol = vif1.MaskCol;
		return;
	}

	// The EE can be assembling a split STROW. Keep its received prefix.
	// COL is only changed by the EE and needs no copy back.
	const bool partial = (vif1.cmd & 0x7f) == 0x30 && vif1.pass == 1;
	const u32 first = partial ? vif1.tag.addr : 0;
	for (u32 i = first; i < 4; ++i)
	{
		vif1.MaskRow._u32[i] = vif.MaskRow._u32[i];
	}
}

void VU_Thread::WriteMasks(const vifStruct& source)
{
	ReserveSpace(1 + size_u32(sizeof(source.MaskRow)) + size_u32(sizeof(source.MaskCol)));
	Write(MTVU_VIF_WRITE_MASKS);
	Write(&source.MaskRow, sizeof(source.MaskRow));
	Write(&source.MaskCol, sizeof(source.MaskCol));
	CommitVifWrite(2);
}

void VU_Thread::WriteCol(vifStruct& _vif)
{
	MTVU_LOG("MTVU - WriteCol!");
	ReserveSpace(1 + size_u32(sizeof(_vif.MaskCol)));
	Write(MTVU_VIF_WRITE_COL);
	Write(&_vif.MaskCol, sizeof(_vif.MaskCol));
	CommitVifWrite();
}

void VU_Thread::WriteRow(vifStruct& _vif)
{
	MTVU_LOG("MTVU - WriteRow!");
	ReserveSpace(1 + size_u32(sizeof(_vif.MaskRow)));
	Write(MTVU_VIF_WRITE_ROW);
	Write(&_vif.MaskRow, sizeof(_vif.MaskRow));
	CommitVifWrite();
}
