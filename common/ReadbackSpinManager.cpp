// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "ReadbackSpinManager.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <limits>
#include <vector>

namespace
{
	constexpr s64 BaseSimilarityScore = 0x10;
	constexpr s64 MatchingReadbackCountScore = 0x10000;
	constexpr s64 AlignedReadbackScore = 0x1000;
	constexpr s64 MatchingDrawSizeScore = 0x100;
	constexpr s64 SimilarDrawSizeScore = 0x10;
	constexpr s64 MatchingFrameEndScore = 0x1000;
	constexpr u32 DrawSlackDivisor = 8;
	constexpr u32 InitialSpinCycles = 128;

	[[nodiscard]] u32 RecommendedSpinCycles(const double cycles)
	{
		if (!std::isfinite(cycles))
			return 0;
		if (cycles <= 0)
			return 0;

		if (cycles >= static_cast<double>(std::numeric_limits<u32>::max()))
			return std::numeric_limits<u32>::max();

		return static_cast<u32>(cycles);
	}

	[[nodiscard]] bool EventIsReadback(const ReadbackSpinManager::Event& event)
	{
		return event.kind == ReadbackSpinManager::Event::Kind::Readback;
	}

	[[nodiscard]] bool EventIsDraw(const ReadbackSpinManager::Event& event)
	{
		return event.kind == ReadbackSpinManager::Event::Kind::Draw;
	}

	[[nodiscard]] bool IsCompleted(const ReadbackSpinManager::Event& event)
	{
		return event.timing.begin != event.timing.end;
	}

	struct FrameComparison
	{
		const std::vector<ReadbackSpinManager::Event>& current;
		const std::vector<ReadbackSpinManager::Event>& candidate;
	};

	[[nodiscard]] s64 Similarity(const FrameComparison& frames)
	{
		const std::vector<ReadbackSpinManager::Event>& a = frames.current;
		const std::vector<ReadbackSpinManager::Event>& b = frames.candidate;
		const std::vector<ReadbackSpinManager::Event>::difference_type a_num_readbacks = std::count_if(a.begin(), a.end(), EventIsReadback);
		const std::vector<ReadbackSpinManager::Event>::difference_type b_num_readbacks = std::count_if(b.begin(), b.end(), EventIsReadback);
		const std::size_t size_delta = (a.size() > b.size()) ? a.size() - b.size() : b.size() - a.size();
		s64 score = BaseSimilarityScore - static_cast<s64>(size_delta);

		if (a_num_readbacks == b_num_readbacks)
			score += MatchingReadbackCountScore;

		std::vector<ReadbackSpinManager::Event>::const_iterator a_idx = a.begin();
		std::vector<ReadbackSpinManager::Event>::const_iterator b_idx = b.begin();
		while (a_idx != a.end() && b_idx != b.end())
		{
			if (EventIsReadback(*a_idx) && EventIsReadback(*b_idx))
			{
				// Same number of events between readbacks.
				score += AlignedReadbackScore;
			}
			else if (EventIsReadback(*a_idx))
			{
				b_idx++;
				continue;
			}
			else if (EventIsReadback(*b_idx))
			{
				a_idx++;
				continue;
			}
			else if (a_idx->size == b_idx->size)
			{
				score += MatchingDrawSizeScore;
			}
			else if (a_idx->size / 2u <= b_idx->size && b_idx->size / 2u <= a_idx->size)
			{
				score += SimilarDrawSizeScore;
			}
			a_idx++;
			b_idx++;
		}
		if (a_idx == a.end() && b_idx == b.end())
			score += MatchingFrameEndScore;

		return score;
	}
} // namespace

u32 ReadbackSpinManager::PrevFrameNo(const u32 frame)
{
	return (frame == 0) ? FrameCount - 1u : frame - 1u;
}

u32 ReadbackSpinManager::NextFrameNo(const u32 frame)
{
	const u32 next_frame = frame + 1u;
	if (next_frame >= FrameCount)
		return 0;
	return next_frame;
}

void ReadbackSpinManager::ReadbackRequested()
{
	Frame& frame = m_frames[m_current_frame];
	if (frame.generation == InvalidGeneration)
		return;
	if (frame.events.size() >= EventCapacity)
	{
		std::fputs("ReadbackSpinManager: readback capture skipped; frame event capacity exceeded.\n", stderr);
		return;
	}

	frame.events.push_back(Event{.kind = Event::Kind::Readback});
	const std::vector<Event>& reference = m_frames[m_reference_frame].events;
	while (reference.size() > m_reference_frame_idx && !EventIsReadback(reference[m_reference_frame_idx]))
		m_reference_frame_idx++;
	if (reference.size() > m_reference_frame_idx)
		m_reference_frame_idx++;
}

void ReadbackSpinManager::NextFrame()
{
	const u32 prev_frame_0 = PrevFrameNo(m_current_frame);
	const u32 prev_frame_1 = PrevFrameNo(prev_frame_0);
	const s64 similarity_0 = Similarity(FrameComparison{.current = m_frames[m_current_frame].events, .candidate = m_frames[prev_frame_0].events});
	const s64 similarity_1 = Similarity(FrameComparison{.current = m_frames[m_current_frame].events, .candidate = m_frames[prev_frame_1].events});

	m_reference_frame = (similarity_1 > similarity_0) ? prev_frame_0 : m_current_frame;
	m_reference_frame_idx = 0;
	m_current_frame = NextFrameNo(m_current_frame);
	Frame& next = m_frames[m_current_frame];
	next.events.clear();
	if (next.generation == InvalidGeneration)
		return;
	next.generation++;
	if (next.generation == InvalidGeneration)
		std::fputs("ReadbackSpinManager: frame capture disabled; generation space exhausted.\n", stderr);
}

