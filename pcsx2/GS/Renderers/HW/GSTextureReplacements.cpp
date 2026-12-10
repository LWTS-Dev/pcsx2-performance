// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "common/AlignedMalloc.h" // IWYU pragma: keep
#include "common/Buffer.h"
#include "common/Console.h"
#include "common/HashCombine.h"
#include "common/FileSystem.h"
#include "common/Path.h"
#include "common/StringUtil.h"
#include "common/TextureDecompress.h"
#include "common/ZipHelpers.h"

#include "Config.h"
#include "Host.h"
#include "IconsFontAwesome.h"
#include "GS/GSExtra.h"
#include "GS/GSLocalMemory.h"
#include "GS/Renderers/HW/GSTextureReplacements.h"
#include "VMManager.h"

#include <cinttypes>
#include <cctype>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <thread>
#include <type_traits>
#include <utility>

// this is a #define instead of a variable to avoid warnings from non-literal format strings
#define TEXTURE_FILENAME_FORMAT_STRING "%" PRIx64 "-%08x"
#define TEXTURE_FILENAME_CLUT_FORMAT_STRING "%" PRIx64 "-%" PRIx64 "-%08x"
#define TEXTURE_FILENAME_REGION_FORMAT_STRING "%" PRIx64 "-r%ux%u-%08x"
#define TEXTURE_FILENAME_REGION_CLUT_FORMAT_STRING "%" PRIx64 "-%" PRIx64 "-r%ux%u-%08x"
#define TEXTURE_REPLACEMENT_SUBDIRECTORY_NAME "replacements"
#define TEXTURE_DUMP_SUBDIRECTORY_NAME "dumps"

namespace
{
	struct TextureName // 32 bytes
	{
		u64 TEX0Hash;
		u64 CLUTHash;
		u32 region_width;
		u32 region_height;

		union
		{
			struct
			{
				u32 TEX0_PSM : 6;
				u32 TEX0_TW : 4;
				u32 TEX0_TH : 4;
				u32 unused0 : 1; // was TCC
				u32 TEXA_TA0 : 8;
				u32 TEXA_AEM : 1;
				u32 TEXA_TA1 : 8;
			};
			u32 bits;
		};
		u32 miplevel;

		PCSX2_FORCE_INLINE u32 Width() const { return (region_width ? region_width : (1u << TEX0_TW)); }
		PCSX2_FORCE_INLINE u32 Height() const { return (region_height ? region_height : (1u << TEX0_TH)); }
		PCSX2_FORCE_INLINE bool HasPalette() const { return (GSLocalMemory::m_psm[TEX0_PSM].pal > 0); }
		PCSX2_FORCE_INLINE bool HasRegion() const { return (region_width != 0 || region_height != 0); }

		PCSX2_FORCE_INLINE bool operator==(const TextureName& rhs) const { return BitEqual(*this, rhs); }
		PCSX2_FORCE_INLINE bool operator!=(const TextureName& rhs) const { return !BitEqual(*this, rhs); }
		PCSX2_FORCE_INLINE bool operator<(const TextureName& rhs) const { return (std::memcmp(this, &rhs, sizeof(*this)) < 0); }

		PCSX2_FORCE_INLINE void RemoveUnusedBits()
		{
			// Remove bits which were previously present, but no longer used.
			unused0 = 0;
		}
	};
	static_assert(sizeof(TextureName) == 32, "ReplacementTextureName is expected size");
} // namespace

namespace std
{
	template <>
	struct hash<TextureName>
	{
		std::size_t operator()(const TextureName& val) const
		{
			std::size_t h = 0;
			HashCombine(h, val.TEX0Hash, val.CLUTHash,
				static_cast<u64>(val.region_width) | (static_cast<u64>(val.region_height) << 32U),
				static_cast<u64>(val.bits) | (static_cast<u64>(val.miplevel) << 32U));
			return h;
		}
	};
} // namespace std

namespace GSTextureReplacements
{
	struct ReplacementFile
	{
		std::string path; ///< Path to archive or file
		s64 archive_idx; ///< If archive, index into archive, otherwise -1
		bool IsArchive() const { return archive_idx >= 0; }
	};
	struct PendingReplacementLoad
	{
		bool cache_only;
	};
	using PendingReplacementLoadMap = std::unordered_map<TextureName, std::shared_ptr<const PendingReplacementLoad>>;
	struct CompletedReplacementLoad
	{
		TextureName name;
		bool mipmap;
		std::shared_ptr<const PendingReplacementLoad> request;
	};
	static TextureName CreateTextureName(const GSTextureCache::HashCacheKey& hash, u32 miplevel);
	static GSTextureCache::HashCacheKey HashCacheKeyFromTextureName(const TextureName& tn);
	static std::optional<TextureName> ParseReplacementName(const char* filename);
	static std::string GetGameTextureDirectory();
	static std::string GetDumpFilename(const TextureName& name, u32 level);
	template <GSTexture::Format format>
	std::pair<u8, u8> GetBCAlphaMinMax(ReplacementTexture& rtex);
	static void SetReplacementTextureAlphaMinMax(ReplacementTexture& rtex);
	static std::optional<ReplacementTexture> LoadReplacementTexture(const ReplacementFile& file, bool only_base_image);
	static void QueueAsyncReplacementTextureLoad(const std::unique_lock<std::mutex>& cache_lock,
		const TextureName& name, const ReplacementFile& filename, bool mipmap, bool cache_only);
	static void PrecacheReplacementTextures();
	static void ClearReplacementTextures();

	static void StartWorkerThread();
	static void StopWorkerThread();
	static void QueueWorkerThreadItem(std::function<void()> fn, bool high_priority);
	static void WorkerThreadEntryPoint();
	static void SyncWorkerThread();
	static void CancelPendingLoadsAndDumps();

	static std::string s_current_serial;

	/// Textures that have been dumped, to save stat() calls.
	static std::unordered_set<TextureName> s_dumped_textures;
	static std::mutex s_dumped_textures_mutex;

	/// Lookup map of texture names to replacements, if they exist.
	static std::unordered_map<TextureName, ReplacementFile> s_replacement_texture_filenames;

	/// Lookup map of texture names without CLUT hash, to know when we need to disable paltex.
	static std::unordered_set<TextureName> s_replacement_textures_without_clut_hash;

	/// Lookup map of texture names to replacement data which has been cached.
	static std::unordered_map<TextureName, ReplacementTexture> s_replacement_texture_cache;
	static std::mutex s_replacement_texture_cache_mutex;

	/// List of textures that are pending asynchronous load. Second element is whether we're only precaching.
	static PendingReplacementLoadMap s_pending_async_load_textures;

	/// List of textures that we have asynchronously loaded and can now be injected back into the TC.
	/// Second element is whether the texture should be created with mipmaps.
	static std::vector<CompletedReplacementLoad> s_async_loaded_textures;

