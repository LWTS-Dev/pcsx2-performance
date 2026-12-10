// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "CDVD/CDVD.h"
#include "Elfheader.h"
#include "GameList.h"
#include "Host.h"
#include "INISettingsInterface.h"
#include "VMManager.h"

#include "common/Assertions.h"
#include "common/Console.h"
#include "common/FileSystem.h"
#include "common/Error.h"
#include "common/HTTPDownloader.h"
#include "common/HeterogeneousContainers.h"
#include "common/Path.h"
#include "common/ProgressCallback.h"
#include "common/ScopedGuard.h"
#include "common/StringUtil.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <condition_variable>
#include <deque>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <optional>
#include <map>
#include <thread>
#include <string_view>
#include <utility>

#ifdef _WIN32
#include "common/RedtapeWindows.h"
#else
#include <unistd.h>
#endif

namespace GameList
{
	enum : u32
	{
		GAME_LIST_CACHE_SIGNATURE = 0x45434C47,
		GAME_LIST_CACHE_VERSION = 34,


		PLAYED_TIME_SERIAL_LENGTH = 32,
		PLAYED_TIME_LAST_TIME_LENGTH = 20, // uint64
		PLAYED_TIME_TOTAL_TIME_LENGTH = 20, // uint64
		PLAYED_TIME_LINE_LENGTH = PLAYED_TIME_SERIAL_LENGTH + 1 + PLAYED_TIME_LAST_TIME_LENGTH + 1 + PLAYED_TIME_TOTAL_TIME_LENGTH,
	};

	struct PlayedTimeEntry
	{
		std::time_t last_played_time;
		std::time_t total_played_time;
	};

	using CacheMap = UnorderedStringMap<Entry>;
	using PlayedTimeMap = UnorderedStringMap<PlayedTimeEntry>;

	struct EntryDefaults
	{
		std::string title;
		std::string title_sort;
		std::string title_en;
		Region region = Region::Other;
	};

	struct EntryRecord
	{
		Entry entry;
		EntryDefaults defaults;
		std::string custom_key;
	};

	struct CoverDownloadRequest
	{
		std::string entry_path;
		std::string url;
	};

	struct CustomTitleChange
	{
		const std::string& path;
		const std::string& title;
	};

	struct CompletedCustomAttributes
	{
		std::optional<std::string> title;
		std::optional<int> region;
		std::optional<bool> favorite;
	};

	struct CustomKeyLess
	{
		bool operator()(const std::string& lhs, const std::string& rhs) const
		{
			return CSimpleIniA::Entry::KeyOrder{}(CSimpleIniA::Entry(lhs.c_str()), CSimpleIniA::Entry(rhs.c_str()));
		}
	};

	struct MetadataSnapshot
	{
		explicit MetadataSnapshot(std::string properties_path)
			: custom_attributes(std::move(properties_path), INISettingsInterface::SavePolicy::Explicit)
		{
		}

		PlayedTimeMap played_time;
		INISettingsInterface custom_attributes;
	};

	enum class MetadataSnapshotStatus : u8
	{
		Ready,
		Failed,
		Cancelled,
	};

	enum class StorageDomain : u8
	{
		Metadata,
		Covers,
	};

	template <StorageDomain Domain>
	class StorageTransaction final
	{
	public:
		enum class Status : u8
		{
			Acquired,
			Reentrant,
		};

		StorageTransaction()
			: m_owner(std::this_thread::get_id())
		{
			State& state = GetState();
			std::unique_lock<std::mutex> lock(state.mutex);
			for (const Request& pending : state.pending)
			{
				if (pending.owner != m_owner)
				{
					continue;
				}
				return;
			}

			state.changed.wait(lock, [&state]() { return state.pending.size() < MAX_PENDING_REQUESTS; });
			state.pending.push_back(Request{m_owner});
			ScopedGuard rollback([&state, this]() noexcept {
				const size_t erased = std::erase_if(state.pending, [this](const Request& pending) { return pending.owner == m_owner; });
				pxAssert(erased == 1);
				state.changed.notify_all();
			});
			state.changed.wait(lock, [&state, this]() { return state.pending.front().owner == m_owner; });
			m_status = Status::Acquired;
			rollback.Cancel();
		}

		~StorageTransaction()
		{
			switch (m_status)
			{
				case Status::Acquired:
				{
					break;
				}
				case Status::Reentrant:
				{
					return;
				}
				default:
				{
					Console.Error("Invalid game-list metadata transaction state.");
					return;
				}
			}

			State& state = GetState();
			{
				const std::lock_guard<std::mutex> lock(state.mutex);
				pxAssert(!state.pending.empty() && state.pending.front().owner == m_owner);
				state.pending.pop_front();
			}
			state.changed.notify_all();
		}

		StorageTransaction(const StorageTransaction&) = delete;
		StorageTransaction& operator=(const StorageTransaction&) = delete;
		StorageTransaction(StorageTransaction&&) = delete;
		StorageTransaction& operator=(StorageTransaction&&) = delete;

		[[nodiscard]] Status GetStatus() const { return m_status; }

	private:
		struct Request
		{
			std::thread::id owner;
		};

		struct State
		{
			std::mutex mutex;
			std::condition_variable changed;
			std::deque<Request> pending;
		};

		static State& GetState()
		{
			static State state;
			return state;
		}

		static constexpr size_t MAX_PENDING_REQUESTS = 4;
		const std::thread::id m_owner;
		Status m_status = Status::Reentrant;
	};



	using MetadataTransaction = StorageTransaction<StorageDomain::Metadata>;
	using CoverTransaction = StorageTransaction<StorageDomain::Covers>;

	static bool IsScannableFilename(const std::string_view path);

	static bool GetIsoSerialAndCRC(const std::string& path, s32* disc_type, std::string* serial, u32* crc);
	static Region ParseDatabaseRegion(const std::string_view db_region);
	static bool GetElfListEntry(const std::string& path, GameList::Entry* entry);
	static bool GetIsoListEntry(const std::string& path, GameList::Entry* entry);

	static bool GetGameListEntryFromCache(const std::string& path, GameList::Entry* entry);
	static void ScanDirectory(const char* path, bool recursive, bool only_cache, const std::vector<std::string>& excluded_paths,
		const MetadataSnapshot& metadata, ProgressCallback* progress);
	static bool AddFileFromCache(const std::string& path, std::time_t timestamp, std::unique_lock<std::recursive_mutex>& lock,
		const MetadataSnapshot& metadata);
	static bool ScanFile(std::string path, std::time_t timestamp, std::unique_lock<std::recursive_mutex>& lock,
		const MetadataSnapshot& metadata);

	static void LoadCache();
	static bool LoadEntriesFromCache(std::FILE* stream);
	static bool OpenCacheForWriting();
	static bool WriteEntryToCache(const GameList::Entry* entry);
	static void CloseCacheFileStream();
	static void DeleteCacheFile();
	static void RewriteCacheFile();

	static std::string GetPlayedTimeFile();
	static bool ParsePlayedTimeLine(const char* line, std::string& serial, PlayedTimeEntry& entry);
	static std::string MakePlayedTimeLine(const std::string& serial, const PlayedTimeEntry& entry);
	[[nodiscard]] static std::optional<PlayedTimeMap> LoadPlayedTimeMap(const std::string& path);
	struct PlayedTimeUpdate
	{
		const std::string& path;
		const std::string& serial;
		const std::time_t last_time;
		const std::time_t add_time;
	};

	struct PlayedTimeRecord
	{
		const PlayedTimeEntry entry;
		const s64 position;
	};

	[[nodiscard]] static FileSystem::ManagedCFilePtr OpenExistingPlayedTimeFile(const std::string& path);
	[[nodiscard]] static FileSystem::ManagedCFilePtr OpenPlayedTimeFileForUpdate(const std::string& path);
	[[nodiscard]] static std::optional<PlayedTimeEntry> UpdatePlayedTimeStream(std::FILE& stream, const PlayedTimeUpdate& update);
	[[nodiscard]] static std::optional<PlayedTimeEntry> UpdatePlayedTimeFile(const PlayedTimeUpdate& update);
	[[nodiscard]] static std::optional<PlayedTimeEntry> ApplyPlayedTimeUpdate(const PlayedTimeUpdate& update);

	static std::string GetCustomPropertiesFile();
	[[nodiscard]] static INISettingsInterface::LoadStatus LoadCustomPropertiesForUpdate(INISettingsInterface& properties);


	[[nodiscard]] static MetadataSnapshotStatus LoadMetadataSnapshot(MetadataSnapshot& metadata, const ProgressCallback* progress = nullptr);
	static EntryDefaults LoadEntryDefaults(const Entry& entry);
	static void SetEntryDefaults(Entry& entry, const EntryDefaults& defaults);
	static void ApplySnapshotMetadata(EntryRecord& record, const MetadataSnapshot& metadata);
	static void ApplyCompletedMetadata(EntryRecord& record);
	static void PublishEntry(EntryRecord record);
	static void CommitCustomAttributes(const std::string& key, CompletedCustomAttributes changes);
	static void SaveCustomTitle(const CustomTitleChange& change);
	static std::vector<Entry> CopyCoverEntries();
	static std::optional<Entry> CopyCoverEntry(const std::string& path);
	static void CommitPlayedTime(const std::string& serial, const PlayedTimeEntry& value);

	static std::string EncodeIniKey(const std::string_view& input);
} // namespace GameList

static std::vector<GameList::EntryRecord> s_entries;
static std::map<std::string, GameList::CompletedCustomAttributes, GameList::CustomKeyLess> s_completed_custom_attributes;
static GameList::PlayedTimeMap s_completed_played_time;
static std::recursive_mutex s_mutex;
static GameList::CacheMap s_cache_map;
static std::FILE* s_cache_write_stream = nullptr;

