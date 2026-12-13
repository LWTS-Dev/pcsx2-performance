// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "CDVD/BlockdumpFileReader.h"
#include "CDVD/ChdFileReader.h"
#include "CDVD/CsoFileReader.h"
#include "CDVD/FlatFileReader.h"
#include "CDVD/GzippedFileReader.h"
#include "CDVD/IsoFileFormats.h"
#include "Config.h"
#include "Host.h"

#include "common/Assertions.h"
#include "common/Console.h"
#include "common/Error.h"
#include "common/Path.h"
#include "common/StringUtil.h"

#include "fmt/format.h"

static const char* nameFromType(int type)
{
	switch (type)
	{
		case ISOTYPE_CD:
			return "CD";
		case ISOTYPE_DVD:
			return "DVD";
		case ISOTYPE_AUDIO:
			return "Audio CD";
		case ISOTYPE_DVDDL:
			return "DVD9 (dual-layer)";
		case ISOTYPE_ILLEGAL:
			return "Illegal media";
		default:
			return "Unknown or corrupt";
	}
}

static std::unique_ptr<ThreadedFileReader> GetFileReader(const std::string& path)
{
	const std::string_view extension = Path::GetExtension(path);

	if (StringUtil::compareNoCase(extension, "chd"))
		return std::make_unique<ChdFileReader>();

	if (StringUtil::compareNoCase(extension, "cso") || StringUtil::compareNoCase(extension, "zso"))
		return std::make_unique<CsoFileReader>();

	if (StringUtil::compareNoCase(extension, "gz"))
		return std::make_unique<GzippedFileReader>();

	if (StringUtil::compareNoCase(extension, "dump"))
		return std::make_unique<BlockdumpFileReader>();

	return std::make_unique<FlatFileReader>();
}

int InputIsoFile::ReadSector(u8* dst, uint lsn, uint mode)
{
	// Standard DVD sectors already have the requested payload layout.
	if (mode == CDVD_MODE_2048 && m_blockofs == 24 && m_blocksize == 2048)
	{
		return ReadBlock(dst, lsn) == 2048 ? 0 : -1;
	}

	u8 block[CD_FRAMESIZE_RAW];
	if (ReadBlock(block, lsn) < 0)
	{
		return -1;
	}
	return CopySector(dst, block, lsn, mode);
}

int InputIsoFile::ReadBlock(u8* dst, uint lsn)
{
	if (lsn >= m_blocks)
	{
		ERROR_LOG("isoFile error: Block index is past the end of file! ({} >= {}).", lsn, m_blocks);
		return -1;
	}

	// A synchronous probe shares the reader's byte count with BeginRead2.
	// Preserve the pending sector's result before issuing a different read.
	if (m_read_inprogress)
	{
		m_read_inprogress = false;
		if (m_reader->FinishRead() != static_cast<int>(m_blocksize))
		{
			m_read_lsn = -1;
		}
	}
	const int bytes = m_reader->ReadSync(dst, lsn, 1);
	return bytes == static_cast<int>(m_blocksize) ? bytes : -1;
}

void InputIsoFile::BeginRead2(uint lsn)
{
	m_current_lsn = lsn;

	if (lsn >= m_blocks)
	{
		// While this usually indicates that the ISO is corrupted, some games do attempt
		// to read past the end of the disc, so don't error here.
		ERROR_LOG("isoFile error: Block index is past the end of file! ({} >= {}).", lsn, m_blocks);
		return;
	}

	// same sector?
	if (lsn == m_read_lsn)
		return;

	m_read_lsn = lsn;

	m_reader->BeginRead(m_readbuffer, m_read_lsn, 1);
	m_read_inprogress = true;
}

int InputIsoFile::FinishRead3(u8* dst, uint mode)
{
	// Do nothing for out of bounds disc sector reads. It prevents some games
	// from hanging (All-Star Baseball 2005, Hello Kitty: Roller Rescue,
	// Hot Wheels: Beat That! (NTSC), Ratchet & Clank 3 (PAL),
	// Test Drive: Eve of Destruction, etc.).
	if (m_current_lsn >= m_blocks)
		return 0;

	if (m_read_inprogress)
	{
		const int ret = m_reader->FinishRead();
		m_read_inprogress = false;

		if (ret != static_cast<int>(m_blocksize))
		{
			m_read_lsn = -1;
			return -1;
		}
	}

	if (m_read_lsn != m_current_lsn)
	{
		return -1;
	}

	return CopySector(dst, m_readbuffer, m_current_lsn, mode);
}

