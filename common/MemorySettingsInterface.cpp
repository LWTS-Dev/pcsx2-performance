// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "MemorySettingsInterface.h"
#include "Error.h"
#include "StringUtil.h"

#include "fmt/format.h"

#include <cstdio>
#include <optional>
#include <type_traits>
#include <utility>

MemorySettingsInterface::MemorySettingsInterface() = default;
MemorySettingsInterface::~MemorySettingsInterface() = default;

void MemorySettingsInterface::ReportInvalidInput(const char* const message)
{
	// This path must not invoke log callbacks while callers may hold their settings lock.
	std::fputs(message, stderr);
	std::fflush(stderr);
}

bool MemorySettingsInterface::ValidateLocation(const SettingLocation& location)
{
	if (location.section == nullptr)
	{
		ReportInvalidInput("Memory settings section is null. Skipping lookup or update.\n");
		return false;
	}
	if (location.key == nullptr)
	{
		ReportInvalidInput("Memory settings key is null. Skipping lookup or update.\n");
		return false;
	}
	return true;
}

const MemorySettingsInterface::KeyMap* MemorySettingsInterface::FindSection(const char* const section) const
{
	if (section == nullptr)
	{
		ReportInvalidInput("Memory settings section is null. Skipping lookup.\n");
		return nullptr;
	}
	const SectionMap::const_iterator section_iter = m_sections.find(section);
	if (section_iter == m_sections.end())
		return nullptr;
	return &section_iter->second;
}

MemorySettingsInterface::KeyMap* MemorySettingsInterface::GetOrCreateSection(const char* const section)
{
	if (section == nullptr)
	{
		ReportInvalidInput("Memory settings section is null. Skipping update.\n");
		return nullptr;
	}
	const SectionMap::iterator existing = m_sections.find(section);
	if (existing != m_sections.end())
		return &existing->second;
	return &m_sections.try_emplace(std::string(section)).first->second;
}

const std::string* MemorySettingsInterface::FindValue(const SettingLocation& location) const
{
	if (!ValidateLocation(location))
		return nullptr;
	const KeyMap* const section = FindSection(location.section);
	if (section == nullptr)
		return nullptr;
	const KeyMap::const_iterator value_iter = section->find(location.key);
	if (value_iter == section->end())
		return nullptr;
	return &value_iter->second;
}

template <typename Value>
bool MemorySettingsInterface::GetValue(const SettingLocation& location, Value* const value) const
{
	if (value == nullptr)
	{
		ReportInvalidInput("Memory settings destination is null. Skipping lookup.\n");
		return false;
	}
	const std::string* const stored = FindValue(location);
	if (stored == nullptr)
		return false;
	if constexpr (std::is_arithmetic_v<Value>)
	{
		const std::optional<Value> parsed = StringUtil::FromChars<Value>(*stored);
		if (!parsed.has_value())
			return false;
		*value = parsed.value();
	}
	else
	{
		value->assign(*stored);
	}
	return true;
}

bool MemorySettingsInterface::Save(Error* const error)
{
	Error::SetStringView(error, "Memory settings cannot be saved.");
	return false;
}

void MemorySettingsInterface::Clear()
{
	m_sections.clear();
}

bool MemorySettingsInterface::IsEmpty()
{
	return m_sections.empty();
}

bool MemorySettingsInterface::GetIntValue(const char* const section, const char* const key, s32* const value) const
{
	return GetValue<s32>({.section = section, .key = key}, value);
}

bool MemorySettingsInterface::GetUIntValue(const char* const section, const char* const key, u32* const value) const
{
	return GetValue<u32>({.section = section, .key = key}, value);
}

bool MemorySettingsInterface::GetFloatValue(const char* const section, const char* const key, float* const value) const
{
	return GetValue<float>({.section = section, .key = key}, value);
}

bool MemorySettingsInterface::GetDoubleValue(const char* const section, const char* const key, double* const value) const
{
	return GetValue<double>({.section = section, .key = key}, value);
}

