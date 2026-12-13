// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "iR3000A.h"
#include <bit>
#include "Host.h"
#include "R3000A.h"
#include "BaseblockEx.h"
#include "R5900OpcodeTables.h"
#include "IopBios.h"
#include "IopHw.h"
#include "Common.h"
#include "common/HeapArray.h"
#include "VMManager.h"

#include <array>
#include <time.h>

#ifndef _WIN32
#include <sys/types.h>
#endif

#include "iCore.h"

#include "Config.h"

#include "common/AlignedMalloc.h"
#include "common/FileSystem.h"
#include "common/Path.h"
#include "common/Perf.h"
#include "DebugTools/Breakpoints.h"

//#define DUMP_BLOCKS 1
//#define TRACE_BLOCKS 1

#ifdef DUMP_BLOCKS
#include "Zydis/Zydis.h"
#include "Zycore/Format.h"
#include "Zycore/Status.h"
#endif

#ifdef TRACE_BLOCKS
#include <zlib.h>
#endif

using namespace x86Emitter;

extern void psxBREAK();

// One bit per compiled RAM word. Interior instructions have no LUT entry.
static std::array<u64, Ps2MemSize::TotalIopRam / 256> s_codeWords;
static u32 s_maxIopBlockBytes = 0;

uptr psxRecLUT[0x10000];
u32 psxhwLUT[0x10000];

static PCSX2_FORCE_INLINE u32 HWADDR(u32 mem) { return psxhwLUT[mem >> 16u] + mem; }

static BASEBLOCK* recRAM = nullptr; // and the ptr to the blocks here
static BASEBLOCK* recROM = nullptr; // and here
static BASEBLOCK* recROM1 = nullptr; // also here
static BASEBLOCK* recROM2 = nullptr; // also here
static BaseBlocks recBlocks;
static u8* recPtr = nullptr;
static u8* recPtrEnd = nullptr;
u32 psxpc; // recompiler psxpc
int psxbranch; // set for branch
u32 g_iopCyclePenalty;

static EEINST* s_pInstCache = nullptr;
static u32 s_nInstCacheSize = 0;

static BASEBLOCK* s_pCurBlock = nullptr;
static BASEBLOCKEX* s_pCurBlockEx = nullptr;

static u32 s_nEndBlock = 0; // what psxpc the current block ends
static u32 s_branchTo;
static bool s_nBlockFF;
struct IopCounterLoop
{
	u32 reg;
	s32 step;
	bool delay;
};
static IopCounterLoop s_iopCounter{};

static u32 s_saveConstRegs[32];
static u32 s_saveHasConstReg = 0, s_saveFlushedConstReg = 0;
static EEINST* s_psaveInstInfo = nullptr;

u32 s_psxBlockCycles = 0; // cycles of current block recompiling
static u32 s_savenBlockCycles = 0;
static bool s_recompilingDelaySlot = false;

static void iPsxBranchTest(u32 newpc, u32 cpuBranch);
void psxRecompileNextInstruction(int delayslot);

extern void (*rpsxBSC[64])();
void rpsxpropBSC(EEINST* prev, EEINST* pinst);

static void iopClearRecLUT(BASEBLOCK* base, int count);
static void iopRecError(int err);

#define PSX_GETBLOCK(x) PC_GETBLOCK_(x, psxRecLUT)

#ifdef DUMP_BLOCKS
static ZydisFormatterFunc s_old_print_address;
static ZydisFormatterFunc s_old_print_disp;

static bool Address2Symbol(u64 address, SmallString& buf)
{

#define A(x) ((u64)(x))

	if (address >= A(iopMem->Main) && address < A(iopMem->P))
	{
		buf.append_format("iopMem+0x{:08X}", static_cast<u32>(address - A(iopMem->Main)));
	}
	else if (address >= A(&psxRegs.GPR) && address < A(&psxRegs.CP0))
	{
		buf.append_format("psxRegs.GPR.{}", R3000A::disRNameGPR[static_cast<u32>(address - A(&psxRegs)) / 4u]);
	}
	else if (address == A(&psxRegs.pc))
	{
		buf.append("psxRegs.pc");
	}
	else if (address == A(&psxRegs.cycle))
	{
		buf.append("psxRegs.cycle");
	}
	else if (address == A(&psxRegs.iopNextEventCycle))
	{
		buf.append("psxRegs.iopNextEventCycle");
	}
	else
	{
		return false;
	}

#undef A

	return true;
}

static ZyanStatus ZydisFormatterPrintDisplacement(const ZydisFormatter* formatter,
	ZydisFormatterBuffer* buffer, ZydisFormatterContext* context)
{
	u64 address = (u64)R3000A_TEXTPTR + context->operand->mem.disp.value;
	bool did_print = false;
	SmallString buf;

	// hardcoded RTEXTPTR
	if (context->operand->mem.base == ZYDIS_REGISTER_RBX)
	{
		did_print = Address2Symbol(address, buf);
	}

	if (did_print)
	{
		ZYAN_CHECK(ZydisFormatterBufferAppend(buffer, ZYDIS_TOKEN_SYMBOL));
		ZyanString* string;
		ZYAN_CHECK(ZydisFormatterBufferGetString(buffer, &string));
		return ZyanStringAppendFormat(string, "-%s+&%s", "R3000A_TEXTPTR", buf.c_str());
	}

	return s_old_print_disp(formatter, buffer, context);
}

static ZyanStatus ZydisFormatterPrintAddressAbsolute(const ZydisFormatter* formatter,
	ZydisFormatterBuffer* buffer, ZydisFormatterContext* context)
{
	ZyanU64 address;
	ZYAN_CHECK(ZydisCalcAbsoluteAddress(context->instruction, context->operand,
		context->runtime_address, &address));

	SmallString buf;
	bool did_print = false;

	did_print = Address2Symbol(address, buf);

	if (did_print)
	{
		ZYAN_CHECK(ZydisFormatterBufferAppend(buffer, ZYDIS_TOKEN_SYMBOL));
		ZyanString* string;
		ZYAN_CHECK(ZydisFormatterBufferGetString(buffer, &string));
		return ZyanStringAppendFormat(string, "&%s", buf.c_str());
	}

	return s_old_print_address(formatter, buffer, context);
}
#endif

// =====================================================================================================
//  Dynamically Compiled Dispatchers - R3000A style
// =====================================================================================================

static void iopRecRecompile(u32 startpc);

static const void* iopDispatcherEvent = nullptr;
static const void* iopDispatcherReg = nullptr;
static const void* iopJITCompile = nullptr;
static const void* iopEnterRecompiledCode = nullptr;
static const void* iopExitRecompiledCode = nullptr;
static const void* iopUnmappedRecLUTPage = nullptr;

static void recEventTest()
{
	cpuEventTest_Shared();
}

// The address for all cleared blocks.  It recompiles the current pc and then
// dispatches to the recompiled block address.
static const void* dynGenJITCompile()
{
	pxAssertMsg(iopDispatcherReg != NULL, "Please compile the DispatcherReg subroutine *before* JITComple.  Thanks.");

	u8 const* retval = xGetPtr();

	xFastCall((void*)iopRecRecompile, ptr32[&psxRegs.pc]);

	xMOV(eax, ptr[&psxRegs.pc]);
	xMOV(edx, eax);
	xSHR(eax, 16);
	xMOV(rcx, ptrNative[xComplexAddress(rcx, psxRecLUT, rax * wordsize)]);
	xJMP(ptrNative[rdx * (wordsize / 4) + rcx]);

	return retval;
}

// called when jumping to variable pc address
static const void* dynGenDispatcherReg()
{
	u8 const* retval = xGetPtr();

	xMOV(eax, ptr[&psxRegs.pc]);
	xMOV(edx, eax);
	xSHR(eax, 16);
	xMOV(rcx, ptrNative[xComplexAddress(rcx, psxRecLUT, rax * wordsize)]);
	xJMP(ptrNative[rdx * (wordsize / 4) + rcx]);

	return retval;
}

// --------------------------------------------------------------------------------------
//  EnterRecompiledCode  - dynamic compilation stub!
// --------------------------------------------------------------------------------------
static const void* dynGenEnterRecompiledCode()
{
	// Optimization: The IOP never uses stack-based parameter invocation, so we can avoid
	// allocating any room on the stack for it (which is important since the IOP's entry
	// code gets invoked quite a lot).

	u8 const* retval = xGetPtr();

	{ // Properly scope the frame prologue/epilogue
#ifdef ENABLE_VTUNE
		xScopedStackFrame frame(true, true);
#else
		xScopedStackFrame const frame(false, true);
#endif

		xJMP((void*)iopDispatcherReg);

		// Save an exit point
		iopExitRecompiledCode = xGetPtr();
	}

	xRET();

	return retval;
}

static const void* dynGenUnmappedRecLUTPage()
{
	u8 const* retval = xGetPtr();

	xFastCall(iopRecError, 0);

	// Ideally iopRecERror should not return, but it might if the EE rec's
	// ExitExecution deferred stopping until later
	xJMP(iopExitRecompiledCode);

	return retval;
}

