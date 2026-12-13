// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#pragma once

//------------------------------------------------------------------
// mVUupdateFlags() - Updates status/mac flags
//------------------------------------------------------------------

#define AND_XYZW ((_XYZW_SS && modXYZW) ? (1) : (mFLAG.doFlag ? (_X_Y_Z_W) : (mVULaneMask[_X_Y_Z_W])))
#define ADD_XYZW ((_XYZW_SS && modXYZW) ? (_X ? 3 : (_Y ? 2 : (_Z ? 1 : 0))) : 0)
#define SHIFT_XYZW(gprReg) \
	do { \
		if (_XYZW_SS && modXYZW && !_W) \
		{ \
			xSHL(gprReg, ADD_XYZW); \
		} \
	} while (0)


alignas(16) const u32 sse4_compvals[2][4] = {
	{0x7f7fffff, 0x7f7fffff, 0x7f7fffff, 0x7f7fffff}, //1111
	{0x7fffffff, 0x7fffffff, 0x7fffffff, 0x7fffffff}, //1111
};

// The low and high nibbles each describe four active MAC lanes. Collapse
// them to current and sticky bits without branching on vector data.
alignas(64) static constexpr auto s_macro_status = [] {
	std::array<u32, 256> flags{};
	for (size_t i = 0; i < flags.size(); i++)
	{
		flags[i] = ((i & 0x0f) ? 0x041u : 0u) | ((i & 0xf0) ? 0x082u : 0u);
	}
	return flags;
}();

// After PACKSSDW each word's high byte carries its original sign.
// Select zero/sign bytes in MAC order and zero inactive lanes in one shuffle.
alignas(64) static constexpr auto s_flag_shuffle = [] {
	std::array<std::array<u8, 16>, 36 * 2> masks{};
	for (u32 index = 0; index < 36; ++index)
	{
		auto& mask = masks[index];
		mask.fill(0x80);
		if (index >= 32)
		{
			// Scalar operations compute in lane zero, even for Y, Z and W.
			mask[index - 32] = 1;
			mask[index - 32 + 4] = 9;
			continue;
		}
		for (u32 lane = 0; lane < 4; ++lane)
		{
			if (index & (1u << lane))
			{
				const u32 source = (index & 16u) ? 3 - lane : lane;
				mask[lane] = static_cast<u8>(source * 2 + 1);
				mask[lane + 4] = static_cast<u8>(source * 2 + 9);
			}
		}
	}
	// Duplicate zero and sign masks for both current and sticky status.
	for (u32 index = 0; index < 36; ++index)
	{
		for (u32 lane = 0; lane < 8; ++lane)
		{
			masks[36 + index][lane] = masks[index][lane];
			masks[36 + index][lane + 8] = masks[index][lane];
		}
	}
	return masks;
}();

// COP2 writes architectural flags. Microprograms retain the delayed lane masks.
static bool PrepareStatusFlags(mV, const x32& sReg)
{
	const bool packed_status = mVU.cop2 && sFLAG.doFlag;
	if (packed_status)
	{
		const u16 info = g_pCurInstInfo->info;
		const bool resume = (info & EEINST_COP2_FMAC_RESUME) != 0;
		const bool continues = (info & EEINST_COP2_FMAC_CONTINUES) != 0;
		// Keep the original status above a byte of raw zero/sign masks.
		// OR preserves "any lane" across FMACs even with different masks.
		// The overflow compatibility path updates architectural bits directly.
		if (!CHECK_VUOVERFLOWHACK && !resume && continues)
		{
			xSHL(sReg, 8);
		}
		if (!continues)
		{
			if (!CHECK_VUOVERFLOWHACK && resume)
			{
				xMOVZX(gprT1, xRegister8(sReg));
				xSHR(sReg, 8);
				xMOV64(gprT2q, reinterpret_cast<sptr>(s_macro_status.data()));
				xOR(sReg, ptr32[gprT1q * 4 + gprT2q]);
			}
			xAND(sReg, 0xff0);
		}
	}
	else if (sFLAG.doFlag)
	{
		mVUallocSFLAGa(sReg, sFLAG.lastWrite); // Get Prev Status Flag
		if (sFLAG.doNonSticky)
		{
			xAND(sReg, 0xfffc00ff); // Clear O,U,S,Z flags
		}
	}
	return packed_status;
}

// Self-subtraction already materialized +0 in every active lane.
static void EmitPositiveZeroFlags(mV)
{
	if (!sFLAG.doFlag && !mFLAG.doFlag)
	{
		return;
	}

	const x32& sReg = getFlagReg(sFLAG.write);
	const bool packed_status = PrepareStatusFlags(mVU, sReg);
	const u32 mask = _X_Y_Z_W;
	if (mFLAG.doFlag)
	{
		xMOV(gprT1, mask);
		mVUallocMFLAGb(mVU, gprT1, mFLAG.write);
	}
	if (packed_status)
	{
		const bool chained = !CHECK_VUOVERFLOWHACK && (g_pCurInstInfo->info & EEINST_COP2_FMAC_CONTINUES);
		xOR(sReg, chained ? mask : s_macro_status[mask]);
	}
	else if (sFLAG.doFlag)
	{
		const u32 zeros = mFLAG.doFlag ? mask : (_XYZW_SS ? 1u : mVULaneMask[mask]);
		xOR(sReg, sFLAG.doNonSticky ? zeros * 0x101u : zeros);
	}
}

