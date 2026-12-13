// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "Common.h"
#include "ps2/HwInternal.h"
#include "IopHw.h"
#include "IopMem.h"
#include "vtlb.h"
#include "x86/iCore.h"
#include "x86/iR5900.h"

#include "common/Perf.h"

#include <bit>

using namespace vtlb_private;
using namespace x86Emitter;

// we need enough for a 32-bit jump forwards (5 bytes)
static constexpr u32 LOADSTORE_PADDING = 5;

//#define LOG_STORES

// Capture only registers a handler can clobber. The ABI predicate is
// constant for every index, so the compiler can omit nonvolatile reads.
static_assert(iREGCNT_GPR <= 16 && iREGCNT_XMM <= 16);

template <typename Register, typename Entry, size_t Count>
static u32 GetSpillMask(const Entry (&regs)[Count])
{
	u32 mask = 0;
	for (u32 i = 0; i < Count; ++i)
	{
		if (Register::IsCallerSaved(i) && regs[i].inuse)
		{
			mask |= 1u << i;
		}
	}
	return mask;
}

/*
	// Pseudo-Code For the following Dynarec Implementations -->

	u32 vmv = vmap[addr>>VTLB_PAGE_BITS].raw();
	sptr ppf=addr+vmv;
	if (!(ppf<0))
	{
		data[0]=*reinterpret_cast<DataType*>(ppf);
		if (DataSize==128)
			data[1]=*reinterpret_cast<DataType*>(ppf+8);
		return 0;
	}
	else
	{
		//has to: translate, find function, call function
		u32 hand=(u8)vmv;
		u32 paddr=(ppf-hand) << 1;
		//Console.WriteLn("Translated 0x%08X to 0x%08X",params addr,paddr);
		return reinterpret_cast<TemplateHelper<DataSize,false>::HandlerType*>(RWFT[TemplateHelper<DataSize,false>::sidx][0][hand])(paddr,data);
	}

	// And in ASM it looks something like this -->

	mov eax,ecx;
	shr eax,VTLB_PAGE_BITS;
	mov rax,[rax*wordsize+vmap];
	add rcx,rax;
	js _fullread;

	//these are wrong order, just an example ...
	mov [rax],ecx;
	mov ecx,[rdx];
	mov [rax+4],ecx;
	mov ecx,[rdx+4];
	mov [rax+4+4],ecx;
	mov ecx,[rdx+4+4];
	mov [rax+4+4+4+4],ecx;
	mov ecx,[rdx+4+4+4+4];
	///....

	jmp cont;
	_fullread:
	movzx eax,al;
	sub   ecx,eax;
	call [eax+stuff];
	cont:
	........

*/

#ifdef LOG_STORES
static std::FILE* logfile;
static bool CheckLogFile()
{
	if (!logfile)
		logfile = std::fopen("C:\\Dumps\\comp\\memlog.bad.txt", "wb");
	return (logfile != nullptr);
}

static void LogWrite(u32 addr, u64 val)
{
	if (!CheckLogFile())
		return;

	std::fprintf(logfile, "%08X @ %u: %llx\n", addr, cpuRegs.cycle, val);
	std::fflush(logfile);
}

static void PCSX2_VECTORCALL LogWriteQuad(u32 addr, __m128i val)
{
	if (!CheckLogFile())
		return;

	std::fprintf(logfile, "%08X @ %u: %llx %llx\n", addr, cpuRegs.cycle, val.m128i_u64[0], val.m128i_u64[1]);
	std::fflush(logfile);
}
#endif

namespace vtlb_private
{
	// ------------------------------------------------------------------------
	// Prepares eax and ecx for Direct or Indirect operations.
	//
	// A fault thunk owns the registers saved at the faulting instruction.
	// The compiler's current allocation table belongs to an unrelated block.
	template <bool backpatch = false>
	static void DynGen_PrepRegs(int addr_reg, int value_reg, u32 sz, bool xmm)
	{
		if constexpr (!backpatch)
		{
			_freeX86reg(arg1regd);
		}
		// A backpatched store can have its payload in the first ABI
		// register. Preserve it before placing the address there, including
		// the crossed case where the address occupies the second register.
		if (!xmm && value_reg == arg1reg.GetId())
		{
			if constexpr (!backpatch)
			{
				_freeX86reg(arg2regd);
			}

			if (addr_reg == arg2reg.GetId())
			{
				xMOV(eax, arg2regd);
				xMOV(arg2reg, arg1reg);
				xMOV(arg1regd, eax);
			}
			else
			{
				xMOV(arg2reg, arg1reg);
				xMOV(arg1regd, xRegister32(addr_reg));
			}
			value_reg = -1;
		}
		else
		{
			xMOV(arg1regd, xRegister32(addr_reg));
		}

		if (value_reg >= 0)
		{
			if (sz == 128)
			{
				pxAssert(xmm);
				if constexpr (!backpatch)
				{
					_freeXMMreg(xRegisterSSE::GetArgRegister(1, 0).GetId());
				}
				xMOVAPS(xRegisterSSE::GetArgRegister(1, 0), xRegisterSSE::GetInstance(value_reg));
			}
			else
			{
				if constexpr (!backpatch)
				{
					_freeX86reg(arg2regd);
				}
				if (xmm)
				{
					pxAssert(sz == 32 || sz == 64);
					if (sz == 64)
					{
						xMOVD(arg2reg, xRegisterSSE(value_reg));
					}
					else
					{
						xMOVD(arg2regd, xRegisterSSE(value_reg));
					}
				}
				else
				{
					xMOV(arg2reg, xRegister64(value_reg));
				}
			}
		}

		EE::Profiler.EmitMem(arg1regd.GetId());
		xMOV(eax, arg1regd);
		xSHR(eax, VTLB_PAGE_BITS);
		xMOV(rax, ptrNative[xComplexAddress(arg3reg, vtlbdata.vmap, rax * wordsize)]);
		xADD(arg1reg, rax);
	}

	// ------------------------------------------------------------------------
	static void DynGen_DirectRead(u32 bits, bool sign)
	{
		pxAssert(bits == 8 || bits == 16 || bits == 32 || bits == 64 || bits == 128);

		switch (bits)
		{
			case 8:
				if (sign)
					xMOVSX(rax, ptr8[arg1reg]);
				else
					xMOVZX(rax, ptr8[arg1reg]);
				break;

			case 16:
				if (sign)
					xMOVSX(rax, ptr16[arg1reg]);
				else
					xMOVZX(rax, ptr16[arg1reg]);
				break;

			case 32:
				if (sign)
					xMOVSX(rax, ptr32[arg1reg]);
				else
					xMOV(eax, ptr32[arg1reg]);
				break;

			case 64:
				xMOV(rax, ptr64[arg1reg]);
				break;

			case 128:
				xMOVAPS(xmm0, ptr128[arg1reg]);
				break;

				jNO_DEFAULT
		}
	}

	// ------------------------------------------------------------------------
	static void DynGen_DirectWrite(u32 bits)
	{
		switch (bits)
		{
			case 8:
				xMOV(ptr[arg1reg], xRegister8(arg2regd));
				break;

			case 16:
				xMOV(ptr[arg1reg], xRegister16(arg2regd));
				break;

			case 32:
				xMOV(ptr[arg1reg], arg2regd);
				break;

			case 64:
				xMOV(ptr[arg1reg], arg2reg);
				break;

			case 128:
				xMOVAPS(ptr[arg1reg], xRegisterSSE::GetArgRegister(1, 0));
				break;
		}
	}
} // namespace vtlb_private

