// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#pragma once
#include <bit>
#include <deque>
#include "Gif.h"
#include "Vif.h"
#include "GS.h"
#include "GS/GSRegs.h"
#include "MTGS.h"

// FIXME common path ?
#include "common/boost_spsc_queue.hpp"

struct GS_Packet;
extern void Gif_MTGS_Wait(bool isMTVU);
extern void Gif_FinishIRQ();
extern bool Gif_HandlerAD(u8* pMem, u8 reg);
extern void Gif_HandlerAD_MTVU(u8* pMem, u8 reg);
extern bool Gif_HandlerAD_Debug(u8* pMem);
extern void Gif_AddBlankGSPacket(u32 size, GIF_PATH path);
extern void Gif_AddGSPacketMTVU(GS_Packet& gsPack, GIF_PATH path);
extern void Gif_AddCompletedGSPacket(GS_Packet& gsPack, GIF_PATH path);
extern void Gif_ParsePacket(u8* data, u32 size, GIF_PATH path);
extern void Gif_ParsePacket(GS_Packet& gsPack, GIF_PATH path);

struct Gif_Tag
{
	struct HW_Gif_Tag
	{
		u16 NLOOP : 15;
		u16 EOP : 1;
		u16 _dummy0 : 16;
		u32 _dummy1 : 14;
		u32 PRE : 1;
		u32 PRIM : 11;
		u32 FLG : 2;
		u32 NREG : 4;
		u32 REGS[2];
		PCSX2_RELEASE_INLINE u32 RegisterCount() const
		{
			return ((static_cast<u32>(NREG) - 1u) & 0xfu) + 1u;
		}

		PCSX2_RELEASE_INLINE u32 PayloadBytes(u32 width) const
		{
			if (FLG >= GIF_FLG_IMAGE)
			{
				return NLOOP * 16u;
			}
			const u32 words = width * NLOOP;
			return (FLG == GIF_FLG_PACKED ? words : (words + 1u) >> 1u) * 16u;
		}

		// A scan only needs to know whether any active nibble is A+D.
		// Fold the four bits of each difference into its low bit.
		PCSX2_RELEASE_INLINE bool ContainsAD(u32 width) const
		{
			if (FLG != GIF_FLG_PACKED || !NLOOP)
			{
				return false;
			}
			constexpr u64 lanes = 0x1111111111111111ULL;
			u64 regs;
			std::memcpy(&regs, REGS, sizeof(regs));
			const u64 diff = regs ^ (lanes * GIF_REG_A_D);
			const u64 pairs = diff | (diff >> 2);
			const u64 equal = ~(pairs | (pairs >> 1)) & lanes;
			return (equal << (64u - width * 4u)) != 0;
		}
	} tag;
	static_assert(sizeof(HW_Gif_Tag) == 16);

	u32 nLoop; // NLOOP left to process
	u32 nRegs; // NREG (1~16)
	u32 nRegIdx; // Current nReg Index (packed mode processing)
	u32 len; // Packet Length in Bytes (not including tag)
	u32 cycles; // Time needed to process packet data in ee-cycles
	u8 regs[16]; // Regs
	bool hasAD; // Has an A+D Write
	bool isValid; // Tag is valid

	PCSX2_RELEASE_INLINE Gif_Tag() { Reset(); }
	PCSX2_RELEASE_INLINE Gif_Tag(u8* pMem, bool analyze = false)
	{
		setTag(pMem, analyze);
	}

	PCSX2_RELEASE_INLINE void Reset() { std::memset(this, 0, sizeof(*this)); }
	PCSX2_RELEASE_INLINE u8 curReg() { return regs[nRegIdx & 0xfu]; }

	PCSX2_RELEASE_INLINE void packedStep()
	{
		if (nLoop > 0)
		{
			nRegIdx++;
			if (nRegIdx >= nRegs)
			{
				nRegIdx = 0;
				nLoop--;
			}
		}
	}

	PCSX2_RELEASE_INLINE u32 setTag(u8* pMem, bool analyze = false)
	{
		std::memcpy(&tag, pMem, sizeof(tag));
		nLoop = tag.NLOOP;
		hasAD = false;
		nRegIdx = 0;
		isValid = 1;
		nRegs = tag.FLG >= GIF_FLG_IMAGE ? 0u : tag.RegisterCount();
		len = tag.PayloadBytes(nRegs);
		cycles = len << (tag.FLG == GIF_FLG_PACKED ? 1u : 2u);
		if (tag.FLG == GIF_FLG_IMAGE2)
		{
			tag.FLG = GIF_FLG_IMAGE;
		}
		if (analyze && tag.FLG == GIF_FLG_PACKED)
		{
			return analyzeTag();
		}
		return 0;
	}

	// Return the x86 slot mask to the immediate consumer. Resumed tags
	// rebuild it from the saved registers without changing the state layout.
	PCSX2_RELEASE_INLINE u32 analyzeTag()
	{
		if (nRegs == 1)
		{
			std::memset(regs, 0, sizeof(regs));
			regs[0] = static_cast<u8>(tag.REGS[0] & 0x0fu);
			hasAD = regs[0] == GIF_REG_A_D;
			return hasAD ? 1u : 0u;
		}
#ifdef ARCH_X86
		__m128i vregs = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(tag.REGS));

		// get upper nibbles, interleave with lower nibbles, clear upper bits from low nibbles
		vregs = _mm_and_si128(_mm_unpacklo_epi8(vregs, _mm_srli_epi32(vregs, 4)), _mm_set1_epi8(0x0F));

		// Mask inactive slots after extraction so the variable shift can run
		// independently of the SIMD unpack and compare.
		const u32 matches = static_cast<u32>(_mm_movemask_epi8(_mm_cmpeq_epi8(vregs, _mm_set1_epi8(GIF_REG_A_D))));
		const u32 mask = matches & ((1u << nRegs) - 1u);
		hasAD = mask != 0;

