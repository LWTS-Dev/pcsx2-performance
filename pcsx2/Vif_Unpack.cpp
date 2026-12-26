// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "Common.h"
#include "Vif.h"
#include "Vif_Dma.h"
#include "Vif_Dynarec.h"
#include "MTVU.h"

#include <cstring>

enum UnpackOffset : u8
{
	OFFSET_X = 0,
	OFFSET_Y = 1,
	OFFSET_Z = 2,
	OFFSET_W = 3
};

static PCSX2_FORCE_INLINE u32 setVifRow(vifStruct& vif, u32 reg, u32 data)
{
	vif.MaskRow._u32[reg] = data;
	return data;
}

template <uint idx, bool doMask>
static PCSX2_FORCE_INLINE int unpackMask(u32 offnum)
{
	if constexpr (!doMask)
	{
		return 0;
	}

	const vifStruct& vif = MTVU_VifX;
	const VIFregisters& regs = MTVU_VifXRegs;
	const u32 row = std::min(static_cast<u32>(vif.cl), 3u);
	return (regs.mask >> (row * 8 + offnum * 2)) & 3u;
}

// cycle derives from vif.cl
// mode derives from vifRegs.mode
template <uint idx, uint mode, bool doMask>
static PCSX2_RELEASE_INLINE void writeXYZW(u32 offnum, u32& dest, u32 data)
{
	const int n = unpackMask<idx, doMask>(offnum);
	vifStruct& vif = MTVU_VifX;

	// Four possible types of masking are handled below:
	//   0 - Data
	//   1 - MaskRow
	//   2 - MaskCol
	//   3 - Write protect

	switch (n)
	{
		case 0:
			switch (mode)
			{
				case 1:
					dest = data + vif.MaskRow._u32[offnum];
					break;
				case 2:
					dest = setVifRow(vif, offnum, vif.MaskRow._u32[offnum] + data);
					break;
				case 3:
					dest = setVifRow(vif, offnum, data);
					break;
				default:
					dest = data;
					break;
			}
			break;
		case 1:
			dest = vif.MaskRow._u32[offnum];
			break;
		case 2:
			dest = vif.MaskCol._u32[std::min(vif.cl, 3)];
			break;
		case 3:
		default:
			break;
	}
}
#define tParam idx, mode, doMask

template <uint idx, uint mode, bool doMask, class T>
static void UNPACK_S(void* output, const void* input)
{
	u32* const dest = static_cast<u32*>(output);
	T src[1];
	std::memcpy(src, input, sizeof(src));
	const u32 data = static_cast<u32>(src[0]);

	//S-# will always be a complete packet, no matter what. So we can skip the offset bits
	writeXYZW<tParam>(OFFSET_X, *(dest + 0), data);
	writeXYZW<tParam>(OFFSET_Y, *(dest + 1), data);
	writeXYZW<tParam>(OFFSET_Z, *(dest + 2), data);
	writeXYZW<tParam>(OFFSET_W, *(dest + 3), data);
}

// The PS2 console actually writes v1v0v1v0 for all V2 unpacks -- the second v1v0 pair
// being officially "indeterminate" but some games very much depend on it.
template <uint idx, uint mode, bool doMask, class T>
static void UNPACK_V2(void* output, const void* input)
{
	u32* const dest = static_cast<u32*>(output);
	T src[2];
	std::memcpy(src, input, sizeof(src));
	writeXYZW<tParam>(OFFSET_X, *(dest + 0), src[0]);
	writeXYZW<tParam>(OFFSET_Y, *(dest + 1), src[1]);
	writeXYZW<tParam>(OFFSET_Z, *(dest + 2), src[0]);
	writeXYZW<tParam>(OFFSET_W, *(dest + 3), src[1]);
}

