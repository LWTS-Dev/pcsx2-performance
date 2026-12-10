// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#pragma once

#include "Pcsx2Defs.h"

#include "fmt/base.h"

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>

// TODO: This whole thing needs to get ripped out.

enum ConsoleColors : std::uint8_t
{
	Color_Default = 0,

	Color_Black,
	Color_Green,
	Color_Red,
	Color_Blue,
	Color_Magenta,
	Color_Orange,
	Color_Gray,

	Color_Cyan, // faint visibility, intended for logging PS2/IOP output
	Color_Yellow, // faint visibility, intended for logging PS2/IOP output
	Color_White, // faint visibility, intended for logging PS2/IOP output

	// Strong text *may* result in mis-aligned text in the console, depending on the
	// font and the platform, so use these with caution.
	Color_StrongBlack,
	Color_StrongRed, // intended for errors
	Color_StrongGreen, // intended for infrequent state information
	Color_StrongBlue, // intended for block headings
	Color_StrongMagenta,
	Color_StrongOrange, // intended for warnings
	Color_StrongGray,

	Color_StrongCyan,
	Color_StrongYellow,
	Color_StrongWhite,

	ConsoleColors_Count
};

enum LOGLEVEL : std::uint8_t
{
	LOGLEVEL_NONE, // Silences all log traffic
	LOGLEVEL_ERROR,
	LOGLEVEL_WARNING,
	LOGLEVEL_INFO,
	LOGLEVEL_DEV,
	LOGLEVEL_DEBUG,
	LOGLEVEL_TRACE,

	LOGLEVEL_COUNT,
};

// TODO: Move this elsewhere, add channels.

namespace Log
{
	// log message callback type
	using HostCallbackType = void (*)(LOGLEVEL level, ConsoleColors color, std::string_view message);

	// returns the time in seconds since the start of the process
	float GetCurrentMessageTime();

	// adds a standard console output
	[[nodiscard]] bool IsConsoleOutputEnabled();
	void SetConsoleOutputLevel(LOGLEVEL level);

	// adds a debug console output
	[[nodiscard]] bool IsDebugOutputAvailable();
	[[nodiscard]] bool IsDebugOutputEnabled();
	void SetDebugOutputLevel(LOGLEVEL level);

	// adds a file output
	[[nodiscard]] bool IsFileOutputEnabled();
	bool SetFileOutputLevel(LOGLEVEL level, std::string path);

	// Borrowed FILE*: valid only while the file logging configuration remains unchanged.
	[[nodiscard]] std::FILE* GetFileLogHandle();

	// adds host output
	[[nodiscard]] bool IsHostOutputEnabled();
	void SetHostOutputLevel(LOGLEVEL level, HostCallbackType callback);

	// sets logging timestamps
	[[nodiscard]] bool AreTimestampsEnabled();
	void SetTimestampsEnabled(bool enabled);

	// Returns the current global filtering level.
	[[nodiscard]] LOGLEVEL GetMaxLevel();

	// writes a message to the log
	void Write(LOGLEVEL level, ConsoleColors color, std::string_view message);
	void Writef(LOGLEVEL level, ConsoleColors color, const char* format, ...);
	void Writev(LOGLEVEL level, ConsoleColors color, const char* format, va_list ap);
	void WriteFmtArgs(LOGLEVEL level, ConsoleColors color, fmt::string_view fmt, fmt::format_args args);

	template <typename... T>
	PCSX2_FORCE_INLINE static void Write(const LOGLEVEL level, const ConsoleColors color, const fmt::format_string<T...> fmt, T&&... args)
	{
		// Avoid arg packing if filtered.
		if (level > GetMaxLevel())
		{
			return;
		}

		WriteFmtArgs(level, color, fmt.get(), fmt::make_format_args(args...));
	}
} // namespace Log

// Adapter classes to handle old code.
template <LOGLEVEL level>
struct ConsoleLogWriter
{
	PCSX2_FORCE_INLINE static void Error(const std::string_view str) { Log::Write(level, Color_StrongRed, str); }
	PCSX2_FORCE_INLINE static void Warning(const std::string_view str) { Log::Write(level, Color_StrongOrange, str); }
	PCSX2_FORCE_INLINE static void WriteLn(const std::string_view str) { Log::Write(level, Color_Default, str); }
	PCSX2_FORCE_INLINE static void WriteLn(const ConsoleColors color, const std::string_view str) { Log::Write(level, color, str); }
	PCSX2_FORCE_INLINE static void WriteLn() { Log::Write(level, Color_Default, std::string_view()); }
	PCSX2_FORCE_INLINE static void FormatV(const char* const format, va_list ap) { Log::Writev(level, Color_Default, format, ap); }
	PCSX2_FORCE_INLINE static void FormatV(const ConsoleColors color, const char* const format, va_list ap) { Log::Writev(level, color, format, ap); }

#define MAKE_PRINTF_CONSOLE_WRITER(color) \
	do \
	{ \
		std::va_list ap; \
		va_start(ap, format); \
		Log::Writev(level, color, format, ap); \
		va_end(ap); \
	} while (0)

