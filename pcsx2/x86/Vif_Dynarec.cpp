// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "Vif_UnpackSSE.h"
#include "MTVU.h"
#include "GS/MultiISA.h"
#include <immintrin.h>
#include "common/Perf.h"
#include "common/StringUtil.h"

void dVifReset(int idx)
{
	nVif[idx].vifBlocks.reset();

	const size_t offset = idx ? HostMemoryMap::VIF1recOffset : HostMemoryMap::VIF0recOffset;
	const size_t size = idx ? HostMemoryMap::VIF1recSize : HostMemoryMap::VIF0recSize;
	nVif[idx].recWritePtr = SysMemory::GetCodePtr(offset);
	nVif[idx].recEndPtr = nVif[idx].recWritePtr + (size - Size256KiB);
}

void dVifRelease(int idx)
{
	nVif[idx].vifBlocks.clear();
}

VifUnpackSSE_Dynarec::VifUnpackSSE_Dynarec(const nVifStruct& vif_, const nVifBlock& vifBlock_)
	: vifPtr(rax)
	, v(vif_)
	, vB(vifBlock_)
{
	const int wl = vB.wl ? vB.wl : 256; //0 is taken as 256 (KH2)
	isFill = (vB.cl < wl);
	usn = (vB.upkType >> 5) & 1;
	doMask = (vB.upkType >> 4) & 1;
	doMode = vB.mode & 3;
	IsAligned = vB.aligned;
	vCL = 0;
}

PCSX2_FORCE_INLINE void makeMergeMask(u32& x)
{
	x = ((x & 0x40) >> 6) | ((x & 0x10) >> 3) | (x & 4) | ((x & 1) << 3);
}

PCSX2_FORCE_INLINE void VifUnpackSSE_Dynarec::SetMasks(int cS) const
{
	//This could have ended up copying the row when there was no row to write.1810080
	const u32 m0 = vB.mask; //The actual mask example 0x03020100
	const u32 m3 = ((m0 & 0xaaaaaaaa) >> 1) & ~m0; //all the upper bits, so our example 0x01010000 & 0xFCFDFEFF = 0x00010000 just the cols (shifted right for maskmerge)
	const u32 m2 = (m0 & 0x55555555) & (~m0 >> 1); // 0x1000100 & 0xFE7EFF7F = 0x00000100 Just the row

	if ((doMask && m2) || doMode)
	{
		xMOVAPS(rowReg, ptr128[vifPtr + (sptr)offsetof(vifStruct, MaskRow)]);
		MSKPATH3_LOG("Moving row");
	}

	if (doMask && m3)
	{
		VIF_LOG("Merging Cols");
		xMOVAPS(colRegs[0], ptr128[vifPtr + (sptr)offsetof(vifStruct, MaskCol)]);
		if ((cS >= 2) && (m3 & 0x0000ff00))
		{
			xPSHUF.D(colRegs[1], colRegs[0], _v1);
		}
		if ((cS >= 3) && (m3 & 0x00ff0000))
		{
			xPSHUF.D(colRegs[2], colRegs[0], _v2);
		}
		if ((cS >= 4) && (m3 & 0xff000000))
		{
			xPSHUF.D(colRegs[3], colRegs[0], _v3);
		}
		if ((cS >= 1) && (m3 & 0x000000ff))
		{
			xPSHUF.D(colRegs[0], colRegs[0], _v0);
		}
	}
	//if (doMask||doMode) loadRowCol((nVifStruct&)v);
}

