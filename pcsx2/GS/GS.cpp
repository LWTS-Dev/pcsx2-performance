// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "Config.h"
#include "Counters.h"
#include "PerformanceMetrics.h"
#include "ImGui/FullscreenUI.h"
#include "ImGui/ImGuiManager.h"
#include "GS/GS.h"
#include "GS/GSCapture.h"
#include "GS/GSExtra.h"
#include "GS/GSGL.h"
#include "GS/GSLzma.h"
#include "GS/GSPerfMon.h"
#include "GS/GSUtil.h"
#include "GS/MultiISA.h"
#include "GS/GSPerfMon.h"
#include "Host.h"
#include "Input/InputManager.h"
#include "MTGS.h"
#include "pcsx2/GS.h"
#include "GS/Renderers/Null/GSRendererNull.h"
#include "GS/Renderers/HW/GSRendererHW.h"
#include "GS/Renderers/HW/GSTextureReplacements.h"
#include "VMManager.h"

#ifdef ENABLE_OPENGL
#include "GS/Renderers/OpenGL/GSDeviceOGL.h"
#endif

#ifdef __APPLE__
#include "GS/Renderers/Metal/GSMetalCPPAccessible.h"
#endif

#ifdef ENABLE_VULKAN
#include "GS/Renderers/Vulkan/GSDeviceVK.h"
#endif

#ifdef _WIN32

#include "GS/Renderers/DX11/GSDevice11.h"
#include "GS/Renderers/DX12/GSDevice12.h"
#include "GS/Renderers/DX11/D3D.h"

#endif

#include "common/Console.h"
#include "common/FileSystem.h"
#include "common/Path.h"
#include "common/SmallString.h"
#include "common/StringUtil.h"

#include "IconsFontAwesome.h"

#include "fmt/format.h"

#include <array>
#include <bit>
#include <cstring>
#include <fstream>
#include <limits>
#include <memory>
#include <utility>

Pcsx2Config::GSOptions GSConfig;

static GSRendererType GSCurrentRenderer;

GSRendererType GSGetCurrentRenderer()
{
	return GSCurrentRenderer;
}

bool GSIsHardwareRenderer()
{
	// Null gets flagged as hw.
	return (GSCurrentRenderer != GSRendererType::SW);
}

std::string GetDefaultAdapter()
{
	// Will be treated as empty.
	return "(Default)";
}

static RenderAPI GetAPIForRenderer(GSRendererType renderer)
{
	switch (renderer)
	{
		case GSRendererType::OGL:
			return RenderAPI::OpenGL;

		case GSRendererType::VK:
			return RenderAPI::Vulkan;

#ifdef _WIN32
		case GSRendererType::DX11:
			return RenderAPI::D3D11;

		case GSRendererType::DX12:
			return RenderAPI::D3D12;
#endif

#ifdef __APPLE__
		case GSRendererType::Metal:
			return RenderAPI::Metal;
#endif

			// We could end up here if we ever removed a renderer.
		default:
			return GetAPIForRenderer(GSUtil::GetPreferredRenderer());
	}
}

static bool OpenGSDevice(GSRendererType renderer, bool clear_state_on_fail, bool recreate_window,
	GSVSyncMode vsync_mode, bool allow_present_throttle)
{
	const RenderAPI new_api = GetAPIForRenderer(renderer);
	switch (new_api)
	{
#ifdef _WIN32
		case RenderAPI::D3D11:
			g_gs_device = std::make_unique<GSDevice11>();
			break;
		case RenderAPI::D3D12:
			g_gs_device = std::make_unique<GSDevice12>();
			break;
#endif
#ifdef __APPLE__
		case RenderAPI::Metal:
			g_gs_device = std::unique_ptr<GSDevice>(MakeGSDeviceMTL());
			break;
#endif
#ifdef ENABLE_OPENGL
		case RenderAPI::OpenGL:
			g_gs_device = std::make_unique<GSDeviceOGL>();
			break;
#endif

#ifdef ENABLE_VULKAN
		case RenderAPI::Vulkan:
			g_gs_device = std::make_unique<GSDeviceVK>();
			break;
#endif

		default:
			Console.Error("Unsupported render API %s", GSDevice::RenderAPIToString(new_api));
			return false;
	}

	bool okay = g_gs_device->Create(vsync_mode, allow_present_throttle);
	if (okay)
	{
		okay = ImGuiManager::Initialize();
		if (!okay)
		{
			Console.Error("Failed to initialize ImGuiManager");
		}
	}
	else
	{
		Console.Error("Failed to create GS device");
	}

	if (!okay)
	{
		ImGuiManager::Shutdown(clear_state_on_fail);
		g_gs_device->Destroy();
		g_gs_device.reset();
		Host::ReleaseRenderWindow();
		return false;
	}

	if (!g_gs_device->SetGPUTimingEnabled(true))
	{
		GSConfig.OsdShowGPU = false;
	}
	if (GSConfig.OsdShowGPUStats && !g_gs_device->SetGPUPipelineStatisticsEnabled(true))
	{
		GSConfig.OsdShowGPUStats = false;
	}

	Console.WriteLn(Color_StrongGreen, "%s Graphics Driver Info:", GSDevice::RenderAPIToString(new_api));
	Console.WriteLn(g_gs_device->GetDriverInfo());

	return true;
}

static void CloseGSDevice(bool clear_state)
{
	if (!g_gs_device)
	{
		return;
	}

	ImGuiManager::Shutdown(clear_state);
	g_gs_device->Destroy();
	g_gs_device.reset();
}

static void GSClampUpscaleMultiplier(Pcsx2Config::GSOptions& config)
{
	const u32 max_upscale_multiplier = GSGetMaxUpscaleMultiplier(g_gs_device->GetMaxTextureSize());
	if (config.UpscaleMultiplier <= static_cast<float>(max_upscale_multiplier))
	{
		// Shouldn't happen, but just in case.
		if (config.UpscaleMultiplier < 0.0f)
		{
			config.UpscaleMultiplier = 0.0f;
		}
		return;
	}

	Host::AddIconOSDMessage("GSUpscaleMultiplierInvalid", ICON_FA_TRIANGLE_EXCLAMATION,
		fmt::format(TRANSLATE_FS("GS", "Configured upscale multiplier {}x is above your GPU's supported multiplier of {}x."),
			config.UpscaleMultiplier, max_upscale_multiplier),
		Host::OSD_WARNING_DURATION);
	config.UpscaleMultiplier = static_cast<float>(max_upscale_multiplier);
}

static bool OpenGSRenderer(GSRendererType renderer, u8* basemem)
{
	// Must be done first, initialization routines in GSState use GSIsHardwareRenderer().
	GSCurrentRenderer = renderer;

	GSVertexSW::InitStatic();

	if (renderer == GSRendererType::Null)
	{
		g_gs_renderer = std::make_unique<GSRendererNull>();
	}
	else if (renderer != GSRendererType::SW)
	{
		GSClampUpscaleMultiplier(GSConfig);
		g_gs_renderer = std::make_unique<GSRendererHW>();
	}
	else
	{
		g_gs_renderer = std::unique_ptr<GSRenderer>(MULTI_ISA_SELECT(makeGSRendererSW)(GSConfig.SWExtraThreads));
	}

	g_gs_renderer->SetRegsMem(basemem);
	g_gs_renderer->ResetPCRTC();
	g_gs_renderer->UpdateRenderFixes();
	g_perfmon.Reset();
	return true;
}

static void CloseGSRenderer()
{
	GSTextureReplacements::Shutdown();

	if (g_gs_renderer)
	{
		g_gs_renderer->Destroy();
		g_gs_renderer.reset();
	}
}