static void dynGenDispatchers()
{
	const u8* start = xGetAlignedCallTarget();

	// Place the EventTest and DispatcherReg stuff at the top, because they get called the
	// most and stand to benefit from strong alignment and direct referencing.
	iopDispatcherEvent = xGetPtr();
	xFastCall((void*)recEventTest);
	iopDispatcherReg = dynGenDispatcherReg();

	iopJITCompile = dynGenJITCompile();
	iopEnterRecompiledCode = dynGenEnterRecompiledCode();
	iopUnmappedRecLUTPage = dynGenUnmappedRecLUTPage();

	recBlocks.SetJITCompile(iopJITCompile);

	Perf::any.Register(Perf::CodeRegion{.data = start, .size = static_cast<size_t>(xGetPtr() - start)}, "IOP Dispatcher");
}

static void iopRecError(int err)
{
	switch (err)
	{
		case 0:
			Host::ReportErrorAsync("R3000A Exception", fmt::format("Jump to unmapped recLUT page (PC: 0x{:08x})", psxRegs.pc));
			break;
		case 1:
			Host::ReportErrorAsync("R3000A Exception", fmt::format("Jump to unaligned address (PC: 0x{:08x})", psxRegs.pc));
			break;
	}

	VMManager::SetPaused(true);
	Cpu->ExitExecution();
}

////////////////////////////////////////////////////
using namespace R3000A;

void _psxFlushConstReg(int reg)
{
	if (PSX_IS_CONST1(reg) && !(g_psxFlushedConstReg & (1u << static_cast<u32>(reg))))
	{
		xMOV(ptr32[&psxRegs.GPR.r[reg]], g_psxConstRegs[reg]);
		g_psxFlushedConstReg |= (1u << static_cast<u32>(reg));
	}
}

void _psxFlushConstRegs()
{
	// TODO: Combine flushes

	int i;

	// flush constants

	// ignore r0
	for (i = 1; i < 32; ++i)
	{
		if (g_psxHasConstReg & (1u << static_cast<u32>(i)))
		{

			if (!(g_psxFlushedConstReg & (1u << static_cast<u32>(i))))
			{
				xMOV(ptr32[&psxRegs.GPR.r[i]], g_psxConstRegs[i]);
				g_psxFlushedConstReg |= 1u << static_cast<u32>(i);
			}

			if (g_psxHasConstReg == g_psxFlushedConstReg)
			{
				break;
			}
		}
	}
}

void _psxDeleteReg(int reg, int flush)
{
	if (!reg)
	{
		return;
	}
	if (flush && PSX_IS_CONST1(reg))
	{
		_psxFlushConstReg(reg);
	}

	PSX_DEL_CONST(reg);
	_deletePSXtoX86reg(reg, flush ? DELETE_REG_FREE : DELETE_REG_FREE_NO_WRITEBACK);
}

void _psxMoveGPRtoR(const xRegister32& to, int fromgpr)
{
	if (PSX_IS_CONST1(fromgpr))
	{
		xMOV(to, g_psxConstRegs[fromgpr]);
	}
	else
	{
		const int reg = EEINST_USEDTEST(fromgpr) ? _allocX86reg(X86TYPE_PSX, fromgpr, MODE_READ) : _checkX86reg(X86TYPE_PSX, fromgpr, MODE_READ);
		if (reg >= 0)
		{
			xMOV(to, xRegister32(reg));
		}
		else
		{
			xMOV(to, ptr[&psxRegs.GPR.r[fromgpr]]);
		}
	}
}

void _psxMoveGPRtoM(uptr to, int fromgpr)
{
	if (PSX_IS_CONST1(fromgpr))
	{
		xMOV(ptr32[(u32*)(to)], g_psxConstRegs[fromgpr]);
	}
	else
	{
		const int reg = EEINST_USEDTEST(fromgpr) ? _allocX86reg(X86TYPE_PSX, fromgpr, MODE_READ) : _checkX86reg(X86TYPE_PSX, fromgpr, MODE_READ);
		if (reg >= 0)
		{
			xMOV(ptr32[(u32*)(to)], xRegister32(reg));
		}
		else
		{
			xMOV(eax, ptr[&psxRegs.GPR.r[fromgpr]]);
			xMOV(ptr32[(u32*)(to)], eax);
		}
	}
}

void _psxFlushCall(int flushtype)
{
	// Free registers that are not saved across function calls (x86-32 ABI):
	for (u32 i = 0; i < iREGCNT_GPR; i++)
	{
		if (!x86regs[i].inuse)
		{
			continue;
		}

		if (xRegisterBase::IsCallerSaved(i) ||
			((static_cast<u32>(flushtype) & static_cast<u32>(FLUSH_FREE_NONTEMP_X86)) && x86regs[i].type != X86TYPE_TEMP) ||
			((static_cast<u32>(flushtype) & static_cast<u32>(FLUSH_FREE_TEMP_X86)) && x86regs[i].type == X86TYPE_TEMP))
		{
			_freeX86reg(i);
		}
	}

	if (static_cast<u32>(flushtype) & static_cast<u32>(FLUSH_ALL_X86))
	{
		_flushX86regs();
	}

	if (static_cast<u32>(flushtype) & static_cast<u32>(FLUSH_CONSTANT_REGS))
	{
		_psxFlushConstRegs();
	}

	if ((static_cast<u32>(flushtype) & static_cast<u32>(FLUSH_PC)) /*&& !g_cpuFlushedPC*/)
	{
		xMOV(ptr32[&psxRegs.pc], psxpc);
		//g_cpuFlushedPC = true;
	}
}

void _psxFlushAllDirty()
{
	// TODO: Combine flushes
	for (u32 i = 0; i < 32; ++i)
	{
		if (PSX_IS_CONST1(i))
		{
			_psxFlushConstReg(i);
		}
	}

	_flushX86regs();
}

void psxSaveBranchState()
{
	s_savenBlockCycles = s_psxBlockCycles;
	memcpy(s_saveConstRegs, g_psxConstRegs, sizeof(g_psxConstRegs));
	s_saveHasConstReg = g_psxHasConstReg;
	s_saveFlushedConstReg = g_psxFlushedConstReg;
	s_psaveInstInfo = g_pCurInstInfo;

	// save all regs
	memcpy(s_saveX86regs, x86regs, sizeof(x86regs));
}

void psxLoadBranchState()
{
	s_psxBlockCycles = s_savenBlockCycles;

	memcpy(g_psxConstRegs, s_saveConstRegs, sizeof(g_psxConstRegs));
	g_psxHasConstReg = s_saveHasConstReg;
	g_psxFlushedConstReg = s_saveFlushedConstReg;
	g_pCurInstInfo = s_psaveInstInfo;

	// restore all regs
	memcpy(x86regs, s_saveX86regs, sizeof(x86regs));
}

////////////////////
// Code Templates //
////////////////////

void _psxOnWriteReg(int reg)
{
	PSX_DEL_CONST(reg);
}

bool psxTrySwapDelaySlot(u32 rs, u32 rt, u32 rd)
{
#if 1
	if (s_recompilingDelaySlot)
	{
		return false;
	}

	const u32 opcode_encoded = iopMemRead32(psxpc);
	if (opcode_encoded == 0)
	{
		psxRecompileNextInstruction(true, true);
		return true;
	}

	const u32 opcode_rs = ((opcode_encoded >> 21u) & 0x1Fu);
	const u32 opcode_rt = ((opcode_encoded >> 16u) & 0x1Fu);
	const u32 opcode_rd = ((opcode_encoded >> 11u) & 0x1Fu);

	switch (opcode_encoded >> 26u)
	{
		case 8: // ADDI
		case 9: // ADDIU
		case 10: // SLTI
		case 11: // SLTIU
		case 12: // ANDIU
		case 13: // ORI
		case 14: // XORI
		case 15: // LUI
		case 32: // LB
		case 33: // LH
		case 34: // LWL
		case 35: // LW
		case 36: // LBU
		case 37: // LHU
		case 38: // LWR
		case 39: // LWU
		case 40: // SB
		case 41: // SH
		case 42: // SWL
		case 43: // SW
		case 46: // SWR
		{
			if ((rs != 0 && rs == opcode_rt) || (rt != 0 && rt == opcode_rt) || (rd != 0 && (rd == opcode_rs || rd == opcode_rt)))
			{
				goto is_unsafe;
			}
		}
		break;

		case 50: // LWC2
		case 58: // SWC2
			break;

		case 0: // SPECIAL
		{
			switch (opcode_encoded & 0x3Fu)
			{
				case 0: // SLL
				case 2: // SRL
				case 3: // SRA
				case 4: // SLLV
				case 6: // SRLV
				case 7: // SRAV
				case 32: // ADD
				case 33: // ADDU
				case 34: // SUB
				case 35: // SUBU
				case 36: // AND
				case 37: // OR
				case 38: // XOR
				case 39: // NOR
				case 42: // SLT
				case 43: // SLTU
				{
					if ((rs != 0 && rs == opcode_rd) || (rt != 0 && rt == opcode_rd) || (rd != 0 && (rd == opcode_rs || rd == opcode_rt)))
					{
						goto is_unsafe;
					}
				}
				break;

				case 15: // SYNC
				case 24: // MULT
				case 25: // MULTU
				case 26: // DIV
				case 27: // DIVU
					break;

				default:
					goto is_unsafe;
			}
		}
		break;

		case 16: // COP0
		case 17: // COP1
		case 18: // COP2
		case 19: // COP3
		{
			switch ((opcode_encoded >> 21u) & 0x1F)
			{
				case 0: // MFC0
				case 2: // CFC0
				{
					if ((rs != 0 && rs == opcode_rt) || (rt != 0 && rt == opcode_rt) || (rd != 0 && rd == opcode_rt))
					{
						goto is_unsafe;
					}
				}
				break;

				case 4: // MTC0
				case 6: // CTC0
					break;

				default:
				{
					// swap when it's GTE
					if ((opcode_encoded >> 26u) != 18)
					{
						goto is_unsafe;
					}
				}
				break;
			}
			break;
		}
		break;

		default:
			goto is_unsafe;
	}

	RALOG("Swapping delay slot %08X %s\n", psxpc, disR3000AF(iopMemRead32(psxpc), psxpc));
	psxRecompileNextInstruction(true, true);
	return true;

is_unsafe:
	RALOG("NOT SWAPPING delay slot %08X %s\n", psxpc, disR3000AF(iopMemRead32(psxpc), psxpc));
	return false;
#else
	return false;
#endif
}