		// write out unpacked registers
		_mm_storeu_si128(reinterpret_cast<__m128i*>(regs), vregs);
		return mask;
#elif defined(ARCH_ARM64)
		// zero out bits for registers which shouldn't be tested
		u64 REGS64;
		std::memcpy(&REGS64, tag.REGS, sizeof(u64));
		REGS64 &= (0xFFFFFFFFFFFFFFFFULL >> (64 - nRegs * 4));
		uint8x16_t vregs = vreinterpretq_u8_u64(vsetq_lane_u64(REGS64, vdupq_n_u64(0), 0));

		// get upper nibbles, interleave with lower nibbles, clear upper bits from low nibbles
		vregs = vandq_u8(vzip1q_u8(vregs, vshrq_n_u8(vregs, 4)), vdupq_n_u8(0x0F));

		// compare with GIF_REG_A_D, set hasAD if any lanes passed
		const uint8x16_t comp = vceqq_u8(vregs, vdupq_n_u8(GIF_REG_A_D));
		hasAD = vmaxvq_u8(comp) & 1;

		// write out unpacked registers
		vst1q_u8(regs, vregs);
		return 0;
#else
		// Reference C implementation.
		hasAD = false;
		u32 t = tag.REGS[0];
		u32 i = 0;
		u32 j = std::min<u32>(nRegs, 8);
		for (; i < j; i++)
		{
			regs[i] = t & 0xf;
			hasAD |= (regs[i] == GIF_REG_A_D);
			t >>= 4;
		}
		t = tag.REGS[1];
		j = nRegs;
		for (; i < j; i++)
		{
			regs[i] = t & 0xf;
			hasAD |= (regs[i] == GIF_REG_A_D);
			t >>= 4;
		}
		return 0;
#endif
	}
};

struct GS_Packet
{
	// PERF note: this struct is copied various time in hot path. Don't add
	// new field

	u32 offset; // Path buffer offset for start of packet
	u32 size; // Full size of GS-Packet
	s32 cycles; // EE Cycles taken to process this GS packet
	s32 readAmount; // Dummy read-amount data needed for proper buffer calculations
	GS_Packet() { Reset(); }
	void Reset() { std::memset(this, 0, sizeof(*this)); }
};

struct GS_SIGNAL
{
	u32 data[2];
	bool queued;
	void Reset() { std::memset(this, 0, sizeof(*this)); }
};

struct GS_FINISH
{
	bool gsFINISHFired;
	bool gsFINISHPending;

	void Reset() { std::memset(this, 0, sizeof(*this)); }
};

static PCSX2_FORCE_INLINE void incTag(u32& offset, u32 incAmount, u32& size)
{
	size += incAmount;
	offset += incAmount;
}

struct Gif_Path_MTVU
{
	u32 fakePackets; // Fake packets pending to be sent to MTGS
	GS_Packet fakePacket;
	// One producer per path (VU1 or EE), one MTGS consumer. Keep both cursors
	// outside the serialized prefix and on opposite sides of the packet queue.
	u32 submitted = 0;
	u32 observed = 0;
	// Set a size based on MTGS but keep a factor 2 to avoid too waste to much
	// memory overhead. Note the struct is instantied 3 times (for each gif
	// path)
	ringbuffer_base<GS_Packet, MTGS::RingBufferSize / 2> gsPackQueue;
	std::atomic<u32> retired{0};
	u8 padding[HostCacheLineSize - sizeof(retired)]{};

	Gif_Path_MTVU() { Reset(); }
	void Reset()
	{
		fakePackets = 0;
		gsPackQueue.reset();
		fakePacket.Reset();
		fakePacket.size = ~0u; // Used to indicate that its a fake packet
	}
};

struct Gif_Path
{
	u32 savedReadAmount; // Legacy serialized field, reset on load.
	u8* buffer; // Path packet buffer
	u32 buffSize; // Full size of buffer
	u32 buffLimit; // Cut off limit to wrap around
	u32 curSize; // Used buffer in bytes
	u32 curOffset; // Offset of current gifTag
	u32 dmaRewind; // Used by path3 when only part of a DMA chain is used
	Gif_Tag gifTag; // Current GS Primitive tag
	GS_Packet gsPack; // Current GS Packet info
	s32 idx; // Gif Path Index; serialized as 32 bits
	s32 state; // Path State; serialized as 32 bits
	Gif_Path_MTVU mtvu; // Must be last for saved states

	Gif_Path() { Reset(); }
	~Gif_Path() { _aligned_free(buffer); }

	void Init(GIF_PATH _idx, u32 _buffSize, u32 _buffSafeZone)
	{
		idx = _idx;
		buffSize = _buffSize;
		buffLimit = _buffSize - _buffSafeZone;
		buffer = (u8*)_aligned_malloc(buffSize, 16);
		Reset();
	}

	void Reset(bool softReset = false)
	{
		state = GIF_PATH_IDLE;
		if (softReset)
		{
			if (!isMTVU()) // MTVU Freaks out if you try to reset it, so let's just let it transfer
			{
				GUNIT_WARN("Gif Path %d - Soft Reset", idx + 1);
				gifTag.Reset();
				gsPack.Reset();
				curSize = curOffset;
				gsPack.offset = curOffset;
			}
			return;
		}
		mtvu.Reset();
		curSize = 0;
		curOffset = 0;
		ResetReadAmount();
		gifTag.Reset();
		gsPack.Reset();
	}

	bool isMTVU() const { return !idx && THREAD_VU1; }
	void ResetReadAmount()
	{
		savedReadAmount = 0;
		mtvu.submitted = 0;
		mtvu.observed = 0;
		mtvu.retired.store(0, std::memory_order_relaxed);
	}

	void SubmitBytes(u32 bytes) { mtvu.submitted += bytes; }

	void RetireBytes(u32 bytes)
	{
		if (bytes != 0)
		{
			const u32 previous = mtvu.retired.load(std::memory_order_relaxed);
			mtvu.retired.store(previous + bytes, std::memory_order_release);
		}
	}