	/// Loader/dumper thread.
	static std::thread s_worker_thread;
	static std::mutex s_worker_thread_mutex;
	static std::condition_variable s_worker_thread_cv;
	static std::condition_variable s_worker_thread_idle_cv;
	static std::deque<std::pair<std::function<void()>, bool>> s_worker_thread_queue;
	static bool s_worker_thread_running = false;
	static bool s_worker_thread_busy = false;
}; // namespace GSTextureReplacements

TextureName GSTextureReplacements::CreateTextureName(const GSTextureCache::HashCacheKey& hash, u32 miplevel)
{
	TextureName name;
	name.bits = 0;
	name.TEX0_PSM = hash.TEX0.PSM;
	name.TEX0_TW = hash.TEX0.TW;
	name.TEX0_TH = hash.TEX0.TH;
	name.TEXA_TA0 = hash.TEXA.TA0;
	name.TEXA_AEM = hash.TEXA.AEM;
	name.TEXA_TA1 = hash.TEXA.TA1;
	name.TEX0Hash = hash.TEX0Hash;
	name.CLUTHash = name.HasPalette() ? hash.CLUTHash : 0;
	name.miplevel = miplevel;
	name.region_width = hash.region_width;
	name.region_height = hash.region_height;
	return name;
}

GSTextureCache::HashCacheKey GSTextureReplacements::HashCacheKeyFromTextureName(const TextureName& tn)
{
	const GSLocalMemory::psm_t& psm_s = GSLocalMemory::m_psm[tn.TEX0_PSM];
	GSTextureCache::HashCacheKey key = {};
	key.TEX0.PSM = tn.TEX0_PSM;
	key.TEX0.TW = tn.TEX0_TW;
	key.TEX0.TH = tn.TEX0_TH;
	if (psm_s.pal == 0 && psm_s.fmt > 0)
	{
		key.TEXA.TA0 = tn.TEXA_TA0;
		key.TEXA.AEM = tn.TEXA_AEM;
		key.TEXA.TA1 = tn.TEXA_TA1;
	}
	key.TEX0Hash = tn.TEX0Hash;
	key.CLUTHash = tn.HasPalette() ? tn.CLUTHash : 0;
	key.region_width = tn.region_width;
	key.region_height = tn.region_height;
	return key;
}

template <typename T, int base, size_t width = std::numeric_limits<size_t>::max()>
static bool ParseReplacementNumber(std::string_view& input, T& output)
{
	static_assert(std::is_unsigned_v<T>);
	static_assert(width > 0);
	while (!input.empty())
	{
		if (!std::isspace(static_cast<unsigned char>(input.front())))
		{
			break;
		}
		input.remove_prefix(1);
	}
	if (input.empty())
	{
		return false;
	}

	const std::string_view field = input.substr(0, width);
	std::string_view digits = field;
	const bool negative = digits.front() == '-';
	if (negative || digits.front() == '+')
	{
		digits.remove_prefix(1);
	}
	if constexpr (base == 16)
	{
		if (digits.starts_with("0x") || digits.starts_with("0X"))
		{
			digits.remove_prefix(2);
		}
	}

	std::string_view remaining;
	const std::optional<T> value = StringUtil::FromChars<T>(digits, base, &remaining);
	if (!value.has_value())
	{
		return false;
	}
	const size_t consumed = field.size() - remaining.size();
	input.remove_prefix(consumed);
	output = negative ? static_cast<T>(T{0} - value.value()) : value.value();
	return true;
}

static bool ConsumeReplacementSeparator(std::string_view& input, const char separator)
{
	if (!input.starts_with(separator))
	{
		return false;
	}
	input.remove_prefix(1);
	return true;
}

static bool ParseReplacementRegion(std::string_view input, TextureName& output)
{
	TextureName candidate = output;
	if (!ParseReplacementNumber<u32, 10>(input, candidate.region_width))
	{
		return false;
	}
	if (!ConsumeReplacementSeparator(input, 'x'))
	{
		return false;
	}
	if (!ParseReplacementNumber<u32, 10>(input, candidate.region_height))
	{
		return false;
	}
	if (!ConsumeReplacementSeparator(input, '-'))
	{
		return false;
	}
	if (!ParseReplacementNumber<u32, 16, 8>(input, candidate.bits))
	{
		return false;
	}
	if (!ConsumeReplacementSeparator(input, '.'))
	{
		return false;
	}
	output = candidate;
	return true;
}

static bool ParseLegacyReplacementRegion(std::string_view input, TextureName& output)
{
	GSTextureCache::SourceRegion region = {};
	if (!ParseReplacementNumber<u64, 16>(input, region.bits))
	{
		return false;
	}
	if (!ConsumeReplacementSeparator(input, '-'))
	{
		return false;
	}
	TextureName candidate = output;
	if (!ParseReplacementNumber<u32, 16, 8>(input, candidate.bits))
	{
		return false;
	}
	if (!ConsumeReplacementSeparator(input, '.'))
	{
		return false;
	}
	candidate.region_width = static_cast<u32>(region.GetWidth());
	candidate.region_height = static_cast<u32>(region.GetHeight());
	output = candidate;
	return true;
}

static std::optional<TextureName> ParseReplacementNameVariant(std::string_view input, const u64 hash, const bool has_clut)
{
	TextureName candidate = {};
	candidate.TEX0Hash = hash;
	if (has_clut)
	{
		if (!ParseReplacementNumber<u64, 16>(input, candidate.CLUTHash))
		{
			return std::nullopt;
		}
		if (!ConsumeReplacementSeparator(input, '-'))
		{
			return std::nullopt;
		}
	}
	if (ConsumeReplacementSeparator(input, 'r'))
	{
		if (!ParseReplacementRegion(input, candidate) && !ParseLegacyReplacementRegion(input, candidate))
		{
			return std::nullopt;
		}
	}
	else
	{
		if (!ParseReplacementNumber<u32, 16, 8>(input, candidate.bits))
		{
			return std::nullopt;
		}
		if (!ConsumeReplacementSeparator(input, '.'))
		{
			return std::nullopt;
		}
	}
	candidate.RemoveUnusedBits();
	return candidate;
}

std::optional<TextureName> GSTextureReplacements::ParseReplacementName(const char* filename)
{
	if (!filename)
	{
		return std::nullopt;
	}
	std::string_view input(filename);
	u64 hash = 0;
	if (!ParseReplacementNumber<u64, 16>(input, hash))
	{
		return std::nullopt;
	}
	if (!ConsumeReplacementSeparator(input, '-'))
	{
		return std::nullopt;
	}
	const std::optional<TextureName> with_clut = ParseReplacementNameVariant(input, hash, true);
	if (with_clut.has_value())
	{
		return with_clut;
	}
	return ParseReplacementNameVariant(input, hash, false);
}

std::string GSTextureReplacements::GetGameTextureDirectory()
{
	return Path::Combine(EmuFolders::Textures, s_current_serial);
}