GameList::EntryDefaults GameList::LoadEntryDefaults(const Entry& entry)
{
	EntryDefaults defaults{std::string(Path::GetFileTitle(entry.path)), {}, {}, Region::Other};
	switch (entry.type)
	{
		case EntryType::ELF:
		{
			if (entry.serial.empty())
			{
				return defaults;
			}
			const GameDatabaseSchema::GameEntry* const db_entry = GameDatabase::findGame(entry.serial);
			if (!db_entry)
			{
				return defaults;
			}
			defaults.region = ParseDatabaseRegion(db_entry->region);
			return defaults;
		}
		case EntryType::PS1Disc:
		case EntryType::PS2Disc:
		{
			const GameDatabaseSchema::GameEntry* const db_entry = GameDatabase::findGame(entry.serial);
			if (!db_entry)
			{
				return defaults;
			}
			defaults.title = db_entry->name;
			defaults.title_sort = db_entry->name_sort;
			defaults.title_en = db_entry->name_en;
			defaults.region = ParseDatabaseRegion(db_entry->region);
			return defaults;
		}
		case EntryType::Invalid:
		case EntryType::Count:
		default:
		{
			return defaults;
		}
	}
}

void GameList::SetEntryDefaults(Entry& entry, const EntryDefaults& defaults)
{
	entry.title = defaults.title;
	entry.title_sort = defaults.title_sort;
	entry.title_en = defaults.title_en;
	entry.region = defaults.region;
}

void GameList::ApplySnapshotMetadata(EntryRecord& record, const MetadataSnapshot& metadata)
{
	Entry& entry = record.entry;
	const PlayedTimeMap::const_iterator played = metadata.played_time.find(entry.serial);
	entry.last_played_time = (played != metadata.played_time.end()) ? played->second.last_played_time : 0;
	entry.total_played_time = (played != metadata.played_time.end()) ? played->second.total_played_time : 0;
	std::optional<std::string> title = metadata.custom_attributes.GetOptionalStringValue(record.custom_key.c_str(), "Title");
	if (title)
	{
		entry.title = std::move(*title);
	}
	const std::optional<int> region = metadata.custom_attributes.GetOptionalIntValue(record.custom_key.c_str(), "Region");
	if (region && *region >= 0 && *region < static_cast<int>(Region::Count))
	{
		entry.region = static_cast<Region>(*region);
	}
	entry.is_favorite = metadata.custom_attributes.GetBoolValue(record.custom_key.c_str(), "Favorite", false);
}

void GameList::ApplyCompletedMetadata(EntryRecord& record)
{
	Entry& entry = record.entry;
	const std::map<std::string, CompletedCustomAttributes, CustomKeyLess>::const_iterator custom = s_completed_custom_attributes.find(record.custom_key);
	if (custom != s_completed_custom_attributes.end())
	{
		const CompletedCustomAttributes& values = custom->second;
		if (values.title)
		{
			entry.title = values.title->empty() ? record.defaults.title : *values.title;
		}
		if (values.region)
		{
			entry.region = (*values.region >= 0 && *values.region < static_cast<int>(Region::Count)) ?
			                   static_cast<Region>(*values.region) :
			                   record.defaults.region;
		}
		if (values.favorite)
		{
			entry.is_favorite = *values.favorite;
		}
	}
	const PlayedTimeMap::const_iterator played = s_completed_played_time.find(entry.serial);
	if (played != s_completed_played_time.end())
	{
		entry.last_played_time = played->second.last_played_time;
		entry.total_played_time = played->second.total_played_time;
	}
}

void GameList::PublishEntry(EntryRecord record)
{
	ApplyCompletedMetadata(record);
	const std::vector<EntryRecord>::iterator existing = std::find_if(s_entries.begin(), s_entries.end(),
		[&record](const EntryRecord& current) { return current.entry.path == record.entry.path; });
	if (existing != s_entries.end())
	{
		s_entries.erase(existing);
	}
	s_entries.push_back(std::move(record));
}

void GameList::CommitCustomAttributes(const std::string& key, CompletedCustomAttributes changes)
{
	const std::unique_lock<std::recursive_mutex> lock(s_mutex);
	CompletedCustomAttributes& current = s_completed_custom_attributes[key];
	if (changes.title)
	{
		current.title = std::move(changes.title);
	}
	if (changes.region)
	{
		current.region = changes.region;
	}
	if (changes.favorite)
	{
		current.favorite = changes.favorite;
	}
	const CustomKeyLess less;
	for (EntryRecord& record : s_entries)
	{
		if (less(record.custom_key, key) || less(key, record.custom_key))
		{
			continue;
		}
		ApplyCompletedMetadata(record);
	}
}

void GameList::CommitPlayedTime(const std::string& serial, const PlayedTimeEntry& value)
{
	const std::unique_lock<std::recursive_mutex> lock(s_mutex);
	s_completed_played_time.insert_or_assign(serial, value);
	for (EntryRecord& record : s_entries)
	{
		if (record.entry.serial != serial)
		{
			continue;
		}
		record.entry.last_played_time = value.last_played_time;
		record.entry.total_played_time = value.total_played_time;
	}
}

GameList::MetadataSnapshotStatus GameList::LoadMetadataSnapshot(MetadataSnapshot& metadata, const ProgressCallback* const progress)
{
	const MetadataTransaction transaction;
	switch (transaction.GetStatus())
	{
		case MetadataTransaction::Status::Acquired:
		{
			break;
		}
		case MetadataTransaction::Status::Reentrant:
		default:
		{
			Console.Error("Nested game-list metadata snapshot rejected.");
			return MetadataSnapshotStatus::Failed;
		}
	}
	if (progress && progress->IsCancelled())
	{
		return MetadataSnapshotStatus::Cancelled;
	}

	std::optional<PlayedTimeMap> played = LoadPlayedTimeMap(GetPlayedTimeFile());
	if (!played)
	{
		return MetadataSnapshotStatus::Failed;
	}
	switch (LoadCustomPropertiesForUpdate(metadata.custom_attributes))
	{
		case INISettingsInterface::LoadStatus::Loaded:
		case INISettingsInterface::LoadStatus::Missing:
		{
			break;
		}
		case INISettingsInterface::LoadStatus::Failed:
		default:
		{
			return MetadataSnapshotStatus::Failed;
		}
	}
	metadata.played_time = std::move(*played);
	return MetadataSnapshotStatus::Ready;
}

const char* GameList::EntryTypeToString(EntryType type, bool translate)
{
	static constexpr std::array<const char*, static_cast<int>(EntryType::Count)> names = {
		TRANSLATE_NOOP("GameList", "PS2 Disc"),
		TRANSLATE_NOOP("GameList", "PS1 Disc"),
		TRANSLATE_NOOP("GameList", "ELF"),
		TRANSLATE_NOOP("GameList", "Invalid"),
	};

	const char* name = names.at(static_cast<int>(type));
	if (translate)
	{
		name = TRANSLATE("GameList", name);
	}

	return name;
}

const char* GameList::RegionToString(Region region, bool translate)
{
	static constexpr std::array<const char*, static_cast<int>(Region::Count)> names = {
		TRANSLATE_NOOP("GameList", "NTSC-B"),
		TRANSLATE_NOOP("GameList", "NTSC-C"),
		TRANSLATE_NOOP("GameList", "NTSC-HK"),
		TRANSLATE_NOOP("GameList", "NTSC-J"),
		TRANSLATE_NOOP("GameList", "NTSC-K"),
		TRANSLATE_NOOP("GameList", "NTSC-T"),
		TRANSLATE_NOOP("GameList", "NTSC-U"),
		TRANSLATE_NOOP("GameList", "Other"),
		TRANSLATE_NOOP("GameList", "PAL-A"),
		TRANSLATE_NOOP("GameList", "PAL-AF"),
		TRANSLATE_NOOP("GameList", "PAL-AU"),
		TRANSLATE_NOOP("GameList", "PAL-BE"),
		TRANSLATE_NOOP("GameList", "PAL-E"),
		TRANSLATE_NOOP("GameList", "PAL-F"),
		TRANSLATE_NOOP("GameList", "PAL-FI"),
		TRANSLATE_NOOP("GameList", "PAL-G"),
		TRANSLATE_NOOP("GameList", "PAL-GR"),
		TRANSLATE_NOOP("GameList", "PAL-I"),
		TRANSLATE_NOOP("GameList", "PAL-IN"),
		TRANSLATE_NOOP("GameList", "PAL-M"),
		TRANSLATE_NOOP("GameList", "PAL-NL"),
		TRANSLATE_NOOP("GameList", "PAL-NO"),
		TRANSLATE_NOOP("GameList", "PAL-P"),
		TRANSLATE_NOOP("GameList", "PAL-PL"),
		TRANSLATE_NOOP("GameList", "PAL-R"),
		TRANSLATE_NOOP("GameList", "PAL-S"),
		TRANSLATE_NOOP("GameList", "PAL-SC"),
		TRANSLATE_NOOP("GameList", "PAL-SW"),
		TRANSLATE_NOOP("GameList", "PAL-SWI"),
		TRANSLATE_NOOP("GameList", "PAL-UK"),
	};

	const char* name = names.at(static_cast<int>(region));
	if (translate)
	{
		name = TRANSLATE("GameList", name);
	}

	return name;
}

const char* GameList::RegionToFlagFilename(Region region)
{
	static constexpr std::array<const char*, static_cast<int>(Region::Count)> flag_names = {
		"br", // NTSC-B
		"cn", // NTSC-C
		"hk", // NTSC-HK
		"jp", // NTSC-J
		"kr", // NTSC-K
		"tw", // NTSC-T
		"us", // NTSC-U
		"Other", // Other
		"au", // PAL-A
		"za", // PAL-AF
		"at", // PAL-AU
		"be", // PAL-BE
		"eu", // PAL-E
		"fr", // PAL-F
		"fi", // PAL-FI
		"de", // PAL-G
		"gr", // PAL-GR
		"it", // PAL-I
		"in", // PAL-IN
		"eu", // PAL-M
		"nl", // PAL-NL
		"no", // PAL-NO
		"pt", // PAL-P
		"pl", // PAL-PL
		"ru", // PAL-R
		"es", // PAL-S
		"scn", // PAL-SC
		"se", // PAL-SW
		"ch", // PAL-SWI
		"gb", // PAL-UK
	};

	return flag_names.at(static_cast<int>(region));
}

