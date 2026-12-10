// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "INISettingsInterface.h"

#include "common/Error.h"
#include "common/FileSystem.h"
#include "common/Console.h"
#include "common/StringUtil.h"
#include "common/ScopedGuard.h"

#include <cerrno>
#include <cstdio>

#include <algorithm>
#include <mutex>
#include <string>

#ifdef _WIN32
#include <io.h> // _mktemp_s
#else
#include <stdlib.h> // mktemp
#include <unistd.h>
#endif

// To prevent races between saving and loading settings, particularly with game settings,
// we only allow one ini to be parsed at any point in time.
static std::mutex s_ini_load_save_mutex;

struct SettingsTemporaryFile
{
	std::string filename;
#ifdef _WIN32
	std::wstring native_filename;
	bool uses_native_path = false;
#endif
	FileSystem::ManagedCFilePtr stream;
};

static SettingsTemporaryFile GetTemporaryFile(const std::string& original_filename, const char* const mode, Error* const error)
{
	SettingsTemporaryFile temporary;
	temporary.filename.reserve(original_filename.length() + 8);
	temporary.filename.append(original_filename);

#ifdef _WIN32
	temporary.filename.append(".XXXXXXX");
	const errno_t err = _mktemp_s(temporary.filename.data(), temporary.filename.length() + 1);
	if (err != 0)
	{
		Error::SetErrno(error, "_mktemp_s() failed: ", err);
		return temporary;
	}

	temporary.native_filename = FileSystem::GetWin32Path(temporary.filename);
	const std::wstring native_mode = StringUtil::UTF8StringToWideString(mode);
	temporary.uses_native_path = !temporary.native_filename.empty() && !native_mode.empty();
	std::FILE* stream = nullptr;
	const errno_t open_error = temporary.uses_native_path ?
	                               _wfopen_s(&stream, temporary.native_filename.c_str(), native_mode.c_str()) :
	                               fopen_s(&stream, temporary.filename.c_str(), mode);
	if (open_error != 0)
	{
		Error::SetErrno(error, open_error);
		return temporary;
	}
	temporary.stream.reset(stream);
#else
	temporary.filename.append(".XXXXXX");
	const int fd = mkstemp(temporary.filename.data());
	if (fd < 0)
	{
		Error::SetErrno(error, "mkstemp() failed: ", errno);
		return temporary;
	}

	temporary.stream.reset(fdopen(fd, mode));
	if (!temporary.stream)
	{
		const int open_error = errno;
		close(fd);
		if (unlink(temporary.filename.c_str()) != 0)
		{
			std::fprintf(stderr, "Failed to remove settings temporary file '%s'.\n", temporary.filename.c_str());
		}
		Error::SetErrno(error, "fdopen() failed: ", open_error);
	}
#endif

	return temporary;
}

INISettingsInterface::INISettingsInterface(std::string filename)
	: INISettingsInterface(std::move(filename), SavePolicy::SaveOnDestruction)
{
}

INISettingsInterface::INISettingsInterface(std::string filename, const SavePolicy save_policy)
	: m_filename(std::move(filename))
	, m_ini(true, true)
	, m_save_policy(save_policy)
{
}

INISettingsInterface::~INISettingsInterface()
{
	switch (m_save_policy)
	{
		case SavePolicy::SaveOnDestruction:
		{
			if (!m_dirty)
			{
				return;
			}
			Save();
			return;
		}
		case SavePolicy::Explicit:
		{
			return;
		}
		default:
		{
			Console.Error("Invalid INI save policy.");
			return;
		}
	}
}

bool INISettingsInterface::Load()
{
	switch (LoadWithStatus())
	{
		case LoadStatus::Loaded:
		{
			return true;
		}
		case LoadStatus::Missing:
		case LoadStatus::Failed:
		{
			return false;
		}
		default:
		{
			Console.Error("Invalid INI load status.");
			return false;
		}
	}
}

