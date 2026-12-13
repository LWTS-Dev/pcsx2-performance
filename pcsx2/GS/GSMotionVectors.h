// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

// Motion vector reconstruction for frame generation (fg-exp fork).
//
// The PS2 GS only ever receives screen-space vertices (the VU1 microcode already applied the
// game's matrices), so there is no engine-provided velocity. Instead, we record every
// depth-writing triangle draw, match it with the "same" draw from the previous displayed frame
// (same texture/state signature, same vertex count, closest centroid) and use the per-vertex
// screen-space delta as the motion vector. The result is rasterized by the GS device into a
// motion vector + depth buffer that frame generation (XeFG) consumes.
//
// This is a heuristic and needs proper testing per game: VU1 clipping, LOD switches and
// particles change vertex counts and break matching; unmatched geometry gets zero motion.

#pragma once

#include <atomic>

#include "GS/GSVector.h"
#include "GS/GSRegs.h"

#include <vector>

struct GSVertex; // GS/Renderers/Common/GSVertex.h

namespace GSMotionVectors
{
	/// GSConfig.FrameGenDebugView values.
	enum class DebugView : u8
	{
		Off = 0,
		MotionVectors = 1, ///< our XeFG motion vector input
		Depth = 2, ///< our XeFG depth input
		MotionSource = 3, ///< where each pixel's motion comes from (matched / camera / none)
		XeFGTagInterpolated = 4, ///< SDK debug feature: mark generated frames
		XeFGOnlyInterpolated = 5, ///< SDK debug feature: present only generated frames
		XeFGOnlyInterpolatedFailBlack = 6, ///< same, black when interpolation failed
	};

	/// Debug views implemented with XeFG SDK debug features.
	bool IsSDKDebugView(u8 view);

	/// Debug views that replace the presented image with our own inputs.
	bool IsInputDebugView(u8 view);

	/// Coverage values written to the motion vector target's B channel (also used by the debug views).
	static constexpr float COVERAGE_MATCHED = 1.0f; ///< draw matched with the previous frame
	static constexpr float COVERAGE_CAMERA_GEOMETRY = 0.75f; ///< unmatched draw, motion from camera estimate
	static constexpr float COVERAGE_HUD = 0.625f; ///< HUD (2D after the 3D): zero motion, on top
	static constexpr float COVERAGE_UNMATCHED = 0.5f; ///< unmatched draw, no estimate (zero motion)
	static constexpr float COVERAGE_CAMERA_BACKGROUND = 0.25f; ///< no geometry, motion from camera estimate

	/// Vertex consumed by the device motion vector pass, in GS framebuffer pixels: the vertex shader maps it to
	/// the window with Output::gs_to_window, so the CPU only gathers positions (no per-vertex transform).
	/// cur/prev = position in this frame and in the previous one, depth = normalized [0,1], c = coverage.
	struct OutVertex
	{
		GSVector2 cur;
		GSVector2 prev;
		float depth;
		u32 c;
	};
	static_assert(sizeof(OutVertex) == 24);

	/// A run of consecutive triangles sharing the same depth test.
	struct OutBatch
	{
		u32 first_vertex;
		u32 vertex_count;
		bool depth_test; // true = GREATER_EQUAL (PS2 ZTST GEQUAL/GREATER), false = ALWAYS
	};

	/// Camera motion model used for the background and unmatched geometry.
	enum class CameraKind : u8
	{
		None, ///< no estimate
		Homography, ///< rotation only, fitted on far geometry
		Parallax, ///< rotation + translation, using each vertex' Q = 1/w ("3D reprojection")
	};

	/// Matching thresholds.
	struct Tuning
	{
		float match_distance = 192.0f; ///< max centroid travel between frames (GS pixels)
		float vertex_deviation = 96.0f; ///< max vertex motion away from its draw's motion
		float hud_area_fraction = 0.25f; ///< bigger 2D draws after the 3D are post-processing, not HUD
		bool operator==(const Tuning&) const = default;
	};

	struct Output
	{
		std::vector<OutVertex> vertices;
		GSVector4 gs_to_window = GSVector4(1.0f, 1.0f, 0.0f, 0.0f); ///< window = gs * xy + zw (per axis)
		std::vector<OutBatch> batches;
		bool valid = false; ///< false = nothing usable this frame (skip FG inputs)
		bool reset_history = false; ///< scene cut / no previous frame: ask FG not to interpolate
		u32 matched_draws = 0;
		u32 total_draws = 0;