const char* GameList::EntryCompatibilityRatingToString(CompatibilityRating rating, bool translate)
{
	const char* name = TRANSLATE_NOOP("GameList", "Unknown");
	switch (rating)
	{
		case CompatibilityRating::Unknown:
		{
			break;
		}
		case CompatibilityRating::Nothing:
		{
			name = TRANSLATE_NOOP("GameList", "Nothing");
			break;
		}
		case CompatibilityRating::Intro:
		{
			name = TRANSLATE_NOOP("GameList", "Intro");
			break;
		}
		case CompatibilityRating::Menu:
		{
			name = TRANSLATE_NOOP("GameList", "Menu");
			break;
		}
		case CompatibilityRating::InGame:
		{
			name = TRANSLATE_NOOP("GameList", "In-Game");
			break;
		}
		case CompatibilityRating::Playable:
		{
			name = TRANSLATE_NOOP("GameList", "Playable");
			break;
		}
		case CompatibilityRating::Perfect:
		{
			name = TRANSLATE_NOOP("GameList", "Perfect");
			break;
		}
		default:
		{
			return "";
		}
	}

	if (translate)
	{
		name = TRANSLATE("GameList", name);
	}

	return name;
}

bool GameList::IsScannableFilename(const std::string_view path)
{
	return VMManager::IsDiscFileName(path) || VMManager::IsElfFileName(path);
}

void GameList::FillBootParametersForEntry(VMBootParameters* params, const Entry* entry)
{
	switch (entry->type)
	{
		case GameList::EntryType::PS1Disc:
		case GameList::EntryType::PS2Disc:
		{
			params->filename = entry->path;
			params->source_type = CDVD_SourceType::Iso;
			params->elf_override.clear();
			break;
		}
		case GameList::EntryType::ELF:
		{
			params->filename = VMManager::GetDiscOverrideFromGameSettings(entry->path);
			params->source_type = params->filename.empty() ? CDVD_SourceType::NoDisc : CDVD_SourceType::Iso;
			params->elf_override = entry->path;
			break;
		}
		default:
		{
			params->filename.clear();
			params->source_type = CDVD_SourceType::NoDisc;
			params->elf_override.clear();
			break;
		}
	}
}

bool GameList::GetIsoSerialAndCRC(const std::string& path, s32* disc_type, std::string* serial, u32* crc)
{
	Error error;

	// This isn't great, we really want to make it all thread-local...
	CDVD = &CDVDapi_Iso;
	if (!CDVD->open(path, &error))
	{
		Console.Error(fmt::format("(GameList::GetIsoSerialAndCRC) CDVD open of '{}' failed: {}", path, error.GetDescription()));
		return false;
	}

	// TODO: we could include the version in the game list?
	*disc_type = DoCDVDdetectDiskType();
	cdvdGetDiscInfo(serial, nullptr, nullptr, nullptr, crc, nullptr);
	DoCDVDclose();
	return true;
}

bool GameList::GetElfListEntry(const std::string& path, GameList::Entry* entry)
{
	ElfObject eo;
	if (!eo.OpenFile(path, false, nullptr))
	{
		Console.Error("Failed to parse ELF '%s'", path.c_str());
		return false;
	}

	entry->path = path;
	entry->serial.clear();
	entry->title = Path::GetFileTitle(path);
	entry->region = Region::Other;
	entry->type = EntryType::ELF;
	entry->compatibility_rating = CompatibilityRating::Unknown;
	entry->crc = eo.GetCRC();
	entry->total_size = eo.GetSize();

	const std::string disc_path(VMManager::GetDiscOverrideFromGameSettings(path));
	if (!disc_path.empty())
	{
		s32 disc_type;
		u32 disc_crc;
		if (GetIsoSerialAndCRC(disc_path, &disc_type, &entry->serial, &disc_crc))
		{
			// use serial/region/compat info from the db
			if (const GameDatabaseSchema::GameEntry* db_entry = GameDatabase::findGame(entry->serial))
			{
				entry->compatibility_rating = db_entry->compat;
				entry->region = ParseDatabaseRegion(db_entry->region);
			}
		}
	}

	return true;
}

GameList::Region GameList::ParseDatabaseRegion(const std::string_view db_region)
{
	// clang-format off
						////// NTSC //////
						//////////////////
	if (db_region.starts_with("NTSC-B"))
	{
		return Region::NTSC_B;
	}
	else if (db_region.starts_with("NTSC-C"))
	{
		return Region::NTSC_C;
	}
	else if (db_region.starts_with("NTSC-HK"))
	{
		return Region::NTSC_HK;
	}
	else if (db_region.starts_with("NTSC-J"))
	{
		return Region::NTSC_J;
	}
	else if (db_region.starts_with("NTSC-K"))
	{
		return Region::NTSC_K;
	}
	else if (db_region.starts_with("NTSC-T"))
	{
		return Region::NTSC_T;
	}
	else if (db_region.starts_with("NTSC-U"))
	{
		return Region::NTSC_U;
	}
						////// PAL //////
						//////////////////
	else if (db_region.starts_with("PAL-AF"))
	{
		return Region::PAL_AF;
	}
	else if (db_region.starts_with("PAL-AU"))
	{
		return Region::PAL_AU;
	}
	else if (db_region.starts_with("PAL-A"))
	{
		return Region::PAL_A;
	}
	else if (db_region.starts_with("PAL-BE"))
	{
		return Region::PAL_BE;
	}
	else if (db_region.starts_with("PAL-E"))
	{
		return Region::PAL_E;
	}
	else if (db_region.starts_with("PAL-FI"))
	{
		return Region::PAL_FI;
	}
	else if (db_region.starts_with("PAL-F"))
	{
		return Region::PAL_F;
	}
	else if (db_region.starts_with("PAL-GR"))
	{
		return Region::PAL_GR;
	}
	else if (db_region.starts_with("PAL-G"))
	{
		return Region::PAL_G;
	}
	else if (db_region.starts_with("PAL-IN"))
	{
		return Region::PAL_IN;
	}
	else if (db_region.starts_with("PAL-I"))
	{
		return Region::PAL_I;
	}
	else if (db_region.starts_with("PAL-M"))
	{
		return Region::PAL_M;
	}
	else if (db_region.starts_with("PAL-NL"))
	{
		return Region::PAL_NL;
	}
	else if (db_region.starts_with("PAL-NO"))
	{
		return Region::PAL_NO;
	}
	else if (db_region.starts_with("PAL-PL"))
	{
		return Region::PAL_PL;
	}
	else if (db_region.starts_with("PAL-P"))
	{
		return Region::PAL_P;
	}
	else if (db_region.starts_with("PAL-R"))
	{
		return Region::PAL_R;
	}
	else if (db_region.starts_with("PAL-SC"))
	{
		return Region::PAL_SC;
	}
	else if (db_region.starts_with("PAL-SWI"))
	{
		return Region::PAL_SWI;
	}
	else if (db_region.starts_with("PAL-SW"))
	{
		return Region::PAL_SW;
	}
	else if (db_region.starts_with("PAL-S"))
	{
		return Region::PAL_S;
	}
	else if (db_region.starts_with("PAL-UK"))
	{
		return Region::PAL_UK;
	}
	else
	{
		return Region::Other;
	}
	// clang-format on
}

bool GameList::GetIsoListEntry(const std::string& path, GameList::Entry* entry)
{
	FILESYSTEM_STAT_DATA sd;
	if (!FileSystem::StatFile(path.c_str(), &sd))
	{
		return false;
	}

	s32 disc_type;
	if (!GetIsoSerialAndCRC(path, &disc_type, &entry->serial, &entry->crc))
	{
		return false;
	}

	switch (disc_type)
	{
		case CDVD_TYPE_PSCD:
		case CDVD_TYPE_PSCDDA:
		{
			entry->type = EntryType::PS1Disc;
			break;
		}

		case CDVD_TYPE_PS2CD:
		case CDVD_TYPE_PS2CDDA:
		case CDVD_TYPE_PS2DVD:
		{
			entry->type = EntryType::PS2Disc;
			break;
		}

		case CDVD_TYPE_ILLEGAL:
		default:
		{
			// Create empty invalid entry, so we don't repeatedly scan it every time.
			entry->type = EntryType::Invalid;
			entry->path = path;
			entry->total_size = 0;
			entry->compatibility_rating = CompatibilityRating::Unknown;
			entry->title.clear();
			entry->region = Region::Other;
			return true;
		}
	}

	entry->path = path;
	entry->total_size = sd.Size;
	entry->compatibility_rating = CompatibilityRating::Unknown;

	if (const GameDatabaseSchema::GameEntry* db_entry = GameDatabase::findGame(entry->serial))
	{
		entry->title = db_entry->name;
		entry->title_sort = db_entry->name_sort;
		entry->title_en = db_entry->name_en;
		entry->compatibility_rating = db_entry->compat;
		entry->region = ParseDatabaseRegion(db_entry->region);
	}
	else
	{
		entry->title = Path::GetFileTitle(path);
		entry->region = Region::Other;
	}

	return true;
}

bool GameList::PopulateEntryFromPath(const std::string& path, GameList::Entry* entry)
{
	if (VMManager::IsElfFileName(path.c_str()))
	{
		return GetElfListEntry(path, entry);
	}
	else
	{
		return GetIsoListEntry(path, entry);
	}
}