// Scalar operations normally leave their result in lane zero.
static void mVUupdateFlags(mV, const xmm& reg, const xmm& regT1in = xEmptyReg, const xmm& regT2in = xEmptyReg, bool modXYZW = true)
{
	const x32& mReg = gprT1;
	const x32& sReg = getFlagReg(sFLAG.write);
	bool regT1b = regT1in.IsEmpty(), regT2b = false;

	//SysPrintf("Status = %d; Mac = %d\n", sFLAG.doFlag, mFLAG.doFlag);
	if (!sFLAG.doFlag && !mFLAG.doFlag)
		return;

	const xmm& regT1 = regT1b ? mVU.regAlloc->allocReg() : regT1in;

	xmm regT2 = reg;
	const bool check_overflow = sFLAG.doFlag && CHECK_VUOVERFLOWHACK;
	const bool reverse = mFLAG.doFlag && !(_XYZW_SS && modXYZW);
	if (reverse && check_overflow)
	{
		regT2 = regT2in;
		if (regT2.IsEmpty())
		{
			regT2 = mVU.regAlloc->allocReg();
			regT2b = true;
		}
		xPSHUF.D(regT2, reg, 0x1B); // Flip wzyx to xyzw
	}
	else
		regT2 = reg;

	const bool packed_status = PrepareStatusFlags(mVU, sReg);

	//-------------------------Check for Signed flags------------------------------

	xXOR.PS(regT1, regT1);
	xCMPEQ.PS(regT1, regT2);
	// Signed saturation preserves bit 31 even for negative zero. Gather
	// four zero bits followed by four signs in a single vector-to-GPR move.
	xPACK.SSDW(regT1, regT2);
	const u32 active_lanes = AND_XYZW;
	const bool scalar_mac = mFLAG.doFlag && _XYZW_SS && modXYZW && !check_overflow;
	const u32 shuffle = scalar_mac ? 32u + ADD_XYZW : active_lanes + ((reverse && !check_overflow) ? 16u : 0u);
	const bool duplicate = sFLAG.doFlag && !packed_status && sFLAG.doNonSticky && !(mFLAG.doFlag && check_overflow);
	xPSHUF.B(regT1, ptr128[s_flag_shuffle[duplicate ? 36u + shuffle : shuffle].data()]);
	xPMOVMSKB(mReg, regT1);

	//-------------------------Overflow Flags-----------------------------------
	// We can't really do this because of the limited range of x86 and the value MIGHT genuinely be FLT_MAX (x86)
	// so this will need to remain as a gamefix for the one game that needs it (Superman Returns)
	// until some sort of soft float implementation.
	if (check_overflow)
	{
		//Calculate overflow
		xAND.PS(regT1, regT2, ptr128[&sse4_compvals[1][0]]); // Remove sign flags (we don't care)
		xCMPNLT.PS(regT1, ptr128[&sse4_compvals[0][0]]); // Compare if T1 == FLT_MAX
		xMOVMSKPS(gprT2, regT1); // Grab sign bits  for equal results
		xAND(gprT2, active_lanes); // Grab "Is FLT_MAX" bits from the previous calculation
		xForwardJump32 oJMP(Jcc_Zero);

		xOR(sReg, packed_status ? 0x208 : 0x820000);
		if (mFLAG.doFlag)
		{
			xSHL(gprT2, 12); // Add the results to the MAC Flag
			xOR(mReg, gprT2);
		}

		oJMP.SetTarget();
	}

	//-------------------------Write back flags------------------------------
	if (mFLAG.doFlag)
	{
		if (check_overflow)
		{
			// Compatibility mode combines overflow with the unshifted masks.
			SHIFT_XYZW(mReg);
		}
		if (duplicate)
		{
			// The high byte belongs only to status. Extract MAC separately
			// so its store can run in parallel with the status merge.
			xMOVZX(gprT2, xRegister8(mReg));
			mVUallocMFLAGb(mVU, gprT2, mFLAG.write);
		}
		else
		{
			mVUallocMFLAGb(mVU, mReg, mFLAG.write);
		}
	}
	if (packed_status)
	{
		if (check_overflow && mFLAG.doFlag)
		{
			xAND(mReg, 0xff); // Overflow is already recorded in the packed status.
		}
		const u16 info = g_pCurInstInfo->info;
		if (!check_overflow && (info & EEINST_COP2_FMAC_CONTINUES))
		{
			xOR(sReg, mReg);
		}
		else
		{
			// The final FMAC already loaded the table before computing the
			// current flags. Only the overflow check uses gprT2 above.
			if (check_overflow || !(info & EEINST_COP2_FMAC_RESUME))
			{
				xMOV64(gprT2q, reinterpret_cast<sptr>(s_macro_status.data()));
			}
			xOR(sReg, ptr32[gprT1q * 4 + gprT2q]);
		}
	}
	else if (sFLAG.doFlag)
	{
		if (check_overflow && mFLAG.doFlag)
		{
			xAND(mReg, 0xff); // Overflow is recorded separately in status.
		}
		xOR(sReg, mReg);
		if (sFLAG.doNonSticky && !duplicate)
		{
			xSHL(mReg, 8);
			xOR(sReg, mReg);
		}
	}
	if (regT1b)
		mVU.regAlloc->clearNeeded(regT1);
	if (regT2b)
		mVU.regAlloc->clearNeeded(regT2);
}

//------------------------------------------------------------------
// Helper Macros and Functions
//------------------------------------------------------------------

static void (*const SSE_PS[])(microVU&, const xmm&, const xmm&, const xmm&, const xmm&) = {
	SSE_ADDPS, // 0
	SSE_SUBPS, // 1
	SSE_MULPS, // 2
	SSE_MAXPS, // 3
	SSE_MINPS, // 4
	SSE_ADD2PS // 5
};

static void (*const SSE_SS[])(microVU&, const xmm&, const xmm&, const xmm&, const xmm&) = {
	SSE_ADDSS, // 0
	SSE_SUBSS, // 1
	SSE_MULSS, // 2
	SSE_MAXSS, // 3
	SSE_MINSS, // 4
	SSE_ADD2SS // 5
};

enum clampModes
{
	cFt = 0x01, // Clamp Ft / I-reg / Q-reg
	cFs = 0x02, // Clamp Fs
	cACC = 0x04, // Clamp ACC
};

// Prints Opcode to MicroProgram Logs
static void mVU_printOP(microVU& mVU, int opCase, microOpcode opEnum, bool isACC)
{
	mVUlog(microOpcodeName[opEnum]);
	opCase1 { if (isACC) { mVUlogACC(); } else { mVUlogFd(); } mVUlogFt(); }
	opCase2 { if (isACC) { mVUlogACC(); } else { mVUlogFd(); } mVUlogBC(); }
	opCase3 { if (isACC) { mVUlogACC(); } else { mVUlogFd(); } mVUlogI();  }
	opCase4 { if (isACC) { mVUlogACC(); } else { mVUlogFd(); } mVUlogQ();  }
}

// Sets Up Pass1 Info for Normal, BC, I, and Q Cases
static void setupPass1(microVU& mVU, int opCase, bool isACC, bool noFlagUpdate)
{
	opCase1 { mVUanalyzeFMAC1(mVU, ((isACC) ? 0 : _Fd_), _Fs_, _Ft_); }
	opCase2 { mVUanalyzeFMAC3(mVU, ((isACC) ? 0 : _Fd_), _Fs_, _Ft_); }
	opCase3 { mVUanalyzeFMAC1(mVU, ((isACC) ? 0 : _Fd_), _Fs_, 0); }
	opCase4 { mVUanalyzeFMAC1(mVU, ((isACC) ? 0 : _Fd_), _Fs_, 0); }

	if (noFlagUpdate) //Max/Min Ops
		sFLAG.doFlag = false;
}

