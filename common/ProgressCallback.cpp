// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "PrecompiledHeader.h"

#include "ProgressCallback.h"
#include "StringUtil.h"
#include "Console.h"
#include <cstdarg>
#include <limits>
#include <utility>

ProgressCallback::~ProgressCallback() = default;

void ProgressCallback::SetFormattedStatusText(const char* const Format, ...)
{
	std::va_list ap;

	va_start(ap, Format);
	const std::string str(StringUtil::StdStringFromFormatV(Format, ap));
	va_end(ap);

	SetStatusText(str.c_str());
}

void ProgressCallback::DisplayFormattedError(const char* const format, ...)
{
	std::va_list ap;

	va_start(ap, format);
	const std::string str(StringUtil::StdStringFromFormatV(format, ap));
	va_end(ap);

	DisplayError(str.c_str());
}

void ProgressCallback::DisplayFormattedWarning(const char* const format, ...)
{
	std::va_list ap;

	va_start(ap, format);
	const std::string str(StringUtil::StdStringFromFormatV(format, ap));
	va_end(ap);

	DisplayWarning(str.c_str());
}

void ProgressCallback::DisplayFormattedInformation(const char* const format, ...)
{
	std::va_list ap;

	va_start(ap, format);
	const std::string str(StringUtil::StdStringFromFormatV(format, ap));
	va_end(ap);

	DisplayInformation(str.c_str());
}

void ProgressCallback::DisplayFormattedDebugMessage(const char* const format, ...)
{
	std::va_list ap;

	va_start(ap, format);
	const std::string str(StringUtil::StdStringFromFormatV(format, ap));
	va_end(ap);

	DisplayDebugMessage(str.c_str());
}

void ProgressCallback::DisplayFormattedModalError(const char* const format, ...)
{
	std::va_list ap;

	va_start(ap, format);
	const std::string str(StringUtil::StdStringFromFormatV(format, ap));
	va_end(ap);

	ModalError(str.c_str());
}

bool ProgressCallback::DisplayFormattedModalConfirmation(const char* const format, ...)
{
	std::va_list ap;

	va_start(ap, format);
	const std::string str(StringUtil::StdStringFromFormatV(format, ap));
	va_end(ap);

	return ModalConfirmation(str.c_str());
}

void ProgressCallback::DisplayFormattedModalInformation(const char* const format, ...)
{
	std::va_list ap;

	va_start(ap, format);
	const std::string str(StringUtil::StdStringFromFormatV(format, ap));
	va_end(ap);

	ModalInformation(str.c_str());
}

namespace
{
	class NullProgressCallbacks final : public ProgressCallback
	{
	public:
		void PushState() override {}
		void PopState() override {}

		[[nodiscard]] bool IsCancelled() const override { return false; }
		[[nodiscard]] bool IsCancellable() const override { return false; }

		void SetCancellable(const bool cancellable) override {}
		void SetTitle(const char* const title) override {}
		void SetStatusText(const char* const statusText) override {}
		void SetProgressRange(const u32 range) override {}
		void SetProgressValue(const u32 value) override {}
		void IncrementProgressValue() override {}
		void SetProgressState(const ProgressState state) override {}

		void DisplayError(const char* const message) override { Console.Error("%s", message); }
		void DisplayWarning(const char* const message) override { Console.Warning("%s", message); }
		void DisplayInformation(const char* const message) override { Console.WriteLn("%s", message); }
		void DisplayDebugMessage(const char* const message) override { DevCon.WriteLn("%s", message); }

		void ModalError(const char* const message) override { Console.Error("%s", message); }
		[[nodiscard]] bool ModalConfirmation(const char* const message) override
		{
			Console.WriteLn("%s", message);
			return false;
		}
		void ModalInformation(const char* const message) override { Console.WriteLn("%s", message); }
	};
} // namespace

static NullProgressCallbacks s_nullProgressCallbacks;
ProgressCallback* const ProgressCallback::NullProgressCallback = &s_nullProgressCallbacks;