bool GameList::GetGameListEntryFromCache(const std::string& path, GameList::Entry* entry)
{
	const CacheMap::iterator iter = s_cache_map.find(path);
	if (iter == s_cache_map.end())
	{
		return false;
	}

	*entry = std::move(iter->second);
	s_cache_map.erase(iter);
	return true;
}

static bool ReadString(std::FILE* stream, std::string* dest)
{
	u32 size;
	if (std::fread(&size, sizeof(size), 1, stream) != 1)
	{
		return false;
	}

	dest->resize(size);
	if (size > 0 && std::fread(dest->data(), size, 1, stream) != 1)
	{
		return false;
	}

	return true;
}

static bool ReadU8(std::FILE* stream, u8* dest)
{
	return std::fread(dest, sizeof(u8), 1, stream) > 0;
}

static bool ReadU32(std::FILE* stream, u32* dest)
{
	return std::fread(dest, sizeof(u32), 1, stream) > 0;
}

static bool ReadU64(std::FILE* stream, u64* dest)
{
	return std::fread(dest, sizeof(u64), 1, stream) > 0;
}

static bool WriteString(std::FILE* stream, const std::string& str)
{
	const u32 size = static_cast<u32>(str.size());
	return (std::fwrite(&size, sizeof(size), 1, stream) > 0 && (size == 0 || std::fwrite(str.data(), size, 1, stream) > 0));
}

static bool WriteU8(std::FILE* stream, u8 dest)
{
	return std::fwrite(&dest, sizeof(u8), 1, stream) > 0;
}

static bool WriteU32(std::FILE* stream, u32 dest)
{
	return std::fwrite(&dest, sizeof(u32), 1, stream) > 0;
}

static bool WriteU64(std::FILE* stream, u64 dest)
{
	return std::fwrite(&dest, sizeof(u64), 1, stream) > 0;
}

bool GameList::LoadEntriesFromCache(std::FILE* stream)
{
	u32 file_signature = 0;
	if (!ReadU32(stream, &file_signature))
	{
		Console.Warning("Game list cache is corrupted");
		return false;
	}

	u32 file_version = 0;
	if (!ReadU32(stream, &file_version))
	{
		Console.Warning("Game list cache is corrupted");
		return false;
	}
	if (file_signature != GAME_LIST_CACHE_SIGNATURE)
	{
		Console.Warning("Game list cache is corrupted");
		return false;
	}
	if (file_version != GAME_LIST_CACHE_VERSION)
	{
		Console.Warning("Game list cache is corrupted");
		return false;
	}

	const s64 start_pos = FileSystem::FTell64(stream);
	if (start_pos < 0)
	{
		Console.Warning("Game list cache is corrupted");
		return false;
	}
	if (FileSystem::FSeek64(stream, 0, SEEK_END) != 0)
	{
		Console.Warning("Game list cache is corrupted");
		return false;
	}
	const s64 file_size = FileSystem::FTell64(stream);
	if (file_size < 0)
	{
		Console.Warning("Game list cache is corrupted");
		return false;
	}
	if (FileSystem::FSeek64(stream, start_pos, SEEK_SET) != 0)
	{
		Console.Warning("Game list cache is corrupted");
		return false;
	}

	while (FileSystem::FTell64(stream) != file_size)
	{
		std::string path;
		GameList::Entry ge;

		u8 type;
		u8 region;
		u8 compatibility_rating;
		u64 last_modified_time;

		if (!ReadString(stream, &path) || !ReadString(stream, &ge.serial) || !ReadString(stream, &ge.title) || !ReadString(stream, &ge.title_sort) ||
			!ReadString(stream, &ge.title_en) || !ReadU8(stream, &type) || !ReadU8(stream, &region) || !ReadU64(stream, &ge.total_size) ||
			!ReadU64(stream, &last_modified_time) || !ReadU32(stream, &ge.crc) || !ReadU8(stream, &compatibility_rating) ||
			region >= static_cast<u8>(Region::Count) || type >= static_cast<u8>(EntryType::Count) ||
			compatibility_rating > static_cast<u8>(CompatibilityRating::Perfect))
		{
			Console.Warning("Game list cache entry is corrupted");
			return false;
		}

		ge.path = path;
		ge.region = static_cast<Region>(region);
		ge.type = static_cast<EntryType>(type);
		ge.compatibility_rating = static_cast<CompatibilityRating>(compatibility_rating);
		ge.last_modified_time = static_cast<std::time_t>(last_modified_time);

		const CacheMap::iterator iter = s_cache_map.find(ge.path);
		if (iter != s_cache_map.end())
		{
			iter->second = std::move(ge);
		}
		else
		{
			s_cache_map.emplace(std::move(path), std::move(ge));
		}
	}

	return true;
}

static std::string GetCacheFilename()
{
	return Path::Combine(EmuFolders::Cache, "gamelist.cache");
}

void GameList::LoadCache()
{
	const std::string cache_filename(GetCacheFilename());
	FileSystem::ManagedCFilePtr stream = FileSystem::OpenManagedCFile(cache_filename.c_str(), "rb");
	if (!stream)
	{
		return;
	}

	if (!LoadEntriesFromCache(stream.get()))
	{
		Console.Warning("Deleting corrupted cache file '%s'", cache_filename.c_str());
		stream.reset();
		s_cache_map.clear();
		DeleteCacheFile();
		return;
	}
}

bool GameList::OpenCacheForWriting()
{
	const std::string cache_filename(GetCacheFilename());
	if (cache_filename.empty())
	{
		return false;
	}

	pxAssert(!s_cache_write_stream);
	s_cache_write_stream = FileSystem::OpenCFile(cache_filename.c_str(), "r+b");
	if (s_cache_write_stream)
	{
		// check the header
		u32 signature, version;
		if (ReadU32(s_cache_write_stream, &signature) && signature == GAME_LIST_CACHE_SIGNATURE &&
			ReadU32(s_cache_write_stream, &version) && version == GAME_LIST_CACHE_VERSION &&
			FileSystem::FSeek64(s_cache_write_stream, 0, SEEK_END) == 0)
		{
			return true;
		}

		std::fclose(s_cache_write_stream);
	}

	Console.WriteLn("Creating new game list cache file: '%s'", cache_filename.c_str());

	s_cache_write_stream = FileSystem::OpenCFile(cache_filename.c_str(), "w+b");
	if (!s_cache_write_stream)
	{
		return false;
	}


	// new cache file, write header
	if (!WriteU32(s_cache_write_stream, GAME_LIST_CACHE_SIGNATURE) || !WriteU32(s_cache_write_stream, GAME_LIST_CACHE_VERSION))
	{
		Console.Error("Failed to write game list cache header");
		std::fclose(s_cache_write_stream);
		s_cache_write_stream = nullptr;
		FileSystem::DeleteFilePath(cache_filename.c_str());
		return false;
	}

	return true;
}

bool GameList::WriteEntryToCache(const Entry* entry)
{
	bool result = true;
	result &= WriteString(s_cache_write_stream, entry->path);
	result &= WriteString(s_cache_write_stream, entry->serial);
	result &= WriteString(s_cache_write_stream, entry->title);
	result &= WriteString(s_cache_write_stream, entry->title_sort);
	result &= WriteString(s_cache_write_stream, entry->title_en);
	result &= WriteU8(s_cache_write_stream, static_cast<u8>(entry->type));
	result &= WriteU8(s_cache_write_stream, static_cast<u8>(entry->region));
	result &= WriteU64(s_cache_write_stream, entry->total_size);
	result &= WriteU64(s_cache_write_stream, static_cast<u64>(entry->last_modified_time));
	result &= WriteU32(s_cache_write_stream, entry->crc);
	result &= WriteU8(s_cache_write_stream, static_cast<u8>(entry->compatibility_rating));

	// flush after each entry, that way we don't end up with a corrupted file if we crash scanning.
	if (result)
	{
		result = (std::fflush(s_cache_write_stream) == 0);
	}

	return result;
}

void GameList::CloseCacheFileStream()
{
	if (!s_cache_write_stream)
	{
		return;
	}

	std::FILE* const stream = std::exchange(s_cache_write_stream, nullptr);
	if (std::fclose(stream) != 0)
	{
		Console.Warning("Failed to close game list cache stream.");
	}
}

void GameList::DeleteCacheFile()
{
	pxAssert(!s_cache_write_stream);

	const std::string cache_filename(GetCacheFilename());
	if (cache_filename.empty() || !FileSystem::FileExists(cache_filename.c_str()))
	{
		return;
	}

	if (FileSystem::DeleteFilePath(cache_filename.c_str()))
	{
		Console.WriteLn("Deleted game list cache '%s'", cache_filename.c_str());
	}
	else
	{
		Console.Warning("Failed to delete game list cache '%s'", cache_filename.c_str());
	}
}

void GameList::RewriteCacheFile()
{
	std::vector<Entry> snapshot;
	{
		const std::unique_lock<std::recursive_mutex> lock(s_mutex);
		snapshot.reserve(s_entries.size());
		for (const EntryRecord& record : s_entries)
		{
			snapshot.push_back(record.entry);
			SetEntryDefaults(snapshot.back(), record.defaults);
		}
	}

	CloseCacheFileStream();
	DeleteCacheFile();
	if (!OpenCacheForWriting())
	{
		Console.Warning("Failed to open game list cache for rewriting.");
		return;
	}
	const ScopedGuard<void (*)()> close_cache = &CloseCacheFileStream;
	for (const Entry& entry : snapshot)
	{
		if (!WriteEntryToCache(&entry))
		{
			Console.Warning("Failed to rewrite game list cache entry '%s'.", entry.path.c_str());
			return;
		}
	}
}

static bool IsPathExcluded(const std::vector<std::string>& excluded_paths, const std::string& path)
{
	return std::find_if(excluded_paths.begin(), excluded_paths.end(), [&path](const std::string& entry) { return !entry.empty() && path.starts_with(entry); }) != excluded_paths.end();
}