static constexpr u32 INDIRECT_DISPATCHER_SIZE = 32;
static constexpr u32 INDIRECT_DISPATCHERS_SIZE = 2 * 5 * INDIRECT_DISPATCHER_SIZE;
static u8* m_IndirectDispatchers = nullptr;

// ------------------------------------------------------------------------
// mode        - 0 for read, 1 for write!
// operandsize - 0 thru 4 represents 8, 16, 32, 64, and 128 bits.
//
static u8* GetIndirectDispatcherPtr(int mode, int operandsize)
{
	return &m_IndirectDispatchers[(mode * 5 + operandsize) * INDIRECT_DISPATCHER_SIZE];
}

// Only indirect loads need to extend a C++ return value. Do this at the
// return site so the shared dispatcher can tail-call every handler.
static void ExtendHandlerResult(int bits, bool sign)
{
	switch (bits)
	{
		case 8:
			sign ? xMOVSX(rax, al) : xMOVZX(rax, al);
			break;
		case 16:
			sign ? xMOVSX(rax, ax) : xMOVZX(rax, ax);
			break;
		case 32:
			if (sign)
				xCDQE();
			else
				xMOVZX(rax, eax);
			break;
		default:
			break; // Wide loads already return the complete value.
	}
}

static u32 DmaWriteMask(VTLBVirtual mapping, u32 address);
static void EmitDmaWrite(u32 address, u32 mask, bool xmm, int value_reg);
static void EmitFaultingRegisterAccess(u32 address, u8* dispatcher, bool write, u32 bits);

template <typename GenDirectFn>
static void DynGen_HandlerTest(const GenDirectFn& gen_direct, int mode, int bits, bool sign = false, u32 fault_address = 0)
{
	int szidx = 0;
	switch (bits)
	{
		case 8:
			szidx = 0;
			break;
		case 16:
			szidx = 1;
			break;
		case 32:
			szidx = 2;
			break;
		case 64:
			szidx = 3;
			break;
		case 128:
			szidx = 4;
			break;
			jNO_DEFAULT;
	}
	xForwardJS8 to_handler;
	gen_direct();
	xForwardJump8 done;
	to_handler.SetTarget();
	u8* const dispatcher = GetIndirectDispatcherPtr(mode, szidx);
	if (fault_address && (mode ? bits == 32 : bits <= 64))
	{
		EmitFaultingRegisterAccess(fault_address, dispatcher, mode != 0, bits);
	}
	else
	{
		xFastCall(dispatcher);
	}
	if (!mode)
	{
		ExtendHandlerResult(bits, sign);
	}
	done.SetTarget();
}

// The caller has already set up the ABI argument registers, stack alignment
// and shadow space. Leave its return address in place for the handler.
static void DynGen_IndirectTlbDispatcher(int mode, int index)
{
	xMOVZX(eax, al);
	if (wordsize != 8)
	{
		xSUB(arg1regd, 0x80000000);
	}
	xSUB(arg1regd, eax);

	const sptr table = reinterpret_cast<sptr>(vtlbdata.RWFT[index][mode]);
	if (table == static_cast<s32>(table))
	{
		xJMP(ptrNative[(rax * wordsize) + table]);
	}
	else
	{
		xLEA(arg3reg, ptr[reinterpret_cast<void*>(table)]);
		xJMP(ptrNative[(rax * wordsize) + arg3reg]);
	}
}

// One-time initialization procedure.  Multiple subsequent calls during the lifespan of the
// process will be ignored.
//
void vtlb_DynGenDispatchers()
{
	m_IndirectDispatchers = xGetAlignedCallTarget();

	// clear the buffer to 0xcc (easier debugging).
	std::memset(m_IndirectDispatchers, 0xcc, INDIRECT_DISPATCHERS_SIZE);

	for (int mode = 0; mode < 2; ++mode)
	{
		for (int bits = 0; bits < 5; ++bits)
		{
			u8* const entry = GetIndirectDispatcherPtr(mode, bits);
			xSetPtr(entry);
			xSetTextPtr(R5900_TEXTPTR);
			DynGen_IndirectTlbDispatcher(mode, bits);
			pxAssert(x86Ptr <= entry + INDIRECT_DISPATCHER_SIZE);
		}
	}

	Perf::any.Register(Perf::CodeRegion{.data = m_IndirectDispatchers, .size = INDIRECT_DISPATCHERS_SIZE}, "TLB Dispatcher");

	xSetPtr(m_IndirectDispatchers + INDIRECT_DISPATCHERS_SIZE);
}

//////////////////////////////////////////////////////////////////////////////////////////
//                            Dynarec Load Implementations
// ------------------------------------------------------------------------
// Recompiled input registers:
//   ecx - source address to read from
//   Returns read value in eax.
int vtlb_DynGenReadNonQuad(u32 bits, bool sign, bool xmm, int addr_reg, vtlb_ReadRegAllocCallback dest_reg_alloc)
{
	pxAssume(bits <= 64);

	int x86_dest_reg;
	u32 fault_address = 0;
	if (!CHECK_FASTMEM || vtlb_IsFaultingPC(GetLoadStorePC(), &fault_address))
	{
		iFlushCall(FLUSH_FULLVTLB);

		DynGen_PrepRegs(addr_reg, -1, bits, xmm);
		DynGen_HandlerTest([bits, sign]() { DynGen_DirectRead(bits, sign); }, 0, bits, sign && bits < 64, fault_address);

		if (!xmm)
		{
			x86_dest_reg = dest_reg_alloc ? dest_reg_alloc() : (_freeX86reg(eax), eax.GetId());
			xMOV(xRegister64(x86_dest_reg), rax);
		}
		else
		{
			// we shouldn't be loading any FPRs which aren't 32bit..
			// we use MOVD here despite it being floating-point data, because we're going int->float reinterpret.
			pxAssert(bits == 32);
			x86_dest_reg = dest_reg_alloc ? dest_reg_alloc() : (_freeXMMreg(0), 0);
			xMOVDZX(xRegisterSSE(x86_dest_reg), eax);
		}

		return x86_dest_reg;
	}

	const u8* codeStart;
	const xAddressReg x86addr(addr_reg);
	if (!xmm)
	{
		x86_dest_reg = dest_reg_alloc ? dest_reg_alloc() : (_freeX86reg(eax), eax.GetId());
		codeStart = x86Ptr;
		const xRegister64 x86reg(x86_dest_reg);
		switch (bits)
		{
			case 8:
				sign ? xMOVSX(x86reg, ptr8[RFASTMEMBASE + x86addr]) : xMOVZX(xRegister32(x86reg), ptr8[RFASTMEMBASE + x86addr]);
				break;
			case 16:
				sign ? xMOVSX(x86reg, ptr16[RFASTMEMBASE + x86addr]) : xMOVZX(xRegister32(x86reg), ptr16[RFASTMEMBASE + x86addr]);
				break;
			case 32:
				sign ? xMOVSX(x86reg, ptr32[RFASTMEMBASE + x86addr]) : xMOV(xRegister32(x86reg), ptr32[RFASTMEMBASE + x86addr]);
				break;
			case 64:
				xMOV(x86reg, ptr64[RFASTMEMBASE + x86addr]);
				break;

				jNO_DEFAULT
		}
	}
	else
	{
		pxAssert(bits == 32);
		x86_dest_reg = dest_reg_alloc ? dest_reg_alloc() : (_freeXMMreg(0), 0);
		codeStart = x86Ptr;
		const xRegisterSSE xmmreg(x86_dest_reg);
		xMOVSSZX(xmmreg, ptr32[RFASTMEMBASE + x86addr]);
	}

	const u32 padding = LOADSTORE_PADDING - std::min<u32>(static_cast<u32>(x86Ptr - codeStart), 5);
	for (u32 i = 0; i < padding; i++)
		xNOP();

	vtlb_AddLoadStoreInfo((uptr)codeStart, static_cast<u32>(x86Ptr - codeStart),
		GetLoadStorePC(), GetSpillMask<xRegisterBase>(x86regs), GetSpillMask<xRegisterSSE>(xmmregs),
		static_cast<u8>(addr_reg), static_cast<u8>(x86_dest_reg),
		static_cast<u8>(bits), sign, true, xmm);

	return x86_dest_reg;
}