std::string GSTextureReplacements::GetDumpFilename(const TextureName& name, u32 level)
{
	std::string ret;
	if (s_current_serial.empty())
	{
		return ret;
	}

	const std::string game_dir(GetGameTextureDirectory());
	const std::string game_subdir(Path::Combine(game_dir, TEXTURE_DUMP_SUBDIRECTORY_NAME));

	if (!FileSystem::DirectoryExists(game_subdir.c_str()))
	{
		// create both dumps and replacements
		if (!FileSystem::CreateDirectoryPath(game_dir.c_str(), false) ||
			!FileSystem::EnsureDirectoryExists(game_subdir.c_str(), false) ||
			!FileSystem::EnsureDirectoryExists(Path::Combine(game_dir, TEXTURE_REPLACEMENT_SUBDIRECTORY_NAME).c_str(), false))
		{
			// if it fails to create, we're not going to be able to use it anyway
			return ret;
		}
	}

	std::string filename;
	if (name.HasRegion())
	{
		if (name.HasPalette())
		{
			filename = (level > 0) ? StringUtil::StdStringFromFormat(TEXTURE_FILENAME_REGION_CLUT_FORMAT_STRING "-mip%u.png",
										 name.TEX0Hash, name.CLUTHash, name.region_width, name.region_height, name.bits, level) :
			                         StringUtil::StdStringFromFormat(TEXTURE_FILENAME_REGION_CLUT_FORMAT_STRING ".png",
										 name.TEX0Hash, name.CLUTHash, name.region_width, name.region_height, name.bits);
		}
		else
		{
			filename = (level > 0) ? StringUtil::StdStringFromFormat(TEXTURE_FILENAME_REGION_FORMAT_STRING "-mip%u.png",
										 name.TEX0Hash, name.region_width, name.region_height, name.bits, level) :
			                         StringUtil::StdStringFromFormat(TEXTURE_FILENAME_REGION_FORMAT_STRING ".png",
										 name.TEX0Hash, name.region_width, name.region_height, name.bits);
		}
	}
	else
	{
		if (name.HasPalette())
		{
			filename = (level > 0) ? StringUtil::StdStringFromFormat(TEXTURE_FILENAME_CLUT_FORMAT_STRING "-mip%u.png",
										 name.TEX0Hash, name.CLUTHash, name.bits, level) :
			                         StringUtil::StdStringFromFormat(TEXTURE_FILENAME_CLUT_FORMAT_STRING ".png",
										 name.TEX0Hash, name.CLUTHash, name.bits);
		}
		else
		{
			filename = (level > 0) ? StringUtil::StdStringFromFormat(TEXTURE_FILENAME_FORMAT_STRING "-mip%u.png",
										 name.TEX0Hash, name.bits, level) :
			                         StringUtil::StdStringFromFormat(TEXTURE_FILENAME_FORMAT_STRING ".png",
										 name.TEX0Hash, name.bits);
		}
	}

	ret = Path::Combine(game_subdir, filename);

	return ret;
}

void GSTextureReplacements::Initialize()
{
	s_current_serial = VMManager::GetDiscSerial();

	if (GSConfig.DumpReplaceableTextures || GSConfig.LoadTextureReplacements)
	{
		StartWorkerThread();
	}

	ReloadReplacementMap();
}

void GSTextureReplacements::GameChanged()
{
	std::string new_serial = VMManager::GetDiscSerial();
	if (s_current_serial == new_serial)
	{
		return;
	}

	s_current_serial = std::move(new_serial);
	ReloadReplacementMap();
	ClearDumpedTextureList();
}

/// If the given file exists in the given directory, but with a different case than the original file, write its path to `*output` and return true.
static bool GetWrongCasePath(std::string* output, const char* dir, std::string_view file, FileSystem::FindResultsArray* reuseme)
{
	if (FileSystem::FindFiles(dir, "*", FILESYSTEM_FIND_FOLDERS | FILESYSTEM_FIND_HIDDEN_FILES, reuseme))
	{
		for (const FILESYSTEM_FIND_DATA& fd : *reuseme)
		{
			const std::string_view name = Path::GetFileName(fd.FileName);
			if (name.size() != file.size())
			{
				continue;
			}
			if (name == file)
			{
				continue;
			}
			if (StringUtil::compareNoCase(name, file))
			{
				*output = fd.FileName;
				return true;
			}
		}
	}
	return false;
}

static void AddReplacementTexture(TextureName key, const char* filename, std::string path, s64 archive_idx = -1)
{
	using namespace GSTextureReplacements;

	DbgCon.WriteLn("Found %ux%u replacement '%s'", key.Width(), key.Height(), filename);
	s_replacement_texture_filenames.emplace(key, ReplacementFile{std::move(path), archive_idx});

	// zero out the CLUT hash, because we need this for checking if there's any replacements with this hash when using paltex
	key.CLUTHash = 0;
	s_replacement_textures_without_clut_hash.insert(key);
}

void GSTextureReplacements::ReloadReplacementMap()
{
	SyncWorkerThread();

	// clear out the caches
	{
		s_replacement_texture_filenames.clear();
		s_replacement_textures_without_clut_hash.clear();

		const std::unique_lock<std::mutex> lock(s_replacement_texture_cache_mutex);
		s_replacement_texture_cache.clear();
		s_pending_async_load_textures.clear();
		s_async_loaded_textures.clear();
	}

	// can't replace bios textures.
	if (s_current_serial.empty() || !GSConfig.LoadTextureReplacements)
	{
		return;
	}

	const std::string texture_dir = GetGameTextureDirectory();
	const std::string replacement_dir(Path::Combine(texture_dir, TEXTURE_REPLACEMENT_SUBDIRECTORY_NAME));
	const std::string replacement_zip_name = s_current_serial + ".zip";
	const std::string replacement_zip = Path::Combine(EmuFolders::Textures, replacement_zip_name);

	FileSystem::FindResultsArray files;

	// For some reason texture pack authors think it's a good idea to rename the replacements directory to something with the wrong case...
	std::string wrong_case_path;
	const std::string* right_case_path = nullptr;
	if (GetWrongCasePath(&wrong_case_path, EmuFolders::Textures.c_str(), s_current_serial, &files))
	{
		right_case_path = &texture_dir;
	}
	else if (GetWrongCasePath(&wrong_case_path, texture_dir.c_str(), TEXTURE_REPLACEMENT_SUBDIRECTORY_NAME, &files))
	{
		right_case_path = &replacement_dir;
	}
	else if (GetWrongCasePath(&wrong_case_path, EmuFolders::Textures.c_str(), replacement_zip_name, &files))
	{
		right_case_path = &replacement_zip;
	}
	if (right_case_path)
	{
		Host::AddKeyedOSDMessage("TextureReplacementDirCaseMismatch",
			fmt::format(TRANSLATE_FS("TextureReplacement", "Texture replacement directory {} will not work on case sensitive filesystems.\n"
														   "Rename it to {} to remove this warning."),
				wrong_case_path, *right_case_path),
			Host::OSD_WARNING_DURATION);
	}

	files.clear();
	FileSystem::FindFiles(replacement_dir.c_str(), "*", static_cast<u32>(FILESYSTEM_FIND_FILES) | static_cast<u32>(FILESYSTEM_FIND_HIDDEN_FILES) | static_cast<u32>(FILESYSTEM_FIND_RECURSIVE), &files);
	if (FileSystem::FileExists(replacement_zip.c_str()))
	{
		FILESYSTEM_FIND_DATA extra = {};
		extra.FileName = replacement_zip;
		files.push_back(std::move(extra));
	}
	if (files.empty())
	{
		return;
	}

	for (FILESYSTEM_FIND_DATA& fd : files)
	{
		// file format we can handle?
		const char* filename = Path::GetFileName(fd.FileName).data(); // GetFileName takes a substring from the end, so the null terminator is preserved
		const std::string_view ext = Path::GetExtension(filename);
		if (StringUtil::compareNoCase(ext, "zip"))
		{
			zip_error_t ze = {};
			const ZipArchiveHandle zf = zip_open_managed(fd.FileName.c_str(), ZIP_RDONLY, &ze);
			const zip_int64_t count = zip_get_num_entries(zf.get(), 0);
			if (count < 0)
			{
				continue;
			}
			for (zip_int64_t i = 0; i < count; i++)
			{
				const char* entry = zip_get_name(zf.get(), i, 0);
				if (!entry)
				{
					continue;
				}
				const std::string_view entry_sv(entry);
				if (!GetLoader(entry_sv))
				{
					continue;
				}
				const char* entry_filename = Path::GetFileName(entry_sv).data();
				if (std::optional<TextureName> name = ParseReplacementName(entry_filename))
				{
					AddReplacementTexture(*name, entry_filename, fd.FileName, i);
				}
			}
			continue;
		}
		if (!GetLoader(filename))
		{
			continue;
		}

		// parse the name if it's valid
		if (std::optional<TextureName> name = ParseReplacementName(filename))
		{
			AddReplacementTexture(*name, filename, std::move(fd.FileName));
		}
	}

	if (!s_replacement_texture_filenames.empty())
	{
		if (GSConfig.PrecacheTextureReplacements)
		{
			PrecacheReplacementTextures();
		}

		// log a warning when paltex is on and preloading is off, since we'll be disabling paltex
		if (GSConfig.GPUPaletteConversion && GSConfig.TexturePreloading != TexturePreloadingLevel::Full)
		{
			Console.Warning("Replacement textures were found, and GPU palette conversion is enabled without full preloading.");
			Console.Warning("Palette textures will be disabled. Please enable full preloading or disable GPU palette conversion.");
		}
	}
}

