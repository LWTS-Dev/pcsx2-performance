// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "BlockdumpFileReader.h"
#include "IsoFileFormats.h"

#include "common/Assertions.h"
#include "common/Console.h"
#include "common/FileSystem.h"
#include "common/Error.h"

#include <algorithm>
#include <cstring>
#include <limits>
#include <new>

static constexpr u32 BlockDumpHeaderSize = 16;

BlockdumpFileReader::BlockdumpFileReader() = default;

BlockdumpFileReader::~BlockdumpFileReader()
{
	pxAssert(!m_file);
}

bool BlockdumpFileReader::Open2(std::string filename, Error* error)
{
	m_filename = std::move(filename);
	FileSystem::ManagedCFilePtr file = FileSystem::OpenManagedCFile(m_filename.c_str(), "rb", error);
	if (!file)
	{
		return false;
	}
	u32 header[4];
	if (std::fread(header, sizeof(header), 1, file.get()) != 1)
	{
		Error::SetStringView(error, "Failed to read block dump information.");
		return false;
	}
	if (std::memcmp(header, "BDV2", 4) != 0)
	{
		Error::SetStringView(error, "Block dump signature is invalid.");
		return false;
	}
	m_dblocksize = header[1];
	m_blocks = header[2];
	m_blockofs = static_cast<s32>(header[3]);
	if (!BuildIndex(file.get(), error))
	{
		return false;
	}
	m_file = file.release();
	m_blocksize = m_dblocksize;
	m_internalBlockSize = static_cast<int>(m_dblocksize);
	return true;
}

bool BlockdumpFileReader::BuildIndex(std::FILE* file, Error* error)
{
	const s64 length = FileSystem::FSize64(file);
	const s64 stride = static_cast<s64>(m_dblocksize) + 4;
	const bool valid_sector = m_dblocksize >= 2048 && m_dblocksize <= CD_FRAMESIZE_RAW;
	const bool valid_length = length > BlockDumpHeaderSize && (length - BlockDumpHeaderSize) % stride == 0 &&
	                          (length - BlockDumpHeaderSize) / stride <= std::numeric_limits<u32>::max();
	const bool valid = valid_sector && valid_length;
	if (!valid)
	{
		Error::SetStringView(error, "Invalid block dump record size or file length.");
		return false;
	}

	m_dtablesize = static_cast<u32>((length - BlockDumpHeaderSize) / stride);
	m_dtable.reset(new (std::nothrow) Record[m_dtablesize]);
	const u32 batch = static_cast<u32>((1024 * 1024) / stride);
	const std::unique_ptr<u8[]> buffer(new (std::nothrow) u8[batch * stride]);
	const bool ready = m_dtable && buffer && FileSystem::FSeek64(file, BlockDumpHeaderSize, SEEK_SET) == 0;
	if (!ready)
	{
		Error::SetStringView(error, "Failed to prepare block dump index.");
		return false;
	}

	// Read whole records so an LSN never straddles two batches.
	for (u32 first = 0; first < m_dtablesize;)
	{
		const u32 count = std::min(batch, m_dtablesize - first);
		if (std::fread(buffer.get(), stride, count, file) != count)
		{
			Error::SetStringView(error, "Failed to read block dump index.");
			return false;
		}
		for (u32 i = 0; i < count; ++i)
		{
			Record& record = m_dtable[first + i];
			std::memcpy(&record.sector, buffer.get() + i * stride, sizeof(record.sector));
			record.index = first + i;
		}
		first += count;
	}
	if (!std::is_sorted(m_dtable.get(), m_dtable.get() + m_dtablesize))
	{
		std::sort(m_dtable.get(), m_dtable.get() + m_dtablesize);
	}
	return true;
}

ThreadedFileReader::Chunk BlockdumpFileReader::ChunkForOffset(u64 offset)
{
	if (offset >= static_cast<u64>(m_blocks) * m_dblocksize)
	{
		return {-1, 0, 0};
	}
	const u64 sector = offset / m_dblocksize;
	return {static_cast<s64>(sector), sector * m_dblocksize, m_dblocksize};
}

int BlockdumpFileReader::ReadChunk(void* dst, s64 blockID)
{
	if (static_cast<u64>(blockID) >= m_blocks)
	{
		return -1;
	}
	const u32 sector = static_cast<u32>(blockID);
	const Record* const end = m_dtable.get() + m_dtablesize;
	const Record* const begin = m_dtable.get();
	const Record* const record = std::lower_bound(begin, end, sector,
		[](const Record& entry, u32 value) { return entry.sector < value; });
	const bool found = record != end && record->sector == sector;
	if (!found)
	{
		return -1;
	}

	// Sector probes can change the requested size, never the physical stride.
	const s64 offset = BlockDumpHeaderSize + static_cast<s64>(record->index) * (m_dblocksize + 4) + 4;
	if (FileSystem::FSeek64(m_file, offset, SEEK_SET) != 0)
	{
		return 0;
	}
	return std::fread(dst, m_dblocksize, 1, m_file) == 1 ? static_cast<int>(m_dblocksize) : 0;
}

void BlockdumpFileReader::Close2()
{
	if (!m_file)
	{
		return;
	}

	std::fclose(m_file);
	m_file = nullptr;
	m_dtable.reset();
	m_dtablesize = 0;
	m_internalBlockSize = 0;
	m_dblocksize = 0;
	m_blocks = 0;
}

u32 BlockdumpFileReader::GetBlockCount() const
{
	return m_blocks;
}