// ------------------------------------------------------------------------
// Recompiled input registers:
//   ecx - source address to read from
//   Returns read value in eax.
//
// TLB lookup is performed in const, with the assumption that the COP0/TLB will clear the
// recompiler if the TLB is changed.
//
// Page handlers can change when mappings change. Only bypass an exact
// match for the requested width, and never bypass development tracing.
struct DMAReadHandlers
{
	vtlbMemR8FP* byte;
	vtlbMemR16FP* half;
	vtlbMemR32FP* word;
	vtlbMemR64FP* wide;
};

template <uint Page>
static constexpr DMAReadHandlers dmaReads = {hwRead8<Page>, hwRead16<Page>, hwRead32<Page>, hwRead64<Page>};

static bool IsPlainIntcRead(const VTLBVirtual mapping, u32 address, u32 bits)
{
	const u32 reg = address & ~3u;
	if (IsDevBuild)
	{
		return false;
	}
	const bool interrupt_register = reg == INTC_STAT || reg == INTC_MASK;
	if (!interrupt_register)
	{
		return false;
	}
	if ((address & (bits / 8 - 1)) != 0)
	{
		return false;
	}

	// Only halfword and word STAT polling can advance the event clock.
	// Mask reads remain plain even when the polling shortcut is installed.
	switch (bits)
	{
		case 8:
			return mapping.assumeHandler<8, false>() == hwRead8<0x0f>;
		case 16:
		{
			vtlbMemR16FP* const handler = mapping.assumeHandler<16, false>();
			return handler == hwRead16<0x0f> || (reg == INTC_MASK && handler == hwRead16_page_0F_INTC_HACK);
		}
		case 32:
		{
			vtlbMemR32FP* const handler = mapping.assumeHandler<32, false>();
			return handler == hwRead32<0x0f> || (reg == INTC_MASK && handler == hwRead32_page_0F_INTC_HACK);
		}
		case 64:
			return mapping.assumeHandler<64, false>() == hwRead64<0x0f>;
		default:
			return false;
	}
}

static bool IsPlainDMARead(const VTLBVirtual mapping, const u32 address, const u32 bits)
{
	if (IsDevBuild)
	{
		return false;
	}
	if (address - D0_CHCR >= INTC_STAT - D0_CHCR)
	{
		return false;
	}
	if ((address & (bits / 8 - 1)) != 0)
	{
		return false;
	}
	// Subword reads also go through the VIF1 FIFO adjustment.
	if ((address & ~3u) == D1_CHCR + 0x10)
	{
		return false;
	}
	static constexpr DMAReadHandlers handlers[] = {
		dmaReads<8>, dmaReads<9>, dmaReads<10>, dmaReads<11>, dmaReads<12>, dmaReads<13>, dmaReads<14>};
	const DMAReadHandlers& page = handlers[(address - D0_CHCR) >> VTLB_PAGE_BITS];
	switch (bits)
	{
		case 8:
			return mapping.assumeHandler<8, false>() == page.byte;
		case 16:
			return mapping.assumeHandler<16, false>() == page.half;
		case 32:
			return mapping.assumeHandler<32, false>() == page.word;
		case 64:
			return mapping.assumeHandler<64, false>() == page.wide;
		default:
			return false;
	}
}

bool IsPlainDmaChannelRead(u32 address, u32 bits)
{
	const VTLBVirtual mapping = vtlbdata.vmap[address >> VTLB_PAGE_BITS];
	if (!mapping.isHandler(address))
	{
		return false;
	}
	const u32 paddr = mapping.assumeHandlerGetPAddr(address);
	switch (paddr & ~3u)
	{
		case DMAC_STAT:
		case D0_CHCR:
		case D1_CHCR:
		case D2_CHCR:
		case D3_CHCR:
		case D4_CHCR:
		case D5_CHCR:
		case D6_CHCR:
		case D7_CHCR:
		case D8_CHCR:
		case D9_CHCR:
			return IsPlainDMARead(mapping, paddr, bits);
		default:
			return false;
	}
}

static bool IsStableBusRead(const VTLBVirtual mapping, u32 address, u32 bits)
{
	// STAT polling can acquire a different callback without a new handler ID.
	return IsPlainDMARead(mapping, address, bits) ||
	       ((address & ~3u) == INTC_MASK && IsPlainIntcRead(mapping, address, bits));
}

// Keep the live VTLB translation. Reuse a direct register access
// only if both the handler and its translated bus address still match.
static void EmitFaultingRegisterAccess(u32 address, u8* dispatcher, bool write, u32 bits)
{
	const VTLBVirtual mapping = vtlbdata.vmap[address >> VTLB_PAGE_BITS];
	if (!mapping.isHandler(address))
	{
		xFastCall(dispatcher);
		return;
	}

	const u32 paddr = mapping.assumeHandlerGetPAddr(address);
	const u32 mask = write ? DmaWriteMask(mapping, paddr) : 0;
	const bool plain_read = !write && IsStableBusRead(mapping, paddr, bits);
	if (!mask && !plain_read)
	{
		xFastCall(dispatcher);
		return;
	}

	const u8 id = mapping.assumeHandlerGetID();
	xCMP(al, id);
	xForwardJNZ8 different_handler;
	xCMP(arg1regd, paddr + id);
	xForwardJNZ8 different_address;
	if (write)
	{
		EmitDmaWrite(paddr, mask, false, arg2regd.GetId());
	}
	else if (bits == 8)
	{
		xMOVZX(eax, ptr8[&psHu8(paddr)]);
	}
	else if (bits == 16)
	{
		xMOVZX(eax, ptr16[&psHu16(paddr)]);
	}
	else
	{
		// A 64-bit read of either register bank returns a zero-extended word.
		xMOV(eax, ptr32[&psHu32(paddr)]);
	}
	xForwardJump8 done;
	different_address.SetTarget();
	// A shared polling routine can read CHCR, MADR and QWC through
	// the same instruction. Keep its first address as the short path.
	// VIF1 has a synthesized FIFO read, so never widen that page.
	const u32 page = paddr & ~0xfffu;
	if (!write && bits == 32 && page >= D0_CHCR && page < INTC_STAT && page != D1_CHCR)
	{
		const xRegister32 offset(arg3reg);
		xLEA(offset, ptr[arg1reg - static_cast<s32>(page + id)], true);
		// The live handler ID matched above. Reject unaligned reads,
		// underflow and any translation outside this physical page.
		xTEST(offset, static_cast<s32>(~0xffcu));
		xForwardJNZ8 other_page;
		xLEA(rax, ptr[&psHu32(page)]);
		xMOV(eax, ptr32[rax + arg3reg]);
		xForwardJump8 page_done;
		other_page.SetTarget();
		different_handler.SetTarget();
		xFastCall(dispatcher);
		page_done.SetTarget();
	}
	else
	{
		different_handler.SetTarget();
		xFastCall(dispatcher);
	}
	done.SetTarget();
}

