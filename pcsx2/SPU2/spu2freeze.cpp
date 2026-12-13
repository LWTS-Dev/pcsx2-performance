// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "SPU2/defs.h"
#include "SPU2/spu2.h" // hopefully temporary, until I resolve lClocks depdendency
#include "MemoryTypes.h"
#include "common/Console.h"

#include <array>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <type_traits>

namespace SPU2Savestate
{
	// Arbitrary ID to identify SPU2 saves.
	static constexpr u32 SAVE_ID = 0x1227521;

	// versioning for saves.
	// Increment this when changes to the savestate system are made.
	static constexpr u32 SAVE_VERSION = 0x000e;

	namespace
	{
		struct DmaOffset
		{
			uptr value = 0;
		};

		struct DmaOffsets
		{
			DmaOffset write;
			DmaOffset read;
		};

		constexpr uptr null_dma_offset = std::numeric_limits<uptr>::max();
		static_assert(sizeof(uptr) == sizeof(u16*));
		static_assert(std::is_trivially_copyable_v<V_Core>);

		[[nodiscard]] std::optional<DmaOffset> EncodeDmaOffset(const u16* const pointer, std::span<const u8> memory)
		{
			if (!pointer)
				return DmaOffset{null_dma_offset};
			const uptr address = reinterpret_cast<uptr>(pointer);
			const uptr base = reinterpret_cast<uptr>(memory.data());
			if (address < base)
				return std::nullopt;
			const uptr offset = address - base;
			if (offset > memory.size())
				return std::nullopt;
			return DmaOffset{offset};
		}

		void WriteDmaOffset(u16*& slot, const DmaOffset offset)
		{
			std::memcpy(static_cast<void*>(std::addressof(slot)), std::addressof(offset.value), sizeof(offset.value));
		}

		[[nodiscard]] DmaOffset ReadDmaOffset(u16* const& slot)
		{
			DmaOffset offset;
			std::memcpy(std::addressof(offset.value), static_cast<const void*>(std::addressof(slot)), sizeof(offset.value));
			return offset;
		}

		[[nodiscard]] std::optional<u16*> DecodeDmaOffset(const DmaOffset offset, std::span<u8> memory)
		{
			if (offset.value == null_dma_offset)
			{
				return std::optional<u16*>{nullptr};
			}
			// Older states allowed offsets through the end of the 128 MiB host backing array.
			constexpr uptr legacy_window_end = uptr{128} << 20u;
			if (offset.value > legacy_window_end)
			{
				return std::nullopt;
			}
			return reinterpret_cast<u16*>(memory.data() + (offset.value & (memory.size() - 1u)));
		}
	} // namespace

	static void wipe_the_cache()
	{
		std::fill_n(pcm_cache_valid, pcm_BlockCount, false);
		std::memset(pcm_voice_samples, 0, sizeof(pcm_voice_samples));
	}
} // namespace SPU2Savestate

struct SPU2Savestate::DataBlock
{
	u32 spu2id; // SPU2 state identifier lets ZeroGS/PeopsSPU2 know this isn't their state)
	u8 unkregs[0x10000]; // SPU2 raw register memory
	u8 mem[0x200000]; // SPU2 raw sample memory

	u32 version; // SPU2 version identifier
	V_Core Cores[2];
	V_SPDIF Spdif;
	u16 OutPos;
	u16 InputPos;
	u32 Cycles;
	u64 lClocks;
	int PlayMode;
};