// V3 and V4 unpacks both use the V4 unpack logic, even though most of the OFFSET_W fields
// during V3 unpacking end up being overwritten by the next unpack.  This is confirmed real
// hardware behavior that games such as Ape Escape 3 depend on.
template <uint idx, uint mode, bool doMask, class T>
static void UNPACK_V4(void* output, const void* input)
{
	u32* const dest = static_cast<u32*>(output);
	T src[4];
	std::memcpy(src, input, sizeof(src));
	writeXYZW<tParam>(OFFSET_X, *(dest + 0), src[0]);
	writeXYZW<tParam>(OFFSET_Y, *(dest + 1), src[1]);
	writeXYZW<tParam>(OFFSET_Z, *(dest + 2), src[2]);
	writeXYZW<tParam>(OFFSET_W, *(dest + 3), src[3]);
}

// V4_5 unpacks do not support the MODE register, and act as mode==0 always.
template <uint idx, bool doMask>
static void UNPACK_V4_5(void* output, const void* src)
{
	u32* const dest = static_cast<u32*>(output);
	u16 packed;
	std::memcpy(&packed, src, sizeof(packed));
	const u32 data = packed;

	writeXYZW<idx, 0, doMask>(OFFSET_X, *(dest + 0), ((data & 0x001fu) << 3u));
	writeXYZW<idx, 0, doMask>(OFFSET_Y, *(dest + 1), ((data & 0x03e0u) >> 2u));
	writeXYZW<idx, 0, doMask>(OFFSET_Z, *(dest + 2), ((data & 0x7c00u) >> 7u));
	writeXYZW<idx, 0, doMask>(OFFSET_W, *(dest + 3), ((data & 0x8000u) >> 8u));
}

static void UNPACK_INVALID(void*, const void*)
{
	Console.Warning("Vpu/Vif: Invalid Unpack");
}

// =====================================================================================================

// --------------------------------------------------------------------------------------
//  Main table for function unpacking.
// --------------------------------------------------------------------------------------
#define UnpackFuncSet(vt, idx, mode, usn, doMask) \
	UNPACK_##vt<idx, mode, doMask, u32>, \
		UNPACK_##vt<idx, mode, doMask, usn##16>, \
		UNPACK_##vt<idx, mode, doMask, usn##8>

#define UnpackV4_5set(idx, doMask) \
	UNPACK_V4_5<idx, doMask>

#define UnpackModeSet(idx, mode) \
	UnpackFuncSet(S, idx, mode, s, 0), UNPACK_INVALID, \
		UnpackFuncSet(V2, idx, mode, s, 0), UNPACK_INVALID, \
		UnpackFuncSet(V4, idx, mode, s, 0), UNPACK_INVALID, \
		UnpackFuncSet(V4, idx, mode, s, 0), UnpackV4_5set(idx, 0), \
\
		UnpackFuncSet(S, idx, mode, s, 1), UNPACK_INVALID, \
		UnpackFuncSet(V2, idx, mode, s, 1), UNPACK_INVALID, \
		UnpackFuncSet(V4, idx, mode, s, 1), UNPACK_INVALID, \
		UnpackFuncSet(V4, idx, mode, s, 1), UnpackV4_5set(idx, 1), \
\
		UnpackFuncSet(S, idx, mode, u, 0), UNPACK_INVALID, \
		UnpackFuncSet(V2, idx, mode, u, 0), UNPACK_INVALID, \
		UnpackFuncSet(V4, idx, mode, u, 0), UNPACK_INVALID, \
		UnpackFuncSet(V4, idx, mode, u, 0), UnpackV4_5set(idx, 0), \
\
		UnpackFuncSet(S, idx, mode, u, 1), UNPACK_INVALID, \
		UnpackFuncSet(V2, idx, mode, u, 1), UNPACK_INVALID, \
		UnpackFuncSet(V4, idx, mode, u, 1), UNPACK_INVALID, \
		UnpackFuncSet(V4, idx, mode, u, 1), UnpackV4_5set(idx, 1)

alignas(16) const UNPACKFUNCTYPE VIFfuncTable[2][4][4 * 4 * 2 * 2] =
	{
		{{UnpackModeSet(0, 0)},
			{UnpackModeSet(0, 1)},
			{UnpackModeSet(0, 2)},
			{UnpackModeSet(0, 3)}},

		{{UnpackModeSet(1, 0)},
			{UnpackModeSet(1, 1)},
			{UnpackModeSet(1, 2)},
			{UnpackModeSet(1, 3)}}};

