// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "GSRingHeap.h"

#include "common/AlignedMalloc.h" // IWYU pragma: keep
#include "common/Assertions.h"
#include "common/Pcsx2Defs.h"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <memory>
#include <optional>

namespace
{
	/// Align `value` to `align` bytes
	template <size_t align>
	constexpr size_t alignTo(const size_t value)
	{
		return ((value + (align - 1)) / align) * align;
	}
} // namespace

/// GSRingHeap operates as a ring buffer, with usage counters for each quadrant
/// If a new quadrant needs to be used but is still in use by existing allocations,
///   the buffer is orphaned and a replaced with a new, larger buffer
struct GSRingHeap::Buffer
{
	friend class GSRingHeap;

	static const size_t BEGINNING_OFFSET;
	static constexpr uint32_t QUADRANT_COUNT = 4;
	static constexpr uint32_t INITIAL_QUADRANT_SHIFT = 14;
	static constexpr uint32_t PREFERRED_QUADRANT_SHIFT = 24;
	static constexpr uint32_t MAX_QUADRANT_SHIFT = static_cast<uint32_t>(std::numeric_limits<std::ptrdiff_t>::digits - 1 - std::countr_zero(QUADRANT_COUNT));
	static constexpr size_t MAX_BUFFER_SIZE = size_t{QUADRANT_COUNT} << MAX_QUADRANT_SHIFT;
	static constexpr size_t MAX_ALLOCATION_SIZE = MAX_BUFFER_SIZE / 2;
	static constexpr size_t MAX_ALIGNMENT = MAX_BUFFER_SIZE / QUADRANT_COUNT;
	static constexpr size_t BYTES_PER_MIB = size_t{1024} * size_t{1024};
	static constexpr size_t COUNTER_BITS = std::numeric_limits<uint16_t>::digits;

	static constexpr size_t USAGE_ARR_SIZE = std::numeric_limits<uint64_t>::digits / std::numeric_limits<size_t>::digits;
	static constexpr size_t USAGE_ARR_ELEMS_PER_ENTRY = std::numeric_limits<size_t>::digits / std::numeric_limits<uint16_t>::digits;

	struct AllocationRequest
	{
		const size_t size;
		const size_t align_mask;
		const size_t prefix_size;
	};

	struct Geometry
	{
		const size_t size;
		const uint32_t quadrant_shift;
	};

	/// Refcount, main heap holds onto buffer with a +1
	/// Each allocation adds `sizeof(allocation)`, to allow for detection of buffers being used inefficiently
	///   (e.g. if a buffer is orphaned with very little usage that means allocations aren't being freed in a similar order to being made)
	/// Buffer is freed when the main heap drops it (-1) and every allocation is freed, causing this to reach 0
	std::atomic<size_t> m_amt_allocated;
	/// Holds 4x 16-bit usage counters, indicating how many allocations have been made from the nth quadrant of memory
	/// Merged into `size_t` chunks so that they can be operated on with fewer atomic operations
	std::atomic<size_t> m_usage[USAGE_ARR_SIZE];
	/// Size of whole buffer (including header)
	/// Should be kept to at least 2x the largest allocation
	const size_t m_size;
	/// Offset of new allocations
	size_t m_write_loc;
	/// Amount to rshift buffer offset to get which quadrant it's in (`log2(m_size/4)`)
	const uint32_t m_quadrant_shift;

	explicit Buffer(const Geometry& geometry) noexcept
		: m_amt_allocated{}
		, m_usage{}
		, m_size(geometry.size)
		, m_write_loc(BEGINNING_OFFSET)
		, m_quadrant_shift(geometry.quadrant_shift)
	{
		m_amt_allocated.store(1, std::memory_order_relaxed);
		for (std::atomic<size_t>& usage : m_usage)
			usage.store(0, std::memory_order_relaxed);
	}

