// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "microVU.h"

#include "common/AlignedMalloc.h"
#include "common/Perf.h"
#include "common/StringUtil.h"

#include <bit>

//------------------------------------------------------------------
// Micro VU - Main Functions
//------------------------------------------------------------------

// Only run this once per VU! ;)
void mVUinit(microVU& mVU, uint vuIndex)
{
	std::memset(&mVU.prog, 0, sizeof(mVU.prog));

	mVU.index = vuIndex;
	mVU.cop2 = 0;
	mVU.vuMemSize = (mVU.index ? 0x4000 : 0x1000);
	mVU.microMemSize = (mVU.index ? 0x4000 : 0x1000);
	mVU.progSize = (mVU.index ? 0x4000 : 0x1000) / 4;
	mVU.progMemMask = mVU.progSize - 1;
	mVU.cache = vuIndex ? SysMemory::GetVU1Rec() : SysMemory::GetVU0Rec();
	mVU.prog.x86end = (vuIndex ? SysMemory::GetVU1RecEnd() : SysMemory::GetVU0RecEnd()) - (mVUcacheSafeZone * Size1MiB);

	mVU.regAlloc.reset(new microRegAlloc(mVU.index));
}

static void mVUclose(microVU& mVU);

// Resets Rec Data
void mVUreset(microVU& mVU, bool resetReserve)
{
	if (THREAD_VU1)
	{
		DevCon.Warning("mVU Reset");
		// If MTVU is toggled on during gameplay we need to flush the running VU1 program, else it gets in a mess
		if (VU0.VI[REG_VPU_STAT].UL & 0x100)
		{
			CpuVU1->Execute(vu1RunCycles);
		}
		VU0.VI[REG_VPU_STAT].UL &= ~0x100;
	}

	xSetTextPtr(mVU.textPtr());
	xSetPtr(mVU.cache);
	mVUdispatcherAB(mVU);
	mVUdispatcherCD(mVU);
	mVUGenerateWaitMTVU(mVU);
	mVUGenerateClearPipelineState(mVU);
	mVUGenerateCopyPipelineState(mVU);
	mVUGenerateCompareState(mVU);

	mVU.regs().nextBlockCycles = 0;
	memset(&mVU.prog.lpState, 0, sizeof(mVU.prog.lpState));
	mVU.profiler.Reset(mVU.index);

	// Program Variables
	mVU.prog.cleared = 1;
	mVU.prog.isSame = -1;
	mVU.prog.cur = NULL;
	mVU.prog.total = 0;
	mVU.prog.curFrame = 0;
	mVU.prog.activeQuickCount = 0;

	// Setup Dynarec Cache Limits for Each Program
	mVU.prog.x86start = xGetAlignedCallTarget();
	mVU.prog.x86ptr = mVU.prog.x86start;

	mVUclose(mVU);
}

// Release each variant once, including programs whose first block failed to compile.
static void mVUclose(microVU& mVU)
{
	for (u32 i = 0; i < mVU.progSize / 2; i++)
	{
		mVU.prog.quick[i] = {};
		microProgram*& head = mVU.prog.variants[i];
		while (head)
		{
			microProgram* program = head;
			head = program->next;
			mVUdeleteProg(program);
		}
	}
	mVU.prog.activeQuickCount = 0;
	mVU.prog.activeQuickPages = 0;
	mVU.prog.cur = nullptr;
}

// The largest micro memory is 16 KiB. Unknown or wrapping spans
// conservatively invalidate every slot, including whole-program variants.
static u64 MicroPageMask(u32 start, u32 size, u32 capacity)
{
	constexpr u64 all = ~u64{0};
	if (size == 0 || start >= capacity || size > capacity - start)
	{
		return all;
	}

	const u32 first = start >> 8;
	const u32 last = (start + size - 1) >> 8;
	return (all << first) & (all >> (63 - last));
}

static PCSX2_FORCE_INLINE void ResetMicroPipeline(mV)
{
	if (!mVU.prog.cleared)
	{
		mVU.prog.cleared = 1;
		std::memset(&mVU.prog.lpState, 0, sizeof(mVU.prog.lpState)); // Clear pipeline state
	}
}

