// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "PerformanceMetrics.h"
#include "GS/GSPerfMon.h"
#include "GS/Renderers/HW/GSTextureCache.h"
#include "GS.h"
#include "GS/GSLzma.h"
#include "GSDumpReplayer.h"
#include "GameList.h"
#include "Gif.h"
#include "Gif_Unit.h"
#include "Host.h"
#include "ImGui/ImGuiManager.h"
#include "ImGui/ImGuiOverlays.h"
#include "MTGS.h"
#include "R3000A.h"
#include "R5900.h"
#include "VMManager.h"
#include "VUmicro.h"

#include "imgui.h"

#include "fmt/format.h"

#include "common/Error.h"
#include "common/FileSystem.h"
#include "common/Path.h"
#include "common/Threading.h"
#include "common/Timer.h"

#include <algorithm>
#include <atomic>
#include <cinttypes>
#include <cmath>
#include <cstring>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <span>
#include <utility>

namespace
{
	enum class GSDumpInitialState : u8
	{
		Pending,
		Loaded,
		Failed,
	};
} // namespace

static void GSDumpReplayerCpuReserve();
static void GSDumpReplayerCpuShutdown();
static void GSDumpReplayerCpuReset();
static void GSDumpReplayerCpuStep();
static void GSDumpReplayerCpuExecute();
static void GSDumpReplayerExitExecution();
static void GSDumpReplayerCancelInstruction();
static void GSDumpReplayerCpuClear(u32, u32);

static std::unique_ptr<GSDumpFile> s_dump_file;
static u32 s_current_packet = 0;
static u32 s_dump_frame_number = 0;
static s32 s_dump_loop_count = 0;
static bool s_dump_running = false;
static GSDumpInitialState s_initial_state = GSDumpInitialState::Loaded;
static u64 s_frame_ticks = 0;
static u64 s_next_frame_time = 0;
static bool s_is_dump_runner = false;
static bool s_dump_perf_metrics = true;

static bool s_use_frame_range = false;
static bool s_init_frame_range = false;
static u32 s_frame_start = 0;
static u32 s_frame_end = 0;
static u32 s_frame_start_packet = 0;
static u32 s_frame_end_packet = 0;

static GSPerfMon s_total_gs_stats;
static GSPerfMon s_last_g_perfmon;
static u64 s_peak_texture_cache_bytes = 0;
static u64 s_total_frames = 0;
static u64 s_total_drawn_frames = 0;

R5900cpu GSDumpReplayerCpu = {
	GSDumpReplayerCpuReserve,
	GSDumpReplayerCpuShutdown,
	GSDumpReplayerCpuReset,
	GSDumpReplayerCpuStep,
	GSDumpReplayerCpuExecute,
	GSDumpReplayerExitExecution,
	GSDumpReplayerCancelInstruction,
	GSDumpReplayerCpuClear};

static InterpVU0 gsDumpVU0;
static InterpVU1 gsDumpVU1;

bool GSDumpReplayer::IsReplayingDump()
{
	return static_cast<bool>(s_dump_file);
}

bool GSDumpReplayer::IsRunner()
{
	return s_is_dump_runner;
}

void GSDumpReplayer::SetIsDumpRunner(bool is_runner, bool dump_perf)
{
	s_is_dump_runner = is_runner;
	s_dump_perf_metrics = dump_perf;
}

void GSDumpReplayer::SetLoopCount(s32 loop_count)
{
	if (loop_count == std::numeric_limits<s32>::min())
	{
		s_dump_loop_count = loop_count;
		return;
	}

	s_dump_loop_count = loop_count - 1;
}

int GSDumpReplayer::GetLoopCount()
{
	return s_dump_loop_count;
}

void GSDumpReplayer::SetFrameRange(bool use, u32 start, u32 end)
{
	s_use_frame_range = use;
	s_frame_start = start;
	s_frame_end = end;
}