// Safer to force 0 as the result for X minus X than to do actual subtraction
static bool doSafeSub(microVU& mVU, int opCase, int opType, bool isACC)
{
	opCase1
	{
		if ((opType == 1) && (_Ft_ == _Fs_) && (opCase == 1)) // Don't do this with BC's!
		{
			const xmm& Fs = mVU.regAlloc->allocReg(-1, isACC ? 32 : _Fd_, _X_Y_Z_W);
			xPXOR(Fs, Fs); // Set to Positive 0
			EmitPositiveZeroFlags(mVU);
			mVU.regAlloc->clearNeeded(Fs);
			return true;
		}
	}
	return false;
}

static void SetupBroadcastFt(microVU& mVU, xmm& Ft, xmm& tempFt, int& clampType)
{
	if (_Ft_ == 0)
	{
		// VF00 is always (0, 0, 0, 1). Materialize the broadcast
		// without allocating a second register for the source.
		Ft = mVU.regAlloc->allocReg();
		if (_bc_w)
		{
			xMOVAPS(Ft, ptr128[mVUglob.one]);
		}
		else
		{
			xPXOR(Ft, Ft);
		}
		// VF00 broadcasts are exact zero or one in every lane.
		clampType &= ~cFt;
		tempFt = Ft;
		return;
	}

	// Fold a cold vector load into the shuffle. A live VF, a shared
	// operand or the EE's COP2 allocator still needs the register path.
	if (!mVU.cop2 && _Ft_ != _Fs_ && !mVU.regAlloc->hasRegVF(_Ft_))
	{
		Ft = mVU.regAlloc->allocReg();
		xPSHUF.D(Ft, ptr128[&mVU.regs().VF[_Ft_]], static_cast<u8>(_bc_ * 0x55u));
		tempFt = Ft;
		return;
	}

	const xmm& source = mVU.regAlloc->allocReg(_Ft_);
	if (_XYZW_SS && _bc_x && !clampE && !(clampType & cFt))
	{
		// Scalar X is already in the low lane. Keep this source read-only.
		Ft = source;
		tempFt = xEmptyReg;
		return;
	}
	Ft = mVU.regAlloc->allocReg();
	mVUunpack_xyzw(Ft, source, _bc_);
	mVU.regAlloc->clearNeeded(source);
	tempFt = Ft;
}

// Sets Up Ft Reg for Normal, BC, I, and Q Cases
static void setupFtReg(microVU& mVU, xmm& Ft, xmm& tempFt, int opCase, int& clampType)
{
	opCase1
	{
		// Based on mVUclamp2 -> mVUclamp1 below.
		const bool willClamp = (clampE || ((clampType & cFt) && !clampE && (CHECK_VU_OVERFLOW(mVU.index) || CHECK_VU_SIGN_OVERFLOW(mVU.index))));

		if (_XYZW_SS2)      { Ft = mVU.regAlloc->allocReg(_Ft_, 0, _X_Y_Z_W); tempFt = Ft; }
		else if (willClamp) { Ft = mVU.regAlloc->allocReg(_Ft_, 0, 0xf);      tempFt = Ft; }
		else                { Ft = mVU.regAlloc->allocReg(_Ft_);              tempFt = xEmptyReg;  }
	}
	opCase2
	{
		SetupBroadcastFt(mVU, Ft, tempFt, clampType);
	}
	opCase3
	{
		Ft = mVU.regAlloc->allocReg(33, 0, _X_Y_Z_W);
		tempFt = Ft;
	}
	opCase4
	{
		if (!clampE && _XYZW_SS && !mVUinfo.readQ)
		{
			Ft = xmmPQ;
			tempFt = xEmptyReg;
		}
		else
		{
			Ft = mVU.regAlloc->allocReg();
			tempFt = Ft;
			getQreg(Ft, mVUinfo.readQ);
		}
	}
}

// The other operand has already been prepared. A full self-write can
// consume the cached source unless Ft could still alias it.
static xmm AllocateFmacResult(microVU& mVU, const xmm& tempFt)
{
	const bool reuse = _X_Y_Z_W == 0xf && _Fs_ == _Fd_ && _Fs_ != 0 && (_Fs_ != _Ft_ || !tempFt.IsEmpty());
	return mVU.regAlloc->allocReg(_Fs_, _Fd_, _X_Y_Z_W, !reuse);
}

// A cached source can feed the arithmetic or the first clamp directly.
// Keep sign-preserving and extra-clamp modes on the general path.
static bool TryVectorFmac(microVU& mVU, int dest, int opType, int clampType, const xmm& Ft, const xmm& tempFt, xmm& result)
{
	// A broadcast or clamped copy has already detached Ft from its VF.
	// X is already in the low lane. Other scalar writes need a shuffle.
	// Preserve the special scalar ADDi rounding path when requested.
	const bool alias = tempFt.IsEmpty() && (_Fs_ == _Ft_ || dest == _Ft_);
	const bool direct_write = _X_Y_Z_W == 0xf || (dest > 0 && dest < 32 && _X_Y_Z_W && !_XYZW_SS2);
	const bool add_i = opType == 5 && (!_XYZW_SS || !CHECK_VUADDSUBHACK);
	if (!x86Emitter::use_avx || !direct_write || (opType > 2 && !add_i) || clampE ||
		dest == _Fs_ || alias ||
		((clampType & cFs) && CHECK_VU_SIGN_OVERFLOW(mVU.index)) || !mVU.regAlloc->hasRegVF(_Fs_))
	{
		return false;
	}

	const xmm& source = mVU.regAlloc->allocReg(_Fs_);
	result = mVU.regAlloc->allocOverwriteVF(dest, _X_Y_Z_W);
	if (clampType & cFt)
	{
		mVUclamp2(mVU, Ft, xEmptyReg, _X_Y_Z_W);
	}
	const bool clamp = (clampType & cFs) && CHECK_VU_OVERFLOW(mVU.index) && _Fs_ != 0;
	if (clamp)
	{
		if (_XYZW_SS)
		{
			xMIN.SS(result, source, ptr32[mVUglob.maxvals]);
			xMAX.SS(result, ptr32[mVUglob.minvals]);
		}
		else
		{
			xMIN.PS(result, source, ptr128[mVUglob.maxvals]);
			xMAX.PS(result, ptr128[mVUglob.minvals]);
		}
	}
	const xmm& lhs = clamp ? result : source;
	if (opType == 0 || add_i)
	{
		(_XYZW_SS ? xADD.SS : xADD.PS)(result, lhs, Ft);
	}
	else if (opType == 1)
	{
		(_XYZW_SS ? xSUB.SS : xSUB.PS)(result, lhs, Ft);
	}
	else
	{
		(_XYZW_SS ? xMUL.SS : xMUL.PS)(result, lhs, Ft);
	}
	mVU.regAlloc->clearNeeded(source);
	return true;
}

