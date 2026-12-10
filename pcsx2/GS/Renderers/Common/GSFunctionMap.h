// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#pragma once

#include "GS/GSExtra.h"
#include "GS/Renderers/SW/GSScanlineEnvironment.h"

#include "common/HostSys.h"

#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <limits>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

struct GSDrawStats
{
	const u64 frame;
	const u64 ticks;
	const int actual;
	const int total;
	const int prims;
};

template <class KEY, class VALUE>
class GSFunctionMap
{
	struct FunctionStats
	{
		u64 frame = std::numeric_limits<u64>::max();
		u64 frames = 0;
		u64 prims = 0;
		u64 ticks = 0;
		u64 actual = 0;
		u64 total = 0;
	};

	using FunctionMap = std::unordered_map<KEY, VALUE>;
	using StatsMap = std::unordered_map<KEY, FunctionStats>;
	using StatsEntry = std::pair<KEY, FunctionStats>;

	FunctionMap m_functions;
	StatsMap m_stats;
	std::mutex m_stats_mutex;

protected:
	virtual VALUE GetDefaultFunction(KEY key) = 0;

	void ClearFunctions()
	{
		m_functions.clear();
	}

public:
	GSFunctionMap() = default;
	virtual ~GSFunctionMap() = default;

	VALUE operator[](const KEY key)
	{
		const typename FunctionMap::const_iterator function = m_functions.find(key);
		if (function == m_functions.end())
		{
			const VALUE generated_function = GetDefaultFunction(key);
			m_functions.emplace(key, generated_function);
			return generated_function;
		}

		return function->second;
	}

	void UpdateStats(const KEY key, const GSDrawStats& draw)
	{
		const std::lock_guard<std::mutex> lock(m_stats_mutex);
		FunctionStats& stats = m_stats[key];
		if (stats.frame != draw.frame)
		{
			stats.frame = draw.frame;
			stats.frames++;
		}

		stats.prims += static_cast<u64>(draw.prims);
		stats.ticks += draw.ticks;
		stats.actual += static_cast<u64>(draw.actual);
		stats.total += static_cast<u64>(draw.total);

		pxAssert(stats.total >= stats.actual);
	}

	void PrintStats()
	{
		std::vector<StatsEntry> sorted;
		{
			const std::lock_guard<std::mutex> lock(m_stats_mutex);
			sorted.reserve(m_stats.size());
			for (const typename StatsMap::value_type& entry : m_stats)
				sorted.emplace_back(entry.first, entry.second);
		}

		u64 totalTicks = 0;
		for (const StatsEntry& entry : sorted)
			totalTicks += entry.second.ticks;

		const double tick_us = 1.0 / static_cast<double>(GetTickFrequency());
		const double tick_ms = tick_us / 1000;
		const double tick_ns = tick_us * 1000;

		printf("GS stats\n");

		printf("       key       | frames | prims |       runtime       |          pixels\n");
		printf("                 |        |  #/f  |   pct   ms/f  ns/px |    #/f   #/prim overdraw\n");

		std::sort(sorted.begin(), sorted.end(), [](const StatsEntry& left, const StatsEntry& right) { return left.second.ticks > right.second.ticks; });

		for (const StatsEntry& entry : sorted)
		{
			const FunctionStats& stats = entry.second;
			if (stats.frames == 0 || stats.actual == 0)
				continue;

			const u64 tpf = stats.ticks / stats.frames;
			const double runtime_percent = totalTicks == 0 ? 0.0 : static_cast<double>(stats.ticks) * 100.0 / static_cast<double>(totalTicks);

			printf("%016" PRIx64 " | %6" PRIu64 " | %5" PRIu64 " | %5.2f%% %5.1f %6.1f | %8" PRIu64 " %6" PRIu64 " %5.2f%%\n",
				static_cast<u64>(entry.first),
				stats.frames,
				stats.prims / stats.frames,
				runtime_percent,
				static_cast<double>(tpf) * tick_ms,
				(static_cast<double>(stats.ticks) * tick_ns) / static_cast<double>(stats.actual),
				stats.actual / stats.frames,
				stats.actual / (stats.prims ? stats.prims : 1),
				static_cast<double>(stats.total - stats.actual) * 100.0 / static_cast<double>(stats.total));
		}
	}
};

// --------------------------------------------------------------------------------------
//  GSCodeReserve
// --------------------------------------------------------------------------------------
// Stores code buffers for the GS software JIT.
//
namespace GSCodeReserve
{
	void ResetMemory();

	size_t GetMemoryUsed();

	u8* ReserveMemory(size_t size);
	void CommitMemory(size_t size);
} // namespace GSCodeReserve

template <class CG, class KEY, class VALUE>
class GSCodeGeneratorFunctionMap : public GSFunctionMap<KEY, VALUE>
{
	using GeneratedFunctionMap = std::unordered_map<KEY, VALUE>;

	const std::string m_name;
	GeneratedFunctionMap m_cgmap;

	static constexpr size_t MAX_SIZE = 8192;

public:
	explicit GSCodeGeneratorFunctionMap(std::string name)
		: m_name(std::move(name))
	{
	}

	~GSCodeGeneratorFunctionMap() override = default;

	void Clear()
	{
		GSFunctionMap<KEY, VALUE>::ClearFunctions();
		m_cgmap.clear();
	}

	VALUE GetDefaultFunction(const KEY key) override
	{
		const typename GeneratedFunctionMap::const_iterator generated = m_cgmap.find(key);
		if (generated != m_cgmap.end())
			return generated->second;

		u8* const code_ptr = GSCodeReserve::ReserveMemory(MAX_SIZE);
		if (code_ptr == nullptr)
			return nullptr;

		HostSys::BeginCodeWrite();

		CG cg(key, code_ptr, MAX_SIZE);
		cg.Generate();
		pxAssert(cg.GetSize() < MAX_SIZE);

#if 0
		fprintf(stderr, "%s Location:%p Size:%zu Key:%llx\n", m_name.c_str(), static_cast<void*>(code_ptr), cg.GetSize(), static_cast<u64>(key));
		GSScanlineSelector sel(key);
		sel.Print();
#endif

		const u32 size = static_cast<u32>(cg.GetSize());
		GSCodeReserve::CommitMemory(size);

		HostSys::EndCodeWrite();
		HostSys::FlushInstructionCache(code_ptr, size);

		const VALUE function = reinterpret_cast<VALUE>(code_ptr);
		m_cgmap.emplace(key, function);
		return function;
	}
};