INISettingsInterface::LoadStatus INISettingsInterface::LoadWithStatus(Error* const error)
{
	if (m_filename.empty())
	{
		Error::SetStringView(error, "Filename is not set.");
		return LoadStatus::Failed;
	}

	const std::unique_lock<std::mutex> lock(s_ini_load_save_mutex);
	FileSystem::ManagedCFilePtr fp = FileSystem::OpenManagedCFile(m_filename.c_str(), "rb");
	if (!fp)
	{
		const int open_error = errno;
		if (open_error == ENOENT)
		{
			return LoadStatus::Missing;
		}
		Error::SetErrno(error, "INI open failed: ", open_error);
		return LoadStatus::Failed;
	}

	const SI_Error result = m_ini.LoadFile(fp.get());
	const bool read_failed = (std::ferror(fp.get()) != 0);
	const int close_result = std::fclose(fp.release());
	const int close_error = errno;
	if (result != SI_OK)
	{
		Error::SetStringFmt(error, "INI LoadFile() failed: {}", result);
		return LoadStatus::Failed;
	}
	if (read_failed)
	{
		Error::SetStringView(error, "INI stream read failed.");
		return LoadStatus::Failed;
	}

	if (close_result != 0)
	{
		Error::SetErrno(error, "INI read close failed: ", close_error);
		return LoadStatus::Failed;
	}

	return LoadStatus::Loaded;
}

bool INISettingsInterface::Save(Error* error)
{
	if (m_filename.empty())
	{
		Error::SetStringView(error, "Filename is not set.");
		return false;
	}

	const std::unique_lock<std::mutex> lock(s_ini_load_save_mutex);
	SettingsTemporaryFile temporary = GetTemporaryFile(m_filename, "wb", error);
	if (!temporary.stream)
	{
		Console.Warning("Failed to save settings to '%s'.", m_filename.c_str());
		return false;
	}

	ScopedGuard remove_temporary([&temporary]() noexcept {
		temporary.stream.reset();
#ifdef _WIN32
		const bool removed = temporary.uses_native_path ?
		                         (DeleteFileW(temporary.native_filename.c_str()) != 0) :
		                         (std::remove(temporary.filename.c_str()) == 0);
#else
		const bool removed = (unlink(temporary.filename.c_str()) == 0);
#endif
		if (!removed)
		{
			std::fprintf(stderr, "Failed to remove settings temporary file '%s'.\n", temporary.filename.c_str());
		}
	});

	const SI_Error result = m_ini.SaveFile(temporary.stream.get(), false);
	const bool write_failed = (std::ferror(temporary.stream.get()) != 0);
	const int flush_result = std::fflush(temporary.stream.get());
	const int flush_error = errno;
	const int close_result = std::fclose(temporary.stream.release());
	const int close_error = errno;
	if (result != SI_OK)
	{
		Error::SetStringFmt(error, "INI SaveFile() failed: {}", static_cast<int>(result));
		Console.Warning("Failed to save settings to '%s'.", m_filename.c_str());
		return false;
	}
	if (write_failed)
	{
		Error::SetStringView(error, "INI stream write failed.");
		Console.Warning("Failed to write settings to '%s'.", m_filename.c_str());
		return false;
	}
	if (flush_result != 0)
	{
		Error::SetErrno(error, "INI flush failed: ", flush_error);
		Console.Warning("Failed to flush settings to '%s'.", m_filename.c_str());
		return false;
	}
	if (close_result != 0)
	{
		Error::SetErrno(error, "INI close failed: ", close_error);
		Console.Warning("Failed to close settings temporary file for '%s'.", m_filename.c_str());
		return false;
	}
	if (!FileSystem::RenamePath(temporary.filename.c_str(), m_filename.c_str(), error))
	{
		Console.Error("Failed to rename '%s' to '%s'", temporary.filename.c_str(), m_filename.c_str());
		return false;
	}

	remove_temporary.Cancel();
	m_dirty = false;
	return true;
}

void INISettingsInterface::Clear()
{
	m_ini.Reset();
}

