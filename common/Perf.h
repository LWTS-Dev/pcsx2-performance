// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#pragma once

#include "common/Pcsx2Types.h"

#include <cstddef>

namespace Perf
{
	struct CodeRegion
	{
		const void* data;
		size_t size;
	};

	class Group
	{
		const char* const m_prefix;

	public:
		explicit constexpr Group(const char* const prefix)
			: m_prefix(prefix)
		{
		}
		[[nodiscard]] bool HasPrefix() const { return (m_prefix && m_prefix[0]); }

		void Register(const CodeRegion code, const char* const symbol) const;
		void RegisterPC(const CodeRegion code, const u32 pc) const;
		void RegisterKey(const CodeRegion code, const char* const prefix, const u64 key) const;
	};

	extern const Group any;
	extern const Group ee;
	extern const Group iop;
	extern const Group vu0;
	extern const Group vu1;
	extern const Group vif;
} // namespace Perf