bool GSDumpReplayer::Initialize(const char* filename, Error* error)
{
	const Common::Timer timer;
	Console.WriteLn("(GSDumpReplayer) Reading file '%s'...", filename);

	Error dump_error;
	s_dump_file = GSDumpFile::OpenGSDump(filename, &dump_error);
	if (!s_dump_file || !s_dump_file->ReadFile(&dump_error))
	{
		Error::SetStringFmt(error, TRANSLATE_FS("GSDumpReplayer", "Failed to open or read '{}': {}"),
			Path::GetFileName(filename), dump_error.GetDescription());
		s_dump_file.reset();
		return false;
	}

	if (s_dump_file->GetPackets().empty())
	{
		Error::SetString(error, TRANSLATE_STR("GSDumpReplayer", "The GS dump contains no packets to replay."));
		s_dump_file.reset();
		return false;
	}

	Console.WriteLn("(GSDumpReplayer) Read file in %.2f ms.", timer.GetTimeMilliseconds());

	// We replace all CPUs.
	Cpu = &GSDumpReplayerCpu;
	psxCpu = &psxInt;
	CpuVU0 = &gsDumpVU0;
	CpuVU1 = &gsDumpVU1;

	// loop infinitely by default
	s_dump_loop_count = -1;

	return true;
}

bool GSDumpReplayer::ChangeDump(const char* filename)
{
	Console.WriteLn("(GSDumpReplayer) Switching to '%s'...", filename);

	if (!VMManager::IsGSDumpFileName(filename))
	{
		Host::ReportFormattedErrorAsync("GSDumpReplayer", "'%s' is not a GS dump.", filename);
		return false;
	}

	Error error;
	std::unique_ptr<GSDumpFile> new_dump(GSDumpFile::OpenGSDump(filename, &error));
	if (!new_dump || !new_dump->ReadFile(&error))
	{
		Host::ReportErrorAsync("GSDumpReplayer", fmt::format("Failed to open or read '{}': {}",
													 Path::GetFileName(filename), error.GetDescription()));
		return false;
	}

	if (new_dump->GetPackets().empty())
	{
		Host::ReportFormattedErrorAsync("GSDumpReplayer", "The GS dump contains no packets to replay.");
		return false;
	}

	s_dump_file = std::move(new_dump);
	s_current_packet = 0;

	// Don't forget to reset the GS!
	GSDumpReplayerCpuReset();
	return true;
}

void GSDumpReplayer::Shutdown()
{
	Console.WriteLn("(GSDumpReplayer) Shutting down.");

	DumpStats();

	Cpu = nullptr;
	psxCpu = nullptr;
	CpuVU0 = nullptr;
	CpuVU1 = nullptr;
	s_dump_file.reset();
}

std::string GSDumpReplayer::GetDumpSerial()
{
	std::string ret;

	if (!s_dump_file->GetSerial().empty())
	{
		ret = s_dump_file->GetSerial();
	}
	else if (s_dump_file->GetCRC() != 0)
	{
		// old dump files don't have serials, but we have the crc...
		// so, let's try searching the game list for a crc match.
		const std::unique_lock<std::recursive_mutex> lock = GameList::GetLock();
		const GameList::Entry* const entry = GameList::GetEntryByCRC(s_dump_file->GetCRC());
		if (entry)
			ret = entry->serial;
	}

	return ret;
}

u32 GSDumpReplayer::GetDumpCRC()
{
	return s_dump_file->GetCRC();
}

u32 GSDumpReplayer::GetFrameNumber()
{
	return s_dump_frame_number;
}

void GSDumpReplayerCpuReserve()
{
}

void GSDumpReplayerCpuShutdown()
{
}

void GSDumpReplayerCpuReset()
{
	s_initial_state = GSDumpInitialState::Pending;
	s_current_packet = 0;
	s_dump_frame_number = 0;
	s_total_gs_stats.Reset();
	s_last_g_perfmon.Reset();
	s_peak_texture_cache_bytes = 0;
	s_init_frame_range = false;
	s_frame_start_packet = 0;
	s_frame_end_packet = 0;
	s_total_frames = 0;
	s_total_drawn_frames = 0;
}

