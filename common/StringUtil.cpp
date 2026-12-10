// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "StringUtil.h"
#include "ScopedGuard.h"

#include <cstdarg>
#include <cctype>
#include <cstdio>
#include <functional>
#include <iomanip>
#include <iterator>
#include <limits>
#include <sstream>
#include <algorithm>
#include <array>
#include <utility>

#include "fmt/format.h"

#ifdef _WIN32
// Configures the Windows 10 SDK boundary, lean headers and NOMINMAX.
#include "RedtapeWindows.h" // IWYU pragma: keep
#endif

namespace StringUtil
{
	namespace
	{
		constexpr char32_t InvalidUnicodeCodePoint = 0xFFFFFFFFu;
		constexpr char32_t ReplacementUnicodeCodePoint = 0xFFFDu;
		constexpr char32_t MaximumUnicodeCodePoint = 0x10FFFFu;
		constexpr char32_t FirstSurrogateCodePoint = 0xD800u;
		constexpr char32_t LastSurrogateCodePoint = 0xDFFFu;

		struct UTF8Sequence
		{
			u8 first_byte_min;
			u8 first_byte_max;
			u8 payload_mask;
			u8 byte_count;
			char32_t minimum_code_point;
		};

		constexpr std::array<UTF8Sequence, 3> UTF8Sequences{{
			{.first_byte_min = 0xC2u, .first_byte_max = 0xDFu, .payload_mask = 0x1Fu, .byte_count = 2, .minimum_code_point = 0x80u},
			{.first_byte_min = 0xE0u, .first_byte_max = 0xEFu, .payload_mask = 0x0Fu, .byte_count = 3, .minimum_code_point = 0x800u},
			{.first_byte_min = 0xF0u, .first_byte_max = 0xF4u, .payload_mask = 0x07u, .byte_count = 4, .minimum_code_point = 0x10000u},
		}};

		[[nodiscard]] constexpr bool IsUnicodeScalar(const char32_t code_point)
		{
			return code_point <= MaximumUnicodeCodePoint &&
			       (code_point < FirstSurrogateCodePoint || code_point > LastSurrogateCodePoint);
		}

		[[nodiscard]] size_t InvalidUTF8Result(char32_t& code_point)
		{
			code_point = InvalidUnicodeCodePoint;
			return 1;
		}
	} // namespace

	std::string StdStringFromFormat(const char* format, ...)
	{
		std::va_list ap;
		va_start(ap, format);
		auto end_arguments = [&ap]() noexcept { va_end(ap); };
		const ScopedGuard<decltype(end_arguments)> arguments_guard(std::move(end_arguments));
		std::string ret = StdStringFromFormatV(format, ap);
		return ret;
	}

	std::string StdStringFromFormatV(const char* const format, std::va_list ap)
	{
		if (!format)
		{
			std::fputs("StringUtil: formatting skipped; format pointer is null.\n", stderr);
			return {};
		}

		std::va_list ap_copy;
		va_copy(ap_copy, ap);

#ifdef _WIN32
		const int len = _vscprintf(format, ap_copy);
#else
		const int len = std::vsnprintf(nullptr, 0, format, ap_copy);
#endif
		va_end(ap_copy);

		if (len < 0)
		{
			std::fputs("StringUtil: format length query failed; returning an empty string.\n", stderr);
			return {};
		}
		if (len == 0)
		{
			return {};
		}

		std::string ret(static_cast<std::size_t>(len), '\0');
		const int written = std::vsnprintf(ret.data(), ret.size() + 1, format, ap);
		if (written != len)
		{
			std::fputs("StringUtil: formatting failed or changed length; discarding output.\n", stderr);
			return {};
		}

		return ret;
	}

