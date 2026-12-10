// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "ChdFileReader.h"

#include "common/Assertions.h"
#include "common/Console.h"
#include "common/Error.h"
#include "common/FileSystem.h"
#include "common/Path.h"
#include "common/ProgressCallback.h"
#include "common/ScopedGuard.h"
#include "common/StringUtil.h"

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "libchdr/chd.h"
#include "fmt/format.h"

static constexpr u32 MAX_PARENTS = 32; // Surely someone wouldn't be insane enough to go beyond this...
namespace
{
	static constexpr u32 CHD_TRACK_TAG = (u32{'C'} << 24U) | (u32{'H'} << 16U) | (u32{'T'} << 8U) | u32{'R'};
	static constexpr u32 CHD_TRACK_V2_TAG = (u32{'C'} << 24U) | (u32{'H'} << 16U) | (u32{'T'} << 8U) | u32{'2'};

	enum class ChdTrackMetadataVersion : u8
	{
		Legacy,
		Version2
	};

	struct ChdTrackMetadata
	{
		int track_num = 0;
		int frames = 0;
		int pregap_frames = 0;
		int postgap_frames = 0;
		std::string_view type;
		std::string_view subtype;
		std::string_view pregap_type;
		std::string_view pregap_subtype;
	};

	struct ChdMetadataRequest
	{
		chd_file& file;
		const u32 tag;
		const u32 index;
	};

	static chd_error ReadChdTrackText(const ChdMetadataRequest& request, std::string& text)
	{
		static constexpr u32 INITIAL_CAPACITY = 256;
		text.resize(INITIAL_CAPACITY);
		u32 metadata_length = 0;
		const chd_error result = chd_get_metadata(&request.file, request.tag, request.index, text.data(), INITIAL_CAPACITY,
			&metadata_length, nullptr, nullptr);
		switch (result)
		{
			case CHDERR_NONE:
			{
				break;
			}
			default:
			{
				return result;
			}
		}
		if (metadata_length > text.size())
		{
			const u32 capacity = metadata_length;
			text.resize(capacity);
			const chd_error read_result = chd_get_metadata(&request.file, request.tag, request.index, text.data(), capacity,
				&metadata_length, nullptr, nullptr);
			switch (read_result)
			{
				case CHDERR_NONE:
				{
					break;
				}
				default:
				{
					return read_result;
				}
			}
		}
		if (metadata_length > text.size())
		{
			return CHDERR_INVALID_METADATA_SIZE;
		}
		text.resize(metadata_length);
		const size_t terminator = text.find('\0');
		if (terminator != std::string::npos)
		{
			text.resize(terminator);
		}
		return CHDERR_NONE;
	}

	static void SkipChdMetadataWhitespace(std::string_view& text)
	{
		const size_t first = text.find_first_not_of(" \t\n\r\f\v");
		if (first == std::string_view::npos)
		{
			text.remove_prefix(text.size());
			return;
		}
		text.remove_prefix(first);
	}

	static bool ReadChdMetadataInteger(std::string_view& text, const std::string_view label, int& output)
	{
		if (!text.starts_with(label))
		{
			return false;
		}
		text.remove_prefix(label.size());
		SkipChdMetadataWhitespace(text);
		if (text.starts_with('+'))
		{
			text.remove_prefix(1);
			if (text.starts_with('-'))
			{
				return false;
			}
		}
		if (text.empty())
		{
			return false;
		}
		int value = 0;
		const std::from_chars_result result = std::from_chars(text.data(), text.data() + text.size(), value);
		// from_chars success is zero, which has no named std::errc enumerator.
		switch (static_cast<int>(result.ec))
		{
			case 0:
			{
				break;
			}
			default:
			{
				return false;
			}
		}
		if (value < 0)
		{
			return false;
		}
		text.remove_prefix(static_cast<size_t>(result.ptr - text.data()));
		SkipChdMetadataWhitespace(text);
		output = value;
		return true;
	}

	static bool ReadChdMetadataWord(std::string_view& text, const std::string_view label, std::string_view& output)
	{
		if (!text.starts_with(label))
		{
			return false;
		}
		text.remove_prefix(label.size());
		SkipChdMetadataWhitespace(text);
		if (text.empty())
		{
			return false;
		}
		const size_t end = text.find_first_of(" \t\n\r\f\v");
		output = text.substr(0, end);
		text.remove_prefix(output.size());
		SkipChdMetadataWhitespace(text);
		return true;
	}