static void EmitIntegerRead(u32 bits, bool sign, uptr pointer, int reg)
{
	const xRegister64 dst(reg);
	const xRegister32 low(reg);
	switch (bits)
	{
		case 8:
			sign ? xMOVSX(dst, ptr8[reinterpret_cast<u8*>(pointer)]) : xMOVZX(low, ptr8[reinterpret_cast<u8*>(pointer)]);
			break;
		case 16:
			sign ? xMOVSX(dst, ptr16[reinterpret_cast<u16*>(pointer)]) : xMOVZX(low, ptr16[reinterpret_cast<u16*>(pointer)]);
			break;
		case 32:
			sign ? xMOVSX(dst, ptr32[reinterpret_cast<u32*>(pointer)]) : xMOV(low, ptr32[reinterpret_cast<u32*>(pointer)]);
			break;
		case 64:
			xMOV(dst, ptr64[reinterpret_cast<u64*>(pointer)]);
			break;
		default:
			pxFailRel("Invalid scalar read width");
	}
}

static int EmitScalarRead(u32 bits, bool sign, bool xmm, uptr pointer, vtlb_ReadRegAllocCallback allocate)
{
	if (xmm)
	{
		pxAssert(bits == 32);
		const int reg = allocate ? allocate() : (_freeXMMreg(0), 0);
		xMOVSSZX(xRegisterSSE(reg), ptr32[reinterpret_cast<float*>(pointer)]);
		return reg;
	}

	const int reg = allocate ? allocate() : (_freeX86reg(eax), eax.GetId());
	EmitIntegerRead(bits, sign, pointer, reg);
	return reg;
}

// The constant address path already binds its handler at compile time.
// Mirror IntCHackCheck without spilling the live guest registers for a call.
// Dynamic mappings still use the dispatcher because their callback can change.
static bool IsIntcPoll(const VTLBVirtual mapping, u32 address, u32 bits)
{
	if (IsDevBuild)
	{
		return false;
	}
	if ((address & ~3u) != INTC_STAT)
	{
		return false;
	}
	switch (bits)
	{
		case 32:
			return address == INTC_STAT && mapping.assumeHandler<32, false>() == hwRead32_page_0F_INTC_HACK;
		case 16:
			return !(address & 1u) && mapping.assumeHandler<16, false>() == hwRead16_page_0F_INTC_HACK;
		default:
			return false;
	}
}

static void EmitIntcPoll()
{
	xTEST(ptr32[&psxHu32(HW_ICFG)], 1 << 3);
	xForwardJNZ8 ps1;
	xMOV(rax, ptr64[&cpuRegs.cycle]);
	xSUB(rax, ptr64[&cpuRegs.lastEventCycle]);
	xCMP(rax, 8);
	xForwardJBE8 recent;

	// The signed test is on the wrapped difference, not the two counters.
	xMOV(rax, ptr64[&cpuRegs.nextEventCycle]);
	xSUB(rax, ptr64[&cpuRegs.cycle]);
	xTEST(rax, rax);
	xForwardJLE8 due;
	xMOV(rax, ptr64[&cpuRegs.nextEventCycle]);
	xMOV(ptr64[&cpuRegs.cycle], rax);
	due.SetTarget();
	recent.SetTarget();
	ps1.SetTarget();
}

int vtlb_DynGenReadNonQuad_Const(u32 bits, bool sign, bool xmm, u32 addr_const, vtlb_ReadRegAllocCallback dest_reg_alloc)
{
	EE::Profiler.EmitConstMem(addr_const);
	const VTLBVirtual vmv = vtlbdata.vmap[addr_const >> VTLB_PAGE_BITS];
	if (!vmv.isHandler(addr_const))
	{
		return EmitScalarRead(bits, sign, xmm, vmv.assumePtr(addr_const), dest_reg_alloc);
	}

	const u32 paddr = vmv.assumeHandlerGetPAddr(addr_const);
	if (IsIntcPoll(vmv, paddr, bits))
	{
		EmitIntcPoll();
		return EmitScalarRead(bits, sign, xmm, reinterpret_cast<uptr>(&psHu8(paddr)), dest_reg_alloc);
	}
	const bool direct_read = IsPlainIntcRead(vmv, paddr, bits) || IsPlainDMARead(vmv, paddr, bits);
	if (direct_read)
	{
		// Both register banks return one zero-extended word even for a wide load.
		const bool wide = bits == 64;
		return EmitScalarRead(wide ? 32 : bits, !wide && sign, xmm, reinterpret_cast<uptr>(&psHu8(paddr)), dest_reg_alloc);
	}

	int x86_dest_reg;
	const int szidx = std::countr_zero(bits) - 3;
	iFlushCall(FLUSH_FULLVTLB);
	xFastCall(vmv.assumeHandlerGetRaw(szidx, false), paddr);

	if (!xmm)
	{
		x86_dest_reg = dest_reg_alloc ? dest_reg_alloc() : (_freeX86reg(eax), eax.GetId());
		switch (bits)
		{
				// save REX prefix by using 32bit dest for zext
			case 8:
				sign ? xMOVSX(xRegister64(x86_dest_reg), al) : xMOVZX(xRegister32(x86_dest_reg), al);
				break;

			case 16:
				sign ? xMOVSX(xRegister64(x86_dest_reg), ax) : xMOVZX(xRegister32(x86_dest_reg), ax);
				break;

			case 32:
				sign ? xMOVSX(xRegister64(x86_dest_reg), eax) : xMOVZX(xRegister64(x86_dest_reg), eax);
				break;

			case 64:
				xMOV(xRegister64(x86_dest_reg), rax);
				break;
		}
	}
	else
	{
		x86_dest_reg = dest_reg_alloc ? dest_reg_alloc() : (_freeXMMreg(0), 0);
		xMOVDZX(xRegisterSSE(x86_dest_reg), eax);
	}
	return x86_dest_reg;
}