	bool WildcardMatch(const WildcardMatchInput& input)
	{
		bool case_sensitive = false;
		switch (input.case_sensitivity)
		{
			case CaseSensitivity::Sensitive:
			{
				case_sensitive = true;
				break;
			}
			case CaseSensitivity::Insensitive:
			{
				break;
			}
			default:
			{
				std::fputs("StringUtil: wildcard match skipped; case sensitivity is invalid.\n", stderr);
				return false;
			}
		}

		struct BacktrackPosition
		{
			std::size_t subject;
			std::size_t mask;
		};

		std::size_t subject_pos = 0;
		std::size_t mask_pos = 0;
		std::optional<BacktrackPosition> backtrack;
		while (subject_pos < input.subject.size())
		{
			if (mask_pos < input.mask.size() && input.mask[mask_pos] == '*')
			{
				mask_pos++;
				if (mask_pos == input.mask.size())
				{
					return true;
				}
				backtrack = BacktrackPosition{.subject = subject_pos, .mask = mask_pos};
				continue;
			}

			if (mask_pos < input.mask.size())
			{
				const unsigned char subject_byte = static_cast<unsigned char>(input.subject[subject_pos]);
				const unsigned char mask_byte = static_cast<unsigned char>(input.mask[mask_pos]);
				const bool equal = case_sensitive ?
				                       subject_byte == mask_byte :
				                       std::tolower(subject_byte) == std::tolower(mask_byte);
				if (mask_byte == '?' || equal)
				{
					subject_pos++;
					mask_pos++;
					continue;
				}
			}

			if (!backtrack.has_value())
			{
				return false;
			}
			if (backtrack->subject >= input.subject.size())
			{
				return false;
			}

			backtrack->subject++;
			subject_pos = backtrack->subject;
			mask_pos = backtrack->mask;
		}

		while (mask_pos < input.mask.size() && input.mask[mask_pos] == '*')
		{
			mask_pos++;
		}
		return mask_pos == input.mask.size();
	}

	std::size_t Strlcpy(char* const dst, const char* const src, const std::size_t size)
	{
		const std::size_t len = std::strlen(src);
		if (size == 0)
		{
			return len;
		}

		const std::size_t copy_size = std::min(len, size - 1);
		if (copy_size == 0)
		{
			dst[0] = '\0';
			return len;
		}

		std::memcpy(dst, src, copy_size);
		dst[copy_size] = '\0';
		return len;
	}

	std::size_t Strlcpy(char* const dst, const std::string_view src, const std::size_t size)
	{
		const std::size_t len = src.length();
		if (size == 0)
		{
			return len;
		}

		const std::size_t copy_size = std::min(len, size - 1);
		if (copy_size == 0)
		{
			dst[0] = '\0';
			return len;
		}

		std::memcpy(dst, src.data(), copy_size);
		dst[copy_size] = '\0';
		return len;
	}

	std::optional<std::vector<u8>> DecodeHex(const std::string_view in)
	{
		if (in.size() % 2 != 0)
		{
			return std::nullopt;
		}

		std::vector<u8> data;
		data.reserve(in.size() / 2);

		for (size_t i = 0; i < in.size() / 2; i++)
		{
			std::string_view remainder;
			const std::optional<u8> byte = StringUtil::FromChars<u8>(in.substr(i * 2, 2), 16, &remainder);
			if (!byte.has_value())
			{
				return std::nullopt;
			}
			if (!remainder.empty())
			{
				return std::nullopt;
			}
			data.push_back(*byte);
		}

		return data;
	}

	std::string EncodeHex(const u8* data, int length)
	{
		std::stringstream ss;
		for (int i = 0; i < length; i++)
		{
			ss << std::hex << std::setfill('0') << std::setw(2) << static_cast<int>(data[i]);
		}

		return ss.str();
	}

	std::string toLower(const std::string_view input)
	{
		std::string newStr;
		std::transform(input.begin(), input.end(), std::back_inserter(newStr),
			[](unsigned char c) { return std::tolower(c); });
		return newStr;
	}

	std::string toUpper(const std::string_view input)
	{
		std::string newStr;
		std::transform(input.begin(), input.end(), std::back_inserter(newStr),
			[](unsigned char c) { return std::toupper(c); });
		return newStr;
	}

	bool compareNoCase(const std::string_view str1, const std::string_view str2)
	{
		if (str1.length() != str2.length())
		{
			return false;
		}
		for (std::size_t index = 0; index < str1.length(); index++)
		{
			const unsigned char first = static_cast<unsigned char>(str1[index]);
			const unsigned char second = static_cast<unsigned char>(str2[index]);
			if (std::tolower(first) != std::tolower(second))
			{
				return false;
			}
			if (first == 0)
			{
				return true;
			}
		}

		return true;
	}

	std::vector<std::string> splitOnNewLine(const std::string& str)
	{
		std::vector<std::string> lines;
		std::istringstream stream(str);
		std::string line;
		while (std::getline(stream, line))
		{
			lines.push_back(line);
		}
		return lines;
	}

	std::string_view StripWhitespace(const std::string_view str)
	{
		std::string_view::size_type start = 0;
		while (start < str.size() && std::isspace(static_cast<unsigned char>(str[start])))
		{
			start++;
		}
		if (start == str.size())
		{
			return {};
		}

		std::string_view::size_type end = str.size() - 1;
		while (end > start && std::isspace(static_cast<unsigned char>(str[end])))
		{
			end--;
		}

		return str.substr(start, end - start + 1);
	}