bool GSreopen(bool recreate_device, bool recreate_renderer, GSRendererType new_renderer,
	std::optional<const Pcsx2Config::GSOptions*> old_config)
{
	Console.WriteLn("Reopening GS with %s device", recreate_device ? "new" : "existing");

	g_gs_renderer->Flush(GSState::GSFlushReason::GSREOPEN);

	if (recreate_device && !recreate_renderer)
	{
		// Keeping the renderer around, this probably means we lost the device, so toss everything.
		g_gs_renderer->PurgeTextureCache(true, true, true);
		g_gs_device->ClearCurrent();
		g_gs_device->PurgePool();
	}
	else if (!recreate_renderer && GSConfig.UserHacks_ReadTCOnClose)
	{
		// Renderer recreation already reads back in Freeze().
		g_gs_renderer->ReadbackTextureCache();
	}

	std::string capture_filename;
	GSVector2i capture_size;
	if (GSCapture::IsCapturing())
	{
		capture_filename = GSCapture::GetNextCaptureFileName();
		capture_size = GSCapture::GetSize();
		Console.Warning(fmt::format("Restarting video capture to {}.", capture_filename));
		g_gs_renderer->EndCapture();
	}

	u8* basemem = g_gs_renderer->GetRegsMem();

	freezeData fd = {};
	std::unique_ptr<u8[]> fd_data;
	if (recreate_renderer)
	{
		if (g_gs_renderer->Freeze(&fd, true) != 0)
		{
			Console.Error("(GSreopen) Failed to get GS freeze size");
			return false;
		}

		fd_data = std::make_unique<u8[]>(fd.size);
		fd.data = fd_data.get();
		if (g_gs_renderer->Freeze(&fd, false) != 0)
		{
			Console.Error("(GSreopen) Failed to freeze GS");
			return false;
		}

		CloseGSRenderer();
	}

	if (recreate_device)
	{
		// We need a new render window when changing APIs.
		const bool recreate_window = (g_gs_device->GetRenderAPI() != GetAPIForRenderer(GSConfig.Renderer));
		const GSVSyncMode vsync_mode = g_gs_device->GetVSyncMode();
		const bool allow_present_throttle = g_gs_device->IsPresentThrottleAllowed();
		CloseGSDevice(false);

		if (!OpenGSDevice(new_renderer, false, recreate_window, vsync_mode, allow_present_throttle))
		{
			Host::AddKeyedOSDMessage("GSReopenFailed",
				TRANSLATE_STR("GS", "Failed to reopen, restoring old configuration."),
				Host::OSD_CRITICAL_ERROR_DURATION);

			CloseGSDevice(false);

			if (old_config.has_value())
			{
				GSConfig = *old_config.value();
			}

			if (!OpenGSDevice(GSConfig.Renderer, false, recreate_window, vsync_mode, allow_present_throttle))
			{
				pxFailRel("Failed to reopen GS on old config");
				Host::ReleaseRenderWindow();
				return false;
			}
		}
	}

	if (recreate_renderer)
	{
		if (!OpenGSRenderer(new_renderer, basemem))
		{
			Console.Error("(GSreopen) Failed to create new renderer");
			return false;
		}

		if (g_gs_renderer->Defrost(&fd) != 0)
		{
			return false;
		}
	}

	if (!capture_filename.empty())
	{
		g_gs_renderer->BeginCapture(std::move(capture_filename), capture_size);
	}

	return true;
}

bool GSopen(const Pcsx2Config::GSOptions& config, GSRendererType renderer, u8* basemem,
	GSVSyncMode vsync_mode, bool allow_present_throttle)
{
	GSConfig = config;

	if (renderer == GSRendererType::Auto)
	{
		renderer = GSUtil::GetPreferredRenderer();
	}

	bool res = OpenGSDevice(renderer, true, false, vsync_mode, allow_present_throttle);
	if (res)
	{
		res = OpenGSRenderer(renderer, basemem);
		if (!res)
		{
			CloseGSDevice(true);
		}
	}

	if (!res)
	{
		Host::ReportErrorAsync("Error",
			fmt::format(TRANSLATE_FS("GS", "Failed to create render device. This may be due to your GPU not supporting the "
										   "chosen renderer ({}), or because your graphics drivers need to be updated."),
				Pcsx2Config::GSOptions::GetRendererName(GSConfig.Renderer)));
		return false;
	}

	return true;
}

void GSclose()
{
	if (GSCapture::IsCapturing())
	{
		GSCapture::EndCapture();
	}

	CloseGSRenderer();
	CloseGSDevice(true);
	Host::ReleaseRenderWindow();
}

void GSreset(bool hardware_reset)
{
	g_gs_renderer->Reset(hardware_reset);

	// Restart video capture if it's been started.
	// Otherwise we get a buildup of audio frames from the CPU thread.
	if (hardware_reset && GSCapture::IsCapturing())
	{
		std::string next_filename = GSCapture::GetNextCaptureFileName();
		const GSVector2i size = GSCapture::GetSize();
		Console.Warning(fmt::format("Restarting video capture to {}.", next_filename));
		g_gs_renderer->EndCapture();
		g_gs_renderer->BeginCapture(std::move(next_filename), size);
	}
}

void GSgifSoftReset(u32 mask)
{
	g_gs_renderer->SoftReset(mask);
}

void GSwriteCSR(u32 csr)
{
	g_gs_renderer->WriteCSR(csr);
}

namespace
{
	constexpr int fifo_quadword_bytes = 16;
	constexpr u32 maximum_fifo_read_quadwords = static_cast<u32>(std::numeric_limits<int>::max() / fifo_quadword_bytes);
} // namespace

void GSInitAndReadFIFO(u8* mem, u32 size)
{
	if (size > maximum_fifo_read_quadwords)
	{
		Console.Error("GS FIFO read of %u quadwords exceeds the supported byte count; skipping read.", size);
		return;
	}

	const int read_quadwords = static_cast<int>(size);
	GL_PERF("Init and read FIFO %u qwc", size);
	g_gs_renderer->ReadFIFO(mem, read_quadwords);
}

void GSReadLocalMemoryUnsync(u8* mem, u32 qwc, u32 remaining_qwc, u64 BITBLITBUF, u64 TRXPOS, u64 TRXREG)
{
	if (qwc > maximum_fifo_read_quadwords)
	{
		Console.Error("GS unsynchronized FIFO read of %u quadwords exceeds the supported byte count; skipping read.", qwc);
		return;
	}

	g_gs_renderer->ReadLocalMemoryUnsync(mem, qwc, remaining_qwc, GIFRegBITBLTBUF{BITBLITBUF}, GIFRegTRXPOS{TRXPOS}, GIFRegTRXREG{TRXREG});
}

void GSgifTransfer(const u8* mem, u32 size)
{
	g_gs_renderer->Transfer<3>(mem, size);
}

void GSgifTransfer1(u8* mem, u32 addr)
{
	g_gs_renderer->Transfer<0>(const_cast<u8*>(mem) + addr, (0x4000 - addr) / 16);
}

void GSgifTransfer2(u8* mem, u32 size)
{
	g_gs_renderer->Transfer<1>(const_cast<u8*>(mem), size);
}

void GSgifTransfer3(u8* mem, u32 size)
{
	g_gs_renderer->Transfer<2>(const_cast<u8*>(mem), size);
}

void GSvsync(u32 field, bool registers_written)
{
	// Update this here because we need to check if the pending draw affects the current frame, so our regs need to be updated.
	g_gs_renderer->PCRTCDisplays.SetVideoMode(g_gs_renderer->GetVideoMode());
	g_gs_renderer->PCRTCDisplays.EnableDisplays(g_gs_renderer->m_regs->PMODE, g_gs_renderer->m_regs->SMODE2, g_gs_renderer->isReallyInterlaced());
	g_gs_renderer->PCRTCDisplays.SetRects(0, g_gs_renderer->m_regs->DISP[0].DISPLAY, g_gs_renderer->m_regs->DISP[0].DISPFB);
	g_gs_renderer->PCRTCDisplays.SetRects(1, g_gs_renderer->m_regs->DISP[1].DISPLAY, g_gs_renderer->m_regs->DISP[1].DISPFB);
	g_gs_renderer->PCRTCDisplays.CheckSameSource();
	g_gs_renderer->PCRTCDisplays.CalculateDisplayOffset(g_gs_renderer->m_scanmask_used);
	g_gs_renderer->PCRTCDisplays.CalculateFramebufferOffset(g_gs_renderer->m_scanmask_used, g_gs_renderer->m_regs->DISP[0].DISPFB, g_gs_renderer->m_regs->DISP[1].DISPFB);

	// Do not move the flush into the VSync() method. It's here because EE transfers
	// get cleared in HW VSync, and may be needed for a buffered draw (FFX FMVs).
	g_gs_renderer->Flush(GSState::VSYNC);
	g_gs_renderer->VSync(field, registers_written, g_gs_renderer->IsIdleFrame());
}

