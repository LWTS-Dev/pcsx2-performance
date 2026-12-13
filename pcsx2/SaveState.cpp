// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "Achievements.h"
#include "BuildVersion.h"
#include "CDVD/CDVD.h"
#include "CDVD/Ps1CD.h"
#include "COP0.h"
#include "Cache.h"
#include "Config.h"
#include "Counters.h"
#include "Dmac.h"
#include "DebugTools/Breakpoints.h"
#include "DebugTools/SymbolImporter.h"
#include "Elfheader.h"
#include "GS.h"
#include "GS/GS.h"
#include "Host.h"
#include "MTGS.h"
#include "MTVU.h"
#include "Patch.h"
#include "R3000A.h"
#include "SIO/Multitap/MultitapProtocol.h"
#include "SIO/Pad/Pad.h"
#include "SIO/Sio.h"
#include "SIO/Sio0.h"
#include "SIO/Sio2.h"
#include "SPU2/spu2.h"
#include "SaveState.h"
#include "Sif.h"
#include "StateWrapper.h"
#include "USB/USB.h"
#include "VMManager.h"
#include "VUmicro.h"
#include "ps2/BiosTools.h"

#include "common/Error.h"
#include "common/FileSystem.h"
#include "common/Path.h"
#include "common/ScopedGuard.h"
#include "common/StringUtil.h"
#include "common/ZipHelpers.h"

#include "IconsFontAwesome.h"
#include "fmt/format.h"

#include <csetjmp>
#include <limits>
#include <optional>
#include <vector>
#include <png.h>

using namespace R5900;

static tlbs s_tlb_backup[std::size(tlb)];

static void PreLoadPrep()
{
	// ensure everything is in sync before we start overwriting stuff.
	if (THREAD_VU1)
		vu1Thread.WaitVU();
	MTGS::WaitGS(false);

	// backup current TLBs, since we're going to overwrite them all
	std::memcpy(s_tlb_backup, tlb, sizeof(s_tlb_backup));

	// clear protected pages, since we don't want to fault loading EE memory
	mmap_ResetBlockTracking();
}

static void PostLoadPrep(bool rebuilt_memory_map)
{
	DmaProfile::Reset();
	resetCache();
	// The legacy PFN table was serialized independently of the TLB slots.
	// Discard its count before removing mappings from the previous VM.
	cachedTlbs.count = 0;
	// Slots can trade virtual pages across a load. Retire all old ranges
	// before installing any new ones so a later unmap cannot erase one.
	if (!rebuilt_memory_map)
	{
		for (int i = 0; i < 48; i++)
		{
			if (s_tlb_backup[i] != tlb[i])
			{
				UnmapTLB(s_tlb_backup[i], i);
			}
		}
	}
	for (int i = 0; i < 48; i++)
	{
		if (rebuilt_memory_map || s_tlb_backup[i] != tlb[i])
		{
			MapTLB(tlb[i], i);
		}
	}

	RebuildCachedTLBs();
	if (EmuConfig.Gamefixes.GoemonTlbHack)
		GoemonPreloadTlb();
	CBreakPoints::SetSkipFirst(BREAKPOINT_EE, 0);
	CBreakPoints::SetSkipFirst(BREAKPOINT_IOP, 0);

	UpdateVSyncRate(true);

	if (VMManager::Internal::HasBootedELF())
		R5900SymbolImporter.OnElfLoadedInMemory();
}

// --------------------------------------------------------------------------------------
//  SaveStateBase  (implementations)
// --------------------------------------------------------------------------------------
SaveStateBase::SaveStateBase(VmStateBuffer& memblock)
	: m_memory(memblock)
	, m_version(g_SaveVersion)
{
}

void SaveStateBase::SetError(std::string_view message)
{
	if (m_error)
		return;
	Console.Error(fmt::format("(SaveStateBase) {}", message));
	m_error = true;
}

void SaveStateBase::FreezeString(std::string& s)
{
	const size_t source_size = IsSaving() ? s.size() : 0;
	if (source_size > static_cast<size_t>(std::numeric_limits<int>::max()) - sizeof(u32))
	{
		SetError("String length exceeds the serialized byte-count limit.");
		return;
	}
	if (!PrepBlock(sizeof(u32) + source_size))
		return;
	u32 length = static_cast<u32>(source_size);
	Freeze(length);
	if (!PrepBlock(length))
		return;
	if (length > s.max_size())
	{
		SetError("Serialized string length exceeds container capacity.");
		return;
	}
	if (IsLoading())
		s.resize(length);
	FreezeMem(s.data(), static_cast<int>(length));
}

bool SaveStateBase::PrepBlock(size_t size)
{
	if (m_error)
		return false;

	if (m_idx < 0)
	{
		Console.Error("(SaveStateBase) Negative buffer position: %d", m_idx);
		m_error = true;
		return false;
	}
	const size_t cursor = static_cast<size_t>(m_idx);
	if (cursor > m_memory.size())
	{
		Console.Error("(SaveStateBase) Buffer position %zu exceeds size %zu", cursor, m_memory.size());
		m_error = true;
		return false;
	}
	if (size > static_cast<size_t>(std::numeric_limits<int>::max() - m_idx))
	{
		Console.Error("(SaveStateBase) Block size %zu exceeds the buffer position limit", size);
		m_error = true;
		return false;
	}

	const size_t end = cursor + size;
	if (end <= m_memory.size())
		return true;
	if (!IsSaving())
	{
		Console.Error("(SaveStateBase) Buffer overflow in PrepBlock(), expected %zu got %zu", end, m_memory.size());
		m_error = true;
		return false;
	}

	m_memory.resize(end);
	return true;
}

u8* SaveStateBase::GetBlockPtr()
{
	if (!PrepBlock(0))
		return nullptr;
	if (m_memory.empty())
		return nullptr;
	return m_memory.data() + static_cast<size_t>(m_idx);
}

void SaveStateBase::CommitBlock(size_t size)
{
	if (!PrepBlock(0))
		return;
	if (size > static_cast<size_t>(std::numeric_limits<int>::max() - m_idx))
	{
		Console.Error("(SaveStateBase) Commit size %zu exceeds the buffer position limit", size);
		m_error = true;
		return;
	}
	const size_t cursor = static_cast<size_t>(m_idx);
	if (size > m_memory.size() - cursor)
	{
		Console.Error("(SaveStateBase) Commit size %zu exceeds the remaining buffer size %zu", size, m_memory.size() - cursor);
		m_error = true;
		return;
	}
	m_idx += static_cast<int>(size);
}

bool SaveStateBase::FreezeTag(const char* src)
{
	if (m_error)
		return false;

	char tagspace[32];
	pxAssertMsg(std::strlen(src) < (sizeof(tagspace) - 1), "Tag name exceeds the allowed length");

	std::memset(tagspace, 0, sizeof(tagspace));
	StringUtil::Strlcpy(tagspace, src, sizeof(tagspace));
	Freeze(tagspace);
	if (m_error)
		return false;

	if (std::strcmp(tagspace, src) != 0)
	{
		Console.Error(fmt::format("Savestate data corruption detected while reading tag: {}", src));
		m_error = true;
		return false;
	}

	return true;
}

bool SaveStateBase::FreezeBios()
{
	if (!FreezeTag("BIOS"))
		return false;

	// Check the BIOS, and issue a warning if the bios for this state
	// doesn't match the bios currently being used (chances are it'll still
	// work fine, but some games are very picky).

	u32 bioscheck = BiosChecksum;
	char biosdesc[256];
	std::memset(biosdesc, 0, sizeof(biosdesc));
	StringUtil::Strlcpy(biosdesc, BiosDescription, sizeof(biosdesc));

	Freeze(bioscheck);
	Freeze(biosdesc);
	if (m_error)
		return false;
	biosdesc[std::size(biosdesc) - 1] = '\0';

	if (bioscheck != BiosChecksum)
	{
		Console.Error("\n  Warning: BIOS Version Mismatch, savestate may be unstable!");
		Console.Error(
			"    Current BIOS:   %s (crc=0x%08x)\n"
			"    Savestate BIOS: %s (crc=0x%08x)\n",
			BiosDescription.c_str(), BiosChecksum,
			biosdesc, bioscheck);
	}

	return IsOkay();
}