PCSX2_FORCE_INLINE void mVUclear(mV, u32 addr, u32 size)
{
	ResetMicroPipeline(mVU);
	// A second write before execution can touch a different cached program.
	if (mVU.prog.activeQuickCount != 0)
	{
		mVU.prog.InvalidateQuickSlots(MicroPageMask(addr, size, mVU.microMemSize));
	}
}

//------------------------------------------------------------------
// Micro VU - Private Functions
//------------------------------------------------------------------

// Deletes a program
PCSX2_RELEASE_INLINE void mVUdeleteProg(microProgram*& prog)
{
	while (prog->managers)
	{
		microBlockManager* manager = prog->managers;
		prog->managers = manager->NextManager();
		delete manager;
	}
	for (microProgram::BlockPage* page : prog->pages)
		delete page;
	delete prog;
	prog = nullptr;
}

// Creates a new Micro Program
PCSX2_RELEASE_INLINE microProgram* mVUcreateProg(microVU& mVU, int startPC, int variant_count)
{
	microProgram* prog = new microProgram;
	prog->idx = mVU.prog.total++;
	prog->startPC = startPC;
	if (doWholeProgCompare)
	{
		mVUcacheProg(mVU, *prog); // Cache Micro Program
	}
	double cacheSize = (double)((uptr)mVU.prog.x86end - (uptr)mVU.prog.x86start);
	double cacheUsed = ((double)((uptr)mVU.prog.x86ptr - (uptr)mVU.prog.x86start)) / (double)Size1MiB;
	double cachePerc = ((double)((uptr)mVU.prog.x86ptr - (uptr)mVU.prog.x86start)) / cacheSize * 100;
	ConsoleColors c = mVU.index ? Color_Orange : Color_Magenta;
	DevCon.WriteLn(c, "microVU%d: Cached Prog = [%03d] [PC=%04x] [List=%02d] (Cache=%3.3f%%) [%3.1fmb]",
		mVU.index, prog->idx, startPC * 8, variant_count, cachePerc, cacheUsed);
	return prog;
}

// Caches Micro Program
PCSX2_RELEASE_INLINE void mVUcacheProg(microVU& mVU, microProgram& prog)
{
	if (!doWholeProgCompare)
	{
		auto cmpOffset = [&](void* x) { return (u8*)x + mVUrange.start; };
		const u64 added = MicroPageMask(mVUrange.start, mVUrange.end - mVUrange.start, mVU.microMemSize);
		prog.cachedPages |= added;
		mVU.prog.activeQuickPages |= added;
		memcpy(cmpOffset(prog.data), cmpOffset(mVU.regs().Micro), (mVUrange.end - mVUrange.start));
	}
	else
	{
		if (!mVU.index)
			memcpy(prog.data, mVU.regs().Micro, 0x1000);
		else
			memcpy(prog.data, mVU.regs().Micro, 0x4000);
	}
	mVUdumpProg(mVU, prog);
}

// Generate Hash for partial program based on compiled ranges...
u64 mVUrangesHash(microVU& mVU, microProgram& prog)
{
	union
	{
		u64 v64;
		u32 v32[2];
	} hash = {0};

	for (auto it = prog.ranges.cbegin(); it != prog.ranges.cend(); ++it)
	{
		if ((it[0].start < 0) || (it[0].end < 0))
		{
			DevCon.Error("microVU%d: Negative Range![%d][%d]", mVU.index, it[0].start, it[0].end);
		}
		for (int i = it[0].start / 4; i < it[0].end / 4; i++)
		{
			hash.v32[0] -= prog.data[i];
			hash.v32[1] ^= prog.data[i];
		}
	}
	return hash.v64;
}