int GSfreeze(FreezeAction mode, freezeData* data)
{
	if (mode == FreezeAction::Save)
	{
		return g_gs_renderer->Freeze(data, false, true);
	}
	else if (mode == FreezeAction::Size)
	{
		return g_gs_renderer->Freeze(data, true);
	}
	else // if (mode == FreezeAction::Load)
	{
		// Since Defrost doesn't do a hardware reset (since it would be clearing
		// local memory just before it's overwritten), we have to manually wipe
		// out the current textures.
		g_gs_device->ClearCurrent();

		// Dump audio frames in video capture if it's been started, otherwise we get
		// a buildup of audio frames from the CPU thread.
		if (GSCapture::IsCapturing())
		{
			GSCapture::Flush();
		}

		return g_gs_renderer->Defrost(data);
	}
}

void GSQueueSnapshot(const std::string& path, u32 gsdump_frames)
{
	if (g_gs_renderer)
	{
		g_gs_renderer->QueueSnapshot(path, gsdump_frames);
	}
}

void GSStopGSDump()
{
	if (g_gs_renderer)
	{
		g_gs_renderer->StopGSDump();
	}
}

void GSStartSavingMetrics(u32 seconds)
{
	if (g_gs_renderer)
	{
		g_gs_renderer->StartSavingMetrics(seconds);
	}
}

void GSDumpSavedMetrics()
{
	if (g_gs_renderer)
	{
		g_gs_renderer->DumpSavedMetrics();
	}
}

bool GSIsSavingMetrics()
{
	return g_gs_renderer && g_gs_renderer->IsSavingMetrics();
}

bool GSBeginCapture(std::string filename)
{
	if (g_gs_renderer)
	{
		return g_gs_renderer->BeginCapture(std::move(filename));
	}
	else
	{
		return false;
	}
}

void GSEndCapture()
{
	if (g_gs_renderer)
	{
		g_gs_renderer->EndCapture();
	}
}

void GSToggleVideoCapture()
{
	if (!g_gs_renderer)
	{
		return;
	}

	if (GSCapture::IsCapturing())
	{
		g_gs_renderer->EndCapture();
		return;
	}

	std::string filename(fmt::format("{}.{}", GSGetBaseVideoFilename(), GSConfig.CaptureContainer));
	g_gs_renderer->BeginCapture(std::move(filename));
}

void GSPresentCurrentFrame()
{
	g_gs_renderer->PresentCurrentFrame();
}

void GSThrottlePresentation()
{
	if (g_gs_device->GetVSyncMode() == GSVSyncMode::FIFO)
	{
		// Let vsync take care of throttling.
		return;
	}

	g_gs_device->ThrottlePresentation();
}

void GSGameChanged()
{
	if (GSIsHardwareRenderer())
	{
		GSTextureReplacements::GameChanged();
	}

	if (!VMManager::HasValidVM() && GSCapture::IsCapturing())
	{
		GSCapture::EndCapture();
	}
}

bool GSHasDisplayWindow()
{
	pxAssert(g_gs_device);
	return (g_gs_device->GetWindowInfo().type != WindowInfo::Type::Surfaceless);
}

void GSResizeDisplayWindow(u32 width, u32 height, float scale)
{
	g_gs_device->ResizeWindow(width, height, scale);
	ImGuiManager::WindowResized();
}

void GSUpdateDisplayWindow()
{
	if (!g_gs_device->UpdateWindow())
	{
		Host::ReportErrorAsync("Error", TRANSLATE_SV("GS", "Failed to change window after update. The log may contain more information."));
		return;
	}

	ImGuiManager::WindowResized();
}

void GSSetVSyncMode(GSVSyncMode mode, bool allow_present_throttle)
{
	static constexpr std::array<const char*, static_cast<size_t>(GSVSyncMode::Count)> modes = {{
		"Disabled",
		"FIFO",
		"Mailbox",
	}};
	Console.WriteLnFmt(Color_StrongCyan, "Setting vsync mode: {}{}", modes[static_cast<size_t>(mode)],
		allow_present_throttle ? " (throttle allowed)" : "");
	g_gs_device->SetVSyncMode(mode, allow_present_throttle);
}

void GSResetStats()
{
	g_perfmon.Reset();
}

bool GSWantsExclusiveFullscreen()
{
	if (!g_gs_device || !g_gs_device->SupportsExclusiveFullscreen())
	{
		return false;
	}

	u32 width, height;
	float refresh_rate;
	return GSDevice::GetRequestedExclusiveFullscreenMode(&width, &height, &refresh_rate);
}

std::optional<float> GSGetHostRefreshRate()
{
	if (!g_gs_device)
	{
		return std::nullopt;
	}

	const float surface_refresh_rate = g_gs_device->GetWindowInfo().surface_refresh_rate;
	if (surface_refresh_rate == 0.0f)
	{
		return std::nullopt;
	}
	else
	{
		return surface_refresh_rate;
	}
}

std::vector<GSAdapterInfo> GSGetAdapterInfo(GSRendererType renderer)
{
	std::vector<GSAdapterInfo> ret;
	switch (renderer)
	{
#ifdef _WIN32
		case GSRendererType::DX11:
		case GSRendererType::DX12:
		{
			const wil::com_ptr_nothrow<IDXGIFactory5> factory = D3D::CreateFactory(false);
			if (factory)
			{
				ret = D3D::GetAdapterInfo(factory.get());
			}
		}
		break;
#endif

#ifdef ENABLE_OPENGL
		case GSRendererType::OGL:
		{
			ret = GSDeviceOGL::GetAdapterInfo();
		}
		break;
#endif

#ifdef ENABLE_VULKAN
		case GSRendererType::VK:
		{
			ret = GSDeviceVK::GetAdapterInfo();
		}
		break;
#endif

#ifdef __APPLE__
		case GSRendererType::Metal:
		{
			ret = GetMetalAdapterList();
		}
		break;
#endif

		default:
			break;
	}

	return ret;
}

u32 GSGetMaxUpscaleMultiplier(u32 max_texture_size)
{
	// Maximum GS target size is 1280x1280. Assume we want to upscale the max size target.
	return std::max(max_texture_size / 1280, 1u);
}

GSVideoMode GSgetDisplayMode()
{
	GSRenderer* gs = g_gs_renderer.get();

	return gs->GetVideoMode();
}

const char* GSget480pScanoutLabel()
{
	if (!g_gs_renderer || !g_gs_renderer->m_regs)
	{
		return nullptr;
	}

	const GSPrivRegSet& regs = *g_gs_renderer->m_regs;
	if (!regs.Has480pTiming())
	{
		return nullptr;
	}
	if (regs.SMODE2.INT)
	{
		return "480p timing (INT set)";
	}
	if (!regs.Has480pScanout())
	{
		return "480p timing (blank)";
	}
	if (regs.HasFullHeight480pScanout())
	{
		return "480p (480 source rows)";
	}
	if ((regs.PMODE.EN1 && regs.DISP[0].DISPLAY.MAGV) || (regs.PMODE.EN2 && regs.DISP[1].DISPLAY.MAGV))
	{
		return "480p (repeated rows)";
	}
	return "480p (non-480 source)";
}

void GSgetInternalResolution(int* width, int* height)
{
	GSRenderer* gs = g_gs_renderer.get();
	if (!gs)
	{
		*width = 0;
		*height = 0;
		return;
	}

	const GSVector2i res(gs->GetInternalResolution());
	*width = res.x;
	*height = res.y;
}

