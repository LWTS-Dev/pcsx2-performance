// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#pragma once

//#define mVUlogProg // Dumps MicroPrograms to \logs\*.html
//#define mVUprofileProg // Shows opcode statistics in console

#include <array>
#include <vector>
#include <algorithm>
#include <memory>
#include "Common.h"
#include "VU.h"
#include "MTVU.h"
#include "GS.h"
#include "Gif_Unit.h"
#include "iR5900.h"
#include "R5900OpcodeTables.h"
#include "common/emitter/x86emitter.h"
#include "microVU_Misc.h"
#include "microVU_IR.h"
#include "microVU_Profiler.h"
#include "common/Perf.h"

class microBlockManager;

struct microBlockLink
{
	microBlock block;
	microBlockLink* next;
};

struct microBlockLinkRef
{
	microBlock* pBlock;
	u64 quick;
};

struct microRange
{
	s32 start; // Start PC (The opcode the block starts at)
	s32 end; // End PC   (The opcode the block ends with)
};

#define mProgSize (0x4000 / 4)
struct microProgram
{
	static constexpr u32 BlocksPerPage = 64;
	struct BlockPage
	{
		microBlockManager* slots[BlocksPerPage];
	};

	microBlockManager* GetBlockManager(u32 slot);
	microBlockManager* entryManager = nullptr;
	std::vector<microRange> ranges;
	u32 startPC; // Start PC of this program
	int idx; // Program index
	microProgram* next = nullptr;
	microBlockManager* managers = nullptr;
	BlockPage* pages[mProgSize / 2 / BlocksPerPage]{};
	u64 cachedPages = 0;
	// Only compiled ranges are compared. The diagnostic dump also
	// reads gaps, so initialize the entire backing store in that mode.
#ifdef mVUlogProg
	alignas(64) u32 data[mProgSize]{};
#else
	alignas(64) u32 data[mProgSize];
#endif
};

struct microProgramQuick
{
	microProgram* prog; // Valid until a microcode write overlaps cached pages
};

struct microProgManager
{
	microIR<mProgSize> IRinfo; // IR information
	microProgram* variants[mProgSize / 2]; // Most recently used variant first
	microProgramQuick quick[mProgSize / 2]; // Quick reference to valid microPrograms for current execution
	microProgram* cur; // Pointer to currently running MicroProgram
	int total; // Total Number of valid MicroPrograms
	int isSame; // Current cached microProgram is Exact Same program as mVU.regs().Micro (-1 = unknown, 0 = No, 1 = Yes)
	int cleared; // Micro Program is Indeterminate so must be searched for (and if no matches are found then recompile a new one)
	u32 curFrame; // Frame Counter
	u8* x86ptr; // Pointer to program's recompilation code
	u8* x86start; // Start of program's rec-cache
	u8* x86end; // Limit of program's rec-cache
	microRegInfo lpState; // Pipeline state from where program left off (useful for continuing execution)

	// Each empty-to-valid transition records one slot until the next microcode write.
	std::array<u16, mProgSize / 2> activeQuickSlots;
	u32 activeQuickCount;
	// Union of live pages, including blocks compiled after slot insertion.
	// Unknown ranges conservatively intersect every write.
	u64 activeQuickPages;

	void InvalidateQuickSlots(u64 written)
	{
		if (!(activeQuickPages & written))
		{
			return;
		}

		u64 kept = 0;
		for (u32 i = activeQuickCount; i != 0;)
		{
			const u16 slot = activeQuickSlots[--i];
			const u64 pages = quick[slot].prog->cachedPages;
			if (pages != 0 && !(pages & written))
			{
				kept |= pages;
				continue;
			}

			quick[slot] = {};
			activeQuickSlots[i] = activeQuickSlots[--activeQuickCount];
		}
		activeQuickPages = kept;
	}

	void CacheProgram(u32 slot, microProgram* program)
	{
		pxAssert(program != nullptr);
		if (!quick[slot].prog)
		{
			pxAssert(activeQuickCount < activeQuickSlots.size());
			activeQuickSlots[activeQuickCount++] = static_cast<u16>(slot);
		}
		quick[slot].prog = program;
		activeQuickPages |= program->cachedPages ? program->cachedPages : ~u64{0};
	}
};