// Prints the ratio of unique programs to total programs
void mVUprintUniqueRatio(microVU& mVU)
{
	std::vector<u64> v;
	for (u32 pc = 0; pc < mProgSize / 2; pc++)
	{
		for (microProgram* program = mVU.prog.variants[pc]; program; program = program->next)
		{
			v.push_back(mVUrangesHash(mVU, *program));
		}
	}
	u32 total = v.size();
	sortVector(v);
	makeUnique(v);
	if (!total)
		return;
	DevCon.WriteLn("%d / %d [%3.1f%%]", v.size(), total, 100. - (double)v.size() / (double)total * 100.);
}

// Compare Cached microProgram to mVU.regs().Micro
PCSX2_FORCE_INLINE bool mVUcmpProg(microVU& mVU, microProgram& prog)
{
	if (doWholeProgCompare)
	{
		if (memcmp((u8*)prog.data, mVU.regs().Micro, mVU.microMemSize))
			return false;
	}
	else
	{
		for (const auto& range : prog.ranges)
		{
			// A compilation interrupted before the range closes has end=-1.
			const bool complete = range.start >= 0 && range.end >= range.start && static_cast<u32>(range.end) <= mVU.microMemSize;
			if (!complete) [[unlikely]]
			{
				return false;
			}
			const u8* const cached = reinterpret_cast<const u8*>(prog.data) + range.start;
			if (std::memcmp(cached, mVU.regs().Micro + range.start, static_cast<size_t>(range.end - range.start)))
			{
				return false;
			}
		}
	}
	mVU.prog.cleared = 0;
	mVU.prog.cur = &prog;
	mVU.prog.isSame = doWholeProgCompare ? 1 : -1;
	return true;
}

// Searches for Cached Micro Program and sets prog.cur to it (returns entry-point to program)
_mVUt PCSX2_FORCE_INLINE void* mVUsearchProg(u32 startPC, uptr pState)
{
	microVU& mVU = mVUx;
	// Resumed execution can retain a raw TPC. Index the same physical
	// micro memory as mVUexecute, including after a state restore.
	constexpr u32 entry_mask = vuIndex ? 0x3ff8u : 0xff8u;
	const u32 slot = (mVU.regs().start_pc & entry_mask) / 8;
	if (microProgram* cached = mVU.prog.quick[slot].prog)
	{
		mVU.prog.cleared = 0;
		mVU.prog.isSame = -1;
		mVU.prog.cur = cached;
		return mVUblockFetch(mVU, startPC, pState);
	}

	// Keep the most recently used variant first. Relink the matching
	// program without allocating or shifting the intervening entries.
	microProgram*& head = mVU.prog.variants[slot];
	int variant_count = 0;
	for (microProgram** link = &head; *link; link = &(*link)->next)
	{
		microProgram* program = *link;
		++variant_count;
		if (!mVUcmpProg(mVU, *program))
		{
			continue;
		}
		if (program != head)
		{
			*link = program->next;
			program->next = head;
			head = program;
		}
		mVU.prog.CacheProgram(slot, program);
		return mVUblockFetch(mVU, startPC, pState);
	}

	mVU.prog.cleared = 0;
	mVU.prog.isSame = 1;
	microProgram* program = mVUcreateProg(mVU, static_cast<int>(slot), variant_count + 1);
	mVU.prog.cur = program;
	void* entry = mVUblockFetch(mVU, startPC, pState);
	program->next = head;
	head = program;
	mVU.prog.CacheProgram(slot, program);
	return entry;
}

//------------------------------------------------------------------
// recMicroVU0 / recMicroVU1
//------------------------------------------------------------------

recMicroVU0 CpuMicroVU0;
recMicroVU1 CpuMicroVU1;

recMicroVU0::recMicroVU0()
{
	m_Idx = 0;
	IsInterpreter = false;
}
recMicroVU1::recMicroVU1()
{
	m_Idx = 1;
	IsInterpreter = false;
}

void recMicroVU0::Reserve()
{
	mVUinit(microVU0, 0);
}
void recMicroVU1::Reserve()
{
	mVUinit(microVU1, 1);
	vu1Thread.Open();
}

void recMicroVU0::Shutdown()
{
	mVUclose(microVU0);
}
void recMicroVU1::Shutdown()
{
	if (vu1Thread.IsOpen())
		vu1Thread.WaitVU();
	mVUclose(microVU1);
}