bool MemorySettingsInterface::GetBoolValue(const char* const section, const char* const key, bool* const value) const
{
	return GetValue<bool>({.section = section, .key = key}, value);
}

bool MemorySettingsInterface::GetStringValue(const char* const section, const char* const key, std::string* const value) const
{
	return GetValue<std::string>({.section = section, .key = key}, value);
}

bool MemorySettingsInterface::GetStringValue(const char* const section, const char* const key, SmallStringBase* const value) const
{
	return GetValue<SmallStringBase>({.section = section, .key = key}, value);
}

void MemorySettingsInterface::SetIntValue(const char* const section, const char* const key, const s32 value)
{
	SetValue({.section = section, .key = key}, std::to_string(value));
}

void MemorySettingsInterface::SetUIntValue(const char* const section, const char* const key, const u32 value)
{
	SetValue({.section = section, .key = key}, std::to_string(value));
}

void MemorySettingsInterface::SetFloatValue(const char* const section, const char* const key, const float value)
{
	SetValue({.section = section, .key = key}, fmt::format("{}", value));
}

void MemorySettingsInterface::SetDoubleValue(const char* const section, const char* const key, const double value)
{
	SetValue({.section = section, .key = key}, fmt::format("{}", value));
}

void MemorySettingsInterface::SetBoolValue(const char* const section, const char* const key, const bool value)
{
	SetValue({.section = section, .key = key}, std::to_string(value));
}

void MemorySettingsInterface::SetStringValue(const char* const section, const char* const key, const char* const value)
{
	if (value == nullptr)
	{
		ReportInvalidInput("Memory settings string is null. Skipping update.\n");
		return;
	}
	SetValue({.section = section, .key = key}, value);
}

std::vector<std::pair<std::string, std::string>> MemorySettingsInterface::GetKeyValueList(const char* const section) const
{
	const KeyMap* const entries = FindSection(section);
	if (entries == nullptr)
		return {};
	std::vector<std::pair<std::string, std::string>> output;
	output.reserve(entries->size());
	for (const KeyMap::value_type& item : *entries)
		output.emplace_back(item.first, item.second);
	return output;
}

void MemorySettingsInterface::SetKeyValueList(const char* const section, const std::vector<std::pair<std::string, std::string>>& items)
{
	KeyMap* const entries = GetOrCreateSection(section);
	if (entries == nullptr)
		return;
	entries->clear();
	for (const std::pair<std::string, std::string>& item : items)
		entries->emplace(item.first, item.second);
}

void MemorySettingsInterface::SetValue(const SettingLocation& location, std::string value)
{
	if (!ValidateLocation(location))
		return;
	KeyMap* const entries = GetOrCreateSection(location.section);
	if (entries == nullptr)
		return;
	const KeyRange range = entries->equal_range(location.key);
	if (range.first == entries->end())
	{
		entries->emplace(std::string(location.key), std::move(value));
		return;
	}
	KeyMap::iterator value_iter = range.first;
	value_iter->second = std::move(value);
	++value_iter;
	while (value_iter != range.second)
		value_iter = entries->erase(value_iter);
}

std::vector<std::string> MemorySettingsInterface::GetStringList(const char* const section, const char* const key) const
{
	const SettingLocation location{.section = section, .key = key};
	if (!ValidateLocation(location))
		return {};
	const KeyMap* const entries = FindSection(location.section);
	if (entries == nullptr)
		return {};
	const ConstKeyRange range = entries->equal_range(location.key);
	std::vector<std::string> result;
	result.reserve(entries->count(location.key));
	for (KeyMap::const_iterator value_iter = range.first; value_iter != range.second; ++value_iter)
		result.emplace_back(value_iter->second);
	return result;
}