int vtlb_DynGenReadQuad(u32 bits, int addr_reg, vtlb_ReadRegAllocCallback dest_reg_alloc)
{
	pxAssume(bits == 128);

	if (!CHECK_FASTMEM || vtlb_IsFaultingPC(GetLoadStorePC()))
	{
		iFlushCall(FLUSH_FULLVTLB);

		DynGen_PrepRegs(arg1regd.GetId(), -1, bits, true);
		DynGen_HandlerTest([bits]() { DynGen_DirectRead(bits, false); }, 0, bits);

		const int reg = dest_reg_alloc ? dest_reg_alloc() : (_freeXMMreg(0), 0); // Handler returns in xmm0
		if (reg >= 0)
			xMOVAPS(xRegisterSSE(reg), xmm0);

		return reg;
	}

	const int reg = dest_reg_alloc ? dest_reg_alloc() : (_freeXMMreg(0), 0); // Handler returns in xmm0
	const u8* codeStart = x86Ptr;

	xMOVAPS(xRegisterSSE(reg), ptr128[RFASTMEMBASE + arg1reg]);

	const u32 padding = LOADSTORE_PADDING - std::min<u32>(static_cast<u32>(x86Ptr - codeStart), 5);
	for (u32 i = 0; i < padding; i++)
		xNOP();

	vtlb_AddLoadStoreInfo((uptr)codeStart, static_cast<u32>(x86Ptr - codeStart),
		GetLoadStorePC(), GetSpillMask<xRegisterBase>(x86regs), GetSpillMask<xRegisterSSE>(xmmregs),
		static_cast<u8>(arg1reg.GetId()), static_cast<u8>(reg),
		static_cast<u8>(bits), false, true, true);

	return reg;
}


// ------------------------------------------------------------------------
// TLB lookup is performed in const, with the assumption that the COP0/TLB will clear the
// recompiler if the TLB is changed.
int vtlb_DynGenReadQuad_Const(u32 bits, u32 addr_const, vtlb_ReadRegAllocCallback dest_reg_alloc)
{
	pxAssert(bits == 128);

	EE::Profiler.EmitConstMem(addr_const);

	int reg;
	auto vmv = vtlbdata.vmap[addr_const >> VTLB_PAGE_BITS];
	if (!vmv.isHandler(addr_const))
	{
		void* ppf = reinterpret_cast<void*>(vmv.assumePtr(addr_const));
		reg = dest_reg_alloc ? dest_reg_alloc() : (_freeXMMreg(0), 0);
		if (reg >= 0)
			xMOVAPS(xRegisterSSE(reg), ptr128[ppf]);
	}
	else
	{
		// has to: translate, find function, call function
		u32 paddr = vmv.assumeHandlerGetPAddr(addr_const);

		const int szidx = 4;
		iFlushCall(FLUSH_FULLVTLB);
		xFastCall(vmv.assumeHandlerGetRaw(szidx, 0), paddr);

		reg = dest_reg_alloc ? dest_reg_alloc() : (_freeXMMreg(0), 0);
		xMOVAPS(xRegisterSSE(reg), xmm0);
	}

	return reg;
}

//////////////////////////////////////////////////////////////////////////////////////////
//                            Dynarec Store Implementations

#ifdef LOG_STORES
static void EmitVectorStoreLog(u32 sz, int value_reg)
{
	xSUB(rsp, 32 + 32);
	xMOVAPS(ptr[rsp + 32], xRegisterSSE::GetInstance(value_reg));
	xMOVAPS(ptr[rsp + 48], xRegisterSSE::GetArgRegister(1, 0));
	if (sz < 128)
	{
		xPSHUF.D(xRegisterSSE::GetArgRegister(1, 0), xRegisterSSE::GetInstance(value_reg), 0);
	}
	else
	{
		xMOVAPS(xRegisterSSE::GetArgRegister(1, 0), xRegisterSSE::GetInstance(value_reg));
	}
	xFastCall((void*)LogWriteQuad);
	xMOVAPS(xRegisterSSE::GetArgRegister(1, 0), ptr[rsp + 48]);
	xMOVAPS(xRegisterSSE::GetInstance(value_reg), ptr[rsp + 32]);
	xADD(rsp, 32 + 32);
}

static void EmitStoreLog(u32 sz, bool xmm, int addr_reg, int value_reg)
{
	xSUB(rsp, 16 * 16);
	for (u32 i = 0; i < 16; i++)
	{
		xMOVAPS(ptr[rsp + i * 16], xRegisterSSE::GetInstance(i));
	}
	for (const auto& reg : {rbx, rcx, rdx, rsi, rdi, r8, r9, r10, r11, r12, r13, r14, r15, rbp})
	{
		xPUSH(reg);
	}

	xPUSH(xRegister64(addr_reg));
	xPUSH(xRegister64(value_reg));
	xPUSH(arg1reg);
	xPUSH(arg2reg);
	xMOV(arg1regd, xRegister32(addr_reg));
	if (xmm)
	{
		EmitVectorStoreLog(sz, value_reg);
	}
	else
	{
		xMOV(arg2reg, xRegister64(value_reg));
		if (sz == 8)
		{
			xAND(arg2regd, 0xFF);
		}
		else if (sz == 16)
		{
			xAND(arg2regd, 0xFFFF);
		}
		else if (sz == 32)
		{
			xAND(arg2regd, -1);
		}
		xSUB(rsp, 32);
		xFastCall((void*)LogWrite);
		xADD(rsp, 32);
	}
	xPOP(arg2reg);
	xPOP(arg1reg);
	xPOP(xRegister64(value_reg));
	xPOP(xRegister64(addr_reg));

	for (const auto& reg : {rbp, r15, r14, r13, r12, r11, r10, r9, r8, rdi, rsi, rdx, rcx, rbx})
	{
		xPOP(reg);
	}

	for (u32 i = 0; i < 16; i++)
	{
		xMOVAPS(xRegisterSSE::GetInstance(i), ptr[rsp + i * 16]);
	}
	xADD(rsp, 16 * 16);
}
#endif

static void EmitImmediateWrite(u32 sz, const xAddressReg& vaddr_reg, s32 value)
{
	switch (sz)
	{
		case 8:
			xMOV(ptr8[RFASTMEMBASE + vaddr_reg], static_cast<u8>(value));
			break;
		case 16:
			xMOV(ptr16[RFASTMEMBASE + vaddr_reg], static_cast<u16>(value));
			break;
		case 32:
			xMOV(ptr32[RFASTMEMBASE + vaddr_reg], value);
			break;
		case 64:
			xMOV(ptr64[RFASTMEMBASE + vaddr_reg], value);
			break;
			jNO_DEFAULT
	}
}
static u32 StoreLiteralBytes(u32 bits)
{
	return std::min(bits / 8u, 4u);
}


static void EmitRegisterWrite(u32 sz, bool xmm, const xAddressReg& vaddr_reg, int value_reg)
{
	if (!xmm)
	{
		switch (sz)
		{
			case 8:
				xMOV(ptr8[RFASTMEMBASE + vaddr_reg], xRegister8(xRegister32(value_reg)));
				break;
			case 16:
				xMOV(ptr16[RFASTMEMBASE + vaddr_reg], xRegister16(value_reg));
				break;
			case 32:
				xMOV(ptr32[RFASTMEMBASE + vaddr_reg], xRegister32(value_reg));
				break;
			case 64:
				xMOV(ptr64[RFASTMEMBASE + vaddr_reg], xRegister64(value_reg));
				break;

				jNO_DEFAULT
		}
	}
	else
	{
		pxAssert(sz == 32 || sz == 64 || sz == 128);
		switch (sz)
		{
			case 32:
				xMOVSS(ptr32[RFASTMEMBASE + vaddr_reg], xRegisterSSE(value_reg));
				break;
			case 64:
				xMOVQ(ptr64[RFASTMEMBASE + vaddr_reg], xRegisterSSE(value_reg));
				break;
			case 128:
				xMOVAPS(ptr128[RFASTMEMBASE + vaddr_reg], xRegisterSSE(value_reg));
				break;

				jNO_DEFAULT
		}
	}
}