bool SaveStateBase::FreezeInternals(Error* error)
{
	// Print this until the MTVU problem in gifPathFreeze is taken care of (rama)
	if (THREAD_VU1)
		Console.Warning("MTVU speedhack is enabled, saved states may not be stable");

	if (!vmFreeze())
		return false;

	// Second Block - Various CPU Registers and States
	// -----------------------------------------------
	if (!FreezeTag("cpuRegs"))
		return false;

	Freeze(cpuRegs); // cpu regs + COP0
	Freeze(psxRegs); // iop regs
	Freeze(fpuRegs);
	Freeze(tlb); // tlbs
	Freeze(cachedTlbs); // cached tlbs
	Freeze(AllowParams1); //OSDConfig written (Fast Boot)
	Freeze(AllowParams2);

	// Third Block - Cycle Timers and Events
	// -------------------------------------
	if (!FreezeTag("Cycles"))
		return false;

	Freeze(EEsCycle);
	Freeze(EEoCycle);
	Freeze(nextDeltaCounter);
	Freeze(nextStartCounter);
	Freeze(psxNextStartCounter);
	Freeze(psxNextDeltaCounter);

	// Fourth Block - EE-related systems
	// ---------------------------------
	if (!FreezeTag("EE-Subsystems"))
		return false;

	// STR alone cannot distinguish a deferred start from a running channel.
	// Legacy states must never inherit requests from the preceding VM.
	u16 queued_dma = IsSaving() ? GetQueuedDMA() : 0;
	if (m_version & STATE_HAS_QUEUED_DMA)
	{
		Freeze(queued_dma);
	}
	if (!IsSaving())
	{
		RestoreQueuedDMA(queued_dma);
	}

	bool okay = rcntFreeze();
	okay = okay && memFreeze(error);
	okay = okay && gsFreeze();
	okay = okay && vuMicroFreeze();
	okay = okay && vuJITFreeze();
	okay = okay && vif0Freeze();
	okay = okay && vif1Freeze();
	okay = okay && sifFreeze();
	okay = okay && ipuFreeze();
	okay = okay && ipuDmaFreeze();
	okay = okay && gifFreeze();
	okay = okay && gifDmaFreeze();
	okay = okay && sprFreeze();
	okay = okay && mtvuFreeze();
	if (!okay)
		return false;

	// Fifth Block - iop-related systems
	// ---------------------------------
	if (!FreezeTag("IOP-Subsystems"))
		return false;

	FreezeMem(iopMem->Sif, sizeof(iopMem->Sif)); // iop's sif memory (not really needed, but oh well)

	okay = okay && psxRcntFreeze();

	// TODO: move all the others over to StateWrapper too...
	if (!okay)
		return false;
	{
		// This is horrible. We need to move the rest over...
		if (m_idx < 0)
		{
			Error::SetString(error, "Invalid SIO state buffer position.");
			return false;
		}
		std::optional<StateWrapper::VectorMemoryStream> save_stream;
		std::optional<StateWrapper::ReadOnlyMemoryStream> load_stream;
		if (IsSaving())
			save_stream.emplace();
		else
		{
			const size_t cursor = static_cast<size_t>(m_idx);
			if (cursor >= m_memory.size())
			{
				Error::SetString(error, "SIO state buffer is incomplete.");
				return false;
			}
			const size_t remaining = m_memory.size() - cursor;
			if (remaining > std::numeric_limits<u32>::max())
			{
				Error::SetString(error, "SIO state buffer exceeds the stream size limit.");
				return false;
			}
			load_stream.emplace(m_memory.data() + cursor, static_cast<u32>(remaining));
		}

		StateWrapper sw(IsSaving() ? static_cast<StateWrapper::IStream*>(&save_stream.value()) :
									 static_cast<StateWrapper::IStream*>(&load_stream.value()),
			IsSaving() ? StateWrapper::Mode::Write : StateWrapper::Mode::Read, g_SaveVersion);

		okay = okay && g_Sio0.DoState(sw);
		okay = okay && g_Sio2.DoState(sw);
		okay = okay && g_MultitapArr.at(0).DoState(sw);
		okay = okay && g_MultitapArr.at(1).DoState(sw);

		if (!okay || !sw.IsGood())
			return false;

		if (IsSaving())
		{
			const u32 stream_bytes = save_stream->GetPosition();
			if (stream_bytes > static_cast<u32>(std::numeric_limits<int>::max() - m_idx))
			{
				Error::SetString(error, "SIO state exceeds the buffer position limit.");
				return false;
			}
			FreezeMem(const_cast<u8*>(save_stream->GetBuffer().data()), static_cast<int>(stream_bytes));
		}
		else
		{
			const u32 stream_bytes = load_stream->GetPosition();
			if (stream_bytes > static_cast<u32>(std::numeric_limits<int>::max() - m_idx))
			{
				Error::SetString(error, "SIO state exceeds the buffer position limit.");
				return false;
			}
			const int new_idx = m_idx + static_cast<int>(stream_bytes);
			if (static_cast<size_t>(new_idx) >= m_memory.size())
				return false;

			m_idx = new_idx;
		}
	}

	okay = okay && cdrFreeze(error);
	okay = okay && cdvdFreeze();

	// technically this is HLE BIOS territory, but we don't have enough such stuff
	// to merit an HLE Bios sub-section... yet.
	okay = okay && deci2Freeze();

	okay = okay && InputRecordingFreeze();

	okay = okay && handleFreeze(); //file handles

	return okay && IsOkay();
}


// --------------------------------------------------------------------------------------
//  memSavingState (implementations)
// --------------------------------------------------------------------------------------
// uncompressed to/from memory state saves implementation

memSavingState::memSavingState(VmStateBuffer& save_to, u32 version)
	: SaveStateBase(save_to)
{
	m_version = version;
}

// Saving of state data
void memSavingState::FreezeMem(void* data, int size)
{
	if (m_error)
		return;
	if (size == 0)
		return;
	if (size < 0)
	{
		Console.Error("(SaveStateBase) Negative save block size: %d", size);
		m_error = true;
		return;
	}
	if (!data)
	{
		Console.Error("(SaveStateBase) Save block source is null.");
		m_error = true;
		return;
	}
	const size_t byte_count = static_cast<size_t>(size);
	if (!PrepBlock(byte_count))
		return;

	std::memcpy(m_memory.data() + static_cast<size_t>(m_idx), data, byte_count);
	CommitBlock(byte_count);
}

// --------------------------------------------------------------------------------------
//  memLoadingState  (implementations)
// --------------------------------------------------------------------------------------
memLoadingState::memLoadingState(const VmStateBuffer& load_from, u32 version)
	: SaveStateBase(const_cast<VmStateBuffer&>(load_from))
{
	m_version = version;
}

// Loading of state data from a memory buffer...
void memLoadingState::FreezeMem(void* data, int size)
{
	if (size == 0)
		return;
	if (size < 0)
	{
		Console.Error("(SaveStateBase) Negative load block size: %d", size);
		m_error = true;
		return;
	}
	if (!data)
	{
		Console.Error("(SaveStateBase) Load block destination is null.");
		m_error = true;
		return;
	}
	const size_t byte_count = static_cast<size_t>(size);
	if (!PrepBlock(byte_count))
	{
		std::memset(data, 0, byte_count);
		return;
	}

	const u8* const src = m_memory.data() + static_cast<size_t>(m_idx);
	std::memcpy(data, src, byte_count);
	CommitBlock(byte_count);
}

static const char* EntryFilename_StateVersion = "PCSX2 Savestate Version.id";
static const char* EntryFilename_Screenshot = "Screenshot.png";
static const char* EntryFilename_InternalStructures = "PCSX2 Internal Structures.dat";
static constexpr u32 STATE_PCSX2_VERSION_SIZE = 32;

struct SysState_Component
{
	const char* name;
	int (*freeze)(FreezeAction, freezeData*);
};

static int SysState_MTGSFreeze(FreezeAction mode, freezeData* fP)
{
	MTGS::FreezeData sstate = {fP, 0};
	MTGS::Freeze(mode, sstate);
	return sstate.retval;
}

static constexpr SysState_Component SPU2_{"SPU2", SPU2freeze};
static constexpr SysState_Component GS{"GS", SysState_MTGSFreeze};