	[[nodiscard]] bool canBeginUse(const AllocationRequest& request, const uint64_t usage) const
	{
		const size_t amount = request.size + request.prefix_size;
		if (m_amt_allocated.load(std::memory_order_relaxed) > std::numeric_limits<size_t>::max() - amount)
			return false;

		for (size_t i = 0; i < USAGE_ARR_SIZE; ++i)
		{
			const size_t piece = static_cast<size_t>(usage >> (i * (64 / USAGE_ARR_SIZE)));
			const size_t current = m_usage[i].load(std::memory_order_relaxed);
			for (size_t j = 0; j < USAGE_ARR_ELEMS_PER_ENTRY; ++j)
			{
				const size_t shift = j * COUNTER_BITS;
				if ((piece & (size_t{1} << shift)) != 0 && ((current >> shift) & static_cast<size_t>(UINT16_MAX)) == UINT16_MAX)
					return false;
			}
		}
		return true;
	}

	/// Increment usage counts (use when allocating)
	void beginUse(const uint64_t usage)
	{
		for (size_t i = 0; i < USAGE_ARR_SIZE; i++)
		{
			const size_t piece = static_cast<size_t>(usage >> (i * (64 / USAGE_ARR_SIZE)));
			const size_t prev = m_usage[i].fetch_add(piece, std::memory_order_relaxed);
			for (size_t j = 0; j < USAGE_ARR_ELEMS_PER_ENTRY; j++)
			{
				[[maybe_unused]] const uint16_t section = prev >> (j * COUNTER_BITS);
				pxAssert((piece & (size_t{1} << (j * COUNTER_BITS))) == 0 || section != UINT16_MAX);
			}
		}
	}

	/// Decrement usage counts (use when freeing)
	void endUse(const uint64_t usage)
	{
		for (size_t i = 0; i < USAGE_ARR_SIZE; i++)
		{
			const size_t piece = static_cast<size_t>(usage >> (i * (64 / USAGE_ARR_SIZE)));
			m_usage[i].fetch_sub(piece, std::memory_order_release);
		}
	}

	/// Check if the given quadrant is still in use
	bool isStillInUse(const uint32_t quadrant) const
	{
		const size_t arridx = (quadrant / USAGE_ARR_ELEMS_PER_ENTRY) % USAGE_ARR_SIZE;
		const size_t shift = (quadrant % USAGE_ARR_ELEMS_PER_ENTRY) * COUNTER_BITS;
		return ((m_usage[arridx].load(std::memory_order_acquire) >> shift) & static_cast<size_t>(UINT16_MAX)) != 0;
	}

	uint32_t quadrant(const size_t off) const
	{
		return static_cast<uint32_t>(off >> m_quadrant_shift);
	}

	/// Calculate a usage mask from an offset + size
	uint64_t usageMask(const size_t begin_off, const size_t size) const
	{
		// We guarantee size <= two quadrants
		// Therefore we only need to check beginning, middle, and end
		uint64_t mask = 0;
		mask |= 1ull << (quadrant(begin_off) * COUNTER_BITS);
		const size_t mid_off = begin_off + size / 2;
		mask |= 1ull << (quadrant(mid_off) * COUNTER_BITS);
		const size_t end_off = begin_off + size - 1;
		mask |= 1ull << (quadrant(end_off) * COUNTER_BITS);
		return mask;
	}

	/// Decrement the main amt_allocated refcount
	void decref(const size_t amt)
	{
		if (m_amt_allocated.fetch_sub(amt, std::memory_order_release) == amt)
		{
			std::atomic_thread_fence(std::memory_order_acquire);
			std::destroy_at(this);
			_aligned_free(static_cast<void*>(this));
		}
	}

	/// Free an allocation
	void free(void* const allocation, const size_t size)
	{
		const char* const base = reinterpret_cast<const char*>(this);
		const size_t begin_off = static_cast<const char*>(allocation) - base;
		endUse(usageMask(begin_off, size));
		decref(size);
	}