int psxTryRenameReg(int to, int from, int fromx86, int other, int xmminfo)
{
	// can't rename when in form Rd = Rs op Rt and Rd == Rs or Rd == Rt
	if ((static_cast<u32>(xmminfo) & static_cast<u32>(XMMINFO_NORENAME)) || fromx86 < 0 || to == from || to == other || !EEINST_RENAMETEST(from))
	{
		return -1;
	}

	RALOG("Renaming %s to %s\n", R3000A::disRNameGPR[from], R3000A::disRNameGPR[to]);

	// flush back when it's been modified
	if (x86regs[fromx86].mode & MODE_WRITE && EEINST_LIVETEST(from))
	{
		_writebackX86Reg(fromx86);
	}

	// remove all references to renamed-to register
	_deletePSXtoX86reg(to, DELETE_REG_FREE_NO_WRITEBACK);
	PSX_DEL_CONST(to);

	// and do the actual rename, new register has been modified.
	x86regs[fromx86].reg = to;
	x86regs[fromx86].mode |= MODE_READ | MODE_WRITE;
	return fromx86;
}

// rd = rs op rt
void psxRecompileCodeConst0(R3000AFNPTR constcode, R3000AFNPTR_INFO constscode, R3000AFNPTR_INFO consttcode, R3000AFNPTR_INFO noconstcode, int xmminfo)
{
	if (!MIPS_Rd)
	{
		return;
	}

	if (PSX_IS_CONST2(MIPS_Rs, MIPS_Rt))
	{
		_deletePSXtoX86reg(MIPS_Rd, DELETE_REG_FREE_NO_WRITEBACK);
		PSX_SET_CONST(MIPS_Rd);
		constcode();
		return;
	}

	// we have to put these up here, because the register allocator below will wipe out const flags
	// for the destination register when/if it switches it to write mode.
	const bool s_is_const = PSX_IS_CONST1(MIPS_Rs);
	const bool t_is_const = PSX_IS_CONST1(MIPS_Rt);
	const bool d_is_const = PSX_IS_CONST1(MIPS_Rd);
	const bool s_is_used = EEINST_USEDTEST(MIPS_Rs);
	const bool t_is_used = EEINST_USEDTEST(MIPS_Rt);

	if (!s_is_const)
	{
		_addNeededGPRtoX86reg(MIPS_Rs);
	}
	if (!t_is_const)
	{
		_addNeededGPRtoX86reg(MIPS_Rt);
	}
	if (!d_is_const)
	{
		_addNeededGPRtoX86reg(MIPS_Rd);
	}

	u32 info = 0;
	int regs = _checkX86reg(X86TYPE_PSX, MIPS_Rs, MODE_READ);
	if (regs < 0 && ((!s_is_const && s_is_used) || MIPS_Rs == MIPS_Rd))
	{
		regs = _allocX86reg(X86TYPE_PSX, MIPS_Rs, MODE_READ);
	}
	if (regs >= 0)
	{
		info |= PROCESS_EE_SET_S(regs);
	}

	int regt = _checkX86reg(X86TYPE_PSX, MIPS_Rt, MODE_READ);
	if (regt < 0 && ((!t_is_const && t_is_used) || MIPS_Rt == MIPS_Rd))
	{
		regt = _allocX86reg(X86TYPE_PSX, MIPS_Rt, MODE_READ);
	}
	if (regt >= 0)
	{
		info |= PROCESS_EE_SET_T(regt);
	}

	// If S is no longer live, swap D for S. Saves the move.
	int regd = psxTryRenameReg(MIPS_Rd, MIPS_Rs, regs, MIPS_Rt, xmminfo);
	if (regd < 0)
	{
		// TODO: If not live, write direct to memory.
		regd = _allocX86reg(X86TYPE_PSX, MIPS_Rd, MODE_WRITE);
	}
	if (regd >= 0)
	{
		info |= PROCESS_EE_SET_D(regd);
	}

	_validateRegs();

	if (s_is_const && regs < 0)
	{
		// This *must* go inside the if, because of when _Rs_ =  _Rd_
		PSX_DEL_CONST(MIPS_Rd);
		constscode(info /*| PROCESS_CONSTS*/);
		return;
	}

	if (t_is_const && regt < 0)
	{
		PSX_DEL_CONST(MIPS_Rd);
		consttcode(info /*| PROCESS_CONSTT*/);
		return;
	}

	PSX_DEL_CONST(MIPS_Rd);
	noconstcode(info);
}

static void psxRecompileIrxImport()
{
	u32 const import_table = irxImportTableAddr(psxpc - 4);
	u16 const index = psxRegs.code & 0xffffu;
	if (!import_table)
	{
		return;
	}

	const std::string libname = iopMemReadString(import_table + 12, 8);

	irxHLE hle = irxImportHLE(libname, index, import_table);
#ifdef PCSX2_DEVBUILD
	const irxDEBUG debug = irxImportDebug(libname, index);
	const char* funcname = irxImportFuncname(libname, index);
#else
	const irxDEBUG debug = 0;
	const char* funcname = nullptr;
#endif

	if (!hle && !debug && (!TraceActive(IOP.Bios) || !funcname))
	{
		return;
	}

	xMOV(ptr32[&psxRegs.code], psxRegs.code);
	xMOV(ptr32[&psxRegs.pc], psxpc);
	_psxFlushCall(FLUSH_NODESTROY);

	if (TraceActive(IOP.Bios))
	{
		xMOV64(arg3reg, (uptr)funcname);

		xFastCall((void*)irxImportLog_rec, import_table, index);
	}

	if (debug)
	{
		xFastCall((void*)debug);
	}

	if (hle)
	{
		xFastCall((void*)hle);
		xTEST(eax, eax);
		xJNZ(iopDispatcherReg);
	}
}

// rt = rs op imm16
void psxRecompileCodeConst1(R3000AFNPTR constcode, R3000AFNPTR_INFO noconstcode, int xmminfo)
{
	if (!MIPS_Rt)
	{
		// check for iop module import table magic
		if (psxRegs.code >> 16u == 0x2400)
		{
			psxRecompileIrxImport();
		}
		return;
	}

	if (PSX_IS_CONST1(MIPS_Rs))
	{
		_deletePSXtoX86reg(MIPS_Rt, DELETE_REG_FREE_NO_WRITEBACK);
		PSX_SET_CONST(MIPS_Rt);
		constcode();
		return;
	}

	_addNeededPSXtoX86reg(MIPS_Rs);
	_addNeededPSXtoX86reg(MIPS_Rt);

	u32 info = 0;

	const bool s_is_used = EEINST_USEDTEST(MIPS_Rs);
	const int regs = s_is_used ? _allocX86reg(X86TYPE_PSX, MIPS_Rs, MODE_READ) : _checkX86reg(X86TYPE_PSX, MIPS_Rs, MODE_READ);
	if (regs >= 0)
	{
		info |= PROCESS_EE_SET_S(regs);
	}

	int regt = psxTryRenameReg(MIPS_Rt, MIPS_Rs, regs, 0, xmminfo);
	if (regt < 0)
	{
		regt = _allocX86reg(X86TYPE_PSX, MIPS_Rt, MODE_WRITE);
	}
	if (regt >= 0)
	{
		info |= PROCESS_EE_SET_T(regt);
	}

	_validateRegs();

	PSX_DEL_CONST(MIPS_Rt);
	noconstcode(info);
}

