// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#pragma once

#include "Config.h"
#include "R5900.h"
#include "R5900_Profiler.h"
#include "VU.h"
#include "iCore.h"

#include "common/emitter/x86emitter.h"

// Register containing a pointer to our fastmem (4GB) area
#define RFASTMEMBASE x86Emitter::rbp

extern u32 maxrecmem;
extern u32 pc;             // recompiler pc
extern int g_branch;       // set for branch
extern u32 target;         // branch target
extern u32 s_nBlockCycles; // cycles of current block recompiling
extern bool s_nBlockInterlocked; // Current block has VU0 interlocking

// FPU clamping constants
alignas(16) extern const u32 g_minvals[4];
alignas(16) extern const u32 g_maxvals[4];

// Keep the EE clock, event deadline and scalar FPU registers within a signed byte displacement.
#define R5900_TEXTPTR (&fpuRegs.fpr[0])

//////////////////////////////////////////////////////////////////////////////////////////
//

#define REC_FUNC(f) \
	void rec##f() \
	{ \
		recCall(Interp::f); \
	}

#define REC_FUNC_DEL(f, delreg) \
	void rec##f() \
	{ \
		if ((delreg) > 0) \
			_deleteEEreg(delreg, 1); \
		recCall(Interp::f); \
	}

#define REC_SYS(f) \
	void rec##f() \
	{ \
		recBranchCall(Interp::f); \
	}

#define REC_SYS_DEL(f, delreg) \
	void rec##f() \
	{ \
		if ((delreg) > 0) \
			_deleteEEreg(delreg, 1); \
		recBranchCall(Interp::f); \
	}

extern bool g_recompilingDelaySlot;

// Valid only at the exact emission boundary after a comparison. The
// architectural result is still written for delay slots and both exits.
struct EECompareFlags
{
	const u8* end;
	const EEINST* instruction;
	u32 guest;
	x86Emitter::JccComparisonType nonzero;

	// Only an adjacent word add that replaces the shifted register may
	// consume this emission range. Any other flag producer clears it.
	struct WordShift
	{
		u8* begin;
		u8* extend;
		int dest;
		int index;
		int amount;
	} shift{};
};
inline EECompareFlags g_eeCompareFlags{};

inline void RecordEECompare(u32 guest, x86Emitter::JccComparisonType nonzero)
{
	g_eeCompareFlags = {x86Ptr, g_pCurInstInfo, guest, nonzero};
}

// A zero-extending load proves the sign of the next instruction's operand.
// Require the exact emission boundary so an intervening call (e.g. a
// breakpoint) cannot invalidate the result.
struct EEUnsignedLoad
{
	const u8* end;
	const EEINST* instruction;
	u32 guest;
};
inline EEUnsignedLoad g_eeUnsignedLoad{};

// Word operations still sign-extend bit 31 when the arithmetic is a no-op.
// Read that word directly, including when the destination aliases the source.
inline void EmitEESignedWord(int dest, int source, u32 guest)
{
	using namespace x86Emitter;
	if (source >= 0)
	{
		xMOVSX(xRegister64(dest), xRegister32(source));
	}
	else
	{
		xMOVSX(xRegister64(dest), ptr32[&cpuRegs.GPR.r[guest].UL[0]]);
	}
}

// Normal instructions advance pc before emission. A delay slot advances it afterwards.
inline u32 GetLoadStorePC()
{
	return g_recompilingDelaySlot ? pc : pc - 4;
}

bool IsPlainDmaChannelRead(u32 address, u32 bits);

// Used for generating backpatch thunks for fastmem.
u8* recBeginThunk();
u8* recEndThunk();

// used when processing branches
bool TrySwapDelaySlot(u32 rs, u32 rt, u32 rd, bool allow_loadstore);
void SaveBranchState();
void LoadBranchState();

void recompileNextInstruction(bool delayslot, bool swapped_delay_slot);
void SetBranchReg();
void SetBranchImm(u32 imm);

void iFlushCall(int flushtype);
void recBranchCall(void (*func)());
void recCall(void (*func)());
u32 scaleblockcycles_clear();

namespace R5900
{
	namespace Dynarec
	{
		extern void recDoBranchImm(u32 branchTo, u32* jmpSkip, bool isLikely = false, bool swappedDelaySlot = false);
	} // namespace Dynarec
} // namespace R5900

////////////////////////////////////////////////////////////////////
// Constant Propagation - From here to the end of the header!

