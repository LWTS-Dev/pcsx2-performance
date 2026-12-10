// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#pragma once

#include "Console.h"
#include "Pcsx2Types.h"
#include "zip.h"

#include <algorithm>
#include <cstddef>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <vector>

using ZipArchiveHandle = std::unique_ptr<zip_t, void (*)(zip_t*)>;
using ZipFileHandle = std::unique_ptr<zip_file_t, int (*)(zip_file_t*)>;

static constexpr u32 DefaultZipReadChunkSize = 4096;

static inline void zip_close_managed(zip_t* const archive)
{
	if (archive == nullptr)
		return;

	const int status = zip_close(archive);
	if (status != 0)
	{
		Console.Error("Failed to close zip file: %s", zip_strerror(archive));
		zip_discard(archive);
	}
}

[[nodiscard]] static inline ZipArchiveHandle zip_open_managed(const char* const filename, const int flags, zip_error_t* const ze)
{
	zip_source_t* const source = zip_source_file_create(filename, 0, 0, ze);
	if (source == nullptr)
		return ZipArchiveHandle(nullptr, zip_close_managed);

	zip_t* const archive = zip_open_from_source(source, flags, ze);
	if (archive == nullptr)
	{
		zip_source_free(source);
		return ZipArchiveHandle(nullptr, zip_close_managed);
	}

	return ZipArchiveHandle(archive, zip_close_managed);
}

[[nodiscard]] static inline ZipFileHandle zip_fopen_managed(zip_t* const zip, const char* const filename, const zip_flags_t flags)
{
	return ZipFileHandle(zip_fopen(zip, filename, flags), zip_fclose);
}

[[nodiscard]] static inline ZipFileHandle zip_fopen_index_managed(zip_t* const zip, const zip_uint64_t index, const zip_flags_t flags)
{
	return ZipFileHandle(zip_fopen_index(zip, index, flags), zip_fclose);
}

template <typename T>
[[nodiscard]] static inline std::optional<T> ReadFileInZipToContainer(zip_t* const zip, const char* const name)
{
	static_assert(sizeof(typename T::value_type) == 1, "ZIP reads require a byte container.");
	if (zip == nullptr)
	{
		Console.Error("Cannot read ZIP entry: archive is null.");
		return std::nullopt;
	}
	if (name == nullptr)
	{
		Console.Error("Cannot read ZIP entry: name is null.");
		return std::nullopt;
	}

	const zip_int64_t file_index = zip_name_locate(zip, name, ZIP_FL_NOCASE);
	if (file_index < 0)
		return std::nullopt;

	const zip_uint64_t entry_index = static_cast<zip_uint64_t>(file_index);
	zip_stat_t stat = {};
	if (zip_stat_index(zip, entry_index, ZIP_FL_NOCASE, &stat) != 0)
		return std::nullopt;

	ZipFileHandle file = zip_fopen_index_managed(zip, entry_index, ZIP_FL_NOCASE);
	if (!file)
		return std::nullopt;

	if ((stat.valid & static_cast<zip_uint64_t>(ZIP_STAT_SIZE)) == 0)
	{
		Console.Error("Cannot read ZIP entry '%s': size is unavailable.", name);
		return std::nullopt;
	}

	T result;
	if (stat.size > result.max_size())
	{
		Console.Error("Cannot read ZIP entry '%s': size exceeds container capacity.", name);
		return std::nullopt;
	}
	if (stat.size > static_cast<zip_uint64_t>(std::numeric_limits<zip_int64_t>::max()))
	{
		Console.Error("Cannot read ZIP entry '%s': size exceeds the read-result range.", name);
		return std::nullopt;
	}

	result.resize(static_cast<std::size_t>(stat.size));
	std::size_t position = 0;
	while (position != result.size())
	{
		const zip_int64_t read = zip_fread(file.get(), result.data() + position, result.size() - position);
		if (read < 0)
			return std::nullopt;
		if (read == 0)
			return std::nullopt;

		position += static_cast<std::size_t>(read);
	}

	const int close_status = zip_fclose(file.release());
	if (close_status != 0)
	{
		Console.Error("Failed to close ZIP entry '%s': %d", name, close_status);
		return std::nullopt;
	}

	return result;
}

template <typename T>
[[nodiscard]] static inline std::optional<T> ReadFileInZipToContainer(zip_file_t* const file, const u32 chunk_size = DefaultZipReadChunkSize)
{
	static_assert(sizeof(typename T::value_type) == 1, "ZIP reads require a byte container.");
	if (file == nullptr)
	{
		Console.Error("Cannot read ZIP entry: file is null.");
		return std::nullopt;
	}
	if (chunk_size == 0)
	{
		Console.Error("Cannot read ZIP entry: chunk size is zero.");
		return std::nullopt;
	}

	T result;
	for (;;)
	{
		const std::size_t position = result.size();
		if (position == result.max_size())
		{
			std::byte extra = {};
			const zip_int64_t read = zip_fread(file, &extra, sizeof(extra));
			if (read < 0)
				return std::nullopt;
			if (read != 0)
			{
				Console.Error("Cannot read ZIP entry: data exceeds container capacity.");
				return std::nullopt;
			}
			return result;
		}

		const std::size_t request = std::min<std::size_t>(chunk_size, result.max_size() - position);
		result.resize(position + request);
		const zip_int64_t read = zip_fread(file, result.data() + position, request);
		if (read < 0)
			return std::nullopt;

		const std::size_t count = static_cast<std::size_t>(read);
		result.resize(position + count);
		if (count == 0)
			return result;
	}
}

[[nodiscard]] static inline std::optional<std::string> ReadFileInZipToString(zip_t* const zip, const char* const name)
{
	return ReadFileInZipToContainer<std::string>(zip, name);
}

[[nodiscard]] static inline std::optional<std::string> ReadFileInZipToString(zip_file_t* const file, const u32 chunk_size = DefaultZipReadChunkSize)
{
	return ReadFileInZipToContainer<std::string>(file, chunk_size);
}

[[nodiscard]] static inline std::optional<std::vector<u8>> ReadBinaryFileInZip(zip_t* const zip, const char* const name)
{
	return ReadFileInZipToContainer<std::vector<u8>>(zip, name);
}

[[nodiscard]] static inline std::optional<std::vector<u8>> ReadBinaryFileInZip(zip_file_t* const file, const u32 chunk_size = DefaultZipReadChunkSize)
{
	return ReadFileInZipToContainer<std::vector<u8>>(file, chunk_size);
}
