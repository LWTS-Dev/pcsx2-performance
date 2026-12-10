// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "GS/Renderers/Common/GSFunctionMap.h"
#include "Memory.h"

#include <cstdio>
#include <cstdlib>

namespace GSCodeReserve
{
	struct CodeBufferState
	{
		u8* base = nullptr;
		size_t used = 0;
	};

	static CodeBufferState s_buffer;
} // namespace GSCodeReserve

void GSCodeReserve::ResetMemory()
{
	s_buffer = {.base = SysMemory::GetSWRec(), .used = 0};
}

size_t GSCodeReserve::GetMemoryUsed()
{
	return s_buffer.used;
}

u8* GSCodeReserve::ReserveMemory(const size_t size)
{
	if (s_buffer.base == nullptr)
	{
		std::fputs("GSCodeReserve: failed_input=uninitialized_buffer skipped=reservation severity=fatal\n", stderr);
		std::abort();
	}

	const size_t available = HostMemoryMap::SWrecSize - s_buffer.used;
	if (size > available)
		return nullptr;

	return s_buffer.base + s_buffer.used;
}

void GSCodeReserve::CommitMemory(const size_t size)
{
	if (s_buffer.base == nullptr)
	{
		std::fputs("GSCodeReserve: failed_input=uninitialized_buffer skipped=commit severity=fatal\n", stderr);
		std::abort();
	}

	const size_t available = HostMemoryMap::SWrecSize - s_buffer.used;
	if (size > available)
	{
		std::fprintf(stderr, "GSCodeReserve: failed_input=committed_size requested=%zu remaining=%zu skipped=cursor_advance severity=fatal\n", size, available);
		std::abort();
	}

	s_buffer.used += size;
}