void GSgetStats(SmallStringBase& info)
{
	GSPerfMon& pm = g_perfmon;
	const char* api_name = GSDevice::RenderAPIToString(g_gs_device->GetRenderAPI());
	if (GSCurrentRenderer == GSRendererType::SW)
	{
		const double fps = GetVerticalFrequency();
		const double fillrate = pm.Get(GSPerfMon::Fillrate);
		double pps = fps * fillrate;
		char prefix = '\0';

		if (pps >= 170000000)
		{
			pps /= Size1GiB; // Gpps
			prefix = 'G';
		}
		else if (pps >= 35000000)
		{
			pps /= Size1MiB; // Mpps
			prefix = 'M';
		}
		else if (pps >= Size1KiB)
		{
			pps /= Size1KiB; // kpps
			prefix = 'k';
		}

		info.format("{} SW | {} SYNP | {} PRIM | {} DRW | {:.2f} SWIZ | {:.2f} UNSWIZ | {:.2f} {}pps",
			api_name,
			(int)pm.Get(GSPerfMon::SyncPoint),
			(int)pm.Get(GSPerfMon::Prim),
			(int)pm.Get(GSPerfMon::Draw),
			pm.Get(GSPerfMon::Swizzle) / Size1KiB,
			pm.Get(GSPerfMon::Unswizzle) / Size1KiB,
			pps, prefix);
	}
	else if (GSCurrentRenderer == GSRendererType::Null)
	{
		info.format("{} Null", api_name);
	}
	else
	{
		if (!GSConfig.HWROV && !GSConfig.HWOrderedAlphaTest)
		{
			info.format("{} HW | {} PRIM | {} DRW | {} DRWC | {} BAR | {} RP | {} RB | {} TC | {} TU",
				api_name,
				(int)pm.Get(GSPerfMon::Prim),
				(int)pm.Get(GSPerfMon::Draw),
				(int)std::ceil(pm.Get(GSPerfMon::DrawCalls)),
				(int)std::ceil(pm.Get(GSPerfMon::Barriers)),
				(int)std::ceil(pm.Get(GSPerfMon::RenderPasses)),
				(int)std::ceil(pm.Get(GSPerfMon::Readbacks)),
				(int)std::ceil(pm.Get(GSPerfMon::TextureCopies)),
				(int)std::ceil(pm.Get(GSPerfMon::TextureUploads)));
		}
		else
		{
			// Add ROV stats along standard stats.
			info.format("{} HW | {} PRIM | {} DRW | {}/{} DRWC | {}/{} BAR | {} RP | {} RB | {}/{} TC | {} TU",
				api_name,
				(int)pm.Get(GSPerfMon::Prim),
				(int)pm.Get(GSPerfMon::Draw),
				(int)std::ceil(pm.Get(GSPerfMon::DrawCalls)),
				(int)std::ceil(pm.Get(GSPerfMon::DrawCallsROV)),
				(int)std::ceil(pm.Get(GSPerfMon::Barriers)),
				(int)std::ceil(pm.Get(GSPerfMon::BarriersROV)),
				(int)std::ceil(pm.Get(GSPerfMon::RenderPasses)),
				(int)std::ceil(pm.Get(GSPerfMon::Readbacks)),
				(int)std::ceil(pm.Get(GSPerfMon::TextureCopies)),
				(int)std::ceil(pm.Get(GSPerfMon::TextureCopiesROV)),
				(int)std::ceil(pm.Get(GSPerfMon::TextureUploads)));
		}
	}
}

void GSgetMemoryStats(SmallStringBase& info)
{
	if (!g_texture_cache)
	{
		info.assign("");
		return;
	}

	// Get megabyte values. Round negligible values to 0.1 MB to avoid swamping.
	const auto get_MB = [](const double bytes) {
		return (bytes <= 0.0 ? bytes : std::max(0.1, bytes / static_cast<double>(Size1MiB)));
	};

	const auto format_precision = [](const double megabytes) -> std::string {
		return (megabytes < 10.0 ?
					fmt::format("{:.1f}", megabytes) :
					fmt::format("{:.0f}", std::round(megabytes)));
	};

	const double targets_MB = get_MB(static_cast<double>(g_texture_cache->GetTargetMemoryUsage()));
	const double sources_MB = get_MB(static_cast<double>(g_texture_cache->GetSourceMemoryUsage()));
	const double pool_MB = get_MB(static_cast<double>(g_gs_device->GetPoolMemoryUsage()));

	if (GSConfig.TexturePreloading == TexturePreloadingLevel::Full)
	{
		const double hashcache_MB = get_MB(static_cast<double>(g_texture_cache->GetHashCacheMemoryUsage()));
		const double total_MB = targets_MB + sources_MB + hashcache_MB + pool_MB;
		info.format("VRAM: {} MB | TGT: {} MB | SRC: {} MB | HC: {} MB | PL: {} MB",
			format_precision(total_MB),
			format_precision(targets_MB),
			format_precision(sources_MB),
			format_precision(hashcache_MB),
			format_precision(pool_MB));
	}
	else
	{
		const double total_MB = targets_MB + sources_MB + pool_MB;
		info.format("VRAM: {} MB | TGT: {} MB | SRC: {} MB | PL: {} MB",
			format_precision(total_MB),
			format_precision(targets_MB),
			format_precision(sources_MB),
			format_precision(pool_MB));
	}
	if (const auto& budget = g_texture_cache->GetHashCacheBudget())
	{
		info.append_format(" | Host texture cache: {}/{} MB", format_precision(get_MB(static_cast<double>(g_texture_cache->GetTotalHashCacheMemoryUsage()))),
			format_precision(get_MB(static_cast<double>(*budget))));
	}
}

void GSResetPresentation()
{
	if (g_gs_device)
		g_gs_device->ResetFrameGeneration();
}

void GSgetPresentationStats(SmallStringBase& info)
{
	info.clear();
	if (!g_gs_renderer || !g_gs_device)
		return;
	const GSVector2i internal = g_gs_renderer->GetInternalResolution();
	const auto& displays = g_gs_renderer->PCRTCDisplays.PCRTCDisplays;
	const auto& display = displays[displays[0].enabled ? 0 : 1];
	info.format("{} | {}x{}", g_gs_renderer->ScanPath(), display.framebufferRect.width(), display.framebufferRect.height());
	if (GSConfig.FrameGeneration)
	{
		const float ms = g_gs_device->GetGeneratedInterval();
		if (!g_gs_device->IsXeFGActive())
			info.append(" | XeFG unavailable");
		else if (ms > 0.0f)
			info.append_format(" | XeFG {} ~{:.2f} ms", GSMotionVectors::LightModeActive() ? "light" : "geometry", ms);
		else
			info.append(" | XeFG idle");
	}
	if (GSConfig.PresentationStats == 2)
	{
		info.append_format(" | {}x{} -> {}x{} | EE {:.2f} GS {:.2f} ms", internal.x, internal.y,
			g_gs_device->GetWindowWidth(), g_gs_device->GetWindowHeight(),
			PerformanceMetrics::GetCPUThreadAverageTime(), PerformanceMetrics::GetGSThreadAverageTime());
		const float rate = PerformanceMetrics::GetInternalFPS();
		if (rate > 0.0f)
			info.append_format(" | Game {:.2f} ms", 1000.0f / rate);
		if (g_gs_device->IsXeFGActive() && g_gs_device->GetGeneratedInterval() > 0)
		{
			const auto& stats = GSFrameGenStats::Get();
			info.append_format(" | Motion {:.2f} ms ({}/{})", stats.build_ms, stats.matched_draws, stats.total_draws);
		}
	}
}

void GSgetTitleStats(std::string& info)
{
	static constexpr const char* deinterlace_modes[] = {
		"Automatic", "None", "Weave tff", "Weave bff", "Bob tff", "Bob bff", "Blend tff", "Blend bff", "Adaptive tff", "Adaptive bff"};

	const char* api_name = GSDevice::RenderAPIToString(g_gs_device->GetRenderAPI());
	const char* hw_sw_name = (GSCurrentRenderer == GSRendererType::Null) ? " Null" : (GSIsHardwareRenderer() ? " HW" : " SW");
	const char* deinterlace_mode = deinterlace_modes[static_cast<int>(GSConfig.InterlaceMode)];

	const char* interlace_mode = ReportInterlaceMode();
	const char* video_mode = ReportVideoMode();
	info = StringUtil::StdStringFromFormat("%s%s | %s | %s | %s", api_name, hw_sw_name, video_mode, interlace_mode, deinterlace_mode);
	if (GSConfig.PresentationStats && g_gs_renderer)
		info += fmt::format(" | {} ({}/8)", g_gs_renderer->ScanPath(), g_gs_renderer->CompleteFields());
}

