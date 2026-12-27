// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "Common.h"
#include "CDVD/CDVD.h"
#include "DebugTools/Breakpoints.h"
#include "Elfheader.h"
#include "GS.h"
#include "Host.h"
#include "Memory.h"
#include "Patch.h"
#include "R3000A.h"
#include "R5900OpcodeTables.h"
#include "VMManager.h"
#include "vtlb.h"
#include "x86/BaseblockEx.h"
#include "x86/iR5900.h"
#include "x86/iR5900Analysis.h"

#include "common/AlignedMalloc.h"
#include "common/FastJmp.h"
#include "common/HeapArray.h"
#include "common/Perf.h"

// Only for MOVQ workaround.
#include "common/emitter/internal.h"

#include <array>
#include <bit>
#include <cstring>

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
using namespace R5900;

static bool eeRecNeedsReset = false;
static bool eeCpuExecuting = false;
static bool eeRecExitRequested = false;
static bool g_resetEeScalingStats = false;

u32 maxrecmem = 0;
static u32 s_maxBlockBytes = 0;
alignas(16) static uptr recLUT[Size64KiB];
alignas(16) static u32 hwLUT[Size64KiB];

static PCSX2_FORCE_INLINE BASEBLOCK* GetEEBlock(u32 address) { return PC_GETBLOCK_(address, recLUT); }
static PCSX2_FORCE_INLINE u32 HWADDR(u32 mem) { return hwLUT[mem >> 16u] + mem; }

u32 s_nBlockCycles = 0; // cycles of current block recompiling
bool s_nBlockInterlocked = false; // Block is VU0 interlocked
u32 pc; // recompiler pc
int g_branch; // set for branch

alignas(16) GPR_reg64 g_cpuConstRegs[32] = {};
u32 g_cpuHasConstReg = 0, g_cpuFlushedConstReg = 0;
bool g_cpuFlushedPC, g_cpuFlushedCode, g_recompilingDelaySlot, g_maySignalException;

eeProfiler EE::Profiler;

////////////////////////////////////////////////////////////////
// Static Private Variables - R5900 Dynarec

#define X86

static DynamicHeapArray<u8, 4096> recRAMCopy;
static DynamicHeapArray<BASEBLOCK, 4096> recLutReserve_RAM;
static DynamicHeapArray<BASEBLOCK, 4096> recLutUnmapped;

static BASEBLOCK* recRAM = nullptr; // and the ptr to the blocks here
static BASEBLOCK* recROM = nullptr; // and here
static BASEBLOCK* recROM1 = nullptr; // also here
static BASEBLOCK* recROM2 = nullptr; // also here

static BaseBlocks recBlocks;
static u8* recPtr = nullptr;
static u8* recPtrEnd = nullptr;
EEINST* s_pInstCache = nullptr;
static u32 s_nInstCacheSize = 0;

static BASEBLOCK* s_pCurBlock = nullptr;
static BASEBLOCKEX* s_pCurBlockEx = nullptr;
u32 s_nEndBlock = 0; // what pc the current block ends
u32 s_branchTo;
static bool s_nBlockFF;

// save states for branches
GPR_reg64 s_saveConstRegs[32];
static u32 s_saveHasConstReg = 0, s_saveFlushedConstReg = 0;
static EEINST* s_psaveInstInfo = nullptr;

static u32 s_savenBlockCycles = 0;

static void iBranchTest(u32 newpc = 0xffffffff, bool target_in_edx = false);
static u32 scaleblockcycles();
static void recExitExecution();

#ifdef TRACE_BLOCKS
static void pauseAAA()
{
	fprintf(stderr, "\nPaused\n");
	fflush(stdout);
	fflush(stderr);
#ifdef _MSC_VER
	__debugbreak();
#else
	sleep(1);
#endif
}
#endif

#ifdef DUMP_BLOCKS
static ZydisFormatterFunc s_old_print_address;
static ZydisFormatterFunc s_old_print_disp;

#define A(x) ((u64)(x))

static bool Address2CoreSymbol(u64 address, SmallString& buf)
{
	if (address >= A(eeMem->Main) && address < A(eeMem->Scratch))
	{
		buf.append_format("eeMem+0x{:08X}", static_cast<u32>(address - A(eeMem->Main)));
	}
	else if (address >= A(eeMem->Scratch) && address < A(eeMem->ROM))
	{

		buf.append_format("eeScratchpad+0x{:08X}", static_cast<u32>(address - A(eeMem->Scratch)));
	}
	else if (address >= A(&cpuRegs.GPR) && address < A(&cpuRegs.HI))
	{
		const u32 offset = static_cast<u32>(address - A(&cpuRegs)) % 16u;
		if (offset != 0)
		{
			buf.append_format("cpuRegs.GPR.{}+{}", GPR_REG[static_cast<u32>(address - A(&cpuRegs)) / 16u], offset);
		}
		else
		{
			buf.append_format("cpuRegs.GPR.{}", GPR_REG[static_cast<u32>(address - A(&cpuRegs)) / 16u]);
		}
	}
	else if (address >= A(&cpuRegs.HI) && address < A(&cpuRegs.CP0))
	{
		const u32 offset = static_cast<u32>(address - A(&cpuRegs.HI)) % 16u;
		if (offset != 0)
		{
			buf.append_format("cpuRegs.{}+{}", (address >= A(&cpuRegs.LO) ? "LO" : "HI"), offset);
		}
		else
		{
			buf.append_format("cpuRegs.{}", (address >= A(&cpuRegs.LO) ? "LO" : "HI"));
		}
	}
	else if (address == A(&cpuRegs.pc))
	{
		buf.append_format("cpuRegs.pc");
	}
	else if (address == A(&cpuRegs.cycle))
	{
		buf.append_format("cpuRegs.cycle");
	}
	else if (address == A(&cpuRegs.nextEventCycle))
	{
		buf.append_format("cpuRegs.nextEventCycle");
	}
	else if (address >= A(fpuRegs.fpr) && address < A(fpuRegs.fprc))
	{
		buf.append_format("fpuRegs.f{:02}", static_cast<u32>(address - A(fpuRegs.fpr)) / 4u);
	}
	else
	{
		return false;
	}

	return true;
}

static bool Address2VUSymbol(u64 address, SmallString& buf)
{
	if (address >= A(&VU0.VF[0]) && address < A(&VU0.VI[0]))
	{
		const u32 offset = static_cast<u32>(address - A(&VU0.VF[0])) % 16u;
		if (offset != 0)
		{
			buf.append_format("VU0.VF[{:02}]+{}", static_cast<u32>(address - A(&VU0.VF[0])) / 16u, offset);
		}
		else
		{
			buf.append_format("VU0.VF[{:02}]", static_cast<u32>(address - A(&VU0.VF[0])) / 16u);
		}
	}
	else if (address >= A(&VU0.VI[0]) && address < A(&VU0.ACC))
	{
		const u32 offset = static_cast<u32>(address - A(&VU0.VI[0])) % 16u;
		const u32 vi = static_cast<u32>(address - A(&VU0.VI[0])) / 16u;
		if (offset != 0)
		{
			buf.append_format("VU0.{}+{}", COP2_REG_CTL[vi], offset);
		}
		else
		{
			buf.append_format("VU0.{}", COP2_REG_CTL[vi]);
		}
	}
	else if (address >= A(&VU0.ACC) && address < A(&VU0.q))
	{
		const u32 offset = static_cast<u32>(address - A(&VU0.ACC));
		if (offset != 0)
		{
			buf.append_format("VU0.ACC+{}", offset);
		}
		else
		{
			buf.append("VU0.ACC");
		}
	}
	else if (address >= A(&VU0.q) && address < A(&VU0.idx))
	{
		const u32 offset = static_cast<u32>(address - A(&VU0.q)) % 16u;
		const char* reg = (address >= A(&VU0.p)) ? "p" : "q";
		if (offset != 0)
		{
			buf.append_format("VU0.{}+{}", reg, offset);
		}
		else
		{
			buf.append_format("VU0.{}", reg);
		}
	}
	else
	{
		return false;
	}

	return true;
}

#undef A

static bool Address2Symbol(u64 address, SmallString& buf)
{
	if (Address2CoreSymbol(address, buf))
	{
		return true;
	}

	return Address2VUSymbol(address, buf);
}

static ZyanStatus ZydisFormatterPrintDisplacement(const ZydisFormatter* formatter,
	ZydisFormatterBuffer* buffer, ZydisFormatterContext* context)
{
	u64 address = reinterpret_cast<u64>(R5900_TEXTPTR) + context->operand->mem.disp.value;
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
		return ZyanStringAppendFormat(string, "-%s+&%s", "R5900_TEXTPTR", buf.c_str());
	}

	return s_old_print_disp(formatter, buffer, context);
}

