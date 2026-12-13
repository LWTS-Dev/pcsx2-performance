// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "BaseblockEx.h"

static void PatchJump(s32* displacement, uptr target)
{
	// Branch immediates can start at unaligned addresses.
	const u32 relative = static_cast<u32>(target - (reinterpret_cast<uptr>(displacement) + sizeof(s32)));
	std::memcpy(displacement, &relative, sizeof(relative));
}

void BaseBlocks::Relink(u32 pc, uptr target)
{
	const TargetMap::iterator head = link_heads.find(pc);
	if (head == link_heads.end())
	{
		return;
	}

	// New and Remove both retarget future links as well as existing jumps.
	head->second.entry = target;
	for (u32 index = head->second.head; index != 0; index = links[index - 1].previous)
	{
		PatchJump(links[index - 1].displacement, target);
	}
}

BASEBLOCKEX* BaseBlocks::New(u32 startpc, uptr fnptr)
{
	Relink(startpc, fnptr);

	return blocks.insert(startpc, fnptr);
}

int BaseBlocks::LastIndex(u32 startpc) const
{
	if (blocks.size() == 0)
	{
		return -1;
	}

	int low = 0;
	int high = blocks.size() - 1;
	if (blocks[high].startpc <= startpc)
	{
		return high;
	}

	while (low != high)
	{
		const int mid = low + ((high - low + 1) >> 1);
		if (blocks[mid].startpc > startpc)
		{
			high = mid - 1;
		}
		else
		{
			low = mid;
		}
	}
	return low;
}

#if 0
BASEBLOCKEX* BaseBlocks::GetByX86(uptr ip)
{
	if (0 == blocks.size())
		return 0;

	int imin = 0, imax = blocks.size() - 1;

	while(imin != imax) {
		const int imid = (imin+imax+1)>>1;

		if (blocks[imid].fnptr > ip)
			imax = imid - 1;
		else
			imin = imid;
	}

	if (ip < blocks[imin].fnptr ||
		ip >= blocks[imin].fnptr + blocks[imin].x86size)
		return 0;

	return &blocks[imin];
}
#endif

void BaseBlocks::Link(u32 pc, s32* jumpptr)
{
	JumpTarget& target = link_heads[pc];
	if (!target.head)
	{
		// Only the first incoming jump needs to search the sorted block array.
		const BASEBLOCKEX* block = Get(pc);
		target.entry = block && block->startpc == pc ? block->fnptr : recompiler;
	}
	PatchJump(jumpptr, target.entry);
	links.push_back({jumpptr, target.head});
	target.head = static_cast<u32>(links.size());
}