// rd = rt op sa
void psxRecompileCodeConst2(R3000AFNPTR constcode, R3000AFNPTR_INFO noconstcode, int xmminfo)
{
	if (!MIPS_Rd)
	{
		return;
	}

	if (PSX_IS_CONST1(MIPS_Rt))
	{
		_deletePSXtoX86reg(MIPS_Rd, DELETE_REG_FREE_NO_WRITEBACK);
		PSX_SET_CONST(MIPS_Rd);
		constcode();
		return;
	}

	_addNeededPSXtoX86reg(MIPS_Rt);
	_addNeededPSXtoX86reg(MIPS_Rd);

	u32 info = 0;
	const bool s_is_used = EEINST_USEDTEST(MIPS_Rt);
	const int regt = s_is_used ? _allocX86reg(X86TYPE_PSX, MIPS_Rt, MODE_READ) : _checkX86reg(X86TYPE_PSX, MIPS_Rt, MODE_READ);
	if (regt >= 0)
	{
		info |= PROCESS_EE_SET_T(regt);
	}

	int regd = psxTryRenameReg(MIPS_Rd, MIPS_Rt, regt, 0, xmminfo);
	if (regd < 0)
	{
		regd = _allocX86reg(X86TYPE_PSX, MIPS_Rd, MODE_WRITE);
	}
	if (regd >= 0)
	{
		info |= PROCESS_EE_SET_D(regd);
	}

	_validateRegs();

	PSX_DEL_CONST(MIPS_Rd);
	noconstcode(info);
}

// rd = rt MULT rs  (SPECIAL)
void psxRecompileCodeConst3(R3000AFNPTR constcode, R3000AFNPTR_INFO constscode, R3000AFNPTR_INFO consttcode, R3000AFNPTR_INFO noconstcode, int LOHI)
{
	if (PSX_IS_CONST2(MIPS_Rs, MIPS_Rt))
	{
		if (LOHI)
		{
			_deletePSXtoX86reg(PSX_LO, DELETE_REG_FREE_NO_WRITEBACK);
			_deletePSXtoX86reg(PSX_HI, DELETE_REG_FREE_NO_WRITEBACK);
		}

		constcode();
		return;
	}

	// we have to put these up here, because the register allocator below will wipe out const flags
	// for the destination register when/if it switches it to write mode.
	const bool s_is_const = PSX_IS_CONST1(MIPS_Rs);
	const bool t_is_const = PSX_IS_CONST1(MIPS_Rt);
	const bool s_is_used = EEINST_USEDTEST(MIPS_Rs);
	const bool t_is_used = EEINST_USEDTEST(MIPS_Rt);

	if (!s_is_const)
	{
		_addNeededGPRtoX86reg(MIPS_Rs);
	}
	if (!t_is_const)
	{
		_addNeededGPRtoX86reg(MIPS_Rt);
	}
	if (LOHI)
	{
		if (EEINST_LIVETEST(PSX_LO))
		{
			_addNeededPSXtoX86reg(PSX_LO);
		}
		if (EEINST_LIVETEST(PSX_HI))
		{
			_addNeededPSXtoX86reg(PSX_HI);
		}
	}

	u32 info = 0;
	int regs = _checkX86reg(X86TYPE_PSX, MIPS_Rs, MODE_READ);
	if (regs < 0 && !s_is_const && s_is_used)
	{
		regs = _allocX86reg(X86TYPE_PSX, MIPS_Rs, MODE_READ);
	}
	if (regs >= 0)
	{
		info |= PROCESS_EE_SET_S(regs);
	}

	// need at least one in a register
	int regt = _checkX86reg(X86TYPE_PSX, MIPS_Rt, MODE_READ);
	if (regs < 0 || (regt < 0 && !t_is_const && t_is_used))
	{
		regt = _allocX86reg(X86TYPE_PSX, MIPS_Rt, MODE_READ);
	}
	if (regt >= 0)
	{
		info |= PROCESS_EE_SET_T(regt);
	}

	if (LOHI)
	{
		// going to destroy lo/hi, so invalidate if we're writing it back to state
		const bool lo_is_used = EEINST_USEDTEST(PSX_LO);
		const int reglo = lo_is_used ? _allocX86reg(X86TYPE_PSX, PSX_LO, MODE_WRITE) : -1;
		if (reglo >= 0)
		{
			info |= PROCESS_EE_SET_LO(reglo) | PROCESS_EE_LO;
		}
		else
		{
			_deletePSXtoX86reg(PSX_LO, DELETE_REG_FREE_NO_WRITEBACK);
		}

		const bool hi_is_live = EEINST_USEDTEST(PSX_HI);
		const int reghi = hi_is_live ? _allocX86reg(X86TYPE_PSX, PSX_HI, MODE_WRITE) : -1;
		if (reghi >= 0)
		{
			info |= PROCESS_EE_SET_HI(reghi) | PROCESS_EE_HI;
		}
		else
		{
			_deletePSXtoX86reg(PSX_HI, DELETE_REG_FREE_NO_WRITEBACK);
		}
	}

	_validateRegs();

	if (s_is_const && regs < 0)
	{
		// This *must* go inside the if, because of when _Rs_ =  _Rd_
		constscode(info /*| PROCESS_CONSTS*/);
		return;
	}

	if (t_is_const && regt < 0)
	{
		consttcode(info /*| PROCESS_CONSTT*/);
		return;
	}

	noconstcode(info);
}

static DynamicHeapArray<BASEBLOCK, 4096> recLutReserve;
static DynamicHeapArray<BASEBLOCK, 4096> recLutUnmapped;
static size_t recLutEntries;
static bool extraRam = false;

static void recReserveRAM()
{
	// Goal: Allocate BASEBLOCKs for every possible branch target in IOP memory.
	// Any 4-byte aligned address makes a valid branch target as per MIPS design (all instructions are
	// always 4 bytes long).

	recLutEntries =
		((Ps2MemSize::ExposedIopRam + Ps2MemSize::Rom + Ps2MemSize::Rom1 + Ps2MemSize::Rom2) / 4);

	if (recLutReserve.size() != recLutEntries)
	{
		recLutReserve.resize(recLutEntries);
	}

	recLutUnmapped.resize(Size64KiB / 4);

	BASEBLOCK* curpos = recLutReserve.data();
	recRAM = curpos;
	curpos += (Ps2MemSize::ExposedIopRam / 4);
	recROM = curpos;
	curpos += (Ps2MemSize::Rom / 4);
	recROM1 = curpos;
	curpos += (Ps2MemSize::Rom1 / 4);
	recROM2 = curpos;
	curpos += (Ps2MemSize::Rom2 / 4);
}

static void recReserve()
{
	recPtr = SysMemory::GetIOPRec();
	recPtrEnd = SysMemory::GetIOPRecEnd() - Size64KiB;

	recReserveRAM();

	pxAssertRel(!s_pInstCache, "InstCache not allocated");
	s_nInstCacheSize = 128;
	s_pInstCache = (EEINST*)malloc(sizeof(EEINST) * s_nInstCacheSize);
	if (!s_pInstCache)
	{
		pxFailRel("Failed to allocate R3000 InstCache array.");
	}
}

void recResetIOP()
{
	DevCon.WriteLn("iR3000A Recompiler reset.");

	if (CHECK_EXTRAMEM != extraRam)
	{
		recReserveRAM();
		extraRam = !extraRam;
	}

	xSetTextPtr(R3000A_TEXTPTR);
	xSetPtr(SysMemory::GetIOPRec());
	dynGenDispatchers();
	recPtr = xGetPtr();

	iopClearRecLUT(reinterpret_cast<BASEBLOCK*>(recLutReserve.data()),
		Ps2MemSize::ExposedIopRam + Ps2MemSize::Rom + Ps2MemSize::Rom1 + Ps2MemSize::Rom2);

	BASEBLOCK* unmapped = recLutUnmapped.data();

	for (int i = 0; i < 0x10000; i++)
	{
		recLUT_SetPage(psxRecLUT, psxhwLUT, unmapped, i, 0, 0);
	}

	for (int i = 0; i < Size64KiB / 4; i++)
	{
		unmapped[i].SetFnptr((uptr)iopUnmappedRecLUTPage);
	}

	// IOP knows 64k pages, hence for the 0x10000's

	// The bottom 2 bits of PC are always zero, so we <<14 to "compress"
	// the pc indexer into it's lower common denominator.

	// We're only mapping 20 pages here in 4 places.
	// 0x80 comes from : (Ps2MemSize::IopRam / Size64KiB) * 4

	for (int i = 0; i < 0x80; i++)
	{
		u32 const mask = (Ps2MemSize::ExposedIopRam / Size64KiB) - 1;

		recLUT_SetPage(psxRecLUT, psxhwLUT, recRAM, 0x0000, i, i & mask);
		recLUT_SetPage(psxRecLUT, psxhwLUT, recRAM, 0x8000, i, i & mask);
		recLUT_SetPage(psxRecLUT, psxhwLUT, recRAM, 0xa000, i, i & mask);

		// The mirrors already share LUT entries. Share the block and link keys too.
		const u32 mirror = (static_cast<u32>(i) & ~mask) * Size64KiB;
		psxhwLUT[i] -= mirror;
		psxhwLUT[0x8000 + i] -= mirror;
		psxhwLUT[0xa000 + i] -= mirror;
	}

	for (int i = 0x1fc0; i < 0x2000; i++)
	{
		recLUT_SetPage(psxRecLUT, psxhwLUT, recROM, 0x0000, i, i - 0x1fc0);
		recLUT_SetPage(psxRecLUT, psxhwLUT, recROM, 0x8000, i, i - 0x1fc0);
		recLUT_SetPage(psxRecLUT, psxhwLUT, recROM, 0xa000, i, i - 0x1fc0);
	}

	for (int i = 0x1e00; i < 0x1e40; i++)
	{
		recLUT_SetPage(psxRecLUT, psxhwLUT, recROM1, 0x0000, i, i - 0x1e00);
		recLUT_SetPage(psxRecLUT, psxhwLUT, recROM1, 0x8000, i, i - 0x1e00);
		recLUT_SetPage(psxRecLUT, psxhwLUT, recROM1, 0xa000, i, i - 0x1e00);
	}

	for (int i = 0x1e40; i < 0x1e48; i++)
	{
		recLUT_SetPage(psxRecLUT, psxhwLUT, recROM2, 0x0000, i, i - 0x1e40);
		recLUT_SetPage(psxRecLUT, psxhwLUT, recROM2, 0x8000, i, i - 0x1e40);
		recLUT_SetPage(psxRecLUT, psxhwLUT, recROM2, 0xa000, i, i - 0x1e40);
	}

	if (s_pInstCache)
	{
		memset(s_pInstCache, 0, sizeof(EEINST) * s_nInstCacheSize);
	}

	recBlocks.Reset();
	s_codeWords.fill(0);
	s_maxIopBlockBytes = 0;

	psxbranch = 0;
}