[[nodiscard]] static GSDumpInitialState GSDumpReplayerLoadInitialState()
{
	if (!s_dump_file)
	{
		Host::ReportFormattedErrorAsync("GSDumpReplayer", "No GS dump is loaded. Skipping state load.");
		return GSDumpInitialState::Failed;
	}

	if (!MTGS::IsOpen())
	{
		Host::ReportFormattedErrorAsync("GSDumpReplayer", "The GS thread is closed. Skipping state load.");
		return GSDumpInitialState::Failed;
	}

	const std::span<const u8> state_data(s_dump_file->GetStateData());
	if (state_data.size() < sizeof(u32))
	{
		Host::ReportFormattedErrorAsync("GSDumpReplayer", "The GS dump state header is truncated. Skipping state load.");
		return GSDumpInitialState::Failed;
	}

	if (state_data.size() > static_cast<size_t>(std::numeric_limits<int>::max()))
	{
		Host::ReportFormattedErrorAsync("GSDumpReplayer", "The GS dump state exceeds the supported byte count. Skipping state load.");
		return GSDumpInitialState::Failed;
	}

	// reset GS registers to initial dump values
	std::memcpy(PS2MEM_GS, s_dump_file->GetRegsData().data(),
		std::min(Ps2MemSize::GSregs, static_cast<u32>(s_dump_file->GetRegsData().size())));

	// load GS state
	freezeData fd = {static_cast<int>(state_data.size()), const_cast<u8*>(state_data.data())};
	MTGS::FreezeData mfd = {&fd, 0};
	MTGS::Freeze(FreezeAction::Load, mfd);
	if (mfd.retval != 0)
	{
		Host::ReportFormattedErrorAsync("GSDumpReplayer", "Failed to load GS state.");
		return GSDumpInitialState::Failed;
	}

	return GSDumpInitialState::Loaded;
}

static void GSDumpReplayerSendPacketToMTGS(const GIF_PATH path, const u8* const data, const size_t length)
{
	if (length == 0)
		return;

	if (!data)
	{
		Console.Error("GSDumpReplayer: transfer payload is null. Skipping transfer");
		return;
	}

	constexpr u32 gif_quadword_bytes = 16;
	if ((length % gif_quadword_bytes) != 0)
	{
		Console.Error("GSDumpReplayer: transfer length %zu is not quadword aligned. Skipping transfer", length);
		return;
	}

	const size_t path_index = static_cast<size_t>(path);
	if (path_index >= std::size(gifUnit.gifPath))
	{
		Console.Error("GSDumpReplayer: GIF path %zu is invalid. Skipping transfer", path_index);
		return;
	}

	if constexpr (COPY_GS_PACKET_TO_MTGS != 0)
	{
		constexpr size_t command_quadwords = 1;
		constexpr size_t empty_ring_quadwords = 1;
		constexpr size_t maximum_copy_quadwords = static_cast<size_t>(MTGS::RingBufferSize) - command_quadwords - empty_ring_quadwords;
		if ((length / gif_quadword_bytes) > maximum_copy_quadwords)
		{
			Console.Error("GSDumpReplayer: transfer length %zu exceeds the copy transport capacity. Skipping transfer", length);
			return;
		}
	}

	Gif_Path& gifPath = gifUnit.gifPath[path_index];
	if (!gifPath.buffer)
	{
		Console.Error("GSDumpReplayer: GIF path buffer is not allocated. Skipping transfer");
		return;
	}

	constexpr u32 maximum_safe_gif_buffer_bytes = static_cast<u32>(std::numeric_limits<s32>::max() / 2);
	if (gifPath.buffSize > maximum_safe_gif_buffer_bytes)
	{
		Console.Error("GSDumpReplayer: GIF path buffer exceeds the supported signed arithmetic range. Skipping transfer");
		return;
	}

	if (gifPath.buffLimit > gifPath.buffSize)
	{
		Console.Error("GSDumpReplayer: GIF path wrap limit exceeds its buffer. Skipping transfer");
		return;
	}

	if (gifPath.curSize > gifPath.buffSize)
	{
		Console.Error("GSDumpReplayer: GIF path cursor exceeds its buffer. Skipping transfer");
		return;
	}

	if (gifPath.curOffset != gifPath.curSize)
	{
		Console.Error("GSDumpReplayer: GIF path has unsubmitted bytes. Skipping transfer");
		return;
	}

	if (gifPath.gsPack.size != 0)
	{
		Console.Error("GSDumpReplayer: GIF path has a CPU-parsed partial packet. Skipping transfer");
		return;
	}

	const u32 maximum_chunk_bytes = gifPath.buffSize - (gifPath.buffSize % gif_quadword_bytes);
	if (maximum_chunk_bytes == 0)
	{
		Console.Error("GSDumpReplayer: GIF path buffer cannot hold a quadword. Skipping transfer");
		return;
	}

	if constexpr (COPY_GS_PACKET_TO_MTGS != 0)
	{
		if (length > maximum_chunk_bytes)
		{
			Console.Error("GSDumpReplayer: transfer length %zu exceeds the copy transport path buffer. Skipping transfer", length);
			return;
		}
	}

	std::span<const u8> remaining(data, length);
	while (!remaining.empty())
	{
		const u32 chunk_bytes = static_cast<u32>(std::min(remaining.size(), static_cast<size_t>(maximum_chunk_bytes)));
		const std::span<const u8> chunk = remaining.first(chunk_bytes);
		gifPath.CopyGSPacketData(const_cast<u8*>(chunk.data()), chunk_bytes);

		GS_Packet gsPack;
		gsPack.offset = gifPath.curOffset;
		gsPack.size = chunk_bytes;
		gifPath.curOffset += chunk_bytes;
		Gif_AddCompletedGSPacket(gsPack, path);
		remaining = remaining.subspan(chunk_bytes);
	}
}