	s32 getReadAmount()
	{
		// Outstanding data is bounded by the path buffer, even when the cursors wrap.
		mtvu.observed = mtvu.retired.load(std::memory_order_acquire);
		return static_cast<s32>(mtvu.submitted - mtvu.observed) + gsPack.readAmount;
	}
	bool hasDataRemaining() const { return curOffset < curSize; }
	bool isDone() const { return isMTVU() ? !mtvu.fakePackets : (!hasDataRemaining() && (state == GIF_PATH_IDLE || state == GIF_PATH_WAIT)); }

	// Waits on the MTGS to process gs packets
	void mtgsReadWait()
	{
		if (IsDevBuild)
		{
			DevCon.WriteLn(Color_Red, "Gif Path[%d] - MTGS Wait! [r=0x%x]", idx + 1, getReadAmount());
			Gif_MTGS_Wait(isMTVU());
			DevCon.WriteLn(Color_Green, "Gif Path[%d] - MTGS Wait! [r=0x%x]", idx + 1, getReadAmount());
			return;
		}
		Gif_MTGS_Wait(isMTVU());
	}

	// Moves packet data to start of buffer
	void RealignPacket()
	{
		GUNIT_LOG("Path Buffer: Realigning packet!");
		const s32 offset = static_cast<s32>(curOffset - gsPack.size);
		const s32 sizeToAdd = static_cast<s32>(curSize - offset);
		s32 intersect = sizeToAdd - offset;
		if (intersect < 0)
		{
			intersect = 0;
		}
		for (;;)
		{
			const s32 frontFree = offset - getReadAmount();
			if (frontFree >= sizeToAdd - intersect)
			{
				break;
			}
			mtgsReadWait();
		}
		if (offset < (s32)buffLimit)
		{ // Needed for correct readAmount values
			if (isMTVU())
			{
				gsPack.readAmount += static_cast<s32>(buffLimit - offset);
			}
			else
			{
				Gif_AddBlankGSPacket(buffLimit - offset, static_cast<GIF_PATH>(idx));
			}
		}
		//DevCon.WriteLn("Realign Packet [%d]", curSize - offset);
		if (intersect)
		{
			memmove(buffer, &buffer[offset], curSize - offset);
		}
		else
		{
			memcpy(buffer, &buffer[offset], curSize - offset);
		}
		curSize -= offset;
		curOffset = gsPack.size;
		gsPack.offset = 0;
	}

	void CopyGSPacketData(u8* pMem, u32 size, bool aligned = false)
	{
		if (curSize + size > buffSize)
		{ // Move gsPack to front of buffer
			GUNIT_LOG("CopyGSPacketData: Realigning packet!");
			RealignPacket();
		}
		// A stale retirement cursor only underestimates available space. Refresh
		// when the producer could catch the reader after wrapping.
		const s32 offset = static_cast<s32>(curOffset - gsPack.size);
		const u32 pending = mtvu.submitted - mtvu.observed + gsPack.readAmount;
		if (offset < 0 || pending > static_cast<u32>(offset))
		{
			WaitForPacketSpace(size);
		}
		pxAssertMsg(curSize + size <= buffSize, "Gif Path Buffer Overflow!");
		memcpy(&buffer[curSize], pMem, size);
		curSize += size;
	}

	void WaitForPacketSpace(u32 size)
	{
		const s32 offset = static_cast<s32>(curOffset - gsPack.size);
		for (;;)
		{
			const s32 readPos = offset - getReadAmount();
			if (readPos >= 0)
			{
				break; // MTGS is reading in back of curOffset
			}
			if ((s32)buffLimit + readPos > (s32)curSize + (s32)size)
			{
				break; // Enough free front space
			}
			mtgsReadWait(); // Let MTGS run to free up buffer space
		}
	}

	template <bool mtvu_path>
	PCSX2_RELEASE_INLINE bool ProcessPackedRegister(u8* data)
	{
		const u8 reg = data[8] & 0x7fu;
		if constexpr (mtvu_path)
		{
			if (reg >= GIF_A_D_REG_SIGNAL && reg <= GIF_A_D_REG_LABEL)
			{
				Gif_HandlerAD_MTVU(data, reg);
			}
			return false;
		}
		else
		{
			// HWREG and reserved slots between the transfer and signal
			// banks have no EE side effects. The GS still gets every word.
			const bool transfer = reg >= GIF_A_D_REG_BITBLTBUF && reg <= GIF_A_D_REG_TRXDIR;
			const bool event = reg >= GIF_A_D_REG_SIGNAL && reg <= GIF_A_D_REG_LABEL;
			return (transfer || event) && !isMTVU() && Gif_HandlerAD(data, reg);
		}
	}

	void AdvanceStalledRegister(u32 first, u32 slot)
	{
		incTag(curOffset, (slot + 1u) * 16u, gsPack.size);
		gifTag.nRegIdx = first + slot;
		gifTag.packedStep();
	}

	template <bool mtvu_path, bool partial = false>
	PCSX2_RELEASE_INLINE bool ProcessPackedRow(u32 ad_mask, u32 first, u32 width)
	{
		for (u32 bits = ad_mask >> first; bits; bits &= bits - 1u)
		{
			const u32 slot = static_cast<u32>(std::countr_zero(bits));
			if (ProcessPackedRegister<mtvu_path>(&buffer[curOffset + slot * 16u]))
			{
				AdvanceStalledRegister(first, slot);
				return true;
			}
		}
		incTag(curOffset, (width - first) * 16u, gsPack.size);
		if constexpr (!partial)
		{
			--gifTag.nLoop;
			if (first)
			{
				gifTag.nRegIdx = 0;
			}
		}
		else
		{
			gifTag.nRegIdx = width;
		}
		return false;
	}