	static bool ParseChdTrackMetadata(std::string_view text, const ChdTrackMetadataVersion version, ChdTrackMetadata& track)
	{
		if (!ReadChdMetadataInteger(text, "TRACK:", track.track_num))
		{
			return false;
		}
		if (!ReadChdMetadataWord(text, "TYPE:", track.type))
		{
			return false;
		}
		if (!ReadChdMetadataWord(text, "SUBTYPE:", track.subtype))
		{
			return false;
		}
		if (!ReadChdMetadataInteger(text, "FRAMES:", track.frames))
		{
			return false;
		}
		switch (version)
		{
			case ChdTrackMetadataVersion::Legacy:
			{
				return true;
			}
			case ChdTrackMetadataVersion::Version2:
			{
				if (!ReadChdMetadataInteger(text, "PREGAP:", track.pregap_frames))
				{
					return false;
				}
				if (!ReadChdMetadataWord(text, "PGTYPE:", track.pregap_type))
				{
					return false;
				}
				if (!ReadChdMetadataWord(text, "PGSUB:", track.pregap_subtype))
				{
					return false;
				}
				return ReadChdMetadataInteger(text, "POSTGAP:", track.postgap_frames);
			}
			default:
			{
				return false;
			}
		}
	}

	struct CachedChdHeader
	{
		std::string filename;
		chd_header header;
	};
	using ChdHashCache = std::vector<CachedChdHeader>;
	static ChdHashCache s_chd_hash_cache;
	static std::recursive_mutex s_chd_hash_cache_mutex;
} // namespace

// Provides an implementation of core_file which allows us to control if the underlying FILE handle is freed.
// Additionally, this class allows greater control and feedback while precaching CHD files.
// The opener owns the wrapper until libchdr successfully opens the relevant chd_file.
// A failed open can close the core callback or reject it before taking ownership.
class ChdCoreFileWrapper
{
public:
	ChdCoreFileWrapper(const ChdCoreFileWrapper&) = delete;
	ChdCoreFileWrapper& operator=(const ChdCoreFileWrapper&) = delete;

private:
	core_file m_core{};
	std::FILE* m_file;
	bool m_owned_by_chd = false;
	bool m_core_closed = false;
	ChdCoreFileWrapper* const m_parent;
	std::unique_ptr<u8[]> m_file_cache;
	s64 m_file_cache_size = 0;
	s64 m_file_cache_pos = 0;

public:
	ChdCoreFileWrapper(std::FILE* const file, ChdCoreFileWrapper* const parent)
		: m_file{file}
		, m_parent{parent}
	{
		m_core.argp = this;
		m_core.fsize = FSize;
		m_core.fread = FRead;
		m_core.fclose = FClose;
		m_core.fseek = FSeek;
	}

	~ChdCoreFileWrapper()
	{
		if (CloseBackingFile() != 0)
		{
			ReportBackingFileCloseError(errno);
		}
	}

	core_file* GetCoreFile()
	{
		return &m_core;
	}

	static ChdCoreFileWrapper* FromCoreFile(core_file* file)
	{
		return static_cast<ChdCoreFileWrapper*>(file->argp);
	}

	void TakeFileOwnership(FileSystem::ManagedCFilePtr file) noexcept
	{
		m_file = file.release();
		m_owned_by_chd = true;
	}

	bool WasClosedByChd() const noexcept
	{
		return m_core_closed;
	}

	struct PrecacheFile
	{
		ChdCoreFileWrapper& owner;
		const s64 size;
		const s64 position;
		std::unique_ptr<u8[]> data;
	};

	struct PrecachePlan
	{
		std::vector<PrecacheFile> files;
		u64 total_size = 0;
	};

	bool PreparePrecache(PrecachePlan& plan, Error* const error)
	{
		for (ChdCoreFileWrapper* wrapper = this; wrapper != nullptr; wrapper = wrapper->m_parent)
		{
			if (wrapper->m_file_cache)
			{
				continue;
			}
			if (!wrapper->m_file)
			{
				Console.Error("CHD precache has no backing file.");
				Error::SetStringView(error, "CHD precache has no backing file.");
				return false;
			}

			errno = 0;
			const s64 position = FileSystem::FTell64(wrapper->m_file);
			if (position < 0)
			{
				const int error_code = (errno != 0) ? errno : EIO;
				Console.Error("Failed to determine CHD precache file position.");
				Error::SetErrno(error, "Failed to determine file position: ", error_code);
				return false;
			}

			errno = 0;
			const s64 size = FileSystem::FSize64(wrapper->m_file);
			const int size_error = (errno != 0) ? errno : EIO;
			errno = 0;
			if (FileSystem::FSeek64(wrapper->m_file, position, SEEK_SET) != 0)
			{
				const int error_code = (errno != 0) ? errno : EIO;
				Console.Error("Failed to restore CHD precache position after sizing.");
				Error::SetErrno(error, "Failed to restore file position after sizing: ", error_code);
				return false;
			}
			if (size < 0)
			{
				Console.Error("Failed to determine CHD precache file size.");
				Error::SetErrno(error, "Failed to determine file size: ", size_error);
				return false;
			}
			if (size == 0)
			{
				Console.Error("CHD precache file is empty.");
				Error::SetStringView(error, "CHD precache file is empty.");
				return false;
			}
			if (!std::in_range<size_t>(size))
			{
				Console.Error("CHD precache file exceeds the addressable size.");
				Error::SetStringView(error, "CHD precache file exceeds the addressable size.");
				return false;
			}
			const u64 file_size = static_cast<u64>(size);
			if (file_size > static_cast<u64>(std::numeric_limits<s64>::max()) - plan.total_size)
			{
				Console.Error("CHD precache parent chain exceeds the supported size.");
				Error::SetStringView(error, "CHD precache parent chain exceeds the supported size.");
				return false;
			}

			plan.files.push_back(PrecacheFile{*wrapper, size, position, nullptr});
			plan.total_size += file_size;
		}
		return true;
	}