static void GSDumpReplayerUpdateFrameLimit()
{
	constexpr u32 default_frame_limit = 60;
	const u32 frame_limit = static_cast<u32>(default_frame_limit * VMManager::GetTargetSpeed());

	if (frame_limit > 0)
		s_frame_ticks = (GetTickFrequency() + (frame_limit / 2)) / frame_limit;
	else
		s_frame_ticks = 0;
}

static void GSDumpReplayerFrameLimit()
{
	if (s_frame_ticks == 0)
		return;

	// Frame limiter
	u64 now = GetCPUTicks();
	constexpr u64 milliseconds_per_second = 1000;
	const s64 ms = static_cast<s64>(GetTickFrequency() / milliseconds_per_second);
	if (ms <= 0)
	{
		Console.Error("GSDumpReplayer: tick frequency is too low for millisecond pacing. Skipping frame limiter");
		return;
	}

	const s64 sleep = static_cast<s64>(s_next_frame_time - now - static_cast<u64>(ms));
	if (sleep > ms)
	{
		const s64 sleep_ms = sleep / ms;
		if (sleep_ms > std::numeric_limits<s32>::max())
		{
			Console.Error("GSDumpReplayer: frame pacing delay exceeds the supported millisecond count. Skipping frame limiter");
			return;
		}

		Threading::Sleep(static_cast<s32>(sleep_ms));
	}
	while ((now = GetCPUTicks()) < s_next_frame_time)
		ShortSpin();
	s_next_frame_time = std::max(now, s_next_frame_time + s_frame_ticks);
}

void AdvanceNextLoop()
{
	const bool end_of_dump = (s_current_packet == static_cast<u32>(s_dump_file->GetPackets().size()));
	if (end_of_dump || (s_init_frame_range && s_current_packet > s_frame_end_packet))
	{
		s_dump_frame_number = 0;
		if (s_dump_loop_count > 0)
			s_dump_loop_count--;
		else if (s_dump_loop_count == 0)
		{
			Host::RequestVMShutdown(false, false, false);
			s_dump_running = false;
		}
	}
}

void UpdateFrameRangePacketsOnVSync()
{
	if (s_use_frame_range && !s_init_frame_range)
	{
		if (s_dump_frame_number == s_frame_start)
		{
			// +1 since the current packet is the previous frame VSync packet.
			s_frame_start_packet = s_current_packet + 1;
		}
		else if (s_dump_frame_number >= s_frame_end && s_frame_end > s_frame_start)
		{
			// Current packet is the VSync packet of the last frame we want to loop over.
			s_frame_end_packet = s_current_packet;
			s_init_frame_range = true;
		}
	}
}

void CheckFrameRange()
{
	if (s_init_frame_range)
	{
		if (s_current_packet > s_frame_end_packet || s_current_packet < s_frame_start_packet)
		{
			s_dump_frame_number = s_frame_start;
			s_current_packet = s_frame_start_packet;
		}
	}
	else if (s_current_packet == static_cast<u32>(s_dump_file->GetPackets().size()))
	{
		// This will run if the frame range goes past the end of the dump.
		s_frame_end_packet = s_current_packet;
		s_init_frame_range = true;
	}
}