static const uint mVUcacheSafeZone = 3; // Safe-Zone for program recompilation (in megabytes)

struct microVU
{

	alignas(16) u32 statFlag[4]; // 4 instances of status flag (backup for xgkick)
	alignas(16) u32 macFlag[4]; // 4 instances of mac    flag (used in execution)
	alignas(16) u32 clipFlag[4]; // 4 instances of clip   flag (used in execution)
	alignas(16) u32 xmmCTemp[4]; // Backup used in mVUclamp2()
	alignas(16) u32 xmmBackup[16][4]; // Backup for xmm0~xmm15

	u32 index; // VU Index (VU0 or VU1)
	u32 cop2; // VU is in COP2 mode?  (No/Yes)
	u32 vuMemSize; // VU Main  Memory Size (in bytes)
	u32 microMemSize; // VU Micro Memory Size (in bytes)
	u32 progSize; // VU Micro Memory Size (in u32's)
	u32 progMemMask; // VU Micro Memory Size (in u32's)
	u32 cacheSize; // VU Cache Size

	microProgManager prog; // Micro Program Data
	microProfiler profiler; // Opcode Profiler
	std::unique_ptr<microRegAlloc> regAlloc; // Reg Alloc Class
	std::FILE* logFile; // Log File Pointer

	u8* cache; // Dynarec Cache Start (where we will start writing the recompiled code to)
	u8* startFunct; // Function Ptr to the recompiler dispatcher (start)
	u8* exitFunct; // Function Ptr to the recompiler dispatcher (exit)
	u8* startFunctXG; // Function Ptr to the recompiler dispatcher (xgkick resume)
	u8* exitFunctXG; // Function Ptr to the recompiler dispatcher (xgkick exit)
	u8* compareStateF; // Function Ptr to search which compares all state.
	u8* waitMTVU; // Ptr to function to save registers/sync VU1 thread
	u8* clearPLState;
	u8* copyPLState; // Ptr to function to copy pipeline state into microVU
	u8* resumePtrXG; // Ptr to recompiled code position to resume xgkick
	u32 code; // Contains the current Instruction
	u32 divFlag; // 1 instance of I/D flags
	u32 VIbackup; // Holds a backup of a VI reg if modified before a branch
	u32 VIxgkick; // Holds a backup of a VI reg used for xgkick-delays
	u32 branch; // Holds branch compare result (IBxx) OR Holds address to Jump to (JALR/JR)
	u32 badBranch; // For Branches in Branch Delay Slots, holds Address the first Branch went to + 8
	u32 evilBranch; // For Branches in Branch Delay Slots, holds Address to Jump to
	u32 evilevilBranch; // For Branches in Branch Delay Slots (chained), holds Address to Jump to
	u32 p; // Holds current P instance index
	u32 q; // Holds current Q instance index
	u32 clock_multiplier; // Raw execution clocks per scheduler tick for this dispatch.
	u32 totalCycles; // Total Cycles that mVU is expected to run for
	s32 cycles; // Cycles Counter

	VURegs& regs() const { return ::vuRegs[index]; }
	void* textPtr() const { return (index && THREAD_VU1) ? (void*)&regs().VF[9] : (void*)R5900_TEXTPTR; }

	PCSX2_FORCE_INLINE REG_VI& getVI(uint reg) const { return regs().VI[reg]; }
	PCSX2_FORCE_INLINE VECTOR& getVF(uint reg) const { return regs().VF[reg]; }
	PCSX2_FORCE_INLINE VIFregisters& getVifRegs() const
	{
		return (index && THREAD_VU1) ? vu1Thread.vifRegs : regs().GetVifRegs();
	}

	PCSX2_FORCE_INLINE u32 compareState(microRegInfo* lhs, microRegInfo* rhs) const
	{
		return reinterpret_cast<u32 (*)(void*, void*)>(compareStateF)(lhs, rhs);
	}
};

class microBlockManager
{
private:
	microBlockLink *qBlockList, *qBlockEnd; // Quick Search
	microBlockLink *fBlockList, *fBlockEnd; // Full  Search
	microBlockLinkRef firstQuick{};
	std::vector<microBlockLinkRef> extraQuick;
	microBlockManager* nextManager;
	int qListI, fListI;