//----------------------------------------------------------------------------
// Unpack Setup Code
//----------------------------------------------------------------------------

template <int idx>
static PCSX2_FORCE_INLINE void vifStartQueuedProgram(vifStruct& vifX)
{
	// Each new program resets the delay. Once due, retry on every UNPACK
	// until dispatch succeeds, even if a GIF wait outlasts the fourth packet.
	if (!vifX.queued_program)
	{
		return;
	}
	if (vifX.unpackcalls < 3)
	{
		++vifX.unpackcalls;
		return;
	}
	vifExecQueue(idx);
}

static PCSX2_FORCE_INLINE u32 vifUnpackCount(const VIFregisters& regs)
{
	const u32 num = (regs.code >> 16) & 0xff;
	return num ? num : 256;
}

static PCSX2_FORCE_INLINE u32 vifUnpackWords(const vifStruct& vif, const VIFregisters& regs, u32 count)
{
	const u32 bytes = nVifT[static_cast<u32>(vif.cmd) & 15u];
	const u32 width = regs.cycle.wl ? regs.cycle.wl : 256u;
	const u32 read = regs.cycle.cl;
	if (read < width && count > read)
	{
		// A single fill cycle needs exactly CL inputs. Avoid a variable
		// divide for short packets, including WL=0 (256).
		count = count <= width ? read : count / width * read + std::min(count % width, read);
	}
	return (count * bytes + 3u) >> 2;
}

template <int idx>
static void vifUnpackSetup()
{
	vifStruct& vifX = GetVifX;
	vifStartQueuedProgram<idx>(vifX);
	nVif[idx].bSize = 0;

	vifX.usn = (vifXRegs.code >> 14u) & 0x01u;
	const u32 vifNum = vifUnpackCount(vifXRegs);
	vifXRegs.num = vifNum;

	// This is for use when XGKick is synced as VIF can overwrite XG Kick data as it's transferring out
	// Test with Aggressive Inline Skating, or K-1 Premium 2005 Dynamite!
	// VU currently flushes XGKICK on VU1 end so no need for this, yet
	/*if (idx == 1 && VU1.xgkickenable && !(VU0.VI[REG_TPC].UL & 0x100))
	{
		// Catch up first, then the unpack cycles
		vuXGKICKTransfer(cpuRegs.cycle - VU1.xgkicklastcycle, false);
		vuXGKICKTransfer(vifNum * 2, false);
	}*/

	// Traditional-style way of calculating the gsize, based on VN/VL parameters.
	// Useful when VN/VL are known template params, but currently they are not so we use
	// the LUT instead (for now).
	//uint vl = vifX.cmd & 0x03;
	//uint vn = (vifX.cmd >> 2) & 0x3;
	//uint gsize = ((32 >> vl) * (vn+1)) / 8;

	vifX.tag.size = vifUnpackWords(vifX, vifXRegs, vifNum);

	u32 addr = vifXRegs.code;
	if (idx && ((addr >> 15u) & 1u))
	{
		addr += vif1Regs.tops;
	}
	vifX.tag.addr = (addr << 4u) & (idx ? 0x3ff0u : 0xff0u);

	VIF_LOG("Unpack VIF%x, QWC %x tagsize %x", idx, vifNum, vifX.tag.size);

	vifX.cl = 0;
	vifX.tag.cmd = vifX.cmd;
	GetVifX.pass = 1;

	//Ugh things are never easy.
	//Alright, in most cases with V2 and V3 we only need to know if its offset 32bits.
	//However in V3-16 if the data it requires ends on a QW boundary of the source data
	//the W vector becomes 0, so we need to know how far through the current QW the data begins.
	//same happens with V3 8
	vifX.start_aligned = 4 - ((vifX.vifpacketsize - 1) & 0x3u);
	//DevCon.Warning("Aligned %d packetsize at data start %d", vifX.start_aligned, vifX.vifpacketsize - 1);
}

alignas(16) nVifStruct nVif[2];