		// Diagnostics (framegen.log).
		u32 source_fbp = 0; ///< FBP whose draws were used
		bool used_fallback = false; ///< displayed FBP had no draws, used the newest buffer instead
		bool same_frame = false; ///< game showed the same frame again (no new draws)
		bool flat_2d = false; ///< no 3D frame for a while (menus, videos): zero motion, XeFG interpolates alone
		u64 frame_serial = 0; ///< increments with every new game frame
		u32 rej_no_key = 0; ///< no previous draw with the same signature
		u32 rej_count = 0; ///< signature found, but vertex count differed
		u32 rej_distance = 0; ///< signature + count found, but centroid too far away
		u32 matched_streamed = 0; ///< draws whose match the recording thread already found
		u32 rej_outlier = 0; ///< matched, but some vertex moved very differently (bad pairing)
		u32 matched_uv = 0; ///< count/outlier rejections recovered by pairing vertices on texture coordinates
		u32 camera_draws = 0; ///< unmatched draws that got motion from the camera estimate
		u32 hud_draws = 0; ///< 2D draws treated as HUD (zero motion)
		u32 frame_vsyncs = 0; ///< vsyncs the displayed frame was rendered over (2 = 25/30 fps game)
		CameraKind camera_kind = CameraKind::None;
		bool camera_valid = false; ///< a camera motion estimate exists for this frame
		u32 camera_samples = 0; ///< far vertex pairs used for the estimate
		u32 camera_inliers = 0;
		float avg_motion_px = 0.0f; ///< mean |mv| over matched vertices (window pixels)
		float camera_ms = 0.0f; ///< worker thread time of the camera estimate
		GSVector4 fb_rect; ///< displayed framebuffer rect (GS pixels)
		GSVector4 fb_window_rect; ///< the same rect in window pixels (for the HUD-less capture)
		float max_motion_px = 0.0f;
		u32 matched_sibling = 0; ///< unmatched draws that repeat a matched draw's vertices (multi-pass materials)
		/// Per-pixel camera motion: camera-estimated vertices carry their inverse depth (rho) instead of a motion,
		/// and the GPU applies the camera model to every pixel (exact for big near triangles, see ps_camera).
		/// cam_model = h00 h01 h02 tau0 | h10 h11 h12 tau1 | h20 h21 h22 tau2, in GS framebuffer pixels.
		bool pixel_camera = false;
		float cam_model[12] = {};
	};

	/// Mapping of the displayed framebuffer to the window, filled in by GSRenderer::Merge/VSync.
	struct DisplayMapping
	{
		u32 fbp; ///< DISPFB.FBP of the displayed circuit
		GSVector4 fb_rect; ///< framebufferRect (GS pixels, relative to FBP base)
		GSVector4 merge_dst; ///< destination rect inside the merged texture (upscaled pixels)
		GSVector2 merge_size; ///< size of the merged texture (m_real_size)
		GSVector4 src_uv; ///< crop rect of the merged texture used for presentation
		GSVector4 draw_rect; ///< destination rect in the window (pixels)
		GSVector2i window_size;
	};

	bool IsEnabled();

	/// False in the light mode: XeFG gets zero motion vectors and no draw is recorded or matched, so frame
	/// generation costs next to nothing on the GS thread (FrameGenMotionVectors = 2, or automatic after a slowdown).
	bool RecordsDraws();

	/// Light mode in use, and whether the automatic mode switched to it.
	bool LightModeActive(bool* automatic = nullptr);

	/// Asynchronous recording: the GS thread only copies the raw vertices and indices of a draw, a recording thread
	/// turns them into positions/depth/texture keys and files them (AddDraw).
	void RecordRaw(const GIFRegTEX0& tex0, const GIFRegTEX0& tex, const GIFRegFRAME& frame, const GIFRegZBUF& zbuf, const GIFRegTEST& test,
		u32 prim, bool tme, bool abe, bool fst, int ofx, int ofy, const ::GSVertex* vertices, u32 vertex_count,
		const u16* indices, u32 index_count);
	/// Recording thread time since the last call (ms), for the [perf] line.
	double TakeRecorderThreadMs();

	/// Called from GSState::FlushPrim for every draw, before it is rendered.
	/// positions: one entry per index (expanded triangle list) as (x, y) GS pixels relative to FRAME.FBP.
	/// depth: normalized [0,1] PS2 depth per index (bigger = closer).
	/// q: Q (1/w) per index for perspective-textured draws, < 0 when unknown.
	/// uv: texture coordinate key per index (NO_UV when untextured), used to pair the vertices of draws whose vertex
	/// count changed between frames. May be null.
	static constexpr u64 NO_UV = ~0ull;
	void AddDraw(const GIFRegTEX0& tex0, const GIFRegFRAME& frame, const GIFRegZBUF& zbuf, const GIFRegTEST& test,
		u32 prim, bool tme, bool abe, const GSVector2* positions, const float* depth, const float* q, u32 count,
		const u64* uv = nullptr);

	/// Called at the start of every vsync: closes the current draw window.
	void OnVSync();

	/// Called at vsync after Merge for frames that are presented. Builds the output for the
	/// frame being displayed. Returns a reference valid until the next call.
	const Output& EndFrame(const DisplayMapping& mapping);

	/// Drops all history (renderer reset, savestate load, etc).
	void Reset();
	void Shutdown();
} // namespace GSMotionVectors

/// Live numbers for the on-screen frame generation overlay. Written and read on the GS thread.
namespace GSFrameGenStats
{
	struct Stats
	{
		// Motion vectors (GSMotionVectors::EndFrame).
		u32 total_draws = 0;
		u32 matched_draws = 0;
		u32 camera_draws = 0;
		u32 hud_draws = 0;
		u32 frame_vsyncs = 0;
		float avg_motion_px = 0.0f;
		bool camera_valid = false;
		GSMotionVectors::CameraKind camera_kind = GSMotionVectors::CameraKind::None;
		float camera_angle_deg = 0.0f; ///< camera rotation between the last two frames
		double build_ms = 0.0;
		u32 camera_inliers = 0;
		u32 camera_samples = 0;
		bool reset_history = false;
	};
	Stats& Get();
} // namespace GSFrameGenStats

// Keep verbose tracing compiled out in production builds.
namespace GSFrameGenLog
{
	inline void Write(const char*, ...) {}
	inline bool IsVerboseFrame(u64) { return false; }
} // namespace GSFrameGenLog