void GSDumpReplayerCpuStep()
{
	if (s_initial_state == GSDumpInitialState::Failed)
	{
		GSDumpReplayerExitExecution();
		return;
	}

	if (s_initial_state == GSDumpInitialState::Pending)
	{
		const GSDumpInitialState load_result = GSDumpReplayerLoadInitialState();
		if (load_result != GSDumpInitialState::Loaded)
		{
			s_initial_state = GSDumpInitialState::Failed;
			Host::RequestVMShutdown(false, false, false);
			GSDumpReplayerExitExecution();
			return;
		}

		s_initial_state = GSDumpInitialState::Loaded;
		PerformanceMetrics::StartSavingMetrics(UINT32_MAX);
	}

	// Get the next packet.
	const GSDumpFile::GSData& packet = s_dump_file->GetPackets()[s_current_packet];

	switch (packet.id)
	{
		case GSDumpTypes::GSType::Transfer:
		{
			if (packet.length == 0)
				break;

			switch (packet.path)
			{
				case GSDumpTypes::GSTransferPath::Path1Old:
				{
					constexpr size_t path1_old_buffer_bytes = 16384;
					if (packet.length > path1_old_buffer_bytes)
					{
						Console.Error("GSDumpReplayer: Path1Old transfer exceeds 16KB buffer. Skipping transfer");
						break;
					}
					const std::unique_ptr<u8[]> data = std::make_unique_for_overwrite<u8[]>(path1_old_buffer_bytes);
					std::memcpy(data.get(), packet.data, packet.length);
					GSDumpReplayerSendPacketToMTGS(GIF_PATH_1, data.get(), packet.length);
				}
				break;

				case GSDumpTypes::GSTransferPath::Path1New:
				case GSDumpTypes::GSTransferPath::Path2:
				case GSDumpTypes::GSTransferPath::Path3:
				{
					GSDumpReplayerSendPacketToMTGS(static_cast<GIF_PATH>(static_cast<u8>(packet.path) - 1),
						packet.data, packet.length);
				}
				break;

				default:
					break;
			}
			break;
		}

		case GSDumpTypes::GSType::VSync:
		{
			s_dump_frame_number++;
			GSDumpReplayerUpdateFrameLimit();
			GSDumpReplayerFrameLimit();
			MTGS::PostVsyncStart(false);
			VMManager::Internal::VSyncOnCPUThread();
			if (VMManager::Internal::IsExecutionInterrupted())
				GSDumpReplayerExitExecution();
			Host::PumpMessagesOnCPUThread();
			UpdateFrameRangePacketsOnVSync();
		}
		break;

		case GSDumpTypes::GSType::ReadFIFO2:
		{
			u32 size;
			std::memcpy(&size, packet.data, sizeof(size));

			constexpr int fifo_quadword_bytes = 16;
			constexpr size_t fifo_padding_quadwords = 1;
			constexpr u32 maximum_fifo_read_quadwords = static_cast<u32>(std::numeric_limits<int>::max() / fifo_quadword_bytes);
			if (size > maximum_fifo_read_quadwords)
			{
				Console.Error("GSDumpReplayer: FIFO read of %u quadwords exceeds the supported byte count. Skipping read", size);
				break;
			}

			const size_t read_quadwords = static_cast<size_t>(size);
			if (read_quadwords > (std::numeric_limits<size_t>::max() / fifo_quadword_bytes) - fifo_padding_quadwords)
			{
				Console.Error("GSDumpReplayer: FIFO read of %u quadwords exceeds the padded buffer capacity. Skipping read", size);
				break;
			}

			// Allocate an extra quadword, some transfers write too much (e.g. Lego Racers 2 with Z24 downloads).
			const size_t buffer_bytes = (read_quadwords + fifo_padding_quadwords) * fifo_quadword_bytes;
			const std::unique_ptr<u8[]> arr = std::make_unique_for_overwrite<u8[]>(buffer_bytes);
			MTGS::InitAndReadFIFO(arr.get(), size);
		}
		break;

		case GSDumpTypes::GSType::Registers:
		{
			std::memcpy(PS2MEM_GS, packet.data, std::min(static_cast<size_t>(packet.length), static_cast<size_t>(Ps2MemSize::GSregs)));
		}
		break;
	}

	// Increment the packet counter.
	s_current_packet++;

	// Increment the loop counter.
	AdvanceNextLoop();

	// Adjust packet index based on the frame range we're replaying.
	CheckFrameRange();

	// Loop packet index.
	s_current_packet %= static_cast<u32>(s_dump_file->GetPackets().size());
}