s32 SPU2Savestate::FreezeIt(DataBlock& spud)
{
	if (!iopMem)
	{
		Console.Error("Cannot save SPU2 state: IOP memory is unavailable.");
		return -1;
	}
	const std::span<const u8> iop_memory(iopMem->Main, Ps2MemSize::ExposedIopRam);
	std::array<DmaOffsets, std::extent_v<decltype(Cores)>> offsets;
	for (size_t i = 0; i < offsets.size(); i++)
	{
		const std::optional<DmaOffset> write = EncodeDmaOffset(Cores[i].DMAPtr, iop_memory);
		if (!write.has_value())
		{
			Console.Error("Cannot save SPU2 state: core %zu DMA write pointer is outside IOP memory.", i);
			return -1;
		}
		const std::optional<DmaOffset> read = EncodeDmaOffset(Cores[i].DMARPtr, iop_memory);
		if (!read.has_value())
		{
			Console.Error("Cannot save SPU2 state: core %zu DMA read pointer is outside IOP memory.", i);
			return -1;
		}
		offsets[i] = DmaOffsets{write.value(), read.value()};
	}

	spud.spu2id = SAVE_ID;
	spud.version = SAVE_VERSION;

	std::memcpy(spud.unkregs, spu2regs, sizeof(spud.unkregs));
	std::memcpy(spud.mem, _spu2mem, sizeof(spud.mem));

	std::memcpy(spud.Cores, Cores, sizeof(Cores));
	std::memcpy(&spud.Spdif, &Spdif, sizeof(Spdif));

	// Convert pointers to offsets so we can safely restore them when loading.
	// We use -1 for null, and anything else as an offset from iop memory.
	for (size_t i = 0; i < offsets.size(); i++)
	{
		WriteDmaOffset(spud.Cores[i].DMAPtr, offsets[i].write);
		WriteDmaOffset(spud.Cores[i].DMARPtr, offsets[i].read);
		for (V_Voice& voice : spud.Cores[i].Voices)
			voice.SBuffer = nullptr;
	}

	spud.OutPos = OutPos;
	spud.InputPos = InputPos;
	spud.Cycles = Cycles;
	spud.lClocks = lClocks;
	spud.PlayMode = PlayMode;

	// note: Don't save the cache.  PCSX2 doesn't offer a safe method of predicting
	// the required size of the savestate prior to saving, plus this is just too
	// "implementation specific" for the intended spec of a savestate.  Let's just
	// force the user to rebuild their cache instead.

	return 0;
}

s32 SPU2Savestate::ThawIt(DataBlock& spud)
{
	if (spud.spu2id != SAVE_ID || spud.version < SAVE_VERSION)
	{
		fprintf(stderr, "\n*** SPU2 Warning:\n");
		if (spud.spu2id == SAVE_ID)
			fprintf(stderr, "\tSavestate version is from an older version of PCSX2.\n");
		else
			fprintf(stderr, "\tThe savestate you are trying to load is incorrect or corrupted.\n");

		fprintf(stderr,
			"\tAudio may not recover correctly.  Save your game to memorycard, reset,\n\n"
			"\tand then continue from there.\n\n");

		// Do *not* reset the cores.
		// We'll need some "hints" as to how the cores should be initialized, and the
		// only way to get that is to use the game's existing core settings and hope
		// they kinda match the settings for the savestate (IRQ enables and such).

		// adpcm cache : Clear all the cache flags and buffers.

		wipe_the_cache();
		return 0;
	}
	if (!iopMem)
	{
		Console.Error("Cannot restore SPU2 state: IOP memory is unavailable.");
		return -1;
	}

	const std::span<u8> iop_memory(iopMem->Main, Ps2MemSize::ExposedIopRam);
	std::array<V_Core, std::extent_v<decltype(Cores)>> restored;
	static_assert(sizeof(restored) == sizeof(spud.Cores));
	std::memcpy(restored.data(), spud.Cores, sizeof(spud.Cores));
	for (size_t i = 0; i < restored.size(); i++)
	{
		V_Core& core = restored[i];
		const std::optional<u16*> write = DecodeDmaOffset(ReadDmaOffset(core.DMAPtr), iop_memory);
		if (!write.has_value())
		{
			Console.Error("Cannot restore SPU2 state: core %zu DMA write offset is outside IOP memory.", i);
			return -1;
		}
		const std::optional<u16*> read = DecodeDmaOffset(ReadDmaOffset(core.DMARPtr), iop_memory);
		if (!read.has_value())
		{
			Console.Error("Cannot restore SPU2 state: core %zu DMA read offset is outside IOP memory.", i);
			return -1;
		}
		core.DMAPtr = write.value();
		core.DMARPtr = read.value();
		for (size_t v = 0; v < std::size(core.Voices); v++)
		{
			const size_t cache_index = core.Voices[v].NextA / static_cast<u32>(pcm_WordsPerBlock);
			if (cache_index >= std::size(pcm_cache_data))
			{
				Console.Error("Cannot restore SPU2 state: core %zu voice %zu cache index is out of range.", i, v);
				return -1;
			}
			// Legacy saves resumed with a zeroed block until the next header.
			core.Voices[v].SBuffer = pcm_voice_samples[i][v];
		}
	}

	std::memcpy(spu2regs, spud.unkregs, sizeof(spud.unkregs));
	std::memcpy(_spu2mem, spud.mem, sizeof(spud.mem));
	std::memcpy(Cores, restored.data(), sizeof(Cores));
	std::memcpy(&Spdif, &spud.Spdif, sizeof(Spdif));
	OutPos = spud.OutPos;
	InputPos = spud.InputPos;
	Cycles = spud.Cycles;
	lClocks = spud.lClocks;
	PlayMode = spud.PlayMode;
	wipe_the_cache();
	return 0;
}

