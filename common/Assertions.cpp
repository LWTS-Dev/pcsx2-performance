// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "Assertions.h"
#include "CrashHandler.h"

#include <cstddef>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
// Declares placement array-new for the frozen-thread storage.
#include <new> // IWYU pragma: keep

#ifdef _WIN32
// Configures the Windows 10 SDK boundary, lean headers and NOMINMAX.
#include "RedtapeWindows.h" // IWYU pragma: keep
#include <intrin.h>
#include <tlhelp32.h>
#endif

#ifndef _WIN32
#include "HostSys.h"
#endif

static std::mutex s_assertion_failed_mutex;

#if defined(_WIN32)
namespace
{
	struct ThreadHandleCloser
	{
		void operator()(void* handle) const
		{
			CloseHandle(handle);
		}
	};

	using UniqueThreadHandle = std::unique_ptr<void, ThreadHandleCloser>;

	class ScopedThreadFreeze final
	{
		struct FrozenThread
		{
			HANDLE handle;
			bool suspended;
		};

		struct ThreadStorageReleaser
		{
			void operator()(FrozenThread* threads) const
			{
				VirtualFree(threads, 0, MEM_RELEASE);
			}
		};

	public:
		ScopedThreadFreeze()
		{
			const HANDLE snapshot_handle = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
			if (snapshot_handle == INVALID_HANDLE_VALUE)
				return;

			UniqueThreadHandle snapshot(snapshot_handle);
			THREADENTRY32 entry{};
			entry.dwSize = sizeof(entry);
			std::size_t capacity = 0;
			for (bool available = Thread32First(snapshot.get(), &entry) != FALSE; available; available = ReadNextThread(snapshot.get(), entry))
			{
				if (!IsTargetThread(entry))
					continue;

				++capacity;
			}
			if (capacity == 0)
				return;
			if (capacity > static_cast<std::size_t>(std::numeric_limits<std::ptrdiff_t>::max()) / sizeof(FrozenThread))
				return;

			// Reserve storage before suspension, without relying on the CRT heap.
			void* const storage = VirtualAlloc(nullptr, capacity * sizeof(FrozenThread), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
			if (storage == nullptr)
				return;

			m_threads.reset(::new (storage) FrozenThread[capacity]{});
			entry.dwSize = sizeof(entry);
			for (bool available = Thread32First(snapshot.get(), &entry) != FALSE; available; available = ReadNextThread(snapshot.get(), entry))
			{
				if (!IsTargetThread(entry))
					continue;
				if (m_thread_count == capacity)
					break;

				constexpr DWORD access = static_cast<DWORD>(THREAD_SUSPEND_RESUME) | static_cast<DWORD>(THREAD_QUERY_LIMITED_INFORMATION);
				UniqueThreadHandle thread(OpenThread(access, FALSE, entry.th32ThreadID));
				if (!thread)
					continue;
				// A snapshot ID may have been reused; verify the live handle's owner.
				if (GetProcessIdOfThread(thread.get()) != m_process_id)
					continue;

				m_threads[m_thread_count].handle = thread.release();
				++m_thread_count;
			}
			snapshot.reset();

			for (std::size_t index = 0; index < m_thread_count; ++index)
			{
				if (SuspendThread(m_threads[index].handle) == std::numeric_limits<DWORD>::max())
					continue;

				m_threads[index].suspended = true;
			}
		}

		~ScopedThreadFreeze()
		{
			for (std::size_t index = 0; index < m_thread_count; ++index)
			{
				if (!m_threads[index].suspended)
					continue;

				ResumeThread(m_threads[index].handle);
			}
			for (std::size_t index = 0; index < m_thread_count; ++index)
				CloseHandle(m_threads[index].handle);
		}

		ScopedThreadFreeze(const ScopedThreadFreeze&) = delete;
		ScopedThreadFreeze& operator=(const ScopedThreadFreeze&) = delete;
		ScopedThreadFreeze(ScopedThreadFreeze&&) = delete;
		ScopedThreadFreeze& operator=(ScopedThreadFreeze&&) = delete;

	private:
		[[nodiscard]] static bool ReadNextThread(HANDLE snapshot, THREADENTRY32& entry)
		{
			entry.dwSize = sizeof(entry);
			return Thread32Next(snapshot, &entry) != FALSE;
		}

		[[nodiscard]] bool IsTargetThread(const THREADENTRY32& entry) const
		{
			if (entry.dwSize < offsetof(THREADENTRY32, th32OwnerProcessID) + sizeof(entry.th32OwnerProcessID))
				return false;
			if (entry.th32OwnerProcessID != m_process_id)
				return false;

			return entry.th32ThreadID != m_thread_id;
		}

		const DWORD m_process_id = GetCurrentProcessId();
		const DWORD m_thread_id = GetCurrentThreadId();
		std::unique_ptr<FrozenThread[], ThreadStorageReleaser> m_threads;
		std::size_t m_thread_count = 0;
	};
	void WriteAssertionToConsole(const char* const message)
	{
		const HANDLE error_handle = GetStdHandle(STD_ERROR_HANDLE);
		if (error_handle == nullptr)
			return;
		if (error_handle == INVALID_HANDLE_VALUE)
			return;

		WriteConsoleA(error_handle, message, static_cast<DWORD>(std::strlen(message)), nullptr, nullptr);
	}
} // namespace
#endif

void pxOnAssertFail(const char* file, int line, const char* func, const char* msg)
{
	const std::unique_lock<std::mutex> guard(s_assertion_failed_mutex);

#if defined(_WIN32)
	const ScopedThreadFreeze frozen_threads;
#endif

	char full_msg[512]{};
	std::snprintf(full_msg, sizeof(full_msg), "%s:%d: assertion failed in function %s: %s\n", file, line, func, msg);

#if defined(_WIN32)
	WriteAssertionToConsole(full_msg);
	OutputDebugStringA(full_msg);

	std::snprintf(
		full_msg, sizeof(full_msg),
		"Assertion failed in function %s (%s:%d):\n\n%s\n\nPress Abort to exit, Retry to break to debugger, or Ignore to attempt to continue.",
		func, file, line, msg);

	const int result = MessageBoxA(nullptr, full_msg, nullptr, MB_ABORTRETRYIGNORE | MB_ICONERROR);
	switch (result)
	{
		case IDIGNORE:
			return;
		case IDRETRY:
			__debugbreak();
			return;
		default:
			// Try to save a crash dump before exiting.
			CrashHandler::WriteDumpForCaller();
			TerminateProcess(GetCurrentProcess(), 0xBAADC0DE);
	}
#else
	fputs(full_msg, stderr);
	fputs("\nAborting application.\n", stderr);
	fflush(stderr);
	AbortWithMessage(full_msg);
#endif
}