#define GPR_IS_CONST1(reg) (EE_CONST_PROP && (g_cpuHasConstReg & GprConstMask(static_cast<u32>(reg))) != 0u)
#define GPR_IS_CONST2(reg1, reg2) (GPR_IS_CONST1(reg1) && GPR_IS_CONST1(reg2))
#define GPR_IS_DIRTY_CONST(reg) (EE_CONST_PROP && ((g_cpuHasConstReg & ~g_cpuFlushedConstReg) & GprConstMask(static_cast<u32>(reg))) != 0u)

alignas(16) extern GPR_reg64 g_cpuConstRegs[32];
extern u32 g_cpuHasConstReg, g_cpuFlushedConstReg;

inline void GPR_SET_CONST(u32 reg)
{
	const u32 bit = GprConstMask(reg);
	if (bit != 0u)
	{
		g_cpuHasConstReg |= bit;
		g_cpuFlushedConstReg &= ~bit;
	}
}

inline void GPR_DEL_CONST(u32 reg)
{
	const u32 bit = GprConstMask(reg);
	if (bit != 0u)
		g_cpuHasConstReg &= ~bit;
}

// finds where the GPR is stored and moves lower 32 bits to EAX
void _eeMoveGPRtoR(const x86Emitter::xRegister32& to, int fromgpr, bool allow_preload = true, s16 offset = 0);
void _eeMoveGPRtoR(const x86Emitter::xRegister64& to, int fromgpr, bool allow_preload = true);
void _eeMoveGPRtoM(uptr to, int fromgpr); // 32-bit only

void _eeFlushAllDirty();
void _eeOnWriteReg(int reg, int signext);

// totally deletes from const, xmm, and mmx entries
// if flush is 1, also flushes to memory
// if 0, only flushes if not an xmm reg (used when overwriting lower 64bits of reg)
void _deleteEEreg(int reg, int flush);
void _deleteEEreg128(int reg);

void _flushEEreg(int reg, bool clear = false);

int _eeTryRenameReg(int to, int from, int fromx86, int other, int xmminfo);

//////////////////////////////////////
// Templates for code recompilation //
//////////////////////////////////////

typedef void (*R5900FNPTR)();
typedef void (*R5900FNPTR_INFO)(int info);

#define EERECOMPILE_CODE0(fn, xmminfo) \
	void rec##fn(void) \
	{ \
		EE::Profiler.EmitOp(eeOpcode::fn); \
		eeRecompileCode0(rec##fn##_const, rec##fn##_consts, rec##fn##_constt, rec##fn##_, (xmminfo)); \
	}
#define EERECOMPILE_CODERC0(fn, xmminfo) \
	void rec##fn(void) \
	{ \
		EE::Profiler.EmitOp(eeOpcode::fn); \
		eeRecompileCodeRC0(rec##fn##_const, rec##fn##_consts, rec##fn##_constt, rec##fn##_, (xmminfo)); \
	}

#define EERECOMPILE_CODEX(codename, fn, xmminfo) \
	void rec##fn(void) \
	{ \
		EE::Profiler.EmitOp(eeOpcode::fn); \
		codename(rec##fn##_const, rec##fn##_, (xmminfo)); \
	}

#define EERECOMPILE_CODEI(codename, fn, xmminfo) \
	void rec##fn(void) \
	{ \
		EE::Profiler.EmitOp(eeOpcode::fn); \
		codename(rec##fn##_const, rec##fn##_, (xmminfo)); \
	}

//
// MMX/XMM caching helpers
//

// rd = rs op rt
void eeRecompileCodeRC0(R5900FNPTR constcode, R5900FNPTR_INFO constscode, R5900FNPTR_INFO consttcode, R5900FNPTR_INFO noconstcode, int xmminfo);
// rt = rs op imm16
void eeRecompileCodeRC1(R5900FNPTR constcode, R5900FNPTR_INFO noconstcode, int xmminfo);
// rd = rt op sa
void eeRecompileCodeRC2(R5900FNPTR constcode, R5900FNPTR_INFO noconstcode, int xmminfo);

#define FPURECOMPILE_CONSTCODE(fn, xmminfo) \
	void rec##fn(void) \
	{ \
		if (CHECK_FPU_FULL) \
			eeFPURecompileCode(DOUBLE::rec##fn##_xmm, R5900::Interpreter::OpcodeImpl::COP1::fn, xmminfo); \
		else \
			eeFPURecompileCode(rec##fn##_xmm, R5900::Interpreter::OpcodeImpl::COP1::fn, xmminfo); \
	}

// rd = rs op rt (all regs need to be in xmm)
int eeRecompileCodeXMM(int xmminfo);
void eeFPURecompileCode(R5900FNPTR_INFO xmmcode, R5900FNPTR fpucode, int xmminfo);