	static bool Precache(PrecachePlan& plan, ProgressCallback& progress, Error* const error)
	{
		progress.SetProgressRange(PRECACHE_PROGRESS_RANGE);
		if (plan.files.empty())
		{
			progress.SetProgressValue(PRECACHE_PROGRESS_RANGE);
			return true;
		}

		u64 completed_size = 0;
		for (PrecacheFile& file : plan.files)
		{
			if (progress.IsCancelled())
			{
				Error::SetStringView(error, "CHD precaching was cancelled.");
				return false;
			}
			file.data = std::make_unique_for_overwrite<u8[]>(static_cast<size_t>(file.size));
			if (!ReadPrecacheFile(file, progress, PrecacheProgress{completed_size, plan.total_size}, error))
			{
				return false;
			}
			completed_size += static_cast<u64>(file.size);
		}
		if (progress.IsCancelled())
		{
			Error::SetStringView(error, "CHD precaching was cancelled.");
			return false;
		}

		for (PrecacheFile& file : plan.files)
		{
			file.owner.m_file_cache = std::move(file.data);
			file.owner.m_file_cache_size = file.size;
			file.owner.m_file_cache_pos = file.position;
		}

		int close_error = 0;
		for (const PrecacheFile& file : plan.files)
		{
			std::FILE* const stream = std::exchange(file.owner.m_file, nullptr);
			if (!file.owner.m_owned_by_chd)
			{
				continue;
			}
			errno = 0;
			if (std::fclose(stream) == 0)
			{
				continue;
			}
			const int error_code = (errno != 0) ? errno : EIO;
			std::fprintf(stderr, "Failed to close CHD backing file after precaching (errno %d).\n", error_code);
			if (close_error == 0)
			{
				close_error = error_code;
			}
		}
		if (close_error != 0)
		{
			Error::SetErrno(error, "CHD data is cached, but closing a backing file failed: ", close_error);
			return false;
		}
		return true;
	}

private:
	int CloseBackingFile() noexcept
	{
		if (!m_owned_by_chd)
		{
			return 0;
		}
		std::FILE* const file = std::exchange(m_file, nullptr);
		if (!file)
		{
			return 0;
		}
		errno = 0;
		if (std::fclose(file) == 0)
		{
			return 0;
		}
		errno = (errno != 0) ? errno : EIO;
		return EOF;
	}

	static void ReportBackingFileCloseError(const int error_code) noexcept
	{
		std::fprintf(stderr, "Failed to close CHD backing file (errno %d).\n", error_code);
		errno = error_code;
	}

	static constexpr u32 PRECACHE_PROGRESS_RANGE = 100;
	static constexpr size_t PRECACHE_READ_CHUNK_SIZE = size_t{16} * 1024 * 1024;

	struct PrecacheProgress
	{
		const u64 completed;
		const u64 total;
	};

	static u32 GetPrecacheProgress(const PrecacheProgress& progress)
	{
		if (progress.completed >= progress.total)
		{
			return PRECACHE_PROGRESS_RANGE;
		}
		const u64 distance = progress.total - progress.completed;
		u64 remainder = 0;
		u32 percent = 0;
		// Repeated modular addition avoids multiplying file sizes by the percentage range.
		for (u32 step = 0; step < PRECACHE_PROGRESS_RANGE; step++)
		{
			if (remainder < distance)
			{
				remainder += progress.completed;
				continue;
			}
			remainder -= distance;
			percent++;
		}
		return percent;
	}

