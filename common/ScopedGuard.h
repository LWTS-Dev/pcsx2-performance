// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#pragma once
#include "Pcsx2Defs.h"
#include <optional>
#include <type_traits>
#include <utility>

/// ScopedGuard provides an object which runs a function (usually a lambda) when
/// it goes out of scope. This can be useful for releasing resources or handles
/// which do not normally have C++ types to automatically release.
template <typename T>
class ScopedGuard final
{
public:
	PCSX2_FORCE_INLINE ScopedGuard(T&& func)
		: m_func(std::forward<T>(func))
	{
	}
	PCSX2_FORCE_INLINE ScopedGuard(ScopedGuard&& other) noexcept(std::is_nothrow_move_constructible_v<T>)
		: m_func(std::move(other.m_func))
	{
		other.m_func.reset();
	}

	PCSX2_FORCE_INLINE ~ScopedGuard()
	{
		Run();
	}

	ScopedGuard(const ScopedGuard&) = delete;
	void operator=(const ScopedGuard&) = delete;

	/// Runs the destructor function now instead of when we go out of scope.
	PCSX2_FORCE_INLINE void Run()
	{
		if (!m_func.has_value())
		{
			return;
		}

		T func(std::move(m_func.value()));
		m_func.reset();
		func();
	}

	/// Prevents the function from being invoked when we go out of scope.
	PCSX2_FORCE_INLINE void Cancel()
	{
		m_func.reset();
	}

private:
	std::optional<T> m_func;
};
