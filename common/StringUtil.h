// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#pragma once
#include "Pcsx2Types.h"
#include <algorithm>
#include <charconv>
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <variant>
#include <vector>

#include "fast_float/fast_float.h"

// Older versions of libstdc++ are missing support for from_chars() with floats, and was only recently
// merged in libc++. So, just fall back to stringstream (yuck!) on everywhere except MSVC.
#if !defined(_MSC_VER)
#include <locale>
#include <sstream>
#ifdef __APPLE__
#include <Availability.h>
#if MAC_OS_X_VERSION_MIN_REQUIRED < MAC_OS_X_VERSION_10_15
#include <iomanip>
#endif
#endif
#endif

namespace StringUtil
{
	/// Constructs a std::string from a format string.
#ifdef __GNUC__
	std::string StdStringFromFormat(const char* format, ...) __attribute__((format(printf, 1, 2)));
#else
	std::string StdStringFromFormat(const char* format, ...);
#endif
	std::string StdStringFromFormatV(const char* format, std::va_list ap);

	enum class CaseSensitivity : u8
	{
		Sensitive,
		Insensitive,
	};

	struct WildcardMatchInput
	{
		std::string_view subject;
		std::string_view mask;
		CaseSensitivity case_sensitivity;
	};

	/// Matches borrowed bytes with '*' and '?' wildcards and locale-based byte folding.
	[[nodiscard]] bool WildcardMatch(const WildcardMatchInput& input);

	/// Safe version of strlcpy.
	std::size_t Strlcpy(char* dst, const char* src, std::size_t size);

	/// Strlcpy from string_view.
	std::size_t Strlcpy(char* dst, const std::string_view src, std::size_t size);

	/// Platform-independent strcasecmp
	static inline int Strcasecmp(const char* const s1, const char* const s2)
	{
#ifdef _MSC_VER
		return _stricmp(s1, s2);
#else
		return strcasecmp(s1, s2);
#endif
	}

	/// Platform-independent strcasecmp
	static inline int Strncasecmp(const char* const s1, const char* const s2, const std::size_t n)
	{
#ifdef _MSC_VER
		return _strnicmp(s1, s2, n);
#else
		return strncasecmp(s1, s2, n);
#endif
	}

	/// Wrapper around std::from_chars
	template <typename T>
		requires std::is_integral_v<T>
	inline std::optional<T> FromChars(const std::string_view str, const int base = 10)
	{
		if (str.empty())
		{
			return std::nullopt;
		}

		if (base < 2 || base > 36)
		{
			std::fputs("StringUtil: integer parse skipped; base must be between 2 and 36.\n", stderr);
			return std::nullopt;
		}

		T value;

		const std::from_chars_result result = std::from_chars(str.data(), str.data() + str.length(), value, base);
		switch (static_cast<int>(result.ec))
		{
			case 0:
			{
				break;
			}
			default:
			{
				return std::nullopt;
			}
		}

		return value;
	}
	template <typename T>
		requires std::is_integral_v<T>
	inline std::optional<T> FromChars(const std::string_view str, const int base, std::string_view* const endptr)
	{
		if (str.empty())
		{
			return std::nullopt;
		}

		if (base < 2 || base > 36)
		{
			std::fputs("StringUtil: integer parse skipped; base must be between 2 and 36.\n", stderr);
			return std::nullopt;
		}

		T value;

		const char* const ptr = str.data();
		const char* const end = ptr + str.length();
		const std::from_chars_result result = std::from_chars(ptr, end, value, base);
		switch (static_cast<int>(result.ec))
		{
			case 0:
			{
				break;
			}
			default:
			{
				return std::nullopt;
			}
		}

		if (!endptr)
		{
			return value;
		}
		*endptr = (result.ptr < end) ? std::string_view(result.ptr, end - result.ptr) : std::string_view();

		return value;
	}