	static bool ReadPrecacheData(const PrecacheFile& file, ProgressCallback& progress,
		const PrecacheProgress& completed, Error* const error)
	{
		errno = 0;
		if (FileSystem::FSeek64(file.owner.m_file, 0, SEEK_SET) != 0)
		{
			const int error_code = (errno != 0) ? errno : EIO;
			Console.Error("Failed to seek CHD backing file for precaching.");
			Error::SetErrno(error, "Failed to seek file for precaching: ", error_code);
			return false;
		}

		const size_t length = static_cast<size_t>(file.size);
		size_t done = 0;
		while (done < length)
		{
			if (progress.IsCancelled())
			{
				Error::SetStringView(error, "CHD precaching was cancelled.");
				return false;
			}
			const size_t read_size = std::min(length - done, PRECACHE_READ_CHUNK_SIZE);
			errno = 0;
			const size_t bytes_read = std::fread(file.data.get() + done, 1, read_size, file.owner.m_file);
			if (bytes_read != read_size)
			{
				const int error_code = (errno != 0) ? errno : EIO;
				Console.Error("Failed to read complete CHD precache file data (errno %d).", error_code);
				Error::SetErrno(error, "Failed to read complete file data: ", error_code);
				return false;
			}
			done += bytes_read;
			progress.SetProgressValue(GetPrecacheProgress(PrecacheProgress{completed.completed + done, completed.total}));
		}
		return true;
	}

	static bool ReadPrecacheFile(const PrecacheFile& file, ProgressCallback& progress,
		const PrecacheProgress& completed, Error* const error)
	{
		int restore_error = 0;
		auto restore_position = [&file, &restore_error]() noexcept {
			errno = 0;
			if (FileSystem::FSeek64(file.owner.m_file, file.position, SEEK_SET) == 0)
			{
				return;
			}
			restore_error = (errno != 0) ? errno : EIO;
			std::fprintf(stderr, "Failed to restore CHD precache file position (errno %d).\n", restore_error);
		};
		ScopedGuard<decltype(restore_position)> position_guard(std::move(restore_position));
		const bool read_success = ReadPrecacheData(file, progress, completed, error);
		position_guard.Run();
		if (restore_error != 0)
		{
			Error::SetErrno(error, "Failed to restore file position after precaching: ", restore_error);
			return false;
		}
		return read_success;
	}

	static void ReportCachedIOError(const char* const cause, const int error_code)
	{
		std::fprintf(stderr, "CHD cached IO rejected: %s\n", cause);
		errno = error_code;
	}

	static u64 FSize(core_file* const file)
	{
		const ChdCoreFileWrapper* const fileWrapper = FromCoreFile(file);
		if (!fileWrapper->m_file_cache)
		{
			return static_cast<u64>(FileSystem::FSize64(fileWrapper->m_file));
		}
		return static_cast<u64>(fileWrapper->m_file_cache_size);
	}

	static size_t FRead(void* const buffer, const size_t elmSize, const size_t elmCount, core_file* const file)
	{
		if (elmSize == 0)
		{
			return 0;
		}
		if (elmCount == 0)
		{
			return 0;
		}
		if (!buffer)
		{
			ReportCachedIOError("read destination is null; skipping read.", EINVAL);
			return 0;
		}
		if (elmCount > std::numeric_limits<size_t>::max() / elmSize)
		{
			ReportCachedIOError("read extent exceeds size_t; skipping read.", EOVERFLOW);
			return 0;
		}

		ChdCoreFileWrapper* const fileWrapper = FromCoreFile(file);
		if (!fileWrapper->m_file_cache)
		{
			if (!fileWrapper->m_file)
			{
				ReportCachedIOError("backing stream is absent; skipping read.", EBADF);
				return 0;
			}
			return std::fread(buffer, elmSize, elmCount, fileWrapper->m_file);
		}
		if (fileWrapper->m_file_cache_size < 0)
		{
			ReportCachedIOError("cache length is negative; skipping read.", EINVAL);
			return 0;
		}
		if (!std::in_range<size_t>(fileWrapper->m_file_cache_size))
		{
			ReportCachedIOError("cache length exceeds size_t; skipping read.", EOVERFLOW);
			return 0;
		}
		if (fileWrapper->m_file_cache_pos < 0)
		{
			ReportCachedIOError("cache cursor is negative; skipping read.", EINVAL);
			return 0;
		}
		if (fileWrapper->m_file_cache_pos >= fileWrapper->m_file_cache_size)
		{
			return 0;
		}

		const size_t available = static_cast<size_t>(fileWrapper->m_file_cache_size - fileWrapper->m_file_cache_pos);
		const size_t bytes = std::min(elmSize * elmCount, available);
		const size_t position = static_cast<size_t>(fileWrapper->m_file_cache_pos);
		std::memcpy(buffer, fileWrapper->m_file_cache.get() + position, bytes);
		fileWrapper->m_file_cache_pos += static_cast<s64>(bytes);
		return bytes / elmSize;
	}

	static int FClose(core_file* const file)
	{
		ChdCoreFileWrapper* const wrapper = FromCoreFile(file);
		wrapper->m_core_closed = true;
		if (!wrapper->m_owned_by_chd)
		{
			return 0;
		}
		const int close_result = wrapper->CloseBackingFile();
		const int error_code = errno;
		delete wrapper;
		if (close_result != 0)
		{
			ReportBackingFileCloseError(error_code);
		}
		return close_result;
	}

