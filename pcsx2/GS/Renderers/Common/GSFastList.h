// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#pragma once

#include "common/AlignedMalloc.h"
#include <algorithm>
#include <array>
#include <bit>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <type_traits>

template <class T>
struct Element
{
	T data;
	u16 next_index;
	u16 prev_index;
	// Separate from iterator links so erase can still advance either way.
	u16 free_next;
};

template <class T>
class FastListIterator;

template <class T>
class FastListReverseIterator;

template <class T>
class FastList
{
	friend class FastListIterator<T>;
	friend class FastListReverseIterator<T>;

private:
	// The index of the first element of the list is m_buffer[0].next_index
	//     The first Element<T> of the list has prev_index equal to 0
	// The index of the last element of the list is m_buffer[0].prev_index
	//     The last Element<T> of the list has next_index equal to 0
	// All the other Element<T> of the list are chained by next_index and prev_index
	// m_buffer has dynamic size m_capacity
	// Due to m_buffer reallocation, the pointers to Element<T> stored into the array
	//     are invalidated every time Grow() is executed. But FastListIterator<T> is
	//     index based, not pointer based, and the elements are copied in order on Grow(),
	//     so there is no iterator invalidation (which is an index invalidation) until
	//     the relevant iterator (or the index alone) are erased from the list.
	// m_buffer[0] is always present as auxiliary Element<T> of the list
	static_assert(std::is_trivially_copyable_v<T> && std::is_trivially_default_constructible_v<T>);
	static constexpr u16 inline_capacity = 3;

	// Store two sources and the sentinel without a separate page allocation.
	Element<T> m_inline[inline_capacity];
	Element<T>* m_buffer = m_inline;
	u16 m_capacity = inline_capacity;
	u16 m_size = 0;
	u16 m_free_head = 0;

	void ReleaseBuffer()
	{
		if (m_buffer != m_inline)
		{
			_aligned_free(m_buffer);
		}
	}

public:
	FastList() { m_inline[0] = {}; }
	FastList(const FastList&) = delete;
	FastList& operator=(const FastList&) = delete;
	~FastList() { ReleaseBuffer(); }

	void clear()
	{
		ReleaseBuffer();
		m_buffer = m_inline;
		m_buffer[0] = {};
		m_capacity = inline_capacity;
		m_size = 0;
		m_free_head = 0;
	}

	// Take a copy before Grow() in case the input belongs to this list.
	PCSX2_FORCE_INLINE u16 InsertFront(T data)
	{
		u16 index = m_free_head;
		if (index)
		{
			m_free_head = m_buffer[index].free_next;
		}
		else
		{
			if (Full())
			{
				Grow();
			}
			// With no holes the live indices are exactly 1 through m_size.
			index = static_cast<u16>(m_size + 1);
		}

		++m_size;
		m_buffer[index].data = data;
		ListInsertFront(index);
		return index;
	}

	PCSX2_FORCE_INLINE void push_front(const T& data)
	{
		InsertFront(data);
	}

	PCSX2_FORCE_INLINE const T& back() const
	{
		return m_buffer[LastIndex()].data;
	}

	PCSX2_FORCE_INLINE void pop_back()
	{
		EraseIndex(LastIndex());
	}

	PCSX2_FORCE_INLINE u16 size() const
	{
		return m_size;
	}

	PCSX2_FORCE_INLINE bool empty() const
	{
		return size() == 0;
	}

	PCSX2_FORCE_INLINE void EraseIndex(const u16 index)
	{
		ListRemove(index);
		m_buffer[index].free_next = m_free_head;
		m_free_head = index;
		--m_size;
	}

	PCSX2_FORCE_INLINE void MoveFront(const u16 index)
	{
		if (FirstIndex() != index)
		{
			ListRemove(index);
			ListInsertFront(index);
		}
	}

	// Returns mutable element data for an index produced and owned by this list.
	PCSX2_FORCE_INLINE T& MutableData(const u16 index)
	{
		return m_buffer[index].data;
	}

	PCSX2_FORCE_INLINE const FastListIterator<T> begin() const
	{
		return FastListIterator<T>(this, FirstIndex());
	}

	PCSX2_FORCE_INLINE const FastListIterator<T> end() const
	{
		return FastListIterator<T>(this, 0);
	}

	PCSX2_FORCE_INLINE FastListIterator<T> erase(FastListIterator<T> i)
	{
		EraseIndex(i.Index());
		return ++i;
	}

	PCSX2_FORCE_INLINE const FastListReverseIterator<T> rbegin() const
	{
		return FastListReverseIterator<T>(this, LastIndex());
	}