// Cycle selection is data, shared by all generated unpack functions.
alignas(16) nVifCall nVifUpk[2 * 2 * 16];

// Number of bytes of data in the source stream needed for each vector.
// [equivalent to ((32 >> VL) * (VN+1)) / 8]
alignas(16) const u8 nVifT[16] = {
	4, // S-32
	2, // S-16
	1, // S-8
	0, // ----
	8, // V2-32
	4, // V2-16
	2, // V2-8
	0, // ----
	12, // V3-32
	6, // V3-16
	3, // V3-8
	0, // ----
	16, // V4-32
	8, // V4-16
	4, // V4-8
	2, // V4-5
};

// ----------------------------------------------------------------------------
template <int idx, bool doMode, bool isFill>
PCSX2_RELEASE_INLINE void nVifUnpackLoop(const u8* data);

typedef void FnType_VifUnpackLoop(const u8* data);
typedef FnType_VifUnpackLoop* Fnptr_VifUnpackLoop;

// Unpacks Until 'Num' is 0
alignas(16) static const Fnptr_VifUnpackLoop UnpackLoopTable[2][2][2] = {
	{
		{nVifUnpackLoop<0, 0, 0>, nVifUnpackLoop<0, 0, 1>},
		{nVifUnpackLoop<0, 1, 0>, nVifUnpackLoop<0, 1, 1>},
	},
	{
		{nVifUnpackLoop<1, 0, 0>, nVifUnpackLoop<1, 0, 1>},
		{nVifUnpackLoop<1, 1, 0>, nVifUnpackLoop<1, 1, 1>},
	},
};
// ----------------------------------------------------------------------------

void resetNewVif(int idx)
{
	// Safety Reset : Reassign all VIF structure info, just in case the VU1 pointers have
	// changed for some reason.

	nVif[idx].idx = idx;
	nVif[idx].bSize = 0;
	std::memset(nVif[idx].buffer, 0, sizeof(nVif[idx].buffer));

	if (newVifDynaRec)
	{
		dVifReset(idx);
	}
}

void releaseNewVif(int idx)
{
}

static PCSX2_FORCE_INLINE u8* getVUptr(uint idx, int offset)
{
	return reinterpret_cast<u8*>(vuRegs[idx].Mem + (static_cast<u32>(offset) & (idx ? 0x3ff0u : 0xff0u)));
}

static PCSX2_FORCE_INLINE void vifAccountPartialUnpack(const vifStruct& vif, VIFregisters& regs, u32 bufferedBytes, u32 wl)
{
	// Fragments can end inside a vector or a fill cycle.
	const u32 vectorBytes = nVifT[static_cast<u32>(vif.cmd) & 0x0fu];
	const u32 cl = regs.cycle.cl;
	const u32 total = vifUnpackCount(regs);
	u32 written = vectorBytes ? bufferedBytes / vectorBytes : 0;
	if (cl && cl < wl && written >= cl)
	{
		written += (written / cl) * (wl - cl);
	}
	regs.num = total - std::min(written, total);
}

// Fill cycles may sample one extra vector. Grouped S/V2 reads touch
// four elements and V3 can read one extra word. Keep all speculative
// reads within the staged packet and away from the next worker header.
static PCSX2_FORCE_INLINE u32 VifUnpackTail(u32 format, u32 total, bool fill)
{
	if (fill)
	{
		return std::min(16u, 4096u - total);
	}
	if (format < 8)
	{
		const u32 group_bytes = 16u >> (format & 3u);
		return (0u - total) & (group_bytes - 1u);
	}
	return format <= 10 ? std::min(4u, 4096u - total) : 0u;
}

