// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#pragma once
#include "Pcsx2Defs.h"
#include <cmath>

// From https://github.com/nicolausYes/easing-functions/blob/master/src/easing.cpp

namespace Easing
{
	static constexpr float pi = 3.1415926545f;

	template <typename T>
	PCSX2_RELEASE_INLINE static T InSine(const T t)
	{
		return std::sin(1.5707963f * t);
	}

	template <typename T>
	PCSX2_RELEASE_INLINE static T OutSine(const T t)
	{
		const T shifted = t - 1;
		return 1 + std::sin(1.5707963f * shifted);
	}

	template <typename T>
	PCSX2_RELEASE_INLINE static T InOutSine(const T t)
	{
		return 0.5f * (1 + std::sin(3.1415926f * (t - 0.5f)));
	}

	template <typename T>
	PCSX2_RELEASE_INLINE static T InQuad(const T t)
	{
		return t * t;
	}

	template <typename T>
	PCSX2_RELEASE_INLINE static T OutQuad(const T t)
	{
		return t * (2 - t);
	}

	template <typename T>
	PCSX2_RELEASE_INLINE static T InOutQuad(const T t)
	{
		return t < 0.5f ? 2 * t * t : t * (4 - 2 * t) - 1;
	}

	template <typename T>
	PCSX2_RELEASE_INLINE static T InCubic(const T t)
	{
		return t * t * t;
	}

	template <typename T>
	PCSX2_RELEASE_INLINE static T OutCubic(const T t)
	{
		const T shifted = t - 1;
		return 1 + shifted * shifted * shifted;
	}

	template <typename T>
	PCSX2_RELEASE_INLINE static T InOutCubic(const T t)
	{
		if (t < 0.5f)
			return 4 * t * t * t;

		const T shifted = t - 1;
		return 1 + shifted * (2 * shifted) * (2 * shifted);
	}

	template <typename T>
	PCSX2_RELEASE_INLINE static T InQuart(const T t)
	{
		const T squared = t * t;
		return squared * squared;
	}

	template <typename T>
	PCSX2_RELEASE_INLINE static T OutQuart(const T t)
	{
		const T shifted = t - 1;
		const T squared = shifted * shifted;
		return 1 - squared * squared;
	}

	template <typename T>
	PCSX2_RELEASE_INLINE static T InOutQuart(const T t)
	{
		if (t < 0.5)
		{
			const T squared = t * t;
			return 8 * squared * squared;
		}
		else
		{
			const T shifted = t - 1;
			const T squared = shifted * shifted;
			return 1 - 8 * squared * squared;
		}
	}

	template <typename T>
	PCSX2_RELEASE_INLINE static T InQuint(const T t)
	{
		const T t2 = t * t;
		return t * t2 * t2;
	}

	template <typename T>
	PCSX2_RELEASE_INLINE static T OutQuint(const T t)
	{
		const T shifted = t - 1;
		const T t2 = shifted * shifted;
		return 1 + shifted * t2 * t2;
	}

	template <typename T>
	PCSX2_RELEASE_INLINE static T InOutQuint(const T t)
	{
		if (t < 0.5)
		{
			const T t2 = t * t;
			return 16 * t * t2 * t2;
		}

		const T shifted = t - 1;
		const T t2 = shifted * shifted;
		return 1 + 16 * shifted * t2 * t2;
	}

	template <typename T>
	PCSX2_RELEASE_INLINE static T InExpo(const T t)
	{
		return (std::pow(2, 8 * t) - 1) / 255;
	}

	template <typename T>
	PCSX2_RELEASE_INLINE static T OutExpo(const T t)
	{
		return 1 - std::pow(2, -8 * t);
	}

	template <typename T>
	PCSX2_RELEASE_INLINE static T InOutExpo(const T t)
	{
		if (t < 0.5f)
		{
			return (std::pow(2, 16 * t) - 1) / 510;
		}
		else
		{
			return 1 - 0.5f * std::pow(2, -16 * (t - 0.5f));
		}
	}

	template <typename T>
	PCSX2_RELEASE_INLINE static T InCirc(const T t)
	{
		return 1 - std::sqrt(1 - t);
	}

	template <typename T>
	PCSX2_RELEASE_INLINE static T OutCirc(const T t)
	{
		return std::sqrt(t);
	}

	template <typename T>
	PCSX2_RELEASE_INLINE static T InOutCirc(const T t)
	{
		if (t < 0.5f)
		{
			return (1 - std::sqrt(1 - 2 * t)) * 0.5f;
		}
		else
		{
			return (1 + std::sqrt(2 * t - 1)) * 0.5f;
		}
	}

	template <typename T>
	PCSX2_RELEASE_INLINE static T InBack(const T t)
	{
		return t * t * (2.70158f * t - 1.70158f);
	}

	template <typename T>
	static T OutBack(const T t)
	{
		const T shifted = t - 1;
		return 1 + shifted * shifted * (2.70158f * shifted + 1.70158f);
	}

	template <typename T>
	PCSX2_RELEASE_INLINE static T InOutBack(const T t)
	{
		if (t < 0.5f)
		{
			return t * t * (7 * t - 2.5f) * 2;
		}
		else
		{
			const T shifted = t - 1;
			return 1 + shifted * shifted * 2 * (7 * shifted + 2.5f);
		}
	}

	template <typename T>
	PCSX2_RELEASE_INLINE static T InElastic(const T t)
	{
		const T t2 = t * t;
		return t2 * t2 * std::sin(t * pi * 4.5f);
	}

	template <typename T>
	PCSX2_RELEASE_INLINE static T OutElastic(const T t)
	{
		const T t2 = (t - 1) * (t - 1);
		return 1 - t2 * t2 * std::cos(t * pi * 4.5f);
	}

	template <typename T>
	PCSX2_RELEASE_INLINE static T InOutElastic(const T t)
	{
		if (t < 0.45f)
		{
			const T t2 = t * t;
			return 8 * t2 * t2 * std::sin(t * pi * 9);
		}
		else if (t < 0.55f)
		{
			return 0.5f + 0.75f * std::sin(t * pi * 4);
		}
		else
		{
			const T t2 = (t - 1) * (t - 1);
			return 1 - 8 * t2 * t2 * std::sin(t * pi * 9);
		}
	}

	template <typename T>
	PCSX2_RELEASE_INLINE static T InBounce(const T t)
	{
		return std::pow(2, 6 * (t - 1)) * std::abs(sin(t * pi * 3.5f));
	}

	template <typename T>
	PCSX2_RELEASE_INLINE static T OutBounce(const T t)
	{
		return 1 - std::pow(2, -6 * t) * std::abs(std::cos(t * pi * 3.5f));
	}

	template <typename T>
	PCSX2_RELEASE_INLINE static T InOutBounce(const T t)
	{
		if (t < 0.5f)
		{
			return 8 * std::pow(2, 8 * (t - 1)) * std::abs(std::sin(t * pi * 7));
		}
		else
		{
			return 1 - 8 * std::pow(2, -8 * t) * std::abs(std::sin(t * pi * 7));
		}
	}

} // namespace Easing