void GSUpdateConfig(const Pcsx2Config::GSOptions& new_config)
{
	Pcsx2Config::GSOptions old_config(std::move(GSConfig));
	GSConfig = new_config;
	if (!g_gs_renderer)
	{
		return;
	}
	if (old_config.GuestTexturePort && !GSConfig.GuestTexturePort)
	{
		g_gs_renderer->DiscardPrivateTexture();
	}

	// Handle OSD scale changes by pushing a window resize through.
	if (new_config.OsdScale != old_config.OsdScale)
	{
		ImGuiManager::RequestScaleUpdate();
	}

	if (new_config.OsdFontPath != old_config.OsdFontPath)
	{
		ImGuiManager::ReloadFonts();
	}

	// Options which need a full teardown/recreate.
	if (!GSConfig.RestartOptionsAreEqual(old_config))
	{
		if (!GSreopen(true, true, GSConfig.Renderer, &old_config))
		{
			pxFailRel("Failed to do full GS reopen");
		}
		return;
	}

	// Ensure upscale multiplier is in range.
	GSClampUpscaleMultiplier(GSConfig);

	// Options which aren't using the global struct yet, so we need to recreate all GS objects.
	if (GSConfig.SWExtraThreads != old_config.SWExtraThreads ||
		GSConfig.SWExtraThreadsHeight != old_config.SWExtraThreadsHeight)
	{
		if (!GSreopen(false, true, GSConfig.Renderer, &old_config))
		{
			pxFailRel("Failed to do quick GS reopen");
		}

		return;
	}

	if (GSConfig.UserHacks_DisableRenderFixes != old_config.UserHacks_DisableRenderFixes ||
		GSConfig.UpscaleMultiplier != old_config.UpscaleMultiplier ||
		GSConfig.GetSkipCountFunctionId != old_config.GetSkipCountFunctionId ||
		GSConfig.BeforeDrawFunctionId != old_config.BeforeDrawFunctionId ||
		GSConfig.MoveHandlerFunctionId != old_config.MoveHandlerFunctionId)
	{
		g_gs_renderer->UpdateRenderFixes();
	}

	// renderer-specific options (e.g. auto flush, TC offset)
	if (old_config.ProgressiveOutput != GSConfig.ProgressiveOutput || old_config.InterlaceMode != GSConfig.InterlaceMode ||
		old_config.UpscaleMultiplier != GSConfig.UpscaleMultiplier || old_config.FrameGenMotionVectors != GSConfig.FrameGenMotionVectors)
		g_gs_renderer->ResetFieldHistory();
	g_gs_renderer->UpdateSettings(old_config);

	// reload texture cache when trilinear filtering or TC options change
	if (
		(GSIsHardwareRenderer() && GSConfig.HWMipmap != old_config.HWMipmap) ||
		GSConfig.TexturePreloading != old_config.TexturePreloading ||
		GSConfig.TriFilter != old_config.TriFilter ||
		GSConfig.GPUPaletteConversion != old_config.GPUPaletteConversion ||
		GSConfig.PreloadFrameWithGSData != old_config.PreloadFrameWithGSData ||
		GSConfig.UserHacks_CPUFBConversion != old_config.UserHacks_CPUFBConversion ||
		GSConfig.UserHacks_DisableDepthSupport != old_config.UserHacks_DisableDepthSupport ||
		GSConfig.UserHacks_DisablePartialInvalidation != old_config.UserHacks_DisablePartialInvalidation ||
		GSConfig.UserHacks_TextureInsideRt != old_config.UserHacks_TextureInsideRt ||
		GSConfig.UserHacks_CPUSpriteRenderBW != old_config.UserHacks_CPUSpriteRenderBW ||
		GSConfig.UserHacks_CPUCLUTRender != old_config.UserHacks_CPUCLUTRender ||
		GSConfig.UserHacks_GPUTargetCLUTMode != old_config.UserHacks_GPUTargetCLUTMode ||
		GSConfig.UserHacks_TargetPageRearranging != old_config.UserHacks_TargetPageRearranging)
	{
		if (GSConfig.UserHacks_ReadTCOnClose)
		{
			g_gs_renderer->ReadbackTextureCache();
		}
		g_gs_renderer->PurgeTextureCache(true, true, true);
		g_gs_device->ClearCurrent();
		g_gs_device->PurgePool();
	}

	// clear out the sampler cache when AF options change, since the anisotropy gets baked into them
	if (GSConfig.MaxAnisotropy != old_config.MaxAnisotropy)
	{
		g_gs_device->ClearSamplerCache();
	}

	// texture dumping/replacement options
	if (GSIsHardwareRenderer())
	{
		GSTextureReplacements::UpdateConfig(old_config);
	}

	// clear the hash texture cache since we might have replacements now
	// also clear it when dumping changes, since we want to dump everything being used
	if (GSConfig.LoadTextureReplacements != old_config.LoadTextureReplacements ||
		GSConfig.DumpReplaceableTextures != old_config.DumpReplaceableTextures)
	{
		g_gs_renderer->PurgeTextureCache(true, false, true);
	}

	if (GSConfig.OsdShowGPU && !old_config.OsdShowGPU)
	{
		if (!g_gs_device->SetGPUTimingEnabled(true))
		{
			GSConfig.OsdShowGPU = false;
		}
	}

	if (GSConfig.OsdShowGPUStats != old_config.OsdShowGPUStats)
	{
		if (!g_gs_device->SetGPUPipelineStatisticsEnabled(GSConfig.OsdShowGPUStats))
		{
			GSConfig.OsdShowGPUStats = false;
		}
	}
}

void GSSetSoftwareRendering(bool software_renderer, GSInterlaceMode new_interlace)
{
	if (!g_gs_renderer)
	{
		return;
	}

	GSConfig.InterlaceMode = new_interlace;

	if (!GSIsHardwareRenderer() != software_renderer)
	{
		// Config might be SW, and we're switching to HW -> use Auto.
		const GSRendererType renderer = (software_renderer ? GSRendererType::SW :
															 (GSConfig.Renderer == GSRendererType::SW ? GSRendererType::Auto : GSConfig.Renderer));
		if (!GSreopen(false, true, renderer, std::nullopt))
		{
			pxFailRel("Failed to reopen GS for renderer switch.");
		}
	}
}

bool GSSaveSnapshotToMemory(u32 window_width, u32 window_height, bool apply_aspect, bool crop_borders,
	u32* width, u32* height, std::vector<u32>* pixels)
{
	if (!g_gs_renderer)
	{
		return false;
	}

	return g_gs_renderer->SaveSnapshotToMemory(window_width, window_height, apply_aspect, crop_borders,
		width, height, pixels);
}

#ifdef _WIN32

static HANDLE s_fh = nullptr;

namespace
{
	struct GSFileMappingDeleter
	{
		void operator()(void* const handle) const noexcept
		{
			if (!CloseHandle(handle))
			{
				const DWORD error = GetLastError();
				Console.Error("Failed to close the GS file mapping handle. WIN API ERROR:%lu", error);
			}
		}
	};

	using GSFileMappingOwner = std::unique_ptr<void, GSFileMappingDeleter>;

	enum class GSPlaceholderTailState : u8
	{
		Whole,
		Split,
		Absent
	};

	struct GSWrappedViewDeleter
	{
		const HANDLE process;
		const size_t view_size;
		size_t mapped_count;
		GSPlaceholderTailState tail_state;

		void operator()(void* const base) const noexcept
		{
			constexpr ULONG release_view_flags = 0;
			constexpr size_t release_whole_placeholder = 0;
			u8* const base_bytes = static_cast<u8*>(base);
			void* const tail = tail_state == GSPlaceholderTailState::Absent ? nullptr : base_bytes + mapped_count * view_size;
			const std::array<void*, 2> placeholders{tail, tail_state == GSPlaceholderTailState::Split ? base_bytes + (mapped_count + 1) * view_size : nullptr};

			for (size_t remaining = mapped_count; remaining > 0; remaining--)
			{
				const size_t view_index = remaining - 1;
				void* const address = base_bytes + view_index * view_size;
				if (!UnmapViewOfFile2(process, address, release_view_flags))
				{
					const DWORD error = GetLastError();
					Console.Error("Failed to unmap GS view %zu; continuing cleanup. WIN API ERROR:%lu", view_index, error);
					continue;
				}
			}

			for (void* const address : placeholders)
			{
				if (!address)
				{
					continue;
				}

				if (!VirtualFreeEx(process, address, release_whole_placeholder, MEM_RELEASE))
				{
					const DWORD error = GetLastError();
					Console.Error("Failed to release a GS placeholder at %p; continuing cleanup. WIN API ERROR:%lu", address, error);
					continue;
				}
			}
		}
	};

	using GSWrappedViewOwner = std::unique_ptr<void, GSWrappedViewDeleter>;
} // namespace