void VifUnpackSSE_Dynarec::doMaskWrite(const xRegisterSSE& regX) const
{
	pxAssertMsg(regX.Id <= 1, "Reg Overflow! XMM2 thru XMM6 are reserved for masking.");

	const int cc = std::min(vCL, 3);
	const u32 m0 = (vB.mask >> (cc * 8)) & 0xff; //The actual mask example 0xE4 (protect, col, row, clear)
	u32 m3 = ((m0 & 0xaa) >> 1) & ~m0; //all the upper bits (cols shifted right) cancelling out any write protects 0x10
	u32 m2 = (m0 & 0x55) & (~m0 >> 1); // all the lower bits (rows)cancelling out any write protects 0x04
	u32 m4 = (m0 & ~((m3 << 1) | m2)) & 0x55; //  = 0xC0 & 0x55 = 0x40 (for merge mask)

	makeMergeMask(m2);
	makeMergeMask(m3);
	makeMergeMask(m4);

	if (doMask && m2) // Merge MaskRow
	{
		mVUmergeRegs(regX, rowReg, m2);
	}

	if (doMask && m3) // Merge MaskCol
	{
		mVUmergeRegs(regX, colRegs[cc], m3);
	}

	if (doMode)
	{
		u32 m5 = ~(m2 | m3 | m4) & 0xf;

		if (!doMask)
		{
			m5 = 0xf;
		}

		if (m5 < 0xf)
		{
			if (doMode == 3)
			{
				mVUmergeRegs(rowReg, regX, m5);
			}
			else
			{
				xPXOR(tmpReg, tmpReg);
				mVUmergeRegs(tmpReg, rowReg, m5);
				xPADD.D(regX, tmpReg);
				if (doMode == 2)
				{
					mVUmergeRegs(rowReg, regX, m5);
				}
			}
		}
		else
		{
			if (doMode == 3)
			{
				xMOVAPS(rowReg, regX);
			}
			else
			{
				xPADD.D(regX, rowReg);
				if (doMode == 2)
				{
					xMOVAPS(rowReg, regX);
				}
			}
		}
	}

	if (doMask && m4) // Merge Write Protect
	{
		mVUsaveReg(regX, ptr32[dstIndirect], m4 ^ 0xf, false);
	}
	else
	{
		xMOVAPS(ptr32[dstIndirect], regX);
	}
}

void VifUnpackSSE_Dynarec::writeBackRow() const
{
	xMOVAPS(ptr128[vifPtr + (sptr)offsetof(vifStruct, MaskRow)], rowReg);

	VIF_LOG("nVif: writing back row reg! [doMode = %d]", doMode);
}

static void ShiftDisplacementWindow(xAddressVoid& addr, const xRegisterLong& modReg)
{
	// Shifts the displacement factor of a given indirect address, so that the address
	// remains in the optimal 0xf0 range (which allows for byte-form displacements when
	// generating instructions).

	int addImm = 0;
	while (addr.Displacement >= 0x80)
	{
		addImm += 0xf0;
		addr -= 0xf0;
	}
	if (addImm)
	{
		xADD(modReg, addImm);
	}
}

void VifUnpackSSE_Dynarec::ModUnpack(int upknum, bool PostOp)
{

	switch (upknum)
	{
		case 0:
		case 1:
		case 2:
			if (PostOp)
			{
				UnpkLoopIteration++;
				UnpkLoopIteration = UnpkLoopIteration & 0x3;
			}
			break;

		case 4:
		case 5:
		case 6:
			if (PostOp)
			{
				UnpkLoopIteration++;
				UnpkLoopIteration = UnpkLoopIteration & 0x1;
			}
			break;

		case 8:
			if (PostOp)
			{
				UnpkLoopIteration++;
				UnpkLoopIteration = UnpkLoopIteration & 0x1;
			}
			break;
		case 9:
			if (!PostOp)
			{
				UnpkLoopIteration++;
			}
			break;
		case 10:
			if (!PostOp)
			{
				UnpkLoopIteration++;
			}
			break;

		case 12:
		case 13:
		case 14:
		case 15:
			break;

		case 3:
		case 7:
		case 11:
			// TODO: Needs hardware testing.
			// Dynasty Warriors 5: Empire  - Player 2 chose a character menu.
			Console.Warning("Vpu/Vif: Invalid Unpack %d", upknum);
			break;
	}
}

void VifUnpackSSE_Dynarec::ProcessMasks()
{
	skipProcessing = false;
	inputMasked = false;

	if (!doMask)
	{
		return;
	}

	const int cc = std::min(vCL, 3);
	const u32 full_mask = (vB.mask >> (cc * 8)) & 0xff;
	const u32 rowcol_mask = ((full_mask >> 1) | full_mask) & 0x55; // Rows or Cols being written instead of data, or protected.

	// Every channel is write protected for this cycle, no need to process anything.
	skipProcessing = full_mask == 0xff;

	// All channels are masked, no reason to process anything here.
	inputMasked = rowcol_mask == 0x55;
}