int InputIsoFile::CopySector(u8* dst, const u8* block, uint lsn, uint mode) const
{
	u32 offset;
	u32 length;
	switch (mode)
	{
		case CDVD_MODE_2368:
			// Raw P-W data is not a decoded Q packet. Leave missing Q bytes empty.
			std::memset(dst + 2352, 0, 16);
			[[fallthrough]];
		case CDVD_MODE_2352:
			offset = 0;
			length = 2352;
			break;
		case CDVD_MODE_2340:
			offset = 12;
			length = 2340;
			break;
		case CDVD_MODE_2328:
			offset = 24;
			length = 2328;
			break;
		case CDVD_MODE_2048:
			offset = 24;
			length = 2048;
			break;
		default:
			return -1;
	}

	const u32 start = static_cast<u32>(m_blockofs);
	const u32 first = std::max(start, offset);
	const u32 end = std::min(start + m_blocksize, offset + length);
	if (end <= first)
	{
		return -1;
	}
	const u32 prefix = first - offset;
	if (prefix)
	{
		std::memset(dst, 0, prefix);
		// Both cooked 2048 and headerless 2336 sectors omit the MSF
		// header at raw bytes 12..15, regardless of the payload offset.
		if (m_type == ISOTYPE_CD && offset <= 12 && first >= 16)
		{
			lsn_to_msf(dst + (12 - offset), lsn);
			dst[15 - offset] = 2;
		}
	}
	std::memcpy(dst + prefix, block + (first - start), end - first);
	if (end < offset + length)
	{
		std::memset(dst + (end - offset), 0, offset + length - end);
	}
	return 0;
}

InputIsoFile::InputIsoFile()
{
	_init();
}

InputIsoFile::~InputIsoFile()
{
	Close();
}

void InputIsoFile::_init()
{
	m_type = ISOTYPE_ILLEGAL;
	m_flags = 0;

	m_offset = 0;
	m_blockofs = 0;
	m_blocksize = 0;
	m_blocks = 0;

	m_read_inprogress = false;
	m_current_lsn = -1;
	m_read_lsn = -1;
	m_reader.reset();
}

bool InputIsoFile::Open(std::string srcfile, Error* error)
{
	Close();
	m_filename = std::move(srcfile);
	m_reader = GetFileReader(m_filename);
	if (!m_reader->Open(m_filename, error))
	{
		m_reader.reset();
		return false;
	}

	if (!Detect())
	{
		Error::SetStringFmt(error, "Unable to identify the ISO image type for '{}'", Path::GetFileName(m_filename));
		Close();
		return false;
	}

	m_blocks = m_reader->GetBlockCount();

	Console.WriteLn(Color_StrongBlue, "isoFile open ok: %s", m_filename.c_str());

	Console.WriteLn("  Image type  = %s", nameFromType(m_type));
	//Console.WriteLn("  Fileparts   = %u", m_numparts); // Pointless print, it's 1 unless it says otherwise above
	DevCon.WriteLn("  blocks      = %u", m_blocks);
	DevCon.WriteLn("  offset      = %d", m_offset);
	DevCon.WriteLn("  blocksize   = %u", m_blocksize);
	DevCon.WriteLn("  blockoffset = %d", m_blockofs);

	return true;
}

bool InputIsoFile::Precache(ProgressCallback* progress, Error* error)
{
	return m_reader->Precache(progress, error);
}

void InputIsoFile::Close()
{
	if (m_reader)
	{
		m_reader->Close();
		m_reader.reset();
	}

	_init();
}

bool InputIsoFile::IsOpened() const
{
	return m_reader != nullptr;
}

bool InputIsoFile::tryIsoType(u32 size, u32 offset, u32 blockofs)
{
	u8 buf[CD_FRAMESIZE_RAW];

	m_blocksize = size;
	m_offset = offset;
	m_blockofs = blockofs;

	m_reader->SetDataOffset(offset);
	m_reader->SetBlockSize(size);

	if (ReadBlock(buf + blockofs, 16) < 0)
		return false;

	if (std::memcmp(buf + 25, "CD001", 5) != 0) // Not ISO 9660 compliant
		return false;

	m_type = (buf[190] == 0 && buf[191] == 8) ? ISOTYPE_CD : ISOTYPE_DVD;

	return true; // We can deal with this.
}

// based on florin's CDVDbin detection code :)
// Parameter:
//
//
// Returns true if the image is valid/known/supported, or false if not (type == ISOTYPE_ILLEGAL).
bool InputIsoFile::Detect(bool readType)
{
	m_type = ISOTYPE_ILLEGAL;

	// First sanity check: no sane CD image has less than 16 sectors, since that's what
	// we need simply to contain a TOC.  So if the file size is not large enough to
	// accommodate that, it is NOT a CD image --->

	int sectors = m_reader->GetBlockCount();

	if (sectors < 17)
		return false;

	m_blocks = 17;

	if (tryIsoType(2048, 0, 24))
		return true; // ISO 2048
	if (tryIsoType(2336, 0, 16))
		return true; // RAW 2336
	if (tryIsoType(2352, 0, 0))
		return true; // RAW 2352
	if (tryIsoType(2448, 0, 0))
		return true; // RAWQ 2448

	if (tryIsoType(2048, 150 * 2048, 24))
		return true; // NERO ISO 2048
	if (tryIsoType(2352, 150 * 2048, 0))
		return true; // NERO RAW 2352
	if (tryIsoType(2448, 150 * 2048, 0))
		return true; // NERO RAWQ 2448

	m_offset = 0;
	m_blocksize = CD_FRAMESIZE_RAW;
	m_blockofs = 0;
	m_type = ISOTYPE_AUDIO;

	m_reader->SetDataOffset(m_offset);
	m_reader->SetBlockSize(m_blocksize);

	//BUG: This also detects a memory-card-file as a valid Audio-CD ISO... -avih
	return true;
}