	void StripWhitespace(std::string* str)
	{
		{
			const char* const cstr = str->c_str();
			std::string_view::size_type start = 0;
			while (start < str->size() && std::isspace(static_cast<unsigned char>(cstr[start])))
			{
				start++;
			}
			if (start != 0)
			{
				str->erase(0, start);
			}
		}

		{
			const char* const cstr = str->c_str();
			std::string_view::size_type start = str->size();
			while (start > 0 && std::isspace(static_cast<unsigned char>(cstr[start - 1])))
			{
				start--;
			}
			if (start != str->size())
			{
				str->erase(start);
			}
		}
	}

	std::vector<std::string_view> SplitString(const std::string_view str, char delimiter, bool skip_empty /*= true*/)
	{
		std::vector<std::string_view> res;
		std::string_view::size_type last_pos = 0;
		std::string_view::size_type pos;
		while (last_pos < str.size() && (pos = str.find(delimiter, last_pos)) != std::string_view::npos)
		{
			const std::string_view part(StripWhitespace(str.substr(last_pos, pos - last_pos)));
			if (!skip_empty || !part.empty())
			{
				res.push_back(part);
			}

			last_pos = pos + 1;
		}

		if (last_pos < str.size())
		{
			const std::string_view part(StripWhitespace(str.substr(last_pos)));
			if (!skip_empty || !part.empty())
			{
				res.push_back(part);
			}
		}

		return res;
	}

	std::string ReplaceAll(const std::string_view subject, const StringReplacement& rule)
	{
		std::string ret(subject);
		ReplaceAll(&ret, rule);
		return ret;
	}

	void ReplaceAll(std::string* const subject, const StringReplacement& rule)
	{
		if (!subject)
		{
			std::fputs("StringUtil: replacement skipped; subject pointer is null.\n", stderr);
			return;
		}
		if (subject->empty())
		{
			return;
		}
		if (rule.search.empty())
		{
			return;
		}

		const char* const subject_begin = subject->data();
		const char* const subject_terminator = subject_begin + subject->length();
		const std::less<const char*> pointer_less;
		// Include the terminator when checking views that mutation may invalidate.
		const bool search_aliases = !pointer_less(subject_terminator, rule.search.data()) &&
		                            pointer_less(subject_begin, rule.search.data() + rule.search.length());
		const bool replacement_aliases = !rule.replacement.empty() &&
		                                 !pointer_less(subject_terminator, rule.replacement.data()) &&
		                                 pointer_less(subject_begin, rule.replacement.data() + rule.replacement.length());

		std::string search_snapshot;
		if (search_aliases)
		{
			search_snapshot.assign(rule.search);
		}
		std::string replacement_snapshot;
		if (replacement_aliases)
		{
			replacement_snapshot.assign(rule.replacement);
		}
		const std::string_view search = search_aliases ? std::string_view(search_snapshot) : rule.search;
		const std::string_view replacement = replacement_aliases ? std::string_view(replacement_snapshot) : rule.replacement;

		std::string::size_type start_pos = 0;
		while ((start_pos = subject->find(search, start_pos)) != std::string::npos)
		{
			subject->replace(start_pos, search.length(), replacement);
			start_pos += replacement.length();
		}
	}

	std::optional<ParsedAssignment> ParseAssignmentString(const std::string_view str)
	{
		const std::string_view::size_type pos = str.find('=');
		if (pos == std::string_view::npos)
		{
			return std::nullopt;
		}

		return ParsedAssignment{
			.key = StripWhitespace(str.substr(0, pos)),
			.value = StripWhitespace(str.substr(pos + 1))};
	}

	void AppendUTF16CharacterToUTF8(std::string& s, const u16 ch)
	{
		EncodeAndAppendUTF8(s, static_cast<char32_t>(ch));
	}