	[[nodiscard]] std::optional<size_t> alignedOffset(const AllocationRequest& request, const size_t write_loc)
	{
		if (request.prefix_size > m_size)
			return std::nullopt;
		if (write_loc > m_size - request.prefix_size)
			return std::nullopt;

		const size_t start = write_loc + request.prefix_size;
		char* const base = reinterpret_cast<char*>(this);
		void* address = base + start;
		size_t space = m_size - start;
		if (!std::align(request.align_mask + 1, request.size, address, space))
			return std::nullopt;

		return static_cast<size_t>(static_cast<char*>(address) - base);
	}

	[[nodiscard]] void* alloc(const AllocationRequest& request)
	{
		const uint32_t prev_quadrant = quadrant(m_write_loc - 1);
		std::optional<size_t> offset = alignedOffset(request, m_write_loc);
		const bool wrapped = !offset.has_value();
		if (wrapped)
			offset = alignedOffset(request, BEGINNING_OFFSET);
		if (!offset.has_value())
			return nullptr;

		const size_t base_off = offset.value();
		const size_t begin_off = base_off - request.prefix_size;
		const size_t amount = request.size + request.prefix_size;
		const uint32_t begin_quadrant = quadrant(begin_off);
		const uint32_t end_quadrant = quadrant(begin_off + amount - 1);
		const uint64_t usage_mask = usageMask(begin_off, amount);
		const uint32_t first_checked = wrapped ? begin_quadrant : std::max(begin_quadrant, prev_quadrant + 1);
		for (uint32_t current = first_checked; current <= end_quadrant; ++current)
		{
			if (isStillInUse(current))
				return nullptr;
		}
		if (!canBeginUse(request, usage_mask))
			return nullptr;

		m_write_loc = base_off + request.size;
		beginUse(usage_mask);
		m_amt_allocated.fetch_add(request.size + request.prefix_size, std::memory_order_relaxed);
		return reinterpret_cast<char*>(this) + base_off - request.prefix_size;
	}

	[[nodiscard]] static Buffer* make(const uint32_t quadrant_shift)
	{
		if (quadrant_shift < INITIAL_QUADRANT_SHIFT)
		{
			std::fprintf(stderr, "GSRingHeap: Buffer shift %llu is below the initial arena size. Aborting allocation.\n", static_cast<unsigned long long>(quadrant_shift));
			std::abort();
		}
		if (quadrant_shift > MAX_QUADRANT_SHIFT)
		{
			std::fprintf(stderr, "GSRingHeap: Buffer shift %llu exceeds the offset representation. Aborting allocation.\n", static_cast<unsigned long long>(quadrant_shift));
			std::abort();
		}

		const size_t size = size_t{QUADRANT_COUNT} << quadrant_shift;
		Buffer* const buffer = reinterpret_cast<Buffer*>(_aligned_malloc(size, 32));
		if (!buffer)
		{
			std::fprintf(stderr, "GSRingHeap: Failed to allocate %zu bytes for a buffer. Aborting allocation.\n", size);
			std::abort();
		}

		const Geometry geometry{.size = size, .quadrant_shift = quadrant_shift};
		return std::construct_at(buffer, geometry);
	}
};

constinit const size_t GSRingHeap::Buffer::BEGINNING_OFFSET = alignTo<64>(sizeof(Buffer));
constexpr size_t GSRingHeap::MIN_ALIGN;

GSRingHeap::GSRingHeap()
{
	m_current_buffer = Buffer::make(Buffer::INITIAL_QUADRANT_SHIFT); // Start with 64k buffer
}

GSRingHeap::~GSRingHeap() noexcept
{
	orphanBuffer();
}

void GSRingHeap::orphanBuffer() noexcept
{
	m_current_buffer->decref(1);
}