	// The remaining words end before the next row boundary. Only visit
	// A+D slots present in this transfer, leaving nLoop unchanged.
	template <bool mtvu_path>
	PCSX2_RELEASE_INLINE bool ProcessPackedTail(u32 ad_mask)
	{
		const u32 count = (curSize - curOffset) / 16u;
		if (!count || !gifTag.nLoop)
		{
			return false;
		}
		const u32 end = gifTag.nRegIdx + count;
		pxAssert(end < gifTag.nRegs);
		return ProcessPackedRow<mtvu_path, true>(ad_mask & ((1u << end) - 1u), gifTag.nRegIdx, end);
	}

	template <bool mtvu_path>
	PCSX2_RELEASE_INLINE bool ProcessCompleteRows(u32 ad_mask)
	{
		// Commit complete rows together. A stalled SIGNAL consumes its own
		// register, leaving the rest of that row for the next transfer.
		const u32 stride = gifTag.nRegs * 16u;
		u32 cursor = curOffset;
		u32 remaining = gifTag.nLoop;
		const auto commit = [this, &cursor, &remaining]() {
			incTag(curOffset, cursor - curOffset, gsPack.size);
			gifTag.nLoop = remaining;
		};
		if (remaining > 1 && std::has_single_bit(ad_mask))
		{
			const u32 slot = static_cast<u32>(std::countr_zero(ad_mask));
			while (remaining && curSize - cursor >= stride)
			{
				if (ProcessPackedRegister<mtvu_path>(&buffer[cursor + slot * 16u]))
				{
					commit();
					AdvanceStalledRegister(0, slot);
					return true;
				}
				cursor += stride;
				--remaining;
			}
		}
		else
		{
			while (remaining && curSize - cursor >= stride)
			{
				for (u32 bits = ad_mask; bits; bits &= bits - 1u)
				{
					const u32 slot = static_cast<u32>(std::countr_zero(bits));
					if (ProcessPackedRegister<mtvu_path>(&buffer[cursor + slot * 16u]))
					{
						commit();
						AdvanceStalledRegister(0, slot);
						return true;
					}
				}
				cursor += stride;
				--remaining;
			}
		}
		commit();
		return ProcessPackedTail<mtvu_path>(ad_mask);
	}

	// Each word in a one-register A+D tag carries its own destination.
	// An OR below the first handled bank proves all four are drawing-only.
	// Otherwise visit them in order so a second SIGNAL can stop mid-group.
	template <bool mtvu_path>
	PCSX2_RELEASE_INLINE bool ProcessADList(u32 count)
	{
		constexpr u32 first = mtvu_path ? static_cast<u32>(GIF_A_D_REG_SIGNAL) : static_cast<u32>(GIF_A_D_REG_BITBLTBUF);
		u8* const data = &buffer[curOffset];
		u32 i = 0;
		while (i < count)
		{
			if (count - i >= 4)
			{
				const u8* const regs = data + i * 16u + 8u;
				const u32 banks = (regs[0] | regs[16] | regs[32] | regs[48]) & 0x70u;
				if (banks < first)
				{
					i += 4;
					continue;
				}
			}
			const u32 end = i + std::min(count - i, 4u);
			do
			{
				const bool stalled = ProcessPackedRegister<mtvu_path>(data + i * 16u);
				++i;
				if (stalled)
				{
					incTag(curOffset, i * 16u, gsPack.size);
					gifTag.nLoop -= i;
					return true;
				}
			} while (i < end);
		}
		incTag(curOffset, count * 16u, gsPack.size);
		gifTag.nLoop -= count;
		return false;
	}

	// Finish a split row before scanning complete rows.
	template <bool mtvu_path>
	PCSX2_RELEASE_INLINE bool ProcessPackedRows(u32 ad_mask)
	{
		const u32 width = gifTag.nRegs;
		if (curOffset >= curSize)
		{
			return false;
		}
		if (gifTag.nRegIdx >= width)
		{
			return false;
		}
		if (width - 1u >= 16u)
		{
			return false;
		}

		const u32 available = (curSize - curOffset) / 16u;
		if (width == 1)
		{
			return ProcessADList<mtvu_path>(std::min(gifTag.nLoop, available));
		}

		// Find A+D slots once per register list, without expanding save states.
		if (!ad_mask)
		{
#ifdef ARCH_X86
			const __m128i regs = _mm_loadu_si128(reinterpret_cast<const __m128i*>(gifTag.regs));
			ad_mask = static_cast<u32>(_mm_movemask_epi8(_mm_cmpeq_epi8(regs, _mm_set1_epi8(GIF_REG_A_D)))) &
			          ((1u << width) - 1u);
#else
			for (u32 i = 0; i < width; ++i)
			{
				if (gifTag.regs[i] == GIF_REG_A_D)
				{
					ad_mask |= 1u << i;
				}
			}
#endif
		}
		// A single packed row needs no stride loop or subsequent tail scan.
		// Limit the slot mask before reading any word in a split transfer.
		if (available < width - gifTag.nRegIdx)
			return ProcessPackedTail<mtvu_path>(ad_mask);
		if (gifTag.nLoop == 1)
			return ProcessPackedRow<mtvu_path>(ad_mask, gifTag.nRegIdx, width);
		if (gifTag.nRegIdx && gifTag.nLoop && ProcessPackedRow<mtvu_path>(ad_mask, gifTag.nRegIdx, width))
			return true;
		return ProcessCompleteRows<mtvu_path>(ad_mask);
	}

