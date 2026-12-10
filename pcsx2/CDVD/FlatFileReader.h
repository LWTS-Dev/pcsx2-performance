// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#pragma once

#include "CDVD/ThreadedFileReader.h"

#include <cstdio>

class FlatFileReader final : public ThreadedFileReader
{
public:
	FlatFileReader(const FlatFileReader&) = delete;
	FlatFileReader& operator=(const FlatFileReader&) = delete;

	std::FILE* m_file = nullptr;
	std::unique_ptr<u8[]> m_file_cache;
	u64 m_file_size = 0;

public:
	FlatFileReader();
	~FlatFileReader() override;

	bool Open2(std::string filename, Error* error) override;

	bool Precache2(ProgressCallback* progress, Error* error) override;
	u64 GetDecodedPrecacheBytes() const override { return m_file_cache ? m_file_size : 0; }

	Chunk ChunkForOffset(u64 offset) override;
	int ReadChunk(void* dst, s64 blockID) override;

	void Close2() override;

	u32 GetBlockCount() const override;
	u64 GetImageSize() const override { return m_file_size; }
};