void VifUnpackSSE_Dynarec::CompileRoutine()
{
	const int idx = v.idx;
	const int wl = vB.wl ? vB.wl : 256; // 0 is taken as 256 (KH2)
	const int upkNum = vB.upkType & 0xf;
	const u8& vift = nVifT[upkNum];
	const int cycleSize = isFill ? vB.cl : wl;
	const int blockSize = isFill ? wl : vB.cl;
	const int skipSize = blockSize - cycleSize;

	uint vNum = vB.num ? vB.num : 256;
	doMode = (upkNum == 0xf) ? 0 : doMode; // V4_5 has no mode feature.
	UnpkNoOfIterations = 0;
	VIF_LOG("Compiling new block, unpack number %x, mode %x, masking %x, vNum %x", upkNum, doMode, doMask, vNum);

	pxAssume(vCL == 0);

	// Need a zero register for V2_32/V3 unpacks.
	const bool needXmmZero = (upkNum >= 8 && upkNum <= 10) || upkNum == 4;

	// Only row, column and mode operations access the VIF state.
	const u32 m0 = vB.mask;
	const u32 m3 = ((m0 & 0xaaaaaaaa) >> 1) & ~m0;
	const u32 m2 = (m0 & 0x55555555) & (~m0 >> 1);
	if (doMode || m2 || m3)
	{
		xLoadFarAddr(vifPtr, &MTVU_VifX);
	}

#ifdef _WIN32
	int regsUsed = 2;
	// Allocate column registers
	if (doMask && m3)
	{
		colRegs[0] = xRegisterSSE(regsUsed++);

		const int cS = isFill ? blockSize : cycleSize;
		if ((cS >= 2) && (m3 & 0x0000ff00))
		{
			colRegs[1] = xRegisterSSE(regsUsed++);
		}
		if ((cS >= 3) && (m3 & 0x00ff0000))
		{
			colRegs[2] = xRegisterSSE(regsUsed++);
		}
		if ((cS >= 4) && (m3 & 0xff000000))
		{
			colRegs[3] = xRegisterSSE(regsUsed++);
		}
		// Column 0 already accounted for
	}

	std::array<xRegisterSSE, 3> nonVolatileRegs;

	// Allocate row register
	if ((doMask && m2) || doMode)
	{
		rowReg = xRegisterSSE(regsUsed);
		if (regsUsed - 6 >= 0)
		{
			nonVolatileRegs[regsUsed - 6] = rowReg;
		}
		regsUsed++;
	}

	// Every nonzero selector replaces or protects an input lane.
	if (doMode && doMode != 3 && doMask && m0 != 0)
	{
		tmpReg = xRegisterSSE(regsUsed);
		if (regsUsed - 6 >= 0)
		{
			nonVolatileRegs[regsUsed - 6] = tmpReg;
		}
		regsUsed++;
	}

	// Allocate zero register
	if (needXmmZero)
	{
		zeroReg = xRegisterSSE(regsUsed);
		if (regsUsed - 6 >= 0)
		{
			nonVolatileRegs[regsUsed - 6] = zeroReg;
		}
		regsUsed++;
	}

	regsUsed -= 6;
	// Backup non-volatile registers if needed
	if (regsUsed > 0)
	{
		xSUB(rsp, 8 + 16 * regsUsed);
		for (int i = 0; i < regsUsed; i++)
		{
			xMOVAPS(ptr128[rsp + 16 * i], nonVolatileRegs[i]);
		}
	}
#else
	colRegs[0] = xmm2;
	colRegs[1] = xmm3;
	colRegs[2] = xmm4;
	colRegs[3] = xmm5;
	rowReg = xmm6;
	tmpReg = xmm7;
	// zeroReg already set;
#endif

	// Value passed determines # of col regs we need to load
	SetMasks(isFill ? blockSize : cycleSize);


	if (needXmmZero)
	{
		xXOR.PS(zeroReg, zeroReg);
	}

	while (vNum)
	{
		ShiftDisplacementWindow(dstIndirect, arg1reg);

		if (UnpkNoOfIterations == 0)
		{
			ShiftDisplacementWindow(srcIndirect, arg2reg); //Don't need to do this otherwise as we arent reading the source.
		}

		// Determine if reads/processing can be skipped.
		ProcessMasks();

		if (vCL < cycleSize)
		{
			ModUnpack(upkNum, false);
			xUnpack(upkNum);
			xMovDest();
			ModUnpack(upkNum, true);

			dstIndirect += 16;
			srcIndirect += vift;

			vNum--;
			if (++vCL == blockSize)
			{
				vCL = 0;
			}
		}
		else if (isFill)
		{
			// Filling doesn't need anything fancy, it's pretty much a normal write, just doesnt increment the source.
			xUnpack(upkNum);
			xMovDest();

			dstIndirect += 16;

			vNum--;
			if (++vCL == blockSize)
			{
				vCL = 0;
			}
		}
		else
		{
			dstIndirect += (16 * skipSize);
			vCL = 0;
		}
	}

	if (doMode >= 2)
	{
		writeBackRow();
	}

#ifdef _WIN32
	// Restore non-volatile registers
	if (regsUsed > 0)
	{
		for (int i = 0; i < regsUsed; i++)
		{
			xMOVAPS(nonVolatileRegs[i], ptr128[rsp + 16 * i]);
		}
		xADD(rsp, 8 + 16 * regsUsed);
	}
#endif

	xRET();
}