void recMicroVU0::Reset()
{
	mVUreset(microVU0, true);
}

void recMicroVU0::Step()
{
}

void recMicroVU1::Reset()
{
	vu1Thread.WaitVU();
	vu1Thread.Get_MTVUChanges();
	mVUreset(microVU1, true);
}

void recMicroVU0::SetStartPC(u32 startPC)
{
	VU0.start_pc = startPC;
}

void recMicroVU0::Execute(u32 cycles)
{
	VU0.flags &= ~VUFLAG_MFLAGSET;

	if (!(VU0.VI[REG_VPU_STAT].UL & 1))
		return;
	VU0.VI[REG_TPC].UL <<= 3;

	((mVUrecCall)microVU0.startFunct)(VU0.VI[REG_TPC].UL, cycles);
	VU0.VI[REG_TPC].UL >>= 3;
	if (microVU0.regs().flags & 0x4)
	{
		microVU0.regs().flags &= ~0x4;
		hwIntcIrq(6);
	}
}

void recMicroVU1::SetStartPC(u32 startPC)
{
	VU1.start_pc = startPC;
}

void recMicroVU1::Step()
{
}

void recMicroVU1::Execute(u32 cycles)
{
	if (!THREAD_VU1)
	{
		if (!(VU0.VI[REG_VPU_STAT].UL & 0x100))
			return;
	}
	VU1.VI[REG_TPC].UL <<= 3;
	((mVUrecCall)microVU1.startFunct)(VU1.VI[REG_TPC].UL, cycles);
	VU1.VI[REG_TPC].UL >>= 3;
	if (microVU1.regs().flags & 0x4 && !THREAD_VU1)
	{
		microVU1.regs().flags &= ~0x4;
		hwIntcIrq(7);
	}
}

// A single MPG packet can cover several cached entry points. Check
// only the bytes of live pages that the upload actually replaces.
static u64 ChangedMicroPages(const u8* target, const u8* source, u32 address, u32 bytes, u64 live)
{
	u64 changed = 0;
	for (u64 bits = live; bits; bits &= bits - 1)
	{
		const u32 page = static_cast<u32>(std::countr_zero(bits)) << 8;
		const u32 begin = std::max(address, page);
		const u32 end = std::min(address + bytes, page + 256u);
		const u32 offset = begin - address;
		if (std::memcmp(target + offset, source + offset, end - begin) != 0)
		{
			changed |= bits & (u64{0} - bits);
		}
	}
	return changed;
}

static PCSX2_FORCE_INLINE void UploadMicroChunk(mV, u32 address, const u8* source, u32 bytes)
{
	// MPG restarts pipeline tracking even when it repeats the current program.
	ResetMicroPipeline(mVU);
	u8* const target = mVU.regs().Micro + address;
	if (mVU.prog.activeQuickCount)
	{
		const u64 pages = MicroPageMask(address, bytes, mVU.microMemSize);
		const u64 live = pages & mVU.prog.activeQuickPages;
		if (live)
		{
			// With one cached program covering the whole write, a single
			// mismatch is sufficient to evict it.
			const bool whole = live == pages && (mVU.prog.activeQuickCount == 1 || std::has_single_bit(pages));
			u64 changed;
			if (whole)
			{
				changed = std::memcmp(target, source, bytes) == 0 ? 0 : live;
			}
			else
			{
				changed = ChangedMicroPages(target, source, address, bytes, live);
			}
			const bool identical = !changed && live == pages;
			if (identical)
			{
				return;
			}
			mVU.prog.InvalidateQuickSlots(changed);
		}
	}
	std::memcpy(target, source, bytes);
}


void recMicroVU0::WriteMicroChunk(u32 address, const u8* source, u32 bytes)
{
	UploadMicroChunk(microVU0, address, source, bytes);
}

void recMicroVU1::WriteMicroChunk(u32 address, const u8* source, u32 bytes)
{
	UploadMicroChunk(microVU1, address, source, bytes);
}