	static int FSeek(core_file* const file, const int64_t offset, const int whence)
	{
		ChdCoreFileWrapper* const fileWrapper = FromCoreFile(file);
		if (!fileWrapper->m_file_cache)
		{
			if (!fileWrapper->m_file)
			{
				ReportCachedIOError("backing stream is absent; skipping seek.", EBADF);
				return -1;
			}
			return FileSystem::FSeek64(fileWrapper->m_file, offset, whence);
		}

		s64 base = 0;
		switch (whence)
		{
			case SEEK_SET:
			{
				break;
			}
			case SEEK_CUR:
			{
				base = fileWrapper->m_file_cache_pos;
				break;
			}
			case SEEK_END:
			{
				base = fileWrapper->m_file_cache_size;
				break;
			}
			default:
			{
				ReportCachedIOError("seek origin is invalid; cursor unchanged.", EINVAL);
				return -1;
			}
		}
		if (base < 0)
		{
			ReportCachedIOError("seek base is negative; cursor unchanged.", EINVAL);
			return -1;
		}
		if (offset > 0)
		{
			if (base > std::numeric_limits<s64>::max() - offset)
			{
				ReportCachedIOError("seek target exceeds signed range; cursor unchanged.", EOVERFLOW);
				return -1;
			}
		}
		if (offset < -base)
		{
			ReportCachedIOError("seek target is before the file start; cursor unchanged.", EINVAL);
			return -1;
		}

		fileWrapper->m_file_cache_pos = base + offset;
		return 0;
	}
};

ChdFileReader::ChdFileReader() = default;

ChdFileReader::~ChdFileReader()
{
	pxAssert(!ChdFile);
}

static bool IsHeaderParentCHD(const chd_header& header, const chd_header& parent_header)
{
	static const u8 nullmd5[CHD_MD5_BYTES]{};
	static const u8 nullsha1[CHD_SHA1_BYTES]{};

	// Check MD5 if it isn't empty.
	if (std::memcmp(nullmd5, header.parentmd5, CHD_MD5_BYTES) != 0 &&
		std::memcmp(nullmd5, parent_header.md5, CHD_MD5_BYTES) != 0 &&
		std::memcmp(parent_header.md5, header.parentmd5, CHD_MD5_BYTES) != 0)
	{
		return false;
	}

	// Check SHA1 if it isn't empty.
	if (std::memcmp(nullsha1, header.parentsha1, CHD_SHA1_BYTES) != 0 &&
		std::memcmp(nullsha1, parent_header.sha1, CHD_SHA1_BYTES) != 0 &&
		std::memcmp(parent_header.sha1, header.parentsha1, CHD_SHA1_BYTES) != 0)
	{
		return false;
	}

	return true;
}