static bool SysState_ComponentFreezeIn(zip_file_t* zf, SysState_Component comp)
{
	if (!zf)
		return true;

	freezeData fP = {0, nullptr};
	if (comp.freeze(FreezeAction::Size, &fP) != 0)
	{
		Console.Error(fmt::format("* {}: Failed to get freeze size", comp.name));
		return false;
	}
	if (fP.size <= 0)
	{
		Console.Error(fmt::format("* {}: Invalid freeze size", comp.name));
		return false;
	}

	Console.WriteLn("  Loading %s", comp.name);

	const std::unique_ptr<u8[]> data = std::make_unique<u8[]>(static_cast<size_t>(fP.size));
	fP.data = data.get();
	if (zip_fread(zf, data.get(), fP.size) != static_cast<zip_int64_t>(fP.size))
	{
		Console.Error(fmt::format("* {}: Failed to decompress save data", comp.name));
		return false;
	}

	if (comp.freeze(FreezeAction::Load, &fP) != 0)
	{
		Console.Error(fmt::format("* {}: Failed to load freeze data", comp.name));
		return false;
	}

	return true;
}

static bool SysState_ComponentFreezeOut(SaveStateBase& writer, SysState_Component comp)
{
	freezeData fP = {};
	if (comp.freeze(FreezeAction::Size, &fP) != 0)
	{
		Console.Error(fmt::format("* {}: Failed to get freeze size", comp.name));
		return false;
	}

	if (fP.size == 0)
		return writer.IsOkay();
	if (fP.size < 0)
	{
		Console.Error(fmt::format("* {}: Negative freeze size", comp.name));
		return false;
	}

	const size_t size = static_cast<size_t>(fP.size);
	if (!writer.PrepBlock(size))
		return false;

	Console.WriteLn("  Saving %s", comp.name);

	fP.data = writer.GetBlockPtr();
	if (comp.freeze(FreezeAction::Save, &fP) != 0)
	{
		Console.Error(fmt::format("* {}: Failed to save freeze data", comp.name));
		return false;
	}

	writer.CommitBlock(size);
	return writer.IsOkay();
}

static bool SysState_ComponentFreezeInNew(zip_file_t* zf, const char* name, bool (*do_state_func)(StateWrapper&))
{
	if (!zf)
	{
		StateWrapper::ReadOnlyMemoryStream stream(nullptr, 0);
		StateWrapper sw(&stream, StateWrapper::Mode::Read, g_SaveVersion);
		return do_state_func(sw);
	}

	const std::optional<std::vector<u8>> data(ReadBinaryFileInZip(zf));
	if (!data.has_value())
	{
		Console.Error(fmt::format("* {}: Failed to decompress save data: {}", name, zip_file_strerror(zf)));
		return false;
	}
	if (data->size() > std::numeric_limits<u32>::max())
	{
		Console.Error(fmt::format("* {}: Save data exceeds the stream size limit", name));
		return false;
	}
	StateWrapper::ReadOnlyMemoryStream stream(data->empty() ? nullptr : data->data(), static_cast<u32>(data->size()));
	StateWrapper sw(&stream, StateWrapper::Mode::Read, g_SaveVersion);

	return do_state_func(sw);
}

static bool SysState_ComponentFreezeOutNew(SaveStateBase& writer, const char* name, u32 reserve, bool (*do_state_func)(StateWrapper&))
{
	StateWrapper::VectorMemoryStream stream(reserve);
	StateWrapper sw(&stream, StateWrapper::Mode::Write, g_SaveVersion);

	if (!do_state_func(sw))
		return false;
	if (!sw.IsGood())
	{
		Console.Error(fmt::format("* {}: Failed to serialize state", name));
		return false;
	}

	const size_t size = stream.GetBuffer().size();
	if (size == 0)
		return writer.IsOkay();
	if (!writer.PrepBlock(size))
		return false;

	std::memcpy(writer.GetBlockPtr(), stream.GetBuffer().data(), size);
	writer.CommitBlock(size);
	return writer.IsOkay();
}

// --------------------------------------------------------------------------------------
//  BaseSavestateEntry
// --------------------------------------------------------------------------------------
class BaseSavestateEntry
{
protected:
	BaseSavestateEntry() = default;

public:
	virtual ~BaseSavestateEntry() = default;

	virtual const char* GetFilename() const = 0;
	virtual bool FreezeIn(zip_file_t* zf) const = 0;
	virtual bool FreezeOut(SaveStateBase& writer) const = 0;
	virtual bool IsRequired() const = 0;
};

class MemorySavestateEntry : public BaseSavestateEntry
{
protected:
	MemorySavestateEntry() {}
	virtual ~MemorySavestateEntry() = default;

public:
	virtual bool FreezeIn(zip_file_t* zf) const;
	virtual bool FreezeOut(SaveStateBase& writer) const;
	virtual bool IsRequired() const { return true; }

protected:
	virtual u8* GetDataPtr() const = 0;
	virtual u32 GetDataSize() const = 0;
};

bool MemorySavestateEntry::FreezeIn(zip_file_t* zf) const
{
	if (!zf)
	{
		Console.Error("Save state memory entry '%s' is missing.", GetFilename());
		return false;
	}
	const u32 expectedSize = GetDataSize();
	if (expectedSize == 0)
		return true;
	u8* const data = GetDataPtr();
	if (!data)
	{
		Console.Error("Save state memory entry '%s' has no destination buffer.", GetFilename());
		return false;
	}
	const s64 bytesRead = zip_fread(zf, data, expectedSize);
	if (bytesRead < 0)
	{
		Console.Error("Failed to read save state memory entry '%s': %s", GetFilename(), zip_file_strerror(zf));
		return false;
	}
	if (bytesRead != static_cast<s64>(expectedSize))
	{
		Console.WriteLn(Color_Yellow, " '%s' is incomplete (expected 0x%x bytes, loading only 0x%x bytes)",
			GetFilename(), expectedSize, static_cast<u32>(bytesRead));
	}

	return true;
}

bool MemorySavestateEntry::FreezeOut(SaveStateBase& writer) const
{
	const u32 byte_count = GetDataSize();
	if (byte_count > static_cast<u32>(std::numeric_limits<int>::max()))
	{
		Console.Error("Save state memory block '%s' exceeds the buffer size limit.", GetFilename());
		return false;
	}
	writer.FreezeMem(GetDataPtr(), static_cast<int>(byte_count));
	return writer.IsOkay();
}

// --------------------------------------------------------------------------------------
//  SavestateEntry_* (EmotionMemory, IopMemory, etc)
// --------------------------------------------------------------------------------------
// Implementation Rationale:
//  The address locations of PS2 virtual memory components is fully dynamic, so we need to
//  resolve the pointers at the time they are requested (eeMem, iopMem, etc).  Thusly, we
//  cannot use static struct member initializers -- we need virtual functions that compute
//  and resolve the addresses on-demand instead... --air

class SavestateEntry_EmotionMemory final : public MemorySavestateEntry
{
public:
	~SavestateEntry_EmotionMemory() override = default;

	const char* GetFilename() const override { return "eeMemory.bin"; }
	u8* GetDataPtr() const override { return eeMem->Main; }
	uint GetDataSize() const override { return Ps2MemSize::ExposedRam; }

	virtual bool FreezeIn(zip_file_t* zf) const override
	{
		return MemorySavestateEntry::FreezeIn(zf);
	}
};

class SavestateEntry_IopMemory final : public MemorySavestateEntry
{
public:
	~SavestateEntry_IopMemory() override = default;

	const char* GetFilename() const override { return "iopMemory.bin"; }
	u8* GetDataPtr() const override { return iopMem->Main; }
	uint GetDataSize() const override { return Ps2MemSize::ExposedIopRam; }
};

class SavestateEntry_HwRegs final : public MemorySavestateEntry
{
public:
	~SavestateEntry_HwRegs() override = default;

	const char* GetFilename() const override { return "eeHwRegs.bin"; }
	u8* GetDataPtr() const override { return eeHw; }
	uint GetDataSize() const override { return sizeof(eeHw); }
};

class SavestateEntry_IopHwRegs final : public MemorySavestateEntry
{
public:
	~SavestateEntry_IopHwRegs() = default;