void* GSAllocateWrappedMemory(const size_t size, const size_t repeat)
{
	if (s_fh)
	{
		Console.Error("GS wrapped memory is already allocated; skipping allocation.");
		return nullptr;
	}

	if (size == 0)
	{
		Console.Error("GS wrapped memory view size is zero; skipping allocation.");
		return nullptr;
	}

	if (repeat == 0)
	{
		Console.Error("GS wrapped memory view count is zero; skipping allocation.");
		return nullptr;
	}

	if (size > std::numeric_limits<size_t>::max() / repeat)
	{
		Console.Error("GS wrapped memory extent overflows for %zu views of %zu bytes; skipping allocation.", repeat, size);
		return nullptr;
	}

	constexpr u32 mapping_size_word_bits = static_cast<u32>(std::numeric_limits<DWORD>::digits);
	const u64 mapping_size = static_cast<u64>(size);
	GSFileMappingOwner mapping(CreateFileMapping(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
		static_cast<DWORD>(mapping_size >> mapping_size_word_bits), static_cast<DWORD>(mapping_size), nullptr));
	if (!mapping)
	{
		const DWORD error = GetLastError();
		Console.Error("Failed to create a GS file mapping of size %zu; skipping allocation. WIN API ERROR:%lu", size, error);
		return nullptr;
	}

	const HANDLE process = GetCurrentProcess();
	const size_t reservation_size = repeat * size;
	constexpr ULONG reserve_flags = static_cast<ULONG>(MEM_RESERVE) | static_cast<ULONG>(MEM_RESERVE_PLACEHOLDER);
	void* const base = VirtualAlloc2(process, nullptr, reservation_size, reserve_flags, PAGE_NOACCESS, nullptr, 0);
	if (!base)
	{
		const DWORD error = GetLastError();
		Console.Error("Failed to reserve GS virtual address space of size %zu; skipping allocation. WIN API ERROR:%lu", reservation_size, error);
		return nullptr;
	}

	const GSWrappedViewDeleter view_deleter{
		.process = process,
		.view_size = size,
		.mapped_count = 0,
		.tail_state = GSPlaceholderTailState::Whole};
	GSWrappedViewOwner views(base, view_deleter);
	u8* const base_bytes = static_cast<u8*>(base);
	constexpr DWORD split_flags = static_cast<DWORD>(MEM_RELEASE) | static_cast<DWORD>(MEM_PRESERVE_PLACEHOLDER);
	constexpr ULONG64 shared_mapping_offset = 0;
	for (size_t i = 0; i < repeat; i++)
	{
		void* const address = base_bytes + i * size;
		const bool split_required = i + 1 < repeat;
		if (split_required)
		{
			if (!VirtualFreeEx(process, address, size, split_flags))
			{
				const DWORD error = GetLastError();
				Console.Error("Failed to split GS placeholder %zu; skipping allocation. WIN API ERROR:%lu", i, error);
				return nullptr;
			}
			views.get_deleter().tail_state = GSPlaceholderTailState::Split;
		}

		if (!MapViewOfFile3(mapping.get(), process, address, shared_mapping_offset, size, MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr, 0))
		{
			const DWORD error = GetLastError();
			Console.Error("Failed to map GS repeat %zu of size %zu; skipping allocation. WIN API ERROR:%lu", i, size, error);
			return nullptr;
		}

		views.get_deleter().mapped_count++;
		views.get_deleter().tail_state = split_required ? GSPlaceholderTailState::Whole : GSPlaceholderTailState::Absent;
	}

	DbgCon.WriteLn("fifo_alloc(): Mapped %zu repeats of %zu bytes at %p.", repeat, size, base);
	s_fh = mapping.release();
	return views.release();
}

void GSFreeWrappedMemory(void* const ptr, const size_t size, const size_t repeat)
{
	if (!s_fh)
	{
		Console.Error("No GS file mapping handle is allocated; skipping release.");
		return;
	}

	if (!ptr)
	{
		Console.Error("GS wrapped memory address is null; skipping release.");
		return;
	}

	if (size == 0)
	{
		Console.Error("GS wrapped memory view size is zero; skipping release.");
		return;
	}

	if (repeat == 0)
	{
		Console.Error("GS wrapped memory view count is zero; skipping release.");
		return;
	}

	if (size > std::numeric_limits<size_t>::max() / repeat)
	{
		Console.Error("GS wrapped memory extent overflows for %zu views of %zu bytes; skipping release.", repeat, size);
		return;
	}

	{
		const GSFileMappingOwner mapping(s_fh);
		const GSWrappedViewDeleter view_deleter{
			.process = GetCurrentProcess(),
			.view_size = size,
			.mapped_count = repeat,
			.tail_state = GSPlaceholderTailState::Absent};
		const GSWrappedViewOwner views(ptr, view_deleter);
	}
	s_fh = nullptr;
}

#else

#include <sys/mman.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>

static int s_shm_fd = -1;

void* GSAllocateWrappedMemory(size_t size, size_t repeat)
{
	pxAssert(s_shm_fd == -1);

	const char* file_name = "/GS.mem";
	s_shm_fd = shm_open(file_name, O_RDWR | O_CREAT | O_EXCL, 0600);
	if (s_shm_fd != -1)
	{
		shm_unlink(file_name); // file is deleted but descriptor is still open
	}
	else
	{
		fprintf(stderr, "Failed to open %s due to %s\n", file_name, strerror(errno));
		return nullptr;
	}

	if (ftruncate(s_shm_fd, repeat * size) < 0)
	{
		fprintf(stderr, "Failed to reserve memory due to %s\n", strerror(errno));
	}

	void* fifo = mmap(nullptr, size * repeat, PROT_READ | PROT_WRITE, MAP_SHARED, s_shm_fd, 0);

	for (size_t i = 1; i < repeat; i++)
	{
		void* base = (u8*)fifo + size * i;
		u8* next = (u8*)mmap(base, size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, s_shm_fd, 0);
		if (next != base)
		{
			fprintf(stderr, "Fail to mmap contiguous segment\n");
		}
	}

	return fifo;
}

void GSFreeWrappedMemory(void* ptr, size_t size, size_t repeat)
{
	pxAssert(s_shm_fd >= 0);

	if (s_shm_fd < 0)
	{
		return;
	}

	munmap(ptr, size * repeat);

	close(s_shm_fd);
	s_shm_fd = -1;
}

#endif

std::pair<u8, u8> GSGetRGBA8AlphaMinMax(const void* data, u32 width, u32 height, u32 stride)
{
	const u8* const pixels = static_cast<const u8*>(data);
	constexpr size_t lanes = sizeof(GSVector4i) / sizeof(u32);
	if (width < lanes)
	{
		u8 low = 255;
		u8 high = 0;
		for (u32 y = 0; y < height; ++y)
		{
			for (u32 x = 0; x < width; ++x)
			{
				const u8 alpha = pixels[static_cast<size_t>(y) * stride + x * sizeof(u32) + 3];
				low = std::min(low, alpha);
				high = std::max(high, alpha);
			}
		}
		return {low, high};
	}

	GSVector4i low = GSVector4i::xffffffff();
	GSVector4i high = GSVector4i::zero();
	GSVector4i low2 = low;
	GSVector4i high2 = high;
	for (u32 y = 0; y < height; ++y)
	{
		const u8* const row = pixels + static_cast<size_t>(y) * stride;
		size_t x = 0;
		for (; x + 2 * lanes <= width; x += 2 * lanes)
		{
			const GSVector4i a = GSVector4i::load<false>(row + x * sizeof(u32));
			const GSVector4i b = GSVector4i::load<false>(row + (x + lanes) * sizeof(u32));
			low = low.min_u32(a);
			high = high.max_u32(a);
			low2 = low2.min_u32(b);
			high2 = high2.max_u32(b);
		}
		if (x + lanes <= width)
		{
			const GSVector4i a = GSVector4i::load<false>(row + x * sizeof(u32));
			low = low.min_u32(a);
			high = high.max_u32(a);
			x += lanes;
		}
		// Overlapping samples cannot change extrema. End exactly at the
		// last pixel, without touching padding or the following row.
		if (x < width)
		{
			const GSVector4i b = GSVector4i::load<false>(row + (width - lanes) * sizeof(u32));
			low2 = low2.min_u32(b);
			high2 = high2.max_u32(b);
		}
	}
	return {static_cast<u8>(low.min_u32(low2).minv_u32() >> 24),
		static_cast<u8>(high.max_u32(high2).maxv_u32() >> 24)};
}