const ReadbackSpinManager::Event* ReadbackSpinManager::FindNextDraw(const u32 frame) const
{
	const std::vector<Event>& events = m_frames[frame].events;
	const std::vector<Event>::const_iterator next = std::find_if(
		events.begin() + static_cast<std::vector<Event>::difference_type>(m_reference_frame_idx) + 1, events.end(), EventIsDraw);
	if (next != events.end())
		return &*next;

	const std::vector<Event>& following = m_frames[NextFrameNo(frame)].events;
	const std::vector<Event>::const_iterator next_in_frame = std::find_if(following.begin(), following.end(), EventIsDraw);
	if (next_in_frame == following.end())
		return nullptr;
	return &*next_in_frame;
}

ReadbackSpinManager::DrawSubmittedReturn ReadbackSpinManager::DrawSubmitted(const u64 size)
{
	Frame& frame = m_frames[m_current_frame];
	if (frame.generation == InvalidGeneration)
		return {};
	if (frame.events.size() >= EventCapacity)
	{
		std::fputs("ReadbackSpinManager: draw capture skipped; frame event capacity exceeded.\n", stderr);
		return {};
	}

	const u32 idx = static_cast<u32>(frame.events.size());
	DrawSubmittedReturn out{.id = DrawId{.frame = m_current_frame, .index = idx, .generation = frame.generation}};
	frame.events.push_back(Event{.size = size});

	const std::vector<Event>& reference = m_frames[m_reference_frame].events;
	if (m_reference_frame != m_current_frame && reference.size() > m_reference_frame_idx && EventIsDraw(reference[m_reference_frame_idx]))
	{
		const Event* cur_draw = &reference[m_reference_frame_idx];
		const Event* next_draw = FindNextDraw(m_reference_frame);
		const bool is_one_frame_back = m_reference_frame == PrevFrameNo(m_current_frame);
		if ((!next_draw || !IsCompleted(*cur_draw) || !IsCompleted(*next_draw)) && is_one_frame_back)
		{
			const u32 two_back = PrevFrameNo(m_reference_frame);
			const std::vector<Event>& older = m_frames[two_back].events;
			if (older.size() > m_reference_frame_idx && EventIsDraw(older[m_reference_frame_idx]))
			{
				cur_draw = &older[m_reference_frame_idx];
				next_draw = FindNextDraw(two_back);
			}
		}
		if (next_draw && IsCompleted(*cur_draw) && IsCompleted(*next_draw) && m_spins_per_unit_time != 0)
		{
			const u64 cur_size = cur_draw->size;
			const bool is_similar = cur_size / 2u <= size && size / 2u <= cur_size;
			if (is_similar)
			{
				const u32 current_draw_time = cur_draw->timing.end - cur_draw->timing.begin;
				const s32 gap = static_cast<s32>(next_draw->timing.begin - cur_draw->timing.end);
				const s64 fill = static_cast<s64>(gap) - static_cast<s64>(current_draw_time / DrawSlackDivisor);
				if (fill > 0)
					out.recommended_spin = RecommendedSpinCycles(static_cast<double>(fill) * m_spins_per_unit_time);
			}
		}
		m_reference_frame_idx++;
	}

	if (m_spins_per_unit_time == 0)
		out.recommended_spin = InitialSpinCycles;
	return out;
}

void ReadbackSpinManager::DrawCompleted(const std::optional<DrawId>& id, const Timing timing)
{
	if (!id.has_value())
		return;
	if (id->frame >= FrameCount)
		return;

	Frame& frame = m_frames[id->frame];
	if (id->generation != frame.generation)
		return;
	if (id->index >= frame.events.size())
		return;

	Event& event = frame.events[id->index];
	if (!EventIsDraw(event))
		return;
	event.timing = timing;
}

u32 ReadbackSpinManager::SpinCyclesForTime(const u32 duration) const
{
	return RecommendedSpinCycles(static_cast<double>(duration) * m_spins_per_unit_time);
}

void ReadbackSpinManager::SpinCompleted(const u32 cycles, const Timing timing)
{
	if (cycles == 0)
		return;
	const u32 elapsed_ticks = timing.end - timing.begin;
	if (elapsed_ticks == 0)
		return;

	const double elapsed = static_cast<double>(elapsed_ticks);
	constexpr double decay = 15.0 / 16.0;

	// Obviously it'll vary from GPU to GPU, but in my testing,
	// both a Radeon Pro 5600M and Intel UHD 630 spin at about 100ns/cycle

	// Note: We assume spin time is some constant times the number of cycles
	// Obviously as the number of cycles gets really low, a constant offset may start being noticeable
	// But this is not the case as low as 512 cycles (~50µs) on the GPUs listed above

	m_total_spin_cycles = m_total_spin_cycles * decay + cycles;
	m_total_spin_time = m_total_spin_time * decay + elapsed;
	m_spins_per_unit_time = m_total_spin_cycles / m_total_spin_time;
}
