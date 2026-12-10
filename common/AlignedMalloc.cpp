// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

// This module implements the aligned allocation API on platforms without the MS CRT.

#if !defined(_WIN32)

#include "common/AlignedMalloc.h"
#include "common/Assertions.h"

#include <algorithm>
#include <bit>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <limits>

void* _aligned_malloc(const std::size_t size, const std::size_t align)
{
	pxAssert(align < 0x10000);
	if (!std::has_single_bit(align))
	{
		errno = EINVAL;
		return nullptr;
	}

	const std::size_t allocation_alignment = std::max(align, sizeof(void*));
#if (defined(__USE_ISOC11) && !defined(ASAN_WORKAROUND)) || defined(__APPLE__)
	// C11 requires aligned sizes; rounding also avoids the macOS unaligned-size slowdown.
	const std::size_t alignment_mask = allocation_alignment - 1;
	if (size > std::numeric_limits<std::size_t>::max() - alignment_mask)
	{
		errno = ENOMEM;
		return nullptr;
	}

	const std::size_t allocation_size = (size + alignment_mask) & ~alignment_mask;
#else
	const std::size_t allocation_size = size;
#endif

#if defined(__USE_ISOC11) && !defined(ASAN_WORKAROUND)
	return std::aligned_alloc(allocation_alignment, allocation_size);
#else
	void* result = nullptr;
	const int error = posix_memalign(&result, allocation_alignment, allocation_size);
	if (error != 0)
	{
		errno = error;
		return nullptr;
	}

	return result;
#endif
}

void* pcsx2_aligned_realloc(void* const handle, const std::size_t new_size, const std::size_t align, const std::size_t old_size)
{
	pxAssert(align < 0x10000);

	void* const newbuf = _aligned_malloc(new_size, align);
	if (newbuf == nullptr)
		return nullptr;
	if (handle == nullptr)
		return newbuf;

	const std::size_t copy_size = std::min(old_size, new_size);
	std::memcpy(newbuf, handle, copy_size);
	_aligned_free(handle);
	return newbuf;
}

PCSX2_FORCE_INLINE void _aligned_free(void* const pmem)
{
	std::free(pmem);
}
#endif