static void HotkeyAdjustUpscaleMultiplier(const float delta)
{
	if (!g_gs_renderer)
	{
		return;
	}

	if (GSCurrentRenderer == GSRendererType::SW || GSCurrentRenderer == GSRendererType::Null)
	{
		Host::AddIconOSDMessage("UpscaleMultiplierChanged", ICON_FA_ARROW_UP_RIGHT_FROM_SQUARE,
			TRANSLATE_STR("GS", "Upscaling can only be changed while using the Hardware Renderer."), Host::OSD_QUICK_DURATION);
		return;
	}

	// Clamp logic mirrors GraphicsSettingsWidget::populateUpscaleMultipliers().
	float candidate_multiplier = EmuConfig.GS.UpscaleMultiplier + delta;
	const float max_multiplier = static_cast<float>(std::clamp(GSGetMaxUpscaleMultiplier(g_gs_device->GetMaxTextureSize()),
		10u, EmuConfig.GS.ExtendedUpscalingMultipliers ? 25u : 12u));

	std::string osd_message;
	if (candidate_multiplier <= 1)
	{
		candidate_multiplier = 1;
		osd_message = TRANSLATE_STR("GS", "Upscale multiplier set to native resolution.");
	}
	else if (candidate_multiplier >= max_multiplier)
	{
		candidate_multiplier = max_multiplier;
		osd_message = fmt::format(TRANSLATE_FS("GS", "Upscale multiplier maximized to {}x."), max_multiplier);
	}
	else
	{
		osd_message = fmt::format(TRANSLATE_FS("GS", "Upscale multiplier {} to {}x."),
			delta > 0 ? TRANSLATE_STR("GS", "increased") : TRANSLATE_STR("GS", "decreased"), candidate_multiplier);
	}

	// Need to calculate our own target resolution. Reading after applying settings is a race condition.
	const GSVector2i base_resolution = g_gs_renderer ? g_gs_renderer->PCRTCDisplays.GetResolution() : GSVector2i(0, 0);
	const int target_iwidth = static_cast<int>(std::round(static_cast<float>(base_resolution.x) * candidate_multiplier));
	const int target_iheight = static_cast<int>(std::round(static_cast<float>(base_resolution.y) * candidate_multiplier));

	//: Leftmost value is an OSD message about the upscale multiplier. Values in parentheses are a resolution width (left) and height (right).
	Host::AddIconOSDMessage("UpscaleMultiplierChanged", ICON_FA_ARROW_UP_RIGHT_FROM_SQUARE,
		fmt::format(TRANSLATE_FS("GS", "{} ({} x {})"), osd_message, target_iwidth, target_iheight), Host::OSD_QUICK_DURATION);

	// This is pretty slow. We only really need to flush the TC and recompile shaders.
	// TODO(Stenzek): Make it faster at some point in the future.
	EmuConfig.GS.UpscaleMultiplier = candidate_multiplier;
	MTGS::ApplySettings();
}

static void HotkeyToggleOSD()
{
	GSConfig.OsdShowSettings ^= EmuConfig.GS.OsdShowSettings;
	GSConfig.OsdshowPatches ^= EmuConfig.GS.OsdshowPatches;
	GSConfig.OsdShowInputs ^= EmuConfig.GS.OsdShowInputs;
	GSConfig.OsdShowInputRec ^= EmuConfig.GS.OsdShowInputRec;
	GSConfig.OsdShowVideoCapture ^= EmuConfig.GS.OsdShowVideoCapture;
	GSConfig.OsdShowTextureReplacements ^= EmuConfig.GS.OsdShowTextureReplacements;

	GSConfig.OsdMessagesPos =
		GSConfig.OsdMessagesPos == OsdOverlayPos::None ? EmuConfig.GS.OsdMessagesPos : OsdOverlayPos::None;
	GSConfig.OsdPerformancePos =
		GSConfig.OsdPerformancePos == OsdOverlayPos::None ? EmuConfig.GS.OsdPerformancePos : OsdOverlayPos::None;
}

