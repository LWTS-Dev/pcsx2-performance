// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "CDVD/ThreadedFileReader.h"

#include <cstdio>

class BlockdumpFileReader final : public ThreadedFileReader
{
public:
	BlockdumpFileReader(const BlockdumpFileReader&) = delete;
	BlockdumpFileReader& operator=(const BlockdumpFileReader&) = delete;

	std::FILE* m_file = nullptr;

	// total number of blocks in the ISO image (including all parts)
	u32 m_dblocksize = 0;
	u32 m_blocks = 0;
	s32 m_blockofs = 0;

	// Sorted by sector, then physical record number for duplicate sectors.
	struct Record
	{
		u32 sector;
		u32 index;

		bool operator<(const Record& other) const
		{
			return sector < other.sector || (sector == other.sector && index < other.index);
		}
	};
	std::unique_ptr<Record[]> m_dtable;
	u32 m_dtablesize = 0;
	bool BuildIndex(std::FILE* file, Error* error);

public:
	BlockdumpFileReader();
	~BlockdumpFileReader() override;

	bool Open2(std::string filename, Error* error) override;

	Chunk ChunkForOffset(u64 offset) override;
	int ReadChunk(void* dst, s64 blockID) override;

	void Close2() override;

	u32 GetBlockCount() const override;

	s32 GetBlockOffset() { return m_blockofs; }
};