void GSTextureReplacements::UpdateConfig(const Pcsx2Config::GSOptions& old_config)
{
	// get rid of worker thread if it's no longer needed
	if (s_worker_thread_running && !GSConfig.DumpReplaceableTextures && !GSConfig.LoadTextureReplacements)
	{
		StopWorkerThread();
	}
	if (!s_worker_thread_running && (GSConfig.DumpReplaceableTextures || GSConfig.LoadTextureReplacements))
	{
		StartWorkerThread();
	}

	if ((!GSConfig.DumpReplaceableTextures && old_config.DumpReplaceableTextures) ||
		(!GSConfig.LoadTextureReplacements && old_config.LoadTextureReplacements))
	{
		CancelPendingLoadsAndDumps();
	}

	if (GSConfig.LoadTextureReplacements && !old_config.LoadTextureReplacements)
	{
		ReloadReplacementMap();
	}
	else if (!GSConfig.LoadTextureReplacements && old_config.LoadTextureReplacements)
	{
		ClearReplacementTextures();
	}

	if (!GSConfig.DumpReplaceableTextures && old_config.DumpReplaceableTextures)
	{
		ClearDumpedTextureList();
	}

	if (GSConfig.LoadTextureReplacements && GSConfig.PrecacheTextureReplacements && !old_config.PrecacheTextureReplacements)
	{
		PrecacheReplacementTextures();
	}
}

void GSTextureReplacements::Shutdown()
{
	StopWorkerThread();

	std::string().swap(s_current_serial);
	ClearReplacementTextures();
	ClearDumpedTextureList();
}

u32 GSTextureReplacements::CalcMipmapLevelsForReplacement(u32 width, u32 height)
{
	return static_cast<u32>(std::log2(std::max(width, height))) + 1u;
}

bool GSTextureReplacements::HasAnyReplacementTextures()
{
	return !s_replacement_texture_filenames.empty();
}

bool GSTextureReplacements::HasReplacementTextureWithOtherPalette(const GSTextureCache::HashCacheKey& hash)
{
	const TextureName name(CreateTextureName(hash.WithRemovedCLUTHash(), 0));
	return s_replacement_textures_without_clut_hash.find(name) != s_replacement_textures_without_clut_hash.end();
}

GSTexture* GSTextureReplacements::LookupReplacementTexture(const GSTextureCache::HashCacheKey& hash, bool mipmap,
	bool* pending, std::pair<u8, u8>* alpha_minmax)
{
	const TextureName name(CreateTextureName(hash, 0));
	*pending = false;

	// replacement for this name exists?
	const std::unordered_map<TextureName, ReplacementFile>::const_iterator fnit = s_replacement_texture_filenames.find(name);
	if (fnit == s_replacement_texture_filenames.end())
	{
		return nullptr;
	}

	// try the full cache first, to avoid reloading from disk
	{
		const std::unique_lock<std::mutex> lock(s_replacement_texture_cache_mutex);
		const std::unordered_map<TextureName, ReplacementTexture>::const_iterator it = s_replacement_texture_cache.find(name);
		if (it != s_replacement_texture_cache.end())
		{
			// replacement is cached, can immediately upload to host GPU
			*alpha_minmax = it->second.alpha_minmax;
			return CreateReplacementTexture(it->second, mipmap);
		}
	}

	// load asynchronously?
	if (GSConfig.LoadTextureReplacementsAsync)
	{
		// replacement will be injected into the TC later on
		const std::unique_lock<std::mutex> lock(s_replacement_texture_cache_mutex);
		QueueAsyncReplacementTextureLoad(lock, name, fnit->second, mipmap, false);

		*pending = true;
		return nullptr;
	}
	else
	{
		// synchronous load
		std::optional<ReplacementTexture> replacement(LoadReplacementTexture(fnit->second, !mipmap));
		if (!replacement.has_value())
		{
			return nullptr;
		}

		// insert into cache
		const std::unique_lock<std::mutex> lock(s_replacement_texture_cache_mutex);
		const ReplacementTexture& rtex = s_replacement_texture_cache.emplace(name, std::move(replacement.value())).first->second;

		// and upload to gpu
		*alpha_minmax = rtex.alpha_minmax;
		return CreateReplacementTexture(rtex, mipmap);
	}
}

namespace
{
	struct ReplacementLevelView
	{
		u32 width;
		u32 height;
		u32 pitch;
		std::span<const u8> data;
	};