	// clang-format off
	static void Error(const char* format, ...) { MAKE_PRINTF_CONSOLE_WRITER(Color_StrongRed); }
	static void Warning(const char* format, ...) { MAKE_PRINTF_CONSOLE_WRITER(Color_StrongOrange); }
	static void WriteLn(const char* format, ...) { MAKE_PRINTF_CONSOLE_WRITER(Color_Default); }
	static void WriteLn(ConsoleColors color, const char* format, ...) { MAKE_PRINTF_CONSOLE_WRITER(color); }
	// clang-format on	

#undef MAKE_PRINTF_CONSOLE_WRITER

#define MAKE_FMT_CONSOLE_WRITER(color) do \
	{ \
		if (level <= Log::GetMaxLevel()) \
		{ \
			Log::WriteFmtArgs(level, color, fmt.get(), fmt::make_format_args(args...)); \
		} \
} \
	while (0)

	// clang-format off
	template<typename... T> PCSX2_FORCE_INLINE static void ErrorFmt(const fmt::format_string<T...> fmt, T&&... args) { MAKE_FMT_CONSOLE_WRITER(Color_StrongRed); }
	template<typename... T> PCSX2_FORCE_INLINE static void WarningFmt(const fmt::format_string<T...> fmt, T&&... args) { MAKE_FMT_CONSOLE_WRITER(Color_StrongOrange); }
	template<typename... T> PCSX2_FORCE_INLINE static void WriteLnFmt(const fmt::format_string<T...> fmt, T&&... args) { MAKE_FMT_CONSOLE_WRITER(Color_Default); }
	template<typename... T> PCSX2_FORCE_INLINE static void WriteLnFmt(const ConsoleColors color, const fmt::format_string<T...> fmt, T&&... args) { MAKE_FMT_CONSOLE_WRITER(color); }
	// clang-format on

#undef MAKE_FMT_CONSOLE_WRITER
};

struct NullLogWriter
{
	// clang-format off
	PCSX2_FORCE_INLINE static bool Error(const std::string_view str) { return false; }
	PCSX2_FORCE_INLINE static bool Warning(const std::string_view str) { return false; }
	PCSX2_FORCE_INLINE static bool WriteLn(const std::string_view str) { return false; }
	PCSX2_FORCE_INLINE static bool WriteLn(const ConsoleColors color, const std::string_view str) { return false; }
	PCSX2_FORCE_INLINE static bool WriteLn() { return false; }

	PCSX2_FORCE_INLINE static bool Error(const char* const format, ...) { return false; }
	PCSX2_FORCE_INLINE static bool Warning(const char* const format, ...) { return false; }
	PCSX2_FORCE_INLINE static bool WriteLn(const char* const format, ...) { return false; }
	PCSX2_FORCE_INLINE static bool WriteLn(const ConsoleColors color, const char* const format, ...) { return false; }

	template<typename... T> PCSX2_FORCE_INLINE static bool ErrorFmt(const fmt::format_string<T...> fmt, T&&... args) { return false; }
	template<typename... T> PCSX2_FORCE_INLINE static bool WarningFmt(const fmt::format_string<T...> fmt, T&&... args) { return false; }
	template<typename... T> PCSX2_FORCE_INLINE static bool WriteLnFmt(const fmt::format_string<T...> fmt, T&&... args) { return false; }
	template<typename... T> PCSX2_FORCE_INLINE static bool WriteLnFmt(const ConsoleColors color, const fmt::format_string<T...> fmt, T&&... args) { return false; }
	// clang-format on	
};

extern ConsoleLogWriter<LOGLEVEL_INFO> Console;
extern ConsoleLogWriter<LOGLEVEL_DEV> DevCon;

#define ERROR_LOG(...) Log::Write(LOGLEVEL_ERROR, Color_StrongRed, __VA_ARGS__)
#define WARNING_LOG(...) Log::Write(LOGLEVEL_WARNING, Color_StrongOrange, __VA_ARGS__)
#define INFO_LOG(...) Log::Write(LOGLEVEL_INFO, Color_White, __VA_ARGS__)
#define DEV_LOG(...) Log::Write(LOGLEVEL_DEV, Color_StrongGray, __VA_ARGS__)

#ifdef _DEBUG
extern ConsoleLogWriter<LOGLEVEL_DEBUG> DbgConWriter;
#define DbgCon DbgConWriter
#define DEBUG_LOG(...) Log::Write(LOGLEVEL_TRACE, Color_Gray, __VA_ARGS__)
#define TRACE_LOG(...) Log::Write(LOGLEVEL_TRACE, Color_Blue, __VA_ARGS__)
#else
extern NullLogWriter DbgConWriter;
#define DbgCon 0 && DbgConWriter
#define DEBUG_LOG(...) (void)0
#define TRACE_LOG(...) (void)0
#endif