static void recShutdown()
{
	recLutReserve.deallocate();

	safe_free(s_pInstCache);
	s_nInstCacheSize = 0;

	recPtr = nullptr;
	recPtrEnd = nullptr;
}

static void iopClearRecLUT(BASEBLOCK* base, int count)
{
	for (int i = 0; i < count / 4; i++)
	{
		base[i].SetFnptr((uptr)iopJITCompile);
	}
}

static PCSX2_NOINLINE s32 recExecuteBlock(s32 eeCycles)
{
	psxRegs.iopBreak = 0;
	psxRegs.iopCycleEE = eeCycles;

#ifdef PCSX2_DEVBUILD
	//if (SysTrace.SIF.IsActive())
	//	SysTrace.IOP.R3000A.Write("Switching to IOP CPU for %d cycles", eeCycles);
#endif

	// [TODO] recExecuteBlock could be replaced by a direct call to the iopEnterRecompiledCode()
	//   (by assigning its address to the psxRec structure).  But for that to happen, we need
	//   to move iopBreak/iopCycleEE update code to emitted assembly code. >_<  --air

	// Likely Disasm, as borrowed from MSVC:

	// Entry:
	// 	mov         eax,dword ptr [esp+4]
	// 	mov         dword ptr [iopBreak (0E88DCCh)],0
	// 	mov         dword ptr [iopCycleEE (832A84h)],eax

	// Exit:
	// 	mov         ecx,dword ptr [iopBreak (0E88DCCh)]
	// 	mov         edx,dword ptr [iopCycleEE (832A84h)]
	// 	lea         eax,[edx+ecx]

	((void (*)())iopEnterRecompiledCode)();

	return psxRegs.iopBreak + psxRegs.iopCycleEE;
}

// Only clear bits for the words actually written. Other words may still
// belong to overlapping blocks. A stale set bit costs a bounded lookup.
template <bool compiling>
static bool UpdateIopCodeWords(u32 addr, u32 bytes)
{
	bool hit = false;
	while (bytes != 0)
	{
		addr &= Ps2MemSize::ExposedIopRam - 1u;
		const u32 first = (addr >> 2) & 63u;
		const u32 span = std::min(bytes, 256u - (addr & 255u));
		const u64 mask = (~u64{0} >> (64u - (span >> 2))) << first;
		u64& words = s_codeWords[addr >> 8];
		if constexpr (compiling)
		{
			words |= mask;
		}
		else
		{
			if ((words & mask) != 0)
			{
				hit = true;
				words &= ~mask;
			}
		}
		addr += span;
		bytes -= span;
	}
	return hit;
}

static void ClearIopBlocks(u32 start, u32 end)
{
	int index = recBlocks.LastIndex(end - 1);
	int last = index;
	while (const BASEBLOCKEX* block = recBlocks[index])
	{
		if (block->startpc >= end)
		{
			break;
		}
		if (block->startpc + s_maxIopBlockBytes <= start)
		{
			break;
		}
		if (block->startpc + block->size * 4 > start)
		{
			PSX_GETBLOCK(block->startpc)->SetFnptr(reinterpret_cast<uptr>(iopJITCompile));
		}
		else
		{
			if (last > index)
			{
				recBlocks.Remove(index + 1, last);
			}
			last = index - 1;
		}
		--index;
	}
	if (last > index)
	{
		recBlocks.Remove(index + 1, last);
	}
}

static void recClearIOP(u32 addr, u32 size)
{
	const u32 ram = Ps2MemSize::ExposedIopRam;
	if (size == 0)
	{
		return;
	}
	if ((addr & 0x1fffffffu) >= Ps2MemSize::TotalIopRam)
	{
		return;
	}

	const u32 start = addr & (ram - 1u) & ~3u;
	// CPU stores normally touch one word. Skip range handling on data writes.
	if (size == 1)
	{
		u64& words = s_codeWords[start >> 8];
		const u64 mask = u64{1} << ((start >> 2) & 63u);
		if ((words & mask) == 0)
		{
			return;
		}
		words &= ~mask;
	}
	else
	{
		if (!UpdateIopCodeWords<false>(start, std::min(size, ram / 4) * 4))
		{
			return;
		}
	}

	const u32 end = start + std::min(size, ram / 4) * 4;
	ClearIopBlocks(start, end);
	if (end > ram)
	{
		ClearIopBlocks(0, end - ram);
	}
	if (start < s_maxIopBlockBytes)
	{
		// A delay slot can wrap from the last RAM word into the first.
		ClearIopBlocks(start + ram, end + ram);
	}
}

void psxSetBranchReg()
{
	psxbranch = 1;

	xMOV(ptr32[&psxRegs.pc], eax);

	xTEST(eax, 3);
	xForwardJNZ32 const unaligned;

	_psxFlushCall(FLUSH_EVERYTHING);
	iPsxBranchTest(0xffffffff, 1);

	xJMP(iopDispatcherReg);

	unaligned.SetTarget();

	xFastCall(iopRecError, 1);
	// Ideally iopRecERror should not return, but it might if the EE rec's
	// ExitExecution deferred stopping until later
	xJMP(iopExitRecompiledCode);
}

void psxSetBranchImm(u32 imm)
{
	psxbranch = 1;
	pxAssert(imm);

	// end the current block
	xMOV(ptr32[&psxRegs.pc], imm);
	_psxFlushCall(FLUSH_EVERYTHING);
	iPsxBranchTest(imm, imm <= psxpc);

	recBlocks.Link(HWADDR(imm), xJcc32());
}

static PCSX2_FORCE_INLINE u32 psxScaleBlockCycles()
{
	return s_psxBlockCycles;
}

// Subtract the remaining distance to a tick. Borrow means the phase
// did not wrap. Keep CF intact for the caller's cycle accounting.
static void EmitPhaseUpdate(u32* phase, u32 divisor, u32 remainder)
{
	xMOV(eax, ptr32[phase]);
	xSUB(eax, divisor - remainder);
	xLEA(edx, ptr[rax + divisor], true);
	xCMOVB(eax, edx);
	xMOV(ptr32[phase], eax);
}

static void iPsxAddEECycles(u32 blockCycles)
{
	if (!(psxHu32(HW_ICFG) & (1u << 3u))) [[likely]]
	{
		if (blockCycles)
		{
			xSUB(ptr32[&psxRegs.iopCycleEE], blockCycles * 8);
		}
		else
		{
			xCMP(ptr32[&psxRegs.iopCycleEE], 0);
		}
		return;
	}

	// PS1 clocks use 1280/147 EE ticks per IOP tick. Split the known
	// block cost once. The saved phase is below 147, so at most one
	// additional tick is due and no host divide is needed at execution.
	const u64 numerator = static_cast<u64>(blockCycles) * 1280u;
	const u32 whole = static_cast<u32>(numerator / 147u);
	const u32 remainder = static_cast<u32>(numerator % 147u);
	if (remainder)
	{
		EmitPhaseUpdate(&psxRegs.iopCycleEECarry, 147, remainder);
		xADC(ptr32[&psxRegs.iopCycleEE], -static_cast<s32>(whole) - 1);
		return;
	}
	if (whole)
	{
		xSUB(ptr32[&psxRegs.iopCycleEE], whole);
	}
	else
	{
		xCMP(ptr32[&psxRegs.iopCycleEE], 0);
	}
}

// Charge elapsed peripheral ticks to both clocks. Keep the fractional instruction
// cost across compiled blocks, including syscall and fall-through exits.
static void iPsxChargeCycles(u32 instruction_cycles)
{
	const bool native_clock = EmuConfig.Speedhacks.IOPClockRate == 0 || (psxHu32(HW_ICFG) & 8);
	if (native_clock)
	{
		xADD(ptr64[&psxRegs.cycle], instruction_cycles);
		iPsxAddEECycles(instruction_cycles);
		return;
	}

	const u32 divisor = Pcsx2Config::SpeedhackOptions::ProcessorClockMultiplier(EmuConfig.Speedhacks.IOPClockRate);
	const u32 whole = instruction_cycles / divisor;
	const u32 remainder = instruction_cycles % divisor;
	if (remainder)
	{
		EmitPhaseUpdate(&iopClockPhase, divisor, remainder);
		xMOV(eax, whole + 1, true);
		xSBB(eax, 0);
		xADD(ptr64[&psxRegs.cycle], rax);
		xSHL(eax, 3);
		xSUB(ptr32[&psxRegs.iopCycleEE], eax);
		return;
	}
	if (whole)
	{
		xADD(ptr64[&psxRegs.cycle], whole);
		xSUB(ptr32[&psxRegs.iopCycleEE], whole * 8);
	}
	else
	{
		// Branch tests consume these flags even if this block cost zero whole ticks.
		xCMP(ptr32[&psxRegs.iopCycleEE], 0);
	}
}