void GSDumpReplayerCpuExecute()
{
	s_dump_running = true;
	s_next_frame_time = GetCPUTicks();

	while (s_dump_running)
	{
		GSDumpReplayerCpuStep();
	}
}

void GSDumpReplayerExitExecution()
{
	s_dump_running = false;
}

void GSDumpReplayerCancelInstruction()
{
}

void GSDumpReplayerCpuClear(u32, u32)
{
}

void GSDumpReplayer::RenderUI()
{
	const float scale = ImGuiManager::GetGlobalScale();
	const float shadow_offset = std::ceil(1.0f * scale);
	const float margin = std::ceil(GSConfig.OsdMargin * scale);
	const float spacing = std::ceil(5.0f * scale);
	float position_y = margin;

	ImDrawList* const dl = ImGui::GetBackgroundDrawList();
	ImFont* const font = ImGuiManager::GetFixedFont();
	const float font_size = ImGuiManager::GetFontSizeStandard();

	std::string text;
	text.reserve(128);

	constexpr ImU32 text_color = std::numeric_limits<ImU32>::max();
	constexpr ImU32 shadow_alpha = 100;
	constexpr ImU32 shadow_color = shadow_alpha << static_cast<ImU32>(IM_COL32_A_SHIFT);
	const auto draw_line = [dl, font, font_size, margin, shadow_offset, spacing, &position_y](const char* const line_text) {
		const ImVec2 text_size = font->CalcTextSizeA(font_size, std::numeric_limits<float>::max(), -1.0f, line_text, nullptr, nullptr);
		const ImVec2 text_pos = CalculatePerformanceOverlayTextPosition(GSConfig.OsdMessagesPos, margin, text_size, ImGuiManager::GetWindowWidth(), position_y);
		dl->AddText(font, font_size, ImVec2(text_pos.x + shadow_offset, text_pos.y + shadow_offset), shadow_color, line_text);
		dl->AddText(font, font_size, text_pos, text_color, line_text);
		position_y += text_size.y + spacing;
	};

	fmt::format_to(std::back_inserter(text), "Dump Frame: {}", s_dump_frame_number);
	draw_line(text.c_str());

	text.clear();
	fmt::format_to(std::back_inserter(text), "Packet Number: {}/{}", s_current_packet, static_cast<u32>(s_dump_file->GetPackets().size()));
	draw_line(text.c_str());
}

static void UpdateSingleGSStat(GSPerfMon::counter_t counter)
{
	const double last = g_perfmon.GetResetGeneration() == s_last_g_perfmon.GetResetGeneration() ?
		s_last_g_perfmon.GetTotalCounter(counter) : 0.0;
	s_total_gs_stats.Put(counter, g_perfmon.GetTotalCounter(counter) - last);
}

void GSDumpReplayer::UpdateGSStats()
{
	// Called on GS thread.
	if (GSIsHardwareRenderer())
	{
		if (g_texture_cache)
			s_peak_texture_cache_bytes = std::max(s_peak_texture_cache_bytes, g_texture_cache->GetTotalHashCacheMemoryUsage());

		const double last_draws = s_total_gs_stats.GetCounter(GSPerfMon::Draw);
		const double last_uploads = s_total_gs_stats.GetCounter(GSPerfMon::TextureUploads);

		UpdateSingleGSStat(GSPerfMon::Draw);
		UpdateSingleGSStat(GSPerfMon::DrawCalls);
		UpdateSingleGSStat(GSPerfMon::RenderPasses);
		UpdateSingleGSStat(GSPerfMon::Barriers);
		UpdateSingleGSStat(GSPerfMon::TextureCopies);
		UpdateSingleGSStat(GSPerfMon::TextureUploads);
		UpdateSingleGSStat(GSPerfMon::RetainedTextureHits);
		UpdateSingleGSStat(GSPerfMon::PrivateTextureBinds);
		UpdateSingleGSStat(GSPerfMon::PrivateIndexImageUploads);
		UpdateSingleGSStat(GSPerfMon::Readbacks);
		UpdateSingleGSStat(GSPerfMon::TextureCopiesROV);
		UpdateSingleGSStat(GSPerfMon::DrawCallsROV);
		UpdateSingleGSStat(GSPerfMon::BarriersROV);

		s_last_g_perfmon = g_perfmon;

		const bool idle_frame = s_total_frames > 0 &&
		                        s_total_gs_stats.GetCounter(GSPerfMon::Draw) == last_draws &&
		                        s_total_gs_stats.GetCounter(GSPerfMon::TextureUploads) == last_uploads;

		if (!idle_frame)
			s_total_drawn_frames++;

		s_total_frames++;

		std::atomic_thread_fence(std::memory_order_release);
	}
}

