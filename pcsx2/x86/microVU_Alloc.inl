// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#pragma once

#include <bit>

//------------------------------------------------------------------
// Micro VU - Pass 2 Functions
//------------------------------------------------------------------

//------------------------------------------------------------------
// Flag Allocators
//------------------------------------------------------------------

PCSX2_FORCE_INLINE static const x32& getFlagReg(uint fInst)
{
	static const x32* const gprFlags[4] = {&gprF0, &gprF1, &gprF2, &gprF3};
	pxAssert(fInst < 4);
	return *gprFlags[fInst];
}

// Set bit 3 of each nonzero Z/S nibble. The sum cannot carry into
// the next lane. Preserve all exception bits in the upper half.
static PCSX2_FORCE_INLINE void GatherStatusLanes(const x32& dst, const x32& src)
{
	pxAssert(dst != src);
	xMOV(dst, src);
	xAND(dst, 0x7777);
	xADD(dst, 0x7777);
	xOR(dst, src);
}

PCSX2_FORCE_INLINE void mVUallocSFLAGa(const x32& reg, int fInstance)
{
	xMOV(reg, getFlagReg(fInstance));
}

PCSX2_FORCE_INLINE void mVUallocSFLAGb(const x32& reg, int fInstance)
{
	xMOV(getFlagReg(fInstance), reg);
}

// Normalize Status Flag
PCSX2_RELEASE_INLINE void mVUallocSFLAGc(const x32& reg, const x32& regT, int fInstance, u32 mask = 0xffffffffu)
{
	mask &= 0xfffu;
	if (!mask)
	{
		xXOR(reg, reg);
		return;
	}
	if (!(mask & 0xc3u))
	{
		// No lane flags requested. Exception bits already share one shift.
		mVUallocSFLAGa(reg, fInstance);
		xSHR(reg, 14);
		xAND(reg, mask & 0xf3cu);
		return;
	}
	if ((mask & (mask - 1u)) == 0)
	{
		// Current Z/S occupy nibbles 2/3, sticky Z/S occupy nibbles 0/1.
		const u32 lane = ((mask & 3u) ? 8u : 0u) + ((mask & 0x82u) ? 4u : 0u);
		xXOR(reg, reg);
		xTEST(getFlagReg(fInstance), 0xfu << lane);
		xSETNZ(xRegister8(reg));
		if (mask != 1)
			xSHL(reg, std::countr_zero(mask));
		return;
	}

	GatherStatusLanes(reg, getFlagReg(fInstance));
	xAND(reg, 0x8888);
	// Move lane indicators 3,7,11,15 to 20,21,14,15. All sixteen
	// partial products land at distinct positions, so no carries can
	// reach the four selected bits. Shift once after merging exceptions.
	constexpr int gather = (1 << 17) | (1 << 14) | (1 << 3) | 1;
	xMUL(reg, reg, gather);
	xAND(reg, (mask & 0xc3u) << 14);
	if (mask & 0xf3cu)
	{
		mVUallocSFLAGa(regT, fInstance);
		xAND(regT, (mask & 0xf3cu) << 14);
		xOR(reg, regT);
	}
	xSHR(reg, 14);
}

// Denormalizes Status Flag; destroys tmp1/tmp2
PCSX2_RELEASE_INLINE void mVUallocSFLAGd(u32* memAddr, const x32& reg = eax, const x32& tmp1 = ecx, const x32& tmp2 = edx)
{
	xMOV(tmp2, ptr32[memAddr]);
	xMOV(reg, tmp2);
	xSHR(reg, 3);
	xAND(reg, 0x18);

	xMOV(tmp1, tmp2);
	xSHL(tmp1, 11);
	xAND(tmp1, 0x1800);
	xOR(reg, tmp1);

	xSHL(tmp2, 14);
	xAND(tmp2, 0x3cf0000);
	xOR(reg, tmp2);
}

PCSX2_FORCE_INLINE void mVUallocMFLAGa(mV, const x32& reg, int fInstance)
{
	xMOVZX(reg, ptr16[&mVU.macFlag[fInstance]]);
}

PCSX2_FORCE_INLINE void mVUallocMFLAGb(mV, const x32& reg, int fInstance)
{
	//xAND(reg, 0xffff);
	if (fInstance < 4)
		xMOV(ptr32[&mVU.macFlag[fInstance]], reg); // microVU
	else
		xMOV(ptr32[&mVU.regs().VI[REG_MAC_FLAG].UL], reg); // macroVU
}

PCSX2_FORCE_INLINE void mVUallocCFLAGa(mV, const x32& reg, int fInstance)
{
	if (fInstance < 4)
		xMOV(reg, ptr32[&mVU.clipFlag[fInstance]]); // microVU
	else
		xMOV(reg, ptr32[&mVU.regs().VI[REG_CLIP_FLAG].UL]); // macroVU
}

PCSX2_FORCE_INLINE void mVUallocCFLAGb(mV, const x32& reg, int fInstance)
{
	if (fInstance < 4)
		xMOV(ptr32[&mVU.clipFlag[fInstance]], reg); // microVU
	else
		xMOV(ptr32[&mVU.regs().VI[REG_CLIP_FLAG].UL], reg); // macroVU
}

//------------------------------------------------------------------
// VI Reg Allocators
//------------------------------------------------------------------

void microRegAlloc::writeVIBackup(const xRegisterInt& reg)
{
	microVU& mVU = index ? microVU1 : microVU0;
	xMOV(ptr32[&mVU.VIbackup], xRegister32(reg));
}

//------------------------------------------------------------------
// P/Q Reg Allocators
//------------------------------------------------------------------

PCSX2_FORCE_INLINE void getPreg(mV, const xmm& reg)
{
	mVUunpack_xyzw(reg, xmmPQ, (2 + mVUinfo.readP));
}

PCSX2_FORCE_INLINE void getQreg(const xmm& reg, int qInstance)
{
	mVUunpack_xyzw(reg, xmmPQ, qInstance);
}

PCSX2_RELEASE_INLINE void writeQreg(const xmm& reg, int qInstance)
{
	if (qInstance)
		xINSERTPS(xmmPQ, reg, _MM_MK_INSERTPS_NDX(0, 1, 0));
	else
		xMOVSS(xmmPQ, reg);
}