static chd_file* OpenCHD(const std::string& filename, FileSystem::ManagedCFilePtr fp, Error* error, u32 recursion_level)
{
	chd_file* chd = nullptr;
	std::unique_ptr<ChdCoreFileWrapper> core_wrapper = std::make_unique<ChdCoreFileWrapper>(fp.get(), nullptr);
	const chd_error err = chd_open_core_file(core_wrapper->GetCoreFile(), CHD_OPEN_READ, nullptr, &chd);
	switch (err)
	{
		case CHDERR_NONE:
		{
			core_wrapper.release()->TakeFileOwnership(std::move(fp));
			return chd;
		}
		case CHDERR_REQUIRES_PARENT:
		{
			break;
		}
		default:
		{
			Console.Error(fmt::format("Failed to open CHD '{}': {}", filename, chd_error_string(err)));
			Error::SetString(error, chd_error_string(err));
			return nullptr;
		}
	}

	if (recursion_level >= MAX_PARENTS)
	{
		Console.Error(fmt::format("Failed to open CHD '{}': Too many parent files", filename));
		Error::SetString(error, "Too many parent files");
		return nullptr;
	}

	// Need to get the sha1 to look for.
	chd_header header;
	const chd_error header_error = chd_read_header_file(fp.get(), &header);
	switch (header_error)
	{
		case CHDERR_NONE:
		{
			break;
		}
		default:
		{
			Console.Error(fmt::format("Failed to read CHD header '{}': {}", filename, chd_error_string(header_error)));
			Error::SetString(error, chd_error_string(header_error));
			return nullptr;
		}
	}

	// Find a chd with a matching sha1 in the same directory.
	// Have to do *.* and filter on the extension manually because Linux is case sensitive.
	chd_file* parent_chd = nullptr;
	auto close_parent = [&parent_chd]() noexcept {
		if (!parent_chd)
		{
			return;
		}
		chd_close(parent_chd);
	};
	ScopedGuard<decltype(close_parent)> parent_guard(std::move(close_parent));
	const std::string parent_dir(Path::GetDirectory(filename));
	const std::unique_lock<std::recursive_mutex> hash_cache_lock(s_chd_hash_cache_mutex);

	// Memoize which hashes came from what files, to avoid reading them repeatedly.
	for (ChdHashCache::const_iterator it = s_chd_hash_cache.cbegin(); it != s_chd_hash_cache.cend(); ++it)
	{
		if (!StringUtil::compareNoCase(parent_dir, Path::GetDirectory(it->filename)))
		{
			continue;
		}

		if (!IsHeaderParentCHD(header, it->header))
		{
			continue;
		}

		// Re-check the header, it might have changed since we last opened.
		chd_header parent_header;
		FileSystem::ManagedCFilePtr parent_fp = FileSystem::OpenManagedSharedCFile(FileSystem::SharedFileOpenRequest{.filename = it->filename.c_str(), .mode = "rb", .share_mode = FileSystem::FileShareMode::DenyWrite});
		if (!parent_fp)
		{
			break;
		}
		switch (chd_read_header_file(parent_fp.get(), &parent_header))
		{
			case CHDERR_NONE:
			{
				if (!IsHeaderParentCHD(header, parent_header))
				{
					break;
				}
				// Copy before the recursive open can invalidate the cache iterator.
				const std::string filename_to_open = it->filename;
				parent_chd = OpenCHD(filename_to_open, std::move(parent_fp), error, recursion_level + 1);
				if (!parent_chd)
				{
					break;
				}
				Console.WriteLn(
					fmt::format("Using parent CHD '{}' from cache for '{}'.", Path::GetFileName(filename_to_open), Path::GetFileName(filename)));
				break;
			}
			default:
			{
				break;
			}
		}

		// No point checking any others. Since we recursively call OpenCHD(), the iterator is invalidated anyway.
		break;
	}
	if (!parent_chd)
	{
		// Look for files in the same directory as the chd.
		FileSystem::FindResultsArray parent_files;
		static constexpr u32 PARENT_SEARCH_FLAGS = static_cast<u32>(FILESYSTEM_FIND_FILES) |
		                                           static_cast<u32>(FILESYSTEM_FIND_HIDDEN_FILES) | static_cast<u32>(FILESYSTEM_FIND_KEEP_ARRAY);
		FileSystem::FindFiles(
			parent_dir.c_str(), "*.*", PARENT_SEARCH_FLAGS, &parent_files);
		for (FILESYSTEM_FIND_DATA& fd : parent_files)
		{
			if (!StringUtil::EndsWithNoCase(Path::GetExtension(fd.FileName), "chd"))
			{
				continue;
			}

			// Re-check the header, it might have changed since we last opened.
			chd_header parent_header;
			FileSystem::ManagedCFilePtr parent_fp = FileSystem::OpenManagedSharedCFile(FileSystem::SharedFileOpenRequest{.filename = fd.FileName.c_str(), .mode = "rb", .share_mode = FileSystem::FileShareMode::DenyWrite});
			if (!parent_fp)
			{
				continue;
			}
			switch (chd_read_header_file(parent_fp.get(), &parent_header))
			{
				case CHDERR_NONE:
				{
					break;
				}
				default:
				{
					continue;
				}
			}

			// Don't duplicate in the cache. But update it, in case the file changed.
			const ChdHashCache::iterator cache_it = std::find_if(s_chd_hash_cache.begin(), s_chd_hash_cache.end(), [&fd](const CachedChdHeader& entry) { return entry.filename == fd.FileName; });
			if (cache_it != s_chd_hash_cache.end())
			{
				std::memcpy(&cache_it->header, &parent_header, sizeof(parent_header));
			}
			else
			{
				s_chd_hash_cache.push_back(CachedChdHeader{.filename = fd.FileName, .header = parent_header});
			}

			if (!IsHeaderParentCHD(header, parent_header))
			{
				continue;
			}

			// Match! Open this one.
			parent_chd = OpenCHD(fd.FileName, std::move(parent_fp), error, recursion_level + 1);
			if (parent_chd)
			{
				Console.WriteLn(fmt::format("Using parent CHD '{}' for '{}'.", Path::GetFileName(fd.FileName), Path::GetFileName(filename)));
				break;
			}
		}
	}
	if (!parent_chd)
	{
		Console.Error(fmt::format("Failed to open CHD '{}': Failed to find parent CHD, it must be in the same directory.", filename));
		Error::SetString(error, "Failed to find parent CHD, it must be in the same directory.");
		return nullptr;
	}

	core_wrapper = std::make_unique<ChdCoreFileWrapper>(fp.get(), ChdCoreFileWrapper::FromCoreFile(chd_core_file(parent_chd)));
	// Now try re-opening with the parent.
	const chd_error parent_error = chd_open_core_file(core_wrapper->GetCoreFile(), CHD_OPEN_READ, parent_chd, &chd);
	if (core_wrapper->WasClosedByChd())
	{
		parent_guard.Cancel();
	}
	switch (parent_error)
	{
		case CHDERR_NONE:
		{
			parent_guard.Cancel();
			core_wrapper.release()->TakeFileOwnership(std::move(fp));
			return chd;
		}
		default:
		{
			Console.Error(fmt::format("Failed to open CHD '{}': {}", filename, chd_error_string(parent_error)));
			Error::SetString(error, chd_error_string(parent_error));
			return nullptr;
		}
	}
}