void SPU2::SaveVoiceBlocks(VoiceBlocksV1& blocks)
{
	static_assert(std::is_same_v<decltype(blocks.samples), decltype(pcm_voice_samples)>);
	blocks = {};
	for (size_t i = 0; i < std::size(Cores); ++i)
	{
		for (size_t v = 0; v < V_Core::NumVoices; ++v)
		{
			if (const s16* samples = Cores[i].Voices[v].SBuffer)
			{
				blocks.active |= u64{1} << (i * V_Core::NumVoices + v);
				std::copy_n(samples, pcm_DecodedSamplesPerBlock, blocks.samples[i][v]);
			}
		}
	}
}

void SPU2::LoadVoiceBlocks(const VoiceBlocksV1& blocks)
{
	std::memcpy(pcm_voice_samples, blocks.samples, sizeof(pcm_voice_samples));
	for (size_t i = 0; i < std::size(Cores); ++i)
	{
		for (size_t v = 0; v < V_Core::NumVoices; ++v)
		{
			const u64 bit = u64{1} << (i * V_Core::NumVoices + v);
			Cores[i].Voices[v].SBuffer = (blocks.active & bit) ? pcm_voice_samples[i][v] : nullptr;
		}
	}
}

s32 SPU2Savestate::SizeIt()
{
	static_assert(sizeof(DataBlock) <= static_cast<size_t>(std::numeric_limits<s32>::max()));
	return static_cast<s32>(sizeof(DataBlock));
}

s32 SPU2freeze(FreezeAction mode, freezeData* data)
{
	if (!data)
	{
		Console.Error("Cannot freeze SPU2 state: the descriptor is null.");
		return -1;
	}
	if (mode == FreezeAction::Size)
	{
		data->size = SPU2Savestate::SizeIt();
		return 0;
	}
	if (mode != FreezeAction::Load && mode != FreezeAction::Save)
	{
		Console.Error("Cannot freeze SPU2 state: the action is invalid.");
		return -1;
	}
	if (!data->data)
	{
		Console.Error("Cannot freeze SPU2 state: the buffer is null.");
		return -1;
	}
	if (data->size < SPU2Savestate::SizeIt())
	{
		Console.Error("Cannot freeze SPU2 state: the buffer is too small.");
		return -1;
	}

	static_assert(std::is_trivially_copyable_v<SPU2Savestate::DataBlock>);
	const std::unique_ptr<SPU2Savestate::DataBlock> spud(new (std::nothrow) SPU2Savestate::DataBlock);
	if (!spud)
	{
		Console.Error("Cannot freeze SPU2 state: failed to allocate the state buffer.");
		return -1;
	}

	if (mode == FreezeAction::Load)
	{
		std::memcpy(spud.get(), data->data, sizeof(*spud));
		return SPU2Savestate::ThawIt(*spud);
	}

	std::memset(spud.get(), 0, sizeof(*spud));
	const s32 result = SPU2Savestate::FreezeIt(*spud);
	if (result != 0)
		return result;
	std::memcpy(data->data, spud.get(), sizeof(*spud));
	return 0;
}