static void DumpStatAndAvg(const char* format, double stat)
{
	if (!std::isfinite(stat))
	{
		Console.Error("GSDumpReplayer: statistic is not finite. Skipping statistic output");
		return;
	}

	if (stat < 0.0)
	{
		Console.Error("GSDumpReplayer: statistic is negative. Skipping statistic output");
		return;
	}

	const double maximum_stat_exclusive = std::ldexp(1.0, std::numeric_limits<u64>::digits);
	if (stat >= maximum_stat_exclusive)
	{
		Console.Error("GSDumpReplayer: statistic exceeds the supported counter range. Skipping statistic output");
		return;
	}

	const u64 drawn_frames = s_total_drawn_frames;
	const double average = (drawn_frames == 0) ? 0.0 : std::ceil(stat / static_cast<double>(drawn_frames));
	Console.WriteLn(format, static_cast<u64>(stat), static_cast<u64>(average));
}

void GSDumpReplayer::DumpStats()
{
	std::atomic_thread_fence(std::memory_order_acquire);
	Console.WriteLnFmt("======= HW STATISTICS FOR {} ({}) FRAMES ========", s_total_frames, s_total_drawn_frames);
	Console.WriteLnFmt("@HWSTAT@ Peak frame-sampled host texture cache: {} bytes", s_peak_texture_cache_bytes);
	DumpStatAndAvg("@HWSTAT@ Draw Calls: %" PRIu64 " (avg %" PRIu64 ")", s_total_gs_stats.GetCounter(GSPerfMon::DrawCalls));
	DumpStatAndAvg("@HWSTAT@ Render Passes: %" PRIu64 " (avg %" PRIu64 ")", s_total_gs_stats.GetCounter(GSPerfMon::RenderPasses));
	DumpStatAndAvg("@HWSTAT@ Barriers: %" PRIu64 " (avg %" PRIu64 ")", s_total_gs_stats.GetCounter(GSPerfMon::Barriers));
	DumpStatAndAvg("@HWSTAT@ Copies: %" PRIu64 " (avg %" PRIu64 ")", s_total_gs_stats.GetCounter(GSPerfMon::TextureCopies));
	DumpStatAndAvg("@HWSTAT@ Private indexed source binds: %" PRIu64 " (avg %" PRIu64 ")", s_total_gs_stats.GetCounter(GSPerfMon::PrivateTextureBinds));
	DumpStatAndAvg("@HWSTAT@ Private index image uploads: %" PRIu64 " (avg %" PRIu64 ")", s_total_gs_stats.GetCounter(GSPerfMon::PrivateIndexImageUploads));
	DumpStatAndAvg("@HWSTAT@ Reuses past normal cache age: %" PRIu64 " (avg %" PRIu64 ")", s_total_gs_stats.GetCounter(GSPerfMon::RetainedTextureHits));
	DumpStatAndAvg("@HWSTAT@ Uploads: %" PRIu64 " (avg %" PRIu64 ")", s_total_gs_stats.GetCounter(GSPerfMon::TextureUploads));
	DumpStatAndAvg("@HWSTAT@ Readbacks: %" PRIu64 " (avg %" PRIu64 ")", s_total_gs_stats.GetCounter(GSPerfMon::Readbacks));
	DumpStatAndAvg("@HWSTAT@ Copies (ROV): %" PRIu64 " (avg %" PRIu64 ")", s_total_gs_stats.GetCounter(GSPerfMon::TextureCopiesROV));
	DumpStatAndAvg("@HWSTAT@ Draws Calls (ROV): %" PRIu64 " (avg %" PRIu64 ")", s_total_gs_stats.GetCounter(GSPerfMon::DrawCallsROV));
	DumpStatAndAvg("@HWSTAT@ Barriers (ROV): %" PRIu64 " (avg %" PRIu64 ")", s_total_gs_stats.GetCounter(GSPerfMon::BarriersROV));
	if (s_dump_perf_metrics)
		PerformanceMetrics::DumpSavedMetrics();
	Console.WriteLnFmt("============================================");
}