template <int idx>
static PCSX2_FORCE_INLINE void vifExecuteUnpack(vifStruct& vif, VIFregisters& regs, const u8* data, u32 size,
	u32 remaining_words, bool isFill)
{
	nVifStruct& v = nVif[idx];
	// A protected lane consumes input but cannot change VU RAM or ROW,
	// including in modes 2 and 3. Check only the rows this packet visits.
	// The caller still completes NUM, packet size, pass and IRQ accounting.
	if ((vif.cmd & 0x10u) && (regs.mask & 0xffu) == 0xffu)
	{
		const u32 active = VifMaskCoverage(regs);
		if ((regs.mask & active) == active)
		{
			return;
		}
	}

	const bool local = !idx || !THREAD_VU1;
	// A single S-32 word fills all four lanes. Leave threaded transfers
	// in the queue so they stay ordered with VU1 execution.
	if (local && size == sizeof(u32) && !v.bSize && regs.num == 1 && regs.mode == 0 &&
		(vif.cmd & 0x6fu) == 0x60u && !ActiveUnpackMask(vif.cmd, regs))
	{
		u32 word;
		std::memcpy(&word, data, sizeof(word));
		const u32 vector[4] = {word, word, word, word};
		std::memcpy(getVUptr(idx, vif.tag.addr), vector, sizeof(vector));
		return;
	}

	// V4-32 is already in VU layout. Resolve both intact and split packets
	// before calculating speculative read padding or entering the unpack JIT.
	const u32 total = size + v.bSize;
	const bool copy = newVifDynaRec && total == regs.num * 16u && IsContiguousVifCopy(vif, regs);
	if (copy)
	{
		if (!local)
		{
			vu1Thread.VifUnpack(vif, regs, data, size, v.buffer, v.bSize, 0, true);
			return;
		}
		const u32 address = vif.tag.addr & ~15u;
		if (v.bSize)
		{
			CopyVifBytes<idx>(address, v.buffer, v.bSize);
		}
		CopyVifBytes<idx>(address + v.bSize, data, size);
		return;
	}

	const u32 tail = VifUnpackTail(static_cast<u32>(vif.cmd) & 15u, total, isFill && regs.num > regs.cycle.cl);
	const u32 available = std::min(remaining_words, tail / 4) * 4;
	if (local)
	{
		if (v.bSize || available < tail)
		{
			std::memcpy(v.buffer + v.bSize, data, size + available);
			std::memset(v.buffer + total + available, 0, tail - available);
			data = v.buffer;
		}
		if (newVifDynaRec)
		{
			dVifUnpack<idx>(data, isFill);
		}
		else
		{
			nVifUnpack(idx, data, regs.mode, isFill);
		}
	}
	else
	{
		// Assemble split transfers directly in the reserved worker packet.
		vu1Thread.VifUnpack(vif, regs, data, size + available, v.buffer, v.bSize, tail - available, false);
	}
}


template <int idx>
static int nVifUnpack(const u8* data, u32 available_words)
{
	nVifStruct& v = nVif[idx];
	vifStruct& vif = GetVifX;
	VIFregisters& vifRegs = vifXRegs;

	const uint wl = vifRegs.cycle.wl ? vifRegs.cycle.wl : 256;
	const uint ret = std::min(available_words, vif.tag.size);
	const bool isFill = (vifRegs.cycle.cl < wl);
	pxAssert(v.bSize <= sizeof(v.buffer) && vif.tag.size <= (sizeof(v.buffer) - v.bSize) / 4);
	const u32 size = ret << 2u;

	if (ret == vif.tag.size) // Full Transfer
	{
		if (v.bSize) // Last transfer was partial
		{
			vif.cl = 0;
			vifRegs.num = vifUnpackCount(vifRegs);
		}

		vifExecuteUnpack<idx>(vif, vifRegs, data, size, available_words - ret, isFill);

		vif.pass = 0;
		vif.tag.size = 0;
		vif.cmd = 0;
		vifRegs.num = 0;
		v.bSize = 0;
	}
	else // Partial Transfer
	{
		memcpy(&v.buffer[v.bSize], data, size);
		v.bSize += size;
		vif.tag.size -= ret;

		// We need to provide accurate accounting of the NUM register, in case games decided
		// to read back from it mid-transfer.  Since so few games actually use partial transfers
		// of VIF unpacks, this code should not be any bottleneck.

		vifAccountPartialUnpack(vif, vifRegs, v.bSize, wl);
	}

	return ret;
}