	void EncodeAndAppendUTF8(std::string& s, const char32_t ch)
	{
		const char32_t code_point = IsUnicodeScalar(ch) ? ch : ReplacementUnicodeCodePoint;
		if (code_point <= 0x7Fu)
		{
			s.push_back(static_cast<char>(static_cast<u8>(code_point)));
		}
		else if (code_point <= 0x07FFu)
		{
			s.push_back(static_cast<char>(static_cast<u8>(0xc0u | static_cast<u8>((code_point >> 6u) & 0x1fu))));
			s.push_back(static_cast<char>(static_cast<u8>(0x80u | static_cast<u8>((code_point & 0x3fu)))));
		}
		else if (code_point <= 0xFFFFu)
		{
			s.push_back(static_cast<char>(static_cast<u8>(0xe0u | static_cast<u8>(((code_point >> 12u) & 0x0fu)))));
			s.push_back(static_cast<char>(static_cast<u8>(0x80u | static_cast<u8>(((code_point >> 6u) & 0x3fu)))));
			s.push_back(static_cast<char>(static_cast<u8>(0x80u | static_cast<u8>((code_point & 0x3fu)))));
		}
		else
		{
			s.push_back(static_cast<char>(static_cast<u8>(0xf0u | static_cast<u8>(((code_point >> 18u) & 0x07u)))));
			s.push_back(static_cast<char>(static_cast<u8>(0x80u | static_cast<u8>(((code_point >> 12u) & 0x3fu)))));
			s.push_back(static_cast<char>(static_cast<u8>(0x80u | static_cast<u8>(((code_point >> 6u) & 0x3fu)))));
			s.push_back(static_cast<char>(static_cast<u8>(0x80u | static_cast<u8>((code_point & 0x3fu)))));
		}
	}

	size_t DecodeUTF8(const void* const bytes, const size_t length, char32_t& ch)
	{
		if (length == 0)
		{
			ch = InvalidUnicodeCodePoint;
			return 0;
		}
		if (!bytes)
		{
			std::fputs("StringUtil: UTF-8 decode skipped; a nonempty buffer has no data.\n", stderr);
			ch = InvalidUnicodeCodePoint;
			return 0;
		}

		const u8* const s = static_cast<const u8*>(bytes);
		if (s[0] < 0x80u)
		{
			ch = s[0];
			return 1;
		}

		for (const UTF8Sequence& sequence : UTF8Sequences)
		{
			if (s[0] < sequence.first_byte_min)
			{
				continue;
			}
			if (s[0] > sequence.first_byte_max)
			{
				continue;
			}
			if (length < sequence.byte_count)
			{
				return InvalidUTF8Result(ch);
			}

			char32_t code_point = static_cast<char32_t>(s[0] & sequence.payload_mask);
			for (std::size_t i = 1; i < sequence.byte_count; i++)
			{
				if ((s[i] & 0xC0u) != 0x80u)
				{
					return InvalidUTF8Result(ch);
				}
				code_point = (code_point << 6u) | static_cast<char32_t>(s[i] & 0x3Fu);
			}
			if (code_point < sequence.minimum_code_point)
			{
				return InvalidUTF8Result(ch);
			}
			if (!IsUnicodeScalar(code_point))
			{
				return InvalidUTF8Result(ch);
			}

			ch = code_point;
			return sequence.byte_count;
		}

		return InvalidUTF8Result(ch);
	}

	size_t DecodeUTF8(const std::string_view str, const size_t offset, char32_t& ch)
	{
		if (offset > str.length())
		{
			std::fputs("StringUtil: UTF-8 decode skipped; offset exceeds input length.\n", stderr);
			ch = InvalidUnicodeCodePoint;
			return 0;
		}
		if (offset == str.length())
		{
			ch = InvalidUnicodeCodePoint;
			return 0;
		}

		return DecodeUTF8(str.data() + offset, str.length() - offset, ch);
	}

	size_t DecodeUTF8(const std::string& str, const size_t offset, char32_t& ch)
	{
		if (offset > str.length())
		{
			std::fputs("StringUtil: UTF-8 decode skipped; offset exceeds input length.\n", stderr);
			ch = InvalidUnicodeCodePoint;
			return 0;
		}
		if (offset == str.length())
		{
			ch = InvalidUnicodeCodePoint;
			return 0;
		}

		return DecodeUTF8(str.data() + offset, str.length() - offset, ch);
	}

	std::string Ellipsise(const std::string_view str, const u32 max_length, const char* const ellipsis /*= "..."*/)
	{
		if (max_length == 0)
		{
			return {};
		}
		if (str.length() <= max_length)
		{
			return std::string(str);
		}
		if (!ellipsis)
		{
			std::fputs("StringUtil: ellipsis marker skipped; marker pointer is null.\n", stderr);
			return std::string(str.substr(0, max_length));
		}

		const std::size_t ellipsis_len = std::strlen(ellipsis);
		if (ellipsis_len > max_length)
		{
			return std::string(str.substr(0, max_length));
		}

		std::string ret(str.substr(0, max_length - ellipsis_len));
		ret.append(ellipsis, ellipsis_len);
		return ret;
	}