_vifT PCSX2_FORCE_INLINE nVifBlock* dVifCompile(nVifBlock& block)
{
	nVifStruct& v = nVif[idx];

	// Check size before the compilation
	if (v.recWritePtr >= v.recEndPtr)
	{
		DevCon.WriteLn("nVif Recompiler Cache Reset! [0x%016" PRIXPTR " > 0x%016" PRIXPTR "]",
			v.recWritePtr, v.recEndPtr);
		dVifReset(idx);
	}

	// Compile the block now
	xSetTextPtr(nullptr);
	xSetPtr(v.recWritePtr);

	block.startPtr = (uptr)xGetAlignedCallTarget();
	v.vifBlocks.add(block);

	VifUnpackSSE_Dynarec(v, block).CompileRoutine();

	Perf::vif.RegisterPC(Perf::CodeRegion{.data = v.recWritePtr, .size = static_cast<size_t>(xGetPtr() - v.recWritePtr)}, block.upkType /* FIXME ideally a key*/);
	v.recWritePtr = xGetPtr();

	return &block;
}

// Replicate S as XXXX and V2 as XYXY before widening. Unlike V3, these
// layouts never consume a component from the next vector.
template <int Components, bool Halfword>
static PCSX2_FORCE_INLINE __m128i LoadVifGroup(const u8* src, bool pair)
{
	constexpr u32 bytes = Components * (Halfword ? 2u : 1u);
	__m128i value = _mm_setzero_si128();
	if (pair)
	{
		std::memcpy(&value, src, 2 * bytes);
	}
	else
	{
		std::memcpy(&value, src, bytes);
	}

	if constexpr (Components == 1 && Halfword)
	{
		return _mm_shuffle_epi8(value, _mm_setr_epi8(0, 1, 0, 1, 0, 1, 0, 1, 2, 3, 2, 3, 2, 3, 2, 3));
	}
	if constexpr (Components == 1)
	{
		return _mm_shuffle_epi8(value, _mm_setr_epi8(0, 0, 0, 0, 1, 1, 1, 1, -1, -1, -1, -1, -1, -1, -1, -1));
	}
	if constexpr (Components == 2 && Halfword)
	{
		return _mm_unpacklo_epi32(value, value);
	}
	if constexpr (Components == 2)
	{
		return _mm_unpacklo_epi16(value, value);
	}
	return value;
}

template <int Components, bool Halfword, bool Unsigned>
#if defined(__GNUC__) || defined(__clang__)
__attribute__((target("avx2")))
#endif
static PCSX2_NOINLINE void ExpandVifPairs(u8* dest, const u8* src, u32 count)
{
	constexpr u32 bytes = Components * (Halfword ? 2u : 1u);
	// Emit a full cache line per iteration. Each load stays inside the packet.
	while (count >= 4)
	{
		const __m128i a = LoadVifGroup<Components, Halfword>(src, true);
		const __m128i b = LoadVifGroup<Components, Halfword>(src + 2 * bytes, true);
		__m256i lo;
		__m256i hi;
		if constexpr (Halfword)
		{
			lo = Unsigned ? _mm256_cvtepu16_epi32(a) : _mm256_cvtepi16_epi32(a);
			hi = Unsigned ? _mm256_cvtepu16_epi32(b) : _mm256_cvtepi16_epi32(b);
		}
		else
		{
			lo = Unsigned ? _mm256_cvtepu8_epi32(a) : _mm256_cvtepi8_epi32(a);
			hi = Unsigned ? _mm256_cvtepu8_epi32(b) : _mm256_cvtepi8_epi32(b);
		}
		_mm256_storeu_si256(reinterpret_cast<__m256i*>(dest), lo);
		_mm256_storeu_si256(reinterpret_cast<__m256i*>(dest + 32), hi);
		src += bytes * 4;
		dest += 64;
		count -= 4;
	}
	if (count >= 2)
	{
		const __m128i v = LoadVifGroup<Components, Halfword>(src, true);
		__m256i pair;
		if constexpr (Halfword)
		{
			pair = Unsigned ? _mm256_cvtepu16_epi32(v) : _mm256_cvtepi16_epi32(v);
		}
		else
		{
			pair = Unsigned ? _mm256_cvtepu8_epi32(v) : _mm256_cvtepi8_epi32(v);
		}
		_mm256_storeu_si256(reinterpret_cast<__m256i*>(dest), pair);
		src += bytes * 2;
		dest += 32;
		count -= 2;
	}
	if (count)
	{
		// Never read into the following command or across a packet boundary.
		__m128i v = LoadVifGroup<Components, Halfword>(src, false);
		if constexpr (Halfword)
		{
			v = Unsigned ? _mm_cvtepu16_epi32(v) : _mm_cvtepi16_epi32(v);
		}
		else
		{
			v = Unsigned ? _mm_cvtepu8_epi32(v) : _mm_cvtepi8_epi32(v);
		}
		_mm_store_si128(reinterpret_cast<__m128i*>(dest), v);
	}
}