	static bool ValidateReplacementLevel(const ReplacementLevelView& level, const GSTexture::Format format)
	{
		if (level.width == 0)
		{
			Console.Error("Replacement texture width must be nonzero.");
			return false;
		}
		if (level.height == 0)
		{
			Console.Error("Replacement texture height must be nonzero.");
			return false;
		}
		if (!std::in_range<int>(level.width))
		{
			Console.Error("Replacement texture width exceeds the supported range.");
			return false;
		}
		if (!std::in_range<int>(level.height))
		{
			Console.Error("Replacement texture height exceeds the supported range.");
			return false;
		}
		if (!std::in_range<int>(level.pitch))
		{
			Console.Error("Replacement texture pitch exceeds the supported range.");
			return false;
		}
		const u32 block_size = GSTexture::GetCompressedBlockSize(format);
		const u32 block_bytes = GSTexture::GetCompressedBytesPerBlock(format);
		const u64 blocks_wide = (static_cast<u64>(level.width) + block_size - 1U) / block_size;
		const u64 rows = (static_cast<u64>(level.height) + block_size - 1U) / block_size;
		const u64 row_bytes = blocks_wide * block_bytes;
		if (level.pitch < row_bytes)
		{
			Console.Error("Replacement texture pitch is smaller than its row data.");
			return false;
		}
		const u64 required_size = static_cast<u64>(level.pitch) * rows;
		if (required_size > level.data.size())
		{
			Console.Error("Replacement texture data does not contain every pitched row.");
			return false;
		}
		return true;
	}

	static bool ValidateReplacementTextureData(const GSTextureReplacements::ReplacementTexture& texture)
	{
		switch (texture.format)
		{
			case GSTexture::Format::Color:
			case GSTexture::Format::BC1:
			case GSTexture::Format::BC2:
			case GSTexture::Format::BC3:
			case GSTexture::Format::BC7:
			{
				break;
			}
			default:
			{
				Console.Error("Replacement texture has an unsupported decoded format.");
				return false;
			}
		}
		const ReplacementLevelView base{.width = texture.width, .height = texture.height, .pitch = texture.pitch, .data = texture.data};
		if (!ValidateReplacementLevel(base, texture.format))
		{
			return false;
		}
		const int max_levels = GSDevice::GetMipmapLevelsForSize(static_cast<int>(texture.width), static_cast<int>(texture.height));
		if (texture.mips.size() >= static_cast<size_t>(max_levels))
		{
			Console.Error("Replacement texture has too many mipmap levels for its dimensions.");
			return false;
		}
		for (size_t i = 0; i < texture.mips.size(); i++)
		{
			const GSTextureReplacements::ReplacementTexture::MipData& mip = texture.mips[i];
			const u32 layer = static_cast<u32>(i) + 1U;
			if (mip.width != std::max(1U, texture.width >> layer))
			{
				Console.Error("Replacement texture mipmap width does not match its level.");
				return false;
			}
			if (mip.height != std::max(1U, texture.height >> layer))
			{
				Console.Error("Replacement texture mipmap height does not match its level.");
				return false;
			}
			const ReplacementLevelView level{.width = mip.width, .height = mip.height, .pitch = mip.pitch, .data = mip.data};
			if (!ValidateReplacementLevel(level, texture.format))
			{
				return false;
			}
		}
		return true;
	}
} // namespace

template <GSTexture::Format format>
std::pair<u8, u8> GSTextureReplacements::GetBCAlphaMinMax(ReplacementTexture& rtex)
{
	constexpr u32 BC_BLOCK_SIZE = 4;
	constexpr u32 BC_BLOCK_BYTES = []() -> u32 {
		switch (format)
		{
			case GSTexture::Format::BC1:
			{
				return 8;
			}
			default:
			{
				return 16;
			}
		}
	}();

	const u32 blocks_wide = static_cast<u32>((static_cast<u64>(rtex.width) + (BC_BLOCK_SIZE - 1U)) / BC_BLOCK_SIZE);
	const u32 blocks_high = static_cast<u32>((static_cast<u64>(rtex.height) + (BC_BLOCK_SIZE - 1U)) / BC_BLOCK_SIZE);

	GSVector4i minc = GSVector4i::xffffffff();
	GSVector4i maxc = GSVector4i::zero();

	for (u32 y = 0; y < blocks_high; y++)
	{
		const u8* block_in = rtex.data.data() + static_cast<size_t>(y) * rtex.pitch;
		alignas(16) u8 block_pixels_out[static_cast<size_t>(BC_BLOCK_SIZE) * BC_BLOCK_SIZE * sizeof(u32)];

		for (u32 x = 0; x < blocks_wide; x++, block_in += BC_BLOCK_BYTES)
		{
			switch (format)
			{
				case GSTexture::Format::BC1:
				{
					DecompressBlockBC1(0, 0, sizeof(u32) * BC_BLOCK_SIZE, block_in, block_pixels_out);
					break;
				}
				case GSTexture::Format::BC2:
				{
					DecompressBlockBC2(0, 0, sizeof(u32) * BC_BLOCK_SIZE, block_in, block_pixels_out);
					break;
				}
				case GSTexture::Format::BC3:
				{
					DecompressBlockBC3(0, 0, sizeof(u32) * BC_BLOCK_SIZE, block_in, block_pixels_out);
					break;
				}

				case GSTexture::Format::BC7:
				{
					bc7decomp::unpack_bc7(block_in, reinterpret_cast<bc7decomp::color_rgba*>(block_pixels_out));
					break;
				}
			}

			const u8* out_ptr = block_pixels_out;
			for (size_t i = 0; i < sizeof(block_pixels_out) / sizeof(GSVector4i); i++)
			{
				const GSVector4i v = GSVector4i::load<true>(out_ptr);
				out_ptr += sizeof(GSVector4i);
				minc = minc.min_u32(v);
				maxc = maxc.max_u32(v);
			}
		}
	}

	return std::make_pair<u8, u8>(static_cast<u8>(static_cast<u32>(minc.minv_u32()) >> 24U),
		static_cast<u8>(static_cast<u32>(maxc.maxv_u32()) >> 24U));
}

void GSTextureReplacements::SetReplacementTextureAlphaMinMax(ReplacementTexture& rtex)
{
	switch (rtex.format)
	{
		case GSTexture::Format::BC1:
		{
			rtex.alpha_minmax = GetBCAlphaMinMax<GSTexture::Format::BC1>(rtex);
			break;
		}

		case GSTexture::Format::BC2:
		{
			rtex.alpha_minmax = GetBCAlphaMinMax<GSTexture::Format::BC2>(rtex);
			break;
		}

		case GSTexture::Format::BC3:
		{
			rtex.alpha_minmax = GetBCAlphaMinMax<GSTexture::Format::BC3>(rtex);
			break;
		}

		case GSTexture::Format::BC7:
		{
			rtex.alpha_minmax = GetBCAlphaMinMax<GSTexture::Format::BC7>(rtex);
			break;
		}

		default:
		{
			pxAssert(rtex.format == GSTexture::Format::Color);
			rtex.alpha_minmax = GSGetRGBA8AlphaMinMax(rtex.data.data(), rtex.width, rtex.height, rtex.pitch);
			break;
		}
	}
}