	// If completed a GS packet (with EOP) then set done to true
	// MTVU: This function only should be called called on EE thread
	GS_Packet ExecuteGSPacket(bool& done)
	{
		if (mtvu.fakePackets)
		{ // For MTVU mode...
			mtvu.fakePackets--;
			done = true;
			return mtvu.fakePacket;
		}
		pxAssert(!isMTVU());
		for (;;)
		{
			u32 ad_mask = 0;
			if (!gifTag.isValid)
			{ // Need new Gif Tag
				// We don't have enough data for a Gif Tag
				if (curOffset + 16 > curSize)
				{
					//GUNIT_LOG("Path Buffer: Not enough data for gif tag! [%d]", curSize-curOffset);
					GUNIT_WARN("PATH %d not enough data pre tag, available %d wanted %d", gifRegs.stat.APATH, curSize - curOffset, 16);
					return gsPack;
				}

				// Move packet to start of buffer
				if (curOffset > buffLimit)
				{
					RealignPacket();
				}

				ad_mask = gifTag.setTag(&buffer[curOffset], true);

				state = (GIF_PATH_STATE)(gifTag.tag.FLG + 1);
				GUNIT_WARN("PATH %d New tag State %d FLG %d EOP %d NLOOP %d", gifRegs.stat.APATH, gifRegs.stat.APATH, state, gifTag.tag.FLG, gifTag.tag.EOP, gifTag.tag.NLOOP);
				// We don't have enough data for a complete GS packet
				if (!gifTag.hasAD && curOffset + 16 + gifTag.len > curSize)
				{
					gifTag.isValid = false; // So next time we test again
					GUNIT_WARN("PATH %d not enough data, available %d wanted %d", gifRegs.stat.APATH, curSize - curOffset, 16 + gifTag.len);
					return gsPack;
				}

				incTag(curOffset, 16, gsPack.size); // Tag Size
				gsPack.cycles += static_cast<s32>(2u + gifTag.cycles); // Tag + Len ee-cycles
			}

			if (gifTag.hasAD)
			{ // Only can be true if GIF_FLG_PACKED
				bool dblSIGNAL = ProcessPackedRows<false>(ad_mask);
				while (gifTag.nLoop && !dblSIGNAL)
				{
					if (curOffset + 16 > curSize)
					{
						GUNIT_WARN("PATH %d not enough data AD, available %d wanted %d", gifRegs.stat.APATH, curSize - curOffset, 16);
						return gsPack; // Exit Early
					}
					if (gifTag.curReg() == GIF_REG_A_D)
					{
						dblSIGNAL = ProcessPackedRegister<false>(&buffer[curOffset]);
					}
					incTag(curOffset, 16, gsPack.size); // 1 QWC
					gifTag.packedStep();
				}
				if (dblSIGNAL && !(gifTag.tag.EOP && !gifTag.nLoop))
				{
					GUNIT_WARN("PATH %d early exit (double signal)", gifRegs.stat.APATH);
					return gsPack; // Exit Early
				}
			}
			else
			{
				incTag(curOffset, gifTag.len, gsPack.size); // Data length
			}

			// Reload gif tag next loop
			gifTag.isValid = false;

			if (gifTag.tag.EOP)
			{
				GS_Packet t = gsPack;
				done = true;

				dmaRewind = 0;

				gsPack.Reset();
				gsPack.offset = curOffset;
				GUNIT_WARN("EOP PATH %d", gifRegs.stat.APATH);
				//Path 3 Masking is timing sensitive, we need to simulate its length! (NFSU2/Outrun 2006)

				if ((gifRegs.stat.APATH - 1) == GIF_PATH_3)
				{
					state = GIF_PATH_WAIT;

					if (curSize - curOffset > 0 && (gifRegs.stat.M3R || gifRegs.stat.M3P))
					{
						//Including breaking packets early (Rewind DMA to pick up where left off)
						//but only do this when the path is masked, else we're pointlessly slowing things down.
						dmaRewind = curSize - curOffset;
						curSize = curOffset;
					}
				}
				else
				{
					state = GIF_PATH_IDLE;
				}

				return t; // Complete GS packet
			}
		}
	}

	// MTVU: Gets called on VU XGkicks on MTVU thread
	void ExecuteGSPacketMTVU(u32 drawing_bytes = 0)
	{
		// Move packet to start of buffer
		if (curOffset > buffLimit)
		{
			RealignPacket();
		}
		// A complete XGKICK may already have scanned a prefix of tags
		// without any A+D handlers. Account for those bytes only once.
		pxAssert(drawing_bytes <= curSize - curOffset);
		incTag(curOffset, drawing_bytes, gsPack.size);
		while (curOffset < curSize)
		{
			if (curOffset + 16 > curSize)
			{
				break;
			}
			const u32 ad_mask = gifTag.setTag(&buffer[curOffset], true);

			if (!gifTag.hasAD && curOffset + 16 + gifTag.len > curSize)
			{
				break;
			}
			incTag(curOffset, 16, gsPack.size); // Tag Size

			if (gifTag.hasAD)
			{ // Only can be true if GIF_FLG_PACKED
				ProcessPackedRows<true>(ad_mask);
				while (gifTag.nLoop)
				{
					if (curOffset + 16 > curSize)
					{
						break; // Exit Early
					}
					if (gifTag.curReg() == GIF_REG_A_D)
					{
						ProcessPackedRegister<true>(&buffer[curOffset]);
					}
					incTag(curOffset, 16, gsPack.size); // 1 QWC
					gifTag.packedStep();
				}
			}
			else
			{
				incTag(curOffset, gifTag.len, gsPack.size); // Data length
			}
			if (curOffset >= curSize)
			{
				break;
			}
			if (gifTag.tag.EOP)
			{
				break;
			}
		}
		pxAssert(curOffset == curSize);
		gifTag.isValid = false;
	}

	// MTVU: Gets called after VU1 execution on MTVU thread
	void FinishGSPacketMTVU()
	{
		SubmitBytes(gsPack.size + gsPack.readAmount);
		while (!mtvu.gsPackQueue.push(gsPack))
		{
			;
		}

		gsPack.Reset();
		gsPack.offset = curOffset;
	}

	// MTVU: Gets called by MTGS thread
	GS_Packet GetGSPacketMTVU()
	{
		// FIXME is the error path useful ?
		if (!mtvu.gsPackQueue.empty())
		{
			return mtvu.gsPackQueue.front();
		}

		Console.Error("MTVU: Expected gsPackQueue to have elements!");
		pxAssert(0);
		return GS_Packet(); // gsPack.size will be 0
	}

	// MTVU: Gets called by MTGS thread
	void PopGSPacketMTVU()
	{
		mtvu.gsPackQueue.pop();
	}