using VifExpansion = void (*)(u8*, const u8*, u32);

template <int Components>
static PCSX2_FORCE_INLINE VifExpansion SelectVifExpansion(bool halfword, bool zero_extend)
{
	if (halfword)
	{
		return zero_extend ? ExpandVifPairs<Components, true, true> : ExpandVifPairs<Components, true, false>;
	}
	return zero_extend ? ExpandVifPairs<Components, false, true> : ExpandVifPairs<Components, false, false>;
}

static PCSX2_FORCE_INLINE bool CanExpandVifPairs(const nVifBlock& block, u32 count, u32 capacity)
{
	const u32 format = static_cast<u32>(block.upkType) & 15u;
	const u32 type = format & 3u;
	if (type - 1u > 1u)
	{
		return false;
	}
	if ((format >> 2) == 2)
	{
		return false;
	}
	// Canonical CL=WL=1 means consecutive vectors without skips or fills.
	if (block.mask || block.mode || block.cl != 1 || block.wl != 1)
	{
		return false;
	}
	if (count < 8 || count > capacity / 16u)
	{
		return false;
	}
	return g_cpu.vectorISA >= ProcessorFeatures::VectorISA::AVX2;
}

_vifT PCSX2_FORCE_INLINE void dVifUnpack(const u8* data, bool isFill)
{

	nVifStruct& v = nVif[idx];
	const vifStruct& vif = MTVU_VifX;
	const VIFregisters& vifRegs = MTVU_VifXRegs;

	// Direct V4-32 transfers were handled before staging or queueing.
	pxAssert(!IsContiguousVifCopy(vif, vifRegs));

	constexpr u32 vuMemLimit = idx ? 0x4000u : 0x1000u;
	const u32 offset = vif.tag.addr & (vuMemLimit - 16u);
	nVifBlock block;
	SetVifUnpackKey(block, vif, vifRegs);
	if (CanExpandVifPairs(block, vifRegs.num, vuMemLimit - offset))
	{
		const bool halfword = (block.upkType & 3u) == 1;
		const bool zero_extend = (block.upkType & 0x20u) != 0;
		const u32 layout = (static_cast<u32>(block.upkType) >> 2) & 3u;
		const VifExpansion expand = layout == 0 ? SelectVifExpansion<1>(halfword, zero_extend) :
		                            layout == 1 ? SelectVifExpansion<2>(halfword, zero_extend) :
		                                          SelectVifExpansion<4>(halfword, zero_extend);
		expand(vuRegs[idx].Mem + offset, data, vifRegs.num);
		return;
	}
	const nVifBlock* b = v.vifBlocks.find(block);
	if (!b) [[unlikely]]
	{
		// A wrapping transfer cannot run the generated code. Avoid emitting
		// an unused block or evicting the cache just to call the interpreter.
		block.length = VifUnpackWriteSpan(block);
		if (block.length > vuMemLimit - offset)
		{
			nVifUnpack(idx, data, vifRegs.mode, isFill);
			return;
		}
		b = dVifCompile<idx>(block);
	}

	{ // Execute the block
		const VURegs& VU = vuRegs[idx];
		u8* const startmem = VU.Mem + offset;
		if (b->length <= vuMemLimit - offset) [[likely]]
		{
			// No wrapping, you can run the fast dynarec
			((nVifrecCall)b->startPtr)((uptr)startmem, (uptr)data);
		}
		else
		{
			VIF_LOG("Running Interpreter Block: nVif%x - VU Mem Ptr Overflow; falling back to interpreter. Start = %x End = %x num = %x, wl = %x, cl = %x",
				v.idx, vif.tag.addr, vif.tag.addr + (block.num * 16), block.num, block.wl, block.cl);
			nVifUnpack(idx, data, vifRegs.mode, isFill);
		}
	}
}

template void dVifUnpack<0>(const u8* data, bool isFill);
template void dVifUnpack<1>(const u8* data, bool isFill);