	void PromoteFullBlock(microBlockLink* previous)
	{
		if (!previous)
		{
			return;
		}

		microBlockLink* const current = previous->next;
		// Appending through a stale tail would detach the rest of the list.
		if (current == fBlockEnd)
		{
			fBlockEnd = previous;
		}
		previous->next = current->next;
		current->next = fBlockList;
		fBlockList = current;
	}

public:
	inline int getFullListCount() const { return fListI; }
	microBlockManager* NextManager() const { return nextManager; }
	explicit microBlockManager(microProgram& owner)
		: nextManager(owner.managers)
	{
		owner.managers = this;
		qListI = fListI = 0;
		qBlockEnd = qBlockList = nullptr;
		fBlockEnd = fBlockList = nullptr;
	}
	~microBlockManager() { reset(); }
	void reset()
	{
		for (microBlockLink* linkI = qBlockList; linkI != nullptr;)
		{
			microBlockLink* freeI = linkI;
			safe_delete_array(linkI->block.jumpCache);
			linkI = linkI->next;
			_aligned_free(freeI);
		}
		for (microBlockLink* linkI = fBlockList; linkI != nullptr;)
		{
			microBlockLink* freeI = linkI;
			safe_delete_array(linkI->block.jumpCache);
			linkI = linkI->next;
			_aligned_free(freeI);
		}
		qListI = fListI = 0;
		qBlockEnd = qBlockList = nullptr;
		fBlockEnd = fBlockList = nullptr;
		firstQuick = {};
		extraQuick.clear();
	};
	microBlock* add(microVU& mVU, microBlock* pBlock)
	{
		microBlock* thisBlock = search(mVU, &pBlock->pState);
		if (!thisBlock)
		{
			u8 fullCmp = pBlock->pState.needExactMatch;
			if (fullCmp)
				fListI++;
			else
				qListI++;

			microBlockLink*& blockList = fullCmp ? fBlockList : qBlockList;
			microBlockLink*& blockEnd = fullCmp ? fBlockEnd : qBlockEnd;
			microBlockLink* newBlock = (microBlockLink*)_aligned_malloc(sizeof(microBlockLink), 32);
			newBlock->next = nullptr;

			if (blockEnd)
			{
				blockEnd->next = newBlock;
				blockEnd = newBlock;
			}
			else
			{
				blockEnd = blockList = newBlock;
			}

			std::memcpy(&newBlock->block, pBlock, sizeof(microBlock));
			newBlock->block.jumpCache = nullptr;
			thisBlock = &newBlock->block;

			const microBlockLinkRef ref{thisBlock, pBlock->pState.quick64[0]};
			if (!firstQuick.pBlock)
			{
				firstQuick = ref;
			}
			else
			{
				extraQuick.push_back(ref);
			}
		}
		return thisBlock;
	}
	PCSX2_RELEASE_INLINE microBlock* search(microVU& mVU, microRegInfo* pState)
	{
		if (pState->needExactMatch) // Needs Detailed Search (Exact Match of Pipeline State)
		{
			microBlockLink* previous = nullptr;
			for (microBlockLink* current = fBlockList; current; current = current->next)
			{
				if (mVU.compareState(pState, &current->block.pState) == 0)
				{
					PromoteFullBlock(previous);
					return &current->block;
				}
				previous = current;
			}
		}
		else // Can do Simple Search (Only Matches the Important Pipeline Stuff)
		{
			// Preserve insertion order. The common single-state block needs
			// no separate allocation for its lookup key.
			const u64 mask = mVUsFlagHack ? ~u64{0x3002} : ~u64{0};
			const u64 key = pState->quick64[0] & mask;
			const auto matches = [mask, key, pState](const microBlockLinkRef& ref) {
				if ((ref.quick & mask) != key)
				{
					return false;
				}
				return !doConstProp || (ref.pBlock->pState.vi15 == pState->vi15 && ref.pBlock->pState.vi15v == pState->vi15v);
			};
			if (!firstQuick.pBlock)
			{
				return nullptr;
			}
			if (matches(firstQuick))
			{
				return firstQuick.pBlock;
			}
			for (const microBlockLinkRef& ref : extraQuick)
			{
				if (matches(ref))
				{
					return ref.pBlock;
				}
			}
		}
		return nullptr;
	}
	void printInfo(int pc, bool printQuick)
	{
		int listI = printQuick ? qListI : fListI;
		if (listI < 7)
			return;
		microBlockLink* linkI = printQuick ? qBlockList : fBlockList;
		for (int i = 0; i <= listI; i++)
		{
			u32 viCRC = 0, vfCRC = 0, crc = 0, z = sizeof(microRegInfo) / 4;
			for (u32 j = 0; j < 4; j++)
				viCRC -= ((u32*)linkI->block.pState.VI)[j];
			for (u32 j = 0; j < 32; j++)
				vfCRC -= linkI->block.pState.VF[j].x + (linkI->block.pState.VF[j].y << 8) + (linkI->block.pState.VF[j].z << 16) + (linkI->block.pState.VF[j].w << 24);
			for (u32 j = 0; j < z; j++)
				crc -= ((u32*)&linkI->block.pState)[j];
			DevCon.WriteLn(Color_Green,
				"[%04x][Block #%d][crc=%08x][q=%02d][p=%02d][xgkick=%d][vi15=%04x][vi15v=%d][viBackup=%02d]"
				"[flags=%02x][exactMatch=%x][blockType=%d][viCRC=%08x][vfCRC=%08x]",
				pc, i, crc, linkI->block.pState.q,
				linkI->block.pState.p, linkI->block.pState.xgkick, linkI->block.pState.vi15, linkI->block.pState.vi15v,
				linkI->block.pState.viBackUp, linkI->block.pState.flagInfo, linkI->block.pState.needExactMatch,
				linkI->block.pState.blockType, viCRC, vfCRC);
			linkI = linkI->next;
		}
	}
};