bool INISettingsInterface::IsEmpty()
{
	return (m_ini.GetKeyCount() == 0);
}

bool INISettingsInterface::GetIntValue(const char* section, const char* key, int* value) const
{
	const char* str_value = m_ini.GetValue(section, key);
	if (!str_value)
	{
		return false;
	}

	std::optional<int> parsed_value = StringUtil::FromChars<int>(str_value, 10);
	if (!parsed_value.has_value())
	{
		return false;
	}

	*value = parsed_value.value();
	return true;
}

bool INISettingsInterface::GetUIntValue(const char* section, const char* key, uint* value) const
{
	const char* str_value = m_ini.GetValue(section, key);
	if (!str_value)
	{
		return false;
	}

	std::optional<uint> parsed_value = StringUtil::FromChars<uint>(str_value, 10);
	if (!parsed_value.has_value())
	{
		return false;
	}

	*value = parsed_value.value();
	return true;
}

bool INISettingsInterface::GetFloatValue(const char* section, const char* key, float* value) const
{
	const char* str_value = m_ini.GetValue(section, key);
	if (!str_value)
	{
		return false;
	}

	std::optional<float> parsed_value = StringUtil::FromChars<float>(str_value);
	if (!parsed_value.has_value())
	{
		return false;
	}

	*value = parsed_value.value();
	return true;
}

bool INISettingsInterface::GetDoubleValue(const char* section, const char* key, double* value) const
{
	const char* str_value = m_ini.GetValue(section, key);
	if (!str_value)
	{
		return false;
	}

	std::optional<double> parsed_value = StringUtil::FromChars<double>(str_value);
	if (!parsed_value.has_value())
	{
		return false;
	}

	*value = parsed_value.value();
	return true;
}

bool INISettingsInterface::GetBoolValue(const char* section, const char* key, bool* value) const
{
	const char* str_value = m_ini.GetValue(section, key);
	if (!str_value)
	{
		return false;
	}

	std::optional<bool> parsed_value = StringUtil::FromChars<bool>(str_value);
	if (!parsed_value.has_value())
	{
		return false;
	}

	*value = parsed_value.value();
	return true;
}

bool INISettingsInterface::GetStringValue(const char* section, const char* key, std::string* value) const
{
	const char* str_value = m_ini.GetValue(section, key);
	if (!str_value)
	{
		return false;
	}

	value->assign(str_value);
	return true;
}

bool INISettingsInterface::GetStringValue(const char* section, const char* key, SmallStringBase* value) const
{
	const char* str_value = m_ini.GetValue(section, key);
	if (!str_value)
	{
		return false;
	}

	value->assign(str_value);
	return true;
}

void INISettingsInterface::SetIntValue(const char* section, const char* key, int value)
{
	m_dirty = true;
	m_ini.SetValue(section, key, StringUtil::ToChars(value).c_str(), nullptr, true);
}

void INISettingsInterface::SetUIntValue(const char* section, const char* key, uint value)
{
	m_dirty = true;
	m_ini.SetValue(section, key, StringUtil::ToChars(value).c_str(), nullptr, true);
}

void INISettingsInterface::SetFloatValue(const char* section, const char* key, float value)
{
	m_dirty = true;
	m_ini.SetValue(section, key, StringUtil::ToChars(value).c_str(), nullptr, true);
}

void INISettingsInterface::SetDoubleValue(const char* section, const char* key, double value)
{
	m_dirty = true;
	m_ini.SetValue(section, key, StringUtil::ToChars(value).c_str(), nullptr, true);
}

void INISettingsInterface::SetBoolValue(const char* section, const char* key, bool value)
{
	m_dirty = true;
	m_ini.SetBoolValue(section, key, value, nullptr, true);
}

void INISettingsInterface::SetStringValue(const char* section, const char* key, const char* value)
{
	m_dirty = true;
	m_ini.SetValue(section, key, value, nullptr, true);
}

bool INISettingsInterface::ContainsValue(const char* section, const char* key) const
{
	return (m_ini.GetValue(section, key, nullptr) != nullptr);
}