template <int idx>
int vifUnpackCommand(int pass, const u32* data)
{
	const vifStruct& vif = GetVifX;
	if (pass == 0)
	{
		// Alignment depends on the command word still being counted at setup.
		vifUnpackSetup<idx>();
		if (vif.vifpacketsize <= 1)
		{
			return 1;
		}
		if (vif.vifstalled.enabled)
		{
			return 1;
		}
		return 1 + nVifUnpack<idx>(reinterpret_cast<const u8*>(data + 1), vif.vifpacketsize - 1u);
	}
	// After a save-state load the partial buffer and hardware registers
	// come from different entries. Validate their combined span before
	// giving a resumed packet to the JIT. Fresh commands skip this work.
	const VIFregisters& regs = vifXRegs;
	const u32 buffered = nVif[idx].bSize;
	const u32 count = vifUnpackCount(regs);
	const u32 words = vifUnpackWords(vif, regs, count);
	if (vif.tag.size > words || buffered != (words - vif.tag.size) * 4u || (!buffered && regs.num != count)) [[unlikely]]
	{
		const u32 consumed = std::min(vif.tag.size, vif.vifpacketsize);
		GetVifX.pass = 0;
		GetVifX.tag.size = 0;
		GetVifX.cmd = 0;
		vifXRegs.num = 0;
		nVif[idx].bSize = 0;
		return static_cast<int>(consumed);
	}
	return nVifUnpack<idx>(reinterpret_cast<const u8*>(data), vif.vifpacketsize);
}

template int vifUnpackCommand<0>(int pass, const u32* data);
template int vifUnpackCommand<1>(int pass, const u32* data);

// VIF0 and threaded VIF1 can fall back to these routines concurrently.
// Keep the four mask rows on the caller's stack, outside saved state.
static void SetUnpackMasks(VifUnpackMask (&masks)[4], const vifStruct& vif, u32 selectors, const VIFregisters& regs)
{
	// Prepare only rows this packet reaches. WL=0 encodes 256.
	const u32 width = regs.cycle.wl ? regs.cycle.wl : 256u;
	const u32 rows = std::min(4u, std::min(width, regs.num));
	for (u32 row = 0; row < rows; ++row)
	{
		VifUnpackMask& mask = masks[row];
		for (u32 lane = 0; lane < 4; ++lane, selectors >>= 2)
		{
			const u32 mode = selectors & 3u;
			mask.input[lane] = mode == 0 ? 0xffffffffu : 0;
			mask.protect[lane] = mode == 3 ? 0xffffffffu : 0;
			mask.replacement[lane] = mode == 1 ? vif.MaskRow._u32[lane] :
			                         mode == 2 ? vif.MaskCol._u32[row] :
			                                     0;
		}
	}
}

// ----------------------------------------------------------------------------
//  Unpacking Optimization notes:
// ----------------------------------------------------------------------------
// Some games send a LOT of single-cycle packets (God of War, SotC, TriAce games, etc),
// so we always need to be weary of keeping loop setup code optimized.  It's not always
// a "win" to move code outside the loop, like normally in most other loop scenarios.
//
// The biggest bottleneck of the current code is the call/ret needed to invoke the SSE
// unpackers.  A better option is to generate the entire vifRegs.num loop code as part
// of the SSE template, and inline the SSE code into the heart of it.  This both avoids
// the call/ret and opens the door for resolving some register dependency chains in the
// current emitted functions.  (this is what zero's SSE does to get it's final bit of
// speed advantage over the new vif). --air
//
// The BEST optimizatin strategy here is to use data available to us from the UNPACK dispatch
// -- namely the unpack type and mask flag -- in combination mode and usn values -- to
// generate ~600 special versions of this function.  But since it's an interpreter, who gives
// a crap?  Really? :p
//

template <bool isFill>
static PCSX2_FORCE_INLINE void vifAdvanceUnpack(vifStruct& vif, const VIFregisters& vifRegs, u8 vSize, const u8*& data, int skipSize)
{
	if (isFill)
	{
		if (vif.cl <= vifRegs.cycle.cl)
		{
			data += vSize;
		}
		else
		{
			if (vif.cl == vifRegs.cycle.wl)
			{
				vif.cl = 0;
			}
		}
	}
	else
	{
		data += vSize;
		if (vif.cl >= vifRegs.cycle.wl)
		{
			vif.tag.addr += skipSize;
			vif.cl = 0;
		}
	}
}

