// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#pragma once
#include "common/Threading.h"
#include "Vif.h"
#include "Vif_Dma.h"
#include "VUmicro.h"

#include <thread>

#define MTVU_LOG(...) \
	do \
	{ \
	} while (0)
//#define MTVU_LOG DevCon.WriteLn

// Notes:
// - This class should only be accessed from the EE thread...
// - buffer_size must be power of 2
// - ring-buffer has no complete pending packets when read_pos==write_pos
class VU_Thread final
{
	static const s32 buffer_size = (Size1MiB * 16) / sizeof(s32);

	// Each published and thread-local cursor occupies its own cache line.
	template <typename T>
	struct alignas(HostCacheLineSize) RingCursor
	{
		T position;
	};

	u32 buffer[buffer_size];
	RingCursor<std::atomic<int>> m_ato_read_pos;
	RingCursor<std::atomic<int>> m_ato_write_pos;
	RingCursor<int> m_read_pos;
	struct alignas(HostCacheLineSize) WriteCursor
	{
		s32 position;
		s32 limit;
		u32 batch_depth;
		u32 pending_writes;
	};
	WriteCursor m_write_pos;
	// Keep worker wakeups separate from VIF state updated during packet decoding.
	struct alignas(HostCacheLineSize) WorkerControl
	{
		Threading::WorkSema work;
		Threading::Thread thread;
		std::atomic_bool shutdown{false};
	};
	WorkerControl m_worker;

public:
	alignas(16) vifStruct vif;
	alignas(16) VIFregisters vifRegs;
	Threading::UserspaceSemaphore semaXGkick;
	// Only the VU worker updates the history. Save and restore run with it idle.
	u32 vuCycles[4];
	u32 vuCycleIdx;
	u32 vuFBRST;

	// The EE reads one complete window, separate from worker-local writes.
	alignas(HostCacheLineSize) std::atomic<u32> vuCycleSum;

	static constexpr u32 InterruptFlagFinish = 1u << 0u;
	static constexpr u32 InterruptFlagSignal = 1u << 1u;
	static constexpr u32 InterruptFlagLabel = 1u << 2u;
	static constexpr u32 InterruptFlagVUEBit = 1u << 3u;
	static constexpr u32 InterruptFlagVUTBit = 1u << 4u;

	// The EE polls this on every event. Keep worker cycle writes and
	// semaphore traffic off the interrupt and GS payload cache line.
	alignas(HostCacheLineSize) std::atomic<u32> mtvuInterrupts;
	std::atomic<u64> gsLabel; // Used for GS Label command
	std::atomic<u64> gsSignal; // Used for GS Signal command

	VU_Thread();
	~VU_Thread();

	PCSX2_FORCE_INLINE const Threading::ThreadHandle& GetThreadHandle() const { return m_worker.thread; }

	/// Returns true if the VU thread has been started.
	PCSX2_FORCE_INLINE bool IsOpen() const { return m_worker.thread.Joinable(); }

	/// Ensures the VU thread is started.
	void Open();

	/// Shuts down the VU thread if it is currently running.
	void Close();

	void Reset();

	// Get MTVU to start processing its packets if it isn't already
	void KickStart();

	// EE producer only. Publish each packet, but share the wakeup across
	// adjacent VIF writes until a program, wait, or transfer boundary.
	void BeginVifTransfer() { ++m_write_pos.batch_depth; }
	void EndVifTransfer()
	{
		pxAssert(m_write_pos.batch_depth);
		if (--m_write_pos.batch_depth == 0 && m_write_pos.pending_writes)
		{
			KickStart();
		}
	}

	// Used for assertions...
	bool IsDone();

	// Waits till MTVU is done processing
	void WaitVU();

	PCSX2_FORCE_INLINE void Get_MTVUChanges()
	{
		const u32 interrupts = mtvuInterrupts.load(std::memory_order_relaxed);
		if (interrupts != 0)
		{
			ProcessInterrupts(interrupts);
		}
	}

	void ExecuteVU(u32 vu_addr, u32 vif_top, u32 vif_itop, u32 fbrst);

	void VifUnpack(vifStruct& _vif, VIFregisters& _vifRegs, const u8* data, u32 size,
		const u8* prefix, u32 prefix_size, u32 padding, bool copy);

	// Writes to VU's Micro Memory (size in bytes)
	void WriteMicroMem(u32 vu_micro_addr, const void* data, u32 size);

	// Writes to VU's Data Memory (size in bytes)
	void WriteDataMem(u32 vu_data_addr, const void* data, u32 size);

	void WriteCol(vifStruct& _vif);

	void WriteRow(vifStruct& _vif);
	void WriteMasks(const vifStruct& source);
	void WriteMaskLane(u32 lane, u32 value);
	void SyncVifMasks(bool to_worker);

private:
	void ProcessInterrupts(u32 interrupts);
	void ProcessSignal();

	void ExecuteRingBuffer();
	void DrainPackets(s32 end);

	void WaitOnSize(s32 size);
	void ReserveSpace(s32 size);

	s32 GetReadPos();
	s32 GetWritePos();

	u32* GetWritePtr();

	void CommitWritePos();
	void CommitVifWrite(u32 writes = 1);
	void CommitReadPos();

	u32 Read();
	void Read(void* dest, u32 size);
	void ReadUnpackPacket();

	void Write(u32 val);
	void Write(const void* src, u32 size);

	u32 Get_vuCycles();
};

extern VU_Thread vu1Thread;