// Only fold a direct BNE-to-zero with a single nontrapping unit step.
// The step may be in the delay slot, where it runs on the exit too.
static IopCounterLoop DetectIopCounter(u32 start, u32 branch)
{
	const u32 length = s_nEndBlock - start;
	const bool candidate = (branch >> 26) == 5 && (length == 8 || length == 12);
	if (!candidate)
	{
		return {};
	}
	if (HWADDR(start) >= 0x200000u)
	{
		return {};
	}
	if ((start & 0xfffu) > 4096u - length)
	{
		return {};
	}
	const u32 left = (branch >> 21) & 31u;
	const u32 right = (branch >> 16) & 31u;
	if ((left == 0) == (right == 0))
	{
		return {};
	}
	const u32 reg = left | right;
	const bool delay = length == 8;
	const u32 slot = iopMemRead32(s_nEndBlock - 4);
	const bool has_extra_step = !delay && slot != 0;
	if (has_extra_step)
	{
		return {};
	}
	const u32 add = delay ? slot : iopMemRead32(start);
	const s32 step = static_cast<s16>(add);
	const bool in_place = (add >> 16) == ((9u << 10) | (reg << 5) | reg);
	if (!in_place)
	{
		return {};
	}
	const bool unit_step = step == 1 || step == -1;
	if (!unit_step)
	{
		return {};
	}
	return {reg, step, delay};
}

// Exact unsigned division of EAX by 1, 2, 3, 4 or 5. For the odd
// divisors the high product contains one or two extra fraction bits.
static void DivideIopCount(u32 divisor)
{
	if (divisor == 1)
	{
		return;
	}
	if (std::has_single_bit(divisor))
	{
		xSHR(eax, divisor == 2 ? 1 : 2);
		return;
	}
	pxAssert(divisor == 3 || divisor == 5);
	xMOV(edx, divisor == 3 ? 0xaaaaaaabu : 0xcccccccdu);
	xUMUL(edx);
	xSHR(edx, divisor == 3 ? 1 : 2);
	xMOV(eax, edx);
}

// The first taken iteration has already paid its cycle cost. A group of
// multiplier iterations costs exactly block_cycles ticks and restores the
// same fractional phase. Leave both deadline crossings to the normal path.
static void EmitIopCounterAdvance(u32 block_cycles)
{
	const u32 multiplier = Pcsx2Config::SpeedhackOptions::ProcessorClockMultiplier(EmuConfig.Speedhacks.IOPClockRate);
	if (block_cycles - 2u > 2u)
	{
		return;
	}
	if (multiplier - 1u > 4u)
	{
		return;
	}
	xMOV(rax, ptr64[&psxRegs.iopNextEventCycle]);
	xSUB(rax, ptr64[&psxRegs.cycle]);
	xCMP(rax, static_cast<s32>(block_cycles));
	xForwardJLE32 near_event;
	xDEC(rax);
	xMOV(edx, ptr32[&psxRegs.iopCycleEE]);
	xDEC(edx);
	xSHR(edx, 3);
	xCMP(rax, rdx);
	xCMOVA(rax, rdx);
	DivideIopCount(block_cycles);
	xMOV(ecx, eax);

	// A pre-branch update must leave a nonzero counter. A delay-slot
	// update may reach zero, as the next branch still has to test it.
	u32* const counter = &psxRegs.GPR.r[s_iopCounter.reg];
	xMOV(eax, ptr32[counter]);
	if (s_iopCounter.step > 0)
	{
		xNEG(eax);
	}
	if (!s_iopCounter.delay)
	{
		xDEC(eax);
	}
	DivideIopCount(multiplier);
	xCMP(eax, ecx);
	xCMOVA(eax, ecx);
	xMUL(edx, eax, s_iopCounter.step * static_cast<s32>(multiplier));
	xADD(ptr32[counter], edx);
	xMUL(eax, eax, static_cast<s32>(block_cycles));
	xADD(ptr64[&psxRegs.cycle], rax);
	xSHL(eax, 3);
	xSUB(ptr32[&psxRegs.iopCycleEE], eax);
	near_event.SetTarget();
}

static void iPsxBranchTest(u32 newpc, u32 cpuBranch)
{
	u32 const blockCycles = psxScaleBlockCycles();

	// The idle shortcut below assumes eight EE ticks per peripheral tick.
	if (s_nBlockFF && newpc == s_branchTo)
	{
		xMOV(edx, ptr32[&psxRegs.iopCycleEE]);
		xTEST(edx, edx);
		xJLE(iopExitRecompiledCode);

		// Work in elapsed ticks. An overdue event needs no clock stores.
		xMOV(rcx, ptr64[&psxRegs.cycle]);
		xMOV(rax, ptr64[&psxRegs.iopNextEventCycle]);
		xSUB(rax, rcx);
		xForwardJLE8 due;
		// The positive signed budget plus seven fits in an unsigned word.
		xADD(edx, 7);
		xSHR(edx, 3);
		xCMP(rax, rdx);
		xCMOVA(rax, rdx);
		xADD(rcx, rax);
		xMOV(ptr64[&psxRegs.cycle], rcx);
		xSHL(eax, 3);
		xSUB(ptr32[&psxRegs.iopCycleEE], eax);
		// Rounding up can charge 0x80000000 at the signed budget limit.
		xJBE(iopExitRecompiledCode);
		due.SetTarget();

		xFastCall(reinterpret_cast<const void*>(iopEventTest));

		if (newpc != 0xffffffff)
		{
			xCMP(ptr32[&psxRegs.pc], newpc);
			xJNE(iopDispatcherReg);
		}
	}
	else
	{
		iPsxChargeCycles(blockCycles);
		xJLE(iopExitRecompiledCode);
		if (s_iopCounter.reg && newpc == s_branchTo)
		{
			EmitIopCounterAdvance(blockCycles);
		}

		// check if an event is pending
		xMOV(r12, ptr64[&psxRegs.cycle]);
		xSUB(r12, ptr64[&psxRegs.iopNextEventCycle]);
		xForwardJS<u8> const nointerruptpending;

		xFastCall(reinterpret_cast<const void*>(iopEventTest));

		if (newpc != 0xffffffff)
		{
			xCMP(ptr32[&psxRegs.pc], newpc);
			xJNE(iopDispatcherReg);
		}

		nointerruptpending.SetTarget();
	}
}

#if 0
//static const int *s_pCode;

#if !defined(_MSC_VER)
static void checkcodefn()
{
	int pctemp;

#ifdef _MSC_VER
	__asm mov pctemp, eax;
#else
    __asm__ __volatile__("movl %%eax, %[pctemp]" : [pctemp]"m="(pctemp) );
#endif
	Console.WriteLn("iop code changed! %x", pctemp);
}
#endif
#endif

void rpsxSYSCALL()
{
	xMOV(ptr32[&psxRegs.code], psxRegs.code);
	xMOV(ptr32[&psxRegs.pc], psxpc - 4);
	_psxFlushCall(FLUSH_NODESTROY);

	//xMOV( ecx, 0x20 );			// exception code
	//xMOV( edx, psxbranch==1 );	// branch delay slot?
	xFastCall((void*)psxException, 0x20, psxbranch == 1);

	xCMP(ptr32[&psxRegs.pc], psxpc - 4);
	j8Ptr[0] = JE8(0);

	iPsxChargeCycles(psxScaleBlockCycles());
	JMP32((uptr)iopDispatcherReg - ((uptr)x86Ptr + 5));

	// jump target for skipping blockCycle updates
	x86SetJ8(j8Ptr[0]);

	//if (!psxbranch) psxbranch = 2;
}

void rpsxBREAK()
{
	xMOV(ptr32[&psxRegs.code], psxRegs.code);
	xMOV(ptr32[&psxRegs.pc], psxpc - 4);
	_psxFlushCall(FLUSH_NODESTROY);

	//xMOV( ecx, 0x24 );			// exception code
	//xMOV( edx, psxbranch==1 );	// branch delay slot?
	xFastCall((void*)psxException, 0x24, psxbranch == 1);

	xCMP(ptr32[&psxRegs.pc], psxpc - 4);
	j8Ptr[0] = JE8(0);
	iPsxChargeCycles(psxScaleBlockCycles());
	JMP32((uptr)iopDispatcherReg - ((uptr)x86Ptr + 5));
	x86SetJ8(j8Ptr[0]);

	//if (!psxbranch) psxbranch = 2;
}