// The native unpacker falls back here when a row or skip crosses VU
// memory. Preserve the final skip even when the last row is complete.
template <int idx>
static void CopyVifRows(vifStruct& vif, VIFregisters& regs, const u8* data)
{
	const u32 width = regs.cycle.wl;
	const u32 stride = regs.cycle.cl;
	pxAssert(width && stride >= width && vif.cl == 0);
	if (width == 1)
	{
		// Each aligned quadword fits even at the last address. Inline the
		// fixed-size copy instead of calling memcpy for every skipped row.
		constexpr u32 mask = idx ? 0x3ff0u : 0xff0u;
		u8* const memory = vuRegs[idx].Mem;
		u32 address = vif.tag.addr;
		for (u32 i = 0; i < regs.num; ++i)
		{
			std::memcpy(memory + (address & mask), data + i * 16u, 16);
			address += stride * 16u;
		}
		vif.tag.addr = address;
		regs.num = 0;
		return;
	}
	while (regs.num >= width)
	{
		CopyVifBytes<idx>(vif.tag.addr & ~15u, data, width * 16u);
		vif.tag.addr += stride * 16u;
		data += width * 16u;
		regs.num -= width;
	}
	vif.cl = static_cast<int>(regs.num);
	if (regs.num)
	{
		CopyVifBytes<idx>(vif.tag.addr & ~15u, data, regs.num * 16u);
		vif.tag.addr += regs.num * 16u;
		regs.num = 0;
	}
}

template <int idx, bool doMode, bool isFill>
PCSX2_RELEASE_INLINE void nVifUnpackLoop(const u8* data)
{

	vifStruct& vif = MTVU_VifX;
	VIFregisters& vifRegs = MTVU_VifXRegs;

	// Setup expands NUM=0 to 256. Reject invalid restored commands
	// before decrementing an empty count or calling a reserved format.
	const u32 command = static_cast<u32>(vif.cmd);
	const u32 format = command & 15u;
	const u8 vSize = nVifT[format];
	if (!vSize) [[unlikely]]
	{
		return;
	}
	if (vifRegs.num - 1u >= 256u) [[unlikely]]
	{
		return;
	}

	const int skipSize = (vifRegs.cycle.cl - vifRegs.cycle.wl) * 16;
	const u32 selectors = ActiveUnpackMask(command, vifRegs);
	if constexpr (!doMode && !isFill)
	{
		const bool plain_rows = format == 12 && !selectors && vifRegs.cycle.wl && vifRegs.cycle.cl >= vifRegs.cycle.wl && !vif.cl;
		if (plain_rows)
		{
			CopyVifRows<idx>(vif, vifRegs, data);
			return;
		}
	}

	const u32 op = (vif.usn ? 32u : 0u) | (selectors ? 16u : 0u) | format;
	const nVifCall unpack = nVifUpk[op];
	const UNPACKFUNCTYPE ft = VIFfuncTable[idx][vifRegs.mode & 3u][op];
	VifUnpackMask masks[4];
	if (!doMode && selectors)
	{
		SetUnpackMasks(masks, vif, selectors, vifRegs);
	}

	pxAssume(vif.cl == 0);
	do
	{
		u8* dest = getVUptr(idx, vif.tag.addr);
		if constexpr (doMode)
		{
			ft(dest, data);
		}
		else
		{
			unpack(dest, data, selectors ? &masks[std::min(vif.cl, 3)] : nullptr);
		}

		vif.tag.addr += 16;
		--vifRegs.num;
		++vif.cl;
		vifAdvanceUnpack<isFill>(vif, vifRegs, vSize, data, skipSize);
	} while (vifRegs.num);
}

PCSX2_FORCE_INLINE void nVifUnpack(int idx, const u8* data, uint mode, bool isFill)
{
	UnpackLoopTable[idx][!!mode][isFill](data);
}