std::unique_ptr<ProgressCallback> ProgressCallback::CreateNullProgressCallback()
{
	return std::make_unique<NullProgressCallbacks>();
}

BaseProgressCallback::BaseProgressCallback() = default;

BaseProgressCallback::~BaseProgressCallback() = default;

void BaseProgressCallback::PushState()
{
	m_saved_states.push_back(State{
		.status_text = m_status_text,
		.progress_range = m_progress_range,
		.progress_value = m_progress_value,
		.base_progress_value = m_base_progress_value,
		.cancellable = m_cancellable,
		.progress_state = m_progress_state});
}

void BaseProgressCallback::PopState()
{
	if (m_saved_states.empty())
	{
		Console.Error("ProgressCallback: cannot pop an empty state stack.");
		return;
	}

	const State& state = m_saved_states.back();
	const u64 scaled_progress = (m_progress_range != 0) ?
	                                (static_cast<u64>(m_progress_value) * state.progress_range) / m_progress_range :
	                                state.progress_value;
	if (scaled_progress > std::numeric_limits<u32>::max())
	{
		Console.Error("ProgressCallback: cannot restore progress; scaled value exceeds u32.");
		return;
	}

	m_cancellable = state.cancellable;
	m_status_text = std::move(m_saved_states.back().status_text);
	m_progress_range = state.progress_range;
	m_progress_value = static_cast<u32>(scaled_progress);
	m_base_progress_value = state.base_progress_value;
	m_progress_state = state.progress_state;
	m_saved_states.pop_back();
}

bool BaseProgressCallback::IsCancelled() const
{
	return m_cancelled;
}

bool BaseProgressCallback::IsCancellable() const
{
	return m_cancellable;
}

void BaseProgressCallback::SetCancellable(const bool cancellable)
{
	m_cancellable = cancellable;
}

void BaseProgressCallback::SetStatusText(const char* const text)
{
	if (!text)
	{
		Console.Error("ProgressCallback: cannot set status from a null pointer.");
		return;
	}
	m_status_text = text;
}

void BaseProgressCallback::SetProgressRange(const u32 range)
{
	if (m_saved_states.empty())
	{
		m_progress_range = range;
		m_progress_value = 0;
		m_base_progress_value = 0;
		return;
	}

	const State& state = m_saved_states.back();
	const u64 nested_range = static_cast<u64>(state.progress_range) * range;
	const u64 nested_value = static_cast<u64>(state.progress_value) * range;
	if (nested_range > std::numeric_limits<u32>::max())
	{
		Console.Error("ProgressCallback: cannot set nested range; product exceeds u32.");
		return;
	}
	if (nested_value > std::numeric_limits<u32>::max())
	{
		Console.Error("ProgressCallback: cannot set nested value; product exceeds u32.");
		return;
	}

	m_progress_range = static_cast<u32>(nested_range);
	m_base_progress_value = static_cast<u32>(nested_value);
	m_progress_value = m_base_progress_value;
}

void BaseProgressCallback::SetProgressValue(const u32 value)
{
	const u64 progress_value = static_cast<u64>(m_base_progress_value) + value;
	if (progress_value > std::numeric_limits<u32>::max())
	{
		Console.Error("ProgressCallback: cannot set progress; sum exceeds u32.");
		return;
	}

	SetProgressState(ProgressState::Normal);
	m_progress_value = static_cast<u32>(progress_value);
}

void BaseProgressCallback::IncrementProgressValue()
{
	if (m_progress_value < m_base_progress_value)
	{
		Console.Error("ProgressCallback: cannot increment progress below its base value.");
		return;
	}
	const u32 relative_value = m_progress_value - m_base_progress_value;
	if (relative_value == std::numeric_limits<u32>::max())
	{
		Console.Error("ProgressCallback: cannot increment progress; value exceeds u32.");
		return;
	}
	SetProgressValue(relative_value + 1u);
}

void BaseProgressCallback::SetProgressState(const ProgressState state)
{
	m_progress_state = state;
}