static bool psxDynarecCheckBreakpoint()
{
	u32 const pc = psxRegs.pc;
	if (CBreakPoints::CheckSkipFirst(BREAKPOINT_IOP, pc) == pc)
	{
		CBreakPoints::ClearSkipFirst(BREAKPOINT_IOP);
		return false;
	}

	int const bpFlags = psxIsBreakpointNeeded(pc);
	bool hit = false;
	//check breakpoint at current pc
	if (static_cast<u32>(bpFlags) & 1u)
	{
		auto cond = CBreakPoints::GetBreakPointCondition(BREAKPOINT_IOP, pc);
		if (cond == NULL || cond->Evaluate())
		{
			if (CBreakPoints::HandleBreakpointHit(BREAKPOINT_IOP, pc))
			{
				hit = true;
			}
		}
	}
	//check breakpoint in delay slot
	if (static_cast<u32>(bpFlags) & 2u)
	{
		auto cond = CBreakPoints::GetBreakPointCondition(BREAKPOINT_IOP, pc + 4);
		if (cond == NULL || cond->Evaluate())
		{
			if (CBreakPoints::HandleBreakpointHit(BREAKPOINT_IOP, pc + 4))
			{
				hit = true;
			}
		}
	}

	if (!hit)
	{
		return false;
	}

	CBreakPoints::SetBreakpointTriggered(true, BREAKPOINT_IOP);
	VMManager::SetPaused(true);

	// Exit the EE too.
	Cpu->ExitExecution();
	return true;
}

static bool psxDynarecMemcheck(size_t i)
{
	const u32 pc = psxRegs.pc;
	const auto mc = CBreakPoints::GetMemChecks(BREAKPOINT_IOP)[i];

	if (CBreakPoints::CheckSkipFirst(BREAKPOINT_IOP, pc) == pc)
	{
		CBreakPoints::ClearSkipFirst(BREAKPOINT_IOP);
		return false;
	}
	if (mc.hasCond)
	{
		if (!mc.cond.Evaluate())
		{
			return false;
		}
	}

	if (!CBreakPoints::HandleMemCheckHit(BREAKPOINT_IOP, mc.start, mc.end))
	{
		return false;
	}

	CBreakPoints::SetBreakpointTriggered(true, BREAKPOINT_IOP);
	VMManager::SetPaused(true);

	// Exit the EE too.
	Cpu->ExitExecution();
	return true;
}

static void psxRecMemcheck(u32 op, u32 bits, bool store)
{
	_psxFlushCall(FLUSH_EVERYTHING | FLUSH_PC);

	// compute accessed address
	_psxMoveGPRtoR(ecx, (op >> 21u) & 0x1Fu);
	if ((s16)op != 0)
	{
		xADD(ecx, (s16)op);
	}

	xMOV(edx, ecx);
	xADD(edx, bits / 8);

	// ecx = access address
	// edx = access address+size

	const auto checks = CBreakPoints::GetMemChecks(BREAKPOINT_IOP);
	for (size_t i = 0; i < checks.size(); i++)
	{
		if (checks[i].result == 0)
		{
			continue;
		}
		if ((checks[i].memCond & MEMCHECK_WRITE) == 0 && store)
		{
			continue;
		}
		if ((checks[i].memCond & MEMCHECK_READ) == 0 && !store)
		{
			continue;
		}

		// logic: memAddress < bpEnd && bpStart < memAddress+memSize

		xMOV(eax, checks[i].end);
		xCMP(ecx, eax); // address < end
		xForwardJGE8 const next1; // if address >= end then goto next1

		xMOV(eax, checks[i].start);
		xCMP(eax, edx); // start < address+size
		xForwardJGE8 const next2; // if start >= address+size then goto next2

		// hit the breakpoint

		if (checks[i].result & MEMCHECK_BREAK)
		{
			xMOV(eax, i);
			xFastCall((void*)psxDynarecMemcheck, eax);
			xTEST(al, al);
			xJNZ(iopExitRecompiledCode);
		}

		next1.SetTarget();
		next2.SetTarget();
	}
}

static bool psxEncodeBreakpoint()
{
	if (psxIsBreakpointNeeded(psxpc) != 0)
	{
		_psxFlushCall(FLUSH_EVERYTHING | FLUSH_PC);
		xFastCall((void*)psxDynarecCheckBreakpoint);
		xTEST(al, al);
		xJNZ(iopExitRecompiledCode);
		return true;
	}

	return false;
}

static bool psxEncodeMemcheck()
{
	int const needed = psxIsMemcheckNeeded(psxpc);
	if (needed == 0)
	{
		return false;
	}

	u32 const op = iopMemRead32(needed == 2 ? psxpc + 4 : psxpc);
	const R5900::OPCODE& opcode = R5900::GetInstruction(op);

	bool const store = (opcode.flags & IS_STORE) != 0;
	switch (opcode.flags & MEMTYPE_MASK)
	{
		case MEMTYPE_BYTE:
			psxRecMemcheck(op, 8, store);
			break;
		case MEMTYPE_HALF:
			psxRecMemcheck(op, 16, store);
			break;
		case MEMTYPE_WORD:
			psxRecMemcheck(op, 32, store);
			break;
		case MEMTYPE_DWORD:
			psxRecMemcheck(op, 64, store);
			break;
	}
	return true;
}

void psxRecompileNextInstruction(bool delayslot, bool swapped_delayslot)
{
#ifdef DUMP_BLOCKS
	const bool dump_block = true;

	const u8* inst_start = x86Ptr;
	ZydisDecoder disas_decoder;
	ZydisFormatter disas_formatter;

	if (dump_block)
	{
		fprintf(stderr, "Compiling %s%s\n", delayslot ? "delay slot " : "", disR3000AF(iopMemRead32(psxpc), psxpc));
		if (!delayslot)
		{
			ZydisDecoderInit(&disas_decoder, ZYDIS_MACHINE_MODE_LONG_64, ZYDIS_STACK_WIDTH_64);
			ZydisFormatterInit(&disas_formatter, ZYDIS_FORMATTER_STYLE_INTEL);
			s_old_print_address = (ZydisFormatterFunc)&ZydisFormatterPrintAddressAbsolute;
			ZydisFormatterSetHook(&disas_formatter, ZYDIS_FORMATTER_FUNC_PRINT_ADDRESS_ABS, (const void**)&s_old_print_address);
			s_old_print_disp = (ZydisFormatterFunc)&ZydisFormatterPrintDisplacement;
			ZydisFormatterSetHook(&disas_formatter, ZYDIS_FORMATTER_FUNC_PRINT_DISP, (const void**)&s_old_print_disp);
		}
	}
#endif

	const int old_code = psxRegs.code;
	EEINST* old_inst_info = g_pCurInstInfo;
	s_recompilingDelaySlot = delayslot;

	if (!delayslot)
	{
		if (CBreakPoints::HasIOPDebugChecks())
		{
			const bool breakpoint = psxEncodeBreakpoint();
			const bool memcheck = psxEncodeMemcheck();
			if (breakpoint || memcheck)
			{
				xFastCall(reinterpret_cast<void*>(CBreakPoints::CommitClearSkipFirst), BREAKPOINT_IOP);
			}
		}
	}
	else
	{
		_clearNeededX86regs();
	}

	psxRegs.code = iopMemRead32(psxpc);
	s_psxBlockCycles++;
	psxpc += 4;

	g_pCurInstInfo++;

	g_iopCyclePenalty = 0;
	rpsxBSC[psxRegs.code >> 26]();
	s_psxBlockCycles += g_iopCyclePenalty;

	if (!swapped_delayslot)
	{
		_clearNeededX86regs();
	}

	if (swapped_delayslot)
	{
		psxRegs.code = old_code;
		g_pCurInstInfo = old_inst_info;
	}

#ifdef DUMP_BLOCKS
	if (dump_block && !delayslot)
	{
		const u8* inst_ptr = inst_start;
		ZyanUSize inst_length = static_cast<ZyanUSize>(x86Ptr - inst_start);

		ZydisDecodedInstruction instruction;
		ZydisDecodedOperand operands[ZYDIS_MAX_OPERAND_COUNT];

		while (ZYAN_SUCCESS(ZydisDecoderDecodeFull(&disas_decoder, inst_ptr, inst_length, &instruction, operands)))
		{
			char buffer[256];
			ZyanStatus status = ZydisFormatterFormatInstruction(
				&disas_formatter,
				&instruction,
				operands,
				instruction.operand_count,
				buffer,
				sizeof(buffer),
				reinterpret_cast<ZyanU64>(inst_ptr),
				nullptr);

			if (ZYAN_SUCCESS(status))
				std::fprintf(stderr, "    %016" PRIX64 "    %s\n", reinterpret_cast<u64>(inst_ptr), buffer);

			inst_ptr += instruction.length;
			inst_length -= instruction.length;
		}
	}
#endif
}

