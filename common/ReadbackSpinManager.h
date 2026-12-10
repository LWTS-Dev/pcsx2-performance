// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#pragma once

#include "Pcsx2Types.h"

#include <limits>
#include <optional>
#include <vector>

/// Calculates spin values to keep GPUs busy while waiting for readbacks.
/// Callers serialize access to its state.
class ReadbackSpinManager
{
public:
	struct Timing
	{
		u32 begin = 0;
		u32 end = 0;
	};

	struct DrawId
	{
		u32 frame;
		u32 index;
		u64 generation;
	};

	struct Event
	{
		enum class Kind : u8
		{
			Draw,
			Readback,
		};

		Kind kind = Kind::Draw;
		u64 size = 0;
		Timing timing;
	};

private:
	static constexpr u32 FrameCount = 3;
	static constexpr u32 EventCapacity = 1u << 28u;
	static constexpr u64 InvalidGeneration = std::numeric_limits<u64>::max();

	struct Frame
	{
		std::vector<Event> events;
		u64 generation = 0;
	};

	double m_spins_per_unit_time = 0;
	double m_total_spin_time = 0;
	double m_total_spin_cycles = 0;
	Frame m_frames[FrameCount];
	u32 m_current_frame = 0;
	u32 m_reference_frame = 0;
	u32 m_reference_frame_idx = 0;

	[[nodiscard]] static u32 PrevFrameNo(u32 frame);
	[[nodiscard]] static u32 NextFrameNo(u32 frame);
	[[nodiscard]] const Event* FindNextDraw(u32 frame) const;

public:
	struct DrawSubmittedReturn
	{
		std::optional<DrawId> id;
		u32 recommended_spin = 0;
	};

	/// Call when a readback is requested.
	void ReadbackRequested();
	/// Call at the end of a frame.
	void NextFrame();
	/// Size approximates submission work (draw calls, command encoders, etc).
	/// The optional id is passed to DrawCompleted; spin cycles keep the GPU busy.
	[[nodiscard]] DrawSubmittedReturn DrawSubmitted(u64 size);
	/// Timing units must be consistent; wrap must occur less than once per few frames.
	void DrawCompleted(const std::optional<DrawId>& id, Timing timing);
	/// Call when a spin completes to calibrate cycles per timing unit.
	void SpinCompleted(u32 cycles, Timing timing);
	/// Get spin cycles for a duration in the same units as the timestamps.
	/// May be zero when there is insufficient data.
	[[nodiscard]] u32 SpinCyclesForTime(u32 duration) const;
};