bool ChdFileReader::Open2(std::string filename, Error* error)
{
	Close2();

	m_filename = std::move(filename);

	FileSystem::ManagedCFilePtr fp = FileSystem::OpenManagedSharedCFile(FileSystem::SharedFileOpenRequest{.filename = m_filename.c_str(), .mode = "rb", .share_mode = FileSystem::FileShareMode::DenyWrite}, error);
	if (!fp)
	{
		return false;
	}

	ChdFile = OpenCHD(m_filename, std::move(fp), error, 0);
	if (!ChdFile)
	{
		return false;
	}

	auto close_on_failure = [this]() noexcept { Close2(); };
	ScopedGuard<decltype(close_on_failure)> open_guard(std::move(close_on_failure));
	const chd_header* const header = chd_get_header(ChdFile);
	if (header->unitbytes == 0)
	{
		Console.Error("CHD sector size is zero.");
		Error::SetStringView(error, "CHD sector size is zero.");
		return false;
	}
	if (!std::in_range<int>(header->unitbytes))
	{
		Console.Error("CHD sector size exceeds the reader's supported range.");
		Error::SetStringView(error, "CHD sector size exceeds the reader's supported range.");
		return false;
	}
	if (header->hunkbytes == 0)
	{
		Console.Error("CHD hunk size is zero.");
		Error::SetStringView(error, "CHD hunk size is zero.");
		return false;
	}
	if (!std::in_range<int>(header->hunkbytes))
	{
		Console.Error("CHD hunk size exceeds the reader's supported range.");
		Error::SetStringView(error, "CHD hunk size exceeds the reader's supported range.");
		return false;
	}
	if ((header->hunkbytes % header->unitbytes) != 0)
	{
		Console.Error("CHD hunk size is not a whole number of sectors.");
		Error::SetStringView(error, "CHD hunk size is not a whole number of sectors.");
		return false;
	}
	// The file size in the header is incorrect, each track gets padded to a multiple of 4 frames.
	// (see chdman.cpp from MAME). Instead, we pull the real frame count from the TOC.
	u64 total_frames = 0;
	if (!ParseTOC(&total_frames))
	{
		Console.Warning("Failed to parse CHD TOC, file size may be incorrect.");
		total_frames = header->unitcount;
	}
	if (total_frames > std::numeric_limits<u64>::max() / header->unitbytes)
	{
		Console.Error("CHD frame count exceeds the supported byte extent.");
		Error::SetStringView(error, "CHD frame count exceeds the supported byte extent.");
		return false;
	}
	hunk_size = header->hunkbytes;
	// CHD likes to use full 2448 byte blocks, but keeps the +24 offset of source ISOs.
	// Trim blocks to fit the 2448 byte buffers used by the rest of PCSX2.
	m_internalBlockSize = static_cast<int>(header->unitbytes);
	file_size = total_frames * static_cast<u64>(header->unitbytes);
	open_guard.Cancel();
	return true;
}

bool ChdFileReader::Precache2(ProgressCallback* const progress, Error* const error)
{
	if (!ChdFile)
	{
		Console.Error("Cannot precache a CHD file which is not open.");
		Error::SetStringView(error, "Cannot precache a CHD file which is not open.");
		return false;
	}
	ChdCoreFileWrapper* const file_wrapper = ChdCoreFileWrapper::FromCoreFile(chd_core_file(ChdFile));
	ChdCoreFileWrapper::PrecachePlan plan;
	if (!file_wrapper->PreparePrecache(plan, error))
	{
		return false;
	}
	if (!plan.files.empty() && !CheckAvailableMemoryForPrecaching(plan.total_size, error))
	{
		return false;
	}
	return ChdCoreFileWrapper::Precache(plan, *progress, error);
}

ThreadedFileReader::Chunk ChdFileReader::ChunkForOffset(const u64 offset)
{
	Chunk chunk{};
	chunk.chunkID = -1;
	if (offset >= file_size)
	{
		return chunk;
	}
	if (hunk_size == 0)
	{
		Console.Error("Cannot locate a CHD chunk with zero hunk size.");
		return chunk;
	}
	const u64 chunk_id = offset / hunk_size;
	if (!std::in_range<u32>(chunk_id))
	{
		Console.Error("CHD chunk index exceeds libchdr's supported range.");
		return chunk;
	}
	chunk.chunkID = static_cast<s64>(chunk_id);
	chunk.length = hunk_size;
	chunk.offset = offset - (offset % hunk_size);
	return chunk;
}