	PCSX2_FORCE_INLINE const FastListReverseIterator<T> rend() const
	{
		return FastListReverseIterator<T>(this, 0);
	}

private:
	// Accessed by FastListIterator<T> using class friendship
	PCSX2_FORCE_INLINE const T& Data(const u16 index) const
	{
		return m_buffer[index].data;
	}

	// Accessed by FastListIterator<T> using class friendship
	PCSX2_FORCE_INLINE u16 NextIndex(const u16 index) const
	{
		return m_buffer[index].next_index;
	}

	// Accessed by FastListIterator<T> using class friendship
	PCSX2_FORCE_INLINE u16 PrevIndex(const u16 index) const
	{
		return m_buffer[index].prev_index;
	}

	PCSX2_FORCE_INLINE u16 FirstIndex() const
	{
		return m_buffer[0].next_index;
	}

	PCSX2_FORCE_INLINE u16 LastIndex() const
	{
		return m_buffer[0].prev_index;
	}

	PCSX2_FORCE_INLINE bool Full() const
	{
		// The minus one is due to the presence of the auxiliary element
		return size() == m_capacity - 1;
	}

	PCSX2_FORCE_INLINE void ListInsertFront(const u16 index)
	{
		// Update prev / next indexes to add m_buffer[index] to the chain
		Element<T>& head = m_buffer[0];
		m_buffer[index].prev_index = 0;
		m_buffer[index].next_index = head.next_index;
		m_buffer[head.next_index].prev_index = index;
		head.next_index = index;
	}

	PCSX2_FORCE_INLINE void ListRemove(const u16 index)
	{
		// Update prev / next indexes to remove m_buffer[index] from the chain
		const Element<T>& to_remove = m_buffer[index];
		m_buffer[to_remove.prev_index].next_index = to_remove.next_index;
		m_buffer[to_remove.next_index].prev_index = to_remove.prev_index;
	}

	void Grow()
	{
		if (m_capacity == USHRT_MAX)
		{
			pxFailRel("FastList exhausted its 16-bit indices.");
			std::abort(); // Ignoring the assertion would overwrite the sentinel.
		}

		const u16 capacity = m_capacity <= USHRT_MAX / 2 ? static_cast<u16>(m_capacity * 2) : USHRT_MAX;
		Element<T>* buffer = static_cast<Element<T>*>(_aligned_malloc(capacity * sizeof(Element<T>), 64));
		if (!buffer)
		{
			pxFailRel("Failed to grow GS list.");
			std::abort();
		}

		// Grow is reached only with no free elements. Preserve all indices.
		std::memcpy(buffer, m_buffer, m_capacity * sizeof(Element<T>));
		ReleaseBuffer();
		m_buffer = buffer;
		m_capacity = capacity;
	}
};


// The occupancy bits keep invalidation from fetching a list header for
// every empty VRAM page. Removal can clear several bits during a walk.
template <class T, size_t Pages>
class FastListPageMap
{
	static_assert(Pages % 64 == 0);
	std::array<u64, Pages / 64> m_active{};
	std::array<FastList<T>, Pages> m_lists;

public:
	FastList<T>& operator[](u32 page) { return m_lists[page]; }

	bool Occupied(u32 page) const
	{
		return (m_active[page / 64] & (u64{1} << (page % 64))) != 0;
	}

	// Visitors can remove textures but never insert them. A bit cleared
	// during a visit can at worst produce a visit to an empty list.
	template <typename Fn>
	void VisitRange(u32 first, u32 count, Fn&& visit) const
	{
		if (count == 1)
		{
			const u32 page = first % Pages;
			if (Occupied(page))
			{
				visit(page);
			}
			return;
		}
		while (count)
		{
			const u32 page = first % Pages;
			const u32 span = std::min(count, 64u - page % 64);
			u64 active = (m_active[page / 64] >> (page % 64)) & (~u64{0} >> (64 - span));
			while (active)
			{
				visit(page + static_cast<u32>(std::countr_zero(active)));
				active &= active - 1;
			}
			first += span;
			count -= span;
		}
	}

	u16 Insert(u32 page, T value)
	{
		const u16 index = m_lists[page].InsertFront(value);
		m_active[page / 64] |= u64{1} << (page % 64);
		return index;
	}

	void Erase(u32 page, u16 index)
	{
		m_lists[page].EraseIndex(index);
		if (m_lists[page].empty())
		{
			m_active[page / 64] &= ~(u64{1} << (page % 64));
		}
	}