void INISettingsInterface::DeleteValue(const char* section, const char* key)
{
	m_dirty = true;
	m_ini.Delete(section, key);
}

void INISettingsInterface::ClearSection(const char* section)
{
	m_dirty = true;
	m_ini.Delete(section, nullptr);
	m_ini.SetValue(section, nullptr, nullptr);
}

void INISettingsInterface::RemoveSection(const char* section)
{
	if (!m_ini.GetSection(section))
	{
		return;
	}

	m_dirty = true;
	m_ini.Delete(section, nullptr);
}

void INISettingsInterface::RemoveEmptySections()
{
	std::list<CSimpleIniA::Entry> entries;
	m_ini.GetAllSections(entries);
	for (const CSimpleIniA::Entry& entry : entries)
	{
		if (m_ini.GetSectionSize(entry.pItem) > 0)
		{
			continue;
		}

		m_dirty = true;
		m_ini.Delete(entry.pItem, nullptr);
	}
}

std::vector<std::string> INISettingsInterface::GetStringList(const char* section, const char* key) const
{
	std::list<CSimpleIniA::Entry> entries;
	if (!m_ini.GetAllValues(section, key, entries))
	{
		return {};
	}

	std::vector<std::string> ret;
	ret.reserve(entries.size());
	for (const CSimpleIniA::Entry& entry : entries)
	{
		ret.emplace_back(entry.pItem);
	}
	return ret;
}

void INISettingsInterface::SetStringList(const char* section, const char* key, const std::vector<std::string>& items)
{
	m_dirty = true;
	m_ini.Delete(section, key);

	for (const std::string& sv : items)
	{
		m_ini.SetValue(section, key, sv.c_str(), nullptr, false);
	}
}

bool INISettingsInterface::RemoveFromStringList(const char* section, const char* key, const char* item)
{
	m_dirty = true;
	return m_ini.DeleteValue(section, key, item, true);
}

bool INISettingsInterface::AddToStringList(const char* section, const char* key, const char* item)
{
	std::list<CSimpleIniA::Entry> entries;
	if (m_ini.GetAllValues(section, key, entries) &&
		std::find_if(entries.begin(), entries.end(),
			[item](const CSimpleIniA::Entry& e) { return (std::strcmp(e.pItem, item) == 0); }) != entries.end())
	{
		return false;
	}

	m_dirty = true;
	m_ini.SetValue(section, key, item, nullptr, false);
	return true;
}

std::vector<std::pair<std::string, std::string>> INISettingsInterface::GetKeyValueList(const char* section) const
{
	using Entry = CSimpleIniA::Entry;
	using KVEntry = std::pair<const char*, Entry>;
	std::vector<KVEntry> entries;
	std::vector<std::pair<std::string, std::string>> output;
	std::list<Entry> keys;
	if (m_ini.GetAllKeys(section, keys))
	{
		std::list<Entry> values;
		for (const Entry& key : keys)
		{
			if (!m_ini.GetAllValues(section, key.pItem, values)) // [[unlikely]]
			{
				Console.Error("Got no values for a key returned from GetAllKeys!");
				continue;
			}
			for (const Entry& value : values)
			{
				entries.emplace_back(key.pItem, value);
			}
		}
	}
	std::sort(entries.begin(), entries.end(), [](const KVEntry& a, const KVEntry& b) {
		return a.second.nOrder < b.second.nOrder;
	});
	output.reserve(entries.size());
	for (const KVEntry& entry : entries)
	{
		output.emplace_back(entry.first, entry.second.pItem);
	}
	return output;
}

void INISettingsInterface::SetKeyValueList(const char* section, const std::vector<std::pair<std::string, std::string>>& items)
{
	m_ini.Delete(section, nullptr);
	for (const std::pair<std::string, std::string>& item : items)
	{
		m_ini.SetValue(section, item.first.c_str(), item.second.c_str(), nullptr, false);
	}
}