void GameList::ScanDirectory(const char* path, bool recursive, bool only_cache, const std::vector<std::string>& excluded_paths,
	const MetadataSnapshot& metadata, ProgressCallback* progress)
{
	Console.WriteLn("Scanning %s%s", path, recursive ? " (recursively)" : "");

	progress->PushState();

	if (recursive)
	{
		progress->SetStatusText(
			fmt::format(TRANSLATE_FS("GameList", "Scanning directory {} (recursively)..."), path).c_str());
	}
	else
	{
		progress->SetStatusText(
			fmt::format(TRANSLATE_FS("GameList", "Scanning directory {}..."), path).c_str());
	}

	FileSystem::FindResultsArray files;
	FileSystem::FindFiles(path, "*",
		recursive ? (static_cast<u32>(FILESYSTEM_FIND_FILES) | static_cast<u32>(FILESYSTEM_FIND_HIDDEN_FILES) | static_cast<u32>(FILESYSTEM_FIND_RECURSIVE)) :
					(static_cast<u32>(FILESYSTEM_FIND_FILES) | static_cast<u32>(FILESYSTEM_FIND_HIDDEN_FILES)),
		&files, progress);

	u32 files_scanned = 0;
	progress->SetProgressRange(static_cast<u32>(files.size()));
	progress->SetProgressValue(0);

	for (FILESYSTEM_FIND_DATA& ffd : files)
	{
		files_scanned++;

		if (progress->IsCancelled() || !GameList::IsScannableFilename(ffd.FileName) || IsPathExcluded(excluded_paths, ffd.FileName))
		{
			continue;
		}

		std::unique_lock<std::recursive_mutex> lock(s_mutex);
		if (GetEntryForPath(ffd.FileName.c_str()) ||
			AddFileFromCache(ffd.FileName, ffd.ModificationTime, lock, metadata) || only_cache)
		{
			continue;
		}

		const std::string_view filename = Path::GetFileName(ffd.FileName);
		progress->SetStatusText(fmt::format(TRANSLATE_FS("GameList", "Scanning {}..."), filename.data()).c_str());
		ScanFile(std::move(ffd.FileName), ffd.ModificationTime, lock, metadata);
		progress->SetProgressValue(files_scanned);
	}

	progress->SetProgressValue(files_scanned);
	progress->PopState();
}

bool GameList::AddFileFromCache(const std::string& path, std::time_t timestamp, std::unique_lock<std::recursive_mutex>& lock,
	const MetadataSnapshot& metadata)
{
	Entry entry;
	if (!GetGameListEntryFromCache(path, &entry) || entry.last_modified_time != timestamp)
	{
		return false;
	}
	switch (entry.type)
	{
		case EntryType::Invalid:
		{
			return true;
		}
		default:
		{
			break;
		}
	}

	lock.unlock();
	EntryDefaults defaults = LoadEntryDefaults(entry);
	SetEntryDefaults(entry, defaults);
	std::string key = EncodeIniKey(entry.path);
	EntryRecord record{std::move(entry), std::move(defaults), std::move(key)};
	ApplySnapshotMetadata(record, metadata);
	lock.lock();
	PublishEntry(std::move(record));
	return true;
}

bool GameList::ScanFile(std::string path, std::time_t timestamp, std::unique_lock<std::recursive_mutex>& lock,
	const MetadataSnapshot& metadata)
{
	const std::string scan_path(std::move(path));
	lock.unlock();
	DevCon.WriteLn("Scanning '%s'...", scan_path.c_str());

	Entry entry;
	if (!PopulateEntryFromPath(scan_path, &entry))
	{
		return false;
	}
	entry.last_modified_time = timestamp;
	if (s_cache_write_stream || OpenCacheForWriting())
	{
		if (!WriteEntryToCache(&entry))
		{
			Console.Warning("Failed to write entry '%s' to cache", entry.path.c_str());
		}
	}

	switch (entry.type)
	{
		case EntryType::Invalid:
		{
			lock.lock();
			return true;
		}
		default:
		{
			break;
		}
	}

	EntryDefaults defaults{entry.title, entry.title_sort, entry.title_en, entry.region};
	std::string key = EncodeIniKey(entry.path);
	EntryRecord record{std::move(entry), std::move(defaults), std::move(key)};
	ApplySnapshotMetadata(record, metadata);
	lock.lock();
	PublishEntry(std::move(record));
	return true;
}

std::unique_lock<std::recursive_mutex> GameList::GetLock()
{
	return std::unique_lock<std::recursive_mutex>(s_mutex);
}

const GameList::Entry* GameList::GetEntryByIndex(u32 index)
{
	return (index < s_entries.size()) ? &s_entries[index].entry : nullptr;
}

const GameList::Entry* GameList::GetEntryForPath(const char* path)
{
	const size_t path_length = std::strlen(path);
	for (const EntryRecord& record : s_entries)
	{
		const Entry& entry = record.entry;
		if (entry.path.size() == path_length && StringUtil::Strcasecmp(entry.path.c_str(), path) == 0)
		{
			return &entry;
		}
	}

	return nullptr;
}

const GameList::Entry* GameList::GetEntryByCRC(u32 crc)
{
	for (const EntryRecord& record : s_entries)
	{
		const Entry& entry = record.entry;
		if (entry.crc == crc)
		{
			return &entry;
		}
	}

	return nullptr;
}

const GameList::Entry* GameList::GetEntryBySerialAndCRC(const std::string_view serial, u32 crc)
{
	for (const EntryRecord& record : s_entries)
	{
		const Entry& entry = record.entry;
		if (entry.crc == crc && StringUtil::compareNoCase(entry.serial, serial))
		{
			return &entry;
		}
	}

	return nullptr;
}

u32 GameList::GetEntryCount()
{
	return static_cast<u32>(s_entries.size());
}

void GameList::Refresh(bool invalidate_cache, bool only_cache, ProgressCallback* progress /* = nullptr */)
{
	if (!progress)
	{
		progress = ProgressCallback::NullProgressCallback;
	}

	Error cdvd_lock_error;
	if (!cdvdLock(&cdvd_lock_error))
	{
		progress->DisplayError(cdvd_lock_error.GetDescription().c_str());
		return;
	}

	const ScopedGuard<void (*)()> unlock_cdvd = &cdvdUnlock;

	const ScopedGuard cleanup_cache([]() {
		CloseCacheFileStream();
		s_cache_map.clear();
	});
	MetadataSnapshot metadata(GetCustomPropertiesFile());
	switch (LoadMetadataSnapshot(metadata, progress))
	{
		case MetadataSnapshotStatus::Ready:
		{
			break;
		}
		case MetadataSnapshotStatus::Failed:
		case MetadataSnapshotStatus::Cancelled:
		default:
		{
			return;
		}
	}


	if (invalidate_cache)
	{
		DeleteCacheFile();
	}
	else
	{
		LoadCache();
	}

	// don't delete the old entries, since the frontend might still access them
	std::vector<EntryRecord> old_entries;
	{
		const std::unique_lock<std::recursive_mutex> lock(s_mutex);
		old_entries.swap(s_entries);
	}

	const std::vector<std::string> excluded_paths(Host::GetBaseStringListSetting("GameList", "ExcludedPaths"));
	const std::vector<std::string> dirs(Host::GetBaseStringListSetting("GameList", "Paths"));
	const std::vector<std::string> recursive_dirs(Host::GetBaseStringListSetting("GameList", "RecursivePaths"));

	if (!dirs.empty() || !recursive_dirs.empty())
	{
		progress->SetProgressRange(static_cast<u32>(dirs.size() + recursive_dirs.size()));
		progress->SetProgressValue(0);

		// we manually count it here, because otherwise pop state updates it itself
		int directory_counter = 0;
		for (const std::string& dir : dirs)
		{
			if (progress->IsCancelled())
			{
				break;
			}

			ScanDirectory(dir.c_str(), false, only_cache, excluded_paths, metadata, progress);
			progress->SetProgressValue(++directory_counter);
		}
		for (const std::string& dir : recursive_dirs)
		{
			if (progress->IsCancelled())
			{
				break;
			}

			ScanDirectory(dir.c_str(), true, only_cache, excluded_paths, metadata, progress);
			progress->SetProgressValue(++directory_counter);
		}
	}
}

bool GameList::RescanPath(const std::string& path)
{
	const std::string& scan_path = path;
	FILESYSTEM_STAT_DATA sd;
	if (!FileSystem::StatFile(scan_path.c_str(), &sd))
	{
		return false;
	}
	const std::vector<std::string> excluded_paths(Host::GetBaseStringListSetting("GameList", "ExcludedPaths"));
	if (IsPathExcluded(excluded_paths, scan_path))
	{
		return false;
	}

	Error cdvd_lock_error;
	if (!cdvdLock(&cdvd_lock_error))
	{
		return false;
	}
	const ScopedGuard<void (*)()> unlock_cdvd = &cdvdUnlock;
	MetadataSnapshot metadata(GetCustomPropertiesFile());
	switch (LoadMetadataSnapshot(metadata))
	{
		case MetadataSnapshotStatus::Ready:
		{
			break;
		}
		case MetadataSnapshotStatus::Failed:
		case MetadataSnapshotStatus::Cancelled:
		default:
		{
			return false;
		}
	}

	std::unique_lock<std::recursive_mutex> lock(s_mutex);
	if (!ScanFile(scan_path, sd.ModificationTime, lock, metadata))
	{
		return false;
	}
	lock.unlock();
	RewriteCacheFile();
	return true;
}

bool GameList::GetSerialAndCRCForFilename(const char* filename, std::string* serial, u32* crc)
{
	if (const GameList::Entry* entry = GetEntryForPath(filename); entry)
	{
		*serial = entry->serial;
		*crc = entry->crc;
		return true;
	}

	// Just scan it.. hopefully it'll come back okay.
	GameList::Entry temp_entry;
	if (GameList::PopulateEntryFromPath(filename, &temp_entry))
	{
		*serial = std::move(temp_entry.serial);
		*crc = temp_entry.crc;
		return true;
	}

	return false;
}