	const char* GetFilename() const override { return "iopHwRegs.bin"; }
	u8* GetDataPtr() const override { return iopHw; }
	uint GetDataSize() const override { return sizeof(iopHw); }
};

class SavestateEntry_Scratchpad final : public MemorySavestateEntry
{
public:
	~SavestateEntry_Scratchpad() = default;

	const char* GetFilename() const override { return "Scratchpad.bin"; }
	u8* GetDataPtr() const override { return eeMem->Scratch; }
	uint GetDataSize() const override { return sizeof(eeMem->Scratch); }
};

class SavestateEntry_VU0mem final : public MemorySavestateEntry
{
public:
	~SavestateEntry_VU0mem() = default;

	const char* GetFilename() const override { return "vu0Memory.bin"; }
	u8* GetDataPtr() const override { return vuRegs[0].Mem; }
	uint GetDataSize() const override { return VU0_MEMSIZE; }
};

class SavestateEntry_VU1mem final : public MemorySavestateEntry
{
public:
	~SavestateEntry_VU1mem() = default;

	const char* GetFilename() const override { return "vu1Memory.bin"; }
	u8* GetDataPtr() const override { return vuRegs[1].Mem; }
	uint GetDataSize() const override { return VU1_MEMSIZE; }
};

class SavestateEntry_VU0prog final : public MemorySavestateEntry
{
public:
	~SavestateEntry_VU0prog() = default;

	const char* GetFilename() const override { return "vu0MicroMem.bin"; }
	u8* GetDataPtr() const override { return vuRegs[0].Micro; }
	uint GetDataSize() const override { return VU0_PROGSIZE; }
};

class SavestateEntry_VU1prog final : public MemorySavestateEntry
{
public:
	~SavestateEntry_VU1prog() = default;

	const char* GetFilename() const override { return "vu1MicroMem.bin"; }
	u8* GetDataPtr() const override { return vuRegs[1].Micro; }
	uint GetDataSize() const override { return VU1_PROGSIZE; }
};

class SavestateEntry_SPU2 final : public BaseSavestateEntry
{
public:
	~SavestateEntry_SPU2() override = default;

	const char* GetFilename() const override { return "SPU2.bin"; }
	bool FreezeIn(zip_file_t* zf) const override { return SysState_ComponentFreezeIn(zf, SPU2_); }
	bool FreezeOut(SaveStateBase& writer) const override { return SysState_ComponentFreezeOut(writer, SPU2_); }
	bool IsRequired() const override { return true; }
};

class SavestateEntry_VoiceBlocks final : public BaseSavestateEntry
{
public:
	const char* GetFilename() const override { return "SPU2-Voices-v1.bin"; }
	bool IsRequired() const override { return false; }

	bool FreezeIn(zip_file_t* zf) const override
	{
		if (!zf)
		{
			return true;
		}
		SPU2::VoiceBlocksV1 blocks;
		if (zip_fread(zf, &blocks, sizeof(blocks)) != static_cast<zip_int64_t>(sizeof(blocks)))
		{
			return false;
		}
		SPU2::LoadVoiceBlocks(blocks);
		return true;
	}

	bool FreezeOut(SaveStateBase& writer) const override
	{
		SPU2::VoiceBlocksV1 blocks;
		SPU2::SaveVoiceBlocks(blocks);
		writer.Freeze(blocks);
		return writer.IsOkay();
	}
};

class SavestateEntry_USB final : public BaseSavestateEntry
{
public:
	~SavestateEntry_USB() override = default;

	const char* GetFilename() const override { return "USB.bin"; }
	bool FreezeIn(zip_file_t* zf) const override { return SysState_ComponentFreezeInNew(zf, "USB", &USB::DoState); }
	bool FreezeOut(SaveStateBase& writer) const override { return SysState_ComponentFreezeOutNew(writer, "USB", 16 * 1024, &USB::DoState); }
	bool IsRequired() const override { return false; }
};

class SavestateEntry_PAD final : public BaseSavestateEntry
{
public:
	~SavestateEntry_PAD() override = default;

	const char* GetFilename() const override { return "PAD.bin"; }
	bool FreezeIn(zip_file_t* zf) const override { return SysState_ComponentFreezeInNew(zf, "PAD", &Pad::Freeze); }
	bool FreezeOut(SaveStateBase& writer) const override { return SysState_ComponentFreezeOutNew(writer, "PAD", 16 * 1024, &Pad::Freeze); }
	bool IsRequired() const override { return true; }
};

class SavestateEntry_GS final : public BaseSavestateEntry
{
public:
	~SavestateEntry_GS() override = default;

	const char* GetFilename() const override { return "GS.bin"; }
	bool FreezeIn(zip_file_t* const zf) const override
	{
		if (!zf)
			return true;

		Console.WriteLn("  Loading %s", GS.name);
		const std::optional<std::vector<u8>> data(ReadBinaryFileInZip(zf));
		if (!data.has_value())
		{
			Console.Error(fmt::format("* {}: Failed to decompress save data", GS.name));
			return false;
		}

		if (data->size() < sizeof(u32))
		{
			Console.Error("* GS: Savestate header is truncated. Load aborted.");
			return false;
		}

		if (data->size() > static_cast<size_t>(std::numeric_limits<int>::max()))
		{
			Console.Error("* GS: Savestate exceeds the supported byte count. Load aborted.");
			return false;
		}

		freezeData gs_data = {static_cast<int>(data->size()), const_cast<u8*>(data->data())};
		return GS.freeze(FreezeAction::Load, &gs_data) == 0;
	}
	bool FreezeOut(SaveStateBase& writer) const override { return SysState_ComponentFreezeOut(writer, GS); }
	bool IsRequired() const override { return true; }
};

class SaveStateEntry_Achievements final : public BaseSavestateEntry
{
	~SaveStateEntry_Achievements() override = default;

	const char* GetFilename() const override { return "Achievements.bin"; }
	bool FreezeIn(zip_file_t* zf) const override
	{
		if (!Achievements::IsActive())
			return true;

		std::optional<std::vector<u8>> data;
		if (zf)
			data = ReadBinaryFileInZip(zf);

		if (data.has_value())
			Achievements::LoadState(data.value());
		else
			Achievements::LoadState(std::span<const u8>());

		return true;
	}

	bool FreezeOut(SaveStateBase& writer) const override
	{
		if (!Achievements::IsActive())
			return true;

		Achievements::SaveState(writer);
		return writer.IsOkay();
	}

	bool IsRequired() const override { return false; }
};

// (cpuRegs, iopRegs, VPU/GIF/DMAC structures should all remain as part of a larger unified
//  block, since they're all PCSX2-dependent and having separate files in the archie for them
//  would not be useful).
//

static const std::unique_ptr<BaseSavestateEntry> SavestateEntries[] = {
	std::unique_ptr<BaseSavestateEntry>(new SavestateEntry_EmotionMemory),
	std::unique_ptr<BaseSavestateEntry>(new SavestateEntry_IopMemory),
	std::unique_ptr<BaseSavestateEntry>(new SavestateEntry_HwRegs),
	std::unique_ptr<BaseSavestateEntry>(new SavestateEntry_IopHwRegs),
	std::unique_ptr<BaseSavestateEntry>(new SavestateEntry_Scratchpad),
	std::unique_ptr<BaseSavestateEntry>(new SavestateEntry_VU0mem),
	std::unique_ptr<BaseSavestateEntry>(new SavestateEntry_VU1mem),
	std::unique_ptr<BaseSavestateEntry>(new SavestateEntry_VU0prog),
	std::unique_ptr<BaseSavestateEntry>(new SavestateEntry_VU1prog),
	std::unique_ptr<BaseSavestateEntry>(new SavestateEntry_SPU2),
	std::unique_ptr<BaseSavestateEntry>(new SavestateEntry_VoiceBlocks),
	std::unique_ptr<BaseSavestateEntry>(new SavestateEntry_USB),
	std::unique_ptr<BaseSavestateEntry>(new SavestateEntry_PAD),
	std::unique_ptr<BaseSavestateEntry>(new SavestateEntry_GS),
	std::unique_ptr<BaseSavestateEntry>(new SaveStateEntry_Achievements),
};