void vtlb_DynGenWrite(u32 sz, bool xmm, int addr_reg, int value_reg, std::optional<s32> immediate)
{
	pxAssert(!immediate || (!xmm && sz <= 64 && value_reg == arg2reg.GetId() && addr_reg != value_reg));
#ifdef LOG_STORES
	if (immediate)
	{
		xMOV(arg2reg, *immediate);
	}
	EmitStoreLog(sz, xmm, addr_reg, value_reg);
#endif

	u32 fault_address = 0;
	if (!CHECK_FASTMEM || vtlb_IsFaultingPC(GetLoadStorePC(), &fault_address))
	{
		iFlushCall(FLUSH_FULLVTLB);

		if (immediate)
		{
			xMOV(arg2reg, *immediate);
		}
		DynGen_PrepRegs(addr_reg, value_reg, sz, xmm);
		DynGen_HandlerTest([sz]() { DynGen_DirectWrite(sz); }, 1, sz, false, fault_address);
		return;
	}

	const u8* codeStart = x86Ptr;

	const xAddressReg vaddr_reg(addr_reg);
	u8 immediate_offset = 0;
	if (immediate)
	{
		EmitImmediateWrite(sz, vaddr_reg, *immediate);
		// MOV ends with its little-endian literal. Record its offset before
		// padding so a fault can recover it without decoding the address.
		immediate_offset = static_cast<u8>((x86Ptr - codeStart) - StoreLiteralBytes(sz));
		pxAssert(immediate_offset != 0);
	}
	else
	{
		EmitRegisterWrite(sz, xmm, vaddr_reg, value_reg);
	}

	const u32 padding = LOADSTORE_PADDING - std::min<u32>(static_cast<u32>(x86Ptr - codeStart), 5);
	for (u32 i = 0; i < padding; i++)
	{
		xNOP();
	}

	vtlb_AddLoadStoreInfo((uptr)codeStart, static_cast<u32>(x86Ptr - codeStart),
		GetLoadStorePC(), GetSpillMask<xRegisterBase>(x86regs), GetSpillMask<xRegisterSSE>(xmmregs),
		static_cast<u8>(addr_reg), static_cast<u8>(value_reg),
		static_cast<u8>(sz), false, false, xmm, immediate_offset);
}


// ------------------------------------------------------------------------
// Generates code for a store instruction, where the address is a known constant.
// TLB lookup is performed in const, with the assumption that the COP0/TLB will clear the
// recompiler if the TLB is changed.
// Match dmacWrite32. A zero mask sends the write through the handler,
// including channel starts, busy-channel compatibility and tracing.
static u32 DmaWriteMask(const VTLBVirtual mapping, const u32 address)
{
	if (IsDevBuild)
	{
		return 0;
	}
	if (CHECK_DMABUSYHACK)
	{
		return 0;
	}
	if (address - D0_CHCR >= DMAC_CTRL - D0_CHCR)
	{
		return 0;
	}

	static constexpr decltype(&hwWrite32<8>) handlers[] = {
		hwWrite32<8>, hwWrite32<9>, hwWrite32<10>, hwWrite32<11>, hwWrite32<12>, hwWrite32<13>};
	if (mapping.assumeHandler<32, true>() != handlers[(address - D0_CHCR) >> VTLB_PAGE_BITS])
	{
		return 0;
	}

	switch (address)
	{
		case D0_MADR:
		case D0_TADR:
		case D1_MADR:
		case D1_TADR:
		case D2_MADR:
		case D2_TADR:
		case D3_MADR:
		case D4_MADR:
		case D4_TADR:
		case D5_MADR:
		case D6_MADR:
		case D6_TADR:
		case D7_MADR:
		case D9_TADR:
			return 0xffffffffu;
		case D0_QWC:
		case D1_QWC:
		case D2_QWC:
		case D3_QWC:
		case D4_QWC:
		case D5_QWC:
		case D6_QWC:
		case D7_QWC:
		case D8_QWC:
		case D9_QWC:
			return 0xffffu;
		case D8_MADR:
		case D9_MADR:
			return 0x7fffffffu;
		case D8_SADR:
		case D9_SADR:
			return 0x3ff0u;
		default:
			return 0;
	}
}

static void EmitDmaWrite(u32 address, u32 mask, bool xmm, int value_reg)
{
	if (mask == 0xffffffffu)
	{
		if (xmm)
		{
			xMOVSS(ptr[&psHu32(address)], xRegisterSSE(value_reg));
		}
		else
		{
			xMOV(ptr32[&psHu32(address)], xRegister32(value_reg));
		}
		return;
	}

	// EAX is reserved scratch. Keep the guest source intact.
	if (xmm)
	{
		xMOVD(eax, xRegisterSSE(value_reg));
	}
	else
	{
		xMOV(eax, xRegister32(value_reg));
	}
	xAND(eax, mask);
	xMOV(ptr32[&psHu32(address)], eax);
}

// Fold a known scalar store only when the same constant-address path
// could write directly. MMIO with side effects still needs the handler.
bool vtlb_TryWriteImmediate(u32 bits, u32 address, s64 value)
{
#ifdef LOG_STORES
	return false;
#else
	if (bits == 64 && value != static_cast<s32>(value))
	{
		return false;
	}

	const auto mapping = vtlbdata.vmap[address >> VTLB_PAGE_BITS];
	if (mapping.isHandler(address))
	{
		if (bits != 32)
		{
			return false;
		}
		const u32 physical = mapping.assumeHandlerGetPAddr(address);
		const u32 mask = DmaWriteMask(mapping, physical);
		if (!mask)
		{
			return false;
		}

		EE::Profiler.EmitConstMem(address);
		xMOV(ptr32[&psHu32(physical)], static_cast<u32>(value) & mask);
		return true;
	}

	EE::Profiler.EmitConstMem(address);
	void* const destination = reinterpret_cast<void*>(mapping.assumePtr(address));
	switch (bits)
	{
		case 8:
			xMOV(ptr8[destination], static_cast<u8>(value));
			break;
		case 16:
			xMOV(ptr16[destination], static_cast<u16>(value));
			break;
		case 32:
			xMOV(ptr32[destination], static_cast<u32>(value));
			break;
		case 64:
			xMOV(ptr64[destination], value);
			break;
		default:
			return false;
	}
	return true;
#endif
}