std::string GameList::GetPlayedTimeFile()
{
	return Path::Combine(EmuFolders::Settings, "playtime.dat");
}

bool GameList::ParsePlayedTimeLine(const char* line, std::string& serial, PlayedTimeEntry& entry)
{
	const size_t len = std::strlen(line);
	if (len != (PLAYED_TIME_LINE_LENGTH + 1)) // \n
	{
		Console.Warning("(ParsePlayedTimeLine) Malformed line: '%s'", line);
		return false;
	}

	const std::string_view serial_tok(StringUtil::StripWhitespace(std::string_view(line, PLAYED_TIME_SERIAL_LENGTH)));
	const std::string_view total_played_time_tok(
		StringUtil::StripWhitespace(std::string_view(line + PLAYED_TIME_SERIAL_LENGTH + 1, PLAYED_TIME_LAST_TIME_LENGTH)));
	const std::string_view last_played_time_tok(StringUtil::StripWhitespace(
		std::string_view(line + PLAYED_TIME_SERIAL_LENGTH + 1 + PLAYED_TIME_LAST_TIME_LENGTH + 1, PLAYED_TIME_TOTAL_TIME_LENGTH)));

	const std::optional<u64> total_played_time(StringUtil::FromChars<u64>(total_played_time_tok));
	const std::optional<u64> last_played_time(StringUtil::FromChars<u64>(last_played_time_tok));
	if (serial_tok.empty() || !last_played_time.has_value() || !total_played_time.has_value())
	{
		Console.Warning("(ParsePlayedTimeLine) Malformed line: '%s'", line);
		return false;
	}

	serial = serial_tok;
	entry.last_played_time = static_cast<std::time_t>(last_played_time.value());
	entry.total_played_time = static_cast<std::time_t>(total_played_time.value());
	return true;
}

std::string GameList::MakePlayedTimeLine(const std::string& serial, const PlayedTimeEntry& entry)
{
	return fmt::format("{:<{}} {:<{}} {:<{}}\n", serial, static_cast<unsigned>(PLAYED_TIME_SERIAL_LENGTH), entry.total_played_time,
		static_cast<unsigned>(PLAYED_TIME_TOTAL_TIME_LENGTH), entry.last_played_time, static_cast<unsigned>(PLAYED_TIME_LAST_TIME_LENGTH));
}

std::optional<GameList::PlayedTimeMap> GameList::LoadPlayedTimeMap(const std::string& path)
{
	FileSystem::ManagedCFilePtr fp = OpenExistingPlayedTimeFile(path);
	if (!fp)
	{
		if (errno == ENOENT)
		{
			return PlayedTimeMap{};
		}
		Console.Error("Failed to open played time snapshot '%s'.", path.c_str());
		return std::nullopt;
	}
#ifndef _WIN32
	const int fd = fileno(fp.get());
	if (fd < 0)
	{
		Console.Error("Failed to get played-time snapshot descriptor for '%s'.", path.c_str());
		return std::nullopt;
	}
	if (lockf(fd, F_LOCK, 0) != 0)
	{
		Console.Error("Failed to lock played-time snapshot '%s'.", path.c_str());
		return std::nullopt;
	}
#endif

	PlayedTimeMap entries;
	char line[256];
	while (std::fgets(line, sizeof(line), fp.get()))
	{
		std::string serial;
		PlayedTimeEntry entry;
		if (!ParsePlayedTimeLine(line, serial, entry))
		{
			continue;
		}
		if (entries.find(serial) != entries.end())
		{
			Console.Warning("(LoadPlayedTimeMap) Duplicate entry: '%s'", serial.c_str());
			continue;
		}
		entries.emplace(std::move(serial), entry);
	}
	const bool read_failed = (std::ferror(fp.get()) != 0);
	const int close_result = std::fclose(fp.release());
	if (read_failed)
	{
		Console.Error("Failed to read played-time snapshot '%s'.", path.c_str());
		return std::nullopt;
	}
	if (close_result != 0)
	{
		Console.Error("Failed to close played-time snapshot '%s'.", path.c_str());
		return std::nullopt;
	}
	return entries;
}

FileSystem::ManagedCFilePtr GameList::OpenExistingPlayedTimeFile(const std::string& path)
{
	FileSystem::ManagedCFilePtr fp = FileSystem::OpenManagedCFile(path.c_str(), "r+b");
#ifdef _WIN32
	while (!fp && GetLastError() == ERROR_SHARING_VIOLATION)
	{
		Sleep(10);
		fp = FileSystem::OpenManagedCFile(path.c_str(), "r+b");
	}
#endif
	return fp;
}

FileSystem::ManagedCFilePtr GameList::OpenPlayedTimeFileForUpdate(const std::string& path)
{
	FileSystem::ManagedCFilePtr fp = OpenExistingPlayedTimeFile(path);
	if (fp)
	{
		return fp;
	}
	if (errno != ENOENT)
	{
		return fp;
	}

	fp = FileSystem::OpenManagedCFile(path.c_str(), "w+bx");
	if (fp)
	{
		return fp;
	}
	if (errno != EEXIST)
	{
		return fp;
	}

	return OpenExistingPlayedTimeFile(path);
}

std::optional<GameList::PlayedTimeEntry> GameList::UpdatePlayedTimeStream(std::FILE& stream, const PlayedTimeUpdate& update)
{
	const std::string& path = update.path;
	const std::string& serial = update.serial;
	const std::time_t last_time = update.last_time;
	const std::time_t add_time = update.add_time;
	const PlayedTimeEntry new_entry{last_time, add_time};
	std::optional<PlayedTimeRecord> match;

	for (;;)
	{
		char line[256];
		const s64 line_pos = FileSystem::FTell64(&stream);
		if (line_pos < 0)
		{
			Console.Error("Failed to get played-time position in '%s'.", path.c_str());
			return std::nullopt;
		}
		if (!std::fgets(line, sizeof(line), &stream))
		{
			if (std::ferror(&stream) != 0)
			{
				Console.Error("Failed to read played time from '%s'.", path.c_str());
				return std::nullopt;
			}
			break;
		}

		std::string line_serial;
		PlayedTimeEntry line_entry;
		if (!ParsePlayedTimeLine(line, line_serial, line_entry))
		{
			continue;
		}
		if (line_serial != serial)
		{
			continue;
		}

		match.emplace(PlayedTimeRecord{.entry = line_entry, .position = line_pos});
		break;
	}
	if (std::ferror(&stream) != 0)
	{
		Console.Error("Failed to read played time from '%s'.", path.c_str());
		return std::nullopt;
	}
	if (!match && last_time == 0)
	{
		return new_entry;
	}

	const PlayedTimeEntry updated = match ?
	                                    PlayedTimeEntry{(last_time != 0) ? last_time : 0, (last_time != 0) ? (match->entry.total_played_time + add_time) : 0} :
	                                    new_entry;
	const std::string new_line(MakePlayedTimeLine(serial, updated));
	const s64 write_position = match ? match->position : 0;
	const int seek_origin = match ? SEEK_SET : SEEK_END;
	if (FileSystem::FSeek64(&stream, write_position, seek_origin) != 0)
	{
		Console.Error("Failed to seek played time in '%s'.", path.c_str());
		return std::nullopt;
	}
	if (std::fwrite(new_line.data(), new_line.length(), 1, &stream) != 1)
	{
		Console.Error("Failed to write played time to '%s'.", path.c_str());
		return std::nullopt;
	}
	if (std::fflush(&stream) != 0)
	{
		Console.Error("Failed to flush played time to '%s'.", path.c_str());
		return std::nullopt;
	}
	if (std::ferror(&stream) != 0)
	{
		Console.Error("Played-time stream write failed for '%s'.", path.c_str());
		return std::nullopt;
	}

	return updated;
}

std::optional<GameList::PlayedTimeEntry> GameList::UpdatePlayedTimeFile(const PlayedTimeUpdate& update)
{
	const std::string& path = update.path;
	FileSystem::ManagedCFilePtr fp = OpenPlayedTimeFileForUpdate(path);
	if (!fp)
	{
		Console.Error("Failed to open '%s' for update.", path.c_str());
		return std::nullopt;
	}

#ifndef _WIN32
	const int fd = fileno(fp.get());
	if (fd < 0)
	{
		Console.Error("Failed to get played-time descriptor for '%s'.", path.c_str());
		return std::nullopt;
	}
	if (lockf(fd, F_LOCK, 0) != 0)
	{
		Console.Error("Failed to lock played time in '%s'.", path.c_str());
		return std::nullopt;
	}
#endif

	const std::optional<PlayedTimeEntry> result = UpdatePlayedTimeStream(*fp, update);
	if (std::fclose(fp.release()) != 0)
	{
		Console.Error("Failed to close played time in '%s'.", path.c_str());
		return std::nullopt;
	}
	return result;
}

std::optional<GameList::PlayedTimeEntry> GameList::ApplyPlayedTimeUpdate(const PlayedTimeUpdate& update)
{
	const MetadataTransaction transaction;
	switch (transaction.GetStatus())
	{
		case MetadataTransaction::Status::Acquired:
		{
			break;
		}
		case MetadataTransaction::Status::Reentrant:
		default:
		{
			Console.Error("Nested played-time update rejected.");
			return std::nullopt;
		}
	}
	const std::optional<PlayedTimeEntry> result = UpdatePlayedTimeFile(update);
	if (!result)
	{
		return std::nullopt;
	}
	CommitPlayedTime(update.serial, *result);
	return result;
}

