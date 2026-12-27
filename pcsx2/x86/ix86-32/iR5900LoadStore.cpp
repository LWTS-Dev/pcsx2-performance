// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "Common.h"
#include "R5900OpcodeTables.h"
#include "x86/iR5900.h"

#include <type_traits>

using namespace x86Emitter;

#define REC_STORES
#define REC_LOADS

static int RETURN_READ_IN_RAX()
{
	return rax.GetId();
}

namespace R5900::Dynarec::OpcodeImpl
{

/*********************************************************
* Load and store for GPR                                 *
* Format:  OP rt, offset(base)                           *
*********************************************************/
#ifndef LOADSTORE_RECOMPILE

namespace Interp = R5900::Interpreter::OpcodeImpl;

REC_FUNC_DEL(LB, MIPS_Rt);
REC_FUNC_DEL(LBU, MIPS_Rt);
REC_FUNC_DEL(LH, MIPS_Rt);
REC_FUNC_DEL(LHU, MIPS_Rt);
REC_FUNC_DEL(LW, MIPS_Rt);
REC_FUNC_DEL(LWU, MIPS_Rt);
REC_FUNC_DEL(LWL, MIPS_Rt);
REC_FUNC_DEL(LWR, MIPS_Rt);
REC_FUNC_DEL(LD, MIPS_Rt);
REC_FUNC_DEL(LDR, MIPS_Rt);
REC_FUNC_DEL(LDL, MIPS_Rt);
REC_FUNC_DEL(LQ, MIPS_Rt);
REC_FUNC(SB);
REC_FUNC(SH);
REC_FUNC(SW);
REC_FUNC(SWL);
REC_FUNC(SWR);
REC_FUNC(SD);
REC_FUNC(SDL);
REC_FUNC(SDR);
REC_FUNC(SQ);
REC_FUNC(LWC1);
REC_FUNC(SWC1);
/*
These are technically COP2 so they are handled in microVU_Macro.inl
REC_FUNC(LQC2);
REC_FUNC(SQC2);
*/
#else

using namespace Interpreter::OpcodeImpl;

//////////////////////////////////////////////////////////////////////////////////////////
//
static void recLoadQuad(u32 bits, bool sign)
{
	pxAssume(bits == 128);

	// This mess is so we allocate *after* the vtlb flush, not before.
	vtlb_ReadRegAllocCallback alloc_cb = nullptr;
	if (MIPS_Rt)
	{
		alloc_cb = []() { return _allocGPRtoXMMreg(MIPS_Rt, MODE_WRITE); };
	}

	int xmmreg;
	if (GPR_IS_CONST1(MIPS_Rs))
	{
		const u32 srcadr = (g_cpuConstRegs[MIPS_Rs].UL[0] + MIPS_Imm) & ~0x0fu;
		xmmreg = vtlb_DynGenReadQuad_Const(bits, srcadr, MIPS_Rt ? alloc_cb : nullptr);
	}
	else
	{
		// Load ECX with the source memory address that we're reading from.
		_freeX86reg(arg1regd);
		_eeMoveGPRtoR(arg1regd, MIPS_Rs, true, MIPS_Imm);

		// force 16 byte alignment on 128 bit reads
		xAND(arg1regd, -16);

		xmmreg = vtlb_DynGenReadQuad(bits, arg1regd.GetId(), MIPS_Rt ? alloc_cb : nullptr);
	}

	// if there was a constant, it should have been invalidated.
	pxAssert(!MIPS_Rt || !GPR_IS_CONST1(MIPS_Rt));
	if (!MIPS_Rt)
	{
		_freeXMMreg(xmmreg);
	}
}

//////////////////////////////////////////////////////////////////////////////////////////
//
static int AllocateLastLoad()
{
	// The address has been consumed and any handler state flushed.
	// Discard the old low half but preserve a dirty upper half.
	GPR_DEL_CONST(MIPS_Rt);
	_deleteGPRtoX86reg(MIPS_Rt, DELETE_REG_FREE_NO_WRITEBACK);
	_deleteGPRtoXMMreg(MIPS_Rt, DELETE_REG_FREE);
	return rax.GetId();
}

static void recLoad(u32 bits, bool sign)
{
	pxAssume(bits <= 64);

	// A last-use load can go straight from the reserved return register to
	// state. Handlers explicitly extend LWU even when the result stays in RAX.
	const bool direct = MIPS_Rt && !EEINST_USEDTEST(MIPS_Rt);
	vtlb_ReadRegAllocCallback alloc_cb = nullptr;
	if (MIPS_Rt)
	{
		alloc_cb = direct ? AllocateLastLoad : []() { return _allocX86reg(X86TYPE_GPR, MIPS_Rt, MODE_WRITE); };
	}

	int x86reg;
	bool needs_flush = false;
	if (GPR_IS_CONST1(MIPS_Rs))
	{
		const u32 srcadr = g_cpuConstRegs[MIPS_Rs].UL[0] + MIPS_Imm;

		// Force event test on EE counter read to improve read + interrupt syncing. Namely ESPN Games.
		if (bits <= 32 && (srcadr & 0xFFFFE000) == 0x10000000)
		{
			needs_flush = true;
		}

		x86reg = vtlb_DynGenReadNonQuad_Const(bits, sign, false, srcadr, alloc_cb);
	}
	else
	{
		// Load arg1 with the source memory address that we're reading from.
		_freeX86reg(arg1regd);
		_eeMoveGPRtoR(arg1regd, MIPS_Rs, true, MIPS_Imm);

		x86reg = vtlb_DynGenReadNonQuad(bits, sign, false, arg1regd.GetId(), alloc_cb);
	}

	// if there was a constant, it should have been invalidated.
	pxAssert(!MIPS_Rt || !GPR_IS_CONST1(MIPS_Rt));
	if (direct)
	{
		pxAssert(x86reg == rax.GetId());
		xMOV(ptr64[&cpuRegs.GPR.r[MIPS_Rt].UD[0]], rax);
	}
	if (!MIPS_Rt)
	{
		_freeX86reg(x86reg);
	}

	if (!sign && bits <= 32 && MIPS_Rt)
	{
		g_eeUnsignedLoad = {x86Ptr, g_pCurInstInfo, MIPS_Rt};
	}

	if (bits <= 32 && needs_flush)
	{
		iFlushCall(FLUSH_INTERPRETER);
		g_branch = 2;
	}
}

//////////////////////////////////////////////////////////////////////////////////////////
//

struct StoreOperand
{
	int id;
	bool vector;
};

static StoreOperand AllocateStoreOperand(u32 bits, bool immediate)
{
	if (immediate)
	{
		return {arg2regd.GetId(), false};
	}
	if (bits == 128)
	{
		return {_allocGPRtoXMMreg(MIPS_Rt, MODE_READ), true};
	}

	// Prefer a newer scalar copy, then a vector low lane. Keep the
	// matching register instead of searching the same table twice.
	if (bits >= 32 && !GPR_IS_CONST1(MIPS_Rt))
	{
		const int scalar = _checkX86reg(X86TYPE_GPR, MIPS_Rt, MODE_READ);
		if (scalar >= 0)
		{
			return {scalar, false};
		}
		const int lane = _checkXMMreg(XMMTYPE_GPRREG, MIPS_Rt, MODE_READ);
		if (lane >= 0)
		{
			return {lane, true};
		}
	}
	return {_allocX86reg(X86TYPE_GPR, MIPS_Rt, MODE_READ), false};
}

static void recStore(u32 bits)
{
	if (bits < 128 && GPR_IS_CONST2(MIPS_Rs, MIPS_Rt))
	{
		const u32 address = g_cpuConstRegs[MIPS_Rs].UL[0] + MIPS_Imm;
		if (vtlb_TryWriteImmediate(bits, address, g_cpuConstRegs[MIPS_Rt].SD[0]))
		{
			return;
		}
	}

	// Keep literal stores out of the allocator. The slow path reconstructs
	// the payload in the reserved second argument register.
	std::optional<s32> immediate;
	if (bits < 128 && !GPR_IS_CONST1(MIPS_Rs) && (!MIPS_Rt || GPR_IS_CONST1(MIPS_Rt)))
	{
		const s64 value = MIPS_Rt ? g_cpuConstRegs[MIPS_Rt].SD[0] : 0;
		if (bits < 64 || value == static_cast<s32>(value))
		{
			immediate = static_cast<s32>(value);
		}
	}
	const StoreOperand operand = AllocateStoreOperand(bits, immediate.has_value());

	// Load ECX with the destination address, or issue a direct optimized write
	// if the address is a constant propagation.

	if (GPR_IS_CONST1(MIPS_Rs))
	{
		u32 dstadr = g_cpuConstRegs[MIPS_Rs].UL[0] + MIPS_Imm;
		if (bits == 128)
		{
			dstadr &= ~0x0fu;
		}

		vtlb_DynGenWrite_Const(bits, operand.vector, dstadr, operand.id);
	}
	else
	{
		_eeMoveGPRtoR(arg1regd, MIPS_Rs, true, MIPS_Imm);

		if (bits == 128)
		{
			xAND(arg1regd, -16);
		}

		// TODO(Stenzek): Use Rs directly if imm=0. But beware of upper bits.
		vtlb_DynGenWrite(bits, operand.vector, arg1regd.GetId(), operand.id, immediate);
	}
}


//////////////////////////////////////////////////////////////////////////////////////////
//
void recLB()
{
	recLoad(8, true);
	EE::Profiler.EmitOp(eeOpcode::LB);
}
void recLBU()
{
	recLoad(8, false);
	EE::Profiler.EmitOp(eeOpcode::LBU);
}
void recLH()
{
	recLoad(16, true);
	EE::Profiler.EmitOp(eeOpcode::LH);
}
void recLHU()
{
	recLoad(16, false);
	EE::Profiler.EmitOp(eeOpcode::LHU);
}
void recLW()
{
	recLoad(32, true);
	EE::Profiler.EmitOp(eeOpcode::LW);
}
void recLWU()
{
	recLoad(32, false);
	EE::Profiler.EmitOp(eeOpcode::LWU);
}
void recLD()
{
	recLoad(64, false);
	EE::Profiler.EmitOp(eeOpcode::LD);
}
void recLQ()
{
	recLoadQuad(128, false);
	EE::Profiler.EmitOp(eeOpcode::LQ);
}

void recSB()
{
	recStore(8);
	EE::Profiler.EmitOp(eeOpcode::SB);
}
void recSH()
{
	recStore(16);
	EE::Profiler.EmitOp(eeOpcode::SH);
}
void recSW()
{
	recStore(32);
	EE::Profiler.EmitOp(eeOpcode::SW);
}
void recSD()
{
	recStore(64);
	EE::Profiler.EmitOp(eeOpcode::SD);
}
void recSQ()
{
	recStore(128);
	EE::Profiler.EmitOp(eeOpcode::SQ);
}

////////////////////////////////////////////////////

#ifdef REC_LOADS
template <bool Left, u32 Bits>
static void EmitConstantMergeLoad(u32 address)
{
	constexpr u32 last = Bits / 8 - 1;
	const u32 shift = ((address & last) ^ (Left ? last : 0u)) * 8;
	vtlb_DynGenReadNonQuad_Const(Bits, false, false, address & ~last, RETURN_READ_IN_RAX);
	if (!MIPS_Rt)
	{
		return;
	}

	const xRegister64 dest(_allocX86reg(X86TYPE_GPR, MIPS_Rt, shift ? MODE_READ | MODE_WRITE : MODE_WRITE));
	if (shift == 0)
	{
		if constexpr (Bits == 32)
		{
			xMOVSX(dest, eax);
		}
		else
		{
			xMOV(dest, rax);
		}
		return;
	}

	const u64 keep = Left ? (u64{1} << shift) - 1 : ~u64{0} << (Bits - shift);
	if (keep == static_cast<u64>(static_cast<s32>(keep)))
	{
		xAND(dest, static_cast<s32>(keep));
	}
	else
	{
		xMOV64(rcx, keep);
		xAND(dest, rcx);
	}
	using Reg = std::conditional_t<Bits == 32, xRegister32, xRegister64>;
	(Left ? xSHL : xSHR)(Reg(rax), shift);
	xOR(dest, rax);
	if constexpr (Left && Bits == 32)
	{
		xMOVSX(dest, xRegister32(dest));
	}
}

template <bool Left, u32 Bits>
static void MergeLoadedBytes(const xRegister64& dest, const xRegister32& offset)
{
	using Reg = std::conditional_t<Bits == 32, xRegister32, xRegister64>;
	const Reg word(rax);
	const Reg mask(rdx);

	// The shift masks CL to five or six bits, so address bits above
	// the byte index fall out naturally. Shift an all-ones mask in the
	// same direction as the data. Inverting it handles a full load too.
	xMOV(ecx, offset);
	if constexpr (Left)
	{
		xXOR(ecx, Bits / 8 - 1);
	}
	xSHL(ecx, 3);
	xMOV(mask, -1);
	(Left ? xSHL : xSHR)(word, cl);
	(Left ? xSHL : xSHR)(mask, cl);
	xNOT(rdx);
	xAND(dest, rdx);
	xOR(dest, rax);

	if constexpr (Bits == 32 && Left)
	{
		xMOVSX(dest, xRegister32(dest));
	}
	if constexpr (Bits == 32 && !Left)
	{
		// Partial LWR keeps the high half. Only a full word sign extends.
		xMOVSX(rdx, eax);
		xTEST(offset, 3);
		xCMOVE(dest, rdx);
	}
}

template <bool Left, u32 Bits>
static void EmitMergeLoad()
{
	if (MIPS_Rt)
	{
		_addNeededX86reg(X86TYPE_GPR, MIPS_Rt);
	}
	if (MIPS_Rs)
	{
		_addNeededX86reg(X86TYPE_GPR, MIPS_Rs);
	}
	_freeX86reg(eax);
	_freeX86reg(ecx);
	_freeX86reg(edx);
	_freeX86reg(arg1regd);

	// Capture the address before allocating Rt, which may also be the base.
	// Reads to $zero still have device side effects and can fault.
	if (GPR_IS_CONST1(MIPS_Rs))
	{
		EmitConstantMergeLoad<Left, Bits>(g_cpuConstRegs[MIPS_Rs].UL[0] + MIPS_Imm);
		return;
	}

	constexpr u32 mask = ~(Bits / 8 - 1);
	_eeMoveGPRtoR(arg1regd, MIPS_Rs, true, MIPS_Imm);
	if (!MIPS_Rt)
	{
		xAND(arg1regd, mask);
		vtlb_DynGenReadNonQuad(Bits, false, false, arg1regd.GetId(), RETURN_READ_IN_RAX);
		return;
	}

	const xRegister32 offset(_allocX86reg(X86TYPE_TEMP, 0, MODE_CALLEESAVED));
	xMOV(offset, arg1regd);
	xAND(arg1regd, mask);
	vtlb_DynGenReadNonQuad(Bits, false, false, arg1regd.GetId(), RETURN_READ_IN_RAX);
	const xRegister64 dest(_allocX86reg(X86TYPE_GPR, MIPS_Rt, MODE_READ | MODE_WRITE));
	MergeLoadedBytes<Left, Bits>(dest, offset);
	_freeX86reg(offset);
}
#endif

void recLWL()
{
#ifdef REC_LOADS
	EmitMergeLoad<true, 32>();
#else
	iFlushCall(FLUSH_INTERPRETER);
	_deleteEEreg(MIPS_Rs, 1);
	_deleteEEreg(MIPS_Rt, 1);
	recCall(LWL);
#endif
	EE::Profiler.EmitOp(eeOpcode::LWL);
}

void recLWR()
{
#ifdef REC_LOADS
	EmitMergeLoad<false, 32>();
#else
	iFlushCall(FLUSH_INTERPRETER);
	_deleteEEreg(MIPS_Rs, 1);
	_deleteEEreg(MIPS_Rt, 1);
	recCall(LWR);
#endif
	EE::Profiler.EmitOp(eeOpcode::LWR);
}

#ifdef REC_STORES
template <bool Left, typename Reg>
static void EmitConstantMergeStore(u32 address)
{
	constexpr u32 bits = std::is_same_v<Reg, xRegister64> ? 64 : 32;
	constexpr u32 last = bits / 8 - 1;
	const u32 aligned = address & ~last;
	const u32 shift = ((address & last) ^ (Left ? last : 0u)) * 8;
	const Reg value(arg2reg);
	const bool literal = !MIPS_Rt || GPR_IS_CONST1(MIPS_Rt);
	const u64 input = literal && MIPS_Rt ? g_cpuConstRegs[MIPS_Rt].UD[0] : 0;
	if (!shift)
	{
		if (literal)
		{
			if (vtlb_TryWriteImmediate(bits, aligned, static_cast<s64>(input)))
			{
				return;
			}
		}
		_eeMoveGPRtoR(value, MIPS_Rt);
	}
	else
	{
		const u64 low = (u64{1} << shift) - 1;
		const u64 keep = Left ? low << (bits - shift) : low;
		vtlb_DynGenReadNonQuad_Const(bits, false, false, aligned, RETURN_READ_IN_RAX);
		if (bits == 64 && keep != static_cast<u64>(static_cast<s32>(keep)))
		{
			xMOV64(rcx, keep);
			xAND(rax, rcx);
		}
		else
		{
			xAND(Reg(rax), static_cast<s32>(keep));
		}
		// The aligned read may be MMIO. Fold only the source and its shift.
		const u64 payload = Left ? ((input & (~u64{0} >> (64 - bits))) >> shift) : (input << shift);
		if (literal && (bits == 32 || payload == static_cast<u64>(static_cast<s32>(payload))))
		{
			xMOV(value, Reg(rax));
			if (static_cast<s32>(payload))
			{
				xOR(value, static_cast<s32>(payload));
			}
		}
		else
		{
			_eeMoveGPRtoR(value, MIPS_Rt);
			(Left ? xSHR : xSHL)(value, shift);
			xOR(value, Reg(rax));
		}
	}
	vtlb_DynGenWrite_Const(bits, false, aligned, value.GetId());
}

template <bool Left, typename Reg>
static void EmitMergeStore()
{
	constexpr u32 bits = std::is_same_v<Reg, xRegister64> ? 64 : 32;
	constexpr u32 last = bits / 8 - 1;
	_freeX86reg(eax);
	_freeX86reg(ecx);
	_freeX86reg(edx);
	_freeX86reg(arg1regd);
	_freeX86reg(arg2regd);
	if (GPR_IS_CONST1(MIPS_Rs))
	{
		EmitConstantMergeStore<Left, Reg>(g_cpuConstRegs[MIPS_Rs].UL[0] + MIPS_Imm);
		return;
	}

	// Preserve the effective address and source across the conditional read.
	// Both paths must agree on register allocation when they reach the store.
	const xRegister32 address(_allocX86reg(X86TYPE_TEMP, 0, MODE_CALLEESAVED));
	const Reg value(_allocX86reg(X86TYPE_TEMP, 0, MODE_CALLEESAVED));
	_eeMoveGPRtoR(address, MIPS_Rs, true, MIPS_Imm);
	_eeMoveGPRtoR(value, MIPS_Rt);
	if (!CHECK_FASTMEM || vtlb_IsFaultingPC(GetLoadStorePC()))
	{
		iFlushCall(FLUSH_FULLVTLB);
	}

	if constexpr (Left)
	{
		xXOR(address, last);
	}
	xTEST(address, last);
	xForwardJE32 const full;
	xMOV(arg1regd, address);
	xAND(arg1regd, ~last);
	vtlb_DynGenReadNonQuad(bits, false, false, arg1regd.GetId(), RETURN_READ_IN_RAX);

	// Only the low five or six bits of CL contribute to the shift.
	xMOV(ecx, address);
	xSHL(ecx, 3);
	const Reg mask(rdx);
	xMOV(mask, -1);
	(Left ? xSHR : xSHL)(value, cl);
	xNEG(ecx);
	(Left ? xSHL : xSHR)(mask, cl);
	xAND(mask, Reg(rax));
	xOR(value, mask);
	full.SetTarget();

	xMOV(arg1regd, address);
	xAND(arg1regd, ~last);
	_freeX86reg(address);
	vtlb_DynGenWrite(bits, false, arg1regd.GetId(), value.GetId());
	_freeX86reg(value.GetId());
}
#endif

void recSWL()
{
#ifdef REC_STORES
	EmitMergeStore<true, xRegister32>();
#else
	iFlushCall(FLUSH_INTERPRETER);
	_deleteEEreg(MIPS_Rs, 1);
	_deleteEEreg(MIPS_Rt, 1);
	recCall(SWL);
#endif
	EE::Profiler.EmitOp(eeOpcode::SWL);
}

void recSWR()
{
#ifdef REC_STORES
	EmitMergeStore<false, xRegister32>();
#else
	iFlushCall(FLUSH_INTERPRETER);
	_deleteEEreg(MIPS_Rs, 1);
	_deleteEEreg(MIPS_Rt, 1);
	recCall(SWR);
#endif
	EE::Profiler.EmitOp(eeOpcode::SWR);
}

void recLDL()
{
#ifdef REC_LOADS
	EmitMergeLoad<true, 64>();
#else
	iFlushCall(FLUSH_INTERPRETER);
	_deleteEEreg(MIPS_Rs, 1);
	_deleteEEreg(MIPS_Rt, 1);
	recCall(LDL);
#endif
	EE::Profiler.EmitOp(eeOpcode::LDL);
}

void recLDR()
{
#ifdef REC_LOADS
	EmitMergeLoad<false, 64>();
#else
	iFlushCall(FLUSH_INTERPRETER);
	_deleteEEreg(MIPS_Rs, 1);
	_deleteEEreg(MIPS_Rt, 1);
	recCall(LDR);
#endif
	EE::Profiler.EmitOp(eeOpcode::LDR);
}

void recSDL()
{
#ifdef REC_STORES
	EmitMergeStore<true, xRegister64>();
#else
	iFlushCall(FLUSH_INTERPRETER);
	_deleteEEreg(MIPS_Rs, 1);
	_deleteEEreg(MIPS_Rt, 1);
	recCall(SDL);
#endif
	EE::Profiler.EmitOp(eeOpcode::SDL);
}

void recSDR()
{
#ifdef REC_STORES
	EmitMergeStore<false, xRegister64>();
#else
	iFlushCall(FLUSH_INTERPRETER);
	_deleteEEreg(MIPS_Rs, 1);
	_deleteEEreg(MIPS_Rt, 1);
	recCall(SDR);
#endif
	EE::Profiler.EmitOp(eeOpcode::SDR);
}

//////////////////////////////////////////////////////////////////////////////////////////
/*********************************************************
* Load and store for COP1                                *
* Format:  OP rt, offset(base)                           *
*********************************************************/

////////////////////////////////////////////////////

void recLWC1()
{
#ifndef FPU_RECOMPILE
	recCall(::R5900::Interpreter::OpcodeImpl::LWC1);
#else

	const vtlb_ReadRegAllocCallback alloc_cb = []() { return _allocFPtoXMMreg(MIPS_Rt, MODE_WRITE); };
	if (GPR_IS_CONST1(MIPS_Rs))
	{
		const u32 addr = g_cpuConstRegs[MIPS_Rs].UL[0] + MIPS_Imm;
		vtlb_DynGenReadNonQuad_Const(32, false, true, addr, alloc_cb);
	}
	else
	{
		_freeX86reg(arg1regd);
		_eeMoveGPRtoR(arg1regd, MIPS_Rs, true, MIPS_Imm);

		vtlb_DynGenReadNonQuad(32, false, true, arg1regd.GetId(), alloc_cb);
	}

	EE::Profiler.EmitOp(eeOpcode::LWC1);
#endif
}

//////////////////////////////////////////////////////

void recSWC1()
{
#ifndef FPU_RECOMPILE
	recCall(::R5900::Interpreter::OpcodeImpl::SWC1);
#else
	const int regt = _allocFPtoXMMreg(MIPS_Rt, MODE_READ);
	if (GPR_IS_CONST1(MIPS_Rs))
	{
		const u32 addr = g_cpuConstRegs[MIPS_Rs].UL[0] + MIPS_Imm;
		vtlb_DynGenWrite_Const(32, true, addr, regt);
	}
	else
	{
		_freeX86reg(arg1regd);
		_eeMoveGPRtoR(arg1regd, MIPS_Rs, true, MIPS_Imm);

		vtlb_DynGenWrite(32, true, arg1regd.GetId(), regt);
	}

	EE::Profiler.EmitOp(eeOpcode::SWC1);
#endif
}

#endif

} // namespace R5900::Dynarec::OpcodeImpl