	template <typename T>
		requires std::is_floating_point_v<T>
	inline std::optional<T> FromChars(const std::string_view str)
	{
		if (str.empty())
		{
			return std::nullopt;
		}

		T value;

		const fast_float::from_chars_result result = fast_float::from_chars(str.data(), str.data() + str.length(), value);
		switch (static_cast<int>(result.ec))
		{
			case 0:
			{
				break;
			}
			default:
			{
				return std::nullopt;
			}
		}

		return value;
	}
	template <typename T>
		requires std::is_floating_point_v<T>
	inline std::optional<T> FromChars(const std::string_view str, std::string_view* const endptr)
	{
		if (str.empty())
		{
			return std::nullopt;
		}

		T value;

		const char* const ptr = str.data();
		const char* const end = ptr + str.length();
		const fast_float::from_chars_result result = fast_float::from_chars(ptr, end, value);
		switch (static_cast<int>(result.ec))
		{
			case 0:
			{
				break;
			}
			default:
			{
				return std::nullopt;
			}
		}

		if (!endptr)
		{
			return value;
		}
		*endptr = (result.ptr < end) ? std::string_view(result.ptr, end - result.ptr) : std::string_view();

		return value;
	}

	/// Wrapper around std::to_chars
	template <typename T>
		requires std::is_integral_v<T>
	inline std::string ToChars(const T value, const int base = 10)
	{
		if (base < 2 || base > 36)
		{
			std::fputs("StringUtil: integer formatting skipped; base must be between 2 and 36.\n", stderr);
			return {};
		}

		// to_chars() requires macOS 10.15+.
#if !defined(__APPLE__) || MAC_OS_X_VERSION_MIN_REQUIRED >= MAC_OS_X_VERSION_10_15
		constexpr std::size_t MAX_SIZE = std::numeric_limits<T>::digits + 2;
		char buf[MAX_SIZE];
		std::string ret;

		const std::to_chars_result result = std::to_chars(buf, buf + MAX_SIZE, value, base);
		switch (static_cast<int>(result.ec))
		{
			case 0:
			{
				break;
			}
			default:
			{
				std::fputs("StringUtil: numeric formatting failed; returning an empty string.\n", stderr);
				return {};
			}
		}
		ret.append(buf, result.ptr - buf);

		return ret;
#else
		std::ostringstream ss;
		ss.imbue(std::locale::classic());
		ss << std::setbase(base) << value;
		return ss.str();
#endif
	}

	template <typename T>
		requires std::is_floating_point_v<T>
	inline std::string ToChars(const T value)
	{
		// No to_chars() in older versions of libstdc++/libc++.
#ifdef _MSC_VER
		constexpr size_t MAX_SIZE = 64;
		char buf[MAX_SIZE];
		std::string ret;
		const std::to_chars_result result = std::to_chars(buf, buf + MAX_SIZE, value);
		switch (static_cast<int>(result.ec))
		{
			case 0:
			{
				break;
			}
			default:
			{
				std::fputs("StringUtil: numeric formatting failed; returning an empty string.\n", stderr);
				return {};
			}
		}
		ret.append(buf, result.ptr - buf);
		return ret;
#else
		std::ostringstream ss;
		ss.imbue(std::locale::classic());
		ss << value;
		return ss.str();
#endif
	}


	/// Explicit override for booleans
	template <>
	inline std::optional<bool> FromChars(const std::string_view str, const int base)
	{
		if (Strncasecmp("true", str.data(), str.length()) == 0 || Strncasecmp("yes", str.data(), str.length()) == 0 ||
			Strncasecmp("on", str.data(), str.length()) == 0 || Strncasecmp("1", str.data(), str.length()) == 0 ||
			Strncasecmp("enabled", str.data(), str.length()) == 0 || Strncasecmp("1", str.data(), str.length()) == 0)
		{
			return true;
		}

		if (Strncasecmp("false", str.data(), str.length()) == 0 || Strncasecmp("no", str.data(), str.length()) == 0 ||
			Strncasecmp("off", str.data(), str.length()) == 0 || Strncasecmp("0", str.data(), str.length()) == 0 ||
			Strncasecmp("disabled", str.data(), str.length()) == 0 || Strncasecmp("0", str.data(), str.length()) == 0)
		{
			return false;
		}

		return std::nullopt;
	}

	template <>
	inline std::string ToChars(const bool value, const int base)
	{
		return std::string(value ? "true" : "false");
	}

	/// Encode/decode hexadecimal byte buffers
	std::optional<std::vector<u8>> DecodeHex(const std::string_view str);
	std::string EncodeHex(const u8* data, int length);

	bool compareNoCase(const std::string_view str1, const std::string_view str2);