// Version 1 records only guest-visible settings. Each field occupies one byte on disk.
struct GuestHardwareStateV1
{
	u8 version;
	u8 extra_memory;
	s8 ee_cycle_rate;
	u8 ee_cycle_skip;
};
static_assert(sizeof(GuestHardwareStateV1) == 4);

struct GuestHardwareStateV2
{
	GuestHardwareStateV1 base;
	u8 iop_clock_rate;
	u8 iop_clock_phase;
	u8 vu0_clock_rate;
	u8 vu1_clock_rate;
};
static_assert(sizeof(GuestHardwareStateV2) == 8);

struct GuestHardwareStateV3
{
	GuestHardwareStateV2 clocks;
	u8 fast_graphics_dma;
};
static_assert(sizeof(GuestHardwareStateV3) == 9);

struct GuestHardwareStateV4
{
	GuestHardwareStateV3 bus;
	u8 disc_read_rate;
	u8 disc_seek_rate;
};
static_assert(sizeof(GuestHardwareStateV4) == 11);

static constexpr u8 DiscRateStateVersion(u8 read_rate, u8 seek_rate)
{
	const u8 highest = std::max(read_rate, seek_rate);
	constexpr u8 cached = Pcsx2Config::SpeedhackOptions::DISC_RATE_CACHED;
	if (highest >= Pcsx2Config::SpeedhackOptions::DISC_RATE_128X)
		return 7;
	if (highest > cached)
	{
		return 6;
	}
	return highest == cached ? 5 : 4;
}

static constexpr u32 GuestHardwareSize(u8 version)
{
	switch (version)
	{
		case 1: return sizeof(GuestHardwareStateV1);
		case 2: return sizeof(GuestHardwareStateV2);
		case 3: return sizeof(GuestHardwareStateV3);
		case 4:
		case 5:
		case 6:
		case 7: return sizeof(GuestHardwareStateV4); // Same layout, successively extended drive selectors.
		default: return 0;
	}
}

static constexpr char GUEST_HARDWARE_ENTRY[] = "Guest Hardware.bin";

std::unique_ptr<ArchiveEntryList> SaveState_DownloadState(Error* error)
{
	std::unique_ptr<ArchiveEntryList> destlist = std::make_unique<ArchiveEntryList>(
		g_SaveVersion | (EmuConfig.Cpu.EnhancedHardware ? STATE_HAS_GUEST_HARDWARE : 0u) |
		(cdr.Readed == 1 ? STATE_HAS_PS1_CD_CURSOR : 0u) |
		(GetQueuedDMA() ? STATE_HAS_QUEUED_DMA : 0u) |
		((sif2.fifo.size || sif2.ee.busy || sif2.iop.busy || sif2.iop.end || sif2.ee.end) ? STATE_HAS_SIF2 : 0u));
	// Reserve guest RAM and room for device state before copying either memory bank.
	// PrepBlock grows the buffer if a device needs more space.
	auto& buffer = destlist->GetBuffer();
	buffer.reserve(static_cast<size_t>(Ps2MemSize::ExposedRam) + Ps2MemSize::ExposedIopRam + Size16MiB);
	buffer.resize(Size1MiB);

	memSavingState saveme(buffer, destlist->save_version);
	ArchiveEntry internals(EntryFilename_InternalStructures);
	internals.SetDataIndex(saveme.GetCurrentPos());

	if (!saveme.FreezeBios())
	{
		Error::SetString(error, "FreezeBios() failed");
		return nullptr;
	}

	if (!saveme.FreezeInternals(error))
	{
		if (!error->IsValid())
			Error::SetString(error, "FreezeInternals() failed");

		return nullptr;
	}

	internals.SetDataSize(saveme.GetCurrentPos() - internals.GetDataIndex());
	destlist->Add(internals);

	if (EmuConfig.Cpu.EnhancedHardware)
	{
		const auto& clocks = EmuConfig.Speedhacks;
		const bool extended_clocks = clocks.IOPClockRate || clocks.VU0ClockRate || clocks.VU1ClockRate;
		const bool enhanced_drive = clocks.DiscReadRate || clocks.DiscSeekRate;
		const u8 drive_version = DiscRateStateVersion(clocks.DiscReadRate, clocks.DiscSeekRate);
		const u8 version = enhanced_drive ? drive_version : (clocks.FastGraphicsDMA ? 3 : (extended_clocks ? 2 : 1));
		GuestHardwareStateV4 hardware{{{{version, static_cast<u8>(memGetExtraMemMode()),
			clocks.EECycleRate, clocks.EECycleSkip}, clocks.IOPClockRate, static_cast<u8>(clocks.IOPClockRate ? iopClockPhase : 0),
			clocks.VU0ClockRate, clocks.VU1ClockRate}, static_cast<u8>(clocks.FastGraphicsDMA)}, clocks.DiscReadRate, clocks.DiscSeekRate};
		const uint offset = saveme.GetCurrentPos();
		const uint size = GuestHardwareSize(version);
		saveme.FreezeMem(&hardware, size);
		destlist->Add(ArchiveEntry(GUEST_HARDWARE_ENTRY).SetDataIndex(offset).SetDataSize(size));
	}

	for (const std::unique_ptr<BaseSavestateEntry>& entry : SavestateEntries)
	{
		const uint startpos = saveme.GetCurrentPos();
		if (!entry->FreezeOut(saveme))
		{
			Error::SetString(error, fmt::format("FreezeOut() failed for {}.", entry->GetFilename()));
			destlist.reset();
			break;
		}

		destlist->Add(
			ArchiveEntry(entry->GetFilename())
				.SetDataIndex(startpos)
				.SetDataSize(saveme.GetCurrentPos() - startpos));
	}

	return destlist;
}

std::unique_ptr<SaveStateScreenshotData> SaveState_SaveScreenshot()
{
	static constexpr u32 SCREENSHOT_WIDTH = 640;
	static constexpr u32 SCREENSHOT_HEIGHT = 480;

	u32 width, height;
	std::vector<u32> pixels;
	if (!MTGS::SaveMemorySnapshot(SCREENSHOT_WIDTH, SCREENSHOT_HEIGHT, true, false, &width, &height, &pixels))
	{
		// saving failed for some reason, device lost?
		return nullptr;
	}

	std::unique_ptr<SaveStateScreenshotData> data = std::make_unique<SaveStateScreenshotData>();
	data->width = width;
	data->height = height;
	data->pixels = std::move(pixels);
	return data;
}

namespace
{
	constexpr u32 screenshot_opaque_alpha = 0xFF000000u;

	struct ScreenshotZipErrorCleanup
	{
		zip_error_t& error;
		void operator()() const noexcept { zip_error_fini(&error); }
	};

	enum class ScreenshotZipSourcePhase : u8
	{
		Created,
		Writing,
		Committed,
	};

	struct ScreenshotZipSourceDeleter
	{
		ScreenshotZipSourcePhase phase = ScreenshotZipSourcePhase::Created;
		void operator()(zip_source_t* const source) const noexcept
		{
			if (phase == ScreenshotZipSourcePhase::Writing)
				zip_source_rollback_write(source);
			zip_source_free(source);
		}
	};

	using ScreenshotZipSourceOwner = std::unique_ptr<zip_source_t, ScreenshotZipSourceDeleter>;
	using ScreenshotArchiveOwner = std::unique_ptr<zip_t, decltype(&zip_discard)>;

	struct ScreenshotPngWriteCleanup
	{
		png_structp& writer;
		png_infop& info;
		void operator()() const noexcept
		{
			png_destroy_write_struct(&writer, info ? &info : nullptr);
		}
	};

	struct ScreenshotPngImageCleanup
	{
		png_image& image;
		void operator()() const noexcept { png_image_free(&image); }
	};

	void WriteScreenshotPngData(png_structp const png_ptr, png_bytep const bytes, const png_size_t size)
	{
		if (size == 0)
			return;
		if (size > static_cast<png_size_t>(std::numeric_limits<zip_int64_t>::max()))
			png_error(png_ptr, "Screenshot ZIP write request exceeds the supported byte count.");

		const zip_int64_t written = zip_source_write(static_cast<zip_source_t*>(png_get_io_ptr(png_ptr)), bytes, size);
		if (written < 0)
			png_error(png_ptr, "Failed to write screenshot PNG to ZIP source.");
		if (static_cast<png_size_t>(written) != size)
			png_error(png_ptr, "Incomplete screenshot PNG write to ZIP source.");
	}