	// MTVU: Returns the amount of pending
	// GS Packets that MTGS hasn't yet processed
	u32 GetPendingGSPackets()
	{
		return (u32)mtvu.gsPackQueue.size();
	}
};

struct Gif_Unit
{
	Gif_Path gifPath[3];
	GS_SIGNAL gsSIGNAL; // Stalling Signal
	GS_FINISH gsFINISH; // Finish Signal
	tGIF_STAT& stat;
	s32 lastTranType; // Last Transfer Type; serialized as 32 bits

	Gif_Unit()
		: gsSIGNAL()
		, gsFINISH()
		, stat(gifRegs.stat)
		, lastTranType(GIF_TRANS_INVALID)
	{
		gifPath[0].Init(GIF_PATH_1, Size1MiB * 9, Size1MiB + Size1KiB);
		gifPath[1].Init(GIF_PATH_2, Size1MiB * 9, Size1MiB + Size1KiB);
		gifPath[2].Init(GIF_PATH_3, Size1MiB * 9, Size1MiB + Size1KiB);
	}

	// Enable softReset when resetting during game emulation
	void Reset(bool softReset = false)
	{
		GUNIT_WARN(Color_Red, "Gif Unit Reset!!! [soft=%d]", softReset);
		ResetRegs();
		gsSIGNAL.Reset();
		gsFINISH.Reset();
		gifPath[0].Reset(softReset);
		gifPath[1].Reset(softReset);
		gifPath[2].Reset(softReset);
		if (!softReset)
		{
			lastTranType = GIF_TRANS_INVALID;
		}
		//If the VIF has paused waiting for PATH3, recheck it after the reset has occurred (Eragon)
		if (vif1Regs.stat.VGW)
		{
			if (!(static_cast<u32>(cpuRegs.interrupt) & (1u << static_cast<u32>(DMAC_VIF1))))
			{
				CPU_INT(DMAC_VIF1, 1);
			}
		}
	}

	// Resets Gif HW Regs
	// Warning: Do not mess with the DMA here, the reset does *NOT* touch this.
	void ResetRegs()
	{
		gifRegs.stat.reset();
		gifRegs.ctrl.reset();
		gifRegs.mode.reset();
		CSRreg.FIFO = CSR_FIFO_EMPTY; // This is the GIF unit side FIFO, not DMA!
	}

	// Adds a finished GS Packet to the MTGS ring buffer
	PCSX2_FORCE_INLINE void AddCompletedGSPacket(GS_Packet& gsPack, GIF_PATH path)
	{
		if (gsPack.size == ~0u)
		{
			Gif_AddGSPacketMTVU(gsPack, path);
		}
		else
		{
			Gif_AddCompletedGSPacket(gsPack, path);
		}
		if (PRINT_GIF_PACKET)
		{
			Gif_ParsePacket(gsPack, path);
		}
	}

	struct XgkickPacket
	{
		u32 bytes;
		u16 drawing_bytes;
		bool end;
	};

	// A single-register A+D list often sets texture and drawing state.
	// MTVU only handles SIGNAL, FINISH and LABEL. The GS still receives
	// all of the payload, including every transfer and drawing register.
	static bool NeedsMTVUHandler(const Gif_Tag::HW_Gif_Tag& tag, u32 width, const u8* memory, u32 start)
	{
		if (!tag.ContainsAD(width))
		{
			return false;
		}
		if (width != 1)
		{
			return true;
		}

		for (u32 row = 0; row < tag.NLOOP; ++row)
		{
			const u8 reg = memory[(start + 24u + row * 16u) & 0x3fffu] & 0x7fu;
			if (reg >= GIF_A_D_REG_SIGNAL && reg <= GIF_A_D_REG_LABEL)
			{
				return true;
			}
		}
		return false;
	}

	// Timed kicks advance one tag at a time. A flush scans through EOP.
	static XgkickPacket ScanXgkick(u8* memory, u32 offset, bool flush, bool analyze = false)
	{
		u32 bytes = 0;
		u32 drawing_bytes = 0;
		for (;;)
		{
			Gif_Tag::HW_Gif_Tag tag;
			const u32 start = (offset + bytes) & 0x3fffu;
			if (start > 0x3ff0u) [[unlikely]]
			{
				// A restored unaligned kick can straddle the VU memory boundary.
				const u32 first = 0x4000u - start;
				std::memcpy(&tag, memory + start, first);
				std::memcpy(reinterpret_cast<u8*>(&tag) + first, memory, sizeof(tag) - first);
			}
			else
			{
				std::memcpy(&tag, memory + start, sizeof(tag));
			}
			const u32 width = tag.RegisterCount();
			const u32 length = 16u + tag.PayloadBytes(width);
			if (bytes + length >= 0x4000)
			{
				DevCon.Warning("Gif Unit - GS packet size exceeded VU memory size!");
				return {};
			}
			if (analyze && drawing_bytes == bytes && !NeedsMTVUHandler(tag, width, memory, start))
			{
				drawing_bytes += length;
			}
			bytes += length;
			if (flush && !tag.EOP)
			{
				continue;
			}
			return {bytes, static_cast<u16>(drawing_bytes), tag.EOP != 0};
		}
	}