// Normal FMAC Opcodes
static void mVU_FMACa(microVU& mVU, int recPass, int opCase, int opType, bool isACC, microOpcode opEnum, int clampType)
{
	pass1 { setupPass1(mVU, opCase, isACC, ((opType == 3) || (opType == 4))); }
	pass2
	{
		if (doSafeSub(mVU, opCase, opType, isACC))
		{
			return;
		}

		xmm Fs, Ft, ACC, tempFt;
		setupFtReg(mVU, Ft, tempFt, opCase, clampType);

		if (TryVectorFmac(mVU, isACC ? 32 : _Fd_, opType, clampType, Ft, tempFt, Fs))
		{
			mVUupdateFlags(mVU, Fs, tempFt);
			mVU.regAlloc->clearNeeded(Fs);
			mVU.regAlloc->clearNeeded(Ft);
			mVU.profiler.EmitOp(opEnum);
			return;
		}

		const bool partial_acc = isACC && _X_Y_Z_W != 0xf;
		if (partial_acc)
		{
			Fs = mVU.regAlloc->allocReg(_Fs_, 0, _X_Y_Z_W);
			ACC = mVU.regAlloc->allocReg(32, 32, 0xf, false);
		}
		else if (isACC)
		{
			// Full writes can name the arithmetic result ACC immediately.
			Fs = mVU.regAlloc->allocReg(_Fs_, 32, 0xf);
		}
		else
		{
			Fs = AllocateFmacResult(mVU, tempFt);
		}

		if (clampType & cFt) mVUclamp2(mVU, Ft, xEmptyReg, _X_Y_Z_W);
		if (clampType & cFs) mVUclamp2(mVU, Fs, xEmptyReg, _X_Y_Z_W);

		if (_XYZW_SS) SSE_SS[opType](mVU, Fs, Ft, xEmptyReg, xEmptyReg);
		else          SSE_PS[opType](mVU, Fs, Ft, xEmptyReg, xEmptyReg);

		if (partial_acc)
		{
			// Scalar results are already in lane zero. Insert them directly
			// and sample flags there instead of shuffling ACC out and back.
			mVUmergeRegs(ACC, Fs, _X_Y_Z_W, true);
			if (_XYZW_SS2)
			{
				mVUupdateFlags(mVU, Fs, tempFt);
			}
			else
			{
				mVUupdateFlags(mVU, ACC, Fs, tempFt);
			}
			mVU.regAlloc->clearNeeded(ACC);
		}
		else if (isACC || opType < 3 || opType == 5)
			mVUupdateFlags(mVU, Fs, tempFt);

		mVU.regAlloc->clearNeeded(Fs); // Always Clear Written Reg First
		mVU.regAlloc->clearNeeded(Ft);
		mVU.profiler.EmitOp(opEnum);
	}
	pass3 { mVU_printOP(mVU, opCase, opEnum, isACC); }
	pass4
	{
		if ((opType != 3) && (opType != 4))
			mVUregs.needExactMatch |= 8;
	}
}

// MADDA/MSUBA Opcodes
static void mVU_FMACb(microVU& mVU, int recPass, int opCase, int opType, microOpcode opEnum, int clampType)
{
	pass1 { setupPass1(mVU, opCase, true, false); }
	pass2
	{
		xmm Fs, Ft, ACC, tempFt;
		setupFtReg(mVU, Ft, tempFt, opCase, clampType);

		// The broadcast or immediate is disposable. Keep the source cached
		// and multiply into that temporary without changing operand order.
		const bool direct = x86Emitter::use_avx && !tempFt.IsEmpty() && !_XYZW_SS2 &&
		                    !clampE && !(clampType & cFs);
		Fs = direct ? mVU.regAlloc->allocReg(_Fs_) : mVU.regAlloc->allocReg(_Fs_, 0, _X_Y_Z_W);
		ACC = mVU.regAlloc->allocReg(32, 32, 0xf, false);

		if (_XYZW_SS2)
			xPSHUF.D(ACC, ACC, shuffleSS(_X_Y_Z_W));

		if (clampType & cFt) mVUclamp2(mVU, Ft, xEmptyReg, _X_Y_Z_W);
		if (clampType & cFs) mVUclamp2(mVU, Fs, xEmptyReg, _X_Y_Z_W);

		if (direct)
		{
			if (_XYZW_SS)
			{
				xMUL.SS(Ft, Fs, Ft);
			}
			else
			{
				xMUL.PS(Ft, Fs, Ft);
			}
			mVU.regAlloc->clearNeeded(Fs);
			Fs = Ft;
			Ft = xEmptyReg;
			tempFt = xEmptyReg;
		}
		else if (_XYZW_SS)
		{
			SSE_MULSS(mVU, Fs, Ft);
		}
		else
		{
			SSE_MULPS(mVU, Fs, Ft);
		}

		if (_XYZW_SS || _X_Y_Z_W == 0xf)
		{
			if (_XYZW_SS) SSE_SS[opType](mVU, ACC, Fs, tempFt, xEmptyReg);
			else          SSE_PS[opType](mVU, ACC, Fs, tempFt, xEmptyReg);
			mVUupdateFlags(mVU, ACC, Fs, tempFt);
			if (_XYZW_SS && _X_Y_Z_W != 8)
				xPSHUF.D(ACC, ACC, shuffleSS(_X_Y_Z_W));
		}
		else if (x86Emitter::use_avx && !clampE)
		{
			// Consume the rounded product in place. Keep ACC as the first
			// operand for subtraction and NaN propagation, then blend once.
			if (opType == 0)
			{
				xADD.PS(Fs, ACC, Fs);
			}
			else
			{
				xSUB.PS(Fs, ACC, Fs);
			}
			mVUmergeRegs(ACC, Fs, _X_Y_Z_W);
			mVUupdateFlags(mVU, Fs, tempFt);
		}
		else
		{
			const xmm& tempACC = mVU.regAlloc->allocReg();
			xMOVAPS(tempACC, ACC);
			SSE_PS[opType](mVU, tempACC, Fs, tempFt, xEmptyReg);
			mVUmergeRegs(ACC, tempACC, _X_Y_Z_W);
			// Flag extraction masks inactive lanes, so it can run alongside the blend.
			mVUupdateFlags(mVU, tempACC, Fs, tempFt);
			mVU.regAlloc->clearNeeded(tempACC);
		}

		mVU.regAlloc->clearNeeded(ACC);
		mVU.regAlloc->clearNeeded(Fs);
		mVU.regAlloc->clearNeeded(Ft);
		mVU.profiler.EmitOp(opEnum);
	}
	pass3 { mVU_printOP(mVU, opCase, opEnum, true); }
	pass4 { mVUregs.needExactMatch |= 8; }
}

