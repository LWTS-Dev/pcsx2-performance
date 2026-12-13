// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

// fg-exp: frame generation for the D3D12 renderer.
//
//  1. SetFrameGenInputs() rasterizes the motion vectors reconstructed by GSMotionVectors into a
//     window-sized RGBA16F target (+ a D32 depth buffer copied to R32F).
//  2. When built with the Intel XeSS SDK (ENABLE_XEFG) and GSConfig.FrameGeneration is set, the
//     swap chain is wrapped by the XeFG proxy swap chain and those buffers are tagged every frame,
//     so XeFG inserts one interpolated frame between every two presented frames.
//
// Needs proper testing: pacing against PCSX2's own frame limiter, window resizes and fullscreen
// switches, and behaviour when the game shows the same frame twice (30 FPS games).

#include "GS/Renderers/DX12/GSDevice12.h"
#include "GS/Renderers/DX12/D3D12Builders.h"
#include "GS/Renderers/DX12/GSTexture12.h"
#include "GS/GSMotionVectors.h"
#include "GS/GS.h"
#include "GS/GSGL.h"
#include "Host.h"
#include "PerformanceMetrics.h"
#include "MTGS.h"
#include "VMManager.h"

#include "common/Console.h"
#include "common/Error.h"
#include "common/StringUtil.h"
#include "common/Timer.h"

#include <atomic>
#include <cstring>
#include <chrono>
#include <thread>
#include <clocale>
#include <locale>

#ifdef ENABLE_XEFG
#include "xell/xell_d3d12.h"
#include "xess_fg/xefg_swapchain.h"
#include "xess_fg/xefg_swapchain_d3d12.h"
#endif

// ------------------------------------------------------------------------------------------------
// Inputs: motion vector pass, depth copy, debug view
// ------------------------------------------------------------------------------------------------

