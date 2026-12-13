// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#pragma once

#include <array>
#include <bit>
#include <cstddef>
#include "common/AlignedMalloc.h"

// nVifBlock - Ordered for Hashing; the 'num' and 'upkType' fields are
//             used as the hash bucket selector.
union nVifBlock
{
	// Warning: order depends on the newVifDynaRec code
	struct
	{
		u8 num; // [00] Num Field
		u8 upkType; // [01] Unpack Type [usn1:mask1:upk*4]
		u16 length; // [02] Extra: pre computed Length
		u32 mask; // [04] Mask Field
		u8 mode; // [08] Mode Field
		u8 aligned; // [09] Packet Alignment
		u8 cl; // [10] CL Field
		u8 wl; // [11] WL Field
		uptr startPtr; // [12] Start Ptr of RecGen Code
	};

	struct
	{
		u16 hash_key;
		u16 padding;
		u32 key0;
		u32 key1;
		uptr value;
	};
};

// Six unpack bits and eight NUM bits select a bucket. Only occupied buckets
// own storage. A zero code address marks the end of an allocated chain.
class HashBucket
{
	std::array<nVifBlock*, 1u << 14u> m_bucket{};

public:
	static constexpr u16 MakeKey(u32 command, u32 usn, u32 num)
	{
		// Ignore the interrupt bit and keep restored USN values in range.
		return static_cast<u16>(((usn & 1u) << 13) | ((command & 0x1fu) << 8) | (num & 0xffu));
	}

	HashBucket() = default;
	HashBucket(const HashBucket&) = delete;
	HashBucket& operator=(const HashBucket&) = delete;
	~HashBucket() { clear(); }

	PCSX2_FORCE_INLINE nVifBlock* find(const nVifBlock& key)
	{
		pxAssert(key.hash_key < m_bucket.size());
		nVifBlock* entry = m_bucket[key.hash_key];
		if (!entry)
		{
			return nullptr;
		}
		do
		{
			const bool matches = entry->key0 == key.key0 && entry->key1 == key.key1;
			if (matches)
			{
				return entry;
			}
			++entry;
		} while (entry->startPtr != 0);
		return nullptr;
	}

	void add(const nVifBlock& block)
	{
		pxAssert(block.hash_key < m_bucket.size());
		nVifBlock*& chain = m_bucket[block.hash_key];
		std::size_t count = 0;
		if (chain)
		{
			while (chain[count].startPtr != 0)
			{
				++count;
			}
		}

		// Chains grow one entry at a time and never shrink before clear().
		// Double capacity when the new sentinel would cross a power of two.
		const std::size_t next = count + 1;
		if (std::has_single_bit(next))
		{
			nVifBlock* const grown = static_cast<nVifBlock*>(pcsx2_aligned_realloc(chain,
				2 * next * sizeof(nVifBlock), 64, count * sizeof(nVifBlock)));
			if (!grown)
			{
				pxFailRel("Failed to allocate HashBucket Chain");
				return;
			}
			chain = grown;
		}
		chain[count] = block;
		chain[count + 1].startPtr = 0;

		if (count + 1 > 3)
		{
			DevCon.Warning("recVifUnpk: Bucket 0x%04x has %zu micro-programs", static_cast<unsigned>(block.hash_key), count + 1);
		}
	}

	void clear()
	{
		for (nVifBlock*& chain : m_bucket)
		{
			if (chain)
			{
				safe_aligned_free(chain);
			}
		}
	}

	void reset() { clear(); }
};