void* GSRingHeap::alloc_internal(const size_t size, const size_t align_mask, size_t prefix_size)
{
	if (prefix_size > Buffer::MAX_ALLOCATION_SIZE - sizeof(Buffer*))
	{
		std::fprintf(stderr, "GSRingHeap: Tracking prefix of %zu bytes exceeds the arena representation. Aborting allocation.\n", prefix_size);
		std::abort();
	}
	if (prefix_size % alignof(Buffer*) != 0)
	{
		std::fprintf(stderr, "GSRingHeap: Tracking prefix of %zu bytes cannot align its buffer pointer. Aborting allocation.\n", prefix_size);
		std::abort();
	}
	if (align_mask >= Buffer::MAX_ALIGNMENT)
	{
		std::fprintf(stderr, "GSRingHeap: Alignment mask %zu exceeds the arena representation. Aborting allocation.\n", align_mask);
		std::abort();
	}
	const size_t alignment = align_mask + 1;
	if (alignment < MIN_ALIGN)
	{
		std::fprintf(stderr, "GSRingHeap: Alignment %zu cannot hold allocation metadata. Aborting allocation.\n", alignment);
		std::abort();
	}
	if (!std::has_single_bit(alignment))
	{
		std::fprintf(stderr, "GSRingHeap: Alignment %zu is not a power of two. Aborting allocation.\n", alignment);
		std::abort();
	}

	prefix_size += sizeof(Buffer*); // Add space for a pointer to the buffer
	if (size > Buffer::MAX_ALLOCATION_SIZE - prefix_size)
	{
		std::fprintf(stderr, "GSRingHeap: Payload of %zu bytes exceeds the arena representation. Aborting allocation.\n", size);
		std::abort();
	}
	const Buffer::AllocationRequest request{.size = size, .align_mask = align_mask, .prefix_size = prefix_size};
	const size_t total_size = request.size + request.prefix_size;

	if (total_size <= (m_current_buffer->m_size / 2) && alignment <= (m_current_buffer->m_size / Buffer::QUADRANT_COUNT))
	{
		if (void* const ptr = m_current_buffer->alloc(request))
		{
			Buffer** const bptr = std::construct_at(static_cast<Buffer**>(ptr), m_current_buffer);
			return static_cast<void*>(bptr + 1);
		}
		else if (IsDevBuild)
		{
			const size_t total = m_current_buffer->m_size;
			if (total >= Buffer::BYTES_PER_MIB)
			{
				const size_t used = m_current_buffer->m_amt_allocated.load(std::memory_order_relaxed) - 1;
				if (used < total / Buffer::QUADRANT_COUNT)
				{
					std::fprintf(stderr, "GSRingHeap: Orphaning %zuMiB buffer with %zu bytes still tracked.\n", total / Buffer::BYTES_PER_MIB, used);
				}
			}
		}
	}

	// Couldn't allocate, orphan buffer and make a new one
	const uint32_t previous_shift = m_current_buffer->m_quadrant_shift;
	uint32_t shift = previous_shift;
	if (shift < Buffer::MAX_QUADRANT_SHIFT)
		++shift;
	while (total_size > (size_t{2} << shift) || alignment > (size_t{1} << shift))
		++shift;

	if (shift > previous_shift && shift > Buffer::PREFERRED_QUADRANT_SHIFT && total_size <= (size_t{2} << (shift - 1)) && alignment <= (size_t{1} << (shift - 1)))
	{
		// If this needs to be >64 mb, we're doing something wrong
		std::fprintf(stderr, "GSRingHeap: Refusing to grow to %zuMiB\n", (size_t{Buffer::QUADRANT_COUNT} << shift) / Buffer::BYTES_PER_MIB);
		shift--;
	}
	Buffer* const new_buffer = Buffer::make(shift);
	orphanBuffer();
	m_current_buffer = new_buffer;
	void* const ptr = m_current_buffer->alloc(request);
	if (!ptr)
	{
		std::fprintf(stderr, "GSRingHeap: Fresh arena cannot satisfy its validated request. Aborting allocation.\n");
		std::abort();
	}

	Buffer** const bptr = std::construct_at(static_cast<Buffer**>(ptr), m_current_buffer);
	return static_cast<void*>(bptr + 1);
}

void GSRingHeap::free_internal(void* const ptr, size_t size) noexcept
{
	size += sizeof(Buffer*);
	Buffer** const bptr = static_cast<Buffer**>(ptr) - 1;
	(*bptr)->free(static_cast<void*>(bptr), size);
}