std::optional<GSTextureReplacements::ReplacementTexture> GSTextureReplacements::LoadReplacementTexture(const ReplacementFile& file, bool only_base_image)
{
	ReplacementTexture rtex;

	if (file.IsArchive())
	{
		zip_error_t ze = {};
		const ZipArchiveHandle zf = zip_open_managed(file.path.c_str(), ZIP_RDONLY, &ze);
		if (!zf)
		{
			Console.Warning("Failed to open replacement texture zip file %s: %s", file.path.c_str(), zip_error_strerror(&ze));
			return std::nullopt;
		}
		zip_stat_t stat;
		if (0 != zip_stat_index(zf.get(), file.archive_idx, 0, &stat))
		{
			Console.Warning("Replacement texture " PRId64 " missing from zip %s: %s", file.archive_idx, file.path.c_str(), zip_strerror(zf.get()));
			return std::nullopt;
		}
		ReplacementTextureLoader loader = GetLoader(stat.name);
		if (!loader)
		{
			return std::nullopt;
		}
		Common::Buffer buf(stat.size);
		const ZipFileHandle zff = zip_fopen_index_managed(zf.get(), file.archive_idx, 0);
		if (!zff || static_cast<u64>(zip_fread(zff.get(), buf.get(), stat.size)) != stat.size)
		{
			if (!zff && zip_get_error(zf.get())->zip_err == ZIP_ER_COMPNOTSUPP)
			{
				Host::AddKeyedOSDMessage("ZipCompressionNotSupported",
					fmt::format(TRANSLATE_FS("TextureReplacement", "Zip file {} contains replacement textures with an unsupported compression type.\n"
																   "Unzip the file to use its replacement textures."),
						file.path),
					Host::OSD_WARNING_DURATION);
			}
			Console.Warning("Failed to load replacement texture %s from zip file %s: %s", stat.name, file.path.c_str(), zip_strerror(zf.get()));
			return std::nullopt;
		}
		MemoryFile memfile(buf.get(), stat.size);
		if (!loader(memfile, stat.name, &rtex, only_base_image))
		{
			Console.Warning("Failed to load replacement texture %s", stat.name);
			return std::nullopt;
		}
	}
	else
	{
		ReplacementTextureLoader loader = GetLoader(file.path);
		if (!loader)
		{
			return std::nullopt;
		}
		const FileSystem::ManagedCFilePtr fp = FileSystem::OpenManagedCFile(file.path.c_str(), "rb");
		CFile cfile(fp.get());
		if (!loader(cfile, file.path.c_str(), &rtex, only_base_image))
		{
			Console.Warning("Failed to load replacement texture %s", file.path.c_str());
			return std::nullopt;
		}
	}

	if (!ValidateReplacementTextureData(rtex))
	{
		Console.Warning("Invalid decoded replacement texture from %s", file.path.c_str());
		return std::nullopt;
	}
	SetReplacementTextureAlphaMinMax(rtex);

	return rtex;
}

void GSTextureReplacements::QueueAsyncReplacementTextureLoad(const std::unique_lock<std::mutex>& cache_lock,
	const TextureName& name, const ReplacementFile& filename, bool mipmap, bool cache_only)
{
	if (cache_lock.mutex() != &s_replacement_texture_cache_mutex)
	{
		Console.Error("Replacement load queue requires the replacement cache mutex.");
		return;
	}
	if (!cache_lock.owns_lock())
	{
		Console.Error("Replacement load queue requires an owned cache lock.");
		return;
	}
	// check the pending list, so we don't queue it up multiple times
	const PendingReplacementLoadMap::const_iterator it = s_pending_async_load_textures.find(name);
	if (it != s_pending_async_load_textures.end())
	{
		if (cache_only)
		{
			return;
		}
		if (!it->second->cache_only)
		{
			return;
		}
		s_pending_async_load_textures.erase(it);
	}

	const std::shared_ptr<const PendingReplacementLoad> request =
		std::make_shared<const PendingReplacementLoad>(PendingReplacementLoad{.cache_only = cache_only});
	s_pending_async_load_textures.emplace(name, request);
	QueueWorkerThreadItem([name, filename, mipmap, request]() {
		{
			const std::unique_lock<std::mutex> lock(s_replacement_texture_cache_mutex);
			const PendingReplacementLoadMap::const_iterator it = s_pending_async_load_textures.find(name);
			if (it == s_pending_async_load_textures.end())
			{
				return;
			}
			if (it->second != request)
			{
				return;
			}
		}
		// actually load the file, this is what will take the time
		std::optional<ReplacementTexture> replacement(LoadReplacementTexture(filename, !mipmap));

		const std::unique_lock<std::mutex> lock(s_replacement_texture_cache_mutex);
		const PendingReplacementLoadMap::const_iterator it = s_pending_async_load_textures.find(name);
		if (it == s_pending_async_load_textures.end())
		{
			return;
		}
		if (it->second != request)
		{
			return;
		}
		if (s_replacement_texture_cache.find(name) != s_replacement_texture_cache.end())
		{
			s_pending_async_load_textures.erase(it);
			return;
		}
		if (!replacement.has_value())
		{
			s_pending_async_load_textures.erase(it);
			return;
		}
		s_replacement_texture_cache.emplace(name, std::move(replacement.value()));
		s_async_loaded_textures.push_back(CompletedReplacementLoad{.name = name, .mipmap = mipmap, .request = request});
	},
		!cache_only);
}

void GSTextureReplacements::PrecacheReplacementTextures()
{
	const std::unique_lock<std::mutex> lock(s_replacement_texture_cache_mutex);

	// predict whether the requests will come with mipmaps
	// TODO: This will be wrong for hw mipmap games like Jak.
	const bool mipmap = GSConfig.HWMipmap || GSConfig.TriFilter == TriFiltering::Forced;

	// pretty simple, just go through the filenames and if any aren't cached, cache them
	for (const std::pair<const TextureName, ReplacementFile>& it : s_replacement_texture_filenames)
	{
		if (s_replacement_texture_cache.find(it.first) != s_replacement_texture_cache.end())
		{
			continue;
		}

		// precaching always goes async.. for now
		QueueAsyncReplacementTextureLoad(lock, it.first, it.second, mipmap, true);
	}
}

void GSTextureReplacements::ClearReplacementTextures()
{
	s_replacement_texture_filenames.clear();
	s_replacement_textures_without_clut_hash.clear();

	const std::unique_lock<std::mutex> lock(s_replacement_texture_cache_mutex);
	s_replacement_texture_cache.clear();
	s_pending_async_load_textures.clear();
	s_async_loaded_textures.clear();
}