void MemorySettingsInterface::SetStringList(const char* const section, const char* const key, const std::vector<std::string>& items)
{
	const SettingLocation location{.section = section, .key = key};
	if (!ValidateLocation(location))
		return;
	KeyMap* const entries = GetOrCreateSection(location.section);
	if (entries == nullptr)
		return;
	const KeyRange range = entries->equal_range(location.key);
	for (KeyMap::iterator value_iter = range.first; value_iter != range.second;)
		value_iter = entries->erase(value_iter);
	for (const std::string& item : items)
		entries->emplace(std::string_view(location.key), item);
}

bool MemorySettingsInterface::RemoveFromStringList(const char* const section, const char* const key, const char* const item)
{
	return RemoveStringListItem({.location = {.section = section, .key = key}, .item = item});
}

bool MemorySettingsInterface::RemoveStringListItem(const SettingListMutation& mutation)
{
	const SettingLocation& location = mutation.location;
	const char* const item = mutation.item;
	if (!ValidateLocation(location))
		return false;
	if (item == nullptr)
	{
		ReportInvalidInput("Memory settings list item is null. Skipping removal.\n");
		return false;
	}
	KeyMap* const entries = GetOrCreateSection(location.section);
	if (entries == nullptr)
		return false;
	const KeyRange range = entries->equal_range(location.key);
	bool removed = false;
	for (KeyMap::iterator value_iter = range.first; value_iter != range.second;)
	{
		if (value_iter->second != item)
		{
			++value_iter;
			continue;
		}
		value_iter = entries->erase(value_iter);
		removed = true;
	}
	return removed;
}

bool MemorySettingsInterface::AddToStringList(const char* const section, const char* const key, const char* const item)
{
	return AddStringListItem({.location = {.section = section, .key = key}, .item = item});
}

bool MemorySettingsInterface::AddStringListItem(const SettingListMutation& mutation)
{
	const SettingLocation& location = mutation.location;
	const char* const item = mutation.item;
	if (!ValidateLocation(location))
		return false;
	if (item == nullptr)
	{
		ReportInvalidInput("Memory settings list item is null. Skipping insertion.\n");
		return false;
	}
	KeyMap* const entries = GetOrCreateSection(location.section);
	if (entries == nullptr)
		return false;
	const ConstKeyRange range = std::as_const(*entries).equal_range(location.key);
	for (KeyMap::const_iterator value_iter = range.first; value_iter != range.second; ++value_iter)
	{
		if (value_iter->second == item)
			return false;
	}
	entries->emplace(std::string(location.key), std::string(item));
	return true;
}

bool MemorySettingsInterface::ContainsValue(const char* const section, const char* const key) const
{
	return FindValue({.section = section, .key = key}) != nullptr;
}

void MemorySettingsInterface::DeleteValue(const char* const section, const char* const key)
{
	const SettingLocation location{.section = section, .key = key};
	if (!ValidateLocation(location))
		return;
	const SectionMap::iterator section_iter = m_sections.find(location.section);
	if (section_iter == m_sections.end())
		return;
	KeyMap& entries = section_iter->second;
	const KeyRange range = entries.equal_range(location.key);
	for (KeyMap::iterator value_iter = range.first; value_iter != range.second;)
		value_iter = entries.erase(value_iter);
}

void MemorySettingsInterface::ClearSection(const char* const section)
{
	if (section == nullptr)
	{
		ReportInvalidInput("Memory settings section is null. Skipping removal.\n");
		return;
	}
	const SectionMap::iterator section_iter = m_sections.find(section);
	if (section_iter == m_sections.end())
		return;
	m_sections.erase(section_iter);
}

void MemorySettingsInterface::RemoveSection(const char* const section)
{
	ClearSection(section);
}

void MemorySettingsInterface::RemoveEmptySections()
{
	for (SectionMap::iterator section_iter = m_sections.begin(); section_iter != m_sections.end();)
	{
		if (!section_iter->second.empty())
		{
			++section_iter;
			continue;
		}
		section_iter = m_sections.erase(section_iter);
	}
}