static ZyanStatus ZydisFormatterPrintAddressAbsolute(const ZydisFormatter* formatter,
	ZydisFormatterBuffer* buffer, ZydisFormatterContext* context)
{
	ZyanU64 address;
	ZYAN_CHECK(ZydisCalcAbsoluteAddress(context->instruction, context->operand,
		context->runtime_address, &address));

	bool did_print = false;
	SmallString buf;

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

void _eeFlushAllDirty()
{
	_flushXMMregs();
	_flushX86regs();

	// flush constants, do them all at once for slightly better codegen
	_flushConstRegs(false);
}

static void RejectInvalidGPR()
{
	Host::ReportErrorAsync("R5900 Exception", "Invalid EE register index during recompilation.");
	eeRecNeedsReset = true;
	VMManager::SetPaused(true);
	recExitExecution();
}

static PCSX2_FORCE_INLINE void PreloadGPR(int fromgpr, int& x86reg, int& xmmreg)
{
	if (EEINST_XMMUSEDTEST(fromgpr))
	{
		xmmreg = _allocGPRtoXMMreg(fromgpr, MODE_READ);
		return;
	}
	if (EEINST_USEDTEST(fromgpr))
	{
		x86reg = _allocX86reg(X86TYPE_GPR, fromgpr, MODE_READ);
	}
}

void _eeMoveGPRtoR(const xRegister32& to, int fromgpr, bool allow_preload, s16 offset)
{
	if (fromgpr < 0) [[unlikely]]
	{
		RejectInvalidGPR();
		return;
	}
	if (fromgpr >= static_cast<int>(std::size(cpuRegs.GPR.r))) [[unlikely]]
	{
		RejectInvalidGPR();
		return;
	}
	if (fromgpr == 0)
	{
		if (offset)
		{
			xMOV(to, static_cast<u32>(offset));
		}
		else
		{
			xXOR(to, to);
		}
	}
	else if (GPR_IS_CONST1(fromgpr))
	{
		xMOV(to, g_cpuConstRegs[fromgpr].UL[0] + static_cast<u32>(offset));
	}
	else
	{
		int x86reg = _checkX86reg(X86TYPE_GPR, fromgpr, MODE_READ);
		int xmmreg = x86reg < 0 ? _checkXMMreg(XMMTYPE_GPRREG, fromgpr, MODE_READ) : -1;

		if (allow_preload && x86reg < 0 && xmmreg < 0)
		{
			PreloadGPR(fromgpr, x86reg, xmmreg);
		}

		if (x86reg >= 0)
		{
			// A 32-bit LEA wraps the signed displacement at the EE address
			// boundary and clears the upper half before fastmem indexing.
			if (offset)
			{
				xLEA(to, ptr[xAddressReg(x86reg) + offset], true);
			}
			else
			{
				xMOV(to, xRegister32(x86reg));
			}
			return;
		}
		else if (xmmreg >= 0)
		{
			xMOVD(to, xRegisterSSE(xmmreg));
		}
		else
		{
			xMOV(to, ptr[&cpuRegs.GPR.r[fromgpr].UL[0]]);
		}
		if (offset)
		{
			xADD(to, offset);
		}
	}
}

void _eeMoveGPRtoR(const xRegister64& to, int fromgpr, bool allow_preload)
{
	if (fromgpr < 0) [[unlikely]]
	{
		RejectInvalidGPR();
		return;
	}
	if (fromgpr >= static_cast<int>(std::size(cpuRegs.GPR.r))) [[unlikely]]
	{
		RejectInvalidGPR();
		return;
	}
	if (fromgpr == 0)
	{
		xXOR(xRegister32(to), xRegister32(to));
	}
	else if (GPR_IS_CONST1(fromgpr))
	{
		xMOV64(to, static_cast<s64>(g_cpuConstRegs[fromgpr].UD[0]));
	}
	else
	{
		int x86reg = _checkX86reg(X86TYPE_GPR, fromgpr, MODE_READ);
		int xmmreg = x86reg < 0 ? _checkXMMreg(XMMTYPE_GPRREG, fromgpr, MODE_READ) : -1;

		if (allow_preload && x86reg < 0 && xmmreg < 0)
		{
			PreloadGPR(fromgpr, x86reg, xmmreg);
		}

		if (x86reg >= 0)
		{
			xMOV(to, xRegister64(x86reg));
		}
		else if (xmmreg >= 0)
		{
			xMOVD(to, xRegisterSSE(xmmreg));
		}
		else
		{
			xMOV(to, ptr64[&cpuRegs.GPR.r[fromgpr].UD[0]]);
		}
	}
}

void _eeMoveGPRtoM(uptr to, int fromgpr)
{
	if (fromgpr < 0) [[unlikely]]
	{
		RejectInvalidGPR();
		return;
	}
	if (fromgpr >= static_cast<int>(std::size(cpuRegs.GPR.r))) [[unlikely]]
	{
		RejectInvalidGPR();
		return;
	}
	const xIndirect32 destination(static_cast<sptr>(to));
	if (GPR_IS_CONST1(fromgpr))
	{
		xMOV(destination, g_cpuConstRegs[fromgpr].UL[0]);
	}
	else
	{
		int x86reg = _checkX86reg(X86TYPE_GPR, fromgpr, MODE_READ);
		int xmmreg = x86reg < 0 ? _checkXMMreg(XMMTYPE_GPRREG, fromgpr, MODE_READ) : -1;

		if (x86reg < 0 && xmmreg < 0)
		{
			PreloadGPR(fromgpr, x86reg, xmmreg);
		}

		if (x86reg >= 0)
		{
			xMOV(destination, xRegister32(x86reg));
		}
		else if (xmmreg >= 0)
		{
			xMOVSS(destination, xRegisterSSE(xmmreg));
		}
		else
		{
			xMOV(eax, ptr32[&cpuRegs.GPR.r[fromgpr].UL[0]]);
			xMOV(destination, eax);
		}
	}
}

// Use this to call into interpreter functions that require an immediate branchtest
// to be done afterward (anything that throws an exception or enables interrupts, etc).
void recBranchCall(void (*func)())
{
	// In order to make sure a branch test is performed, the nextBranchCycle is set
	// to the current cpu cycle.

	xMOV(rax, ptr64[&cpuRegs.cycle]);
	xMOV(ptr64[&cpuRegs.nextEventCycle], rax);

	recCall(func);
	g_branch = 2;
}

void recCall(void (*func)())
{
	iFlushCall(FLUSH_INTERPRETER);
	xFastCall(reinterpret_cast<void*>(func));
}

// =====================================================================================================
//  R5900 Dispatchers
// =====================================================================================================

static void recRecompile(const u32 startpc);
static void dyna_block_discard(u32 start, u32 sz);
static void dyna_page_reset(u32 start, u32 /*size*/);
static void recError(u32 error);

static const void* DispatcherEvent = nullptr;
static const void* DispatcherReg = nullptr;
static const void* DispatcherWithPC = nullptr;
static const void* JITCompile = nullptr;
static const void* s_lutDispatcher = nullptr;
static const void* EnterRecompiledCode = nullptr;
static const void* DispatchBlockDiscard = nullptr;
static const void* DispatchPageReset = nullptr;
static const void* UnmappedRecLUTPage = nullptr;

static void recEventTest()
{
	cpuEventTest_Shared();

	if (eeRecExitRequested)
	{
		eeRecExitRequested = false;
		recExitExecution();
	}
}

// The address for all cleared blocks.  It recompiles the current pc and then
// dispatches to the recompiled block address.
static const void* DynGen_JITCompile()
{
	pxAssertMsg(DispatcherReg != NULL, "Please compile the DispatcherReg subroutine *before* JITComple.  Thanks.");

	const u8* retval = xGetAlignedCallTarget();

	xFastCall(reinterpret_cast<const void*>(recRecompile), ptr32[&cpuRegs.pc]);

	// C equivalent:
	// u32 addr = cpuRegs.pc;
	// void(**base)() = (void(**)())recLUT[addr >> 16];
	// base[addr >> 2]();
	xMOV(eax, ptr[&cpuRegs.pc]);
	xMOV(edx, eax);
	xSHR(eax, 16);
	xMOV(rcx, ptrNative[xComplexAddress(rcx, recLUT, rax * wordsize)]);
	xJMP(ptrNative[rdx * (wordsize / 4) + rcx]);

	return retval;
}

// called when jumping to variable pc address
static const void* DynGen_DispatcherReg()
{
	const u8* retval = xGetPtr(); // fallthrough target, can't align it!

	// The event path reloads PC because the event handler can change it.
	xMOV(edx, ptr32[&cpuRegs.pc]);
	DispatcherWithPC = xGetPtr();
	xMOV(eax, edx);
	xSHR(eax, 16);
	xMOV(rcx, ptrNative[xComplexAddress(rcx, recLUT, rax * wordsize)]);
	xJMP(ptrNative[rdx * (wordsize / 4) + rcx]);

	return retval;
}

static const void* DynGen_DispatcherEvent()
{
	const u8* retval = xGetPtr();

	xFastCall(reinterpret_cast<const void*>(recEventTest));

	return retval;
}

static const void* DynGen_EnterRecompiledCode()
{
	pxAssertMsg(DispatcherReg, "Dynamically generated dispatchers are required prior to generating EnterRecompiledCode!");

	const u8* retval = xGetAlignedCallTarget();

#ifdef ENABLE_VTUNE
	xScopedStackFrame frame(true, true);
#else
#ifdef _WIN32
	// Shadow space for Win32
	static constexpr u32 stack_size = 32 + 8;
#else
	// Stack still needs to be aligned
	static constexpr u32 stack_size = 8;
#endif

	// We never return through this function, instead we fastjmp() out.
	// So we don't need to worry about preserving callee-saved registers, but we do need to align the stack.
	xSUB(rsp, stack_size);

	if (u8* ptr = xGetTextPtr())
	{
		xLoadFarAddr(RTEXTPTR, ptr);
	}
#endif

	if (CHECK_FASTMEM)
	{
		xMOV(RFASTMEMBASE, ptrNative[&vtlb_private::vtlbdata.fastmem_base]);
	}

	xJMP(DispatcherReg);

	return retval;
}

static const void* DynGen_DispatchBlockDiscard()
{
	const u8* retval = xGetPtr();
	xFastCall(reinterpret_cast<const void*>(dyna_block_discard));
	xJMP(DispatcherReg);
	return retval;
}

static const void* DynGen_DispatchPageReset()
{
	const u8* retval = xGetPtr();
	xFastCall(reinterpret_cast<const void*>(dyna_page_reset));
	xJMP(DispatcherReg);
	return retval;
}

static const void* DynGen_UnmappedRecLUTPage()
{
	const u8* retval = xGetPtr();
	xFastCall(reinterpret_cast<const void*>(recError), 0);
	return retval;
}

static void DynGen_Dispatchers()
{
	const u8* start = xGetAlignedCallTarget();

	// Place the EventTest and DispatcherReg stuff at the top, because they get called the
	// most and stand to benefit from strong alignment and direct referencing.
	DispatcherEvent = DynGen_DispatcherEvent();
	DispatcherReg = DynGen_DispatcherReg();

	JITCompile = DynGen_JITCompile();
	EnterRecompiledCode = DynGen_EnterRecompiledCode();
	DispatchBlockDiscard = DynGen_DispatchBlockDiscard();
	DispatchPageReset = DynGen_DispatchPageReset();
	UnmappedRecLUTPage = DynGen_UnmappedRecLUTPage();

	recBlocks.SetJITCompile(JITCompile);

	Perf::any.Register(Perf::CodeRegion{.data = start, .size = static_cast<u32>(xGetPtr() - start)}, "EE Dispatcher");
}


//////////////////////////////////////////////////////////////////////////////////////////
//

static void recError(u32 error)
{
	switch (error)
	{
		case 0:
			Host::ReportErrorAsync("R5900 Exception", fmt::format("Jump to unmapped recLUT page (PC: 0x{:08x})", cpuRegs.pc));
			break;
		case 1:
			Host::ReportErrorAsync("R5900 Exception", fmt::format("Jump to unaligned address (PC: 0x{:08x})", cpuRegs.pc));
			break;
		default:
			break;
	}

	VMManager::SetPaused(true);
	recExitExecution();
}

static void MapRecompilerPages()
{
	BASEBLOCK* basepos = recLutReserve_RAM.data();
	recRAM = basepos;
	basepos += (Ps2MemSize::ExposedRam / 4);
	recROM = basepos;
	basepos += (Ps2MemSize::Rom / 4);
	recROM1 = basepos;
	basepos += (Ps2MemSize::Rom1 / 4);
	recROM2 = basepos;


	BASEBLOCK* unmapped = recLutUnmapped.data();
	for (u32 i = 0; i < 0x10000; i++)
	{
		recLUT_SetPage(recLUT, hwLUT, unmapped, i, 0, 0);
	}

	for (u32 i = 0; i < Ps2MemSize::ExposedRam / 0x10000; i++)
	{
		recLUT_SetPage(recLUT, hwLUT, recRAM, 0x0000, i, i);
		recLUT_SetPage(recLUT, hwLUT, recRAM, 0x2000, i, i);
		recLUT_SetPage(recLUT, hwLUT, recRAM, 0x3000, i, i);
		recLUT_SetPage(recLUT, hwLUT, recRAM, 0x8000, i, i);
		recLUT_SetPage(recLUT, hwLUT, recRAM, 0xa000, i, i);
		recLUT_SetPage(recLUT, hwLUT, recRAM, 0xb000, i, i);
		recLUT_SetPage(recLUT, hwLUT, recRAM, 0xc000, i, i);
		recLUT_SetPage(recLUT, hwLUT, recRAM, 0xd000, i, i);
	}

	for (u32 i = 0x1fc0; i < 0x2000; i++)
	{
		recLUT_SetPage(recLUT, hwLUT, recROM, 0x0000, i, i - 0x1fc0);
		recLUT_SetPage(recLUT, hwLUT, recROM, 0x8000, i, i - 0x1fc0);
		recLUT_SetPage(recLUT, hwLUT, recROM, 0xa000, i, i - 0x1fc0);
	}

	for (u32 i = 0x1e00; i < 0x1e40; i++)
	{
		recLUT_SetPage(recLUT, hwLUT, recROM1, 0x0000, i, i - 0x1e00);
		recLUT_SetPage(recLUT, hwLUT, recROM1, 0x8000, i, i - 0x1e00);
		recLUT_SetPage(recLUT, hwLUT, recROM1, 0xa000, i, i - 0x1e00);
	}

	for (u32 i = 0x1e40; i < 0x1e80; i++)
	{
		recLUT_SetPage(recLUT, hwLUT, recROM2, 0x0000, i, i - 0x1e40);
		recLUT_SetPage(recLUT, hwLUT, recROM2, 0x8000, i, i - 0x1e40);
		recLUT_SetPage(recLUT, hwLUT, recROM2, 0xa000, i, i - 0x1e40);
	}
}

static void recReserveRAM()
{
	s_lutDispatcher = nullptr;
	const size_t recLutEntries = (Ps2MemSize::ExposedRam + Ps2MemSize::Rom + Ps2MemSize::Rom1 + Ps2MemSize::Rom2) / 4;
	if (recRAMCopy.size() != Ps2MemSize::ExposedRam)
	{
		recRAMCopy.resize(Ps2MemSize::ExposedRam);
	}
	if (recLutReserve_RAM.size() != recLutEntries)
	{
		recLutReserve_RAM.resize(recLutEntries);
	}
	// Unmapped addresses share one lookup page.
	recLutUnmapped.resize(Size64KiB / 4);
	MapRecompilerPages();
}

static void recReserve()
{
	recPtr = SysMemory::GetEERec();
	recPtrEnd = SysMemory::GetEERecEnd() - Size64KiB;
	recReserveRAM();

	pxAssertRel(!s_pInstCache, "InstCache not allocated");
	s_nInstCacheSize = 128;
	s_pInstCache = static_cast<EEINST*>(malloc(sizeof(EEINST) * s_nInstCacheSize));
	if (!s_pInstCache)
	{
		pxFailRel("Failed to allocate R5900 InstCache array");
	}
}

alignas(16) static u16 manual_page[Ps2MemSize::TotalRam >> 12u];
alignas(16) static u8 manual_counter[Ps2MemSize::TotalRam >> 12u];

////////////////////////////////////////////////////
static void recResetRaw()
{
	Console.WriteLn(Color_StrongBlack, "EE/iR5900 Recompiler Reset");

	if (recRAMCopy.size() != Ps2MemSize::ExposedRam)
	{
		recReserveRAM();
	}

	EE::Profiler.Reset();

	xSetTextPtr(R5900_TEXTPTR);
	xSetPtr(SysMemory::GetEERec());
	DynGen_Dispatchers();
	vtlb_DynGenDispatchers();
	recPtr = xGetPtr();

	if (s_lutDispatcher != JITCompile)
	{
		// New backing storage or a relocated dispatcher requires a full initialization.
		for (BASEBLOCK& entry : recLutReserve_RAM)
		{
			entry.SetFnptr(reinterpret_cast<uptr>(JITCompile));
		}
		s_lutDispatcher = JITCompile;
	}
	else
	{
		// Only block starts point at compiled code. recClear already restored removed blocks.
		int i = 0;
		while (const BASEBLOCKEX* block = recBlocks[i++])
		{
			GetEEBlock(block->startpc)->SetFnptr(reinterpret_cast<uptr>(JITCompile));
		}
	}

	for (int i = 0; i < Size64KiB / 4; i++)
	{
		recLutUnmapped.data()[i].SetFnptr(reinterpret_cast<uptr>(UnmappedRecLUTPage));
	}

	maxrecmem = 0;
	s_maxBlockBytes = 0;

	if (s_pInstCache)
	{
		memset(s_pInstCache, 0, sizeof(EEINST) * s_nInstCacheSize);
	}

	// Discarding every block also invalidates its instruction snapshot.
	// Recompilation fills each RAM range before a later block can compare it.
	recBlocks.Reset();
	vtlb_ClearLoadStoreInfo();

	g_branch = 0;
	g_resetEeScalingStats = true;

	memset(manual_page, 0, sizeof(manual_page));
	memset(manual_counter, 0, sizeof(manual_counter));
}

void recShutdown()
{
	recRAMCopy.deallocate();
	recLutReserve_RAM.deallocate();

	recBlocks.Reset();

	recRAM = recROM = recROM1 = recROM2 = nullptr;

	safe_free(s_pInstCache);
	s_nInstCacheSize = 0;

	recPtr = nullptr;
	recPtrEnd = nullptr;
}

void recStep()
{
}

static fastjmp_buf m_SetJmp_StateCheck;

static void recExitExecution()
{
	fastjmp_jmp(&m_SetJmp_StateCheck, 1);
}

static void recSafeExitExecution()
{
	// If we're currently processing events, we can't safely jump out of the recompiler here, because we'll
	// leave things in an inconsistent state. So instead, we flag it for exiting once cpuEventTest() returns.
	// Exiting in the middle of a rec block with the registers unsaved would be a bad idea too..
	eeRecExitRequested = true;

	// Force an event test at the end of this block.
	if (!eeEventTestIsActive)
	{
		// EE is running.
		cpuRegs.nextEventCycle = 0;
	}
	else
	{
		// IOP might be running, so break out if so.
		if (psxRegs.iopCycleEE > 0)
		{
			psxRegs.iopBreak += psxRegs.iopCycleEE; // record the number of cycles the IOP didn't run.
			psxRegs.iopCycleEE = 0;
		}
	}
}

static void recResetEE()
{
	if (eeCpuExecuting)
	{
		// get outta here as soon as we can
		eeRecNeedsReset = true;
		recSafeExitExecution();
		return;
	}

	recResetRaw();
}

static void recCancelInstruction()
{
	pxFailRel("recCancelInstruction() called, this should never happen!");
}

static void recExecute()
{
	// Reset before we try to execute any code, if there's one pending.
	// We need to do this here, because if we reset while we're executing, it sets the "needs reset"
	// flag, which triggers a JIT exit (the fastjmp_set below), and eventually loops back here.
	if (eeRecNeedsReset)
	{
		eeRecNeedsReset = false;
		recResetRaw();
	}

	// setjmp will save the register context and will return 0
	// A call to longjmp will restore the context (included the eip/rip)
	// but will return the longjmp 2nd parameter (here 1)
	if (!fastjmp_set(&m_SetJmp_StateCheck))
	{
		eeCpuExecuting = true;
		// The dispatcher points to generated executable code with this entry signature.
		reinterpret_cast<void (*)()>(const_cast<void*>(EnterRecompiledCode))();

		// Generally unreachable code here ...
	}

	eeCpuExecuting = false;

	EE::Profiler.Print();
}

////////////////////////////////////////////////////
void R5900::Dynarec::OpcodeImpl::recSYSCALL()
{
	EE::Profiler.EmitOp(eeOpcode::SYSCALL);
	if (GPR_IS_CONST1(3))
	{
		// If it's FlushCache or iFlushCache, we can skip it since we don't support cache in the JIT.
		switch (g_cpuConstRegs[3].UC[0])
		{
			case 0x64:
			case 0x68:
			{
				// Emulate the amount of cycles it takes for the exception handlers to run
				// This number was found by using github.com/F0bes/flushcache-cycles
				s_nBlockCycles += 5650;
				return;
			}
			default:
			{
				break;
			}
		}
	}
	recCall(R5900::Interpreter::OpcodeImpl::SYSCALL);
	g_branch = 2; // Indirect branch with event check.
}

////////////////////////////////////////////////////
void R5900::Dynarec::OpcodeImpl::recBREAK()
{
	EE::Profiler.EmitOp(eeOpcode::BREAK);

	recCall(R5900::Interpreter::OpcodeImpl::BREAK);
	g_branch = 2; // Indirect branch with event check.
}

static void VerifyClearedBlocks(u32 addr, u32 end)
{
	// Sorted starts and the longest compiled span bound the overlap window.
	int i = recBlocks.LastIndex(end - 1);
	while (const BASEBLOCKEX* block = recBlocks[i--])
	{
		if (block->startpc >= end)
		{
			break;
		}
		if (block->startpc + s_maxBlockBytes <= addr)
		{
			break;
		}
		if (s_pCurBlock == GetEEBlock(block->startpc))
		{
			continue;
		}
		if (block->startpc >= addr || block->startpc + block->size * 4 > addr) [[unlikely]]
		{
			Console.Error("[EE] Impossible block clearing failure");
			pxFail("[EE] Impossible block clearing failure");
		}
	}
}

static void ClearPhysicalBlocks(u32 addr, u32 end)
{
	int blockidx = recBlocks.LastIndex(end - 1);

	if (blockidx < 0)
	{
		return;
	}
	// LastIndex also returns zero for a range before the first block.
	// No earlier start can overlap if even the longest block falls short.
	const u32 last_start = recBlocks[blockidx]->startpc;
	if (last_start >= end || last_start + s_maxBlockBytes <= addr)
	{
		return;
	}

	int toRemoveLast = blockidx;
	while (const BASEBLOCKEX* pexblock = recBlocks[blockidx])
	{
		u32 const blockstart = pexblock->startpc;
		if (blockstart + s_maxBlockBytes <= addr)
		{
			break;
		}
		u32 const blockend = pexblock->startpc + pexblock->size * 4;
		BASEBLOCK* pblock = GetEEBlock(blockstart);

		// An earlier, longer block may still overlap. Preserve gaps between removals.
		if (pblock != s_pCurBlock && blockend > addr)
		{
			// Only block starts are ever published to the lookup table.
			pblock->SetFnptr(reinterpret_cast<uptr>(JITCompile));
		}
		else
		{
			if (toRemoveLast != blockidx)
			{
				recBlocks.Remove((blockidx + 1), toRemoveLast);
			}
			toRemoveLast = blockidx - 1;
		}
		--blockidx;
	}

	if (toRemoveLast != blockidx)
	{
		recBlocks.Remove((blockidx + 1), toRemoveLast);
	}
	VerifyClearedBlocks(addr, end);
}

// Size is in dwords (4 bytes).
void recClear(u32 addr, u32 size)
{
	if (size == 0)
	{
		return;
	}
	// Unmapped pages share a dispatch page and have no physical RAM alias.
	if (GetEEBlock(addr & 0xffff0000u) == recLutUnmapped.data())
	{
		return;
	}
	addr = HWADDR(addr);
	if (addr >= maxrecmem)
	{
		return;
	}
	const u32 end = addr + std::min(size, (0xffffffffu - addr) / 4u) * 4u;
	ClearPhysicalBlocks(addr, end);
}


static int* s_pCode;


// Branch to a runtime variable target
// EDX is reserved by the allocator. The full register flush writes cached
// values directly and uses only RAX for constants, so EDX reaches dispatch.
void SetBranchReg()
{
	g_branch = 1;

	xMOV(ptr32[&cpuRegs.pc], edx);

	// Test for jump to unaligned, only needed for register branches
	//  since unaligned targets can't be encoded with imm
	xTEST(edx, 3);
	const xForwardJNZ32 unaligned;

	iFlushCall(FLUSH_EVERYTHING);
	iBranchTest(0xffffffffu, true);

	unaligned.SetTarget();
	// The emitter encodes this function address as the call target.
	xFastCall(reinterpret_cast<const void*>(recError), 1);
}

void SetBranchImm(u32 imm)
{
	g_branch = 1;

	pxAssert(imm);

	// end the current block
	iFlushCall(FLUSH_EVERYTHING);
	xMOV(ptr32[&cpuRegs.pc], imm);
	iBranchTest(imm);
}

u8* recBeginThunk()
{
	// if recPtr reached the mem limit reset whole mem
	if (recPtr >= recPtrEnd)
	{
		eeRecNeedsReset = true;
	}

	xSetTextPtr(R5900_TEXTPTR);
	xSetPtr(recPtr);
	recPtr = xGetAlignedCallTarget();

	x86Ptr = recPtr;
	return recPtr;
}

u8* recEndThunk()
{
	u8* block_end = x86Ptr;

	pxAssert(block_end < SysMemory::GetEERecEnd());
	recPtr = block_end;
	return block_end;
}

struct DelaySlotRegisters
{
	u32 rs;
	u32 rt;
	u32 rd;
	u32 opcode_rs;
	u32 opcode_rt;
	u32 opcode_rd;
};

// The active patch lists are fixed for the duration of block compilation.
static bool s_apply_dynamic_patches = false;

static void PrepareInstructionPatches(bool delayslot)
{
	if (!s_apply_dynamic_patches)
		return;

	// A branch may inspect the slot before compiling it, then emit it for
	// both exits. Apply its patterns once and schedule the resulting opcode.
	static bool slot_prepared = false;
	if (delayslot && slot_prepared)
		return;
	slot_prepared = delayslot;

	if (Patch::ApplyDynamicPatches(pc))
	{
		// A match can rewrite any part of the block we scanned, including the delay slot.
		s_nBlockFF = false;
	}
}

static bool DelaySlotWriteConflict(const DelaySlotRegisters& regs, u32 dest)
{
	return dest && (dest == regs.rs || dest == regs.rt || dest == regs.rd);
}

static bool DelaySlotImmediateSafe(u32 opcode, const DelaySlotRegisters& regs, bool allow_loadstore)
{
	switch (opcode)
	{
		case 8: // ADDI
		case 9: // ADDIU
		case 10: // SLTI
		case 11: // SLTIU
		case 12: // ANDIU
		case 13: // ORI
		case 14: // XORI
		case 15: // LUI
		case 24: // DADDI
		case 25: // DADDIU
			return !DelaySlotWriteConflict(regs, regs.opcode_rt);
		case 26: // LDL
		case 27: // LDR
		case 30: // LQ
		case 32: // LB
		case 33: // LH
		case 34: // LWL
		case 35: // LW
		case 36: // LBU
		case 37: // LHU
		case 38: // LWR
		case 39: // LWU
		case 55: // LD
			return allow_loadstore && !DelaySlotWriteConflict(regs, regs.opcode_rt);
		case 31: // SQ
		case 40: // SB
		case 41: // SH
		case 42: // SWL
		case 43: // SW
		case 44: // SDL
		case 45: // SDR
		case 46: // SWR
		case 63: // SD
			// Stores read rt. Sharing the branch operand is safe.
			return allow_loadstore;
		case 49: // LWC1
		case 57: // SWC1
		case 54: // LQC2
		case 62: // SQC2
			// BC0x can observe memory-mapped DMA registers.
			return allow_loadstore;
		default:
			return false;
	}
}

static bool DelaySlotSpecialSafe(u32 funct, const DelaySlotRegisters& regs)
{
	switch (funct)
	{
		case 0: // SLL
		case 2: // SRL
		case 3: // SRA
		case 4: // SLLV
		case 6: // SRLV
		case 7: // SRAV
		case 10: // MOVZ
		case 11: // MOVN
		case 20: // DSLLV
		case 22: // DSRLV
		case 23: // DSRAV
		case 24: // MULT
		case 25: // MULTU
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
		case 44: // DADD
		case 45: // DADDU
		case 46: // DSUB
		case 47: // DSUBU
		case 56: // DSLL
		case 58: // DSRL
		case 59: // DSRA
		case 60: // DSLL32
		case 62: // DSRL32
		case 63: // DSRA32
			return !DelaySlotWriteConflict(regs, regs.opcode_rd);
		case 15: // SYNC
		case 26: // DIV
		case 27: // DIVU
			return true;
		default:
			return false;
	}
}

static bool DelaySlotCop0Safe(u32 operation, const DelaySlotRegisters& regs)
{
	switch (operation)
	{
		case 0: // MFC0
		case 2: // CFC0
			return !DelaySlotWriteConflict(regs, regs.opcode_rt);
		case 4: // MTC0
		case 6: // CTC0
			return true;
		case 16: // TLB
		default:
			return false;
	}
}

static bool DelaySlotCop1Safe(u32 operation, u32 funct, const DelaySlotRegisters& regs)
{
	switch (operation)
	{
		case 0: // MFC1
		case 2: // CFC1
			return !DelaySlotWriteConflict(regs, regs.opcode_rt);
		case 4: // MTC1
			return true;
		case 6: // CTC1
			return regs.opcode_rd != 31; // BC1 reads the old FCR31 condition.
		case 16: // S
			return funct != 48 && funct != 50 && funct != 52 && funct != 54; // C.F, C.EQ, C.LT, C.LE
		case 20: // W
			return true;
		default:
			return false;
	}
}

static bool DelaySlotCop2Safe(u32 operation, const DelaySlotRegisters& regs)
{
	switch (operation)
	{
		case 8: // BC2XX
			return false;
		case 1: // QMFC2
		case 2: // CFC2
			return !DelaySlotWriteConflict(regs, regs.opcode_rt);
		default:
			return true;
	}
}

static bool DelaySlotMmiSafe(u32 funct, const DelaySlotRegisters& regs)
{
	switch (funct)
	{
		case 8: // MMI0
		case 9: // MMI1
		case 10: // MMI2
		case 40: // MMI3
		case 41: // MMI3
		case 52: // PSLLH
		case 54: // PSRLH
		case 55: // LSRAH
		case 60: // PSLLW
		case 62: // PSRLW
		case 63: // PSRAW
			return !DelaySlotWriteConflict(regs, regs.opcode_rd);
		default:
			return false;
	}
}

static bool IsTrappingArithmetic(u32 code)
{
	const u32 op = code >> 26;
	if (op == 0)
	{
		// ADD, SUB, DADD, DSUB. Their unsigned forms wrap.
		const u32 fn = code & 0x3fu;
		return fn == 32 || fn == 34 || fn == 44 || fn == 46;
	}
	return op == 8 || op == 24; // ADDI, DADDI
}

static bool DelaySlotOpcodeSafe(u32 opcode_encoded, const DelaySlotRegisters& regs, bool allow_loadstore)
{
	if (IsTrappingArithmetic(opcode_encoded))
	{
		return false;
	}
	// JALR installs the link before the slot. Reject a possible link
	// source even for stores, divides and transfers to a coprocessor.
	if (regs.rd && (regs.rd == regs.opcode_rs || regs.rd == regs.opcode_rt))
		return false;

	const u32 operation = regs.opcode_rs;
	const u32 funct = opcode_encoded & 0x3Fu;
	switch (opcode_encoded >> 26u)
	{
		case 0: // SPECIAL
			return DelaySlotSpecialSafe(funct, regs);
		case 16: // COP0
			return DelaySlotCop0Safe(operation, regs);
		case 17: // COP1
			return DelaySlotCop1Safe(operation, funct, regs);
		case 18: // COP2
			return DelaySlotCop2Safe(operation, regs);
		case 28: // MMI
			return DelaySlotMmiSafe(funct, regs);
		default:
			return DelaySlotImmediateSafe(opcode_encoded >> 26u, regs, allow_loadstore);
	}
}

bool TrySwapDelaySlot(u32 rs, u32 rt, u32 rd, bool allow_loadstore)
{
#if 1
	if (g_recompilingDelaySlot)
	{
		return false;
	}

	PrepareInstructionPatches(true);
	const u32 opcode_encoded = *static_cast<const u32*>(PSM(pc));
	if (opcode_encoded == 0)
	{
		recompileNextInstruction(true, true);
		return true;
	}

	const DelaySlotRegisters regs{rs, rt, rd, (opcode_encoded >> 21u) & 0x1Fu, (opcode_encoded >> 16u) & 0x1Fu, (opcode_encoded >> 11u) & 0x1Fu};
	if (!DelaySlotOpcodeSafe(opcode_encoded, regs, allow_loadstore))
	{
		return false;
	}

	recompileNextInstruction(true, true);
	return true;
#else
	return false;
#endif
}
void SaveBranchState()
{
	s_savenBlockCycles = s_nBlockCycles;
	memcpy(s_saveConstRegs, g_cpuConstRegs, sizeof(g_cpuConstRegs));
	s_saveHasConstReg = g_cpuHasConstReg;
	s_saveFlushedConstReg = g_cpuFlushedConstReg;
	s_psaveInstInfo = g_pCurInstInfo;

	// The first exit releases all mappings. The alternate path starts
	// with the same scalar and vector registers as the comparison.
	memcpy(s_saveX86regs, x86regs, sizeof(x86regs));
	memcpy(s_saveXMMregs, xmmregs, sizeof(xmmregs));
}

void LoadBranchState()
{
	s_nBlockCycles = s_savenBlockCycles;

	memcpy(g_cpuConstRegs, s_saveConstRegs, sizeof(g_cpuConstRegs));
	g_cpuHasConstReg = s_saveHasConstReg;
	g_cpuFlushedConstReg = s_saveFlushedConstReg;
	g_pCurInstInfo = s_psaveInstInfo;

	memcpy(x86regs, s_saveX86regs, sizeof(x86regs));
	memcpy(xmmregs, s_saveXMMregs, sizeof(xmmregs));
}

static void FreeCallerSavedGpr(u32 flush_flags)
{
	// Free registers that are not saved across function calls (x86-32 ABI):
	for (u32 i = 0; i < iREGCNT_GPR; i++)
	{
		if (!x86regs[i].inuse)
		{
			continue;
		}

		if (xRegisterBase::IsCallerSaved(i) ||
			((flush_flags & static_cast<u32>(FLUSH_FREE_VU0)) && x86regs[i].type == X86TYPE_VIREG) ||
			((flush_flags & static_cast<u32>(FLUSH_FREE_NONTEMP_X86)) && x86regs[i].type != X86TYPE_TEMP) ||
			((flush_flags & static_cast<u32>(FLUSH_FREE_TEMP_X86)) && x86regs[i].type == X86TYPE_TEMP))
		{
			_freeX86reg(static_cast<int>(i));
		}
	}
}

void iFlushCall(int flushtype)
{
	const u32 flush_flags = static_cast<u32>(flushtype);
	FreeCallerSavedGpr(flush_flags);

	for (u32 i = 0; i < iREGCNT_XMM; i++)
	{
		if (!xmmregs[i].inuse)
		{
			continue;
		}

		if (xRegisterSSE::IsCallerSaved(i) ||
			(flush_flags & static_cast<u32>(FLUSH_FREE_XMM)) ||
			((flush_flags & static_cast<u32>(FLUSH_FREE_VU0)) && xmmregs[i].type == XMMTYPE_VFREG))
		{
			_freeXMMreg(static_cast<int>(i));
		}
	}

	// Freeing every mapping already committed its dirty value.
	constexpr u32 free_all_gpr = FLUSH_FREE_NONTEMP_X86 | FLUSH_FREE_TEMP_X86;
	if ((flush_flags & FLUSH_ALL_X86) && (flush_flags & free_all_gpr) != free_all_gpr)
	{
		_flushX86regs();
	}

	if ((flush_flags & FLUSH_FLUSH_XMM) && !(flush_flags & FLUSH_FREE_XMM))
	{
		_flushXMMregs();
	}

	if (flush_flags & static_cast<u32>(FLUSH_CONSTANT_REGS))
	{
		_flushConstRegs(true);
	}

	if ((flush_flags & static_cast<u32>(FLUSH_PC)) && !g_cpuFlushedPC)
	{
		xMOV(ptr32[&cpuRegs.pc], pc);
		g_cpuFlushedPC = true;
	}

	if ((flush_flags & static_cast<u32>(FLUSH_CODE)) && !g_cpuFlushedCode)
	{
		xMOV(ptr32[&cpuRegs.code], cpuRegs.code);
		g_cpuFlushedCode = true;
	}

#if 0
	if ((flushtype == FLUSH_CAUSE) && !g_maySignalException)
	{
		if (g_recompilingDelaySlot)
		{
			xOR(ptr32[&cpuRegs.CP0.n.Cause], 1 << 31); // BD
		}
		g_maySignalException = true;
	}
#endif
}

static u32 scaleblockcycles()
{
	return ScaleEEBlockCycles(s_nBlockCycles, EmuConfig.Speedhacks.EECycleRate).elapsed;
}

u32 scaleblockcycles_clear()
{
	const EEBlockTiming timing = ScaleEEBlockCycles(s_nBlockCycles, EmuConfig.Speedhacks.EECycleRate);
	s_nBlockCycles = timing.remainder;
	return timing.elapsed;
}

// CanFoldRegisterLoop validates a single, directly mapped RAM page before
// the recognizers run. Read instruction bytes without repeating VTLB dispatch.
static u32 ReadLoopInstruction(u32 address)
{
	u32 word;
	std::memcpy(&word, eeMem->Main + address, sizeof(word));
	return word;
}

// Recognize a register-only induction variable. All updates here use
// non-trapping word arithmetic and can change only the low 64 bits.
static u32 CountLoopStride(const u32 start, const u32 end, const u32 counter, bool descending)
{
	bool negated = false;
	u32 delta = 0;
	for (u32 addr = start; addr < end; addr += 4)
	{
		const u32 op = ReadLoopInstruction(addr);
		if (op == 0)
		{
			continue;
		}
		const u32 source = (op >> 21) & 31u;
		const u32 target = (op >> 16) & 31u;
		if ((op >> 26) == 9 && source == counter && target == counter) // ADDIU
		{
			delta += static_cast<u32>(static_cast<s16>(op));
		}
		else if ((op & 0xffe007ffu) == 0x23 && target == counter && ((op >> 11) & 31u) == counter) // SUBU rd, zero, rd
		{
			delta = 0u - delta;
			negated = !negated;
		}
		else
		{
			return 0;
		}
	}
	if (negated)
	{
		return 0;
	}
	return descending ? 0u - delta : delta;
}

static bool HasEEInstrumentation()
{
	return CBreakPoints::HasEEDebugChecks();
}

static bool CanFoldRegisterLoop(const u32 start, const u32 end)
{
#ifdef TRACE_BLOCKS
	return false;
#endif
	const bool enabled = EmuConfig.Speedhacks.WaitLoop && !EmuConfig.Gamefixes.GoemonTlbHack;
	const bool valid_size = end - start >= 8 && end - start <= 64;
	const bool same_page = (start >> 12) == ((end - 1) >> 12);
	const bool ordinary_ram = start < Ps2MemSize::ExposedRam && (start >> 12) != 0x81;
	const bool eligible = enabled && valid_size && same_page && ordinary_ram;
	if (!eligible)
	{
		return false;
	}
	if (PSM(start) != eeMem->Main + start)
	{
		return false;
	}
	const bool dynamic_hooks = EmuConfig.EnablePatches && Patch::HasDynamicPatches();
	if (dynamic_hooks)
	{
		return false;
	}
	// All hook PCs are aligned. Check their range once instead of
	// comparing each opcode against each hook in uninstrumented builds.
	const u32 bytes = end - start;
	const bool boot_hook = EELOAD_START - start < bytes ||
	                       (g_eeloadMain && HWADDR(g_eeloadMain) - start < bytes) ||
	                       (g_eeloadExec && HWADDR(g_eeloadExec) - start < bytes);
	if (boot_hook)
	{
		return false;
	}

	if (HasEEInstrumentation())
	{
		for (u32 addr = start; addr < end; addr += 4)
		{
			if (isBreakpointNeeded(addr) || isMemcheckNeeded(addr))
			{
				return false;
			}
		}
	}
	return mmap_GetRamPageInfo(start) != ProtMode_Manual;
}

static bool IsCountedLoop(const u32 start, const u32 end, bool& reversed, u8& shift)
{
	const u32 compare = ReadLoopInstruction(end - 12);
	const u32 branch = ReadLoopInstruction(end - 8);
	const u32 counter = (compare >> 21) & 31u;
	const u32 rt = (compare >> 16) & 31u;
	// SLT/SLTU use an invariant register bound and write rd. Require a
	// canonical encoding and keep the bound distinct from both outputs.
	const bool reg_compare = (compare & 0xfc0007feu) == 0x2au;
	const u32 flag = reg_compare ? (compare >> 11) & 31u : rt;
	const bool invariant_bound = !reg_compare || (rt != 0 && rt != flag && rt != counter);
	// BNE repeats while below the bound. BEQ repeats while at or above it.
	// An unsigned comparison against zero can never be true.
	const bool descending = (branch >> 26) == 4;
	const u32 opcode = compare >> 26;
	const bool limit_test = (reg_compare || opcode == 10 || opcode == 11) && counter && flag && flag != counter;
	const u32 operands = (branch >> 16) & 0x3ffu;
	const bool comparable = opcode != 11 || static_cast<u16>(compare) != 0;
	const bool branches_back = (descending || (branch >> 26) == 5) && (operands == (flag << 5) || operands == flag) &&
	                           end - 4 + static_cast<u32>(static_cast<s16>(branch) * 4) == start;
	const bool valid_tail = invariant_bound && comparable && limit_test && branches_back && ReadLoopInstruction(end - 4) == 0;
	if (!valid_tail)
	{
		return false;
	}
	reversed = false;
	shift = 0;
	const u32 stride = CountLoopStride(start, end - 12, counter, descending);
	if (stride == 1)
	{
		return true;
	}
	if (reg_compare)
	{
		// SLT flag, bound, counter reverses the comparison direction.
		reversed = CountLoopStride(start, end - 12, rt, !descending) == 1;
		return reversed;
	}
	if (!std::has_single_bit(stride))
	{
		return false;
	}
	if (stride > 0x8000u)
	{
		return false;
	}
	// SLTI has ample signed headroom around its 16-bit bound.
	// SLTIU can skip the entire exit interval at the unsigned seam.
	const u32 bound = static_cast<u32>(static_cast<s16>(compare));
	const u32 exit_width = descending ? bound : 0u - bound;
	shift = static_cast<u8>(std::countr_zero(stride));
	return opcode != 11 || exit_width >= stride;
}

static u32 s_loopPrefixCycles;

// RCX holds the iteration count. Keep the product wide for long loops.
static void EmitLoopCycles(const xRegister64& result, const u32 cycles)
{
	// One or two address scales cover the common short loops. Use a
	// wide multiply for larger costs instead of chaining dependent LEAs.
	pxAssert(cycles && cycles <= 64);
	if (cycles > 16 || std::popcount(cycles) > 2)
	{
		xMUL(rdx, rcx, static_cast<s32>(cycles));
		xADD(rdx, rax);
		if (result != rdx)
		{
			xMOV(result, rdx);
		}
		return;
	}
	if (cycles == 16)
	{
		xLEA(rdx, ptrNative[rcx * 8 + rax]);
		xLEA(result, ptrNative[rcx * 8 + rdx]);
		return;
	}
	if (std::has_single_bit(cycles))
	{
		xLEA(result, ptrNative[rcx * static_cast<int>(cycles) + rax]);
		return;
	}

	// The remaining costs split into two encodable powers of two.
	const u32 low = cycles & (0u - cycles);
	xLEA(rdx, ptrNative[rcx * static_cast<int>(cycles - low) + rax]);
	xLEA(result, ptrNative[rcx * static_cast<int>(low) + rdx]);
}

// Only ordinary, naturally aligned scalar loads can poll the channel.
// Merge loads depend on the prior destination and are not interchangeable.
static u32 DmaPollLoadBits(u32 load)
{
	switch (load >> 26)
	{
		case 32: // LB
		case 36: // LBU
			return 8;
		case 33: // LH
		case 37: // LHU
			return 16;
		case 35: // LW
		case 39: // LWU
			return 32;
		case 55: // LD
			return 64;
		default:
			return 0;
	}
}

// Every input carried into the next iteration must remain unchanged.
static bool IsDmaPoll(const u32 start, const u32 end, const u32 load)
{
	const u32 base = (load >> 21) & 31u;
	const u32 value = (load >> 16) & 31u;
	const bool valid_load = base != value && value != 0;
	if (!valid_load)
	{
		return false;
	}
	// The first iteration has already run. Every later result must be
	// derived solely from the same channel value and invariant operands.
	u32 result = value;
	u32 written = 1u << value;
	u32 live_in = 1u << base;
	for (u32 cursor = start + 4; cursor < end - 8; cursor += 4)
	{
		const u32 op = ReadLoopInstruction(cursor);
		if (!op)
		{
			continue;
		}
		const u32 rs = (op >> 21) & 31u;
		const u32 rt = (op >> 16) & 31u;
		const u32 fn = op & 63u;
		const bool special = (op >> 26) == 0;
		const bool shift = (op >> 21) == 0 && rt == result &&
		                   (fn == 0 || fn == 2 || fn == 3 || fn == 56 || fn == 58 || fn == 59 || fn == 60 || fn >= 62);
		// ADDIU, SLTI, SLTIU, ANDI, ORI, XORI and DADDIU cannot trap.
		const u32 opcode = op >> 26;
		const bool immediate = rs == result && (opcode - 9u <= 5u || opcode == 25);
		// AND/OR/XOR/NOR and SLT(U) can use a mask or bound held in a GPR.
		// An input read before its first definition must survive the back edge.
		const bool logical = special && !(op & 0x7c0u) && (fn - 36u <= 3u || fn == 42 || fn == 43) &&
		                     (rs == result || rt == result);
		if (logical)
		{
			live_in |= ((1u << rs) | (1u << rt)) & ~written;
		}
		const u32 target = special ? (op >> 11) & 31u : rt;
		const bool invariant = (shift || immediate || logical) && target && !(live_in & (1u << target));
		if (!invariant)
		{
			return false;
		}
		written |= 1u << target;
		result = target;
	}

	const u32 branch = ReadLoopInstruction(end - 8);
	const u32 lhs = (branch >> 21) & 31u;
	const u32 rhs = (branch >> 16) & 31u;
	const u32 kind = branch >> 26;
	const u32 compare = lhs == result ? rhs : lhs;
	const bool equality = (kind == 4 || kind == 5) && (lhs == result || rhs == result);
	const bool sign_test = lhs == result && (((kind == 6 || kind == 7) && !rhs) || (kind == 1 && rhs <= 1));
	const bool polls_result = equality || sign_test;
	if (!polls_result)
	{
		return false;
	}
	const u32 delay = ReadLoopInstruction(end - 4);
	const u32 dest = (delay >> 16) & 31u;
	const u32 source = (delay >> 21) & 31u;
	const bool constant = (delay >> 21) == (15u << 5); // LUI
	const bool ram_load = DmaPollLoadBits(delay) != 0;
	const bool reload = ram_load && source != dest && !(written & (1u << source));
	// A nonzero comparison register is invariant or refreshed by the
	// load chain. The delay slot must not change it after the first test.
	const bool clobber = equality && dest == compare;
	const bool safe_delay = delay == 0 || ((constant || reload) && !clobber && !((written | live_in) & (1u << dest)));
	return safe_delay && end - 4 + static_cast<u32>(static_cast<s16>(branch) * 4) == start;
}

// Input is a positive distance to the next event. Count complete
// iterations strictly before that event, keeping RCX as the trip count.
static void EmitIterationsBeforeEvent(u32 cycles)
{
	xDEC(rcx);
	if (std::has_single_bit(cycles))
	{
		if (cycles > 1)
		{
			xSHR(rcx, static_cast<u8>(std::countr_zero(cycles)));
		}
		return;
	}

	// For n < 2^26 and d <= 64, rounding 2^32/d up adds less
	// than 1/64 to n/d. The quotient cannot cross an integer boundary.
	// Cap unusually long horizons and revisit the branch if necessary.
	pxAssert(cycles >= 3 && cycles <= 64);
	constexpr u32 max_distance = (1u << 26) - 1u;
	const s32 reciprocal = static_cast<s32>(((1ull << 32) + cycles - 1u) / cycles);
	xMOV(edx, max_distance);
	xCMP(rcx, rdx);
	xCMOVA(rcx, rdx);
	xMUL(rcx, rcx, reciprocal);
	xSHR(rcx, 32);
}

static void EmitPollAdvance(const u32 cycles)
{
	// DMA state changes at event processing. Charge the exact number of
	// whole iterations needed to reach the first event, including overshoot.
	xMOV(rcx, ptr64[&cpuRegs.nextEventCycle]);
	xSUB(rcx, rax);
	xForwardJLE32 due;
	if (std::has_single_bit(cycles))
	{
		if (cycles > 1)
		{
			xADD(rcx, static_cast<s32>(cycles - 1));
			xAND(rcx, -static_cast<s32>(cycles));
		}
		xADD(rax, rcx);
	}
	else
	{
		EmitIterationsBeforeEvent(cycles);
		xINC(rcx);
		EmitLoopCycles(rax, cycles);
	}
	due.SetTarget();
}

// The first delay slot has already executed. Only repeat a load implicitly
// when its aligned address translates into ordinary EE RAM. Device reads,
// aliases outside exposed RAM and page-crossing accesses take the slow path.
static void EmitPollWithReload(const u32 delay, const u32 cycles)
{
	const u32 bytes = DmaPollLoadBits(delay) / 8u;
	const u32 source = (delay >> 21) & 31u;
	xMOV(ecx, ptr32[&cpuRegs.GPR.r[source].UL[0]]);
	xADD(ecx, static_cast<s16>(delay));
	xTEST(ecx, bytes - 1u);
	xForwardJNZ32 unaligned;
	xMOV(edx, ecx);
	xSHR(edx, vtlb_private::VTLB_PAGE_BITS);
	xMOV64(r8, reinterpret_cast<sptr>(vtlb_private::vtlbdata.vmap));
	xADD(rcx, ptr64[rdx * 8 + r8]);
	xMOV64(rdx, reinterpret_cast<sptr>(eeMem->Main));
	xSUB(rcx, rdx);
	xCMP(rcx, Ps2MemSize::ExposedRam - bytes);
	xForwardJA32 outside_ram;
	EmitPollAdvance(cycles);
	outside_ram.SetTarget();
	unaligned.SetTarget();
}

static void EmitDmaPoll(const u32 start, const u32 cycles)
{
	u32 address = 0;
	if (!vtlb_IsFaultingPC(start, &address))
	{
		return;
	}
	const u32 load = ReadLoopInstruction(start);
	const u32 bits = DmaPollLoadBits(load);
	if (!bits || !IsPlainDmaChannelRead(address, bits))
	{
		return;
	}
	if (!IsDmaPoll(start, s_nEndBlock, load))
	{
		return;
	}

	// A fault is only a hint. Recheck the base and page mapping at each
	// taken branch. The ordinary block has already performed the first read.
	const u32 base = (load >> 21) & 31u;
	const u32 expected = address - static_cast<u32>(static_cast<s16>(load));
	xCMP(ptr32[&cpuRegs.GPR.r[base].UL[0]], expected);
	xForwardJNZ32 different_address;
	const vtlb_private::VTLBVirtual* entry = &vtlb_private::vtlbdata.vmap[address >> vtlb_private::VTLB_PAGE_BITS];
	xMOV64(rcx, reinterpret_cast<sptr>(entry));
	xMOV64(rdx, std::bit_cast<s64>(entry->raw()));
	xCMP(ptr64[rcx], rdx);
	xForwardJNZ32 remapped;

	const u32 delay = ReadLoopInstruction(s_nEndBlock - 4);
	if (DmaPollLoadBits(delay))
	{
		EmitPollWithReload(delay, cycles);
	}
	else
	{
		EmitPollAdvance(cycles);
	}
	remapped.SetTarget();
	different_address.SetTarget();
}

// A net ADDIU step with optional NOPs. Only plain BNE can step
// in the delay slot because likely branches annul it on loop exit.
struct RegisterCountLoop
{
	u32 counter = 0;
	u32 limit = 0;
	bool descending = false;
	bool delay_step = false;
	s32 terminal = 0;
	u8 step_shift = 0;
	bool reversed = false;
	u32 odd_step = 1;
	bool round_distance = false;
};

// After the first taken signed branch, ADDIU has already sign-extended
// the counter. A step toward the first failing value cannot wrap.
static RegisterCountLoop SignedCountLoop(u32 branch, u32 reg, bool descending)
{
	const u32 opcode = branch >> 26;
	const u32 rt = (branch >> 16) & 31u;
	if (opcode == 1 && rt < 2) // BLTZ and BGEZ without link or annulment.
	{
		const bool nonnegative = (rt & 1u) != 0;
		if (descending == nonnegative)
		{
			return {reg, 0, descending, false, nonnegative ? -1 : 0};
		}
	}
	if (rt == 0 && opcode == 7 && descending) // BGTZ
	{
		return {reg, 0, true};
	}
	if (rt == 0 && opcode == 6 && !descending) // BLEZ
	{
		return {reg, 0, false, false, 1};
	}
	return {};
}

static RegisterCountLoop StridedCountLoop(RegisterCountLoop loop, s32 step)
{
	if (!step || loop.delay_step)
	{
		return {};
	}
	const u32 stride = static_cast<u32>(step < 0 ? -step : step);
	loop.step_shift = static_cast<u8>(std::countr_zero(stride));
	loop.odd_step = stride >> loop.step_shift;
	return loop;
}

static RegisterCountLoop FinishCountLoop(RegisterCountLoop loop, u32 branch, s32 step)
{
	const bool plain_bne = (branch >> 26) == 5;
	if (plain_bne)
	{
		return (step == 1 || step == -1) ? loop : StridedCountLoop(loop, step);
	}
	const u32 stride = static_cast<u32>(step < 0 ? -step : step);
	if (!std::has_single_bit(stride))
	{
		return {};
	}
	loop = SignedCountLoop(branch, loop.counter, loop.descending);
	loop.step_shift = static_cast<u8>(std::countr_zero(stride));
	loop.round_distance = stride > 1;
	return loop;
}

static RegisterCountLoop DetectRegisterCountLoop(u32 start, u32 end)
{
	const u32 count = (end - start) / 4;
	const u32 branch = ReadLoopInstruction(end - 8);
	const bool plain_bne = (branch >> 26) == 5;
	if (!plain_bne && ReadLoopInstruction(end - 4) != 0)
	{
		return {};
	}
	if (end - 4 + static_cast<u32>(static_cast<s16>(branch) * 4) != start)
	{
		return {};
	}
	const u32 left = (branch >> 21) & 31u;
	const u32 right = plain_bne ? ((branch >> 16) & 31u) : 0;
	if (left == right)
	{
		return {};
	}
	RegisterCountLoop loop;
	s32 step = 0;
	for (u32 i = 0; i < count; i++)
	{
		if (i == count - 2)
		{
			continue;
		}
		const u32 op = ReadLoopInstruction(start + i * 4u);
		if (!op)
		{
			continue;
		}
		const u32 reg = (op >> 21) & 31u;
		const s16 delta = static_cast<s16>(op);
		const bool in_place = reg != 0 && reg == ((op >> 16) & 31u);
		// A sequence of ADDIU updates to the same word is one modular
		// addition. Never combine a pre-branch update with a delay step.
		const bool delay = i == count - 1;
		const bool same_counter = !loop.counter || (loop.counter == reg && !delay);
		const bool induction = (op >> 26) == 9 && in_place && same_counter && (reg == left || reg == right);
		if (!induction)
		{
			return {};
		}
		step += delta;
		loop = {reg, reg == left ? right : left, step < 0, delay};
	}
	return FinishCountLoop(loop, branch, step);
}

// RCX holds whole iterations, including the final overshooting step.
static void EmitCounterChange(const RegisterCountLoop& loop)
{
	const u32 counter = loop.counter;
	if (loop.odd_step != 1)
	{
		const s32 stride = static_cast<s32>(loop.odd_step << loop.step_shift);
		xMUL(ecx, ecx, loop.descending ? -stride : stride);
	}
	else
	{
		if (loop.step_shift)
		{
			xSHL(ecx, loop.step_shift);
		}
		if (loop.descending)
		{
			xNEG(ecx);
		}
	}
	xADD(ecx, ptr32[&cpuRegs.GPR.r[counter].UL[0]]);
	xMOVSX(rcx, ecx);
	xMOV(ptr64[&cpuRegs.GPR.r[counter].UD[0]], rcx);
}

static void EmitCounterFinal(const RegisterCountLoop& loop, u32 flag, s32 limit)
{
	const u32 counter = loop.counter;
	if (loop.round_distance)
	{
		EmitCounterChange(loop);
		if (flag)
		{
			xMOV(ptr64[&cpuRegs.GPR.r[flag].UD[0]], static_cast<s32>(loop.descending));
		}
		return;
	}
	if (flag)
	{
		if (loop.limit)
		{
			xMOV(ecx, ptr32[&cpuRegs.GPR.r[loop.limit].UL[0]]);
			if (loop.descending != loop.reversed)
			{
				xADD(ecx, loop.descending ? -1 : 1);
			}
		}
		else
		{
			xMOV(ecx, limit);
		}
		xMOVSX(rcx, ecx);
		xMOV(ptr64[&cpuRegs.GPR.r[counter].UD[0]], rcx);
		xMOV(ecx, loop.descending != loop.reversed ? 1 : 0);
		xMOV(ptr64[&cpuRegs.GPR.r[flag].UD[0]], rcx);
	}
	else
	{
		if (loop.limit)
		{
			xMOV(rcx, ptr64[&cpuRegs.GPR.r[loop.limit].UD[0]]);
		}
		else if (loop.terminal)
		{
			xMOV(ecx, loop.terminal);
			xMOVSX(rcx, ecx);
		}
		else
		{
			xXOR(ecx, ecx);
		}
		if (loop.delay_step)
		{
			xADD(ecx, loop.descending ? -1 : 1);
			xMOVSX(rcx, ecx);
		}
		xMOV(ptr64[&cpuRegs.GPR.r[counter].UD[0]], rcx);
	}
}

static void EmitCountedDistance(const RegisterCountLoop& loop, u32 cycles, u32 flag, s32 limit)
{
	if (loop.delay_step)
	{
		// BNE tested the previous value. The final, untaken branch also
		// executes ADDIU. Include that step even for a 2^32 iteration loop.
		xINC(rcx);
	}
	EmitLoopCycles(rdx, cycles);
	xCMP(rdx, ptr64[&cpuRegs.nextEventCycle]);
	xForwardJNS32 crosses_event;
	xMOV(ptr64[&cpuRegs.cycle], rdx);
	EmitCounterFinal(loop, flag, limit);
	xMOV(ptr32[&cpuRegs.pc], s_nEndBlock);
	recBlocks.Link(HWADDR(s_nEndBlock), xJcc32());

	// Stop strictly before the event. Leave the iteration that reaches it to
	// the original branch so the interrupt observes the correct flag and PC.
	crosses_event.SetTarget();
	xMOV(rcx, ptr64[&cpuRegs.nextEventCycle]);
	xSUB(rcx, rax);
	xCMP(rcx, static_cast<s32>(cycles));
	xForwardJLE32 normal;
	EmitIterationsBeforeEvent(cycles);
	EmitLoopCycles(rax, cycles);
	EmitCounterChange(loop);
	normal.SetTarget();
}

// After removing powers of two, the stride is invertible modulo the
// remaining counter width. Each Newton step doubles the correct bits.
// This runs at compile time for the guest block, never per iteration.
static void EmitOddStrideDistance(const RegisterCountLoop& loop)
{
	if (loop.odd_step == 1)
	{
		return;
	}

	u32 inverse = 1;
	for (unsigned bits = 1; bits < 32; bits *= 2)
	{
		inverse *= 2u - loop.odd_step * inverse;
	}

	xMUL(ecx, ecx, std::bit_cast<s32>(inverse));
	if (loop.step_shift)
	{
		xAND(ecx, 0xffffffffu >> loop.step_shift);
	}
}

// RAX holds the cycle after the taken branch and ECX the limit word.
// A taken branch guarantees at least one more iteration.
static void EmitCountedAdvance(const RegisterCountLoop& loop, u32 cycles, u32 flag, s32 limit)
{
	const u32 counter = loop.counter;
	xSUB(ecx, ptr32[&cpuRegs.GPR.r[counter].UL[0]]);
	if (loop.descending)
	{
		xNEG(ecx);
	}
	if (loop.round_distance)
	{
		// The taken branch proves a positive distance. Round up without
		// overflowing a near-2^32 unsigned distance.
		xDEC(ecx);
		xSHR(ecx, loop.step_shift);
		xINC(ecx);
		EmitCountedDistance(loop, cycles, flag, limit);
		return;
	}
	if (loop.step_shift)
	{
		// ADDIU wraps in 32 bits. The low bits below the stride's
		// lowest set bit cannot change, even after wrapping.
		xTEST(ecx, (1u << loop.step_shift) - 1u);
		xForwardJNZ32 unreachable;
		xSHR(ecx, loop.step_shift);
		EmitOddStrideDistance(loop);
		EmitCountedDistance(loop, cycles, flag, limit);
		unreachable.SetTarget();
		return;
	}
	EmitOddStrideDistance(loop);
	EmitCountedDistance(loop, cycles, flag, limit);
}

static void EmitRegisterComparison(const u32 compare, bool branch_on_zero, bool reversed, u32 cycles)
{
	const u32 lhs = (compare >> 21) & 31u;
	const u32 rhs = (compare >> 16) & 31u;
	const u32 flag = (compare >> 11) & 31u;
	const u32 bound = reversed ? lhs : rhs;
	const bool descending = branch_on_zero != reversed;
	const RegisterCountLoop loop{reversed ? rhs : lhs, bound, descending, false, 0, 0, reversed};

	// ADDIU sign-extends its result. A wider bound needs the original loop.
	xMOV(ecx, ptr32[&cpuRegs.GPR.r[bound].UL[0]]);
	xMOVSX(rdx, ecx);
	xCMP(rdx, ptr64[&cpuRegs.GPR.r[bound].UD[0]]);
	xForwardJNZ32 non_word;
	if (branch_on_zero)
	{
		// BEQ exits one step beyond the bound. Guard the end of the
		// signed or unsigned word range before looking for that step.
		const s32 lowest = (compare & 1u) ? 0 : INT32_MIN;
		const s32 highest = (compare & 1u) ? -1 : INT32_MAX;
		xCMP(ecx, descending ? lowest : highest);
		xForwardJE32 no_exit;
		xADD(ecx, descending ? -1 : 1);
		EmitCountedAdvance(loop, cycles, flag, 0);
		no_exit.SetTarget();
	}
	else
	{
		EmitCountedAdvance(loop, cycles, flag, 0);
	}
	non_word.SetTarget();
}

static void EmitComparisonLoop(bool reversed, u8 shift, u32 cycles)
{
	// SLTI and SLTIU both sign extend their immediate.
	const u32 compare = ReadLoopInstruction(s_nEndBlock - 12);
	const bool descending = (ReadLoopInstruction(s_nEndBlock - 8) >> 26) == 4;
	if ((compare >> 26) == 0)
	{
		EmitRegisterComparison(compare, descending, reversed, cycles);
		return;
	}
	const s32 terminal = static_cast<s16>(compare) - static_cast<s32>(descending);
	xMOV(ecx, terminal);
	RegisterCountLoop immediate{(compare >> 21) & 31u, 0, descending};
	immediate.step_shift = shift;
	immediate.round_distance = shift != 0;
	EmitCountedAdvance(immediate, cycles, (compare >> 16) & 31u, terminal);
}

static void EmitCountedLoopExit(const u32 start, const u32 cycles)
{
	const bool back_edge = start == s_pCurBlockEx->startpc && start == s_branchTo;
	const bool valid_scale = cycles > 0 && cycles <= 64;
	const bool eligible = back_edge && valid_scale && CanFoldRegisterLoop(start, s_nEndBlock);
	if (!eligible)
	{
		return;
	}
	bool reversed = false;
	u8 shift = 0;
	const bool has_compare = s_nEndBlock - start >= 16 && IsCountedLoop(start, s_nEndBlock, reversed, shift);
	if (has_compare)
	{
		EmitComparisonLoop(reversed, shift, cycles);
		return;
	}

	const RegisterCountLoop loop = DetectRegisterCountLoop(start, s_nEndBlock);
	if (!loop.counter)
	{
		if (s_nEndBlock - start >= 12)
		{
			EmitDmaPoll(start, cycles);
		}
		return;
	}
	if (!loop.limit)
	{
		if (loop.terminal)
		{
			xMOV(ecx, loop.terminal);
		}
		else
		{
			xXOR(ecx, ecx);
		}
		EmitCountedAdvance(loop, cycles, 0, 0);
		return;
	}
	// ADDIU produces a sign-extended word but BNE compares 64 bits.
	// A non-word limit can never be reached, so keep the original loop.
	xMOV(ecx, ptr32[&cpuRegs.GPR.r[loop.limit].UL[0]]);
	xMOVSX(rdx, ecx);
	xCMP(rdx, ptr64[&cpuRegs.GPR.r[loop.limit].UD[0]]);
	xForwardJNZ32 non_word;
	EmitCountedAdvance(loop, cycles, 0, 0);
	non_word.SetTarget();
}

// Generates dynarec code for Event tests followed by a block dispatch (branch).
// Parameters:
//   newpc - address to jump to at the end of the block.  If newpc == 0xffffffff then
//   the jump is assumed to be to a register (dynamic).  For any other value the
//   jump is assumed to be static, in which case the block will be "hardlinked" after
//   the first time it's dispatched.
//
//   noDispatch - When set true, then jump to Dispatcher.  Used by the recs
//   for blocks which perform exception checks without branching (it's enabled by
//   setting "g_branch = 2";
static void iBranchTest(u32 newpc, bool target_in_edx)
{
	// Only interpreter exits need to fetch the target back from memory.
	if (newpc == 0xffffffffu && !target_in_edx)
	{
		xMOV(edx, ptr32[&cpuRegs.pc]);
	}
	xMOV(rax, ptr64[&cpuRegs.cycle]);
	const u32 cycles = s_loopPrefixCycles + scaleblockcycles();
	if (cycles == 1)
	{
		xINC(rax);
	}
	else
	{
		xADD(rax, static_cast<s32>(cycles));
	}

	if (EmuConfig.Speedhacks.WaitLoop && s_nBlockFF && newpc == s_branchTo)
	{
		// Advance idle loops to the event without storing an intermediate cycle.
		xMOV(rcx, ptr64[&cpuRegs.nextEventCycle]);
		xCMP(rcx, rax);
		xCMOVS(rcx, rax);
		xMOV(ptr64[&cpuRegs.cycle], rcx);
	}
	else
	{
		if (newpc != 0xffffffffu)
		{
			EmitCountedLoopExit(newpc, cycles);
		}
		xMOV(ptr64[&cpuRegs.cycle], rax);
		xCMP(rax, ptr64[&cpuRegs.nextEventCycle]);
		if (newpc == 0xffffffff)
		{
			xJS(DispatcherWithPC);
		}
		else
		{
			recBlocks.Link(HWADDR(newpc), xJcc32(Jcc_Signed));
		}
	}

	xJMP(const_cast<void*>(DispatcherEvent));
}

static int cop2SpecialFlags(u32 code)
{
	switch (code >> 6u & 0x1fu)
	{
		case 4: // ITOF*
		case 5: // FTOI*
		case 12: // MOVE MR32
		case 13: // LQI SQI LQD SQD
		case 15: // MTIR MFIR ILWR ISWR
		case 16: // RNEXT RGET RINIT RXOR
			return 0;
		case 7: // MULAq, ABS, MULAi, CLIP
			if ((code & 3u) == 1)
			{ // ABS
				return 0;
			}
			if ((code & 3u) == 3)
			{ // CLIP
				return 4;
			}
			return 3;
		case 10: // ADDA, MADDA, MULA, reserved
		case 11: // SUBA, MSUBA, OPMULA, NOP
			if ((code & 3u) == 3)
			{ // Reserved or NOP
				return 0;
			}
			return 3;
		case 14: // DIV, SQRT, RSQRT, WAITQ
			if ((code & 3u) == 3)
			{ // WAITQ
				return 0;
			}
			return 1; // but different timing, ugh
		default:
			break;
	}
	return 3;
}

// opcode 'code' modifies:
// 1: status
// 2: MAC
// 4: clip
int cop2flags(u32 code)
{
	if (code >> 26u != 022)
	{
		return 0; // not COP2
	}
	if ((code >> 25u & 1u) == 0)
	{
		return 0; // a branch or transfer instruction
	}

	switch (code >> 2u & 15u)
	{
		case 15:
			return cop2SpecialFlags(code);
		case 4: // MAXbc
		case 5: // MINbc
		case 12: // IADD, ISUB, IADDI
		case 13: // IAND, IOR
		case 14: // VCALLMS, VCALLMSR
			return 0;
		case 7:
			if ((code & 1u) == 1)
			{ // MAXi, MINIi
				return 0;
			}
			return 3;
		case 10: // MAX
		case 11: // MINI
			if ((code & 3u) == 3)
			{
				return 0;
			}
			return 3;
		default:
			break;
	}
	return 3;
}

int COP2DivUnitTimings(u32 code)
{
	// Note: Cycles are off by 1 since the check ignores the actual op, so they are off by 1
	switch (code & 0x3FFu)
	{
		case 0x3BC: // DIV
		case 0x3BD: // SQRT
			return 6;
		case 0x3BE: // RSQRT
			return 12;
		default:
			return 0; // Used mainly for WAITQ
	}
}

bool COP2IsQOP(u32 code)
{
	if (MIPS_Opcode != 022)
	{ // Not COP2 operation
		return false;
	}

	if ((code & 0x3fu) == 0x20)
	{ // VADDq
		return true;
	}
	if ((code & 0x3fu) == 0x21)
	{ // VMADDq
		return true;
	}
	if ((code & 0x3fu) == 0x24)
	{ // VSUBq
		return true;
	}
	if ((code & 0x3fu) == 0x25)
	{ // VMSUBq
		return true;
	}
	if ((code & 0x3fu) == 0x1C)
	{ // VMULq
		return true;
	}
	if ((code & 0x7FFu) == 0x1FC)
	{ // VMULAq
		return true;
	}
	if ((code & 0x7FFu) == 0x23C)
	{ // VADDAq
		return true;
	}
	if ((code & 0x7FFu) == 0x23D)
	{ // VMADDAq
		return true;
	}
	if ((code & 0x7FFu) == 0x27C)
	{ // VSUBAq
		return true;
	}
	if ((code & 0x7FFu) == 0x27D)
	{ // VMSUBAq
		return true;
	}

	return false;
}


void dynarecCheckBreakpoint()
{
	u32 const pc = cpuRegs.pc;
	if (CBreakPoints::CheckSkipFirst(BREAKPOINT_EE, pc) != 0)
	{
		CBreakPoints::ClearSkipFirst(BREAKPOINT_EE);
		return;
	}

	const u32 bpFlags = static_cast<u32>(isBreakpointNeeded(pc));
	bool hit = false;
	//check breakpoint at current pc
	if (bpFlags & 1u)
	{
		const BreakPointCond* cond = CBreakPoints::GetBreakPointCondition(BREAKPOINT_EE, pc);
		if (cond == nullptr || cond->Evaluate())
		{
			if (CBreakPoints::HandleBreakpointHit(BREAKPOINT_EE, pc))
			{
				hit = true;
			}
		}
	}
	//check breakpoint in delay slot
	if (bpFlags & 2u)
	{
		const BreakPointCond* cond = CBreakPoints::GetBreakPointCondition(BREAKPOINT_EE, pc + 4);
		if (cond == nullptr || cond->Evaluate())
		{
			if (CBreakPoints::HandleBreakpointHit(BREAKPOINT_EE, pc + 4))
			{
				hit = true;
			}
		}
	}

	if (!hit)
	{
		return;
	}

	CBreakPoints::SetBreakpointTriggered(true, BREAKPOINT_EE);
	VMManager::SetPaused(true);
	recExitExecution();
}

void dynarecMemcheck(size_t i)
{
	if (CBreakPoints::CheckSkipFirst(BREAKPOINT_EE, pc) != 0)
	{
		CBreakPoints::ClearSkipFirst(BREAKPOINT_EE);
		return;
	}

	const MemCheck mc = CBreakPoints::GetMemChecks(BREAKPOINT_EE)[i];

	if (mc.hasCond)
	{
		if (!mc.cond.Evaluate())
		{
			return;
		}
	}

	if (!CBreakPoints::HandleMemCheckHit(BREAKPOINT_EE, mc.start, mc.end))
	{
		return;
	}

	CBreakPoints::SetBreakpointTriggered(true, BREAKPOINT_EE);
	VMManager::SetPaused(true);
	recExitExecution();
}

static bool SkipMemcheck(const MemCheck& check, bool store)
{
	if (check.result == 0)
	{
		return true;
	}
	if ((static_cast<u32>(check.memCond) & static_cast<u32>(MEMCHECK_WRITE)) == 0)
	{
		if (store)
		{
			return true;
		}
	}
	if ((static_cast<u32>(check.memCond) & static_cast<u32>(MEMCHECK_READ)) == 0)
	{
		if (!store)
		{
			return true;
		}
	}
	return false;
}
void recMemcheck(u32 op, int bits, bool store)
{
	iFlushCall(static_cast<int>(static_cast<u32>(FLUSH_EVERYTHING) | static_cast<u32>(FLUSH_PC)));

	// compute accessed address
	// Do not cache reg, we'll call outside jit here
	_eeMoveGPRtoR(ecx, static_cast<int>((op >> 21u) & 0x1fu), false);
	if (static_cast<s16>(op) != 0)
	{
		xADD(ecx, static_cast<s16>(op));
	}
	if (bits == 128)
	{
		xAND(ecx, -16);
	}

	xFastCall(reinterpret_cast<void*>(standardizeBreakpointAddress), ecx);
	xMOV(ecx, eax);
	xMOV(edx, eax);
	xADD(edx, bits / 8);

	// ecx = access address
	// edx = access address+size

	const std::vector<MemCheck> checks = CBreakPoints::GetMemChecks(BREAKPOINT_EE);
	for (size_t i = 0; i < checks.size(); i++)
	{
		if (SkipMemcheck(checks[i], store))
		{
			continue;
		}

		// logic: memAddress < bpEnd && bpStart < memAddress+memSize

		xMOV(eax, standardizeBreakpointAddress(checks[i].end));
		xCMP(ecx, eax); // address < end
		xForwardJGE8 const next1; // if address >= end then goto next1

		xMOV(eax, standardizeBreakpointAddress(checks[i].start));
		xCMP(eax, edx); // start < address+size
		xForwardJGE8 const next2; // if start >= address+size then goto next2

		// hit the breakpoint
		if (static_cast<u32>(checks[i].result) & static_cast<u32>(MEMCHECK_BREAK))
		{
			xMOV(eax, static_cast<sptr>(i));
			xFastCall(reinterpret_cast<void*>(dynarecMemcheck), eax);
		}

		next1.SetTarget();
		next2.SetTarget();
	}
}

bool encodeBreakpoint()
{
	if (isBreakpointNeeded(pc) != 0)
	{
		iFlushCall(static_cast<int>(static_cast<u32>(FLUSH_EVERYTHING) | static_cast<u32>(FLUSH_PC)));
		xFastCall(reinterpret_cast<void*>(dynarecCheckBreakpoint));
		return true;
	}
	return false;
}

bool encodeMemcheck()
{
	const int needed = isMemcheckNeeded(pc);
	if (needed == 0)
	{
		return false;
	}

	const u32 op = memRead32(needed == 2 ? pc + 4 : pc);
	const OPCODE& opcode = GetInstruction(op);

	const bool store = (opcode.flags & static_cast<u32>(IS_STORE)) != 0;
	switch (opcode.flags & static_cast<u32>(MEMTYPE_MASK))
	{
		case static_cast<u32>(MEMTYPE_BYTE):
			recMemcheck(op, 8, store);
			break;
		case static_cast<u32>(MEMTYPE_HALF):
			recMemcheck(op, 16, store);
			break;
		case static_cast<u32>(MEMTYPE_WORD):
			recMemcheck(op, 32, store);
			break;
		case static_cast<u32>(MEMTYPE_DWORD):
			recMemcheck(op, 64, store);
			break;
		case static_cast<u32>(MEMTYPE_QWORD):
			recMemcheck(op, 128, store);
			break;
		default:
			break;
	}
	return true;
}

static void PrepareInstructionRecompile(bool delayslot)
{
	PrepareInstructionPatches(delayslot);

	// add breakpoint
	if (!delayslot)
	{
		if (HasEEInstrumentation())
		{
			// A memory access can also be an instruction breakpoint.
			const bool breakpoint = encodeBreakpoint();
			const bool memcheck = encodeMemcheck();
			if (breakpoint || memcheck)
			{
				xFastCall(reinterpret_cast<void*>(CBreakPoints::CommitClearSkipFirst), BREAKPOINT_EE);
			}
		}
	}
	else
	{
#ifdef DUMP_BLOCKS
		std::string disasm;
		disR5900Fasm(disasm, *reinterpret_cast<u32*>(PSM(pc)), pc, false);
		fprintf(stderr, "Compiling delay slot %08X %s\n", pc, disasm.c_str());
#endif

		_clearNeededX86regs();
		_clearNeededXMMregs();
	}

	s_pCode = reinterpret_cast<int*>(PSM(pc));
	pxAssert(s_pCode);

#if 0
	// acts as a tag for delimiting recompiled instructions when viewing x86 disasm.
	if (IsDevBuild)
	{
		xNOP();
	}
	if (IsDebugBuild)
	{
		xMOV(eax, pc);
	}
#endif
}

// A host register often keeps the same guest value for most of a block.
// Cache the scanned interval by host slot, including misses. A delay-slot
// reorder may move the cursor backwards or change the end of the search.
struct RegisterUseWindow
{
	u32 begin;
	u32 end;
	u32 hit;
	u8 type;
	u8 reg;
};

static std::array<RegisterUseWindow, iREGCNT_GPR + iREGCNT_XMM> s_use_windows;

static u32 NextRegisterUse(RegisterUseWindow& window, u32 begin, int remaining, u8 type, u8 reg)
{
	const u32 end = begin + static_cast<u32>(remaining);
	if (window.type == type && window.reg == reg && window.end == end && begin >= window.begin)
	{
		if (window.hit == 0)
		{
			return 0;
		}
		if (begin < window.hit)
		{
			return window.hit - begin;
		}
	}

	const u32 distance = _recIsRegReadOrWritten(g_pCurInstInfo, remaining, type, reg);
	window = {begin, end, distance == 0 ? 0u : begin + distance, type, reg};
	return distance;
}

static u16 RegisterRetention(u32 distance)
{
	// A block can span a full page plus a delay slot. Reserve zero for
	// unused registers and never wrap distant references above near ones.
	constexpr u32 priority = 1026;
	return distance == 0 ? 0 : static_cast<u16>(priority - std::min(distance, priority - 1));
}

static void UpdateInstructionRegisterCounters()
{
	// pc might be past s_nEndBlock if the last instruction in the block is a DI.
	if (pc <= s_nEndBlock && (g_pCurInstInfo + (s_nEndBlock - pc) / 4 + 1) <= s_pInstCache + s_nInstCacheSize)
	{
		const int remaining = static_cast<int>((s_nEndBlock - pc) / 4 + 1);
		const u32 begin = static_cast<u32>(g_pCurInstInfo - s_pInstCache);
		for (u32 i = 0; i < iREGCNT_GPR; ++i)
		{
			if (x86regs[i].inuse)
			{
				const u32 count = NextRegisterUse(s_use_windows[i], begin, remaining, x86regs[i].type, x86regs[i].reg);
				x86regs[i].counter = RegisterRetention(count);
			}
		}

		for (u32 i = 0; i < iREGCNT_XMM; ++i)
		{
			if (xmmregs[i].inuse)
			{
				const u32 count = NextRegisterUse(s_use_windows[iREGCNT_GPR + i], begin, remaining, xmmregs[i].type, xmmregs[i].reg);
				xmmregs[i].counter = RegisterRetention(count);
			}
		}
	}
}

static bool IsBranchInDelaySlot()
{
	bool check_branch_delay = false;
	switch (MIPS_Opcode)
	{
		case 0:
			switch (MIPS_Funct)
			{
				case 8: // jr
				case 9: // jalr
					check_branch_delay = true;
					break;
				default:
					break;
			}
			break;

		case 1:
			switch (MIPS_Rt)
			{
				case 0:
				case 1:
				case 2:
				case 3:
				case 0x10:
				case 0x11:
				case 0x12:
				case 0x13:
					check_branch_delay = true;
					break;
				default:
					break;
			}
			break;

		case 2:
		case 3:
		case 4:
		case 5:
		case 6:
		case 7:
		case 0x14:
		case 0x15:
		case 0x16:
		case 0x17:
			check_branch_delay = true;
			break;
		default:
			break;
	}
	return check_branch_delay;
}

static void HandleBranchInDelaySlot()
{
	// Check for branch in delay slot, new code by FlatOut.
	// Gregory tested this in 2017 using the ps2autotests suite and remarked "So far we return 1 (even with this PR), and the HW 2.
	// Original PR and discussion at https://github.com/PCSX2/pcsx2/pull/1783 so we don't forget this information.
	DevCon.Warning("Branch %x in delay slot!", cpuRegs.code);
	_clearNeededX86regs();
	_clearNeededXMMregs();
	pc += 4;
	g_cpuFlushedPC = false;
	g_cpuFlushedCode = false;
	if (g_maySignalException)
	{
		xAND(ptr32[&cpuRegs.CP0.n.Cause], 0x7fffffff); // BD
	}

	g_recompilingDelaySlot = false;
}

// This code runs only on the overflow exit. Write the guest state that
// precedes the instruction without marking the fallthrough's registers clean.
static void EmitOverflowExit()
{
	for (u32 i = 0; i < iREGCNT_XMM; i++)
	{
		if (xmmregs[i].inuse && (xmmregs[i].mode & MODE_WRITE))
		{
			_writebackXMMreg(i);
		}
	}
	for (u32 i = 0; i < iREGCNT_GPR; i++)
	{
		if (x86regs[i].inuse && (x86regs[i].mode & MODE_WRITE))
		{
			_writebackX86Reg(i);
		}
	}
	const u32 flushed = g_cpuFlushedConstReg;
	_flushConstRegs(false);
	g_cpuFlushedConstReg = flushed;

	xMOV(ptr32[&cpuRegs.pc], g_recompilingDelaySlot ? pc : pc - 4u);
	xMOV(ptr32[&cpuRegs.code], cpuRegs.code);
	xADD(ptr64[&cpuRegs.cycle], s_loopPrefixCycles + scaleblockcycles());
	xFastCall(reinterpret_cast<const void*>(cpuException), 0x30u, g_recompilingDelaySlot ? 1u : 0u);
	xJMP(const_cast<void*>(DispatcherEvent));
}

template <typename Reg>
static void EmitArithmeticGuard(const Reg& lhs, const Reg& rhs, bool immediate, bool subtract)
{
	_freeX86reg(eax);
	_eeMoveGPRtoR(lhs, MIPS_Rs, false);
	if (immediate)
	{
		xADD(lhs, static_cast<s32>(MIPS_Imm));
	}
	else
	{
		_freeX86reg(ecx);
		_eeMoveGPRtoR(rhs, MIPS_Rt, false);
		if (subtract)
		{
			xSUB(lhs, rhs);
		}
		else
		{
			xADD(lhs, rhs);
		}
	}
	xForwardJNO32 normal;
	EmitOverflowExit();
	normal.SetTarget();
}

static bool TryCompileTrappingArithmetic()
{
	const bool immediate = MIPS_Opcode != 0;
	const bool subtract = !immediate && (MIPS_Funct & 2u);
	// Preserve the normal constant propagation path for identities.
	const bool safe_add = MIPS_Rs == 0 || MIPS_Rt == 0;
	const bool safe_sub = MIPS_Rt == 0 || MIPS_Rs == MIPS_Rt;
	const bool safe = immediate ? (MIPS_Imm == 0 || MIPS_Rs == 0) : (subtract ? safe_sub : safe_add);
	if (safe)
	{
		return false;
	}

	const bool wide = immediate ? MIPS_Opcode == 24 : MIPS_Funct >= 44;
	if (GPR_IS_CONST1(MIPS_Rs) && (immediate || GPR_IS_CONST1(MIPS_Rt)))
	{
		// Unsigned arithmetic preserves both candidate sign bits, including
		// when the immediate is negative or the low word wraps.
		const u64 lhs = g_cpuConstRegs[MIPS_Rs].UD[0];
		const u64 rhs = immediate ? static_cast<u64>(MIPS_Imm) : g_cpuConstRegs[MIPS_Rt].UD[0];
		const u64 result = subtract ? lhs - rhs : lhs + rhs;
		const u64 signs = subtract ? (lhs ^ rhs) : ~(lhs ^ rhs);
		if (((result ^ lhs) & signs & (1ull << (wide ? 63 : 31))) == 0)
		{
			return false; // Let the normal recompiler fold the constant.
		}

		EmitOverflowExit();
		return true;
	}

	if (wide)
	{
		EmitArithmeticGuard(rax, rcx, immediate, subtract);
	}
	else
	{
		EmitArithmeticGuard(eax, ecx, immediate, subtract);
	}

	// Even writes to $zero must trap. Only allocate the destination after
	// the overflow branch so an exception sees the original value.
	const u32 dest = immediate ? MIPS_Rt : MIPS_Rd;
	if (dest != 0)
	{
		const xRegister64 target(_allocX86reg(X86TYPE_GPR, dest, MODE_WRITE));
		if (wide)
		{
			xMOV(target, rax);
		}
		else
		{
			xMOVSX(target, eax);
		}
	}
	return true;
}

static void CompileCurrentInstruction(const OPCODE& opcode, bool swapped_delay_slot)
{
	// Check for NOP
	if (cpuRegs.code == 0x00000000)
	{
		// Note: Tests on a ps2 suggested more like 5 cycles for a NOP. But there's many factors in this..
		s_nBlockCycles += 9 * (2 - ((static_cast<u32>(cpuRegs.CP0.n.Config) >> 18u) & 1u));
	}
	else
	{
		//If the COP0 DIE bit is disabled, cycles should be doubled.
		s_nBlockCycles += opcode.cycles * (2 - ((static_cast<u32>(cpuRegs.CP0.n.Config) >> 18u) & 1u));
		if (!IsTrappingArithmetic(cpuRegs.code) || !TryCompileTrappingArithmetic())
		{
			opcode.recompile();
		}
	}

	if (!swapped_delay_slot)
	{
		_clearNeededX86regs();
		_clearNeededXMMregs();
	}
	_validateRegs();
}

static void FinishDelaySlot(bool delayslot)
{
	if (delayslot)
	{
		pc += 4;
		g_cpuFlushedPC = false;
		g_cpuFlushedCode = false;
		if (g_maySignalException)
		{
			xAND(ptr32[&cpuRegs.CP0.n.Cause], 0x7fffffff); // BD
		}
		g_recompilingDelaySlot = false;
	}

	g_maySignalException = false;
}

static void CheckCOP2DivHazards()
{
	int cycles = COP2DivUnitTimings(cpuRegs.code);
	for (u32 p = pc; cycles > 0 && p < s_nEndBlock; p += 4, cycles--)
	{
		cpuRegs.code = memRead32(p);

		if ((MIPS_Opcode == 022) && (cpuRegs.code & 0x7FCu) == 0x3BC)
		{ // WaitQ or another DIV op hit (stalled), we're safe
			break;
		}
		if (COP2IsQOP(cpuRegs.code))
		{
			Console.Warning("Possible incorrect Q value used in COP2. If the game is broken, please report to https://github.com/pcsx2/pcsx2.");
			for (u32 i = s_pCurBlockEx->startpc; i < s_nEndBlock; i += 4)
			{
				std::string disasm = "";
				disR5900Fasm(disasm, memRead32(i), i, false);
				Console.Warning("%x %s%08X %s", i, i == pc - 4 ? "*" : i == p ? "=" :
																				" ",
					memRead32(i), disasm.c_str());
			}
			break;
		}
	}
}

static void WarnOldCOP2Value(u32 p)
{
	std::string disasm;
	Console.Warning("Possible old value used in COP2 code. If the game is broken, please report to https://github.com/pcsx2/pcsx2.");
	for (u32 i = s_pCurBlockEx->startpc; i < s_nEndBlock; i += 4)
	{
		disasm = "";
		disR5900Fasm(disasm, memRead32(i), i, false);
		Console.Warning("%x %s%08X %s", i, i == pc - 4 ? "*" : i == p ? "=" :
																		" ",
			memRead32(i), disasm.c_str());
	}
}

static void CheckCOP2FlagHazards()
{
	u32 s = static_cast<u32>(cop2flags(cpuRegs.code));
	int all_count = 0, cop2o_count = 0, cop2m_count = 0;
	for (u32 p = pc; s != 0 && p < s_nEndBlock && all_count < 10 && cop2m_count < 5 && cop2o_count < 4; p += 4)
	{
		// I am so sorry.
		cpuRegs.code = memRead32(p);
		if (MIPS_Opcode == 022 && MIPS_Rs == 2)
		{ // CFC2
			// rd is fs
			if ((MIPS_Rd == 16 && (static_cast<unsigned int>(s) & 1u)) || (MIPS_Rd == 17 && (static_cast<unsigned int>(s) & 2u)) || (MIPS_Rd == 18 && (static_cast<unsigned int>(s) & 4u)))
			{
				WarnOldCOP2Value(p);
				break;
			}
		}
		s &= ~static_cast<u32>(cop2flags(cpuRegs.code));
		all_count++;
		if (MIPS_Opcode == 022 && MIPS_Rs == 8)
		{ // COP2 branch, handled incorrectly like most things
			;
		}
		else if (MIPS_Opcode == 022 && (cpuRegs.code >> 25u & 1u) == 0)
		{
			cop2m_count++;
		}
		else if (MIPS_Opcode == 022)
		{
			cop2o_count++;
		}
	}
}

static void CheckCOP2Hazards()
{
	// Stalls normally occur as necessary on the R5900, but when using COP2 (VU0 macro mode),
	// there are some exceptions to this.  We probably don't even know all of them.
	// We emulate the R5900 as if it was fully interlocked (which is mostly true), and
	// in fact we don't have good enough cycle counting to do otherwise.  So for now,
	// we'll try to identify problematic code in games create patches.
	// Look ahead is probably the most reasonable way to do this given the deficiency
	// of our cycle counting.  Real cycle counting is complicated and will have to wait.
	// Instead of counting the cycles I'm going to count instructions.  There are a lot of
	// classes of instructions which use different resources and specific restrictions on
	// coissuing but this is just for printing a warning so I'll simplify.
	// Even when simplified this is not simple and it is very very wrong.

	// CFC2 flag register after arithmetic operation: 5 cycles
	// CTC2 flag register after arithmetic operation... um.  TODO.
	// CFC2 address register after increment/decrement load/store: 5 cycles TODO
	// CTC2 CMSAR0, VCALLMSR CMSAR0: 3 cycles but I want to do some tests.
	// Don't even want to think about DIV, SQRT, RSQRT now.

	if (MIPS_Opcode == 022) // COP2
	{
		const bool is_vector_memory = (cpuRegs.code >> 25u & 1u) == 1 && (cpuRegs.code >> 2u & 0x1ffu) == 0xdf;
		if (is_vector_memory || MIPS_Rs == 6)
		{
			return; // TODO: [LS]Q[DI] and CTC2 hazards.
		}
		if ((cpuRegs.code & 0x7FCu) == 0x3BC) // DIV/RSQRT/SQRT/WAITQ
		{
			CheckCOP2DivHazards();
		}
		else
		{
			CheckCOP2FlagHazards();
		}
	}
}

void recompileNextInstruction(bool delayslot, bool swapped_delay_slot)
{
	PrepareInstructionRecompile(delayslot);

	const u32 old_code = cpuRegs.code;
	EEINST* old_inst_info = g_pCurInstInfo;

	cpuRegs.code = *s_pCode;

	if (!delayslot)
	{
		pc += 4;
		g_cpuFlushedPC = false;
		g_cpuFlushedCode = false;
	}
	else
	{
		// increment after recompiling so that pc points to the branch during recompilation
		g_recompilingDelaySlot = true;
	}

	g_pCurInstInfo++;

	UpdateInstructionRegisterCounters();

	if (g_pCurInstInfo->info & EEINST_COP2_FLUSH_VU0_REGISTERS)
	{
		RALOG("Flushing cop2 registers\n");
		_flushCOP2regs();
	}

	const OPCODE& opcode = GetCurrentInstruction();

	//pxAssert( !(g_pCurInstInfo->info & EEINSTINFO_NOREC) );
	//Console.Warning("opcode name = %s, it's cycles = %d\n",opcode.Name,opcode.cycles);
	if (delayslot && IsBranchInDelaySlot())
	{
		HandleBranchInDelaySlot();
		return;
	}

	CompileCurrentInstruction(opcode, swapped_delay_slot);
	FinishDelaySlot(delayslot);
	CheckCOP2Hazards();
	cpuRegs.code = *s_pCode;

	if (swapped_delay_slot)
	{
		cpuRegs.code = old_code;
		g_pCurInstInfo = old_inst_info;
	}
}

// (Called from recompiled code)]
// This function is called from the recompiler prior to starting execution of *every* recompiled block.
// Calling of this function can be enabled or disabled through the use of EmuConfig.Recompiler.PreBlockChecks
#ifdef TRACE_BLOCKS
static void PreBlockCheck(u32 blockpc)
{
#if 0
	static FILE* fp = nullptr;
	static bool fp_opened = false;
	if (!fp_opened && cpuRegs.cycle >= 0)
	{
		fp = std::fopen("C:\\Dumps\\comp\\reglog.txt", "wb");
		fp_opened = true;
	}
	if (fp)
	{
		u32 hash = crc32(0, reinterpret_cast<Bytef*>(&cpuRegs), offsetof(cpuRegisters, pc));
		u32 hashf = crc32(0, reinterpret_cast<Bytef*>(&fpuRegs), sizeof(fpuRegisters));
		u32 hashi = crc32(0, reinterpret_cast<Bytef*>(&VU0), offsetof(VURegs, idx));

#if 1
		std::fprintf(fp, "%08X (%u; %08X; %08X; %08X):", cpuRegs.pc, cpuRegs.cycle, hash, hashf, hashi);
		for (int i = 0; i < 34; i++)
		{
			std::fprintf(fp, " %s: %08X%08X%08X%08X", R3000A::disRNameGPR[i], cpuRegs.GPR.r[i].UL[3], cpuRegs.GPR.r[i].UL[2], cpuRegs.GPR.r[i].UL[1], cpuRegs.GPR.r[i].UL[0]);
		}
#if 1
		std::fprintf(fp, "\nFPR: CR: %08X ACC: %08X", fpuRegs.fprc[31], fpuRegs.ACC.UL);
		for (int i = 0; i < 32; i++)
		{
			std::fprintf(fp, " %08X", fpuRegs.fpr[i].UL);
		}
#endif
#if 1
		std::fprintf(fp, "\nVF: ");
		for (int i = 0; i < 32; i++)
		{
			std::fprintf(fp, " %u: %08X %08X %08X %08X", i, VU0.VF[i].UL[0], VU0.VF[i].UL[1], VU0.VF[i].UL[2], VU0.VF[i].UL[3]);
		}
		std::fprintf(fp, "\nVI: ");
		for (int i = 0; i < 32; i++)
		{
			std::fprintf(fp, " %u: %08X", i, VU0.VI[i].UL);
		}
		std::fprintf(fp, "\nACC: %08X %08X %08X %08X Q: %08X P: %08X", VU0.ACC.UL[0], VU0.ACC.UL[1], VU0.ACC.UL[2], VU0.ACC.UL[3], VU0.q.UL, VU0.p.UL);
		std::fprintf(fp, " MAC %08X %08X %08X %08X", VU0.micro_macflags[3], VU0.micro_macflags[2], VU0.micro_macflags[1], VU0.micro_macflags[0]);
		std::fprintf(fp, " CLIP %08X %08X %08X %08X", VU0.micro_clipflags[3], VU0.micro_clipflags[2], VU0.micro_clipflags[1], VU0.micro_clipflags[0]);
		std::fprintf(fp, " STATUS %08X %08X %08X %08X", VU0.micro_statusflags[3], VU0.micro_statusflags[2], VU0.micro_statusflags[1], VU0.micro_statusflags[0]);
#endif
		std::fprintf(fp, "\n");
#else
		std::fprintf(fp, "%08X (%u): %08X %08X %08X\n", cpuRegs.pc, cpuRegs.cycle, hash, hashf, hashi);
#endif
		// std::fflush(fp);
	}
#endif
#if 0
	if (cpuRegs.cycle == 0)
	{
		pauseAAA();
	}
#endif
}
#endif

// Called when a block under manual protection fails it's pre-execution integrity check.
// (meaning the actual code area has been modified -- ie dynamic modules being loaded or,
//  less likely, self-modifying code)
void dyna_block_discard(u32 start, u32 sz)
{
	eeRecPerfLog.Write(Color_StrongGray, "Clearing Manual Block @ 0x%08X  [size=%d]", start, sz * 4);
	recClear(start, sz);
}

// called when a page under manual protection has been run enough times to be a candidate
// for being reset under the faster vtlb write protection.  All blocks in the page are cleared
// and the block is re-assigned for write protection.
void dyna_page_reset(u32 start, u32 /*size*/)
{
	recClear(start & ~0xfffUL, 0x400);
	manual_counter[start >> 12u]++;
	mmap_MarkCountedRamPage(start);
}

static void emit_manual_block_check(u32 inpage_ptr, u32 inpage_sz)
{
	xMOV(arg1regd, inpage_ptr);
	xMOV(arg2regd, inpage_sz / 4);
	// The block stays within one mapped page. Compare two guest words
	// per branch and keep the original instructions in immutable immediates.
	const u8* const code = reinterpret_cast<const u8*>(PSM(inpage_ptr));
	u32 offset = 0;
	const auto compare_word = [&]() {
		s32 expected;
		std::memcpy(&expected, code + offset, sizeof(expected));
		xCMP(ptr32[code + offset], expected);
		xJNE(DispatchBlockDiscard);
		offset += 4;
	};

	if ((inpage_ptr & 4u) && (inpage_sz & 4u))
	{
		compare_word();
	}
	while (inpage_sz - offset >= 8)
	{
		s64 expected;
		std::memcpy(&expected, code + offset, sizeof(expected));
		xMOV64(rax, expected);
		xCMP(rax, ptr64[code + offset]);
		xJNE(DispatchBlockDiscard);
		offset += 8;
	}
	if (offset < inpage_sz)
	{
		compare_word();
	}
}

static void emit_manual_page_count(u32 startpc, u32 size, u32 inpage_ptr, u32 inpage_sz, bool contains_thread_stack)
{
	// Tweakpoint!  3 is a 'magic' number representing the number of times a counted block
	// is re-protected before the recompiler gives up and sets it up as an uncounted (permanent)
	// manual block.  Higher thresholds result in more recompilations for blocks that share code
	// and data on the same page.  Side effects of a lower threshold: over extended gameplay
	// with several map changes, a game's overall performance could degrade.

	// (ideally, perhaps, manual_counter should be reset to 0 every few minutes?)

	if (!contains_thread_stack && manual_counter[inpage_ptr >> 12u] <= 3)
	{
		// Counted blocks add a weighted (by block size) value into manual_page each time they're
		// run.  If the block gets run a lot, it resets and re-protects itself in the hope
		// that whatever forced it to be manually-checked before was a 1-time deal.

		// Counted blocks have a secondary threshold check in manual_counter, which forces a block
		// to 'uncounted' mode if it's recompiled several times.  This protects against excessive
		// recompilation of blocks that reside on the same codepage as data.

		// fixme? Currently this algo is kinda dumb and results in the forced recompilation of a
		// lot of blocks before it decides to mark a 'busy' page as uncounted.  There might be
		// be a more clever approach that could streamline this process, by doing a first-pass
		// test using the vtlb memory protection (without recompilation!) to reprotect a counted
		// block.  But unless a new algo is relatively simple in implementation, it's probably
		// not worth the effort (tests show that we have lots of recompiler memory to spare, and
		// that the current amount of recompilation is fairly cheap).

		xADD(ptr16[&manual_page[inpage_ptr >> 12u]], static_cast<s32>(size));
		xJC(DispatchPageReset);

		// note: clearcnt is measured per-page, not per-block!
		eeRecPerfLog.Write("Manual block @ %08X : size =%3d  page/offs = 0x%05X/0x%03X  inpgsz = %d  clearcnt = %d",
			startpc, size, inpage_ptr >> 12u, inpage_ptr & 0xfffu, inpage_sz, manual_counter[inpage_ptr >> 12u]);
	}
	else
	{
		eeRecPerfLog.Write("Uncounted Manual block @ 0x%08X : size =%3d page/offs = 0x%05X/0x%03X  inpgsz = %d",
			startpc, size, inpage_ptr >> 12u, inpage_ptr & 0xfffu, inpage_sz);
	}
}

static void memory_protect_recompiled_code(u32 startpc, u32 size)
{
	u32 const inpage_ptr = HWADDR(startpc);
	const u32 inpage_sz = size * 4;

	// The kernel context register is stored @ 0x800010C0-0x80001300
	// The EENULL thread context register is stored @ 0x81000-....
	const bool contains_thread_stack = ((startpc >> 12u) == 0x81) || ((startpc >> 12u) == 0x80001);

	// note: blocks are guaranteed to reside within the confines of a single page.
	const vtlb_ProtectionMode PageType = contains_thread_stack ? ProtMode_Manual : mmap_GetRamPageInfo(inpage_ptr);

	switch (PageType)
	{
		case ProtMode_NotRequired:
			break;

		case ProtMode_None:
		case ProtMode_Write:
			mmap_MarkCountedRamPage(inpage_ptr);
			manual_page[inpage_ptr >> 12u] = 0;
			break;

		case ProtMode_Manual:
			emit_manual_block_check(inpage_ptr, inpage_sz);
			//xMOV( eax, startpc );		// uncomment this to access startpc (as eax) in dyna_block_discard
			emit_manual_page_count(startpc, size, inpage_ptr, inpage_sz, contains_thread_stack);
			break;
	}
}

// Skip MPEG Game-Fix
static bool skipMPEG_By_Pattern(u32 sPC)
{

	if (!CHECK_SKIPMPEGHACK)
	{
		return 0;
	}

	// sceMpegIsEnd: lw reg, 0x40(a0); jr ra; lw v0, 0(reg)
	if ((s_nEndBlock == sPC + 12) && (memRead32(sPC + 4) == 0x03e00008))
	{
		const u32 code = memRead32(sPC);
		const u32 p1 = 0x8c800040;
		const u32 p2 = 0x8c020000 | (code & 0x1f0000u) << 5u;
		if ((code & 0xffe0ffff) != p1)
		{
			return 0;
		}
		if (memRead32(sPC + 8) != p2)
		{
			return 0;
		}
		xMOV(ptr32[&cpuRegs.GPR.n.v0.UL[0]], 1);
		xMOV(ptr32[&cpuRegs.GPR.n.v0.UL[1]], 0);
		xMOV(eax, ptr32[&cpuRegs.GPR.n.ra.UL[0]]);
		xMOV(ptr32[&cpuRegs.pc], eax);
		iBranchTest();
		g_branch = 1;
		pc = s_nEndBlock;
		Console.WriteLn(Color_StrongGreen, "sceMpegIsEnd pattern found! Recompiling skip video fix...");
		return 1;
	}
	return 0;
}

static bool recSkipTimeoutLoop(s32 reg, bool is_timeout_loop)
{
	if (!EmuConfig.Speedhacks.WaitLoop)
	{
		return false;
	}
	if (!is_timeout_loop)
	{
		return false;
	}
	if (reg <= 0)
	{
		return false;
	}
	if (reg >= 32)
	{
		return false;
	}

	DevCon.WriteLn("[EE] Skipping timeout loop at 0x%08X -> 0x%08X", s_pCurBlockEx->startpc, s_nEndBlock);

	xMOV(r12, ptr64[&cpuRegs.cycle]);
	xMOV(rcx, ptr64[&cpuRegs.nextEventCycle]);
	xCMP(r12, rcx);
	xJAE(const_cast<void*>(DispatcherEvent));

	// The decrement precedes the branch. A zero word needs 2^32 iterations.
	xMOV(edx, ptr32[&cpuRegs.GPR.r[reg].UL[0]]);
	xDEC(edx);
	xINC(rdx);
	xLEA(rax, ptrNative[rdx * 8 + r12]);
	xCMP(rax, rcx);
	xForwardJB8 finished;

	// An event exactly at loop exit must see the fallthrough PC and
	// zero counter before the next block executes.
	xMOV(ptr64[&cpuRegs.cycle], rcx);
	xSUB(rcx, r12);
	xSHR(rcx, 3);
	xJZ(const_cast<void*>(DispatcherEvent)); // No completed iteration.

	// Match ADDIU word sign extension without touching the upper 64 bits.
	xSUB(rdx, rcx);
	xMOVSX(rdx, edx);
	xMOV(ptr64[&cpuRegs.GPR.r[reg].UD[0]], rdx);
	xJNZ(const_cast<void*>(DispatcherEvent));
	xMOV(ptr32[&cpuRegs.pc], s_nEndBlock);
	xJMP(const_cast<void*>(DispatcherEvent));

	finished.SetTarget();
	xMOV(ptr64[&cpuRegs.cycle], rax);
	xXOR(edx, edx);
	xMOV(ptr64[&cpuRegs.GPR.r[reg].UD[0]], rdx);
	xMOV(ptr32[&cpuRegs.pc], s_nEndBlock);
	recBlocks.Link(HWADDR(s_nEndBlock), xJcc32());

	g_branch = 1;
	pc = s_nEndBlock;

	return true;
}

struct COP2BlockInfo
{
	bool present = false;
	bool interlocked = false;
};

static void TrackFmacChain(u32 startpc, u32 index, u32& next_fmac)
{
	// Only FMACs with a nonempty destination mask can share flags.
	const bool valid_encoding = MIPS_Funct < 074 || ((cpuRegs.code >> 6u) & 31u) < 12u;
	if (!(cpuRegs.code & 0x01e00000u))
	{
		return;
	}
	if (!valid_encoding)
	{
		return;
	}
	if (cop2flags(cpuRegs.code) != 3)
	{
		return;
	}

	if (next_fmac != 0)
	{
		// NOPs still charge cycles but emit no host operations. Debugger
		// callbacks, page changes and every other instruction end the chain.
		const u32 next_pc = startpc + (next_fmac - 1) * 4;
		bool link = next_fmac == index + 1;
		if (HasEEInstrumentation())
		{
			link = link && !isBreakpointNeeded(next_pc);
		}
		else if (!link && !EmuConfig.Speedhacks.vuFlagHack && (startpc >> 12) == (next_pc >> 12))
		{
			const u32* const words = static_cast<const u32*>(PSM(startpc));
			link = std::all_of(words + index, words + next_fmac - 1, [](u32 op) { return op == 0; });
		}
		if (link)
		{
			if (EmuConfig.Speedhacks.vuFlagHack)
			{
				// Only adjacent pairs are considered in this mode.
				pxAssert(next_fmac == index + 1);
				s_pInstCache[next_fmac].info |= EEINST_COP2_FMAC_PAIR;
			}
			else
			{
				s_pInstCache[index].info |= EEINST_COP2_FMAC_CONTINUES;
				s_pInstCache[next_fmac].info |= EEINST_COP2_FMAC_RESUME;
			}
		}
	}
	next_fmac = index;
}

static void PrepareInstructionCache(u32 count)
{
	// The last entry holds the live-out state for the backwards walk.
	if (count >= s_nInstCacheSize)
	{
		const u32 capacity = count + 10;
		EEINST* replacement = static_cast<EEINST*>(malloc(sizeof(EEINST) * capacity));
		if (!replacement)
		{
			Host::ReportErrorAsync("R5900 Exception", "Failed to expand the EE instruction cache.");
			eeRecNeedsReset = true;
			VMManager::SetPaused(true);
			recExitExecution();
		}
		free(s_pInstCache);
		s_pInstCache = replacement;
		s_nInstCacheSize = capacity;
	}

	_recClearInst(&s_pInstCache[count]);
	s_pInstCache[count].info = 0;
}

struct COP2ReverseScan
{
	COP2BlockInfo cop2;
	bool following_finish = false;
	bool status_read_ahead = false;
	u32 next_fmac = 0;

	void Visit(u32 startpc, u32 next)
	{
		// Never hoist a microprogram finish across a potential DMA launch.
		if (following_finish && R5900::CanStartVU0Transfer(MIPS_Opcode))
		{
			following_finish = false;
		}
		const bool touches_vu = MIPS_Opcode == 022 || MIPS_Opcode == 066 || MIPS_Opcode == 076;
		if (!touches_vu)
		{
			return;
		}
		cop2.present = true;
		if (MIPS_Opcode == 022 && MIPS_Rd == REG_STATUS_FLAG)
		{
			if (MIPS_Rs == 2)
			{
				status_read_ahead = true;
			}
			if (MIPS_Rs == 6 && status_read_ahead)
			{
				s_pInstCache[next].info |= EEINST_COP2_STATUS_READ_AHEAD;
			}
		}
		if (MIPS_Opcode == 022 && MIPS_Rs >= 020)
		{
			if (!s_apply_dynamic_patches && (!EmuConfig.Speedhacks.vuFlagHack || status_read_ahead))
			{
				TrackFmacChain(startpc, next, next_fmac);
			}
			// VCALLMS and VCALLMSR finish on their own. Other macro
			// operations let a preceding transfer bring the finish forward.
			following_finish = MIPS_Funct != 070 && MIPS_Funct != 071;
			return;
		}
		if (following_finish)
		{
			s_pInstCache[next].info |= EEINST_COP2_FOLLOWING_FINISH;
		}
		if (MIPS_Opcode == 022 && (cpuRegs.code & 1u) &&
			(MIPS_Rs == 001 || MIPS_Rs == 002 || MIPS_Rs == 005 || MIPS_Rs == 006))
		{
			cop2.interlocked = true;
		}
	}
};

static COP2BlockInfo AnalyzeBlockInstructions(u32 startpc)
{
	const u32 count = (s_nEndBlock - startpc) / 4;
	PrepareInstructionCache(count);
	COP2ReverseScan scan;
	// Only the final delay slot can fall outside the scanned page.
	const u32* const code = static_cast<const u32*>(PSM(startpc));
	const u32 page_words = (0x1000u - (startpc & 0xfffu)) / 4;
	pxAssert(count <= page_words + 1);
	for (u32 next = count; next > 0; --next)
	{
		const u32 current = next - 1;
		cpuRegs.code = current < page_words ? code[current] : *static_cast<const u32*>(PSM(startpc + current * 4));
		s_pInstCache[current] = s_pInstCache[next];
		recBackpropBSC(cpuRegs.code, &s_pInstCache[current], &s_pInstCache[next]);
		scan.Visit(startpc, next);
	}
	return scan.cop2;
}

static bool HasChangedSnapshot(const BASEBLOCKEX& block)
{
	const u32 bytes = block.size * 4u;
	// A block extending outside RAM has no complete snapshot.
	if (bytes > Ps2MemSize::ExposedRam - block.startpc)
	{
		return true;
	}
	return memcmp(&recRAMCopy[block.startpc], PSM(block.startpc), bytes) != 0;
}

static void UpdateInstructionSnapshot(u32 startpc)
{
	const u32 start = s_pCurBlockEx->startpc;
	const u32 bytes = pc - startpc;
	if (bytes == 0)
	{
		return;
	}
	if (bytes > Ps2MemSize::ExposedRam - start)
	{
		return;
	}

	// The exclusive end may fall in a different mapping at an alias boundary.
	int i = recBlocks.LastIndex(start + bytes - 4);
	while (const BASEBLOCKEX* block = recBlocks[i--])
	{
		if (block == s_pCurBlockEx)
		{
			continue;
		}
		if (block->startpc >= start + bytes)
		{
			continue;
		}
		if (block->startpc + s_maxBlockBytes <= start)
		{
			break;
		}
		if (block->startpc + block->size * 4u <= start)
		{
			continue;
		}
		if (HasChangedSnapshot(*block))
		{
			recClear(start, bytes / 4);
			s_pCurBlockEx = recBlocks.Get(start);
			pxAssert(s_pCurBlockEx->startpc == start);
			break;
		}
	}
	memcpy(&recRAMCopy[start], PSM(startpc), bytes);
}

static void PublishCompiledBlock(u32 startpc)
{
	const u32 start = s_pCurBlockEx->startpc;
	const u32 bytes = pc - startpc;
	s_maxBlockBytes = std::max(s_maxBlockBytes, bytes);
	if (start < Ps2MemSize::ExposedRam)
	{
		UpdateInstructionSnapshot(startpc);
		maxrecmem = std::max(start + bytes, maxrecmem);
	}
	else
	{
		if (!(pc & 0x10000000u))
		{
			maxrecmem = std::max((pc & ~0xa0000000u), maxrecmem);
		}
	}
	s_pCurBlock->SetFnptr(reinterpret_cast<uptr>(recPtr));
}

// Timeout loop speedhack.
// God of War 2 and other games (e.g. NFS series) have these timeout loops which just spin for a few thousand
// iterations, usually after kicking something which results in an IRQ, but instead of cancelling the loop,
// they just let it finish anyway. Such loops look like:
//
//   00186D6C addiu  v0,v0, -0x1
//   00186D70 nop
//   00186D74 nop
//   00186D78 nop
//   00186D7C nop
//   00186D80 bne    v0, zero, ->$0x00186D6C
//   00186D84 nop
//
// Skipping them entirely seems to have no negative effects, but we skip cycles based on the incoming value
// if the register being decremented, which appears to vary. So far I haven't seen any which increment instead
// of decrementing. The emitted shortcut subtracts one per iteration.
//
static void UpdateTimeoutPattern(u32 address, s32& reg, bool& valid)
{
	if (!valid)
	{
		return;
	}
	if ((cpuRegs.code >> 26u) == 9) // ADDIU only. ADDI can trap.
	{
		if (reg >= 0 || MIPS_Rs != MIPS_Rt || MIPS_Imm != -1)
		{
			valid = false;
		}
		else
		{
			reg = MIPS_Rs;
		}
	}
	else if ((cpuRegs.code >> 26u) == 5)
	{
		if (reg != static_cast<s32>(MIPS_Rs) || MIPS_Rt != 0 || memRead32(address + 4) != 0)
		{
			valid = false;
		}
	}
	else if (cpuRegs.code != 0)
	{
		valid = false;
	}
}

static void SetScannedBranchEnd(u32 startpc, u32 address)
{
	s_branchTo = MIPS_Imm * 4 + address + 4;
	if (s_branchTo > startpc && s_branchTo < address)
	{
		s_nEndBlock = s_branchTo;
	}
	else
	{
		s_nEndBlock = address + 8;
	}
}

static bool ScanSpecialOrCopBranch(u32 startpc, u32 address)
{
	switch (cpuRegs.code >> 26u)
	{
		case 0:
			if (MIPS_Funct == 8 || MIPS_Funct == 9)
			{
				s_nEndBlock = address + 8;
				return true;
			}
			if (MIPS_Funct == 12 || MIPS_Funct == 13)
			{
				s_nEndBlock = address + 4;
				return true;
			}
			break;
		case 16:
			if (MIPS_Rs == 16 && MIPS_Funct == 24)
			{
				s_nEndBlock = address + 4;
				return true;
			}
			[[fallthrough]];
		case 17:
		case 18:
			if (MIPS_Rs == 8)
			{
				SetScannedBranchEnd(startpc, address);
				return true;
			}
			break;
		default:
			break;
	}
	return false;
}

static bool ScanBranch(u32 startpc, u32 address)
{
	switch (cpuRegs.code >> 26u)
	{
		case 1:
			if (MIPS_Rt < 4 || (MIPS_Rt >= 16 && MIPS_Rt < 20))
			{
				SetScannedBranchEnd(startpc, address);
				return true;
			}
			break;
		case 2:
		case 3:
			s_branchTo = (MIPS_InstrucTarget << 2u) | ((address + 4) & 0xf0000000u);
			s_nEndBlock = address + 8;
			return true;
		case 4:
		case 5:
		case 6:
		case 7:
		case 20:
		case 21:
		case 22:
		case 23:
			SetScannedBranchEnd(startpc, address);
			return true;
		default:
			break;
	}
	return ScanSpecialOrCopBranch(startpc, address);
}

// An earlier jump can compile the comparison before the loop body. Keep
// that entry intact and cover the entire loop in the new block's snapshot.
static bool CanInlineLoopTest(const u32 start, const u32 address)
{
	// EmitBlockBranch checks events on fallthroughs longer than six instructions.
	if (address - start > 6 * 4)
	{
		return false;
	}
	if (!CanFoldRegisterLoop(start, address + 12))
	{
		return false;
	}
	bool reversed = false;
	u8 shift = 0;
	if (!IsCountedLoop(start, address + 12, reversed, shift))
	{
		return false;
	}
	const BASEBLOCKEX* tail = recBlocks.Get(address);
	return tail && tail->startpc == address && tail->size == 3 &&
	       GetEEBlock(address + 4)->GetFnptr() == reinterpret_cast<uptr>(JITCompile);
}

static void ScanBlock(u32 startpc, u32& address, u32& willbranch3, s32& reg, bool& valid, u32& loopTest)
{
	s_nEndBlock = 0xffffffff;
	s_branchTo = -1;
	const bool instrumented = HasEEInstrumentation();
	if (instrumented)
	{
		const bool stop = isBreakpointNeeded(address) || isMemcheckNeeded(address);
		if (stop)
		{
			// Breakpoint flags describe locations, not an instruction count.
			// A branch and its delay slot must stay together even on a single hit.
			cpuRegs.code = *static_cast<const u32*>(PSM(address));
			if (!ScanBranch(startpc, address))
			{
				s_nEndBlock = address + 4;
			}
			return;
		}
	}

	// The page split below precedes every instruction fetch after the
	// first. The delay slot is fetched separately by the instruction compiler.
	const u32* code = static_cast<const u32*>(PSM(startpc));
	for (;;)
	{
		if (address != startpc)
		{
			if ((address & 0xffcu) == 0x0)
			{
				willbranch3 = 1;
				s_nEndBlock = address;
				eeRecPerfLog.Write("Pagesplit @ %08X : size=%d insts", startpc, (address - startpc) / 4);
				break;
			}
			const bool stop = instrumented && (isBreakpointNeeded(address) || isMemcheckNeeded(address));
			if (stop)
			{
				s_nEndBlock = address;
				break;
			}
			const bool compiled = GetEEBlock(address)->GetFnptr() != reinterpret_cast<uptr>(JITCompile);
			if (compiled && CanInlineLoopTest(startpc, address))
			{
				loopTest = address;
			}
			else if (compiled)
			{
				willbranch3 = 1;
				s_nEndBlock = address;
				break;
			}
		}
		cpuRegs.code = *code++;
		UpdateTimeoutPattern(address, reg, valid);
		if (ScanBranch(startpc, address))
		{
			return;
		}
		address += 4;
	}
}

// Only values defined before their first read can change without affecting
// the next iteration. Include the branch inputs before visiting its delay slot.
static bool IsFastForwardInstruction(u32& inputs, u32& defined, bool branch)
{
	const u32 rs = 1u << MIPS_Rs;
	const u32 rt = 1u << MIPS_Rt;
	if (branch)
	{
		switch (MIPS_Opcode)
		{
			case 2: // J
				return true;
			case 1: // Exclude link branches.
				if (MIPS_Rt >= 4)
				{
					return false;
				}
				[[fallthrough]];
			case 6:
			case 7:
			case 22:
			case 23:
				inputs |= rs & ~defined;
				return true;
			case 4:
			case 5:
			case 20:
			case 21:
				inputs |= (rs | rt) & ~defined;
				return true;
			default:
				return false;
		}
	}
	if (cpuRegs.code == 0 || MIPS_Opcode == 057 || (MIPS_Opcode == 0 && MIPS_Funct == 017))
	{
		return true;
	}

	u32 destination = rt;
	if ((MIPS_Opcode & 070u) == 010 || (MIPS_Opcode & 076u) == 030 ||
		(MIPS_Opcode & 070u) == 040 || (MIPS_Opcode & 076u) == 032 || MIPS_Opcode == 067)
	{
		inputs |= rs & ~defined;
		// Unaligned loads merge with the previous destination.
		if (MIPS_Opcode == 042 || MIPS_Opcode == 046 || (MIPS_Opcode & 076u) == 032)
		{
			inputs |= rt & ~defined;
		}
	}
	else if (MIPS_Opcode == 0 && (MIPS_Funct & 060u) == 040 && (MIPS_Funct & 076u) != 050)
	{
		inputs |= (rs | rt) & ~defined;
		destination = 1u << MIPS_Rd;
	}
	else if (MIPS_Opcode == 0)
	{
		// A shifted status bit is stable only if neither the value nor the
		// shift amount is carried over from the previous iteration.
		switch (MIPS_Funct)
		{
			case 0x00: // SLL
			case 0x02: // SRL
			case 0x03: // SRA
			case 0x38: // DSLL
			case 0x3a: // DSRL
			case 0x3b: // DSRA
			case 0x3c: // DSLL32
			case 0x3e: // DSRL32
			case 0x3f: // DSRA32
				if (MIPS_Rs != 0)
					return false;
				break;
			case 0x04: // SLLV
			case 0x06: // SRLV
			case 0x07: // SRAV
			case 0x14: // DSLLV
			case 0x16: // DSRLV
			case 0x17: // DSRAV
				if (MIPS_Sa != 0)
					return false;
				inputs |= rs & ~defined;
				break;
			default:
				return false;
		}
		inputs |= rt & ~defined;
		destination = 1u << MIPS_Rd;
	}
	else
	{
		// Count and performance counters may change before the next
		// scheduled event, so their polling loops are not idle.
		const bool reads_clock = MIPS_Opcode == 020 && (MIPS_Rd == 9 || MIPS_Rd == 25);
		if (reads_clock)
		{
			return false;
		}
		const bool cop_move = (MIPS_Opcode & 074u) == 020 && MIPS_Rs < 4u;
		if (!cop_move)
		{
			return false;
		}
	}
	defined |= destination;
	return (inputs & destination) == 0;
}

static void AnalyzeFastForwardLoop(u32 startpc, bool& is_timeout_loop)
{
	s_nBlockFF = false;
	// Timeout folding skips instruction compilation and its dynamic patch checks.
	if (s_apply_dynamic_patches)
		is_timeout_loop = false;

	const bool eligible = s_branchTo == startpc && EmuConfig.Speedhacks.WaitLoop && !HasEEInstrumentation();
	if (!eligible)
	{
		is_timeout_loop = false;
		return;
	}

	u32 inputs = 0;
	u32 defined = 1; // $zero
	const u32 count = (s_nEndBlock - startpc) / 4;
	const u32* const code = static_cast<const u32*>(PSM(startpc));
	const u32 page_words = (0x1000u - (startpc & 0xfffu)) / 4;
	for (u32 index = 0; index < count; ++index)
	{
		cpuRegs.code = index < page_words ? code[index] : *static_cast<const u32*>(PSM(startpc + index * 4));
		const bool branch = index + 2 == count;
		if (s_apply_dynamic_patches)
		{
			// Only an unconditional jump back to the start and NOPs. Recompile
			// normally so every instruction still gets its patch check.
			const bool jump = MIPS_Opcode == 2 || (cpuRegs.code >> 16) == 0x1000;
			if (branch ? !jump : cpuRegs.code != 0)
				return;
		}
		else if (!IsFastForwardInstruction(inputs, defined, branch))
		{
			return;
		}
	}
	s_nBlockFF = true;
}

static void EmitBlockBranch(const u32 startpc, const u32 willbranch3)
{
	if (g_branch == 2)
	{
		// Branch type 2 performs an event test without breaking the block.
		iFlushCall(FLUSH_EVERYTHING);
		iBranchTest();
		return;
	}
	if (g_branch)
	{
		pxAssert(!willbranch3);
	}
	if (willbranch3 || !g_branch)
	{
		iFlushCall(FLUSH_EVERYTHING);
		// Short split blocks avoid branch tests when crossing page boundaries.
		const u32 numinsts = (pc - startpc) / 4;
		if (numinsts > 6)
		{
			SetBranchImm(pc);
		}
		else
		{
			xMOV(ptr32[&cpuRegs.pc], pc);
			xADD(ptr64[&cpuRegs.cycle], static_cast<s32>(scaleblockcycles()));
			recBlocks.Link(HWADDR(pc), xJcc32());
		}
	}
}

#ifdef DUMP_BLOCKS
static void DumpRecompiledInstruction(ZydisDecoder& decoder, ZydisFormatter& formatter)
{
	std::string disasm;
	disR5900Fasm(disasm, *static_cast<u32*>(PSM(pc)), pc, false);
	fprintf(stderr, "Compiling %08X %s\n", pc, disasm.c_str());
	// The dump has already printed the preceding instruction.
	g_eeCompareFlags.shift = {};
	const u8* inst_start = x86Ptr;
	recompileNextInstruction(false, false);
	const u8* inst_ptr = inst_start;
	ZyanUSize inst_length = static_cast<ZyanUSize>(x86Ptr - inst_start);
	ZydisDecodedInstruction instruction;
	ZydisDecodedOperand operands[ZYDIS_MAX_OPERAND_COUNT];
	while (ZYAN_SUCCESS(ZydisDecoderDecodeFull(&decoder, inst_ptr, inst_length, &instruction, operands)))
	{
		char buffer[256];
		ZyanStatus status = ZydisFormatterFormatInstruction(
			&formatter, &instruction, operands, instruction.operand_count, buffer, sizeof(buffer),
			reinterpret_cast<ZyanU64>(inst_ptr), nullptr);
		if (ZYAN_SUCCESS(status))
		{
			std::fprintf(stderr, "    %016" PRIX64 "    %s\n", reinterpret_cast<u64>(inst_ptr), buffer);
		}
		inst_ptr += instruction.length;
		inst_length -= instruction.length;
	}
}
#endif

static void PrepareRecompileBlock(const u32 startpc)
{
	pxAssert(startpc);

	// if recPtr reached the mem limit reset whole mem
	if (recPtr >= recPtrEnd)
	{
		eeRecNeedsReset = true;
	}

	if (HWADDR(startpc) == VMManager::Internal::GetCurrentELFEntryPoint())
	{
		VMManager::Internal::EntryPointCompilingOnCPUThread();
	}

	if (eeRecNeedsReset)
	{
		eeRecNeedsReset = false;
		recResetRaw();
	}

	xSetTextPtr(R5900_TEXTPTR);
	xSetPtr(recPtr);
	recPtr = xGetAlignedCallTarget();

	s_pCurBlock = GetEEBlock(startpc);

	pxAssert(s_pCurBlock->GetFnptr() == reinterpret_cast<uptr>(JITCompile));

#ifdef PCSX2_DEVBUILD
	const BASEBLOCKEX* existing = recBlocks.Get(HWADDR(startpc));
	pxAssert(!existing || existing->startpc != HWADDR(startpc));
#endif

	s_pCurBlockEx = recBlocks.New(HWADDR(startpc), reinterpret_cast<uptr>(recPtr));

	pxAssert(s_pCurBlockEx);
}

static void PrepareEeloadHooks(const u32 startpc)
{
	if (HWADDR(startpc) == EELOAD_START)
	{
		// The EELOAD _start function is the same across all BIOS versions
		const u32 mainjump = memRead32(EELOAD_START + 0x9c);
		if (mainjump >> 26u == 3)
		{ // JAL
			g_eeloadMain = ((EELOAD_START + 0xa0) & 0xf0000000U) | (mainjump << 2u & 0x0fffffffU);
		}
	}

	if (g_eeloadMain && HWADDR(startpc) == HWADDR(g_eeloadMain))
	{
		xFastCall(reinterpret_cast<void*>(eeloadHook));
		if (VMManager::Internal::IsFastBootInProgress())
		{
			// There are four known versions of EELOAD, identifiable by the location of the 'jal' to the EELOAD function which
			// calls ExecPS2(). The function itself is at the same address in all BIOSs after v1.00-v1.10.
			const u32 typeAexecjump = memRead32(EELOAD_START + 0x470); // v1.00, v1.01?, v1.10?
			const u32 typeBexecjump = memRead32(EELOAD_START + 0x5B0); // v1.20, v1.50, v1.60 (3000x models)
			const u32 typeCexecjump = memRead32(EELOAD_START + 0x618); // v1.60 (3900x models)
			const u32 typeDexecjump = memRead32(EELOAD_START + 0x600); // v1.70, v1.90, v2.00, v2.20, v2.30
			if ((typeBexecjump >> 26u == 3) || (typeCexecjump >> 26u == 3) || (typeDexecjump >> 26u == 3))
			{ // JAL to 0x822B8
				g_eeloadExec = EELOAD_START + 0x2B8;
			}
			else if (typeAexecjump >> 26u == 3)
			{ // JAL to 0x82170
				g_eeloadExec = EELOAD_START + 0x170;
			}
			else
			{ // There might be other types of EELOAD, because these models' BIOSs have not been examined: 18000, 3500x, 3700x, 5500x, and 7900x. However, all BIOS versions have been examined except for v1.01 and v1.10.
				Console.WriteLn("recRecompile: Could not enable launch arguments for fast boot mode; unidentified BIOS version! Please report this to the PCSX2 developers.");
			}
		}
	}

	if (g_eeloadExec && HWADDR(startpc) == HWADDR(g_eeloadExec))
	{
		xFastCall(reinterpret_cast<void*>(eeloadHook2));
	}
}

static void InitializeRecompileState(const u32 startpc)
{
	g_branch = 0;

	// reset recomp state variables
	s_nBlockCycles = 0;
	s_nBlockInterlocked = false;
	pc = startpc;
	g_cpuHasConstReg = g_cpuFlushedConstReg = 1;
	pxAssert(g_cpuConstRegs[0].UD[0] == 0);

	_initX86regs();
	_initXMMregs();

#ifdef TRACE_BLOCKS
	xFastCall(reinterpret_cast<void*>(PreBlockCheck), pc);
#endif

	if (EmuConfig.Gamefixes.GoemonTlbHack)
	{
		switch (pc)
		{
			case 0x33ad48:
			case 0x35060c:
			{
				// 0x33ad48 and 0x35060c are the return address of the function (0x356250) that populate the TLB cache
				xFastCall(reinterpret_cast<void*>(GoemonPreloadTlb));
				break;
			}
			case 0x3563b8:
			{
				// Game will unmap some virtual addresses. If a constant address were hardcoded in the block, we would be in a bad situation.
				eeRecNeedsReset = true;
				// 0x3563b8 is the start address of the function that invalidate entry in TLB cache
				xFastCall(reinterpret_cast<void*>(GoemonUnloadTlb), ptr32[&cpuRegs.GPR.n.a0.UL[0]]);
				break;
			}
			default:
			{
				break;
			}
		}
	}
}

static void recRecompile(const u32 startpc)
{
	u32 i = 0;
	u32 willbranch3 = 0;

	PrepareRecompileBlock(startpc);
	PrepareEeloadHooks(startpc);
	InitializeRecompileState(startpc);

	// go until the next branch
	i = startpc;
	s32 timeout_reg = -1;
	bool is_timeout_loop = true;
	s_loopPrefixCycles = 0;
	u32 loopTest = 0;
	ScanBlock(startpc, i, willbranch3, timeout_reg, is_timeout_loop, loopTest);

	// The idea here is that as long as a loop doesn't write to a register it's already read
	// (excepting registers initialised with constants or memory loads) or use any instructions
	// which alter the machine state apart from registers, it will do the same thing on every
	// iteration.
	s_apply_dynamic_patches = EmuConfig.EnablePatches && Patch::HasDynamicPatches();
	AnalyzeFastForwardLoop(startpc, is_timeout_loop);
	const COP2BlockInfo cop2 = AnalyzeBlockInstructions(startpc);
	if (cop2.present)
	{
		COP2MicroFinishPass(cop2.interlocked).Run(startpc, s_nEndBlock, s_pInstCache + 1);

		if (EmuConfig.Speedhacks.vuFlagHack)
		{
			COP2FlagHackPass().Run(startpc, s_nEndBlock, s_pInstCache + 1);
		}
	}

#ifdef DUMP_BLOCKS
	ZydisDecoder disas_decoder;
	ZydisDecoderInit(&disas_decoder, ZYDIS_MACHINE_MODE_LONG_64, ZYDIS_STACK_WIDTH_64);

	ZydisFormatter disas_formatter;
	ZydisFormatterInit(&disas_formatter, ZYDIS_FORMATTER_STYLE_INTEL);

	s_old_print_address = reinterpret_cast<ZydisFormatterFunc>(&ZydisFormatterPrintAddressAbsolute);
	ZydisFormatterSetHook(&disas_formatter, ZYDIS_FORMATTER_FUNC_PRINT_ADDRESS_ABS, (const void**)&s_old_print_address);
	s_old_print_disp = reinterpret_cast<ZydisFormatterFunc>(&ZydisFormatterPrintDisplacement);
	ZydisFormatterSetHook(&disas_formatter, ZYDIS_FORMATTER_FUNC_PRINT_DISP, (const void**)&s_old_print_disp);

#if 0
	const bool dump_block = (startpc == 0x00000000);
#elif 1
	const bool dump_block = true;
#else
	const bool dump_block = false;
#endif
#endif

	// Detect and handle self-modified code
	memory_protect_recompiled_code(startpc, (s_nEndBlock - startpc) >> 2u);

	// Skip Recompilation if sceMpegIsEnd Pattern detected
	const bool doRecompilation = !skipMPEG_By_Pattern(startpc) && !recSkipTimeoutLoop(timeout_reg, is_timeout_loop);

	if (doRecompilation)
	{
		// Finally: Generate x86 recompiled code!
		g_pCurInstInfo = s_pInstCache;
		g_eeCompareFlags = {};
		g_eeUnsignedLoad = {};
		s_use_windows.fill({});
		while (!g_branch && pc < s_nEndBlock)
		{
			if (loopTest && pc == loopTest)
			{
				// The original fallthrough charges the prefix separately, without an event test.
				s_loopPrefixCycles = scaleblockcycles();
				s_nBlockCycles = 0;
			}
#ifdef DUMP_BLOCKS
			if (dump_block)
			{
				DumpRecompiledInstruction(disas_decoder, disas_formatter);
			}
			else
			{
				recompileNextInstruction(false, false);
			}
#else
			recompileNextInstruction(false, false); // For the love of recursion, batman!
#endif
		}
	}

	pxAssert((pc - startpc) >> 2 <= 0xffff);
	s_pCurBlockEx->size = (pc - startpc) >> 2u;

	PublishCompiledBlock(startpc);

	EmitBlockBranch(startpc, willbranch3);

	pxAssert(xGetPtr() < SysMemory::GetEERecEnd());

	s_pCurBlockEx->x86size = static_cast<u32>(xGetPtr() - recPtr);

#if 0
	// Example: Dump both x86/EE code
	if (startpc == 0x456630) {
		iDumpBlock(s_pCurBlockEx->startpc, s_pCurBlockEx->size*4, s_pCurBlockEx->fnptr, s_pCurBlockEx->x86size);
	}
#endif
	Perf::ee.RegisterPC(Perf::CodeRegion{.data = recPtr, .size = s_pCurBlockEx->x86size}, s_pCurBlockEx->startpc);

	recPtr = xGetPtr();

	pxAssert((g_cpuHasConstReg & g_cpuFlushedConstReg) == g_cpuHasConstReg);

	s_pCurBlock = nullptr;
	s_pCurBlockEx = nullptr;
}

R5900cpu recCpu = {
	recReserve,
	recShutdown,

	recResetEE,
	recStep,
	recExecute,

	recSafeExitExecution,
	recCancelInstruction,
	recClear};