	// Specify the transfer type you are initiating
	// The return value is the amount of data (in bytes) that was processed
	// If transfer cannot take place at this moment the return value is 0
	u32 TransferGSPacketData(GIF_TRANSFER_TYPE tranType, u8* pMem, u32 size, bool aligned = false)
	{

		if (THREAD_VU1)
		{
			Gif_Path& path1 = gifPath[GIF_PATH_1];
			if (tranType == GIF_TRANS_XGKICK)
			{ // This is on the MTVU thread
				path1.CopyGSPacketData(pMem, size, aligned);
				path1.ExecuteGSPacketMTVU();
				return size;
			}
			if (tranType == GIF_TRANS_MTVU)
			{ // This is on the EE thread
				path1.mtvu.fakePackets++;
				if (CanDoGif())
				{
					Execute(false, true);
				}
				return 0;
			}
		}

		GUNIT_LOG("%s - [path=%d][size=%d]", Gif_TransferStr[(static_cast<u32>(tranType) >> 8u) & 0xfu], (static_cast<u32>(tranType) & 3u) + 1u, size);
		if (size == 0)
		{
			GUNIT_WARN("Gif Unit - Size == 0");
			return 0;
		}
		if (!CanDoGif())
		{
			GUNIT_WARN("Gif Unit - Signal or PSE Set or Dir = GS to EE");
		}
		//pxAssertDev((stat.APATH==0) || checkPaths(1,1,1), "Gif Unit - APATH wasn't cleared?");
		lastTranType = tranType;

		if (tranType == GIF_TRANS_FIFO)
		{
			if (!CanDoPath3())
			{
				DevCon.Warning("Gif Unit - Path 3 FIFO transfer while !CanDoPath3()");
			}
		}
		if (tranType == GIF_TRANS_DMA)
		{
			if (!CanDoPath3())
			{
				if (!Path3Masked())
				{
					stat.P3Q = 1;
				}
				return 0;
			} // DMA Stall
			//if (stat.P2Q) DevCon.WriteLn("P2Q while path 3");
		}
		if (tranType == GIF_TRANS_XGKICK)
		{
			if (!CanDoPath1())
			{
				stat.P1Q = 1;
			} // We always buffer path1 packets
		}
		if (tranType == GIF_TRANS_DIRECT)
		{
			if (!CanDoPath2())
			{
				stat.P2Q = 1;
				return 0;
			} // Direct Stall
		}
		if (tranType == GIF_TRANS_DIRECTHL)
		{
			if (!CanDoPath2HL())
			{
				stat.P2Q = 1;
				return 0;
			} // DirectHL Stall
		}

		gifPath[static_cast<u32>(tranType) & 3u].CopyGSPacketData(pMem, size, aligned);
		size -= Execute(tranType == GIF_TRANS_DMA, false);
		return size;
	}

	// Checks path activity for the given paths
	// Returns an int with a bit enabled if the corresponding
	// path is not finished (needs more data/processing for an EOP)
	PCSX2_FORCE_INLINE int checkPaths(bool p1, bool p2, bool p3, bool checkQ = false)
	{
		u32 ret = 0;
		ret |= static_cast<u32>(p1 && !gifPath[GIF_PATH_1].isDone()) << 0u;
		ret |= static_cast<u32>(p2 && !gifPath[GIF_PATH_2].isDone()) << 1u;
		ret |= static_cast<u32>(p3 && !gifPath[GIF_PATH_3].isDone()) << 2u;
		return static_cast<int>(ret | (checkQ ? static_cast<u32>(checkQueued(p1, p2, p3)) : 0u));
	}

	PCSX2_FORCE_INLINE int checkQueued(bool p1, bool p2, bool p3)
	{
		u32 ret = 0;
		ret |= static_cast<u32>(p1 && stat.P1Q) << 0u;
		ret |= static_cast<u32>(p2 && stat.P2Q) << 1u;
		ret |= static_cast<u32>(p3 && stat.P3Q) << 2u;
		return static_cast<int>(ret);
	}

	// Send processed GS Primitive(s) to the MTGS thread
	// Note: Only does so if current path fully completed all
	// of its given gs primitives (but didn't upload them yet)
	void FlushToMTGS()
	{
		if (!stat.APATH)
		{
			return;
		}
		Gif_Path& path = gifPath[stat.APATH - 1];
		if (path.gsPack.size && !path.gifTag.isValid)
		{
			AddCompletedGSPacket(path.gsPack, (GIF_PATH)(stat.APATH - 1));
			path.gsPack.offset = path.curOffset;
			path.gsPack.size = 0;
		}
	}