// MADD Opcodes
static void mVU_FMACc(microVU& mVU, int recPass, int opCase, microOpcode opEnum, int clampType, bool subtract = false)
{
	pass1 { setupPass1(mVU, opCase, false, false); }
	pass2
	{
		xmm Fs, Ft, ACC, tempFt;
		setupFtReg(mVU, Ft, tempFt, opCase, clampType);

		// MADD reads ACC. Never clamp the cached architectural value in
		// place. A scalar clone also selects Y/Z/W without a restore shuffle.
		const bool clamp_acc = clampE || ((clampType & cACC) &&
											 (CHECK_VU_OVERFLOW(mVU.index) || CHECK_VU_SIGN_OVERFLOW(mVU.index)));
		const int acc_mask = _XYZW_SS ? _X_Y_Z_W : 0xf;
		ACC = (_XYZW_SS2 || clamp_acc) ? mVU.regAlloc->allocReg(32, 0, acc_mask) : mVU.regAlloc->allocReg(32);
		const bool multiplied = TryVectorFmac(mVU, _Fd_, 2, clampType, Ft, tempFt, Fs);
		if (!multiplied)
		{
			Fs = AllocateFmacResult(mVU, tempFt);
			if (clampType & cFt)
			{
				mVUclamp2(mVU, Ft, xEmptyReg, _X_Y_Z_W);
			}
			if (clampType & cFs)
			{
				mVUclamp2(mVU, Fs, xEmptyReg, _X_Y_Z_W);
			}
		}
		if (clampType & cACC)
		{
			mVUclamp2(mVU, ACC, xEmptyReg, _X_Y_Z_W);
		}

		if (_XYZW_SS)
		{
			if (!multiplied)
			{
				SSE_MULSS(mVU, Fs, Ft);
			}
			if (subtract)
			{
				xSUB.SS(Fs, ACC, Fs);
			}
			else
			{
				SSE_ADDSS(mVU, Fs, ACC, tempFt);
			}
		}
		else
		{
			if (!multiplied)
			{
				SSE_MULPS(mVU, Fs, Ft);
			}
			if (subtract)
			{
				xSUB.PS(Fs, ACC, Fs);
			}
			else
			{
				SSE_ADDPS(mVU, Fs, ACC, tempFt);
			}
		}

		mVUupdateFlags(mVU, Fs, tempFt);

		mVU.regAlloc->clearNeeded(Fs); // Always Clear Written Reg First
		mVU.regAlloc->clearNeeded(Ft);
		mVU.regAlloc->clearNeeded(ACC);
		mVU.profiler.EmitOp(opEnum);
	}
	pass3 { mVU_printOP(mVU, opCase, opEnum, false); }
	pass4 { mVUregs.needExactMatch |= 8; }
}

// MSUB Opcodes
static void mVU_FMACd(microVU& mVU, int recPass, int opCase, microOpcode opEnum, int clampType)
{
	// With a read-only ACC, the rounded product can become the result.
	// Keep the original path when subtraction must clamp either input.
	if (x86Emitter::use_avx && !clampE && !(clampType & cACC))
	{
		mVU_FMACc(mVU, recPass, opCase, opEnum, clampType, true);
		return;
	}
	pass1 { setupPass1(mVU, opCase, false, false); }
	pass2
	{
		xmm Fs, Ft, Fd, tempFt;
		setupFtReg(mVU, Ft, tempFt, opCase, clampType);

		Fs = mVU.regAlloc->allocReg(_Fs_,  0, _X_Y_Z_W);
		Fd = mVU.regAlloc->allocReg(32, _Fd_, _X_Y_Z_W);

		if (clampType & cFt)  mVUclamp2(mVU, Ft, xEmptyReg, _X_Y_Z_W);
		if (clampType & cFs)  mVUclamp2(mVU, Fs, xEmptyReg, _X_Y_Z_W);
		if (clampType & cACC) mVUclamp2(mVU, Fd, xEmptyReg, _X_Y_Z_W);

		if (_XYZW_SS) { SSE_SS[2](mVU, Fs, Ft, xEmptyReg, xEmptyReg); SSE_SS[1](mVU, Fd, Fs, tempFt, xEmptyReg); }
		else          { SSE_PS[2](mVU, Fs, Ft, xEmptyReg, xEmptyReg); SSE_PS[1](mVU, Fd, Fs, tempFt, xEmptyReg); }

		mVUupdateFlags(mVU, Fd, Fs, tempFt);

		mVU.regAlloc->clearNeeded(Fd); // Always Clear Written Reg First
		mVU.regAlloc->clearNeeded(Ft);
		mVU.regAlloc->clearNeeded(Fs);
		mVU.profiler.EmitOp(opEnum);
	}
	pass3 { mVU_printOP(mVU, opCase, opEnum, false); }
	pass4 { mVUregs.needExactMatch |= 8; }
}

// Feed cached vectors directly to unary operations. Scalar Y/Z/W
// still need the allocator's shuffle into the low lane.
template <typename Emit>
static void EmitUnaryVF(microVU& mVU, bool separate, Emit emit)
{
	if (separate && _Fs_ != _Ft_ && _X_Y_Z_W && !_XYZW_SS2 && mVU.regAlloc->hasRegVF(_Fs_))
	{
		const xmm& source = mVU.regAlloc->allocReg(_Fs_);
		const xmm& result = mVU.regAlloc->allocOverwriteVF(_Ft_, _X_Y_Z_W);
		emit(result, source);
		mVU.regAlloc->clearNeeded(source);
		mVU.regAlloc->clearNeeded(result);
	}
	else
	{
		const bool reuse = _Fs_ == _Ft_ && _X_Y_Z_W == 0xf;
		const xmm& result = mVU.regAlloc->allocReg(_Fs_, _Ft_, _X_Y_Z_W, !reuse);
		emit(result, result);
		mVU.regAlloc->clearNeeded(result);
	}
}

// ABS Opcode
mVUop(mVU_ABS)
{
	pass1 { mVUanalyzeFMAC2(mVU, _Fs_, _Ft_); }
	pass2
	{
		if (!_Ft_)
			return;
		EmitUnaryVF(mVU, x86Emitter::use_avx, [](const xmm& result, const xmm& source) {
			xAND.PS(result, source, ptr128[mVUglob.absclip]);
		});
		mVU.profiler.EmitOp(opABS);
	}
	pass3
	{
		mVUlog("ABS");
		mVUlogFtFs();
	}
}