void GameList::AddPlayedTimeForSerial(const std::string& serial, const std::time_t last_time, const std::time_t add_time)
{
	if (serial.empty())
	{
		return;
	}
	const std::optional<PlayedTimeEntry> result = ApplyPlayedTimeUpdate(
		{.path = GetPlayedTimeFile(), .serial = serial, .last_time = last_time, .add_time = add_time});
	if (!result)
	{
		return;
	}
	Console.WriteLn("Add %u seconds play time to %s -> now %u", static_cast<unsigned>(add_time), serial.c_str(),
		static_cast<unsigned>(result->total_played_time));
}

void GameList::ClearPlayedTimeForSerial(const std::string& serial)
{
	if (serial.empty())
	{
		return;
	}
	if (!ApplyPlayedTimeUpdate({.path = GetPlayedTimeFile(), .serial = serial, .last_time = 0, .add_time = 0}))
	{
		return;
	}
}

std::time_t GameList::GetCachedPlayedTimeForSerial(const std::string& serial)
{
	if (serial.empty())
	{
		return 0;
	}

	const std::unique_lock<std::recursive_mutex> lock(s_mutex);
	for (const EntryRecord& record : s_entries)
	{
		const Entry& entry = record.entry;
		if (entry.serial == serial)
		{
			return entry.total_played_time;
		}
	}

	return 0;
}

std::string GameList::FormatTimestamp(std::time_t timestamp)
{
	std::string ret;

	if (timestamp == 0)
	{
		ret = TRANSLATE_STR("GameList", "Never");
	}
	else
	{
		struct tm ctime = {};
		struct tm ttime = {};
		const std::time_t ctimestamp = std::time(nullptr);
#ifdef _MSC_VER
		localtime_s(&ctime, &ctimestamp);
		localtime_s(&ttime, &timestamp);
#else
		localtime_r(&ctimestamp, &ctime);
		localtime_r(&timestamp, &ttime);
#endif

		if (ctime.tm_year == ttime.tm_year && ctime.tm_yday == ttime.tm_yday)
		{
			ret = TRANSLATE_STR("GameList", "Today");
		}
		else if ((ctime.tm_year == ttime.tm_year && ctime.tm_yday == (ttime.tm_yday + 1)) ||
				 (ctime.tm_yday == 0 && (ctime.tm_year - 1) == ttime.tm_year))
		{
			ret = TRANSLATE_STR("GameList", "Yesterday");
		}
		else
		{
#ifdef _WIN32
			wchar_t buf[128];
			std::wcsftime(buf, std::size(buf), L"%x", &ttime);
			ret = StringUtil::WideStringToUTF8String(buf);
#else
			char buf[128];
			std::strftime(buf, std::size(buf), "%x", &ttime);
			ret.assign(buf);
#endif
		}
	}

	return ret;
}

std::string GameList::FormatTimespan(const std::time_t timespan, const bool long_format)
{
	const u32 hours = static_cast<u32>(timespan / 3600);
	const u32 minutes = static_cast<u32>((timespan % 3600) / 60);
	const u32 seconds = static_cast<u32>((timespan % 3600) % 60);

	std::string ret;
	if (!long_format)
	{
		if (hours >= 100)
		{
			ret = fmt::format(TRANSLATE_FS("GameList", "{}h {}m"), hours, minutes);
		}
		else if (hours > 0)
		{
			ret = fmt::format(TRANSLATE_FS("GameList", "{}h {}m {}s"), hours, minutes, seconds);
		}
		else if (minutes > 0)
		{
			ret = fmt::format(TRANSLATE_FS("GameList", "{}m {}s"), minutes, seconds);
		}
		else if (seconds > 0)
		{
			ret = fmt::format(TRANSLATE_FS("GameList", "{}s"), seconds);
		}
		else
		{
			ret = "None";
		}
	}
	else
	{
		if (hours > 0)
		{
			ret.assign(TRANSLATE_PLURAL_STR("GameList", "%n hours", "", hours));
		}
		else if (minutes > 0)
		{
			ret.assign(TRANSLATE_PLURAL_STR("GameList", "%n minutes", "", minutes));
		}
		else
		{
			ret.assign(TRANSLATE_PLURAL_STR("GameList", "%n seconds", "", seconds));
		}
	}

	return ret;
}

std::string GameList::GetCoverImagePathForEntry(const Entry* entry)
{
	static const char* extensions[] = {".jpg", ".jpeg", ".png", ".webp"};

	// TODO(Stenzek): Port to filesystem...

	std::string cover_path;
	for (const char* extension : extensions)
	{

		// Prioritize file title since users can change these (e.g. for modded games)
		const std::string_view file_title(Path::GetFileTitle(entry->path));
		if (!file_title.empty() && entry->title != file_title)
		{
			std::string cover_filename = fmt::format("{}{}", file_title, extension);
			Path::SanitizeFileName(&cover_filename);

			cover_path = Path::Combine(EmuFolders::Covers, cover_filename);
			if (FileSystem::FileExists(cover_path.c_str()))
			{
				return cover_path;
			}
		}

		// Lookup by serial (most specific)
		if (!entry->serial.empty())
		{
			const std::string cover_filename(entry->serial + extension);
			cover_path = Path::Combine(EmuFolders::Covers, cover_filename);
			if (FileSystem::FileExists(cover_path.c_str()))
			{
				return cover_path;
			}
		}

		// Last resort, check the game title
		if (!entry->title.empty())
		{
			std::string cover_filename = fmt::format("{}{}", entry->title, extension);
			Path::SanitizeFileName(&cover_filename);

			cover_path = Path::Combine(EmuFolders::Covers, cover_filename);
			if (FileSystem::FileExists(cover_path.c_str()))
			{
				return cover_path;
			}
		}
		// EN title too
		if (!entry->title_en.empty())
		{
			std::string cover_filename = fmt::format("{}{}", entry->title_en, extension);
			Path::SanitizeFileName(&cover_filename);

			cover_path = Path::Combine(EmuFolders::Covers, cover_filename);
			if (FileSystem::FileExists(cover_path.c_str()))
			{
				return cover_path;
			}
		}
	}

	cover_path.clear();
	return cover_path;
}

std::string GameList::GetNewCoverImagePathForEntry(const Entry* entry, const char* new_filename, bool use_serial)
{
	const std::string_view extension = Path::GetExtension(new_filename);
	if (extension.empty())
	{
		return {};
	}

	std::string existing_filename = GetCoverImagePathForEntry(entry);
	if (!existing_filename.empty())
	{
		const std::string_view existing_extension = Path::GetExtension(existing_filename);
		if (!existing_extension.empty() && existing_extension == extension)
		{
			return existing_filename;
		}
	}

	std::string cover_filename = fmt::format("{}.{}", use_serial ? entry->serial : entry->title, extension);
	Path::SanitizeFileName(&cover_filename);
	return Path::Combine(EmuFolders::Covers, cover_filename);
}

std::vector<GameList::Entry> GameList::CopyCoverEntries()
{
	std::vector<Entry> entries;
	const std::unique_lock<std::recursive_mutex> lock(s_mutex);
	entries.reserve(s_entries.size());
	for (const EntryRecord& record : s_entries)
	{
		entries.push_back(record.entry);
	}
	return entries;
}

std::optional<GameList::Entry> GameList::CopyCoverEntry(const std::string& path)
{
	const std::unique_lock<std::recursive_mutex> lock(s_mutex);
	const Entry* const entry = GetEntryForPath(path.c_str());
	if (!entry)
	{
		return std::nullopt;
	}
	return *entry;
}