BEGIN_HOTKEY_LIST(g_gs_hotkeys){"Screenshot", TRANSLATE_NOOP("Hotkeys", "Graphics"),
	TRANSLATE_NOOP("Hotkeys", "Save Screenshot"),
	[](s32 pressed) {
		if (!pressed)
		{
			MTGS::RunOnGSThread([]() { GSQueueSnapshot(std::string(), 0); });
		}
	}},
	{"ToggleVideoCapture", TRANSLATE_NOOP("Hotkeys", "Graphics"), TRANSLATE_NOOP("Hotkeys", "Toggle Video Capture"),
		[](s32 pressed) {
			if (!pressed)
			{
				MTGS::RunOnGSThread(&GSToggleVideoCapture);

				// Sync GS thread. We want to start adding audio at the same time as video.
				MTGS::WaitGS(false, false, false);
			}
		}},
	{"GSDumpSingleFrame", TRANSLATE_NOOP("Hotkeys", "Graphics"), TRANSLATE_NOOP("Hotkeys", "Save Single Frame GS Dump"),
		[](s32 pressed) {
			if (!pressed)
			{
				MTGS::RunOnGSThread([]() { GSQueueSnapshot(std::string(), 1); });
			}
		}},
	{"GSDumpMultiFrame", TRANSLATE_NOOP("Hotkeys", "Graphics"), TRANSLATE_NOOP("Hotkeys", "Save Multi Frame GS Dump"),
		[](s32 pressed) {
			MTGS::RunOnGSThread([pressed]() {
				if (pressed > 0)
				{
					GSQueueSnapshot(std::string(), std::numeric_limits<u32>::max());
				}
				else
				{
					GSStopGSDump();
				}
			});
		}},
	{"GSStartSavingMetricsVariableFrames", TRANSLATE_NOOP("Hotkeys", "Graphics"),
		TRANSLATE_NOOP("Hotkeys", "Start Saving Performance Metrics (Press & Hold)"),
		[](s32 pressed) {
			MTGS::RunOnGSThread([pressed]() {
				if (pressed > 0)
				{
					GSStartSavingMetrics(UINT32_MAX);
				}
				else
				{
					GSDumpSavedMetrics();
				}
			});
		}},
	{"GSStartSavingMetricsFixedFrames", TRANSLATE_NOOP("Hotkeys", "Graphics"),
		TRANSLATE_NOOP("Hotkeys", "Start Saving Performance Metrics (Capture Timer)"),
		[](s32 pressed) {
			MTGS::RunOnGSThread([pressed]() {
				if (pressed > 0 && !GSIsSavingMetrics())
				{
					GSStartSavingMetrics(GSConfig.SavedMetricsCaptureSeconds);
				}
			});
		}},
	{"ToggleSoftwareRendering", TRANSLATE_NOOP("Hotkeys", "Graphics"),
		TRANSLATE_NOOP("Hotkeys", "Toggle Software Rendering"),
		[](s32 pressed) {
			if (!pressed)
			{
				MTGS::ToggleSoftwareRendering();
			}
		}},
	{"IncreaseUpscaleMultiplier", TRANSLATE_NOOP("Hotkeys", "Graphics"),
		TRANSLATE_NOOP("Hotkeys", "Increase Upscale Multiplier"),
		[](s32 pressed) {
			if (!pressed)
			{
				HotkeyAdjustUpscaleMultiplier(1.0f);
			}
		}},
	{"DecreaseUpscaleMultiplier", TRANSLATE_NOOP("Hotkeys", "Graphics"),
		TRANSLATE_NOOP("Hotkeys", "Decrease Upscale Multiplier"),
		[](s32 pressed) {
			if (!pressed)
			{
				HotkeyAdjustUpscaleMultiplier(-1.0f);
			}
		}},
	{"ToggleOSD", TRANSLATE_NOOP("Hotkeys", "Graphics"), TRANSLATE_NOOP("Hotkeys", "Toggle On-Screen Display"),
		[](s32 pressed) {
			if (!pressed)
			{
				HotkeyToggleOSD();
			}
		}},
	{"CycleAspectRatio", TRANSLATE_NOOP("Hotkeys", "Graphics"), TRANSLATE_NOOP("Hotkeys", "Cycle Aspect Ratio"),
		[](s32 pressed) {
			if (pressed)
			{
				return;
			}

			// technically this races, but the worst that'll happen is one frame uses the old AR.
			EmuConfig.CurrentAspectRatio = static_cast<AspectRatioType>(
				(static_cast<int>(EmuConfig.CurrentAspectRatio) + 1) % static_cast<int>(NUM_ASPECT_RATIOS));
			Host::AddKeyedOSDMessage("CycleAspectRatio",
				fmt::format(TRANSLATE_FS("Hotkeys", "Aspect ratio set to '{}'."),
					Pcsx2Config::GSOptions::AspectRatioNames[static_cast<int>(EmuConfig.CurrentAspectRatio)]),
				Host::OSD_QUICK_DURATION);
		}},
	{"ToggleMipmapMode", TRANSLATE_NOOP("Hotkeys", "Graphics"), TRANSLATE_NOOP("Hotkeys", "Toggle Hardware Mipmapping"),
		[](s32 pressed) {
			if (!pressed)
			{
				EmuConfig.GS.HWMipmap = !EmuConfig.GS.HWMipmap;
				Host::AddKeyedOSDMessage("ToggleMipmapMode",
					EmuConfig.GS.HWMipmap ?
						TRANSLATE_STR("Hotkeys", "Hardware mipmapping is now enabled.") :
						TRANSLATE_STR("Hotkeys", "Hardware mipmapping is now disabled."),
					Host::OSD_INFO_DURATION);
				MTGS::ApplySettings();
			}
		}},
	{"CycleInterlaceMode", TRANSLATE_NOOP("Hotkeys", "Graphics"), TRANSLATE_NOOP("Hotkeys", "Cycle Deinterlace Mode"),
		[](s32 pressed) {
			if (pressed)
			{
				return;
			}

			static constexpr std::array<const char*, static_cast<int>(GSInterlaceMode::Count)> option_names = {{
				TRANSLATE_NOOP("Hotkeys", "Automatic"),
				TRANSLATE_NOOP("Hotkeys", "Off"),
				TRANSLATE_NOOP("Hotkeys", "Weave (Top Field First)"),
				TRANSLATE_NOOP("Hotkeys", "Weave (Bottom Field First)"),
				TRANSLATE_NOOP("Hotkeys", "Bob (Top Field First)"),
				TRANSLATE_NOOP("Hotkeys", "Bob (Bottom Field First)"),
				TRANSLATE_NOOP("Hotkeys", "Blend (Top Field First)"),
				TRANSLATE_NOOP("Hotkeys", "Blend (Bottom Field First)"),
				TRANSLATE_NOOP("Hotkeys", "Adaptive (Top Field First)"),
				TRANSLATE_NOOP("Hotkeys", "Adaptive (Bottom Field First)"),
			}};

			const GSInterlaceMode new_mode = static_cast<GSInterlaceMode>(
				(static_cast<s32>(EmuConfig.GS.InterlaceMode) + 1) % static_cast<s32>(GSInterlaceMode::Count));
			Host::AddKeyedOSDMessage("CycleInterlaceMode",
				fmt::format(
					TRANSLATE_FS("Hotkeys", "Deinterlace mode set to '{}'."), option_names[static_cast<s32>(new_mode)]),
				Host::OSD_QUICK_DURATION);

			EmuConfig.GS.InterlaceMode = new_mode;
			MTGS::RunOnGSThread([new_mode]() { GSConfig.InterlaceMode = new_mode; });
		}},
	{"CycleTVShader", TRANSLATE_NOOP("Hotkeys", "Graphics"), TRANSLATE_NOOP("Hotkeys", "Cycle TV Shader"),
		[](s32 pressed) {
			if (pressed)
			{
				return;
			}

			static constexpr std::array<const char*, 8> option_names = {{
				TRANSLATE_NOOP("Hotkeys", "None (Default)"),
				TRANSLATE_NOOP("Hotkeys", "Scanline Filter"),
				TRANSLATE_NOOP("Hotkeys", "Diagonal Filter"),
				TRANSLATE_NOOP("Hotkeys", "Triangular Filter"),
				TRANSLATE_NOOP("Hotkeys", "Wave Filter"),
				TRANSLATE_NOOP("Hotkeys", "Lottes CRT"),
				TRANSLATE_NOOP("Hotkeys", "4xRGSS"),
				TRANSLATE_NOOP("Hotkeys", "NxAGSS"),
			}};

			const u32 new_shader = (EmuConfig.GS.TVShader + 1) % 8;
			Host::AddKeyedOSDMessage("CycleTVShader",
				fmt::format(
					TRANSLATE_FS("Hotkeys", "TV shader set to '{}'."), option_names[new_shader]),
				Host::OSD_QUICK_DURATION);

			EmuConfig.GS.TVShader = new_shader;
			MTGS::RunOnGSThread([new_shader]() { GSConfig.TVShader = new_shader; });
		}},
	{"CycleBlendingAccuracy", TRANSLATE_NOOP("Hotkeys", "Graphics"), TRANSLATE_NOOP("Hotkeys", "Cycle Blending Accuracy"),
		[](s32 pressed) {
			if (pressed)
			{
				return;
			}

			static constexpr std::array<const char*, static_cast<u8>(AccBlendLevel::MaxCount)> s_blending_option_names = {{
				TRANSLATE_NOOP("Hotkeys_BlendAcc", "Minimum"),
				TRANSLATE_NOOP("Hotkeys_BlendAcc", "Basic"),
				TRANSLATE_NOOP("Hotkeys_BlendAcc", "Medium"),
				TRANSLATE_NOOP("Hotkeys_BlendAcc", "High"),
				TRANSLATE_NOOP("Hotkeys_BlendAcc", "Full"),
				TRANSLATE_NOOP("Hotkeys_BlendAcc", "Maximum"),
			}};

			const AccBlendLevel new_blend_mode = static_cast<AccBlendLevel>(
				(static_cast<u8>(EmuConfig.GS.AccurateBlendingUnit) + 1) % static_cast<u8>(AccBlendLevel::MaxCount));
			Host::AddKeyedOSDMessage("CycleBlendingAccuracy",
				fmt::format(
					TRANSLATE_FS("Hotkeys", "Blending Accuracy set to {}."), s_blending_option_names[static_cast<u8>(new_blend_mode)]),
				Host::OSD_QUICK_DURATION);

			EmuConfig.GS.AccurateBlendingUnit = new_blend_mode;
			MTGS::RunOnGSThread([new_blend_mode]() { GSConfig.AccurateBlendingUnit = new_blend_mode; });
		}},
	{"ToggleTextureDumping", TRANSLATE_NOOP("Hotkeys", "Graphics"), TRANSLATE_NOOP("Hotkeys", "Toggle Texture Dumping"),
		[](s32 pressed) {
			if (!pressed)
			{
				EmuConfig.GS.DumpReplaceableTextures = !EmuConfig.GS.DumpReplaceableTextures;
				Host::AddKeyedOSDMessage("ToggleTextureReplacements",
					EmuConfig.GS.DumpReplaceableTextures ? TRANSLATE_STR("Hotkeys", "Texture dumping is now enabled.") :
														   TRANSLATE_STR("Hotkeys", "Texture dumping is now disabled."),
					Host::OSD_INFO_DURATION);
				MTGS::ApplySettings();
			}
		}},
	{"ToggleTextureReplacements", TRANSLATE_NOOP("Hotkeys", "Graphics"),
		TRANSLATE_NOOP("Hotkeys", "Toggle Texture Replacements"),
		[](s32 pressed) {
			if (!pressed)
			{
				EmuConfig.GS.LoadTextureReplacements = !EmuConfig.GS.LoadTextureReplacements;
				Host::AddKeyedOSDMessage("ToggleTextureReplacements",
					EmuConfig.GS.LoadTextureReplacements ?
						TRANSLATE_STR("Hotkeys", "Texture replacements are now enabled.") :
						TRANSLATE_STR("Hotkeys", "Texture replacements are now disabled."),
					Host::OSD_INFO_DURATION);
				MTGS::ApplySettings();
			}
		}},
	{"ReloadTextureReplacements", TRANSLATE_NOOP("Hotkeys", "Graphics"),
		TRANSLATE_NOOP("Hotkeys", "Reload Texture Replacements"),
		[](s32 pressed) {
			if (!pressed)
			{
				if (!EmuConfig.GS.LoadTextureReplacements)
				{
					Host::AddKeyedOSDMessage("ReloadTextureReplacements",
						TRANSLATE_STR("Hotkeys", "Texture replacements are not enabled."), Host::OSD_INFO_DURATION);
				}
				else
				{
					Host::AddKeyedOSDMessage("ReloadTextureReplacements",
						TRANSLATE_STR("Hotkeys", "Reloading texture replacements..."), Host::OSD_INFO_DURATION);
					MTGS::RunOnGSThread([]() {
						if (!g_gs_renderer)
						{
							return;
						}

						GSTextureReplacements::ReloadReplacementMap();
						g_gs_renderer->PurgeTextureCache(true, false, true);
					});
				}
			}
		}},
	END_HOTKEY_LIST()