void vtlb_DynGenWrite_Const(u32 bits, bool xmm, u32 addr_const, int value_reg)
{
	EE::Profiler.EmitConstMem(addr_const);

#ifdef LOG_STORES
	{
		xSUB(rsp, 16 * 16);
		for (u32 i = 0; i < 16; i++)
			xMOVAPS(ptr[rsp + i * 16], xRegisterSSE::GetInstance(i));
		for (const auto& reg : {rbx, rcx, rdx, rsi, rdi, r8, r9, r10, r11, r12, r13, r14, r15, rbp})
			xPUSH(reg);

		xPUSH(xRegister64(value_reg));
		xPUSH(xRegister64(value_reg));
		xPUSH(arg1reg);
		xPUSH(arg2reg);
		xMOV(arg1reg, addr_const);
		if (xmm)
		{
			xSUB(rsp, 32 + 32);
			xMOVAPS(ptr[rsp + 32], xRegisterSSE::GetInstance(value_reg));
			xMOVAPS(ptr[rsp + 48], xRegisterSSE::GetArgRegister(1, 0));
			if (bits < 128)
				xPSHUF.D(xRegisterSSE::GetArgRegister(1, 0), xRegisterSSE::GetInstance(value_reg), 0);
			else
				xMOVAPS(xRegisterSSE::GetArgRegister(1, 0), xRegisterSSE::GetInstance(value_reg));
			xFastCall((void*)LogWriteQuad);
			xMOVAPS(xRegisterSSE::GetArgRegister(1, 0), ptr[rsp + 48]);
			xMOVAPS(xRegisterSSE::GetInstance(value_reg), ptr[rsp + 32]);
			xADD(rsp, 32 + 32);
		}
		else
		{
			xMOV(arg2reg, xRegister64(value_reg));
			if (bits == 8)
				xAND(arg2regd, 0xFF);
			else if (bits == 16)
				xAND(arg2regd, 0xFFFF);
			else if (bits == 32)
				xAND(arg2regd, -1);
			xSUB(rsp, 32);
			xFastCall((void*)LogWrite);
			xADD(rsp, 32);
		}
		xPOP(arg2reg);
		xPOP(arg1reg);
		xPOP(xRegister64(value_reg));
		xPOP(xRegister64(value_reg));

		for (const auto& reg : {rbp, r15, r14, r13, r12, r11, r10, r9, r8, rdi, rsi, rdx, rcx, rbx})
			xPOP(reg);

		for (u32 i = 0; i < 16; i++)
			xMOVAPS(xRegisterSSE::GetInstance(i), ptr[rsp + i * 16]);
		xADD(rsp, 16 * 16);
	}
#endif

	auto vmv = vtlbdata.vmap[addr_const >> VTLB_PAGE_BITS];
	if (!vmv.isHandler(addr_const))
	{
		auto ppf = vmv.assumePtr(addr_const);
		if (!xmm)
		{
			switch (bits)
			{
				case 8:
					xMOV(ptr[(void*)ppf], xRegister8(xRegister32(value_reg)));
					break;

				case 16:
					xMOV(ptr[(void*)ppf], xRegister16(value_reg));
					break;

				case 32:
					xMOV(ptr[(void*)ppf], xRegister32(value_reg));
					break;

				case 64:
					xMOV(ptr64[(void*)ppf], xRegister64(value_reg));
					break;

					jNO_DEFAULT
			}
		}
		else
		{
			switch (bits)
			{
				case 32:
					xMOVSS(ptr[(void*)ppf], xRegisterSSE(value_reg));
					break;

				case 64:
					xMOVQ(ptr64[reinterpret_cast<void*>(ppf)], xRegisterSSE(value_reg));
					break;

				case 128:
					xMOVAPS(ptr128[(void*)ppf], xRegisterSSE(value_reg));
					break;

					jNO_DEFAULT
			}
		}
	}
	else
	{
		// has to: translate, find function, call function
		const u32 paddr = vmv.assumeHandlerGetPAddr(addr_const);
		const u32 mask = bits == 32 ? DmaWriteMask(vmv, paddr) : 0;
		if (mask)
		{
			EmitDmaWrite(paddr, mask, xmm, value_reg);
			return;
		}

		const int szidx = std::countr_zero(bits) - 3;
		iFlushCall(FLUSH_FULLVTLB);

		_freeX86reg(arg1regd);
		xMOV(arg1regd, paddr);
		if (bits == 128)
		{
			pxAssert(xmm);
			const xRegisterSSE argreg(xRegisterSSE::GetArgRegister(1, 0));
			_freeXMMreg(argreg.GetId());
			xMOVAPS(argreg, xRegisterSSE(value_reg));
		}
		else if (xmm)
		{
			pxAssert(bits == 32 || bits == 64);
			_freeX86reg(arg2regd);
			if (bits == 64)
			{
				xMOVD(arg2reg, xRegisterSSE(value_reg));
			}
			else
			{
				xMOVD(arg2regd, xRegisterSSE(value_reg));
			}
		}
		else
		{
			_freeX86reg(arg2regd);
			xMOV(arg2reg, xRegister64(value_reg));
		}

		xFastCall(vmv.assumeHandlerGetRaw(szidx, true));
	}
}

//////////////////////////////////////////////////////////////////////////////////////////
//							Extra Implementations

//   ecx - virtual address
//   Returns physical address in eax.
//   Clobbers edx
void vtlb_DynV2P()
{
	xMOV(eax, ecx);
	xAND(ecx, VTLB_PAGE_MASK); // vaddr & VTLB_PAGE_MASK

	xSHR(eax, VTLB_PAGE_BITS);
	xMOV(eax, ptr[xComplexAddress(rdx, vtlbdata.ppmap, rax * 4)]); // vtlbdata.ppmap[vaddr >> VTLB_PAGE_BITS];

	xOR(eax, ecx);
}

#ifndef eeProfileProg
// One load instruction often polls several fields of the same channel.
// Validate all 64 address bits before using the guest index in a host address.
static void EmitDmaPageRead(u32 page, u32 physical, int addr_reg, int data_reg, u32 bits, bool sign, const xAddressReg& temp)
{
	const xAddressReg index(addr_reg);
	const xRegister64 dst(data_reg);
	const xRegister32 low(data_reg);
	const sptr bias = reinterpret_cast<sptr>(&psHu8(physical & ~VTLB_PAGE_MASK)) - static_cast<sptr>(page);
	xMOV64(temp, bias);
	if (bits == 8)
	{
		sign ? xMOVSX(dst, ptr8[temp + index]) : xMOVZX(low, ptr8[temp + index]);
	}
	else if (bits == 16)
	{
		sign ? xMOVSX(dst, ptr16[temp + index]) : xMOVZX(low, ptr16[temp + index]);
	}
	else if (bits == 32 && sign)
	{
		xMOVSX(dst, ptr32[temp + index]);
	}
	else
	{
		xMOV(low, ptr32[temp + index]); // Wide DMA loads zero-extend the word.
	}
}