#ifdef TRACE_BLOCKS
static void PreBlockCheck(u32 blockpc)
{
#if 0
	static FILE* fp = nullptr;
	static bool fp_opened = false;
	if (!fp_opened && psxRegs.cycle >= 0)
	{
		fp = std::fopen("C:\\Dumps\\comp\\ioplog.txt", "wb");
		fp_opened = true;
	}
	if (fp)
	{
		u32 hash = crc32(0, (Bytef*)&psxRegs, offsetof(psxRegisters, pc));

#if 1
		std::fprintf(fp, "%08X (%u; %08X):", psxRegs.pc, psxRegs.cycle, hash);
		for (int i = 0; i < 34; i++)
		{
			std::fprintf(fp, " %s: %08X", R3000A::disRNameGPR[i], psxRegs.GPR.r[i]);
		}
		std::fprintf(fp, "\n");
#else
		std::fprintf(fp, "%08X (%u): %08X\n", psxRegs.pc, psxRegs.cycle, hash);
#endif
		// std::fflush(fp);
	}
#endif
#if 0
	if (psxRegs.cycle == 0)
		__debugbreak();
#endif
}
#endif

static void iopRecRecompile(const u32 startpc)
{
	u32 i;
	u32 link_next_block = 0;

	// When upgrading the IOP, there are two resets, the second of which is a 'fake' reset
	// This second 'reset' involves UDNL calling SYSMEM and LOADCORE directly, resetting LOADCORE's modules
	// This detects when SYSMEM is called and clears the modules then
	if (startpc == 0x890)
	{
		DevCon.WriteLn(Color_Gray, "R3000 Debugger: Branch to 0x890 (SYSMEM). Clearing modules.");
		R3000SymbolGuardian.ClearIrxModules();
	}

	// Inject IRX hack
	if (startpc == 0x1630 && EmuConfig.CurrentIRX.length() > 3)
	{
		if (iopMemRead32(0x20018) == 0x1F)
		{
			// FIXME do I need to increase the module count (0x1F -> 0x20)
			iopMemWrite32(0x20094, 0xbffc0000);
		}
	}

	// Override the memory size argument to IOPBOOT
	if (startpc == 0xbfc4a000)
	{
		// Don't bother emitting assembly for this, it'll only run once
		// per boot so this is fine
		psxRegs.GPR.n.a0 = Ps2MemSize::ExposedIopRam >> 20;
	}

	pxAssert(startpc);

	// if recPtr reached the mem limit reset whole mem
	if (recPtr >= recPtrEnd)
	{
		recResetIOP();
	}

	xSetTextPtr(R3000A_TEXTPTR);
	xSetPtr(recPtr);
	recPtr = xGetAlignedCallTarget();

	s_pCurBlock = PSX_GETBLOCK(startpc);

	pxAssert(s_pCurBlock->GetFnptr() == (uptr)iopJITCompile);

	s_pCurBlockEx = recBlocks.Get(HWADDR(startpc));

	if (!s_pCurBlockEx || s_pCurBlockEx->startpc != HWADDR(startpc))
	{
		s_pCurBlockEx = recBlocks.New(HWADDR(startpc), (uptr)recPtr);
	}

	psxbranch = 0;

	s_pCurBlock->SetFnptr((uptr)x86Ptr);
	s_psxBlockCycles = 0;

	// reset recomp state variables
	psxpc = startpc;
	g_psxHasConstReg = g_psxFlushedConstReg = 1;

	_initX86regs();

	if ((psxHu32(HW_ICFG) & 8) && (HWADDR(startpc) == 0xa0 || HWADDR(startpc) == 0xb0 || HWADDR(startpc) == 0xc0))
	{
		xFastCall((void*)psxBiosCall);
		xTEST(al, al);
		xJNZ(iopDispatcherReg);
	}

#ifdef TRACE_BLOCKS
	xFastCall((void*)PreBlockCheck, psxpc);
#endif

	// go until the next branch
	i = startpc;
	s_nEndBlock = 0xffffffff;
	s_branchTo = -1;

	while (1)
	{
		BASEBLOCK const* pblock = PSX_GETBLOCK(i);
		if (i != startpc && pblock->GetFnptr() != (uptr)iopJITCompile)
		{
			// The next instruction is already compiled, end here and link to it.
			link_next_block = 1;
			s_nEndBlock = i;
			break;
		}

		psxRegs.code = iopMemRead32(i);

		switch (psxRegs.code >> 26)
		{
			case 0: // special
				if (MIPS_Funct == 8 || MIPS_Funct == 9)
				{ // JR, JALR
					s_nEndBlock = i + 8;
					goto StartRecomp;
				}
				break;

			case 1: // regimm
				if (MIPS_Rt == 0 || MIPS_Rt == 1 || MIPS_Rt == 16 || MIPS_Rt == 17)
				{
					s_branchTo = MIPS_Imm * 4 + i + 4;
					if (s_branchTo > startpc && s_branchTo < i)
					{
						s_nEndBlock = s_branchTo;
					}
					else
					{
						s_nEndBlock = i + 8;
					}
					goto StartRecomp;
				}
				break;

			case 2: // J
			case 3: // JAL
				s_branchTo = (MIPS_InstrucTarget << 2) | ((i + 4) & 0xf0000000);
				s_nEndBlock = i + 8;
				goto StartRecomp;

			// branches
			case 4:
			case 5:
			case 6:
			case 7:
				s_branchTo = MIPS_Imm * 4 + i + 4;
				if (s_branchTo > startpc && s_branchTo < i)
				{
					s_nEndBlock = s_branchTo;
				}
				else
				{
					s_nEndBlock = i + 8;
				}
				goto StartRecomp;
		}

		i += 4;
	}

StartRecomp:

	// Link branches can change the next iteration's condition through $ra.
	const u32 branch_op = psxRegs.code >> 26;
	const bool link = branch_op == 3 || (branch_op == 1 && MIPS_Rt >= 16);
	s_nBlockFF = s_branchTo == startpc && !link && EmuConfig.Speedhacks.WaitLoop && !(psxHu32(HW_ICFG) & 8) &&
	             !CBreakPoints::HasIOPDebugChecks();
	s_iopCounter = s_nBlockFF ? DetectIopCounter(startpc, psxRegs.code) : IopCounterLoop{};
	if (s_nBlockFF)
	{
		for (i = startpc; i < s_nEndBlock; i += 4)
		{
			const bool has_work = i != s_nEndBlock - 8 && iopMemRead32(i) != 0;
			if (has_work)
			{
				s_nBlockFF = false;
				break;
			}
		}
	}

	// rec info //
	{
		EEINST* pcur;

		if (s_nInstCacheSize < (s_nEndBlock - startpc) / 4 + 1)
		{
			free(s_pInstCache);
			s_nInstCacheSize = (s_nEndBlock - startpc) / 4 + 10;
			s_pInstCache = (EEINST*)malloc(sizeof(EEINST) * s_nInstCacheSize);
			pxAssert(s_pInstCache != NULL);
		}

		pcur = s_pInstCache + (s_nEndBlock - startpc) / 4;
		_recClearInst(pcur);
		pcur->info = 0;

		for (i = s_nEndBlock; i > startpc; i -= 4)
		{
			psxRegs.code = iopMemRead32(i - 4);
			pcur[-1] = pcur[0];
			rpsxpropBSC(pcur - 1, pcur);
			pcur--;
		}
	}

	g_pCurInstInfo = s_pInstCache;
	while (!psxbranch && psxpc < s_nEndBlock)
	{
		psxRecompileNextInstruction(false, false);
	}

	pxAssert((psxpc - startpc) >> 2 <= 0xffff);
	s_pCurBlockEx->size = (psxpc - startpc) >> 2;

	if (s_pCurBlockEx->startpc < Ps2MemSize::ExposedIopRam)
	{
		const u32 bytes = s_pCurBlockEx->size * 4;
		s_maxIopBlockBytes = std::max(s_maxIopBlockBytes, bytes);
		UpdateIopCodeWords<true>(s_pCurBlockEx->startpc, bytes);
	}

	if (psxbranch == 2)
	{
		_psxFlushCall(FLUSH_EVERYTHING);

		iPsxBranchTest(0xffffffff, 1);

		JMP32((uptr)iopDispatcherReg - ((uptr)x86Ptr + 5));
	}
	else
	{
		if (psxbranch)
		{
			pxAssert(!link_next_block);
		}
		else
		{
			iPsxChargeCycles(psxScaleBlockCycles());
		}

		if (link_next_block || !psxbranch)
		{
			pxAssert(psxpc == s_nEndBlock);
			_psxFlushCall(FLUSH_EVERYTHING);
			xMOV(ptr32[&psxRegs.pc], psxpc);
			recBlocks.Link(HWADDR(s_nEndBlock), xJcc32());
			psxbranch = 3;
		}
	}

	pxAssert(xGetPtr() < SysMemory::GetIOPRecEnd());

	pxAssert(xGetPtr() - recPtr < Size64KiB);
	s_pCurBlockEx->x86size = xGetPtr() - recPtr;

	Perf::iop.RegisterPC(Perf::CodeRegion{.data = reinterpret_cast<const void*>(s_pCurBlockEx->fnptr), .size = s_pCurBlockEx->x86size}, s_pCurBlockEx->startpc);

	recPtr = xGetPtr();

	pxAssert((g_psxHasConstReg & g_psxFlushedConstReg) == g_psxHasConstReg);

	s_pCurBlock = NULL;
	s_pCurBlockEx = NULL;
}

R3000Acpu psxRec = {
	recReserve,
	recResetIOP,
	recExecuteBlock,
	recClearIOP,
	recShutdown,
};