	void FlushScreenshotPngData(png_structp) {}
} // namespace

static bool SaveState_CompressScreenshot(const SaveStateScreenshotData& data, zip_t* const zf)
{
	if (!zf)
	{
		Console.Error("Cannot encode screenshot: ZIP archive is null.");
		return false;
	}
	if (data.width == 0)
	{
		Console.Error("Cannot encode screenshot: width is zero.");
		return false;
	}
	if (data.height == 0)
	{
		Console.Error("Cannot encode screenshot: height is zero.");
		return false;
	}
	if (data.width > PNG_UINT_31_MAX)
	{
		Console.Error("Cannot encode screenshot: width exceeds PNG limits.");
		return false;
	}
	if (data.height > PNG_UINT_31_MAX)
	{
		Console.Error("Cannot encode screenshot: height exceeds PNG limits.");
		return false;
	}
	const size_t row_width = data.width;
	if (row_width > data.pixels.size() / data.height)
	{
		Console.Error("Cannot encode screenshot: pixel buffer is smaller than its dimensions.");
		return false;
	}

	zip_error_t ze = {};
	const ScopedGuard<ScreenshotZipErrorCleanup> error_cleanup(ScreenshotZipErrorCleanup{ze});
	ScreenshotZipSourceOwner source(zip_source_buffer_create(nullptr, 0, 0, &ze));
	if (!source)
	{
		Console.Error("Cannot create screenshot ZIP source: %s", zip_error_strerror(&ze));
		return false;
	}

	if (zip_source_begin_write(source.get()) != 0)
	{
		Console.Error("Cannot begin screenshot ZIP write: %s", zip_error_strerror(zip_source_error(source.get())));
		return false;
	}
	source.get_deleter().phase = ScreenshotZipSourcePhase::Writing;

	png_structp png_ptr = png_create_write_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
	png_infop info_ptr = nullptr;
	if (!png_ptr)
	{
		Console.Error("Cannot create screenshot PNG writer.");
		return false;
	}

	const ScopedGuard<ScreenshotPngWriteCleanup> cleanup(ScreenshotPngWriteCleanup{png_ptr, info_ptr});

	info_ptr = png_create_info_struct(png_ptr);
	if (!info_ptr)
	{
		Console.Error("Cannot create screenshot PNG info.");
		return false;
	}

	std::vector<u32> opaque_row(row_width);

	if (setjmp(png_jmpbuf(png_ptr)))
		return false;

	png_set_write_fn(png_ptr, source.get(), WriteScreenshotPngData, FlushScreenshotPngData);
	constexpr int screenshot_compression_level = 5;
	constexpr int screenshot_channel_bits = 8;
	png_set_compression_level(png_ptr, screenshot_compression_level);
	png_set_IHDR(png_ptr, info_ptr, data.width, data.height, screenshot_channel_bits, PNG_COLOR_TYPE_RGBA,
		PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
	png_write_info(png_ptr, info_ptr);

	for (u32 y = 0; y < data.height; ++y)
	{
		const size_t row_offset = static_cast<size_t>(y) * row_width;
		std::copy_n(data.pixels.data() + row_offset, row_width, opaque_row.data());
		for (u32& pixel : opaque_row)
			pixel |= screenshot_opaque_alpha;
		png_write_row(png_ptr, reinterpret_cast<png_bytep>(opaque_row.data()));
	}

	png_write_end(png_ptr, nullptr);

	if (zip_source_commit_write(source.get()) != 0)
	{
		Console.Error("Cannot commit screenshot ZIP write: %s", zip_error_strerror(zip_source_error(source.get())));
		return false;
	}
	source.get_deleter().phase = ScreenshotZipSourcePhase::Committed;

	zip_source_t* const transferred_source = source.release();
	const zip_int64_t file_index = zip_file_add(zf, EntryFilename_Screenshot, transferred_source, 0);
	if (file_index < 0)
	{
		source.reset(transferred_source);
		Console.Error("Cannot add screenshot ZIP entry: %s", zip_strerror(zf));
		return false;
	}

	// png is already compressed, no point doing it twice
	if (zip_set_file_compression(zf, file_index, ZIP_CM_STORE, 0) != 0)
	{
		Console.Error("Cannot set screenshot ZIP compression: %s", zip_strerror(zf));
		return false;
	}
	return true;
}

[[nodiscard]] static std::optional<SaveStateScreenshotData> SaveState_ReadScreenshot(zip_t* const zf)
{
	const ZipFileHandle zff = zip_fopen_managed(zf, EntryFilename_Screenshot, 0);
	if (!zff)
		return std::nullopt;
	const std::optional<std::vector<u8>> png_data(ReadBinaryFileInZip(zff.get()));
	if (!png_data.has_value())
	{
		Console.Error("Cannot read screenshot PNG entry.");
		return std::nullopt;
	}
	if (png_data->empty())
	{
		Console.Error("Cannot decode screenshot: PNG entry is empty.");
		return std::nullopt;
	}
	png_image image = {};
	image.version = PNG_IMAGE_VERSION;
	const ScopedGuard<ScreenshotPngImageCleanup> cleanup(ScreenshotPngImageCleanup{image});
	if (png_image_begin_read_from_memory(&image, png_data->data(), png_data->size()) == 0)
	{
		Console.Error("Cannot read screenshot PNG header: %s", image.message);
		return std::nullopt;
	}
	if (image.width == 0)
	{
		Console.Error("Cannot decode screenshot: width is zero.");
		return std::nullopt;
	}
	if (image.height == 0)
	{
		Console.Error("Cannot decode screenshot: height is zero.");
		return std::nullopt;
	}
	const size_t pixel_width = image.width;
	const size_t pixel_height = image.height;
	const size_t maximum_row_bytes = std::min(static_cast<size_t>(std::numeric_limits<int>::max()),
		static_cast<size_t>(std::numeric_limits<png_int_32>::max()));
	if (pixel_width > maximum_row_bytes / sizeof(u32))
	{
		Console.Error("Cannot decode screenshot: row exceeds the native pitch range.");
		return std::nullopt;
	}
	if (pixel_height > static_cast<size_t>(std::numeric_limits<int>::max()))
	{
		Console.Error("Cannot decode screenshot: height exceeds the native dimension range.");
		return std::nullopt;
	}
	SaveStateScreenshotData decoded = {};
	if (pixel_width > decoded.pixels.max_size() / pixel_height)
	{
		Console.Error("Cannot decode screenshot: dimensions exceed pixel buffer capacity.");
		return std::nullopt;
	}
	decoded.width = image.width;
	decoded.height = image.height;
	decoded.pixels.resize(pixel_width * pixel_height);
	image.format = PNG_FORMAT_RGBA;
	const png_int_32 row_stride = static_cast<png_int_32>(pixel_width * sizeof(u32));
	if (png_image_finish_read(&image, nullptr, decoded.pixels.data(), row_stride, nullptr) == 0)
	{
		Console.Error("Cannot decode screenshot PNG: %s", image.message);
		return std::nullopt;
	}
	for (u32& pixel : decoded.pixels)
		pixel |= screenshot_opaque_alpha;
	return std::optional<SaveStateScreenshotData>(std::move(decoded));
}

// --------------------------------------------------------------------------------------
//  CompressThread_VmState
// --------------------------------------------------------------------------------------
static bool SaveState_AddToZip(zip_t* zf, ArchiveEntryList* srclist, const SaveStateScreenshotData* screenshot)
{
	zip_int32_t compression = ZIP_CM_DEFAULT;
	u32 compression_level = 0;

	if (EmuConfig.Savestate.CompressionType == SavestateCompressionMethod::Zstandard)
	{
		compression = ZIP_CM_ZSTD;

		if (EmuConfig.Savestate.CompressionRatio == SavestateCompressionLevel::Low)
			compression_level = 1;
		else if (EmuConfig.Savestate.CompressionRatio == SavestateCompressionLevel::Medium)
			compression_level = 3;
		else if (EmuConfig.Savestate.CompressionRatio == SavestateCompressionLevel::High)
			compression_level = 10;
		else if (EmuConfig.Savestate.CompressionRatio == SavestateCompressionLevel::VeryHigh)
			compression_level = 22;
	}
	else if (EmuConfig.Savestate.CompressionType == SavestateCompressionMethod::Deflate)
	{
		compression = ZIP_CM_DEFLATE;
		if (EmuConfig.Savestate.CompressionRatio == SavestateCompressionLevel::Low)
			compression_level = 1;
		else if (EmuConfig.Savestate.CompressionRatio == SavestateCompressionLevel::Medium)
			compression_level = 5;
		else if (EmuConfig.Savestate.CompressionRatio == SavestateCompressionLevel::High)
			compression_level = 7;
		else if (EmuConfig.Savestate.CompressionRatio == SavestateCompressionLevel::VeryHigh)
			compression_level = 9;
	}
	else if (EmuConfig.Savestate.CompressionType == SavestateCompressionMethod::Uncompressed)
	{
		compression = ZIP_CM_STORE;
		compression_level = 0;
	}

	// version indicator
	{
		struct VersionIndicator
		{
			u32 save_version;
			char version[STATE_PCSX2_VERSION_SIZE];
		};

		VersionIndicator* vi = static_cast<VersionIndicator*>(std::malloc(sizeof(VersionIndicator)));
		vi->save_version = srclist->save_version;
		if (BuildVersion::GitTaggedCommit)
		{
			StringUtil::Strlcpy(vi->version, BuildVersion::GitTag, std::size(vi->version));
		}
		else
		{
			StringUtil::Strlcpy(vi->version, "Unknown", std::size(vi->version));
		}

		zip_source_t* const zs = zip_source_buffer(zf, vi, sizeof(*vi), 1);
		if (!zs)
		{
			std::free(vi);
			return false;
		}

		// NOTE: Source should not be freed if successful.
		const s64 fi = zip_file_add(zf, EntryFilename_StateVersion, zs, ZIP_FL_ENC_UTF_8);
		if (fi < 0)
		{
			zip_source_free(zs);
			return false;
		}

		// Don't compress the version indicator file so that builds that don't
		// support a given compression method can at least still read it.
		zip_set_file_compression(zf, fi, ZIP_CM_STORE, 0);
	}

	const uint listlen = srclist->GetLength();
	for (uint i = 0; i < listlen; ++i)
	{
		const ArchiveEntry& entry = (*srclist)[i];
		if (!entry.GetDataSize())
			continue;

		zip_source_t* const zs = zip_source_buffer(zf, srclist->GetPtr(entry.GetDataIndex()), entry.GetDataSize(), 0);
		if (!zs)
			return false;

		const s64 fi = zip_file_add(zf, entry.GetFilename().c_str(), zs, ZIP_FL_ENC_UTF_8);
		if (fi < 0)
		{
			zip_source_free(zs);
			return false;
		}

		zip_set_file_compression(zf, fi, compression, compression_level);
	}

	if (screenshot)
	{
		if (!SaveState_CompressScreenshot(*screenshot, zf))
			return false;
	}

	return true;
}

bool SaveState_ZipToDisk(
	std::unique_ptr<ArchiveEntryList> srclist, std::unique_ptr<SaveStateScreenshotData> screenshot,
	const char* filename, Error* error)
{
	zip_error_t ze = {};
	const ScopedGuard<ScreenshotZipErrorCleanup> error_cleanup(ScreenshotZipErrorCleanup{ze});
	ScreenshotZipSourceOwner source(zip_source_file_create(filename, 0, 0, &ze));
	if (!source)
	{
		Error::SetStringFmt(error,
			TRANSLATE_FS("SaveState", "Failed to open zip file '{}' for save state: {}."),
			filename, zip_error_strerror(&ze));
		return false;
	}
	constexpr zip_flags_t create_flags = static_cast<zip_flags_t>(ZIP_CREATE) | static_cast<zip_flags_t>(ZIP_TRUNCATE);
	zip_source_t* const opening_source = source.release();
	ScreenshotArchiveOwner archive(zip_open_from_source(opening_source, static_cast<int>(create_flags), &ze), zip_discard);
	if (!archive)
	{
		source.reset(opening_source);
		Error::SetStringFmt(error,
			TRANSLATE_FS("SaveState", "Failed to open zip file '{}' for save state: {}."),
			filename, zip_error_strerror(&ze));
		return false;
	}

	// discard zip file if we fail saving something
	if (!SaveState_AddToZip(archive.get(), srclist.get(), screenshot.get()))
	{
		Error::SetStringFmt(error,
			TRANSLATE_FS("SaveState", "Failed to save state to zip file '{}'."), filename);
		return false;
	}

	// force the zip to close, this is the expensive part with libzip.
	zip_t* const closing_archive = archive.release();
	if (zip_close(closing_archive) != 0)
	{
		archive.reset(closing_archive);
		Error::SetStringFmt(error,
			TRANSLATE_FS("SaveState", "Failed to save state to zip file '{}': {}."), filename, zip_strerror(archive.get()));
		return false;
	}

	return true;
}

std::optional<SaveStateScreenshotData> SaveState_ReadScreenshot(const std::string& filename)
{
	zip_error_t ze = {};
	const ScopedGuard<ScreenshotZipErrorCleanup> error_cleanup(ScreenshotZipErrorCleanup{ze});
	const ZipArchiveHandle zf = zip_open_managed(filename.c_str(), ZIP_RDONLY, &ze);
	if (!zf)
	{
		Console.Error("Failed to open zip file '%s' for save state screenshot: %s", filename.c_str(), zip_error_strerror(&ze));
		return std::nullopt;
	}

	return SaveState_ReadScreenshot(zf.get());
}

static bool CheckVersion(const std::string& filename, zip_t* zf, u32& savever, Error* error)
{

	const ZipFileHandle zff = zip_fopen_managed(zf, EntryFilename_StateVersion, 0);
	if (!zff || zip_fread(zff.get(), &savever, sizeof(savever)) != sizeof(savever))
	{
		Error::SetString(error, "Savestate file does not contain version indicator.");
		return false;
	}

	char version_string[STATE_PCSX2_VERSION_SIZE];
	if (zip_fread(zff.get(), version_string, STATE_PCSX2_VERSION_SIZE) == STATE_PCSX2_VERSION_SIZE)
		version_string[STATE_PCSX2_VERSION_SIZE - 1] = 0;
	else
		StringUtil::Strlcpy(version_string, "Unknown", std::size(version_string));

	// Major version mismatch.  Means we can't load this savestate at all.  Support for it
	// was removed entirely.
	// check for a "minor" version incompatibility; which happens if the savestate being loaded is a newer version
	// than the emulator recognizes.  99% chance that trying to load it will just corrupt emulation or crash.
	constexpr u32 major_version_shift = 16;
	const u32 payload_version = savever & ~STATE_FORMAT_FLAGS;
	if (payload_version > g_SaveVersion || (payload_version >> major_version_shift) != (g_SaveVersion >> major_version_shift))
	{
		std::string current_emulator_version = BuildVersion::GitTag;
		if (current_emulator_version.empty())
		{
			current_emulator_version = "Unknown";
		}
		Error::SetString(error, fmt::format(TRANSLATE_FS("SaveState", "This save state was created with PCSX2 version {0}. It is no longer compatible "
																	  "with your current PCSX2 version {1}.\n\n"
																	  "If you have any unsaved progress on this save state, you can download the compatible PCSX2 version {0} "
																	  "from pcsx2.net, load the save state, and save your progress to the memory card."),
									version_string, current_emulator_version));
		return false;
	}

	return true;
}

static zip_int64_t CheckFileExistsInState(zip_t* zf, const char* name, bool required)
{
	const zip_int64_t index = zip_name_locate(zf, name, /*ZIP_FL_NOCASE*/ 0);
	if (index >= 0)
	{
		DevCon.WriteLn(Color_Green, " ... found '%s'", name);
		return index;
	}

	if (required)
		Console.WriteLn(Color_Red, " ... not found '%s'!", name);
	else
		DevCon.WriteLn(Color_Red, " ... not found '%s'!", name);

	return index;
}

static bool LoadInternalStructuresState(zip_t* zf, s64 index, u32 version, Error* error)
{
	zip_stat_t zst;
	if (zip_stat_index(zf, index, 0, &zst) != 0 || zst.size > std::numeric_limits<int>::max())
		return false;

	// Load all the internal data
	const ZipFileHandle zff = zip_fopen_index_managed(zf, index, 0);
	if (!zff)
		return false;

	std::vector<u8> buffer(zst.size);
	if (zip_fread(zff.get(), buffer.data(), buffer.size()) != static_cast<zip_int64_t>(buffer.size()))
		return false;

	memLoadingState state(buffer, version);
	if (!state.FreezeBios())
		return false;

	if (!state.FreezeInternals(error))
		return false;

	return true;
}

static bool ReadGuestHardware(zip_t* archive, VMManager::Internal::GuestHardwareSettings* settings, u8* iop_phase, Error* error)
{
	GuestHardwareStateV4 record{};
	const auto& hardware = record.bus.clocks;
	const auto& state = hardware.base;
	zip_stat_t stat;
	const ZipFileHandle file = zip_fopen_managed(archive, GUEST_HARDWARE_ENTRY, 0);
	if (!file || zip_stat(archive, GUEST_HARDWARE_ENTRY, 0, &stat) != 0 ||
		stat.size < sizeof(state) || stat.size > sizeof(record) ||
		zip_fread(file.get(), &record, stat.size) != static_cast<zip_int64_t>(stat.size) ||
		stat.size != GuestHardwareSize(state.version) || record.bus.fast_graphics_dma > 1 ||
		record.disc_read_rate > Pcsx2Config::SpeedhackOptions::DISC_RATE_MAX ||
		record.disc_seek_rate > Pcsx2Config::SpeedhackOptions::DISC_RATE_MAX ||
		(state.version >= 4 && state.version != DiscRateStateVersion(record.disc_read_rate, record.disc_seek_rate)) ||
		state.extra_memory > 1 || state.ee_cycle_rate < Pcsx2Config::SpeedhackOptions::MIN_EE_CYCLE_RATE ||
		state.ee_cycle_rate > Pcsx2Config::SpeedhackOptions::MAX_EE_CYCLE_RATE ||
		state.ee_cycle_skip > Pcsx2Config::SpeedhackOptions::MAX_EE_CYCLE_SKIP || hardware.iop_clock_rate > 3 ||
		hardware.vu0_clock_rate > 4 || hardware.vu1_clock_rate > 3 ||
		hardware.iop_clock_phase >= Pcsx2Config::SpeedhackOptions::ProcessorClockMultiplier(hardware.iop_clock_rate))
	{
		Error::SetString(error, "Invalid guest hardware configuration in save state.");
		return false;
	}

	const u32 ee_size = state.extra_memory ? Ps2MemSize::TotalRam : Ps2MemSize::MainRam;
	const u32 iop_size = state.extra_memory ? Ps2MemSize::TotalIopRam : Ps2MemSize::IopRam;
	if (zip_stat(archive, "eeMemory.bin", 0, &stat) != 0 || stat.size != ee_size ||
		zip_stat(archive, "iopMemory.bin", 0, &stat) != 0 || stat.size != iop_size)
	{
		Error::SetString(error, "Save state RAM entries disagree with its guest hardware configuration.");
		return false;
	}

	*settings = {true, state.extra_memory != 0, state.ee_cycle_rate, state.ee_cycle_skip, hardware.iop_clock_rate,
		hardware.vu0_clock_rate, hardware.vu1_clock_rate, record.bus.fast_graphics_dma != 0, record.disc_read_rate, record.disc_seek_rate};
	*iop_phase = hardware.iop_clock_phase;
	return true;
}

bool SaveState_UnzipFromDisk(const std::string& filename, Error* error)
{
	zip_error_t ze = {};
	const ZipArchiveHandle zf = zip_open_managed(filename.c_str(), ZIP_RDONLY, &ze);
	if (!zf)
	{
		Console.Error("Failed to open zip file '%s' for save state load: %s", filename.c_str(), zip_error_strerror(&ze));
		if (zip_error_code_zip(&ze) == ZIP_ER_NOENT)
			Error::SetString(error, "Savestate file does not exist.");
		else
			Error::SetString(error, fmt::format("Savestate zip error: {}", zip_error_strerror(&ze)));

		return false;
	}

	// look for version and screenshot information in the zip stream:
	u32 version;
	if (!CheckVersion(filename, zf.get(), version, error))
		return false;

	// check that all parts are included
	const s64 internal_index = CheckFileExistsInState(zf.get(), EntryFilename_InternalStructures, true);
	s64 entryIndices[std::size(SavestateEntries)];

	// Log any parts and pieces that are missing, and then generate an exception.
	bool allPresent = (internal_index >= 0);
	for (u32 i = 0; i < std::size(SavestateEntries); i++)
	{
		const bool required = SavestateEntries[i]->IsRequired();
		entryIndices[i] = CheckFileExistsInState(zf.get(), SavestateEntries[i]->GetFilename(), required);
		if (entryIndices[i] < 0 && required)
		{
			allPresent = false;
			break;
		}
	}
	if (!allPresent)
	{
		Error::SetString(error, "Some required components were not found or are incomplete.");
		return false;
	}

	std::optional<VMManager::Internal::GuestHardwareSettings> hardware;
	u8 restored_iop_phase = 0;
	if ((version & STATE_HAS_GUEST_HARDWARE) && !ReadGuestHardware(zf.get(), &hardware.emplace(), &restored_iop_phase, error))
		return false;

	PreLoadPrep();
	const auto previous_hardware = VMManager::Internal::ExchangeStateHardware(hardware);
	const bool rebuild_map = (hardware || previous_hardware) && (memGetExtraMemMode() != EmuConfig.Cpu.ExtraMemory);
	if (rebuild_map)
		memSetExtraMemMode(EmuConfig.Cpu.ExtraMemory);

	// The EE recompiler sizes its lookup tables from the active RAM map.
	VMManager::Internal::ClearCPUExecutionCaches();
	if (rebuild_map)
		SysMemory::Reset();

	auto reset_after_failure = [&previous_hardware]() {
		VMManager::Internal::ExchangeStateHardware(previous_hardware);
		VMManager::Reset();
	};

	if (!LoadInternalStructuresState(zf.get(), internal_index, version, error))
	{
		if (!error->IsValid())
			Error::SetString(error, "Save state corruption in internal structures.");

		reset_after_failure();
		return false;
	}

	for (u32 i = 0; i < std::size(SavestateEntries); ++i)
	{
		if (entryIndices[i] < 0)
		{
			SavestateEntries[i]->FreezeIn(nullptr);
			continue;
		}

		const ZipFileHandle zff = zip_fopen_index_managed(zf.get(), entryIndices[i], 0);
		if (!zff || !SavestateEntries[i]->FreezeIn(zff.get()))
		{
			Error::SetString(error, fmt::format("Save state corruption in {}.", SavestateEntries[i]->GetFilename()));
			reset_after_failure();
			return false;
		}
	}

	iopClockPhase = restored_iop_phase;
	PostLoadPrep(rebuild_map);
	return true;
}

void SaveState_ReportLoadErrorOSD(const std::string& message, std::optional<s32> slot, bool backup)
{
	std::string full_message;
	if (slot.has_value())
	{
		if (backup)
			full_message = fmt::format(
				TRANSLATE_FS("SaveState", "Failed to load state from backup slot {}: {}"), *slot, message);
		else
			full_message = fmt::format(
				TRANSLATE_FS("SaveState", "Failed to load state from slot {}: {}"), *slot, message);
	}
	else
	{
		full_message = fmt::format(TRANSLATE_FS("SaveState", "Failed to load state: {}"), message);
	}

	Host::AddIconOSDMessage("LoadState", ICON_FA_TRIANGLE_EXCLAMATION,
		full_message, Host::OSD_WARNING_DURATION);
}

void SaveState_ReportSaveErrorOSD(const std::string& message, std::optional<s32> slot)
{
	std::string full_message;
	if (slot.has_value())
		full_message = fmt::format(
			TRANSLATE_FS("SaveState", "Failed to save state to slot {}: {}"), *slot, message);
	else
		full_message = fmt::format(TRANSLATE_FS("SaveState", "Failed to save state: {}"), message);

	Host::AddIconOSDMessage("SaveState", ICON_FA_TRIANGLE_EXCLAMATION,
		full_message, Host::OSD_WARNING_DURATION);
}