// Skip the spill frame on repeat accesses to plain bus registers.
// The caller supplies a dead scratch register. A miss must leave all
// inputs intact for the general path, including the original address.
static void EmitBackpatchBusAccess(u32 address, int addr_reg, int data_reg, u32 bits, bool sign, bool load, int scratch, uptr resume)
{
	const VTLBVirtual* const entry = &vtlbdata.vmap[address >> VTLB_PAGE_BITS];
	if (!entry->isHandler(address))
	{
		return;
	}

	const u32 physical = entry->assumeHandlerGetPAddr(address);
	const u32 mask = load ? 0 : DmaWriteMask(*entry, physical);
	const bool eligible = load ? IsStableBusRead(*entry, physical, bits) : mask != 0;
	if (!eligible)
	{
		return;
	}

	const xAddressReg temp(scratch);
	const u32 page = address & ~VTLB_PAGE_MASK;
	const u32 bank = physical & ~VTLB_PAGE_MASK;
	// Keep VIF1's synthesized MADR and interrupt polling on exact guards.
	const bool same_offset = ((physical ^ address) & VTLB_PAGE_MASK) == 0;
	const bool page_read = load && same_offset && bank >= D0_CHCR && bank < INTC_STAT && bank != D1_CHCR;
	if (page_read)
	{
		xMOV(xRegister32(scratch), page);
		xXOR(temp, xAddressReg(addr_reg));
		xTEST(temp, static_cast<s32>(~VTLB_PAGE_MASK | (bits / 8u - 1u)));
	}
	else
	{
		xCMP(xRegister32(addr_reg), address);
	}
	xForwardJNZ8 changed;
	// The guard checks both the translation and handler ID. EE page
	// remaps are serialized with the code executing on the EE thread.
	const u64 expected = entry->raw();
	xMOV64(temp, reinterpret_cast<sptr>(entry));
	xCMP(ptr32[temp], static_cast<u32>(expected));
	xForwardJNZ8 remapped;
	xCMP(ptr32[temp + 4], static_cast<u32>(expected >> 32));
	xForwardJNZ8 replaced;
	if (!load)
	{
		EmitDmaWrite(physical, mask, false, data_reg);
	}
	else if (page_read)
	{
		EmitDmaPageRead(page, physical, addr_reg, data_reg, bits, sign, temp);
	}
	else
	{
		// Wide reads of these banks return a zero-extended word.
		EmitIntegerRead(bits == 64 ? 32 : bits, sign && bits != 64, reinterpret_cast<uptr>(&psHu8(physical)), data_reg);
	}
	xJMP(reinterpret_cast<void*>(resume));
	replaced.SetTarget();
	remapped.SetTarget();
	changed.SetTarget();
}
#endif

// Use one layout for both sides of the slow handler call.
template <bool restore>
static void EmitBackpatchFrame(u32 gprs, u32 fprs)
{
#ifdef _WIN32
	constexpr u32 shadow = 32;
#else
	constexpr u32 shadow = 0;
#endif
	const u32 bytes = shadow + ((std::popcount(gprs) + 1u) & ~1u) * 8u + std::popcount(fprs) * 16u;
	if (!bytes)
	{
		return;
	}
	if constexpr (!restore)
	{
		xSUB(rsp, bytes);
	}

	u32 offset = shadow;
	for (; fprs; fprs &= fprs - 1)
	{
		const xRegisterSSE reg(std::countr_zero(fprs));
		if constexpr (restore)
		{
			xMOVAPS(reg, ptr128[rsp + offset]);
		}
		else
		{
			xMOVAPS(ptr128[rsp + offset], reg);
		}
		offset += 16;
	}
	for (; gprs; gprs &= gprs - 1)
	{
		const xRegister64 reg(std::countr_zero(gprs));
		if constexpr (restore)
		{
			xMOV(reg, ptr64[rsp + offset]);
		}
		else
		{
			xMOV(ptr64[rsp + offset], reg);
		}
		offset += 8;
	}
	if constexpr (restore)
	{
		xADD(rsp, bytes);
	}
}

static void EmitBackpatchAccess(u8 address_register, u8 data_register, u8 size_in_bits, bool is_signed,
	bool is_load, bool is_xmm, u32 guest_addr)
{
	if (is_load)
	{
		DynGen_PrepRegs<true>(address_register, -1, size_in_bits, is_xmm);
		DynGen_HandlerTest([size_in_bits, is_signed]() { DynGen_DirectRead(size_in_bits, is_signed); }, 0,
			size_in_bits, is_signed && size_in_bits <= 32, guest_addr);

		if (size_in_bits == 128)
		{
			if (data_register != xmm0.GetId())
			{
				xMOVAPS(xRegisterSSE(data_register), xmm0);
			}
		}
		else if (is_xmm)
		{
			xMOVDZX(xRegisterSSE(data_register), eax);
		}
		else
		{
			xMOV(xRegister64(data_register), rax);
		}
	}
	else
	{
		DynGen_PrepRegs<true>(address_register, data_register, size_in_bits, is_xmm);
		DynGen_HandlerTest([size_in_bits]() { DynGen_DirectWrite(size_in_bits); }, 1, size_in_bits, false, guest_addr);
	}
}

void vtlb_DynBackpatchLoadStore(uptr code_address, u32 code_size, u32 guest_pc, u32 guest_addr,
	u32 gpr_bitmask, u32 fpr_bitmask, u8 address_register, u8 data_register,
	u8 size_in_bits, bool is_signed, bool is_load, bool is_xmm, u8 immediate_offset)
{
	u8* thunk = recBeginThunk();

	// The original MOV stored an immediate, so no host register holds its
	// payload on a fault. Recreate it for both bus guards and handlers.
	if (immediate_offset)
	{
		pxAssert(!is_load && !is_xmm && data_register == arg2reg.GetId() && address_register != data_register);
		const u32 bytes = StoreLiteralBytes(size_in_bits);
		pxAssert(immediate_offset + bytes <= code_size);
		s32 value = 0;
		std::memcpy(&value, reinterpret_cast<const void*>(code_address + immediate_offset), bytes);
		// A qword MOV sign-extends its four-byte immediate.
		xMOV(arg2reg, value);
	}

#ifndef eeProfileProg
	// A load can overwrite its destination. Otherwise require a dead
	// EAX, which is also the temporary used by masked DMA stores.
	const bool use_dest = is_load && data_register != address_register;
	const bool free_eax = !(gpr_bitmask & 1u) && address_register != eax.GetId() && data_register != eax.GetId();
	const bool scalar_bus = !is_xmm && (is_load || size_in_bits == 32);
	if (scalar_bus && (use_dest || free_eax))
	{
		EmitBackpatchBusAccess(guest_addr, address_register, data_register, size_in_bits, is_signed, is_load,
			use_dest ? data_register : eax.GetId(), code_address + code_size);
	}
#endif

	// Derive the spill layout once. Size, save and restore must agree.
	if (is_load && is_xmm)
	{
		fpr_bitmask &= ~(1u << data_register);
	}
	if (is_load && !is_xmm)
	{
		gpr_bitmask &= ~(1u << data_register);
	}

	EmitBackpatchFrame<false>(gpr_bitmask, fpr_bitmask);
	EmitBackpatchAccess(address_register, data_register, size_in_bits, is_signed, is_load, is_xmm, guest_addr);
	EmitBackpatchFrame<true>(gpr_bitmask, fpr_bitmask);

	xJMP(reinterpret_cast<void*>(code_address + code_size));

	recEndThunk();

	// backpatch to a jump to the slowmem handler
	x86Ptr = reinterpret_cast<u8*>(code_address);
	xJMP(thunk);

	const uptr used = reinterpret_cast<uptr>(x86Ptr) - code_address;
	pxAssertRel(used <= code_size, "Overflowed when backpatching");
	for (uptr i = used; i < code_size; i++)
	{
		xNOP();
	}
}