	// Processes gif packets and performs path arbitration
	// on EOPs or on Path 3 Images when IMT is set.
	int Execute(bool isPath3, bool isResume)
	{
		if (!CanDoGif())
		{
			DevCon.Error("Gif Unit - Signal or PSE Set or Dir = GS to EE");
			return 0;
		}
		bool didPath3 = false;
		bool path3Check = isPath3;
		int curPath = stat.APATH > 0 ? stat.APATH - 1 : 0; //Init to zero if no path is already set.
		gifPath[2].dmaRewind = 0;
		stat.OPH = 1;

		for (;;)
		{
			if (stat.APATH)
			{ // Some Transfer is happening
				Gif_Path& path = gifPath[stat.APATH - 1];
				bool done = false;
				GS_Packet gsPack = path.ExecuteGSPacket(done);
				if (!done)
				{
					if (stat.APATH == 3 && CanDoP3Slice() && !gsSIGNAL.queued)
					{
						if (!didPath3 && /*!Path3Masked() &&*/ checkPaths(1, 1, 0))
						{ // Path3 slicing
							didPath3 = true;
							stat.APATH = 0;
							stat.IP3 = 1;
							GUNIT_LOG(Color_Magenta, "Gif Unit - Path 3 slicing arbitration");
							if (gsPack.size > 16)
							{ // Packet had other tags which we already processed
								const u32 subOffset = path.gifTag.isValid ? 16 : 0; // if isValid, image-primitive not finished
								gsPack.size -= subOffset; // Remove the image-tag (should be last thing read)
								AddCompletedGSPacket(gsPack, GIF_PATH_3); // Consider current packet complete
								path.gsPack.Reset(); // Reset gs packet info
								path.curOffset -= subOffset; // Start the next GS packet at the image-tag
								path.gsPack.offset = path.curOffset; // Set to image-tag
								path.gifTag.isValid = false; // Reload tag next ExecuteGSPacket()
								pxAssert((s32)path.curOffset >= 0);
								pxAssert(path.state == GIF_PATH_IMAGE);
								GUNIT_LOG(Color_Magenta, "Gif Unit - Sending path 3 sliced gs packet!");
							}
							continue;
						}
					}
					//FlushToMTGS();
					//DevCon.WriteLn("Incomplete GS Packet for path %d, size=%d", stat.APATH, gsPack.size);
					break; // Not finished with GS packet
				}
				//DevCon.WriteLn("Adding GS Packet for path %d", stat.APATH);
				if (path.state == GIF_PATH_WAIT || path.state == GIF_PATH_IDLE)
				{
					AddCompletedGSPacket(gsPack, (GIF_PATH)(stat.APATH - 1));
				}
			}
			if (!gsSIGNAL.queued && !gifPath[0].isDone())
			{
				GUNIT_WARN("Swapping to PATH 1");
				stat.APATH = 1;
				stat.P1Q = 0;
				curPath = 0;
			}
			else if (!gsSIGNAL.queued && !gifPath[1].isDone())
			{
				GUNIT_WARN("Swapping to PATH 2");
				stat.APATH = 2;
				stat.P2Q = 0;
				curPath = 1;
			}
			else if (!gsSIGNAL.queued && !gifPath[2].isDone() && !Path3Masked())
			{
				GUNIT_WARN("Swapping to PATH 3");
				stat.APATH = 3;
				stat.P3Q = 0;
				stat.IP3 = 0;
				curPath = 2;
				path3Check = true;
			}
			else
			{
				GUNIT_WARN("Finished Processing");
				// If PATH3 was stalled due to another transfer but the DMA ended, it'll never check this
				// So lets quickly check if it's currently set to path3
				if (stat.APATH == 3 || path3Check)
				{
					gifCheckPathStatus(true);
				}
				else
				{
					if (vif1Regs.stat.VGW)
					{
						// Check if VIF is in a cycle or is currently "idle" waiting for GIF to come back.
						if (!(static_cast<u32>(cpuRegs.interrupt) & (1u << static_cast<u32>(DMAC_VIF1))))
						{
							CPU_INT(DMAC_VIF1, 1);
						}
					}

					stat.APATH = 0;
					stat.OPH = 0;
				}

				break;
			}
		}
		//Some loaders/Refresh Rate selectors and things dont issue "End of Packet" commands
		//So we look and see if the end of the last tag is all there, if so, stick it in the buffer for the GS :)
		//(Invisible Screens on Terminator 3 and Growlanser 2/3)
		if (gifPath[curPath].curOffset == gifPath[curPath].curSize)
		{
			FlushToMTGS();
		}

		// A pending FINISH must latch even while masked. A previously latched
		// event can also become deliverable when the guest unmasks it.
		if ((gsFINISH.gsFINISHPending || (!gsFINISH.gsFINISHFired && CSRreg.FINISH && !GSIMR.FINISHMSK)) &&
			!checkPaths(stat.APATH != 1, stat.APATH != 2, stat.APATH != 3, true))
		{
			Gif_FinishIRQ();
		}

		//Path3 can rewind the DMA, so we send back the amount we go back!
		if (isPath3)
		{
			return static_cast<int>(gifPath[2].dmaRewind);
		}
		else
		{
			return 0;
		}
	}

	// XGkick
	bool CanDoPath1() const
	{
		return (stat.APATH == 0 || stat.APATH == 1 || (stat.APATH == 3 && CanDoP3Slice())) && CanDoGif();
	}
	// Direct
	bool CanDoPath2() const
	{
		return (stat.APATH == 0 || stat.APATH == 2 || (stat.APATH == 3 && CanDoP3Slice())) && CanDoGif();
	}
	// DirectHL
	bool CanDoPath2HL() const
	{
		return (stat.APATH == 0 || stat.APATH == 2) && CanDoGif();
	}
	// Gif DMA
	bool CanDoPath3() const
	{
		return ((stat.APATH == 0 && !Path3Masked()) || stat.APATH == 3) && CanDoGif();
	}

	bool CanDoP3Slice() const { return stat.IMT == 1 && gifPath[GIF_PATH_3].state == GIF_PATH_IMAGE; }
	bool CanDoGif() const { return stat.PSE == 0 && stat.DIR == 0 && gsSIGNAL.queued == 0; }
	//Mask stops the next packet which hasnt started from transferring
	bool Path3Masked() const { return ((stat.M3R || stat.M3P) && (gifPath[GIF_PATH_3].state == GIF_PATH_IDLE || gifPath[GIF_PATH_3].state == GIF_PATH_WAIT)); }

	void PrintInfo(bool printP1 = 1, bool printP2 = 1, bool printP3 = 1)
	{
		const u32 a = checkPaths(1, 1, 1), b = checkQueued(1, 1, 1);
		(void)a; // Don't warn about unused variable
		(void)b;
		GUNIT_LOG("Gif Unit - LastTransfer = %s, Paths = [%d,%d,%d], Queued = [%d,%d,%d]",
			Gif_TransferStr[(static_cast<u32>(lastTranType) >> 8u) & 0xfu],
			!!(a & 1), !!(a & 2), !!(a & 4), !!(b & 1), !!(b & 2), !!(b & 4));
		GUNIT_LOG("Gif Unit - [APATH = %d][Signal = %d][PSE = %d][DIR = %d]",
			stat.APATH, gsSIGNAL.queued, stat.PSE, stat.DIR);
		GUNIT_LOG("Gif Unit - [CanDoGif = %d][CanDoPath3 = %d][CanDoP3Slice = %d]",
			CanDoGif(), CanDoPath3(), CanDoP3Slice());
		if (printP1)
		{
			PrintPathInfo(GIF_PATH_1);
		}
		if (printP2)
		{
			PrintPathInfo(GIF_PATH_2);
		}
		if (printP3)
		{
			PrintPathInfo(GIF_PATH_3);
		}
	}

	void PrintPathInfo(GIF_PATH path)
	{
		GUNIT_LOG("Gif Path %d - [hasData = %d][state = %d]", path,
			gifPath[path].hasDataRemaining(), gifPath[path].state);
	}
};

extern Gif_Unit gifUnit;
