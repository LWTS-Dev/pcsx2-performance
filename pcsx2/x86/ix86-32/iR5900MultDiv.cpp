// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include <bit>

#include "Common.h"
#include "R5900OpcodeTables.h"
#include "x86/iR5900.h"

using namespace x86Emitter;

namespace Interp = R5900::Interpreter::OpcodeImpl;

namespace R5900::Dynarec::OpcodeImpl
{

/*********************************************************
* Register mult/div & Register trap logic                *
* Format:  OP rs, rt                                     *
*********************************************************/
#ifndef MULTDIV_RECOMPILE

REC_FUNC_DEL(MULT, MIPS_Rd);
REC_FUNC_DEL(MULTU, MIPS_Rd);
REC_FUNC_DEL(MULT1, MIPS_Rd);
REC_FUNC_DEL(MULTU1, MIPS_Rd);

REC_FUNC(DIV);
REC_FUNC(DIVU);
REC_FUNC(DIV1);
REC_FUNC(DIVU1);

REC_FUNC_DEL(MADD, MIPS_Rd);
REC_FUNC_DEL(MADDU, MIPS_Rd);
REC_FUNC_DEL(MADD1, MIPS_Rd);
REC_FUNC_DEL(MADDU1, MIPS_Rd);

#else

static void recWritebackHILO(int info, bool writed, bool upper)
{
	// writeback low 32 bits, sign extended to 64 bits
	bool eax_sign_extended = false;

	// case 1: LO is already in an XMM - use the xmm
	// case 2: LO is used as an XMM later in the block - use or allocate the XMM
	// case 3: LO is used as a GPR later in the block - use XMM if upper, otherwise use GPR, so it can be renamed
	// case 4: LO is already in a GPR - write to the GPR, or write to memory if upper
	// case 4: LO is not used - writeback to memory

	if (EEINST_LIVETEST(XMMGPR_LO))
	{
		const bool loused = EEINST_USEDTEST(XMMGPR_LO);
		const bool lousedxmm = loused && (upper || EEINST_XMMUSEDTEST(XMMGPR_LO));
		const int xmmlo = lousedxmm ? _allocGPRtoXMMreg(XMMGPR_LO, MODE_READ | MODE_WRITE) : _checkXMMreg(XMMTYPE_GPRREG, XMMGPR_LO, MODE_WRITE);
		if (xmmlo >= 0)
		{
			xCDQE();
			eax_sign_extended = true;
			xPINSR.Q(xRegisterSSE(xmmlo), rax, static_cast<u8>(upper));
		}
		else
		{
			const int gprlo = upper ? -1 : (loused ? _allocX86reg(X86TYPE_GPR, XMMGPR_LO, MODE_WRITE) : _checkX86reg(X86TYPE_GPR, XMMGPR_LO, MODE_WRITE));
			if (gprlo >= 0)
			{
				xMOVSX(xRegister64(gprlo), eax);
			}
			else
			{
				xCDQE();
				eax_sign_extended = true;
				xMOV(ptr64[&cpuRegs.LO.UD[upper]], rax);
			}
		}
	}

	if (EEINST_LIVETEST(XMMGPR_HI))
	{
		const bool hiused = EEINST_USEDTEST(XMMGPR_HI);
		const bool hiusedxmm = hiused && (upper || EEINST_XMMUSEDTEST(XMMGPR_HI));
		const int xmmhi = hiusedxmm ? _allocGPRtoXMMreg(XMMGPR_HI, MODE_READ | MODE_WRITE) : _checkXMMreg(XMMTYPE_GPRREG, XMMGPR_HI, MODE_WRITE);
		if (xmmhi >= 0)
		{
			xMOVSX(rdx, edx);
			xPINSR.Q(xRegisterSSE(xmmhi), rdx, static_cast<u8>(upper));
		}
		else
		{
			const int gprhi = upper ? -1 : (hiused ? _allocX86reg(X86TYPE_GPR, XMMGPR_HI, MODE_WRITE) : _checkX86reg(X86TYPE_GPR, XMMGPR_HI, MODE_WRITE));
			if (gprhi >= 0)
			{
				xMOVSX(xRegister64(gprhi), edx);
			}
			else
			{
				xMOVSX(rdx, edx);
				xMOV(ptr64[&cpuRegs.HI.UD[upper]], rdx);
			}
		}
	}

	// writeback lo to Rd if present
	if (writed && MIPS_Rd && EEINST_LIVETEST(MIPS_Rd))
	{
		// TODO: This can be made optimal by keeping it in an xmm.
		// But currently the templates aren't hooked up for that - we'd need a "allow xmm" flag.
		if (static_cast<u32>(info) & PROCESS_EE_D)
		{
			if (eax_sign_extended)
			{
				xMOV(xRegister64(EEREC_D), rax);
			}
			else
			{
				xMOVSX(xRegister64(EEREC_D), eax);
			}
		}
		else
		{
			if (!eax_sign_extended)
			{
				xCDQE();
			}
			xMOV(ptr64[&cpuRegs.GPR.r[MIPS_Rd].UD[0]], rax);
		}
	}
}


static void recWritebackConstHILO(u64 res, bool writed, int upper)
{
	// It's not often that MULT/DIV are entirely constant. So while the MOV64s here are not optimal
	// by any means, it's not something that's going to be hit often enough to worry about a cache.
	// Except for apparently when it's getting set to all-zeros, but that'll be fine with immediates.
	const s64 loval = static_cast<s64>(static_cast<s32>(static_cast<u32>(res)));
	const s64 hival = static_cast<s64>(static_cast<s32>(static_cast<u32>(res >> 32u)));

	if (EEINST_LIVETEST(XMMGPR_LO))
	{
		const bool lolive = EEINST_USEDTEST(XMMGPR_LO);
		const bool lolivexmm = lolive && (upper || EEINST_XMMUSEDTEST(XMMGPR_LO));
		const int xmmlo = lolivexmm ? _allocGPRtoXMMreg(XMMGPR_LO, MODE_READ | MODE_WRITE) : _checkXMMreg(XMMTYPE_GPRREG, XMMGPR_LO, MODE_WRITE);
		if (xmmlo >= 0)
		{
			xMOV64(rax, loval);
			xPINSR.Q(xRegisterSSE(xmmlo), rax, static_cast<u8>(upper));
		}
		else
		{
			const int gprlo = upper ? -1 : (lolive ? _allocX86reg(X86TYPE_GPR, XMMGPR_LO, MODE_WRITE) : _checkX86reg(X86TYPE_GPR, XMMGPR_LO, MODE_WRITE));
			if (gprlo >= 0)
			{
				xImm64Op(xMOV, xRegister64(gprlo), rax, loval);
			}
			else
			{
				xImm64Op(xMOV, ptr64[&cpuRegs.LO.UD[upper]], rax, loval);
			}
		}
	}

	if (EEINST_LIVETEST(XMMGPR_HI))
	{
		const bool hilive = EEINST_USEDTEST(XMMGPR_HI);
		const bool hilivexmm = hilive && (upper || EEINST_XMMUSEDTEST(XMMGPR_HI));
		const int xmmhi = hilivexmm ? _allocGPRtoXMMreg(XMMGPR_HI, MODE_READ | MODE_WRITE) : _checkXMMreg(XMMTYPE_GPRREG, XMMGPR_HI, MODE_WRITE);
		if (xmmhi >= 0)
		{
			xMOV64(rax, hival);
			xPINSR.Q(xRegisterSSE(xmmhi), rax, static_cast<u8>(upper));
		}
		else
		{
			const int gprhi = upper ? -1 : (hilive ? _allocX86reg(X86TYPE_GPR, XMMGPR_HI, MODE_WRITE) : _checkX86reg(X86TYPE_GPR, XMMGPR_HI, MODE_WRITE));
			if (gprhi >= 0)
			{
				xImm64Op(xMOV, xRegister64(gprhi), rax, hival);
			}
			else
			{
				xImm64Op(xMOV, ptr64[&cpuRegs.HI.UD[upper]], rax, hival);
			}
		}
	}

	// writeback lo to Rd if present
	if (writed && MIPS_Rd && EEINST_LIVETEST(MIPS_Rd))
	{
		_eeOnWriteReg(MIPS_Rd, 0);

		const int regd = _checkX86reg(X86TYPE_GPR, MIPS_Rd, MODE_WRITE);
		if (regd >= 0)
		{
			xImm64Op(xMOV, xRegister64(regd), rax, loval);
		}
		else
		{
			xImm64Op(xMOV, ptr64[&cpuRegs.GPR.r[MIPS_Rd].UD[0]], rax, loval);
		}
	}
}

//// MULT
static void recMULT_const()
{
	s64 const res = (s64)g_cpuConstRegs[MIPS_Rs].SL[0] * (s64)g_cpuConstRegs[MIPS_Rt].SL[0];

	recWritebackConstHILO(res, 1, 0);
}

template <typename Operand>
static void EmitWordProduct(const Operand& source, bool sign, bool immediate, s32 multiplier)
{
	if (immediate && multiplier == 0)
	{
		xXOR(eax, eax);
		xXOR(edx, edx);
	}
	else if (immediate && multiplier == 1)
	{
		xMOV(eax, source);
		if (sign)
		{
			xCDQ();
		}
		else
		{
			xXOR(edx, edx);
		}
	}
	else
	{
		if (immediate)
		{
			xMOV(eax, multiplier);
		}
		if (sign)
		{
			xMUL(source);
		}
		else
		{
			xUMUL(source);
		}
	}
}

static void recMULTsuper(int info, bool sign, bool upper, int process)
{
	const bool const_s = (static_cast<u32>(process) & PROCESS_CONSTS) != 0;
	const bool immediate = const_s || (static_cast<u32>(process) & PROCESS_CONSTT);
	const s32 multiplier = immediate ? g_cpuConstRegs[const_s ? MIPS_Rs : MIPS_Rt].SL[0] : 0;
	if (!immediate)
	{
		if (static_cast<u32>(info) & PROCESS_EE_T)
		{
			xMOV(eax, xRegister32(EEREC_T));
		}
		else
		{
			xMOV(eax, ptr32[&cpuRegs.GPR.r[MIPS_Rt].UL[0]]);
		}
	}

	const int source = const_s ? MIPS_Rt : MIPS_Rs;
	if (static_cast<u32>(info) & (const_s ? PROCESS_EE_T : PROCESS_EE_S))
	{
		EmitWordProduct(xRegister32(const_s ? EEREC_T : EEREC_S), sign, immediate, multiplier);
	}
	else
	{
		EmitWordProduct(ptr32[&cpuRegs.GPR.r[source].UL[0]], sign, immediate, multiplier);
	}

	recWritebackHILO(info, true, upper);
}

static void recMULT_(int info)
{
	recMULTsuper(info, true, false, 0);
}

static void recMULT_consts(int info)
{
	recMULTsuper(info, true, false, PROCESS_CONSTS);
}

static void recMULT_constt(int info)
{
	recMULTsuper(info, true, false, PROCESS_CONSTT);
}

// lo/hi allocation are taken care of in recWritebackHILO().
EERECOMPILE_CODERC0(MULT, static_cast<int>(static_cast<u32>(XMMINFO_READS) | static_cast<u32>(XMMINFO_READT) | (MIPS_Rd ? static_cast<u32>(XMMINFO_WRITED) : 0u)));

//// MULTU
static void recMULTU_const()
{
	const u64 res = (u64)g_cpuConstRegs[MIPS_Rs].UL[0] * (u64)g_cpuConstRegs[MIPS_Rt].UL[0];

	recWritebackConstHILO(res, 1, 0);
}

static void recMULTU_(int info)
{
	recMULTsuper(info, false, false, 0);
}

static void recMULTU_consts(int info)
{
	recMULTsuper(info, false, false, PROCESS_CONSTS);
}

static void recMULTU_constt(int info)
{
	recMULTsuper(info, false, false, PROCESS_CONSTT);
}

// don't specify XMMINFO_WRITELO or XMMINFO_WRITEHI, that is taken care of
EERECOMPILE_CODERC0(MULTU, static_cast<int>(static_cast<u32>(XMMINFO_READS) | static_cast<u32>(XMMINFO_READT) | (MIPS_Rd ? static_cast<u32>(XMMINFO_WRITED) : 0u)));

////////////////////////////////////////////////////
static void recMULT1_const()
{
	s64 const res = (s64)g_cpuConstRegs[MIPS_Rs].SL[0] * (s64)g_cpuConstRegs[MIPS_Rt].SL[0];

	recWritebackConstHILO((u64)res, 1, 1);
}

static void recMULT1_(int info)
{
	recMULTsuper(info, true, true, 0);
}

static void recMULT1_consts(int info)
{
	recMULTsuper(info, true, true, PROCESS_CONSTS);
}

static void recMULT1_constt(int info)
{
	recMULTsuper(info, true, true, PROCESS_CONSTT);
}

EERECOMPILE_CODERC0(MULT1, static_cast<int>(static_cast<u32>(XMMINFO_READS) | static_cast<u32>(XMMINFO_READT) | (MIPS_Rd ? static_cast<u32>(XMMINFO_WRITED) : 0u)));

////////////////////////////////////////////////////
static void recMULTU1_const()
{
	u64 const res = (u64)g_cpuConstRegs[MIPS_Rs].UL[0] * (u64)g_cpuConstRegs[MIPS_Rt].UL[0];

	recWritebackConstHILO(res, 1, 1);
}

static void recMULTU1_(int info)
{
	recMULTsuper(info, false, true, 0);
}

static void recMULTU1_consts(int info)
{
	recMULTsuper(info, false, true, PROCESS_CONSTS);
}

static void recMULTU1_constt(int info)
{
	recMULTsuper(info, false, true, PROCESS_CONSTT);
}

EERECOMPILE_CODERC0(MULTU1, static_cast<int>(static_cast<u32>(XMMINFO_READS) | static_cast<u32>(XMMINFO_READT) | (MIPS_Rd ? static_cast<u32>(XMMINFO_WRITED) : 0u)));

//// DIV

static void recDIVconst(int upper)
{
	const s32 dividend = g_cpuConstRegs[MIPS_Rs].SL[0];
	const s32 divisor = g_cpuConstRegs[MIPS_Rt].SL[0];
	s32 quotient;
	s32 remainder;
	if (divisor == -1)
	{
		// Negate in unsigned arithmetic so INT_MIN wraps to itself.
		quotient = static_cast<s32>(0u - static_cast<u32>(dividend));
		remainder = 0;
	}
	else if (divisor == 0)
	{
		quotient = (dividend < 0) ? 1 : -1;
		remainder = dividend;
	}
	else
	{
		quotient = dividend / divisor;
		remainder = dividend % divisor;
	}
	const u32 lo = static_cast<u32>(quotient);
	const u64 hi = static_cast<u32>(remainder);
	recWritebackConstHILO((hi << 32u) | lo, false, upper);
}

static void recDIV_const()
{
	recDIVconst(0);
}

static void emitDivideByZero(bool sign)
{
	xMOV(edx, eax);
	if (sign) //set EAX to (EAX < 0)?1:-1
	{
		xSAR(eax, 31); //(EAX < 0)?-1:0
		xSHL(eax, 1); //(EAX < 0)?-2:0
		xNOT(eax); //(EAX < 0)?1:-1
	}
	else
	{
		xMOV(eax, 0xffffffff);
	}
}

static void emitHostDivide(const xRegister32& divisor, bool sign)
{
	if (sign)
	{
		xCDQ();
		xDIV(divisor);
	}
	else
	{
		xXOR(edx, edx);
		xUDIV(divisor);
	}
}

static void recDIVsuper(int info, bool sign, bool upper, int process)
{
	const xRegister32 divisor((static_cast<u32>(info) & PROCESS_EE_T) ? EEREC_T : ecx.GetId());
	if (!(static_cast<u32>(info) & PROCESS_EE_T))
	{
		xMOV(divisor, ptr[&cpuRegs.GPR.r[MIPS_Rt].UL[0]]);
	}

	// can't use edx, it's part of the dividend
	pxAssert(divisor.GetId() != edx.GetId());

	// Both cases have a zero remainder. CMP sets carry only for a zero
	// divisor, where the EE quotient is -1 for both DIV and DIVU.
	const bool same = MIPS_Rs == MIPS_Rt;
	const bool constant = (static_cast<u32>(process) & PROCESS_CONSTS) != 0;
	const u32 dividend = constant ? g_cpuConstRegs[MIPS_Rs].UL[0] : 0;
	const bool zero = constant && dividend == 0;
	if (same || zero)
	{
		xCMP(divisor, 1);
		xSBB(eax, eax);
		if (same)
		{
			xOR(eax, 1);
		}
		xXOR(edx, edx);
		recWritebackHILO(info, false, upper);
		return;
	}

	if (constant)
	{
		xMOV(eax, dividend);
	}
	else
	{
		_eeMoveGPRtoR(eax, MIPS_Rs);
	}

	// Only INT_MIN / -1 overflows the signed host divide.
	u8* end1 = nullptr;
	if (sign && (!constant || dividend == 0x80000000u))
	{
		xCMP(eax, (-2147483647 - 1));
		u8* cont1 = JNE8(0);
		xCMP(divisor, -1);
		u8* cont2 = JNE8(0);
		//overflow case:
		xXOR(edx, edx); //EAX remains 0x80000000
		end1 = JMP8(0);

		x86SetJ8(cont1);
		x86SetJ8(cont2);
	}

	xCMP(divisor, 0);
	u8* cont3 = JNE8(0);
	emitDivideByZero(sign);
	u8* end2 = JMP8(0);

	x86SetJ8(cont3);
	emitHostDivide(divisor, sign);

	if (end1)
	{
		x86SetJ8(end1);
	}
	x86SetJ8(end2);

	// need to execute regardless of bad divide
	recWritebackHILO(info, false, upper);
}

// For non-powers of two, 2^k < d < 2^(k+1). The reciprocal fits
// in 32 bits. Keep the original dividend in ECX for the remainder.
static void emitReciprocalQuotient(u32 magnitude, bool sign)
{
	const u8 shift = static_cast<u8>(std::bit_width(magnitude) - 1);
	const u64 scale = u64{1} << (32 + shift);
	const u32 floor = static_cast<u32>(scale / magnitude);
	const u32 error = static_cast<u32>(scale % magnitude);
	if (sign)
	{
		// Rounding up is exact after truncation for |n| <= 2^31:
		// |n| * (d - error) < scale. The multiplier has its sign bit
		// set, so add the dividend back to the signed high product.
		xMOV(edx, floor + 1u);
		xMUL(edx);
		xADD(edx, ecx);
		xSAR(edx, shift);
		xMOV(eax, ecx);
		xSHR(eax, 31);
		xADD(eax, edx);
		return;
	}

	// For the full unsigned range, select the smaller rounding error.
	// Round down with m*(n+1) as m*n+m so UINT_MAX never wraps.
	const bool round_down = magnitude - error > (1u << shift);
	const u32 multiplier = round_down ? floor : floor + 1u;
	xMOV(edx, multiplier);
	xUMUL(edx);
	if (round_down)
	{
		xADD(eax, std::bit_cast<s32>(multiplier));
		xADC(edx, 0);
	}
	xMOV(eax, edx);
	xSHR(eax, shift);
}

static void emitConstantQuotient(u32 magnitude, bool sign)
{
	xMOV(ecx, eax);
	if (std::has_single_bit(magnitude))
	{
		// Signed division truncates toward zero. Bias only negative inputs.
		const u8 shift = static_cast<u8>(std::countr_zero(magnitude));
		xCDQ();
		xSHR(edx, static_cast<u8>(32 - shift));
		xADD(eax, edx);
		xSAR(eax, shift);
	}
	else
	{
		emitReciprocalQuotient(magnitude, sign);
	}

	if (EEINST_LIVETEST(XMMGPR_HI))
	{
		// Remainder keeps the dividend's sign even for negative divisors.
		xMUL(edx, eax, std::bit_cast<s32>(0u - magnitude));
		xADD(edx, ecx);
	}
}

// Rt is constant and Rs is live. Resolve exceptional divisors while compiling the block.
static void recDivideByConstant(int info, bool sign, bool upper)
{
	const u32 divisor = g_cpuConstRegs[MIPS_Rt].UL[0];
	_eeMoveGPRtoR(eax, MIPS_Rs);
	if (divisor == 0u)
	{
		emitDivideByZero(sign);
	}
	else if (divisor == 1u || (sign && divisor == 0xffffffffu))
	{
		if (divisor != 1u)
		{
			xNEG(eax);
		}
		xXOR(edx, edx);
	}
	else if (!sign && std::has_single_bit(divisor))
	{
		xMOV(edx, eax);
		xAND(edx, std::bit_cast<s32>(divisor - 1u));
		xSHR(eax, static_cast<u8>(std::countr_zero(divisor)));
	}
	else
	{
		const bool negative = sign && (divisor & 0x80000000u);
		emitConstantQuotient(negative ? 0u - divisor : divisor, sign);
		if (negative)
		{
			xNEG(eax);
		}
	}
	recWritebackHILO(info, false, upper);
}

static void recDIV_(int info)
{
	recDIVsuper(info, 1, 0, 0);
}

static void recDIV_consts(int info)
{
	recDIVsuper(info, 1, 0, PROCESS_CONSTS);
}

static void recDIV_constt(int info)
{
	recDivideByConstant(info, true, false);
}

// We handle S reading in the routine itself, since it needs to go into eax.
EERECOMPILE_CODERC0(DIV, /*XMMINFO_READS |*/ XMMINFO_READT);

//// DIVU
static void recDIVUconst(int upper)
{
	u32 quot, rem;
	if (g_cpuConstRegs[MIPS_Rt].UL[0] != 0)
	{
		quot = g_cpuConstRegs[MIPS_Rs].UL[0] / g_cpuConstRegs[MIPS_Rt].UL[0];
		rem = g_cpuConstRegs[MIPS_Rs].UL[0] % g_cpuConstRegs[MIPS_Rt].UL[0];
	}
	else
	{
		quot = 0xffffffff;
		rem = g_cpuConstRegs[MIPS_Rs].UL[0];
	}

	recWritebackConstHILO((u64)quot | ((u64)rem << 32u), 0, upper);
}

static void recDIVU_const()
{
	recDIVUconst(0);
}

static void recDIVU_(int info)
{
	recDIVsuper(info, false, false, 0);
}

static void recDIVU_consts(int info)
{
	recDIVsuper(info, false, false, PROCESS_CONSTS);
}

static void recDIVU_constt(int info)
{
	recDivideByConstant(info, false, false);
}

EERECOMPILE_CODERC0(DIVU, /*XMMINFO_READS |*/ XMMINFO_READT);

static void recDIV1_const()
{
	recDIVconst(1);
}

static void recDIV1_(int info)
{
	recDIVsuper(info, true, true, 0);
}

static void recDIV1_consts(int info)
{
	recDIVsuper(info, true, true, PROCESS_CONSTS);
}

static void recDIV1_constt(int info)
{
	recDivideByConstant(info, true, true);
}

EERECOMPILE_CODERC0(DIV1, /*XMMINFO_READS |*/ XMMINFO_READT);

static void recDIVU1_const()
{
	recDIVUconst(1);
}

static void recDIVU1_(int info)
{
	recDIVsuper(info, false, true, 0);
}

static void recDIVU1_consts(int info)
{
	recDIVsuper(info, false, true, PROCESS_CONSTS);
}

static void recDIVU1_constt(int info)
{
	recDivideByConstant(info, false, true);
}

EERECOMPILE_CODERC0(DIVU1, /*XMMINFO_READS |*/ XMMINFO_READT);

static void writeBackMAddToHiLoRd(int hiloID)
{
	// eax -> LO, edx -> HI
	xCDQE();
	if (MIPS_Rd)
	{
		_eeOnWriteReg(MIPS_Rd, 1);
		_deleteEEreg(MIPS_Rd, 0);
		xMOV(ptr[&cpuRegs.GPR.r[MIPS_Rd].UD[0]], rax);
	}
	xMOV(ptr[&cpuRegs.LO.UD[hiloID]], rax);

	xMOVSX(rax, edx);
	xMOV(ptr[&cpuRegs.HI.UD[hiloID]], rax);
}

struct MAddConstant
{
	u64 value;
};

static void addConstantAndWriteBackToHiLoRd(int hiloID, MAddConstant addend)
{
	const xRegister32& ehi = edx;

	_deleteEEreg(XMMGPR_LO, 1);
	_deleteEEreg(XMMGPR_HI, 1);

	xMOV(eax, ptr[&cpuRegs.LO.UL[static_cast<sptr>(hiloID) * 2]]);
	xMOV(ehi, ptr[&cpuRegs.HI.UL[static_cast<sptr>(hiloID) * 2]]);
	xADD(eax, std::bit_cast<s32>(static_cast<u32>(addend.value)));
	xADC(ehi, std::bit_cast<s32>(static_cast<u32>(addend.value >> 32u)));
	writeBackMAddToHiLoRd(hiloID);
}

static void addEaxEdxAndWriteBackToHiLoRd(int hiloID)
{
	xADD(eax, ptr[&cpuRegs.LO.UL[static_cast<sptr>(hiloID) * 2]]);
	xADC(edx, ptr[&cpuRegs.HI.UL[static_cast<sptr>(hiloID) * 2]]);

	writeBackMAddToHiLoRd(hiloID);
}

template <bool Signed, int Bank>
static void recMultiplyAdd()
{
	if (GPR_IS_CONST2(MIPS_Rs, MIPS_Rt))
	{
		u64 result;
		if constexpr (Signed)
		{
			result = static_cast<u64>(static_cast<s64>(g_cpuConstRegs[MIPS_Rs].SL[0]) * g_cpuConstRegs[MIPS_Rt].SL[0]);
		}
		else
		{
			result = static_cast<u64>(g_cpuConstRegs[MIPS_Rs].UL[0]) * g_cpuConstRegs[MIPS_Rt].UL[0];
		}
		addConstantAndWriteBackToHiLoRd(Bank, MAddConstant{result});
		return;
	}

	_deleteEEreg(XMMGPR_LO, 1);
	_deleteEEreg(XMMGPR_HI, 1);

	// Consume both inputs before invalidating Rd, which may alias either
	// source. Dirty host registers do not need a round trip through RAM.
	const bool swap = GPR_IS_CONST1(MIPS_Rt);
	const int rhs = swap ? MIPS_Rs : MIPS_Rt;
	_eeMoveGPRtoR(eax, swap ? MIPS_Rt : MIPS_Rs, false);
	const int cached = _checkX86reg(X86TYPE_GPR, rhs, MODE_READ);
	if (cached >= 0)
	{
		Signed ? xMUL(xRegister32(cached)) : xUMUL(xRegister32(cached));
	}
	else if (_checkXMMreg(XMMTYPE_GPRREG, rhs, MODE_READ) >= 0 || rhs == 0)
	{
		_eeMoveGPRtoR(ecx, rhs, false);
		Signed ? xMUL(ecx) : xUMUL(ecx);
	}
	else
	{
		Signed ? xMUL(ptr32[&cpuRegs.GPR.r[rhs].UL[0]]) : xUMUL(ptr32[&cpuRegs.GPR.r[rhs].UL[0]]);
	}
	addEaxEdxAndWriteBackToHiLoRd(Bank);
}

void recMADD()
{
	recMultiplyAdd<true, 0>();
}

void recMADDU()
{
	recMultiplyAdd<false, 0>();
}

void recMADD1()
{
	recMultiplyAdd<true, 1>();
}

void recMADDU1()
{
	recMultiplyAdd<false, 1>();
}

#endif

} // namespace R5900::Dynarec::OpcodeImpl