void recMicroVU0::Clear(u32 addr, u32 size)
{
	mVUclear(microVU0, addr, size);
}
void recMicroVU1::Clear(u32 addr, u32 size)
{
	mVUclear(microVU1, addr, size);
}

void recMicroVU1::ResumeXGkick()
{
	if (!(VU0.VI[REG_VPU_STAT].UL & 0x100))
		return;
	((mVUrecCallXG)microVU1.startFunctXG)();
}

bool SaveStateBase::vuJITFreeze()
{
	if (IsSaving())
		vu1Thread.WaitVU();

	Freeze(microVU0.prog.lpState);
	Freeze(microVU1.prog.lpState);
	return IsOkay();
}

#if 0

#include <zlib.h>

void DumpVUState(u32 n, u32 pc)
{
	const VURegs& r = vuRegs[n];
	const microVU& mVU = (n == 0) ? microVU0 : microVU1;
	static FILE* fp = nullptr;
	static bool fp_opened = false;
	static u32 counter = 0;

	u32 first = pc >> 31;
	pc &= 0x7FFFFFFFu;
	if (first)
		counter++;

#if 0
	if (counter == 184639 && pc == 0x0D70)
		__debugbreak();
#endif

	if (counter < 0)
		return;

	if (!fp_opened)
	{
		fp = std::fopen("C:\\Dumps\\comp\\vulog.txt", "wb");
		fp_opened = true;
	}
	if (fp)
	{
		const microVU& m = (n == 0) ? microVU0 : microVU1;
		fprintf(fp, "%08d VU%u SPC:%04X xPC:%04X BRANCH:%04X VIBACKUP:%04X", counter, n, r.start_pc, pc, mVU.branch, mVU.VIbackup);
#if 1
		//fprintf(fp, " MEM:%08X", crc32(0, (Bytef*)r.Mem, (n == 0) ? VU0_MEMSIZE : VU1_MEMSIZE));
		fprintf(fp, " MAC %08X %08X %08X %08X [%08X %08X %08X %08X]", r.micro_macflags[3], r.micro_macflags[2], r.micro_macflags[1], r.micro_macflags[0], m.macFlag[3], m.macFlag[2], m.macFlag[1], m.macFlag[0]);
		fprintf(fp, " CLIP %08X %08X %08X %08X [%08X %08X %08X %08X]", r.micro_clipflags[3], r.micro_clipflags[2], r.micro_clipflags[1], r.micro_clipflags[0], m.clipFlag[3], m.clipFlag[2], m.clipFlag[1], m.clipFlag[0]);
		fprintf(fp, " STATUS %08X %08X %08X %08X [%08X %08X %08X %08X]", r.micro_statusflags[3], r.micro_statusflags[2], r.micro_statusflags[1], r.micro_statusflags[0], m.statFlag[3], m.statFlag[2], m.statFlag[1], m.statFlag[0]);

		for (u32 i = 0; i < 32; i++)
		{
			const VECTOR& v = r.VF[i];
			fprintf(fp, " VF%u: %08X%08X%08X%08X (%f,%f,%f,%f)", i, v.UL[3], v.UL[2], v.UL[1], v.UL[0], v.F[3], v.F[2], v.F[1], v.F[0]);
		}

		for (u32 i = 0; i < 32; i++)
		{
			const REG_VI& v = r.VI[i];
			fprintf(fp, " VI%u: %08X", i, v.UL);
		}

		fprintf(fp, " ACC: %08X%08X%08X%08X (%f,%f,%f,%f)", r.ACC.UL[3], r.ACC.UL[2], r.ACC.UL[1], r.ACC.UL[0],
			r.ACC.F[3], r.ACC.F[2], r.ACC.F[1], r.ACC.F[0]);
		fprintf(fp, " Q: %08X (%f)", r.q.UL, r.q.F);
		fprintf(fp, " P: %08X (%f)\n", r.p.UL, r.p.F);
#else
		fprintf(fp, " REG:%08X\n", crc32(0, (Bytef*)&r, offsetof(VURegs, idx)));
#endif
		//fflush(fp);
	}
}

#endif