	void EllipsiseInPlace(std::string& str, const u32 max_length, const char* const ellipsis /*= "..."*/)
	{
		if (max_length == 0)
		{
			str.clear();
			return;
		}
		if (str.length() <= max_length)
		{
			return;
		}
		if (!ellipsis)
		{
			std::fputs("StringUtil: ellipsis marker skipped; marker pointer is null.\n", stderr);
			str.resize(max_length);
			return;
		}

		const std::size_t ellipsis_len = std::strlen(ellipsis);
		if (ellipsis_len > max_length)
		{
			str.resize(max_length);
			return;
		}

		const std::string marker(ellipsis, ellipsis_len);
		str.resize(max_length - ellipsis_len);
		str.append(marker);
	}

#ifdef _WIN32
	std::wstring UTF8StringToWideString(const std::string_view str)
	{
		std::wstring ret;
		if (!UTF8StringToWideString(ret, str))
		{
			return {};
		}

		return ret;
	}

	bool UTF8StringToWideString(std::wstring& dest, const std::string_view str)
	{
		if (str.empty())
		{
			dest.clear();
			return true;
		}
		if (str.length() > static_cast<std::size_t>(std::numeric_limits<int>::max()))
		{
			std::fputs("StringUtil: UTF-8 conversion skipped; input exceeds Windows int length.\n", stderr);
			dest.clear();
			SetLastError(ERROR_INVALID_PARAMETER);
			return false;
		}

		const int wlen = MultiByteToWideChar(CP_UTF8, 0, str.data(), static_cast<int>(str.length()), nullptr, 0);
		if (wlen == 0)
		{
			const DWORD error = GetLastError();
			std::fprintf(stderr, "StringUtil: UTF-8 conversion size query failed (%lu); destination cleared.\n", error);
			dest.clear();
			SetLastError(error);
			return false;
		}

		dest.resize(static_cast<std::size_t>(wlen));
		const int written = MultiByteToWideChar(CP_UTF8, 0, str.data(), static_cast<int>(str.length()), dest.data(), wlen);
		if (written != wlen)
		{
			const DWORD error = (written == 0) ? GetLastError() : ERROR_INVALID_DATA;
			std::fprintf(stderr, "StringUtil: UTF-8 conversion failed (%lu); destination cleared.\n", error);
			dest.clear();
			SetLastError(error);
			return false;
		}

		return true;
	}

	std::string WideStringToUTF8String(const std::wstring_view& str)
	{
		std::string ret;
		if (!WideStringToUTF8String(ret, str))
		{
			ret.clear();
		}

		return ret;
	}

	bool WideStringToUTF8String(std::string& dest, const std::wstring_view& str)
	{
		if (str.empty())
		{
			dest.clear();
			return true;
		}
		if (str.length() > static_cast<std::size_t>(std::numeric_limits<int>::max()))
		{
			std::fputs("StringUtil: UTF-16 conversion skipped; input exceeds Windows int length.\n", stderr);
			dest.clear();
			SetLastError(ERROR_INVALID_PARAMETER);
			return false;
		}

		const int mblen = WideCharToMultiByte(CP_UTF8, 0, str.data(), static_cast<int>(str.length()), nullptr, 0, nullptr, nullptr);
		if (mblen == 0)
		{
			const DWORD error = GetLastError();
			std::fprintf(stderr, "StringUtil: UTF-16 conversion size query failed (%lu); destination cleared.\n", error);
			dest.clear();
			SetLastError(error);
			return false;
		}

		dest.resize(static_cast<std::size_t>(mblen));
		const int written = WideCharToMultiByte(CP_UTF8, 0, str.data(), static_cast<int>(str.length()), dest.data(), mblen, nullptr, nullptr);
		if (written != mblen)
		{
			const DWORD error = (written == 0) ? GetLastError() : ERROR_INVALID_DATA;
			std::fprintf(stderr, "StringUtil: UTF-16 conversion failed (%lu); destination cleared.\n", error);
			dest.clear();
			SetLastError(error);
			return false;
		}

		return true;
	}

#endif

	std::string U128ToString(const u128& u)
	{
		return fmt::format("0x{:08X}.{:08X}.{:08X}.{:08X}", u._u32[0], u._u32[1], u._u32[2], u._u32[3]);
	}

	std::string& AppendU128ToString(const u128& u, std::string& s)
	{
		fmt::format_to(std::back_inserter(s), "0x{:08X}.{:08X}.{:08X}.{:08X}", u._u32[0], u._u32[1], u._u32[2], u._u32[3]);
		return s;
	}
} // namespace StringUtil