// OPMULA Opcode
mVUop(mVU_OPMULA)
{
	pass1 { mVUanalyzeFMAC1(mVU, 0, _Fs_, _Ft_); }
	pass2
	{
		const xmm& Ft = mVU.regAlloc->allocReg<0xD2>(_Ft_, 0, _X_Y_Z_W);
		const xmm& Fs = mVU.regAlloc->allocReg<0xC9>(_Fs_, 32, _X_Y_Z_W);

		SSE_MULPS(mVU, Fs, Ft);
		mVU.regAlloc->clearNeeded(Ft);
		mVUupdateFlags(mVU, Fs);
		mVU.regAlloc->clearNeeded(Fs);
		mVU.profiler.EmitOp(opOPMULA);
	}
	pass3
	{
		mVUlog("OPMULA");
		mVUlogACC();
		mVUlogFt();
	}
	pass4 { mVUregs.needExactMatch |= 8; }
}

// OPMSUB Opcode
mVUop(mVU_OPMSUB)
{
	pass1 { mVUanalyzeFMAC1(mVU, _Fd_, _Fs_, _Ft_); }
	pass2
	{
		const xmm& Ft = mVU.regAlloc->allocReg<0xD2>(_Ft_, 0, 0xf);
		const xmm& Fs = mVU.regAlloc->allocReg<0xC9>(_Fs_, 0, 0xf);
		const xmm& ACC = mVU.regAlloc->allocReg(32, _Fd_, _X_Y_Z_W);

		SSE_MULPS(mVU, Fs,  Ft);
		SSE_SUBPS(mVU, ACC, Fs);
		mVU.regAlloc->clearNeeded(Fs);
		mVU.regAlloc->clearNeeded(Ft);
		mVUupdateFlags(mVU, ACC);
		mVU.regAlloc->clearNeeded(ACC);
		mVU.profiler.EmitOp(opOPMSUB);
	}
	pass3
	{
		mVUlog("OPMSUB");
		mVUlogFd();
		mVUlogFt();
	}
	pass4 { mVUregs.needExactMatch |= 8; }
}

// FTOI0/FTIO4/FTIO12/FTIO15 Opcodes
static void mVU_FTOIx(mP, const float* addr, microOpcode opEnum)
{
	pass1 { mVUanalyzeFMAC2(mVU, _Fs_, _Ft_); }
	pass2
	{
		if (!_Ft_)
			return;
		EmitUnaryVF(mVU, !addr || x86Emitter::use_avx, [&](const xmm& result, const xmm& source) {
			const xmm& overflow = mVU.regAlloc->allocReg();
			if (addr)
			{
				xMUL.PS(result, source, ptr128[addr]);
			}
			const xmm& scaled = addr ? result : source;
			// CVTTPS2DQ returns INT_MIN for either overflow. Invert only
			// positive overflow lanes to saturate them to INT_MAX.
			xPCMP.GTD(overflow, scaled, ptr128[mVUglob.I32MAXF]);
			xCVTTPS2DQ(result, scaled);
			xPXOR(result, overflow);
			mVU.regAlloc->clearNeeded(overflow);
		});
		mVU.profiler.EmitOp(opEnum);
	}
	pass3
	{
		mVUlog(microOpcodeName[opEnum]);
		mVUlogFtFs();
	}
}

// ITOF0/ITOF4/ITOF12/ITOF15 Opcodes
static void mVU_ITOFx(mP, const float* addr, microOpcode opEnum)
{
	pass1 { mVUanalyzeFMAC2(mVU, _Fs_, _Ft_); }
	pass2
	{
		if (!_Ft_)
		{
			return;
		}
		EmitUnaryVF(mVU, true, [addr](const xmm& result, const xmm& source) {
			xCVTDQ2PS(result, source);
			if (addr)
			{
				xMUL.PS(result, ptr128[addr]);
			}
		});
		mVU.profiler.EmitOp(opEnum);
	}
	pass3
	{
		mVUlog(microOpcodeName[opEnum]);
		mVUlogFtFs();
	}
}

// Clip Opcode
mVUop(mVU_CLIP)
{
	pass1 { mVUanalyzeFMAC4(mVU, _Fs_, _Ft_); }
	pass2
	{
		const xmm& Fs = mVU.regAlloc->allocReg(_Fs_, 0, 0xf);
		const xmm& Ft = _Ft_ ? mVU.regAlloc->allocReg<0xff>(_Ft_, 0, 0xf) : mVU.regAlloc->allocReg();
		const xmm& neg = mVU.regAlloc->allocReg();

		mVUallocCFLAGa(mVU, gprT1, cFLAG.lastWrite);
		xSHL(gprT1, 6);

		// Match vuCLIP by flooring |W| to the largest denormal. Neither
		// sign of a denormal coordinate can pass the strict comparison.
		if (_Ft_)
		{
			xPAND(Ft, ptr128[mVUglob.absclip]);
			xPMAX.SD(Ft, ptr128[mVUglob.clipMin]);
		}
		else
		{
			xMOVAPS(Ft, ptr128[mVUglob.one]);
		}

		xPXOR(neg, Fs, ptr128[mVUglob.signbit]);
		xPCMP.GTD(Fs, Ft);
		xPCMP.GTD(neg, Ft);
		xPBLEND.W(neg, Fs, 0x55);
		xPACK.SSWB(neg, neg);
		xPMOVMSKB(gprT2, neg);
		xAND(gprT2, 0x3f); // Mask unused stuff
		xAND(gprT1, 0xffffff);
		xOR(gprT1, gprT2);

		mVUallocCFLAGb(mVU, gprT1, cFLAG.write);
		mVU.regAlloc->clearNeeded(Fs);
		mVU.regAlloc->clearNeeded(Ft);
		mVU.regAlloc->clearNeeded(neg);
		mVU.profiler.EmitOp(opCLIP);
	}
	pass3
	{
		mVUlog("CLIP");
		mVUlogCLIP();
	}
}

//------------------------------------------------------------------
// Micro VU Micromode Upper instructions
//------------------------------------------------------------------