int ChdFileReader::ReadChunk(void* const dst, const s64 chunkID)
{
	if (chunkID < 0)
	{
		return -1;
	}

	if (!ChdFile)
	{
		Console.Error("Cannot read a CHD chunk when the file is closed.");
		return 0;
	}
	if (!dst)
	{
		Console.Error("Cannot read a CHD chunk into a null destination.");
		return 0;
	}
	if (!std::in_range<u32>(chunkID))
	{
		Console.Error("CHD chunk index exceeds libchdr's supported range.");
		return 0;
	}
	if (hunk_size == 0)
	{
		Console.Error("Cannot read a CHD chunk with zero hunk size.");
		return 0;
	}
	if (!std::in_range<int>(hunk_size))
	{
		Console.Error("CHD chunk size exceeds the reader's supported return range.");
		return 0;
	}
	const chd_error error = chd_read(ChdFile, static_cast<u32>(chunkID), dst);
	switch (error)
	{
		case CHDERR_NONE:
		{
			return static_cast<int>(hunk_size);
		}
		default:
		{
			Console.Error("CDVD: chd_read returned error: %s", chd_error_string(error));
			return 0;
		}
	}
}

void ChdFileReader::Close2()
{
	chd_file* const file = std::exchange(ChdFile, nullptr);
	file_size = 0;
	hunk_size = 0;
	m_internalBlockSize = 0;
	if (!file)
	{
		return;
	}
	chd_close(file);
}

u32 ChdFileReader::GetBlockCount() const
{
	if (!ChdFile)
	{
		return 0;
	}
	if (m_internalBlockSize <= 0)
	{
		Console.Error("Cannot count CHD blocks with an invalid sector size.");
		return 0;
	}
	if (file_size <= m_dataoffset)
	{
		return 0;
	}
	const u64 blocks = (file_size - m_dataoffset) / static_cast<u64>(m_internalBlockSize);
	if (!std::in_range<u32>(blocks))
	{
		Console.Error("CHD block count exceeds the reader's supported range.");
		return 0;
	}
	return static_cast<u32>(blocks);
}

bool ChdFileReader::ParseTOC(u64* out_frame_count)
{
	u64 total_frames = 0;
	bool found_first_track = false;

	for (u64 search_index = 0; search_index <= std::numeric_limits<u32>::max(); search_index++)
	{
		const u32 index = static_cast<u32>(search_index);
		std::string metadata_text;
		ChdTrackMetadataVersion version = ChdTrackMetadataVersion::Version2;
		const chd_error result = ReadChdTrackText(ChdMetadataRequest{.file = *ChdFile, .tag = CHD_TRACK_V2_TAG, .index = index}, metadata_text);
		switch (result)
		{
			case CHDERR_NONE:
			{
				break;
			}
			case CHDERR_METADATA_NOT_FOUND:
			{
				version = ChdTrackMetadataVersion::Legacy;
				const chd_error legacy_result = ReadChdTrackText(ChdMetadataRequest{.file = *ChdFile, .tag = CHD_TRACK_TAG, .index = index}, metadata_text);
				switch (legacy_result)
				{
					case CHDERR_NONE:
					{
						break;
					}
					case CHDERR_METADATA_NOT_FOUND:
					{
						if (!found_first_track)
						{
							return false;
						}
						*out_frame_count = total_frames;
						return true;
					}
					default:
					{
						Console.Error("Failed to read legacy CHD track metadata at index %u: %s", index, chd_error_string(legacy_result));
						return false;
					}
				}
				break;
			}
			default:
			{
				Console.Error("Failed to read CHD track v2 metadata at index %u: %s", index, chd_error_string(result));
				return false;
			}
		}

		ChdTrackMetadata track;
		if (!ParseChdTrackMetadata(metadata_text, version, track))
		{
			Console.Error("Invalid CHD track metadata at index %u.", index);
			return false;
		}

		DevCon.WriteLn(fmt::format("CHD Track {}: frames:{} pregap:{} postgap:{} type:{} sub:{} pgtype:{} pgsub:{}",
			track.track_num, track.frames, track.pregap_frames, track.postgap_frames, track.type, track.subtype, track.pregap_type, track.pregap_subtype));

		// PCSX2 doesn't currently support multiple tracks for CDs.
		if (track.track_num != 1)
		{
			Console.Warning(fmt::format("  Ignoring track {} in CHD.", track.track_num));
			continue;
		}

		const u64 track_frames = static_cast<u64>(track.pregap_frames) + static_cast<u64>(track.frames) + static_cast<u64>(track.postgap_frames);
		if (track_frames > std::numeric_limits<u64>::max() - total_frames)
		{
			Console.Error("CHD track frame total exceeds the supported range.");
			return false;
		}
		total_frames += track_frames;
		found_first_track = true;
	}
	Console.Error("CHD metadata index exceeds the supported range.");
	return false;
}
