// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "common/DynamicLibrary.h"
#include "common/Assertions.h"
#include "common/Console.h"
#include "common/Error.h"

#include <utility>
#include "fmt/format.h"

#ifdef _WIN32
#include "common/SmallString.h"
#include "common/StringUtil.h"
// Configures the Windows 10 SDK boundary, lean headers and NOMINMAX.
#include "common/RedtapeWindows.h" // IWYU pragma: keep
#else
#include <cstring>
#include <dlfcn.h>
#ifdef __APPLE__
#include "common/CocoaTools.h"
#include "common/FileSystem.h"
#include "common/Path.h"
#endif
#endif

DynamicLibrary::DynamicLibrary() = default;

DynamicLibrary::DynamicLibrary(const char* filename)
{
	Error error;
	if (!Open(filename, &error))
		Console.ErrorFmt("DynamicLibrary open failed: {}", error.GetDescription());
}

DynamicLibrary::DynamicLibrary(DynamicLibrary&& move) noexcept
	: m_handle(std::exchange(move.m_handle, nullptr))
{
}

DynamicLibrary::~DynamicLibrary()
{
	Close();
}

std::string DynamicLibrary::GetUnprefixedFilename(const char* filename)
{
#if defined(_WIN32)
	return std::string(filename) + ".dll";
#elif defined(__APPLE__)
	return std::string(filename) + ".dylib";
#else
	return std::string(filename) + ".so";
#endif
}

std::string DynamicLibrary::GetVersionedFilename(const char* const libname, const int major, const int minor)
{
#if defined(_WIN32)
	if (major >= 0 && minor >= 0)
		return fmt::format("{}-{}-{}.dll", libname, major, minor);
	else if (major >= 0)
		return fmt::format("{}-{}.dll", libname, major);
	else
		return fmt::format("{}.dll", libname);
#elif defined(__APPLE__)
	const char* const prefix = std::strncmp(libname, "lib", 3) ? "lib" : "";
	if (major >= 0 && minor >= 0)
		return fmt::format("{}{}.{}.{}.dylib", prefix, libname, major, minor);
	else if (major >= 0)
		return fmt::format("{}{}.{}.dylib", prefix, libname, major);
	else
		return fmt::format("{}{}.dylib", prefix, libname);
#else
	const char* const prefix = std::strncmp(libname, "lib", 3) ? "lib" : "";
	if (major >= 0 && minor >= 0)
		return fmt::format("{}{}.so.{}.{}", prefix, libname, major, minor);
	else if (major >= 0)
		return fmt::format("{}{}.so.{}", prefix, libname, major);
	else
		return fmt::format("{}{}.so", prefix, libname);
#endif
}

bool DynamicLibrary::Open(const char* const filename, Error* const error)
{
	Close();

#ifdef _WIN32
	m_handle = reinterpret_cast<void*>(LoadLibraryW(StringUtil::UTF8StringToWideString(filename).c_str()));
	if (!m_handle)
	{
		const DWORD error_code = GetLastError();
		Error::SetWin32(error, TinyString::from_format("Loading {} failed: ", filename), error_code);
		return false;
	}

	return true;
#else
	m_handle = dlopen(filename, RTLD_NOW);
	if (!m_handle)
	{
#ifdef __APPLE__
		// On MacOS, try searching in Frameworks.
		if (!Path::IsAbsolute(filename))
		{
			std::optional<std::string> bundle_path = CocoaTools::GetBundlePath();
			if (bundle_path.has_value())
			{
				std::string frameworks_path = fmt::format("{}/Contents/Frameworks/{}", bundle_path.value(), filename);
				if (FileSystem::FileExists(frameworks_path.c_str()))
				{
					m_handle = dlopen(frameworks_path.c_str(), RTLD_NOW);
					if (m_handle)
					{
						Error::Clear(error);
						return true;
					}
				}
			}
		}
#endif

		const char* const err = dlerror();
		Error::SetStringFmt(error, "Loading {} failed: {}", filename, err ? err : "<UNKNOWN>");
		return false;
	}

	return true;
#endif
}

void DynamicLibrary::Adopt(void* const handle)
{
	if (handle == nullptr)
	{
		pxFailRel("Handle is valid");
		return;
	}
	if (m_handle == handle)
		return;

	Close();

	m_handle = handle;
}

void DynamicLibrary::Close()
{
	if (!IsOpen())
		return;

#ifdef _WIN32
	FreeLibrary(reinterpret_cast<HMODULE>(m_handle));
#else
	dlclose(m_handle);
#endif
	m_handle = nullptr;
}

void* DynamicLibrary::GetSymbolAddress(const char* const name) const
{
	if (!IsOpen())
		return nullptr;

#ifdef _WIN32
	return reinterpret_cast<void*>(GetProcAddress(reinterpret_cast<HMODULE>(m_handle), name));
#else
	return reinterpret_cast<void*>(dlsym(m_handle, name));
#endif
}

DynamicLibrary& DynamicLibrary::operator=(DynamicLibrary&& move) noexcept
{
	if (this == &move)
		return *this;

	Close();
	m_handle = std::exchange(move.m_handle, nullptr);
	return *this;
}