mVUop(mVU_ADD)    { mVU_FMACa(mVU, recPass, 1, 0, false, opADD,    0);  }
mVUop(mVU_ADDi)   { mVU_FMACa(mVU, recPass, 3, 5, false, opADDi,   0);  }
mVUop(mVU_ADDq)   { mVU_FMACa(mVU, recPass, 4, 0, false, opADDq,   0);  }
mVUop(mVU_ADDx)   { mVU_FMACa(mVU, recPass, 2, 0, false, opADDx,   0);  }
mVUop(mVU_ADDy)   { mVU_FMACa(mVU, recPass, 2, 0, false, opADDy,   0);  }
mVUop(mVU_ADDz)   { mVU_FMACa(mVU, recPass, 2, 0, false, opADDz,   0);  }
mVUop(mVU_ADDw)   { mVU_FMACa(mVU, recPass, 2, 0, false, opADDw,   0);  }
mVUop(mVU_ADDA)   { mVU_FMACa(mVU, recPass, 1, 0, true,  opADDA,   0);  }
mVUop(mVU_ADDAi)  { mVU_FMACa(mVU, recPass, 3, 0, true,  opADDAi,  0);  }
mVUop(mVU_ADDAq)  { mVU_FMACa(mVU, recPass, 4, 0, true,  opADDAq,  0);  }
mVUop(mVU_ADDAx)  { mVU_FMACa(mVU, recPass, 2, 0, true,  opADDAx,  0);  }
mVUop(mVU_ADDAy)  { mVU_FMACa(mVU, recPass, 2, 0, true,  opADDAy,  0);  }
mVUop(mVU_ADDAz)  { mVU_FMACa(mVU, recPass, 2, 0, true,  opADDAz,  0);  }
mVUop(mVU_ADDAw)  { mVU_FMACa(mVU, recPass, 2, 0, true,  opADDAw,  0);  }
mVUop(mVU_SUB)    { mVU_FMACa(mVU, recPass, 1, 1, false, opSUB,  (_XYZW_PS)?(cFs|cFt):0);   } // Clamp (Kingdom Hearts I (VU0))
mVUop(mVU_SUBi)   { mVU_FMACa(mVU, recPass, 3, 1, false, opSUBi, (_XYZW_PS)?(cFs|cFt):0);   } // Clamp (Kingdom Hearts I (VU0))
mVUop(mVU_SUBq)   { mVU_FMACa(mVU, recPass, 4, 1, false, opSUBq, (_XYZW_PS)?(cFs|cFt):0);   } // Clamp (Kingdom Hearts I (VU0))
mVUop(mVU_SUBx)   { mVU_FMACa(mVU, recPass, 2, 1, false, opSUBx, (_XYZW_PS)?(cFs|cFt):0);   } // Clamp (Kingdom Hearts I (VU0))
mVUop(mVU_SUBy)   { mVU_FMACa(mVU, recPass, 2, 1, false, opSUBy, (_XYZW_PS)?(cFs|cFt):0);   } // Clamp (Kingdom Hearts I (VU0))
mVUop(mVU_SUBz)   { mVU_FMACa(mVU, recPass, 2, 1, false, opSUBz, (_XYZW_PS)?(cFs|cFt):0);   } // Clamp (Kingdom Hearts I (VU0))
mVUop(mVU_SUBw)   { mVU_FMACa(mVU, recPass, 2, 1, false, opSUBw, (_XYZW_PS)?(cFs|cFt):0);   } // Clamp (Kingdom Hearts I (VU0))
mVUop(mVU_SUBA)   { mVU_FMACa(mVU, recPass, 1, 1, true,  opSUBA,   0);  }
mVUop(mVU_SUBAi)  { mVU_FMACa(mVU, recPass, 3, 1, true,  opSUBAi,  0);  }
mVUop(mVU_SUBAq)  { mVU_FMACa(mVU, recPass, 4, 1, true,  opSUBAq,  0);  }
mVUop(mVU_SUBAx)  { mVU_FMACa(mVU, recPass, 2, 1, true,  opSUBAx,  0);  }
mVUop(mVU_SUBAy)  { mVU_FMACa(mVU, recPass, 2, 1, true,  opSUBAy,  0);  }
mVUop(mVU_SUBAz)  { mVU_FMACa(mVU, recPass, 2, 1, true,  opSUBAz,  0);  }
mVUop(mVU_SUBAw)  { mVU_FMACa(mVU, recPass, 2, 1, true,  opSUBAw,  0);  }
mVUop(mVU_MUL)    { mVU_FMACa(mVU, recPass, 1, 2, false, opMUL,  (_XYZW_PS)?(cFs|cFt):cFs); } // Clamp (TOTA, DoM, Ice Age (VU0))
mVUop(mVU_MULi)   { mVU_FMACa(mVU, recPass, 3, 2, false, opMULi, (_XYZW_PS)?(cFs|cFt):cFs); } // Clamp (TOTA, DoM, Ice Age (VU0))
mVUop(mVU_MULq)   { mVU_FMACa(mVU, recPass, 4, 2, false, opMULq, (_XYZW_PS)?(cFs|cFt):cFs); } // Clamp (TOTA, DoM, Ice Age (VU0))
mVUop(mVU_MULx)   { mVU_FMACa(mVU, recPass, 2, 2, false, opMULx, (_XYZW_PS)?(cFs|cFt):cFs); } // Clamp (TOTA, DoM, Ice Age (vu0))
mVUop(mVU_MULy)   { mVU_FMACa(mVU, recPass, 2, 2, false, opMULy, (_XYZW_PS)?(cFs|cFt):cFs); } // Clamp (TOTA, DoM, Ice Age (VU0))
mVUop(mVU_MULz)   { mVU_FMACa(mVU, recPass, 2, 2, false, opMULz, (_XYZW_PS)?(cFs|cFt):cFs); } // Clamp (TOTA, DoM, Ice Age (VU0))
mVUop(mVU_MULw)   { mVU_FMACa(mVU, recPass, 2, 2, false, opMULw, (_XYZW_PS)?(cFs|cFt):cFs); } // Clamp (TOTA, DoM, Ice Age (VU0))
mVUop(mVU_MULA)   { mVU_FMACa(mVU, recPass, 1, 2, true,  opMULA,   0);  }
mVUop(mVU_MULAi)  { mVU_FMACa(mVU, recPass, 3, 2, true,  opMULAi,  0);  }
mVUop(mVU_MULAq)  { mVU_FMACa(mVU, recPass, 4, 2, true,  opMULAq,  0);  }
mVUop(mVU_MULAx)  { mVU_FMACa(mVU, recPass, 2, 2, true,  opMULAx,  cFs);} // Clamp (TOTA, DoM, ...)
mVUop(mVU_MULAy)  { mVU_FMACa(mVU, recPass, 2, 2, true,  opMULAy,  cFs);} // Clamp (TOTA, DoM, ...)
mVUop(mVU_MULAz)  { mVU_FMACa(mVU, recPass, 2, 2, true,  opMULAz,  cFs);} // Clamp (TOTA, DoM, ...)
mVUop(mVU_MULAw)  { mVU_FMACa(mVU, recPass, 2, 2, true,  opMULAw, (_XYZW_PS) ? (cFs | cFt) : cFs); } // Clamp (TOTA, DoM, ...)- Ft for Superman - Shadow Of Apokolips
mVUop(mVU_MADD)   { mVU_FMACc(mVU, recPass, 1,           opMADD,   0); }
mVUop(mVU_MADDi)  { mVU_FMACc(mVU, recPass, 3,           opMADDi,  0); }
mVUop(mVU_MADDq)  { mVU_FMACc(mVU, recPass, 4,           opMADDq,  0); }
mVUop(mVU_MADDx)  { mVU_FMACc(mVU, recPass, 2,           opMADDx,  cFs); } // Clamp (TOTA, DoM, ...)
mVUop(mVU_MADDy)  { mVU_FMACc(mVU, recPass, 2,           opMADDy,  cFs); } // Clamp (TOTA, DoM, ...)
mVUop(mVU_MADDz)  { mVU_FMACc(mVU, recPass, 2,           opMADDz,  cFs); } // Clamp (TOTA, DoM, ...)
mVUop(mVU_MADDw)  { mVU_FMACc(mVU, recPass, 2,           opMADDw, (isCOP2)?(cACC|cFt|cFs):cFs);} // Clamp (ICO (COP2), TOTA, DoM)
mVUop(mVU_MADDA)  { mVU_FMACb(mVU, recPass, 1, 0,        opMADDA,  0);  }
mVUop(mVU_MADDAi) { mVU_FMACb(mVU, recPass, 3, 0,        opMADDAi, 0);  }
mVUop(mVU_MADDAq) { mVU_FMACb(mVU, recPass, 4, 0,        opMADDAq, 0);  }
mVUop(mVU_MADDAx) { mVU_FMACb(mVU, recPass, 2, 0,        opMADDAx, cFs);} // Clamp (TOTA, DoM, ...)
mVUop(mVU_MADDAy) { mVU_FMACb(mVU, recPass, 2, 0,        opMADDAy, cFs);} // Clamp (TOTA, DoM, ...)
mVUop(mVU_MADDAz) { mVU_FMACb(mVU, recPass, 2, 0,        opMADDAz, cFs);} // Clamp (TOTA, DoM, ...)
mVUop(mVU_MADDAw) { mVU_FMACb(mVU, recPass, 2, 0,        opMADDAw, cFs);} // Clamp (TOTA, DoM, ...)
mVUop(mVU_MSUB)   { mVU_FMACd(mVU, recPass, 1,           opMSUB,  (isCOP2) ? cFs : 0); } // Clamp ( Superman - Shadow Of Apokolips)
mVUop(mVU_MSUBi)  { mVU_FMACd(mVU, recPass, 3,           opMSUBi,  0);  }
mVUop(mVU_MSUBq)  { mVU_FMACd(mVU, recPass, 4,           opMSUBq,  0);  }
mVUop(mVU_MSUBx)  { mVU_FMACd(mVU, recPass, 2,           opMSUBx,  0);  }
mVUop(mVU_MSUBy)  { mVU_FMACd(mVU, recPass, 2,           opMSUBy,  0);  }
mVUop(mVU_MSUBz)  { mVU_FMACd(mVU, recPass, 2,           opMSUBz,  0);  }
mVUop(mVU_MSUBw)  { mVU_FMACd(mVU, recPass, 2,           opMSUBw,  0);  }
mVUop(mVU_MSUBA)  { mVU_FMACb(mVU, recPass, 1, 1,        opMSUBA,  0);  }
mVUop(mVU_MSUBAi) { mVU_FMACb(mVU, recPass, 3, 1,        opMSUBAi, 0);  }
mVUop(mVU_MSUBAq) { mVU_FMACb(mVU, recPass, 4, 1,        opMSUBAq, 0);  }
mVUop(mVU_MSUBAx) { mVU_FMACb(mVU, recPass, 2, 1,        opMSUBAx, 0);  }
mVUop(mVU_MSUBAy) { mVU_FMACb(mVU, recPass, 2, 1,        opMSUBAy, 0);  }
mVUop(mVU_MSUBAz) { mVU_FMACb(mVU, recPass, 2, 1,        opMSUBAz, 0);  }
mVUop(mVU_MSUBAw) { mVU_FMACb(mVU, recPass, 2, 1,        opMSUBAw, 0);  }
mVUop(mVU_MAX)    { mVU_FMACa(mVU, recPass, 1, 3, false, opMAX,    0);  }
mVUop(mVU_MAXi)   { mVU_FMACa(mVU, recPass, 3, 3, false, opMAXi,   0);  }
mVUop(mVU_MAXx)   { mVU_FMACa(mVU, recPass, 2, 3, false, opMAXx,   0);  }
mVUop(mVU_MAXy)   { mVU_FMACa(mVU, recPass, 2, 3, false, opMAXy,   0);  }
mVUop(mVU_MAXz)   { mVU_FMACa(mVU, recPass, 2, 3, false, opMAXz,   0);  }
mVUop(mVU_MAXw)   { mVU_FMACa(mVU, recPass, 2, 3, false, opMAXw,   0);  }
mVUop(mVU_MINI)   { mVU_FMACa(mVU, recPass, 1, 4, false, opMINI,   0);  }
mVUop(mVU_MINIi)  { mVU_FMACa(mVU, recPass, 3, 4, false, opMINIi,  0);  }
mVUop(mVU_MINIx)  { mVU_FMACa(mVU, recPass, 2, 4, false, opMINIx,  0);  }
mVUop(mVU_MINIy)  { mVU_FMACa(mVU, recPass, 2, 4, false, opMINIy,  0);  }
mVUop(mVU_MINIz)  { mVU_FMACa(mVU, recPass, 2, 4, false, opMINIz,  0);  }
mVUop(mVU_MINIw)  { mVU_FMACa(mVU, recPass, 2, 4, false, opMINIw,  0);  }
mVUop(mVU_FTOI0)  { mVU_FTOIx(mX, NULL,                  opFTOI0);      }
mVUop(mVU_FTOI4)  { mVU_FTOIx(mX, mVUglob.FTOI_4,        opFTOI4);      }
mVUop(mVU_FTOI12) { mVU_FTOIx(mX, mVUglob.FTOI_12,       opFTOI12);     }
mVUop(mVU_FTOI15) { mVU_FTOIx(mX, mVUglob.FTOI_15,       opFTOI15);     }
mVUop(mVU_ITOF0)  { mVU_ITOFx(mX, NULL,                  opITOF0);      }
mVUop(mVU_ITOF4)  { mVU_ITOFx(mX, mVUglob.ITOF_4,        opITOF4);      }
mVUop(mVU_ITOF12) { mVU_ITOFx(mX, mVUglob.ITOF_12,       opITOF12);     }
mVUop(mVU_ITOF15) { mVU_ITOFx(mX, mVUglob.ITOF_15,       opITOF15);     }
mVUop(mVU_NOP)    { pass2 { mVU.profiler.EmitOp(opNOP); } pass3 { mVUlog("NOP"); } }
