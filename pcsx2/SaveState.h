// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#pragma once

#include <deque>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "common/Assertions.h"

class Error;

enum class FreezeAction : u8
{
	Load,
	Save,
	Size,
};

// Savestate Versioning!

// NOTICE: When updating g_SaveVersion, please make sure you add the following line to your commit message somewhere:
// [SAVEVERSION+]
// This informs the auto updater that the users savestates will be invalidated.

static const u32 g_SaveVersion = (0x9A59u << 16u) | 0x0000u;
// Older readers reject states that require a guest hardware configuration.
static constexpr u32 STATE_HAS_GUEST_HARDWARE = 0x8000u;
static constexpr u32 STATE_HAS_PS1_CD_CURSOR = 0x4000u;
static constexpr u32 STATE_HAS_SIF2 = 0x2000u;
static constexpr u32 STATE_HAS_QUEUED_DMA = 0x1000u;
static constexpr u32 STATE_FORMAT_FLAGS =
	STATE_HAS_GUEST_HARDWARE | STATE_HAS_PS1_CD_CURSOR | STATE_HAS_SIF2 | STATE_HAS_QUEUED_DMA;
static_assert((g_SaveVersion & STATE_FORMAT_FLAGS) == 0);


// the freezing data between submodules and core
// an interesting thing to note is that this dates back from before plugin
// merges and was used to pass data between plugins and cores, although the
// struct was system dependant as the size of int differs between systems, thus
// subsystems making use of freezeData, like GSDump and save states aren't
// necessarily portable; we might want to investigate this in the future -- govanify
struct freezeData
{
	int size;
	u8* data;
};

struct SaveStateScreenshotData
{
	u32 width;
	u32 height;
	std::vector<u32> pixels;
};

class ArchiveEntryList;

// Wrappers to generate a save state compatible across all frontends.
// These functions assume that the caller has paused the core thread.
extern std::unique_ptr<ArchiveEntryList> SaveState_DownloadState(Error* error);
extern std::unique_ptr<SaveStateScreenshotData> SaveState_SaveScreenshot();
extern bool SaveState_ZipToDisk(
	std::unique_ptr<ArchiveEntryList> srclist, std::unique_ptr<SaveStateScreenshotData> screenshot,
	const char* filename, Error* error);
[[nodiscard]] extern std::optional<SaveStateScreenshotData> SaveState_ReadScreenshot(const std::string& filename);
extern bool SaveState_UnzipFromDisk(const std::string& filename, Error* error);

// --------------------------------------------------------------------------------------
//  SaveStateBase class
// --------------------------------------------------------------------------------------
// Provides the base API for both loading and saving savestates.  Normally you'll want to
// use one of the four "functional" derived classes rather than this class directly: gzLoadingState, gzSavingState (gzipped disk-saved
// states), and memLoadingState, memSavingState (uncompressed memory states).
class SaveStateBase
{
public:
	using VmStateBuffer = std::vector<u8>;

protected:
	VmStateBuffer& m_memory;

	u32 m_version = 0; // version of the savestate being loaded.

	int m_idx = 0; // current read/write index of the allocation

	bool m_error = false; // error occurred while reading/writing

public:
	SaveStateBase(VmStateBuffer& memblock);
	virtual ~SaveStateBase() = default;

	PCSX2_FORCE_INLINE bool HasError() const { return m_error; }
	PCSX2_FORCE_INLINE bool IsOkay() const { return !m_error; }

	// Gets the version of savestate that this object is acting on.
	// The version refers to the low 16 bits only (high 16 bits classifies Pcsx2 build types)
	u32 GetVersion() const
	{
		return m_version & 0xffffu & ~STATE_FORMAT_FLAGS;
	}

	bool FreezeBios();
	bool FreezeInternals(Error* error);