	/// StartsWith/EndsWith variants which aren't case sensitive.
	static inline bool StartsWithNoCase(const std::string_view str, const std::string_view prefix)
	{
		if (str.empty())
		{
			return false;
		}
		if (str.length() < prefix.length())
		{
			return false;
		}

		return compareNoCase(str.substr(0, prefix.length()), prefix);
	}
	static inline bool EndsWithNoCase(const std::string_view str, const std::string_view suffix)
	{
		const std::size_t suffix_length = suffix.length();
		if (str.length() < suffix_length)
		{
			return false;
		}

		return compareNoCase(str.substr(str.length() - suffix_length), suffix);
	}

	/// Strip whitespace from the start/end of the string.
	std::string_view StripWhitespace(const std::string_view str);
	void StripWhitespace(std::string* str);

	/// Splits a string based on a single character delimiter.
	std::vector<std::string_view> SplitString(const std::string_view str, char delimiter, bool skip_empty = true);

	/// Joins a string together using the specified delimiter.
	template <typename T>
	static inline std::string JoinString(const T& start, const T& end, char delimiter)
	{
		std::string ret;
		for (std::decay_t<const T> it = start; it != end; ++it)
		{
			if (it != start)
			{
				ret += delimiter;
			}
			ret.append(*it);
		}
		return ret;
	}
	template <typename T>
	static inline std::string JoinString(const T& start, const T& end, const std::string_view delimiter)
	{
		std::string ret;
		for (std::decay_t<const T> it = start; it != end; ++it)
		{
			if (it != start)
			{
				ret.append(delimiter);
			}
			ret.append(*it);
		}
		return ret;
	}

	struct StringReplacement
	{
		std::string_view search;
		std::string_view replacement;
	};

	/// Replaces all instances of search in subject with replacement.
	[[nodiscard]] std::string ReplaceAll(const std::string_view subject, const StringReplacement& rule);
	void ReplaceAll(std::string* const subject, const StringReplacement& rule);

	struct ParsedAssignment
	{
		std::string_view key;
		std::string_view value;
	};

	/// Parses an assignment string (Key = Value) into borrowed components.
	[[nodiscard]] std::optional<ParsedAssignment> ParseAssignmentString(const std::string_view str);

	/// Appends one BMP scalar; an unpaired surrogate becomes U+FFFD.
	void AppendUTF16CharacterToUTF8(std::string& s, u16 ch);

	/// Appends a Unicode scalar; an invalid value becomes U+FFFD.
	void EncodeAndAppendUTF8(std::string& s, char32_t ch);

	/// Decodes UTF-8 to a single codepoint.
	/// Invalid input consumes one byte and sets ch to 0xFFFFFFFF; no input consumes zero.
	[[nodiscard]] size_t DecodeUTF8(const void* bytes, size_t length, char32_t& ch);
	[[nodiscard]] size_t DecodeUTF8(const std::string_view str, size_t offset, char32_t& ch);
	[[nodiscard]] size_t DecodeUTF8(const std::string& str, size_t offset, char32_t& ch);

	// Replaces the end of a string with ellipsis if it exceeds the specified length.
	std::string Ellipsise(const std::string_view str, u32 max_length, const char* ellipsis = "...");
	void EllipsiseInPlace(std::string& str, u32 max_length, const char* ellipsis = "...");

	struct StridedMemoryExtent
	{
		std::size_t row_bytes;
		std::size_t row_count;
	};

	enum class StridedMemoryError : u8
	{
		None,
		NullBuffer,
		ExtentOverflow
	};

	using StridedMemoryComparison = std::variant<int, StridedMemoryError>;

	[[nodiscard]] static inline StridedMemoryError ValidateStridedMemoryExtent(const void* const data,
		const std::size_t stride, const StridedMemoryExtent extent)
	{
		if (extent.row_count == 0)
		{
			return StridedMemoryError::None;
		}
		if (extent.row_bytes == 0)
		{
			return StridedMemoryError::None;
		}
		if (!data)
		{
			std::fputs("StringUtil: strided memory operation rejected; nonempty buffer is null.\n", stderr);
			return StridedMemoryError::NullBuffer;
		}
		if (stride == 0)
		{
			return StridedMemoryError::None;
		}
		if ((extent.row_count - 1) > (std::numeric_limits<std::size_t>::max() - extent.row_bytes) / stride)
		{
			std::fputs("StringUtil: strided memory operation rejected; row extent exceeds size_t.\n", stderr);
			return StridedMemoryError::ExtentOverflow;
		}
		return StridedMemoryError::None;
	}