GSTexture* GSTextureReplacements::CreateReplacementTexture(const ReplacementTexture& rtex, bool mipmap)
{
	if (!ValidateReplacementTextureData(rtex))
	{
		return nullptr;
	}
	const int width = static_cast<int>(rtex.width);
	const int height = static_cast<int>(rtex.height);

	// can't use generated mipmaps with compressed formats, because they can't be rendered to
	// in the future I guess we could decompress the dds and generate them... but there's no reason that modders can't generate mips in dds
	if (mipmap && GSTexture::IsCompressedFormat(rtex.format) && rtex.mips.empty())
	{
		static bool log_once = false;
		if (!log_once)
		{
			Console.Warning("Disabling autogenerated mipmaps on one or more compressed replacement textures.");
			Host::AddIconOSDMessage("DisablingReplacementAutoGeneratedMipmap", ICON_FA_CIRCLE_EXCLAMATION,
				TRANSLATE_SV("GS", "Disabling autogenerated mipmaps on one or more compressed replacement textures. "
								   "Please generate mipmaps when compressing your textures."),
				Host::OSD_WARNING_DURATION);
			log_once = true;
		}
	}

	std::unique_ptr<GSTexture> tex(g_gs_device->CreateTexture(width, height, static_cast<int>(rtex.mips.size()) + 1, rtex.format));
	if (!tex)
	{
		Console.Error("Failed to create a replacement texture.");
		return nullptr;
	}

	// upload base level
	if (!tex->Update(GSVector4i(0, 0, width, height), rtex.data.data(), static_cast<int>(rtex.pitch)))
	{
		Console.Error("Failed to upload the replacement texture base level.");
		return nullptr;
	}

	// and the mips if they're present in the replacement texture
	for (size_t i = 0; i < rtex.mips.size(); i++)
	{
		const ReplacementTexture::MipData& mip = rtex.mips[i];
		const int layer = static_cast<int>(i) + 1;
		if (!tex->Update(GSVector4i(0, 0, static_cast<int>(mip.width), static_cast<int>(mip.height)),
				mip.data.data(), static_cast<int>(mip.pitch), layer))
		{
			Console.Error("Failed to upload replacement texture mipmap level %d.", layer);
			return nullptr;
		}
	}

	return tex.release();
}

void GSTextureReplacements::ProcessAsyncLoadedTextures()
{
	// this holds the lock while doing the upload, but it should be reasonably quick
	const std::unique_lock<std::mutex> lock(s_replacement_texture_cache_mutex);
	for (const CompletedReplacementLoad& item : s_async_loaded_textures)
	{
		const TextureName& name = item.name;
		const bool mipmap = item.mipmap;
		// no longer pending!
		const PendingReplacementLoadMap::const_iterator pit = s_pending_async_load_textures.find(name);
		if (pit == s_pending_async_load_textures.end())
		{
			continue;
		}
		if (pit->second != item.request)
		{
			continue;
		}
		const bool cache_only = pit->second->cache_only;
		s_pending_async_load_textures.erase(pit);
		if (cache_only)
		{
			continue;
		}

		// we should be in the cache now, lock and loaded
		const std::unordered_map<TextureName, ReplacementTexture>::const_iterator it = s_replacement_texture_cache.find(name);
		if (it == s_replacement_texture_cache.end())
		{
			continue;
		}

		// upload and inject into TC
		GSTexture* tex = CreateReplacementTexture(it->second, mipmap);
		if (tex)
		{
			g_texture_cache->InjectHashCacheTexture(HashCacheKeyFromTextureName(name), tex, it->second.alpha_minmax);
		}
	}
	s_async_loaded_textures.clear();
}

void GSTextureReplacements::DumpTexture(const GSTextureCache::HashCacheKey& hash, const GIFRegTEX0& TEX0,
	const GIFRegTEXA& TEXA, GSTextureCache::SourceRegion region, GSLocalMemory& mem, u32 level)
{
	// check if it's been dumped or replaced already
	const TextureName name(CreateTextureName(hash, level));
	{
		const std::unique_lock<std::mutex> lock(s_dumped_textures_mutex);
		if (s_dumped_textures.find(name) != s_dumped_textures.end() || s_replacement_texture_filenames.find(name) != s_replacement_texture_filenames.end())
		{
			return;
		}

		s_dumped_textures.insert(name);
	}

	// already exists on disk?
	std::string filename(GetDumpFilename(name, level));
	if (filename.empty() || FileSystem::FileExists(filename.c_str()))
	{
		return;
	}

	const std::string_view title(Path::GetFileTitle(filename));
	DevCon.WriteLn("Dumping %ux%u texture '%.*s'.", name.Width(), name.Height(), static_cast<int>(title.size()), title.data());

	// compute width/height
	const GSLocalMemory::psm_t& psm = GSLocalMemory::m_psm[TEX0.PSM];
	const GSVector2i& bs = psm.bs;
	const int tw = region.HasX() ? region.GetWidth() : static_cast<int>(1U << TEX0.TW);
	const int th = region.HasY() ? region.GetHeight() : static_cast<int>(1U << TEX0.TH);
	if (tw <= 0)
	{
		return;
	}
	if (th <= 0)
	{
		return;
	}
	const GSVector4i rect(region.GetRect(tw, th));
	const GSVector4i block_rect(rect.ralign<Align_Outside>(bs));
	const int read_width = block_rect.width();
	const int read_height = block_rect.height();
	if (read_width <= 0)
	{
		return;
	}
	if (read_height <= 0)
	{
		return;
	}
	const u64 row_pitch = static_cast<u64>(read_width) * sizeof(u32);
	if (!std::in_range<int>(row_pitch))
	{
		Console.Error("Texture dump row pitch exceeds the supported range.");
		return;
	}
	const int pitch = static_cast<int>(row_pitch);
	const u64 allocation_size = row_pitch * static_cast<u32>(read_height);
	if (!std::in_range<size_t>(allocation_size))
	{
		Console.Error("Texture dump allocation exceeds the supported range.");
		return;
	}
	const size_t buffer_size = static_cast<size_t>(allocation_size);
	const s64 row_offset = static_cast<s64>(rect.top) - block_rect.top;
	const s64 column_offset = static_cast<s64>(rect.left) - block_rect.left;
	if (row_offset < 0)
	{
		Console.Error("Texture dump row starts outside its aligned rectangle.");
		return;
	}
	if (column_offset < 0)
	{
		Console.Error("Texture dump column starts outside its aligned rectangle.");
		return;
	}
	const u64 image_offset = static_cast<u64>(row_offset) * row_pitch + static_cast<u64>(column_offset) * sizeof(u32);
	if (image_offset > buffer_size)
	{
		Console.Error("Texture dump image starts outside its buffer.");
		return;
	}
	const u64 image_row_bytes = static_cast<u64>(tw) * sizeof(u32);
	if (image_row_bytes > row_pitch)
	{
		Console.Error("Texture dump image row exceeds its aligned pitch.");
		return;
	}
	const u64 image_size = static_cast<u64>(th - 1) * row_pitch + image_row_bytes;
	if (image_size > buffer_size - image_offset)
	{
		Console.Error("Texture dump image exceeds its buffer.");
		return;
	}
	const size_t buffer_offset = static_cast<size_t>(image_offset);

	// use per-texture buffer so we can compress the texture asynchronously and not block the GS thread
	// must be 32 byte aligned for ReadTexture().
	std::shared_ptr<u8[]> buffer(static_cast<u8*>(_aligned_malloc(buffer_size, 32)), &_aligned_free);
	if (!buffer)
	{
		Console.Error("Failed to allocate the texture dump buffer.");
		return;
	}
	psm.rtx(mem, mem.GetOffset(TEX0.TBP0, TEX0.TBW, TEX0.PSM), block_rect, buffer.get(), pitch, TEXA);

	// okay, now we can actually dump it
	QueueWorkerThreadItem([filename = std::move(filename), tw, th, pitch,
							  buffer = std::shared_ptr<const u8[]>(std::move(buffer)), buffer_offset]() {
		if (!SavePNGImage(filename, static_cast<u32>(tw), static_cast<u32>(th), buffer.get() + buffer_offset, static_cast<u32>(pitch)))
		{
			Console.Error(fmt::format("Failed to dump texture to '{}'.", filename));
		}
	},
		false);
}