	// Loads or saves an arbitrary data type.  Usable on atomic types, structs, and arrays.
	// For dynamically allocated pointers use FreezeMem instead.
	template <typename T>
	void Freeze(T& data)
	{
		static_assert(sizeof(T) <= static_cast<size_t>(std::numeric_limits<int>::max()));
		FreezeMem(const_cast<void*>(static_cast<const void*>(std::addressof(data))), static_cast<int>(sizeof(T)));
	}

	// FreezeLegacy can be used to load structures short of their full size, which is
	// useful for loading structures that have had new stuff added since a previous version.
	template <typename T>
	void FreezeLegacy(T& data, int sizeOfNewStuff)
	{
		static_assert(sizeof(T) <= static_cast<size_t>(std::numeric_limits<int>::max()));
		if (sizeOfNewStuff < 0)
		{
			SetError("Legacy omitted-byte count is negative.");
			return;
		}
		const size_t omitted_bytes = static_cast<size_t>(sizeOfNewStuff);
		if (omitted_bytes > sizeof(T))
		{
			SetError("Legacy omitted-byte count exceeds the object size.");
			return;
		}
		FreezeMem(std::addressof(data), static_cast<int>(sizeof(T) - omitted_bytes));
	}

	[[nodiscard]] bool PrepBlock(size_t size);

	template <typename T>
	void FreezeDeque(std::deque<T>& q)
	{
		if (m_error)
		{
			return;
		}
		constexpr size_t maximum_count = static_cast<size_t>(std::numeric_limits<int>::max()) / sizeof(T);
		const size_t source_count = IsSaving() ? q.size() : 0;
		if (source_count > maximum_count)
		{
			SetError("Deque element count exceeds the buffer byte-count limit.");
			return;
		}
		// overwritten when loading
		u32 count = static_cast<u32>(source_count);
		Freeze(count);
		if (m_error)
		{
			return;
		}
		if (static_cast<size_t>(count) > maximum_count)
		{
			SetError("Serialized deque element count exceeds the buffer byte-count limit.");
			return;
		}
		if (count > q.max_size())
		{
			SetError("Serialized deque element count exceeds container capacity.");
			return;
		}
		const size_t byte_count = sizeof(T) * static_cast<size_t>(count);
		if (!PrepBlock(byte_count))
		{
			return;
		}

		// have to use a temp array, because deque doesn't have a contiguous block of memory
		std::unique_ptr<T[]> temp;
		if (count > 0)
		{
			temp = std::make_unique<T[]>(count);
			if (IsSaving())
			{
				u32 pos = 0;
				for (const T& it : q)
				{
					temp[pos++] = it;
				}
			}

			FreezeMem(temp.get(), static_cast<int>(byte_count));
		}
		if (m_error)
		{
			return;
		}

		if (IsLoading())
		{
			q.clear();
			for (u32 i = 0; i < count; i++)
			{
				q.push_back(temp[i]);
			}
		}
	}

	void FreezeString(std::string& s);

	uint GetCurrentPos() const
	{
		return m_idx;
	}

	u8* GetBlockPtr();

	void CommitBlock(size_t size);

	// Freezes an identifier value into the savestate for troubleshooting purposes.
	// Identifiers can be used to determine where in a savestate that data has become
	// skewed (if the value does not match then the error occurs somewhere prior to that
	// position).
	bool FreezeTag(const char* src);

	// Returns true if this object is a StateLoading type object.
	bool IsLoading() const { return !IsSaving(); }

	// Loads or saves a memory block.
	virtual void FreezeMem(void* data, int size) = 0;

	// Returns true if this object is a StateSaving type object.
	virtual bool IsSaving() const = 0;

public:
	// note: gsFreeze() needs to be public because of the GSState recorder.
	bool gsFreeze();

protected:
	void SetError(std::string_view message);