bool GSDevice12::CompileFrameGenPipelines()
{
	const std::optional<std::string> source = ReadShaderSource("shaders/dx11/motionvectors.fx");
	if (!source)
	{
		Console.Warning("D3D12: Failed to read shaders/dx11/motionvectors.fx, frame generation inputs disabled.");
		return false;
	}

	ShaderMacro vs_macros;
	vs_macros.AddMacro("VERTEX_SHADER", "1");
	ShaderMacro ps_macros;
	ps_macros.AddMacro("PIXEL_SHADER", "1");

	const ComPtr<ID3DBlob> vs = m_shader_cache.GetVertexShader(*source, vs_macros.GetPtr(), "vs_main");
	const ComPtr<ID3DBlob> vs_motion = m_shader_cache.GetVertexShader(*source, vs_macros.GetPtr(), "vs_motion");
	const ComPtr<ID3DBlob> ps_motion = m_shader_cache.GetPixelShader(*source, ps_macros.GetPtr(), "ps_motion");
	const ComPtr<ID3DBlob> ps_depth_copy = m_shader_cache.GetPixelShader(*source, ps_macros.GetPtr(), "ps_depth_copy");
	const ComPtr<ID3DBlob> ps_debug_motion = m_shader_cache.GetPixelShader(*source, ps_macros.GetPtr(), "ps_debug_motion");
	const ComPtr<ID3DBlob> ps_debug_depth = m_shader_cache.GetPixelShader(*source, ps_macros.GetPtr(), "ps_debug_depth");
	const ComPtr<ID3DBlob> ps_debug_source = m_shader_cache.GetPixelShader(*source, ps_macros.GetPtr(), "ps_debug_source");
	if (!vs || !vs_motion || !ps_motion || !ps_depth_copy || !ps_debug_motion || !ps_debug_depth || !ps_debug_source)
		return false;

	D3D12::GraphicsPipelineBuilder gpb;
	gpb.SetRootSignature(m_utility_root_signature.get());
	gpb.AddVertexAttribute("POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0);
	gpb.AddVertexAttribute("TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 16);
	gpb.AddVertexAttribute("COLOR", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 28);
	gpb.SetPrimitiveTopologyType(D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE);
	gpb.SetNoCullRasterizationState();
	gpb.SetNoBlendingState();
	gpb.SetNoStencilState();
	gpb.SetVertexShader(vs.get());

	// Motion vector pass: PS2 depth is "bigger = closer", the buffer is cleared to 0. Its own vertex layout
	// (GSMotionVectors::OutVertex, GS pixels mapped in the vertex shader).
	{
		D3D12::GraphicsPipelineBuilder gpm;
		gpm.SetRootSignature(m_utility_root_signature.get());
		gpm.AddVertexAttribute("POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0);
		gpm.AddVertexAttribute("TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 8);
		gpm.AddVertexAttribute("TEXCOORD", 1, DXGI_FORMAT_R32_FLOAT, 0, 16);
		gpm.AddVertexAttribute("COLOR", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 20);
		gpm.SetPrimitiveTopologyType(D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE);
		gpm.SetNoCullRasterizationState();
		gpm.SetNoBlendingState();
		gpm.SetNoStencilState();
		gpm.SetVertexShader(vs_motion.get());
		gpm.SetPixelShader(ps_motion.get());
		gpm.SetRenderTarget(0, DXGI_FORMAT_R16G16B16A16_FLOAT);
		gpm.SetDepthStencilFormat(DXGI_FORMAT_D32_FLOAT_S8X24_UINT);
		for (u32 depth_test = 0; depth_test < 2; depth_test++)
		{
			gpm.SetDepthState(true, true, depth_test ? D3D12_COMPARISON_FUNC_GREATER_EQUAL : D3D12_COMPARISON_FUNC_ALWAYS);
			m_fg_motion_pipelines[depth_test] = gpm.Create(m_device.get(), m_shader_cache, false);
			if (!m_fg_motion_pipelines[depth_test])
				return false;
			D3D12::SetObjectName(m_fg_motion_pipelines[depth_test].get(), "FrameGen motion vector pipeline");
		}
	}
	gpb.SetPixelShader(ps_motion.get());

	gpb.SetDepthStencilFormat(DXGI_FORMAT_UNKNOWN);
	gpb.SetNoDepthTestState();

	gpb.SetPixelShader(ps_depth_copy.get());
	gpb.SetRenderTarget(0, DXGI_FORMAT_R32_FLOAT);
	m_fg_depth_copy_pipeline = gpb.Create(m_device.get(), m_shader_cache, false);
	if (!m_fg_depth_copy_pipeline)
		return false;

	// Hole filling: RGBA16F like the motion texture; pull/apply blend under what is known (dst.a = 1).
	{
		const char* names[4] = {"ps_fill_down0", "ps_fill_down", "ps_fill_pull", "ps_fill_apply"};
		gpb.SetRenderTarget(0, DXGI_FORMAT_R16G16B16A16_FLOAT);
		for (int i = 0; i < 4; i++)
		{
			const ComPtr<ID3DBlob> ps = m_shader_cache.GetPixelShader(*source, ps_macros.GetPtr(), names[i]);
			if (!ps)
				return false;
			gpb.SetPixelShader(ps.get());
			if (i >= 2)
				gpb.SetBlendState(0, true, D3D12_BLEND_INV_DEST_ALPHA, D3D12_BLEND_ONE, D3D12_BLEND_OP_ADD,
					D3D12_BLEND_INV_DEST_ALPHA, D3D12_BLEND_ONE, D3D12_BLEND_OP_ADD);
			else
				gpb.SetNoBlendingState();
			m_fg_fill_pipelines[i] = gpb.Create(m_device.get(), m_shader_cache, false);
			if (!m_fg_fill_pipelines[i])
				return false;
		}
		gpb.SetNoBlendingState();
		// Per-pixel camera motion. Optional: without it the CPU keeps the per-vertex camera motion.
		if (const ComPtr<ID3DBlob> ps = m_shader_cache.GetPixelShader(*source, ps_macros.GetPtr(), "ps_camera"))
		{
			gpb.SetPixelShader(ps.get());
			m_fg_camera_pipeline = gpb.Create(m_device.get(), m_shader_cache, false);
		}
	}

	return true;
}
bool GSDevice12::EnsureFrameGenTextures(int width, int height)
{
	const bool light = GSMotionVectors::LightModeActive();
	if (m_fg_motion_tex && m_fg_motion_tex->GetWidth() == width && m_fg_motion_tex->GetHeight() == height &&
		light == m_fg_light_textures)
		return true;

	m_fg_motion_tex.reset();
	m_fg_motion_raw.reset();
	m_fg_depth_ds.reset();
	m_fg_depth_tex.reset();
	m_fg_fill_levels.clear();

	m_fg_motion_tex.reset(CreateSurface(GSTexture::Usage::RenderTarget, width, height, 1, GSTexture::Format::ColorHDR));
	m_fg_light_textures = light;
	if (!light)
		m_fg_motion_raw.reset(CreateSurface(GSTexture::Usage::RenderTarget, width, height, 1, GSTexture::Format::ColorHDR));
	if (!light)
		m_fg_depth_ds.reset(CreateSurface(GSTexture::Usage::DepthStencil, width, height, 1, GSTexture::Format::DepthStencil));
	m_fg_depth_tex.reset(CreateSurface(GSTexture::Usage::RenderTarget, width, height, 1, GSTexture::Format::DepthColor));
	for (int w = width, h = height; !light && (w > 1 || h > 1);)
	{
		w = std::max(1, (w + 1) / 2);
		h = std::max(1, (h + 1) / 2);
		m_fg_fill_levels.emplace_back(CreateSurface(GSTexture::Usage::RenderTarget, w, h, 1, GSTexture::Format::ColorHDR));
		if (!m_fg_fill_levels.back())
		{
			m_fg_fill_levels.clear(); // no filling, the rest still works
			break;
		}
	}
	if (!m_fg_motion_tex || (!light && !m_fg_depth_ds) || !m_fg_depth_tex)
	{
		Console.Error("D3D12: Failed to create %dx%d frame generation textures.", width, height);
		m_fg_motion_tex.reset();
		m_fg_depth_ds.reset();
		m_fg_depth_tex.reset();
		return false;
	}
	if (light)
	{
		// XeFG only reads these inputs. Zero motion and far depth stay constant
		// until a resize or a switch back to geometry tracking.
		EndRenderPass();
		constexpr float zero[4] = {};
		for (GSTexture* texture : {m_fg_motion_tex.get(), m_fg_depth_tex.get()})
		{
			auto* target = static_cast<GSTexture12*>(texture);
			target->TransitionToState(GSTexture12::ResourceState::RenderTarget);
			GetCommandList().list4->ClearRenderTargetView(target->GetWriteDescriptor(), zero, 0, nullptr);
			target->SetState(GSTexture::State::Dirty);
			target->TransitionToState(GSTexture12::ResourceState::CopySrc);
		}
	}
	return true;
}

void GSDevice12::FillMotionHoles(GSTexture12* motion, const GSVector4& game_rect)
{
	if (m_fg_fill_levels.empty() || !m_fg_fill_pipelines[3])
		return;
	GL_PUSH("FrameGen motion hole filling");
	const GSVector4 full(0.0f, 0.0f, 1.0f, 1.0f);
	const auto rect = [](GSTexture* t) {
		return GSVector4(0.0f, 0.0f, static_cast<float>(t->GetWidth()), static_cast<float>(t->GetHeight()));
	};
	const size_t n = m_fg_fill_levels.size();
	// Push: down to 1x1.
	for (size_t i = 0; i < n; i++)
	{
		GSTexture12* const src = (i == 0) ? motion : static_cast<GSTexture12*>(m_fg_fill_levels[i - 1].get());
		GSTexture12* const dst = static_cast<GSTexture12*>(m_fg_fill_levels[i].get());
		DoStretchRect(src, full, dst, rect(dst), m_fg_fill_pipelines[(i == 0) ? 0 : 1].get(), (i == 0) ? Nearest : Biln, true);
		EndRenderPass();
	}
	// Pull: each level takes the coarser one where it knows nothing (blend, keeps its own contents).
	for (size_t i = n - 1; i-- > 0;)
	{
		GSTexture12* const src = static_cast<GSTexture12*>(m_fg_fill_levels[i + 1].get());
		GSTexture12* const dst = static_cast<GSTexture12*>(m_fg_fill_levels[i].get());
		DoStretchRect(src, full, dst, rect(dst), m_fg_fill_pipelines[2].get(), Biln, false);
		EndRenderPass();
	}
	// ps_fill_apply leaves the pixels outside the game image alone (no rect: the whole window).
	const GSVector4 gr = (game_rect.z > game_rect.x && game_rect.w > game_rect.y) ? game_rect : GSVector4(-1e9f, -1e9f, 1e9f, 1e9f);
	const float cb[4] = {gr.x, gr.y, gr.z, gr.w};
	SetUtilityRootSignature();
	SetUtilityPushConstants(cb, sizeof(cb));
	DoStretchRect(static_cast<GSTexture12*>(m_fg_fill_levels[0].get()), full, motion, rect(motion),
		m_fg_fill_pipelines[3].get(), Biln, false);
	EndRenderPass();
}

void GSDevice12::DestroyFrameGenResources()
{
	m_fg_motion_tex.reset();
	m_fg_motion_raw.reset();
	m_fg_camera_pipeline.reset();
	m_fg_fill_levels.clear();
	for (auto& p : m_fg_fill_pipelines)
		p.reset();
	m_fg_depth_ds.reset();
	m_fg_depth_tex.reset();
	m_fg_ready = false;
	for (auto& p : m_fg_motion_pipelines)
		p.reset();
	m_fg_depth_copy_pipeline.reset();
}

void GSDevice12::SetFrameGenInputs(const GSMotionVectors::Output& mv, const GSVector4& draw_rect)
{
	if (!IsXeFGActive())
		return;
	if (!m_fg_motion_pipelines[0])
		return;
	if (!m_swap_chain)
		return;

	const int width = static_cast<int>(GetWindowWidth());
	const int height = static_cast<int>(GetWindowHeight());
	const bool changed_mode = m_fg_light_textures != GSMotionVectors::LightModeActive();
	if (width <= 0 || height <= 0 || !EnsureFrameGenTextures(width, height))
		return;

	GSTexture12* const motion = static_cast<GSTexture12*>(m_fg_motion_tex.get());
	GSTexture12* const ds = static_cast<GSTexture12*>(m_fg_depth_ds.get());
	GSTexture12* const depth = static_cast<GSTexture12*>(m_fg_depth_tex.get());
	const GSVector4i full_rc(0, 0, width, height);

	if (m_fg_light_textures)
	{
#ifdef ENABLE_XEFG
		const GSVector4i area = GSVector4i(draw_rect).rintersect(full_rc);
		if (!area.rempty())
		{
			EndRenderPass();
			XeFGTagFrame(motion->GetResource(), depth->GetResource(), area, changed_mode || mv.reset_history);
		}
#endif
		return;
	}

	GL_PUSH("FrameGen inputs (%u/%u draws matched)", mv.matched_draws, mv.total_draws);

	// Per-pixel camera: rasterize into the raw texture, ps_camera resolves it into the motion texture (step 1a).
	GSTexture12* const raw = static_cast<GSTexture12*>(m_fg_motion_raw.get());
	const bool pixel_camera = mv.valid && mv.pixel_camera && m_fg_camera_pipeline && raw;
	GSTexture12* const raster = pixel_camera ? raw : motion;

	// 1. Rasterize motion vectors + depth.
	EndRenderPass();
	OMSetRenderTargets(raster, nullptr, ds, full_rc);
	raster->SetState(GSTexture::State::Dirty);
	ds->SetState(GSTexture::State::Dirty);
	BeginRenderPass(D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR, D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_PRESERVE,
		D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR, D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_PRESERVE,
		D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_NO_ACCESS, D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_NO_ACCESS,
		GSVector4::zero(), 0.0f, 0);

	if (mv.valid)
	{
		SetUtilityRootSignature();
		SetUtilityTexture(m_null_texture.get(), m_point_sampler_cpu);
		SetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		// GS pixel -> window pixel (affine per axis) -> NDC, for vs_motion.
		const GSVector4& m = mv.gs_to_window;
		const float w = static_cast<float>(width), h = static_cast<float>(height);
		const float cb[8] = {2.0f * m.x / w, -2.0f * m.y / h, 2.0f * m.z / w - 1.0f, 1.0f - 2.0f * m.w / h, m.x, m.y, 0.0f, 0.0f};
		SetUtilityPushConstants(cb, sizeof(cb));

		// Upload in chunks so a huge frame can't overflow the vertex stream buffer.
		constexpr u32 MAX_VERTICES_PER_DRAW = 3 * 16384;
		for (const GSMotionVectors::OutBatch& batch : mv.batches)
		{
			SetPipeline(m_fg_motion_pipelines[batch.depth_test ? 1 : 0].get());
			for (u32 done = 0; done < batch.vertex_count; done += MAX_VERTICES_PER_DRAW)
			{
				const u32 count = std::min(MAX_VERTICES_PER_DRAW, batch.vertex_count - done);
				// Not IASetVertexBuffer: its non-temporal copy needs 16-byte aligned addresses, and a 24-byte stride
				// doesn't give them. 48 = lcm(24, 16) keeps the offset a whole number of vertices.
				constexpr u32 stride = sizeof(GSMotionVectors::OutVertex);
				const u32 size = stride * count;
				if (!m_vertex_stream_buffer.ReserveMemory(size, 48))
				{
					ExecuteCommandListAndRestartRenderPass(false, "Uploading motion vertices");
					SetUtilityRootSignature(); // the new command list has no root signature or constants
					SetUtilityPushConstants(cb, sizeof(cb));
					if (!m_vertex_stream_buffer.ReserveMemory(size, 48))
						pxFailRel("Failed to reserve space for motion vertices");
				}
				m_vertex.start = m_vertex_stream_buffer.GetCurrentOffset() / stride;
				m_vertex.count = count;
				SetVertexBuffer(m_vertex_stream_buffer.GetGPUPointer(), m_vertex_stream_buffer.GetSize(), stride);
				std::memcpy(m_vertex_stream_buffer.GetCurrentHostPointer(), &mv.vertices[batch.first_vertex + done], size);
				m_vertex_stream_buffer.CommitMemory(size);
				if (ApplyUtilityState())
					DrawPrimitive();
			}
		}
	}
	EndRenderPass();

	// 1a. Camera motion per pixel from the rho the camera-estimated vertices carry.
	if (pixel_camera)
	{
		GL_PUSH("FrameGen per-pixel camera motion");
		struct alignas(16)
		{
			float params[4];
			float rows[12];
			float map[4];
		} cb = {};
		std::memcpy(cb.rows, mv.cam_model, sizeof(cb.rows));
		cb.map[0] = mv.gs_to_window.x;
		cb.map[1] = mv.gs_to_window.y;
		cb.map[2] = mv.gs_to_window.z;
		cb.map[3] = mv.gs_to_window.w;
		SetUtilityRootSignature();
		SetUtilityPushConstants(&cb, sizeof(cb));
		motion->SetState(GSTexture::State::Dirty);
		DoStretchRect(raw, GSVector4(0.0f, 0.0f, 1.0f, 1.0f), motion, GSVector4(full_rc), m_fg_camera_pipeline.get(), Nearest, true);
		EndRenderPass();
	}

	// 1b. Motion for the pixels without one (see ps_fill_down0).
	if (mv.valid && !mv.vertices.empty())
		FillMotionHoles(motion, mv.fb_window_rect);
	// 2. Depth buffer -> R32F (XeFG and the debug view want a plain color texture).
	DoStretchRect(ds, GSVector4(0.0f, 0.0f, 1.0f, 1.0f), depth, GSVector4(full_rc), m_fg_depth_copy_pipeline.get(),
		Nearest, true);
	EndRenderPass();

	// 3. Hand everything to XeFG for the next present.
#ifdef ENABLE_XEFG
	if (IsXeFGActive())
	{
		// Interpolation area = game image inside the window (letterboxing).
		const GSVector4i area = GSVector4i(draw_rect).rintersect(full_rc);
		if (area.rempty())
			GSFrameGenLog::Write("[dev] draw_rect (%.0f,%.0f,%.0f,%.0f) is outside the %dx%d window, not tagging",
				draw_rect.x, draw_rect.y, draw_rect.z, draw_rect.w, width, height);
		else
		{
			motion->TransitionToState(GSTexture12::ResourceState::CopySrc);
			depth->TransitionToState(GSTexture12::ResourceState::CopySrc);

			XeFGTagFrame(motion->GetResource(), depth->GetResource(), area,
				changed_mode || mv.reset_history || !mv.valid);
		}
	}
#endif
}

#ifdef ENABLE_XEFG
struct GSDevice12::XeFGState
{
	HMODULE latency = nullptr;
	HMODULE generation = nullptr;
	xell_context_handle_t xell = nullptr;
	xefg_swapchain_handle_t ctx = nullptr;
	u32 frame_id = 1;
	bool tagged = false;
	bool enabled = false;
	xefg_swapchain_d3d12_resource_data_t hudless = {};
	bool reset = true;
	u64 previous = 0;
	float interval_ms = 16.67f;

	decltype(&::xellD3D12CreateContext) xellD3D12CreateContext = nullptr;
	decltype(&::xellSetSleepMode) xellSetSleepMode = nullptr;
	decltype(&::xellAddMarkerData) xellAddMarkerData = nullptr;
	decltype(&::xellDestroyContext) xellDestroyContext = nullptr;
	decltype(&::xefgSwapChainD3D12CreateContext) xefgSwapChainD3D12CreateContext = nullptr;
	decltype(&::xefgSwapChainSetLatencyReduction) xefgSwapChainSetLatencyReduction = nullptr;
	decltype(&::xefgSwapChainD3D12InitFromSwapChainDesc) xefgSwapChainD3D12InitFromSwapChainDesc = nullptr;
	decltype(&::xefgSwapChainD3D12GetSwapChainPtr) xefgSwapChainD3D12GetSwapChainPtr = nullptr;
	decltype(&::xefgSwapChainSetEnabled) xefgSwapChainSetEnabled = nullptr;
	decltype(&::xefgSwapChainSetPresentId) xefgSwapChainSetPresentId = nullptr;
	decltype(&::xefgSwapChainGetLastPresentStatus) xefgSwapChainGetLastPresentStatus = nullptr;
	decltype(&::xefgSwapChainD3D12TagFrameResource) xefgSwapChainD3D12TagFrameResource = nullptr;
	decltype(&::xefgSwapChainTagFrameConstants) xefgSwapChainTagFrameConstants = nullptr;
	decltype(&::xefgSwapChainDestroy) xefgSwapChainDestroy = nullptr;

	bool Load()
	{
		constexpr DWORD flags = LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32;
		latency = LoadLibraryExW(L"libxell.dll", nullptr, flags);
		generation = LoadLibraryExW(L"libxess_fg.dll", nullptr, flags);
		if (!latency || !generation)
			return false;
		xellD3D12CreateContext = reinterpret_cast<decltype(xellD3D12CreateContext)>(GetProcAddress(latency, "xellD3D12CreateContext"));
		xellSetSleepMode = reinterpret_cast<decltype(xellSetSleepMode)>(GetProcAddress(latency, "xellSetSleepMode"));
		xellAddMarkerData = reinterpret_cast<decltype(xellAddMarkerData)>(GetProcAddress(latency, "xellAddMarkerData"));
		xellDestroyContext = reinterpret_cast<decltype(xellDestroyContext)>(GetProcAddress(latency, "xellDestroyContext"));
		xefgSwapChainD3D12CreateContext = reinterpret_cast<decltype(xefgSwapChainD3D12CreateContext)>(GetProcAddress(generation, "xefgSwapChainD3D12CreateContext"));
		xefgSwapChainSetLatencyReduction = reinterpret_cast<decltype(xefgSwapChainSetLatencyReduction)>(GetProcAddress(generation, "xefgSwapChainSetLatencyReduction"));
		xefgSwapChainD3D12InitFromSwapChainDesc = reinterpret_cast<decltype(xefgSwapChainD3D12InitFromSwapChainDesc)>(GetProcAddress(generation, "xefgSwapChainD3D12InitFromSwapChainDesc"));
		xefgSwapChainD3D12GetSwapChainPtr = reinterpret_cast<decltype(xefgSwapChainD3D12GetSwapChainPtr)>(GetProcAddress(generation, "xefgSwapChainD3D12GetSwapChainPtr"));
		xefgSwapChainSetEnabled = reinterpret_cast<decltype(xefgSwapChainSetEnabled)>(GetProcAddress(generation, "xefgSwapChainSetEnabled"));
		xefgSwapChainSetPresentId = reinterpret_cast<decltype(xefgSwapChainSetPresentId)>(GetProcAddress(generation, "xefgSwapChainSetPresentId"));
		xefgSwapChainGetLastPresentStatus = reinterpret_cast<decltype(xefgSwapChainGetLastPresentStatus)>(GetProcAddress(generation, "xefgSwapChainGetLastPresentStatus"));
		xefgSwapChainD3D12TagFrameResource = reinterpret_cast<decltype(xefgSwapChainD3D12TagFrameResource)>(GetProcAddress(generation, "xefgSwapChainD3D12TagFrameResource"));
		xefgSwapChainTagFrameConstants = reinterpret_cast<decltype(xefgSwapChainTagFrameConstants)>(GetProcAddress(generation, "xefgSwapChainTagFrameConstants"));
		xefgSwapChainDestroy = reinterpret_cast<decltype(xefgSwapChainDestroy)>(GetProcAddress(generation, "xefgSwapChainDestroy"));
		return xellD3D12CreateContext &&
		       xellSetSleepMode &&
		       xellAddMarkerData &&
		       xellDestroyContext &&
		       xefgSwapChainD3D12CreateContext &&
		       xefgSwapChainSetLatencyReduction &&
		       xefgSwapChainD3D12InitFromSwapChainDesc &&
		       xefgSwapChainD3D12GetSwapChainPtr &&
		       xefgSwapChainSetEnabled &&
		       xefgSwapChainSetPresentId &&
		       xefgSwapChainGetLastPresentStatus &&
		       xefgSwapChainD3D12TagFrameResource &&
		       xefgSwapChainTagFrameConstants &&
		       xefgSwapChainDestroy;
	}

	~XeFGState()
	{
		if (ctx)
			xefgSwapChainDestroy(ctx);
		if (xell)
			xellDestroyContext(xell);
		if (generation)
			FreeLibrary(generation);
		if (latency)
			FreeLibrary(latency);
	}
};

bool GSDevice12::TryCreateXeFG(HWND window, const DXGI_SWAP_CHAIN_DESC1& desc)
{
	auto state = std::make_unique<XeFGState>();
	xell_sleep_params_t sleep = {};
	sleep.bLowLatencyMode = 1;
	if (!state->Load() || state->xellD3D12CreateContext(m_device.get(), &state->xell) != XELL_RESULT_SUCCESS ||
		state->xellSetSleepMode(state->xell, &sleep) != XELL_RESULT_SUCCESS ||
		state->xefgSwapChainD3D12CreateContext(m_device.get(), &state->ctx) < 0 ||
		state->xefgSwapChainSetLatencyReduction(state->ctx, state->xell) < 0)
	{
		Console.Warning("XeFG unavailable. Using standard D3D12 presentation.");
		return false;
	}
	xefg_swapchain_d3d12_init_params_t params = {};
	params.initFlags = XEFG_SWAPCHAIN_INIT_FLAG_INVERTED_DEPTH;
	params.maxInterpolatedFrames = 1;
	params.uiMode = XEFG_SWAPCHAIN_UI_MODE_BACKBUFFER_HUDLESS;
	DXGI_SWAP_CHAIN_DESC1 proxy = desc;
	proxy.BufferCount = 3;
	if (state->xefgSwapChainD3D12InitFromSwapChainDesc(state->ctx, window, &proxy, nullptr,
			m_command_queue.get(), m_dxgi_factory.get(), &params) < 0 ||
		state->xefgSwapChainD3D12GetSwapChainPtr(state->ctx, IID_PPV_ARGS(m_swap_chain.put())) < 0 ||
		!m_swap_chain || state->xefgSwapChainSetEnabled(state->ctx, 0) < 0)
	{
		m_swap_chain.reset();
		Console.Warning("XeFG swap chain creation failed. Falling back to DXGI.");
		return false;
	}
	m_xefg = state.release();
	return true;
}

void GSDevice12::ResetFrameGeneration()
{
	if (!m_xefg)
		return;
	m_xefg->tagged = false;
	m_xefg->reset = true;
	m_xefg->previous = 0;
	m_generated_interval = 0;
	GSMotionVectors::Reset();
}

void GSDevice12::DestroyXeFG()
{
	if (!m_xefg)
		return;
	GSMotionVectors::Shutdown();
	WaitForGPUIdle();
	delete std::exchange(m_xefg, nullptr);
	m_generated_interval = 0;
}

void GSDevice12::XeFGTagFrame(ID3D12Resource* motion, ID3D12Resource* depth, const GSVector4i& area, bool reset)
{
	XeFGState& state = *m_xefg;
	auto* cmd = GetCommandList().list4.get();
	xefg_swapchain_d3d12_resource_data_t res = {};
	res.validity = XEFG_SWAPCHAIN_RV_ONLY_NOW;
	res.resourceBase = {static_cast<u32>(area.x), static_cast<u32>(area.y)};
	res.resourceSize = {static_cast<u32>(area.width()), static_cast<u32>(area.height())};
	res.incomingState = D3D12_RESOURCE_STATE_COPY_SOURCE;
	const auto tag = [&](auto type, ID3D12Resource* texture) {
		res.type = type;
		res.pResource = texture;
		return state.xefgSwapChainD3D12TagFrameResource(state.ctx, cmd, state.frame_id, &res) >= 0;
	};
	xefg_swapchain_frame_constant_data_t constants = {};
	for (int i = 0; i < 4; ++i)
		constants.viewMatrix[i * 5] = constants.projectionMatrix[i * 5] = 1.0f;
	constants.motionVectorScaleX = constants.motionVectorScaleY = 1.0f;
	constants.resetHistory = reset || state.reset;
	constants.frameRenderTime = state.interval_ms;
	state.tagged = tag(XEFG_SWAPCHAIN_RES_MOTION_VECTOR, motion) && tag(XEFG_SWAPCHAIN_RES_DEPTH, depth) &&
	               tag(XEFG_SWAPCHAIN_RES_BACKBUFFER, nullptr) &&
	               state.xefgSwapChainTagFrameConstants(state.ctx, state.frame_id, &constants) >= 0;
	state.reset = !state.tagged;
	state.hudless = res;
	state.hudless.type = XEFG_SWAPCHAIN_RES_HUDLESS_COLOR;
}

void GSDevice12::XeFGTagHudless(GSTexture12* buffer)
{
	XeFGState& state = *m_xefg;
	if (!state.tagged)
		return;

	// Snapshot the game image before drawing the emulator overlay.
	const D3D12CommandList& cmd = GetCommandList();
	buffer->TransitionToState(cmd, GSTexture12::ResourceState::CopySrc);
	state.hudless.pResource = buffer->GetResource();
	state.tagged = state.xefgSwapChainD3D12TagFrameResource(state.ctx, cmd.list4.get(), state.frame_id, &state.hudless) >= 0;
	buffer->TransitionToState(cmd, GSTexture12::ResourceState::RenderTarget);
	cmd.list4->OMSetRenderTargets(1, &buffer->GetWriteDescriptor().cpu_handle, FALSE, nullptr);
}

void GSDevice12::XeFGBeforePresent()
{
	XeFGState& state = *m_xefg;
	if (state.tagged != state.enabled)
	{
		if (state.xefgSwapChainSetEnabled(state.ctx, state.tagged) >= 0)
			state.enabled = state.tagged;
		else
			state.reset = true;
	}
	if (!state.tagged)
		state.reset = true;
	state.xellAddMarkerData(state.xell, state.frame_id, XELL_RENDERSUBMIT_END);
	state.xellAddMarkerData(state.xell, state.frame_id, XELL_PRESENT_START);
	state.xefgSwapChainSetPresentId(state.ctx, state.frame_id);
}

void GSDevice12::XeFGAfterPresent()
{
	XeFGState& state = *m_xefg;
	state.xellAddMarkerData(state.xell, state.frame_id++, XELL_PRESENT_END);
	const u64 now = Common::Timer::GetCurrentValue();
	xefg_swapchain_present_status_t status = {};
	m_generated_interval = 0;
	if (state.previous && state.tagged)
	{
		state.interval_ms = static_cast<float>(Common::Timer::ConvertValueToMilliseconds(now - state.previous));
		if (state.xefgSwapChainGetLastPresentStatus(state.ctx, &status) >= 0 && status.frameGenResult >= 0 &&
			status.framesPresented > 1)
			m_generated_interval = state.interval_ms / status.framesPresented;
	}
	state.previous = state.tagged ? now : 0;
	state.tagged = false;
	for (const auto marker : {XELL_SIMULATION_START, XELL_SIMULATION_END, XELL_RENDERSUBMIT_START})
		state.xellAddMarkerData(state.xell, state.frame_id, marker);
}
#else
bool GSDevice12::TryCreateXeFG(HWND, const DXGI_SWAP_CHAIN_DESC1&) { return false; }
void GSDevice12::DestroyXeFG() {}
void GSDevice12::ResetFrameGeneration() {}
void GSDevice12::XeFGTagHudless(GSTexture12*) {}
void GSDevice12::XeFGBeforePresent() {}
void GSDevice12::XeFGAfterPresent() {}
#endif