bool GameList::DownloadCovers(const std::vector<std::string>& url_templates, const bool use_serial, ProgressCallback* progress,
	const std::function<void(const Entry*, std::string)> save_callback)
{
	if (!progress)
	{
		progress = ProgressCallback::NullProgressCallback;
	}

	bool has_title = false;
	bool has_file_title = false;
	bool has_serial = false;
	for (const std::string& url_template : url_templates)
	{
		if (!has_title && url_template.find("${title}") != std::string::npos)
		{
			has_title = true;
		}
		if (!has_file_title && url_template.find("${filetitle}") != std::string::npos)
		{
			has_file_title = true;
		}
		if (!has_serial && url_template.find("${serial}") != std::string::npos)
		{
			has_serial = true;
		}
	}
	if (!has_title && !has_file_title && !has_serial)
	{
		progress->DisplayError("URL template must contain at least one of ${title}, ${filetitle}, or ${serial}.");
		return false;
	}
	if (!FileSystem::CreateDirectoryPath(EmuFolders::Covers.c_str(), false))
	{
		progress->DisplayError(fmt::format("Failed to create covers directory: {}", EmuFolders::Covers).c_str());
		return false;
	}

	const std::vector<Entry> entries = CopyCoverEntries();
	std::vector<CoverDownloadRequest> download_urls;
	for (const Entry& entry : entries)
	{
		const CoverTransaction transaction;
		switch (transaction.GetStatus())
		{
			case CoverTransaction::Status::Acquired:
			{
				break;
			}
			case CoverTransaction::Status::Reentrant:
			default:
			{
				progress->DisplayError("Nested cover-store operation rejected.");
				return false;
			}
		}
		if (!GetCoverImagePathForEntry(&entry).empty())
		{
			continue;
		}
		for (const std::string& url_template : url_templates)
		{
			std::string url(url_template);
			if (has_title)
			{
				StringUtil::ReplaceAll(&url, StringUtil::StringReplacement{.search = "${title}", .replacement = Path::URLEncode(entry.title)});
			}
			if (has_file_title)
			{
				StringUtil::ReplaceAll(&url, StringUtil::StringReplacement{.search = "${filetitle}", .replacement = Path::URLEncode(Path::GetFileTitle(entry.path))});
			}
			if (has_serial)
			{
				StringUtil::ReplaceAll(&url, StringUtil::StringReplacement{.search = "${serial}", .replacement = Path::URLEncode(entry.serial)});
			}
			download_urls.push_back(CoverDownloadRequest{.entry_path = entry.path, .url = std::move(url)});
		}
	}
	if (download_urls.empty())
	{
		progress->DisplayError("No URLs to download enumerated.");
		return false;
	}
	if (!std::in_range<u32>(download_urls.size()))
	{
		progress->DisplayError("Too many cover downloads. Reduce the game list or URL templates.");
		return false;
	}

	const std::unique_ptr<HTTPDownloader> downloader(HTTPDownloader::Create(Host::GetHTTPUserAgent()));
	if (!downloader)
	{
		progress->DisplayError("Failed to create HTTP downloader.");
		return false;
	}
	progress->SetCancellable(true);
	progress->SetProgressRange(static_cast<u32>(download_urls.size()));

	for (CoverDownloadRequest& request : download_urls)
	{
		if (progress->IsCancelled())
		{
			break;
		}
		std::optional<Entry> request_entry;
		{
			const CoverTransaction transaction;
			switch (transaction.GetStatus())
			{
				case CoverTransaction::Status::Acquired:
				{
					break;
				}
				case CoverTransaction::Status::Reentrant:
				default:
				{
					progress->DisplayError("Nested cover-store operation rejected.");
					return false;
				}
			}
			std::optional<Entry> current = CopyCoverEntry(request.entry_path);
			if (current && GetCoverImagePathForEntry(&*current).empty())
			{
				request_entry.emplace(std::move(*current));
			}
		}
		if (!request_entry)
		{
			progress->IncrementProgressValue();
			continue;
		}
		progress->SetStatusText(fmt::format(TRANSLATE_FS("GameList", "Downloading cover for {0} [{1}]..."), request_entry->title, request_entry->serial).c_str());

		std::string filename = Path::URLDecode(request.url);
		downloader->CreateRequest(std::move(request.url),
			[use_serial, &save_callback, entry_path = std::move(request.entry_path), filename = std::move(filename)](
				const s32 status_code, const std::string& content_type, const HTTPDownloader::Request::Data& data) {
				if (status_code != HTTPDownloader::HTTP_STATUS_OK || data.empty())
				{
					return;
				}
				std::optional<Entry> entry;
				std::string write_path;
				bool write_succeeded = false;
				{
					const CoverTransaction transaction;
					switch (transaction.GetStatus())
					{
						case CoverTransaction::Status::Acquired:
						{
							break;
						}
						case CoverTransaction::Status::Reentrant:
						default:
						{
							Console.Error("Nested cover-store save rejected.");
							return;
						}
					}
					entry = CopyCoverEntry(entry_path);
					if (!entry || !GetCoverImagePathForEntry(&*entry).empty())
					{
						return;
					}

					std::string template_filename;
					const std::string content_type_extension(HTTPDownloader::GetExtensionForContentType(content_type));
					const std::string::size_type last_slash = filename.find('/');
					const std::string::size_type last_dot = filename.find('.');
					if (!content_type_extension.empty())
					{
						template_filename = fmt::format("cover.{}", content_type_extension);
					}
					else if (last_slash != std::string::npos && last_dot != std::string::npos && last_dot > last_slash)
					{
						template_filename = Path::GetFileName(filename);
					}
					else
					{
						template_filename = "cover.jpg";
					}
					write_path = GetNewCoverImagePathForEntry(&*entry, template_filename.c_str(), use_serial);
					if (write_path.empty())
					{
						return;
					}
					write_succeeded = FileSystem::WriteBinaryFile(write_path.c_str(), data.data(), data.size());
				}
				if (!write_succeeded)
				{
					Console.Warning("Failed to complete cover save to '%s'.", write_path.c_str());
					return;
				}
				if (save_callback)
				{
					save_callback(&*entry, std::move(write_path));
				}
			});
		downloader->WaitForAllRequests();
		progress->IncrementProgressValue();
	}
	return true;
}

std::string GameList::GetCustomPropertiesFile()
{
	return Path::Combine(EmuFolders::Settings, "custom_properties.ini");
}

INISettingsInterface::LoadStatus GameList::LoadCustomPropertiesForUpdate(INISettingsInterface& properties)
{
	Error error;
	const INISettingsInterface::LoadStatus status = properties.LoadWithStatus(&error);
	switch (status)
	{
		case INISettingsInterface::LoadStatus::Loaded:
		case INISettingsInterface::LoadStatus::Missing:
		{
			return status;
		}
		case INISettingsInterface::LoadStatus::Failed:
		{
			Console.Error("Failed to load custom properties from '%s': %s", properties.GetFileName().c_str(), error.GetDescription().c_str());
			return status;
		}
		default:
		{
			Console.Error("Invalid custom-property load status for '%s'.", properties.GetFileName().c_str());
			return INISettingsInterface::LoadStatus::Failed;
		}
	}
}

void GameList::CheckCustomAttributesForPath(const std::string& path, CustomAttributes& attributes)
{
	INISettingsInterface names(GetCustomPropertiesFile());
	if (!names.Load())
	{
		return;
	}

	attributes.has_custom_title = names.ContainsValue(EncodeIniKey(path).c_str(), "Title");
	attributes.has_custom_region = names.ContainsValue(EncodeIniKey(path).c_str(), "Region");
}

void GameList::SaveCustomTitleForPath(const std::string& path, const std::string& custom_title)
{
	SaveCustomTitle(CustomTitleChange{.path = path, .title = custom_title});
}

void GameList::SaveCustomTitle(const CustomTitleChange& change)
{
	const std::string& entry_path = change.path;
	const std::string key = EncodeIniKey(entry_path);
	std::string title(change.title);
	{
		const MetadataTransaction transaction;
		switch (transaction.GetStatus())
		{
			case MetadataTransaction::Status::Acquired:
			{
				break;
			}
			case MetadataTransaction::Status::Reentrant:
			default:
			{
				Console.Error("Nested custom-property update rejected.");
				return;
			}
		}

		INISettingsInterface properties(GetCustomPropertiesFile(), INISettingsInterface::SavePolicy::Explicit);
		switch (LoadCustomPropertiesForUpdate(properties))
		{
			case INISettingsInterface::LoadStatus::Loaded:
			case INISettingsInterface::LoadStatus::Missing:
			{
				break;
			}
			case INISettingsInterface::LoadStatus::Failed:
			default:
			{
				return;
			}
		}

		if (!title.empty())
		{
			properties.SetStringValue(key.c_str(), "Title", title.c_str());
		}
		else
		{
			properties.DeleteValue(key.c_str(), "Title");
		}
		if (!properties.Save())
		{
			return;
		}
		CommitCustomAttributes(key, CompletedCustomAttributes{.title = std::move(title)});
	}
	RescanPath(entry_path);
}

void GameList::SaveCustomRegionForPath(const std::string& path, const int custom_region)
{
	const std::string& entry_path = path;
	const std::string key = EncodeIniKey(entry_path);
	{
		const MetadataTransaction transaction;
		switch (transaction.GetStatus())
		{
			case MetadataTransaction::Status::Acquired:
			{
				break;
			}
			case MetadataTransaction::Status::Reentrant:
			default:
			{
				Console.Error("Nested custom-property update rejected.");
				return;
			}
		}

		INISettingsInterface properties(GetCustomPropertiesFile(), INISettingsInterface::SavePolicy::Explicit);
		switch (LoadCustomPropertiesForUpdate(properties))
		{
			case INISettingsInterface::LoadStatus::Loaded:
			case INISettingsInterface::LoadStatus::Missing:
			{
				break;
			}
			case INISettingsInterface::LoadStatus::Failed:
			default:
			{
				return;
			}
		}

		if (custom_region >= 0)
		{
			properties.SetIntValue(key.c_str(), "Region", custom_region);
		}
		else
		{
			properties.DeleteValue(key.c_str(), "Region");
		}
		if (!properties.Save())
		{
			return;
		}
		CommitCustomAttributes(key, CompletedCustomAttributes{.region = custom_region});
	}
	RescanPath(entry_path);
}

void GameList::SaveFavoriteForPath(const std::string& path, const bool favorite)
{
	const std::string& entry_path = path;
	const std::string key = EncodeIniKey(entry_path);
	{
		const MetadataTransaction transaction;
		switch (transaction.GetStatus())
		{
			case MetadataTransaction::Status::Acquired:
			{
				break;
			}
			case MetadataTransaction::Status::Reentrant:
			default:
			{
				Console.Error("Nested custom-property update rejected.");
				return;
			}
		}

		INISettingsInterface properties(GetCustomPropertiesFile(), INISettingsInterface::SavePolicy::Explicit);
		switch (LoadCustomPropertiesForUpdate(properties))
		{
			case INISettingsInterface::LoadStatus::Loaded:
			case INISettingsInterface::LoadStatus::Missing:
			{
				break;
			}
			case INISettingsInterface::LoadStatus::Failed:
			default:
			{
				return;
			}
		}

		if (favorite)
		{
			properties.SetBoolValue(key.c_str(), "Favorite", true);
		}
		else
		{
			properties.DeleteValue(key.c_str(), "Favorite");
		}
		if (!properties.Save())
		{
			return;
		}
		CommitCustomAttributes(key, CompletedCustomAttributes{.favorite = favorite});
	}
	Host::OnGameListFavoriteChanged(entry_path);
}

std::string GameList::GetCustomTitleForPath(const std::string& path)
{
	std::string ret;

	const std::unique_lock<std::recursive_mutex> lock(s_mutex);
	const GameList::Entry* const entry = GetEntryForPath(path.c_str());
	if (entry)
	{
		ret = entry->title;
	}

	return ret;
}

static std::string GameList::EncodeIniKey(const std::string_view& input)
{
	std::string out;
	out.reserve(input.size());

	for (const char c : input)
	{
		if (c == '[')
		{
			out += "{{";
		}
		else if (c == ']')
		{
			out += "}}";
		}
		else
		{
			out += c;
		}
	}

	return out;
}