	bool vmFreeze();
	bool mtvuFreeze();
	bool rcntFreeze();
	bool memFreeze(Error* error);
	bool vuMicroFreeze();
	bool vuJITFreeze();
	bool vif0Freeze();
	bool vif1Freeze();
	bool sifFreeze();
	bool ipuFreeze();
	bool ipuDmaFreeze();
	bool gifFreeze();
	bool gifDmaFreeze();
	bool gifPathFreeze(u32 path); // called by gifFreeze()

	bool sprFreeze();

	bool sioFreeze();
	bool cdrFreeze(Error* error);
	bool cdvdFreeze();
	bool psxRcntFreeze();
	bool deci2Freeze();
	bool handleFreeze();

	// Save or load PCSX2's global frame counter (g_FrameCount) along with each savestate
	//
	// This is to prevent any inaccuracy issues caused by having a different
	// internal emulation frame count than what it was at the beginning of the
	// original recording
	bool InputRecordingFreeze();
};

// --------------------------------------------------------------------------------------
//  ArchiveEntry
// --------------------------------------------------------------------------------------
class ArchiveEntry final
{
protected:
	std::string m_filename;
	uptr m_dataidx;
	size_t m_datasize;

public:
	ArchiveEntry(std::string filename)
		: m_filename(std::move(filename))
	{
		m_dataidx = 0;
		m_datasize = 0;
	}

	~ArchiveEntry() = default;

	ArchiveEntry& SetDataIndex(uptr idx)
	{
		m_dataidx = idx;
		return *this;
	}

	ArchiveEntry& SetDataSize(size_t size)
	{
		m_datasize = size;
		return *this;
	}

	const std::string& GetFilename() const
	{
		return m_filename;
	}

	uptr GetDataIndex() const
	{
		return m_dataidx;
	}

	uint GetDataSize() const
	{
		return m_datasize;
	}
};

// --------------------------------------------------------------------------------------
//  ArchiveEntryList
// --------------------------------------------------------------------------------------
class ArchiveEntryList final
{
public:
	using VmStateBuffer = std::vector<u8>;

public:
	ArchiveEntryList(const ArchiveEntryList&) = delete;
	ArchiveEntryList& operator=(const ArchiveEntryList&) = delete;

protected:
	std::vector<ArchiveEntry> m_list;
	VmStateBuffer m_data;

public:
	const u32 save_version;
	explicit ArchiveEntryList(u32 version)
		: save_version(version)
	{
	}
	~ArchiveEntryList() = default;

	const VmStateBuffer& GetBuffer() const
	{
		return m_data;
	}

	VmStateBuffer& GetBuffer()
	{
		return m_data;
	}

	u8* GetPtr(uint idx)
	{
		return &m_data[idx];
	}

	const u8* GetPtr(uint idx) const
	{
		return &m_data[idx];
	}

	ArchiveEntryList& Add(const ArchiveEntry& src)
	{
		m_list.push_back(src);
		return *this;
	}

	size_t GetLength() const
	{
		return m_list.size();
	}

	ArchiveEntry& operator[](uint idx)
	{
		return m_list[idx];
	}

	const ArchiveEntry& operator[](uint idx) const
	{
		return m_list[idx];
	}
};

// --------------------------------------------------------------------------------------
//  Saving and Loading Specialized Implementations...
// --------------------------------------------------------------------------------------

class memSavingState final : public SaveStateBase
{
	typedef SaveStateBase _parent;

public:
	memSavingState(VmStateBuffer& save_to, u32 version = g_SaveVersion);
	~memSavingState() override = default;

	void FreezeMem(void* data, int size) override;
	bool IsSaving() const override { return true; }
};

class memLoadingState final : public SaveStateBase
{
public:
	memLoadingState(const VmStateBuffer& load_from, u32 version = g_SaveVersion);
	~memLoadingState() override = default;

	void FreezeMem(void* data, int size) override;
	bool IsSaving() const override { return false; }
};

void SaveState_ReportLoadErrorOSD(const std::string& message, std::optional<s32> slot, bool backup);
void SaveState_ReportSaveErrorOSD(const std::string& message, std::optional<s32> slot);