inline microBlockManager* microProgram::GetBlockManager(u32 slot)
{
	pxAssert(slot < mProgSize / 2);
	// Entry-only variants need no secondary table. Keep the common path in the first cache line.
	if (slot == startPC)
	{
		if (!entryManager)
			entryManager = new microBlockManager(*this);
		return entryManager;
	}

	BlockPage*& page = pages[slot / BlocksPerPage];
	if (!page)
		page = new BlockPage{};
	microBlockManager*& manager = page->slots[slot % BlocksPerPage];
	if (!manager)
		manager = new microBlockManager(*this);
	return manager;
}

// microVU rec structs
alignas(16) microVU microVU0;
alignas(16) microVU microVU1;

// Debug Helper
int mVUdebugNow = 0;
extern void DumpVUState(u32 n, u32 pc);

// Main Functions
extern void mVUclear(mV, u32, u32);
extern void mVUreset(microVU& mVU, bool resetReserve);
extern void* mVUblockFetch(microVU& mVU, u32 startPC, uptr pState);
_mVUt extern void* mVUcompileJIT(u32 startPC, uptr ptr);

// Prototypes for Linux
extern void mVUcleanUpVU0();
extern void mVUcleanUpVU1();
mVUop(mVUopU);
mVUop(mVUopL);

// Private Functions
extern void mVUcacheProg(microVU& mVU, microProgram& prog);
extern void mVUdeleteProg(microProgram*& prog);
_mVUt extern void* mVUsearchProg(u32 startPC, uptr pState);
extern void* mVUexecuteVU0(u32 startPC, u32 cycles);
extern void* mVUexecuteVU1(u32 startPC, u32 cycles);

// recCall Function Pointer
typedef void (*mVUrecCall)(u32, u32);
typedef void (*mVUrecCallXG)(void);

template <typename T>
void makeUnique(T& v)
{ // Removes Duplicates
	v.erase(unique(v.begin(), v.end()), v.end());
}

template <typename T>
void sortVector(T& v)
{
	sort(v.begin(), v.end());
}

// Include all the *.inl files (microVU compiles as 1 Translation Unit)
#include "microVU_Clamp.inl"
#include "microVU_Misc.inl"
#include "microVU_Log.inl"
#include "microVU_Analyze.inl"
#include "microVU_Alloc.inl"
#include "microVU_Upper.inl"
#include "microVU_Lower.inl"
#include "microVU_Tables.inl"
#include "microVU_Flags.inl"
#include "microVU_Branch.inl"
#include "microVU_Compile.inl"
#include "microVU_Execute.inl"
#include "microVU_Macro.inl"