	/// Buffers must cover every row; copy source and destination must not overlap.
	[[nodiscard]] static inline bool StrideMemCpy(void* const dst, const std::size_t dst_stride, const void* const src,
		const std::size_t src_stride, const StridedMemoryExtent extent)
	{
		if (extent.row_count == 0)
		{
			return true;
		}
		if (extent.row_bytes == 0)
		{
			return true;
		}
		switch (ValidateStridedMemoryExtent(dst, dst_stride, extent))
		{
			case StridedMemoryError::None:
			{
				break;
			}
			default:
			{
				return false;
			}
		}
		switch (ValidateStridedMemoryExtent(src, src_stride, extent))
		{
			case StridedMemoryError::None:
			{
				break;
			}
			default:
			{
				return false;
			}
		}

		if (src_stride == dst_stride && src_stride == extent.row_bytes)
		{
			std::memcpy(dst, src, src_stride * extent.row_count);
			return true;
		}

		const u8* const src_ptr = static_cast<const u8*>(src);
		u8* const dst_ptr = static_cast<u8*>(dst);
		for (std::size_t row = 0; row < extent.row_count; row++)
		{
			std::memcpy(dst_ptr + row * dst_stride, src_ptr + row * src_stride, extent.row_bytes);
		}
		return true;
	}

	[[nodiscard]] static inline StridedMemoryComparison StrideMemCmp(const void* const first, const std::size_t first_stride, const void* const second,
		const std::size_t second_stride, const StridedMemoryExtent extent)
	{
		if (extent.row_count == 0)
		{
			return 0;
		}
		if (extent.row_bytes == 0)
		{
			return 0;
		}
		const StridedMemoryError first_error = ValidateStridedMemoryExtent(first, first_stride, extent);
		switch (first_error)
		{
			case StridedMemoryError::None:
			{
				break;
			}
			default:
			{
				return first_error;
			}
		}
		const StridedMemoryError second_error = ValidateStridedMemoryExtent(second, second_stride, extent);
		switch (second_error)
		{
			case StridedMemoryError::None:
			{
				break;
			}
			default:
			{
				return second_error;
			}
		}

		if (first_stride == second_stride && first_stride == extent.row_bytes)
		{
			return std::memcmp(first, second, first_stride * extent.row_count);
		}

		const u8* const first_ptr = static_cast<const u8*>(first);
		const u8* const second_ptr = static_cast<const u8*>(second);
		for (std::size_t row = 0; row < extent.row_count; row++)
		{
			const int result = std::memcmp(first_ptr + row * first_stride, second_ptr + row * second_stride, extent.row_bytes);
			if (result != 0)
			{
				return result;
			}
		}

		return 0;
	}

	std::string toLower(const std::string_view str);
	std::string toUpper(const std::string_view str);
	std::vector<std::string> splitOnNewLine(const std::string& str);

#ifdef _WIN32
	/// Converts the specified UTF-8 string to a wide string.
	std::wstring UTF8StringToWideString(const std::string_view str);
	bool UTF8StringToWideString(std::wstring& dest, const std::string_view str);

	/// Converts the specified wide string to a UTF-8 string.
	std::string WideStringToUTF8String(const std::wstring_view& str);
	bool WideStringToUTF8String(std::string& dest, const std::wstring_view& str);
#endif

	/// Converts unsigned 128-bit data to string.
	std::string U128ToString(const u128& u);
	std::string& AppendU128ToString(const u128& u, std::string& s);

	template <typename ContainerType>
	static inline bool ContainsSubString(const ContainerType& haystack, const std::string_view needle)
	{
		using ValueType = typename ContainerType::value_type;
		if (needle.empty())
		{
			return std::empty(haystack);
		}

		return std::search(std::begin(haystack), std::end(haystack), reinterpret_cast<const ValueType*>(needle.data()),
				   reinterpret_cast<const ValueType*>(needle.data() + needle.length())) != std::end(haystack);
	}
} // namespace StringUtil