void GSTextureReplacements::ClearDumpedTextureList()
{
	const std::unique_lock<std::mutex> lock(s_dumped_textures_mutex);
	s_dumped_textures.clear();
}

u32 GSTextureReplacements::GetDumpedTextureCount()
{
	const std::unique_lock<std::mutex> lock(s_dumped_textures_mutex);
	return static_cast<u32>(s_dumped_textures.size());
}

u32 GSTextureReplacements::GetLoadedTextureCount()
{
	const std::unique_lock<std::mutex> lock(s_replacement_texture_cache_mutex);
	return static_cast<u32>(s_replacement_texture_cache.size());
}

////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
// Worker Thread
////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

void GSTextureReplacements::StartWorkerThread()
{
	const std::unique_lock<std::mutex> lock(s_worker_thread_mutex);

	if (s_worker_thread.joinable())
	{
		return;
	}

	s_worker_thread_running = true;
	s_worker_thread = std::thread(WorkerThreadEntryPoint);
}

void GSTextureReplacements::StopWorkerThread()
{
	{
		const std::unique_lock<std::mutex> lock(s_worker_thread_mutex);
		if (!s_worker_thread.joinable())
		{
			return;
		}

		s_worker_thread_running = false;
		s_worker_thread_cv.notify_one();
	}

	s_worker_thread.join();

	// clear out workery-things too
	CancelPendingLoadsAndDumps();
}

void GSTextureReplacements::QueueWorkerThreadItem(std::function<void()> fn, bool high_priority)
{
	pxAssert(s_worker_thread.joinable());

	const std::unique_lock<std::mutex> lock(s_worker_thread_mutex);
	if (!high_priority)
	{
		// Low priority => throw on end.
		s_worker_thread_queue.emplace_back(std::move(fn), false);
	}
	else
	{
		std::deque<std::pair<std::function<void()>, bool>>::reverse_iterator iter = s_worker_thread_queue.rbegin();
		for (; iter != s_worker_thread_queue.rend(); ++iter)
		{
			// Found our first high priority item?
			if (iter->second)
			{
				// Insert after here!
				break;
			}
		}

		if (iter != s_worker_thread_queue.rend())
		{
			// Insert after the last high priority item. Remember base() points to the next element.
			s_worker_thread_queue.insert(iter.base(), std::make_pair(std::move(fn), true));
		}
		else
		{
			// All low-priority => insert at beginning.
			s_worker_thread_queue.emplace_front(std::move(fn), true);
		}
	}

	s_worker_thread_cv.notify_one();
}

void GSTextureReplacements::WorkerThreadEntryPoint()
{
	for (;;)
	{
		{
			std::function<void()> fn;
			{
				std::unique_lock<std::mutex> lock(s_worker_thread_mutex);
				s_worker_thread_cv.wait(lock, []() -> bool {
					return !s_worker_thread_running || !s_worker_thread_queue.empty();
				});
				if (!s_worker_thread_running)
				{
					return;
				}
				fn = std::move(s_worker_thread_queue.front().first);
				s_worker_thread_queue.pop_front();
				s_worker_thread_busy = true;
			}
			fn();
		}
		{
			const std::unique_lock<std::mutex> lock(s_worker_thread_mutex);
			s_worker_thread_busy = false;
		}
		s_worker_thread_idle_cv.notify_all();
	}
}

void GSTextureReplacements::SyncWorkerThread()
{
	std::unique_lock<std::mutex> lock(s_worker_thread_mutex);
	if (!s_worker_thread.joinable())
	{
		return;
	}

	s_worker_thread_idle_cv.wait(lock, []() -> bool {
		return s_worker_thread_queue.empty() && !s_worker_thread_busy;
	});
}

void GSTextureReplacements::CancelPendingLoadsAndDumps()
{
	std::deque<std::pair<std::function<void()>, bool>> cancelled_jobs;
	{
		const std::scoped_lock<std::mutex, std::mutex> lock(s_worker_thread_mutex, s_replacement_texture_cache_mutex);
		s_worker_thread_queue.swap(cancelled_jobs);
		s_async_loaded_textures.clear();
		s_pending_async_load_textures.clear();
	}
	cancelled_jobs.clear();
	s_worker_thread_idle_cv.notify_all();
}

bool GSTextureReplacements::CFile::Read(void* data, size_t amt)
{
	if (!file)
	{
		Console.Error("Replacement texture read requires an open file.");
		return false;
	}
	if (amt == 0)
	{
		return true;
	}
	if (!data)
	{
		Console.Error("Replacement texture read requires a destination buffer.");
		return false;
	}
	return std::fread(data, 1, amt, file) == amt;
}

bool GSTextureReplacements::CFile::Seek(size_t offset)
{
	if (!file)
	{
		Console.Error("Replacement texture seek requires an open file.");
		return false;
	}
	if (!std::in_range<s64>(offset))
	{
		Console.Error("Replacement texture seek offset exceeds the supported range.");
		return false;
	}
	return FileSystem::FSeek64(file, static_cast<s64>(offset), SEEK_SET) == 0;
}

s64 GSTextureReplacements::CFile::Size()
{
	return FileSystem::FSize64(file);
}

bool GSTextureReplacements::MemoryFile::Read(void* data, size_t amt)
{
	if (pos > len)
	{
		Console.Error("Replacement texture memory position exceeds its buffer.");
		return false;
	}
	if (amt > len - pos)
	{
		return false;
	}
	if (amt == 0)
	{
		return true;
	}
	if (!buffer)
	{
		Console.Error("Replacement texture memory read requires a source buffer.");
		return false;
	}
	if (!data)
	{
		Console.Error("Replacement texture memory read requires a destination buffer.");
		return false;
	}
	memcpy(data, static_cast<const u8*>(buffer) + pos, amt);
	pos += amt;
	return true;
}

bool GSTextureReplacements::MemoryFile::Seek(size_t offset)
{
	if (offset > len)
	{
		return false;
	}
	pos = offset;
	return true;
}

s64 GSTextureReplacements::MemoryFile::Size()
{
	if (!std::in_range<s64>(len))
	{
		Console.Error("Replacement texture memory size exceeds the supported range.");
		return -1;
	}
	return static_cast<s64>(len);
}