	void Clear()
	{
		m_active.fill(0);
		for (FastList<T>& list : m_lists)
		{
			list.clear();
		}
	}
};

// A texture's page traversal order stays fixed from insertion to eviction.
// Keep the handles in that order instead of reserving one per VRAM page.
class FastListPageLinks
{
	std::array<u16, 32> m_inline;
	std::unique_ptr<u16[]> m_large;

public:
	template <typename Pages, typename Map, typename Texture>
	void Insert(const Pages& pages, Map& map, Texture* texture)
	{
		const u32 capacity = pages.maxPageCount();
		if (capacity > m_inline.size())
		{
			m_large = std::make_unique_for_overwrite<u16[]>(capacity);
		}
		u16* const handles = m_large ? m_large.get() : m_inline.data();
		u32 i = 0;
		pages.loopPages([&](u32 page) {
			pxAssert(i < capacity);
			handles[i++] = map.Insert(page, texture);
		});
	}

	template <typename Pages, typename Map>
	void Erase(const Pages& pages, Map& map) const
	{
		const u16* const handles = m_large ? m_large.get() : m_inline.data();
		u32 i = 0;
		pages.loopPages([&](u32 page) {
			map.Erase(page, handles[i++]);
		});
	}
};

template <class T>
// This iterator is const_iterator
class FastListIterator
{
private:
	const FastList<T>* m_fastlist;
	u16 m_index;

public:
	PCSX2_FORCE_INLINE FastListIterator(const FastList<T>* fastlist, const u16 index)
	{
		m_fastlist = fastlist;
		m_index = index;
	}

	PCSX2_FORCE_INLINE bool operator!=(const FastListIterator<T>& other) const
	{
		return (m_index != other.m_index);
	}

	PCSX2_FORCE_INLINE bool operator==(const FastListIterator<T>& other) const
	{
		return (m_index == other.m_index);
	}

	// Prefix increment
	PCSX2_FORCE_INLINE const FastListIterator<T>& operator++()
	{
		m_index = m_fastlist->NextIndex(m_index);
		return *this;
	}

	// Postfix increment
	PCSX2_FORCE_INLINE const FastListIterator<T> operator++(int)
	{
		FastListIterator<T> copy(*this);
		++(*this);
		return copy;
	}

	// Prefix decrement
	PCSX2_FORCE_INLINE const FastListIterator<T>& operator--()
	{
		m_index = m_fastlist->PrevIndex(m_index);
		return *this;
	}

	// Postfix decrement
	PCSX2_FORCE_INLINE const FastListIterator<T> operator--(int)
	{
		FastListIterator<T> copy(*this);
		--(*this);
		return copy;
	}

	PCSX2_FORCE_INLINE const T& operator*() const
	{
		return m_fastlist->Data(m_index);
	}

	PCSX2_FORCE_INLINE u16 Index() const
	{
		return m_index;
	}
};

template <class T>
// This iterator is const_iterator
class FastListReverseIterator
{
private:
	const FastList<T>* m_fastlist;
	u16 m_index;

public:
	PCSX2_FORCE_INLINE FastListReverseIterator(const FastList<T>* fastlist, const u16 index)
	{
		m_fastlist = fastlist;
		m_index = index;
	}

	PCSX2_FORCE_INLINE bool operator!=(const FastListReverseIterator<T>& other) const
	{
		return (m_index != other.m_index);
	}

	PCSX2_FORCE_INLINE bool operator==(const FastListReverseIterator<T>& other) const
	{
		return (m_index == other.m_index);
	}

	// Prefix increment
	PCSX2_FORCE_INLINE const FastListReverseIterator<T>& operator++()
	{
		m_index = m_fastlist->PrevIndex(m_index);
		return *this;
	}

	// Postfix increment
	PCSX2_FORCE_INLINE const FastListReverseIterator<T> operator++(int)
	{
		FastListReverseIterator<T> copy(*this);
		++(*this);
		return copy;
	}

	// Prefix decrement
	PCSX2_FORCE_INLINE const FastListReverseIterator<T>& operator--()
	{
		m_index = m_fastlist->NextIndex(m_index);
		return *this;
	}

	// Postfix decrement
	PCSX2_FORCE_INLINE const FastListReverseIterator<T> operator--(int)
	{
		FastListReverseIterator<T> copy(*this);
		--(*this);
		return copy;
	}

	PCSX2_FORCE_INLINE const T& operator*() const
	{
		return m_fastlist->Data(m_index);
	}

	PCSX2_FORCE_INLINE u16 Index() const
	{
		return m_index;
	}
};
