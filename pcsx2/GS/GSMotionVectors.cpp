// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "GS/GSMotionVectors.h"
#include "GS/GS.h"
#include "GS/Renderers/Common/GSDevice.h"
#include "Config.h"
#include "MTGS.h"
#include "Host.h"
#include "PerformanceMetrics.h"
#include "GS/Renderers/Common/GSVertex.h"
#include "fmt/format.h"

#include "common/Console.h"
#include "common/FileSystem.h"
#include "common/Path.h"
#include "common/Timer.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <limits>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#ifdef _WIN32
#include <share.h>
#endif
#include <cstring>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <string>
#include <unordered_map>

namespace GSMotionVectors
{
	namespace
	{
		struct Draw
		{
			u64 key;
			u32 fbp;
			u32 first; // offset into Frame::positions/depth/q
			u32 count; // number of vertices (multiple of 3; sprites are expanded to two triangles)
			bool depth_test;
			bool is3d; // depth-writing triangles: matched and rasterized into the motion vectors
			GSVector2 centroid;
			GSVector4 bbox; // min x, min y, max x, max y (GS pixels)
			float q_mid = -1.0f, z_mid = 0.0f; // Q and depth of the middle vertex, for PredictPrev
			bool on_top = false; // depth tested at the nearest depth, no Z write: HUD
			// Speculative match, found by the recording thread against the frame on screen (serial) when the draw
			// came in. EndFrame uses it when that frame is still the one it matches against.
			u64 spec_serial = 0;
			u32 spec_idx = 0;
			float spec_dist = 0.0f;
			u8 spec_flags = 0; // 1 = match, 2 = any signature, 4 = any vertex count
			u32 spec_uv_first = 0; // Frame::spec_uv entries (texture coordinate pairings, same serial)
			u8 spec_uv_n = 0;
		};

		/// A texture coordinate pairing of a draw with one previous draw, found ahead by the recording thread. Only
		/// the agreement with the neighbours' motion is left to check (it needs the final matches).
		struct SpecUV
		{
			u32 cand;
			bool ok;
			GSVector2 median;
			u32 out_first; // Frame::spec_uv_pos
		};

		/// A draw that copies another framebuffer into this one.
		struct Copy
		{
			u32 src_fbp;
			bool opaque;
			u32 src3d; // 3D draws in the source when it was copied
			GSVector4 dst, src; // GS pixels of each buffer
		};

		struct Frame
		{
			std::vector<Copy> copies;
			GSVector4 to_display = GSVector4(1.0f, 1.0f, 0.0f, 0.0f); // scale and offset from these pixels to the displayed buffer's
			std::vector<Draw> draws;
			std::vector<GSVector2> positions;
			std::vector<float> depth;
			std::vector<float> q; // 1/w per vertex, < 0 when unknown
			std::vector<u64> uv; // texture coordinate key per vertex (NO_UV = none)
			std::vector<SpecUV> spec_uv;
			std::vector<GSVector2> spec_uv_pos;
			// Streaming matcher state: previous draws taken so far, against the frame with this serial, and how many
			// 3D draws have their greedy result. All of them, with EndFrame's previous frame: EndFrame takes them as is.
			std::vector<bool> spec_used;
			u64 spec_used_serial = 0;
			u32 spec_draws = 0;
			u64 serial = 0;
			u32 num3d = 0;
			u32 windows = 0; // vsync windows the draws were recorded over

			void Clear()
			{
				copies.clear();
				to_display = GSVector4(1.0f, 1.0f, 0.0f, 0.0f);
				draws.clear();
				positions.clear();
				depth.clear();
				q.clear();
				uv.clear();
				spec_uv.clear();
				spec_uv_pos.clear();
				spec_used_serial = 0;
				spec_draws = 0;
				serial = 0;
				num3d = 0;
				windows = 0;
			}

			void Append(const Frame& src, const Draw& d)
			{
				Draw nd = d;
				nd.first = static_cast<u32>(positions.size());
				nd.spec_uv_n = 0; // the pairings stay in src
				// Two frames' greedy results don't add up: EndFrame matches it again. 2D draws (the copy to the display
				// buffer, the HUD) are not matched, so they leave the streamed results alone.
				if (d.is3d)
					spec_used_serial = 0;
				positions.insert(positions.end(), src.positions.begin() + d.first, src.positions.begin() + d.first + d.count);
				depth.insert(depth.end(), src.depth.begin() + d.first, src.depth.begin() + d.first + d.count);
				q.insert(q.end(), src.q.begin() + d.first, src.q.begin() + d.first + d.count);
				uv.insert(uv.end(), src.uv.begin() + d.first, src.uv.begin() + d.first + d.count);
				draws.push_back(nd);
				num3d += d.is3d ? 1 : 0;
			}
		};

		// Framebuffers drawn to in the vsync window being recorded (to count windows per frame).
		std::vector<u32> s_window_fbps;
		u32 s_cached_fbp = 0xFFFFFFFFu;
		void* s_cached_frame = nullptr; // Frame* into s_building (node-based map: pointers are stable)
		// Draws accumulated per framebuffer (FRAME.FBP) since that buffer was last displayed. Games
		// running at 25/30 fps spread one frame over several vsyncs, so a frame is only complete
		// once its buffer is displayed.
		std::unordered_map<u32, Frame> s_building;
		// Games that draw the 3D off-screen: what the buffer held when it was copied to a displayed buffer, by that displayed
		// buffer. The copy often comes after the vsync and before the next frame's 3D, so the buffer's contents at the vsync
		// where the copy is seen already belong to the next frame: motion and depth were one frame ahead of the picture.
		struct Sealed
		{
			Frame frame;
			u32 src_fbp = 0xFFFFFFFFu;
			u64 window = 0; // s_frame_count when it was sealed
		};
		std::unordered_map<u32, Sealed> s_sealed;
		u32 s_seal_age = 0xFFFFFFFFu; // TakeNewFrame fallbacks since the last sealed frame
		float s_shown_area = 0.0f; // displayed rectangle (GS pixels)
		std::array<u32, 4> s_shown_fbps = {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu}; // displayed recently
		u64 s_frame_count = 0; // EndFrame calls, for the log and to age things
		std::array<u64, 4> s_shown_when = {}; // s_frame_count when they were last displayed

		/// A buffer the game flips to (double buffering): what is drawn into it is seen when it is displayed itself.
		bool IsFlipped(u32 fbp)
		{
			for (size_t i = 0; i < s_shown_fbps.size(); i++)
			{
				if (s_shown_fbps[i] == fbp && fbp != 0xFFFFFFFFu && s_frame_count - s_shown_when[i] <= 8)
					return true;
			}
			return false;
		}
		// The frame currently on screen, and the one before it (for matching).
		Frame s_current;
		bool s_has_current = false;
		Frame s_previous;
		bool s_has_previous = false;
		Frame s_incoming; // scratch, keeps its capacity
		u64 s_serial = 0;
		u32 s_direct_age = 0xFFFFFFFFu; // EndFrame calls since the displayed buffer itself had 3D draws
		u32 s_presents_since_new = 0; // EndFrame calls showing the same frame
		u32 s_vsyncs_since_new = 0; // vsyncs since the last new frame (game frame period)
		u32 s_frame_period = 0;

		Output s_output;
		thread_local bool t_speculate = false; // the recording thread matches draws as they come in (Speculate)

		// Max centroid travel (GS pixels) between frames for two draws to be considered the same.
		// Needs proper testing: too small loses fast motion, too big mismatches repeated geometry.
		// (Default; GSMotionVectors::Tuning::match_distance.)
		// Max difference (GS pixels) between one vertex's motion and the draw's centroid motion.
		// Larger means the vertices of the two draws don't correspond (VU1 clipping reorders them,
		// or two different objects share a signature). Needs proper testing for big rotating objects.
		// (Default; Tuning::vertex_deviation.)
		// HUD: 2D draws after the last 3D draw of the frame, smaller than this fraction of the frame
		// (bigger ones are usually full-screen post-processing passes).
		// (Default; Tuning::hud_area_fraction.)
		constexpr Tuning s_tuning;
		constexpr size_t MAX_BUILDING_VERTICES = 4u << 20;
		constexpr u32 MAX_BUILDING_WINDOWS = 120; // vsyncs: two seconds without being displayed

		u64 MakeKey(const GIFRegTEX0& tex0, const GIFRegFRAME& frame, const GIFRegZBUF& zbuf, u32 prim, bool tme, bool abe)
		{
			// Ignore CLD (bits 61-63), it changes without affecting what is drawn.
			// FRAME.FBP and ZBUF.ZBP are deliberately NOT part of the key: double-buffered games
			// (NFSU among them) alternate the render target every frame, so including them made
			// every draw unmatched. Draws are already split per framebuffer before matching.
			(void)frame;
			u64 h = tme ? (tex0.U64 & 0x1FFFFFFFFFFFFFFFull) : 0;
			h ^= static_cast<u64>(zbuf.PSM) * 0xC2B2AE3D27D4EB4Full;
			h ^= (static_cast<u64>(prim) | (static_cast<u64>(tme) << 3) | (static_cast<u64>(abe) << 4)) * 0x165667B19E3779F9ull;
			return h;
		}
		// Pairs the vertices of two draws of the same object whose vertex lists differ (VU1 clipping and LOD add,
		// drop or reorder vertices) through their texture coordinates. Only keys that are unique in both draws give
		// a pair (tiled textures repeat them). The pairs must agree on one translation (median, within max_dev) and
		// that translation must agree with 'ref', the motion of the neighbouring fully matched draws: repeated
		// objects (road pieces with the same texture and coordinates) pair up perfectly with the wrong copy.
		// Vertices without a pair move by the translation. out: previous position of every vertex of 'd'.
		// Runs on worker threads. Needs proper testing: scrolling textures change their keys, so they stay unmatched.
		struct UVSlot
		{
			u64 key;
			u32 index; // first vertex with the key (index into its frame)
			s32 pair; // previous vertex paired with it (current draw), -1 none, -2 key at two positions
		};
		struct UVTable
		{
			std::vector<UVSlot> slots;
			u32 mask = 0;
			u32 unique = 0;

			static u32 Hash(u64 k) { return static_cast<u32>((k * 0x9E3779B97F4A7C15ull) >> 32); }

			void Build(const Frame& f, const Draw& dr)
			{
				u32 size = 16;
				while (size < dr.count * 2)
					size <<= 1;
				mask = size - 1;
				slots.assign(size, UVSlot{NO_UV, 0, -1});
				unique = 0;
				for (u32 i = 0; i < dr.count; i++)
				{
					const u64 k = f.uv[dr.first + i];
					if (k == NO_UV)
						continue;
					for (u32 h = Hash(k) & mask;; h = (h + 1) & mask)
					{
						UVSlot& sl = slots[h];
						if (sl.key == NO_UV)
						{
							sl = {k, dr.first + i, -1};
							unique++;
							break;
						}
						if (sl.key == k)
						{
							// Triangle lists repeat shared vertices: the same key at the same position is one vertex.
							const GSVector2& a = f.positions[sl.index];
							const GSVector2& o = f.positions[dr.first + i];
							if (sl.pair != -2 && (std::abs(o.x - a.x) > 0.25f || std::abs(o.y - a.y) > 0.25f))
							{
								sl.pair = -2;
								unique--;
							}
							break;
						}
					}
				}
			}

			UVSlot* Find(u64 k)
			{
				for (u32 h = Hash(k) & mask;; h = (h + 1) & mask)
				{
					UVSlot& sl = slots[h];
					if (sl.key == k)
						return &sl;
					if (sl.key == NO_UV)
						return nullptr;
				}
			}
		};

		/// Agreement with the neighbours: within 6 px or 35% of their motion.
		bool AgreesWithRef(const GSVector2& median, const GSVector2& ref)
		{
			const float ex = median.x - ref.x, ey = median.y - ref.y;
			const float tol = std::max(6.0f, 0.35f * std::sqrt(ref.x * ref.x + ref.y * ref.y));
			return ex * ex + ey * ey <= tol * tol;
		}

		/// PairByUV without the neighbour check (median: the draw's median motion, for AgreesWithRef).
		bool PairByUVCore(const Frame& cur, const Draw& d, const Frame& prev, const Draw& p, float max_dev,
			GSVector2* median, std::vector<GSVector2>& out);

		bool PairByUV(const Frame& cur, const Draw& d, const Frame& prev, const Draw& p, float max_dev, const GSVector2& ref,
			std::vector<GSVector2>& out)
		{
			GSVector2 median;
			return PairByUVCore(cur, d, prev, p, max_dev, &median, out) && AgreesWithRef(median, ref);
		}

		bool PairByUVCore(const Frame& cur, const Draw& d, const Frame& prev, const Draw& p, float max_dev,
			GSVector2* median, std::vector<GSVector2>& out)
		{
			thread_local UVTable s_tc, s_tp;
			thread_local std::vector<u32> s_paired; // slots of s_tc with a pair
			thread_local std::vector<float> s_dx, s_dy, s_tmp;
			s_tp.Build(prev, p);
			if (s_tp.unique < 3)
				return false;
			s_tc.Build(cur, d);
			if (s_tc.unique < 3)
				return false;

			s_paired.clear();
			s_dx.clear();
			s_dy.clear();
			for (u32 h = 0; h <= s_tc.mask; h++)
			{
				UVSlot& sl = s_tc.slots[h];
				if (sl.key == NO_UV || sl.pair == -2)
					continue;
				const UVSlot* o = s_tp.Find(sl.key);
				if (!o || o->pair == -2)
					continue;
				sl.pair = static_cast<s32>(o->index);
				s_paired.push_back(h);
				const GSVector2& c = cur.positions[sl.index];
				const GSVector2& q = prev.positions[o->index];
				s_dx.push_back(q.x - c.x);
				s_dy.push_back(q.y - c.y);
			}
			const size_t pairs = s_paired.size();
			if (pairs < 3 || pairs * 2 < s_tc.unique)
				return false;

			s_tmp = s_dx;
			std::nth_element(s_tmp.begin(), s_tmp.begin() + pairs / 2, s_tmp.end());
			const float mdx = s_tmp[pairs / 2];
			s_tmp = s_dy;
			std::nth_element(s_tmp.begin(), s_tmp.begin() + pairs / 2, s_tmp.end());
			const float mdy = s_tmp[pairs / 2];

			*median = GSVector2(mdx, mdy);

			// Pairs moving unlike the median lose their pair (they move by the translation).
			const float dev2 = max_dev * max_dev;
			size_t inliers = 0;
			for (size_t k = 0; k < pairs; k++)
			{
				const float ex = s_dx[k] - mdx, ey = s_dy[k] - mdy;
				if (ex * ex + ey * ey <= dev2)
					inliers++;
				else
					s_tc.slots[s_paired[k]].pair = -1;
			}
			if (inliers < 3 || inliers * 4 < pairs * 3)
				return false;

			out.resize(d.count);
			for (u32 i = 0; i < d.count; i++)
			{
				const GSVector2& c = cur.positions[d.first + i];
				const u64 k = cur.uv[d.first + i];
				const UVSlot* sl = (k != NO_UV) ? s_tc.Find(k) : nullptr;
				out[i] = (sl && sl->pair >= 0) ? prev.positions[sl->pair] : GSVector2(c.x + mdx, c.y + mdy);
			}
			return true;
		}
	} // namespace

	bool IsEnabled()
	{
		// Frame generation off means nothing runs: a leftover debug view must not keep the motion vectors (and
		// their GS thread cost) alive.
		return GSConfig.FrameGeneration && g_gs_device && g_gs_device->IsXeFGActive();
	}

	namespace
	{
		// Automatic motion vectors: the game geometry while the GS thread keeps up. Recording and matching every
		// draw costs GS thread time in proportion to the vertices drawn (heavy NFSU scenes: 120k per frame, about a
		// third of the thread), so once the emulation slows down with a saturated GS thread the light mode takes
		// over. It goes back after a while at full speed with the GS thread well below the load that counts as slow (the
		// geometry adds its own cost). If that was too early, the next wait is twice as long, so a scene on the border
		// does not switch back and forth all the time.
		// Needs proper testing: how well XeFG interpolates on its own, without the game's motion.
		bool s_auto_light = false;
		float s_slow_seconds = 0.0f;
		// Geometry mode under load: no pairing by texture coordinates (the most expensive part of the matching for the
		// GS thread, about 4% of the draws, which take the camera's motion instead) while the GS thread can't keep up
		std::atomic<bool> s_lean{false};
		u32 s_lean_left = 0;
		u64 s_auto_since = 0, s_auto_last = 0;
		constexpr double AUTO_GRACE_SECONDS = 3.0; // boot / state load / shader compilation
		// A single hitch does not count. A good second only takes back a quarter: scenes that are heavy every other
		// second never added up to three in a row and ran at 60-100% speed for good.
		constexpr float AUTO_SLOW_SECONDS = 3.0f;

		constexpr float AUTO_BACK_GS_USAGE = 60.0f; // light mode load that leaves room for the geometry
		constexpr float AUTO_BACK_SECONDS = 8.0f, AUTO_BACK_SECONDS_MAX = 64.0f;
		constexpr double AUTO_TOO_EARLY_SECONDS = 30.0; // overloaded again this soon after going back: wait longer
		float s_calm_seconds = 0.0f, s_back_seconds = AUTO_BACK_SECONDS;
		u64 s_auto_back = 0; // when it last went back to the geometry

		bool LiteMode()
		{
			return GSConfig.FrameGenMotionVectors == 2 || (GSConfig.FrameGenMotionVectors == 0 && s_auto_light);
		}

		void ResetAutoMode()
		{
			s_auto_light = false;
			s_slow_seconds = 0.0f;
			s_calm_seconds = 0.0f;
			s_back_seconds = AUTO_BACK_SECONDS;
			s_auto_back = 0;
			s_lean = false;
			s_lean_left = 0;
			s_auto_since = s_auto_last = Common::Timer::GetCurrentValue();
		}

		void UpdateAutoMode()
		{
			static u8 s_last_mode = 0xFF;
			if (GSConfig.FrameGenMotionVectors != s_last_mode)
			{
				s_last_mode = GSConfig.FrameGenMotionVectors;
				ResetAutoMode();
			}
			if (GSConfig.FrameGenMotionVectors == 2)
				return;
			const u64 now = Common::Timer::GetCurrentValue();
			if (Common::Timer::ConvertValueToSeconds(now - s_auto_last) < 1.0)
				return;
			s_auto_last = now;
			if (Common::Timer::ConvertValueToSeconds(now - s_auto_since) < AUTO_GRACE_SECONDS)
				return;
			const float speed = PerformanceMetrics::GetSpeed();
			const float gs = PerformanceMetrics::GetGSThreadUsage();
			if (s_auto_light)
			{
				// One bad second starts the wait again. Needs proper testing in games with very uneven load.
				s_calm_seconds = (speed >= 98.0f && gs < AUTO_BACK_GS_USAGE) ? s_calm_seconds + 1.0f : 0.0f;
				if (s_calm_seconds < s_back_seconds)
					return;
				GSFrameGenLog::Write("[mv] automatic motion vectors: speed %.1f%% with the GS thread at %.0f%% for %.0f s, back to the game geometry",
					speed, gs, s_calm_seconds);
				s_auto_light = false;
				s_slow_seconds = 0.0f;
				s_auto_back = now;
				Host::AddKeyedOSDMessage("FrameGenMotionVectors",
					TRANSLATE_STR("GS", "XeSS frame generation: back to the game geometry."), Host::OSD_INFO_DURATION);
				return;
			}
			const bool slow = speed > 5.0f && speed < 98.0f && gs > 70.0f;
			const bool was_lean = s_lean;
			if (slow)
				s_lean_left = 10;
			else if (s_lean_left > 0)
				s_lean_left--;
			s_lean = s_lean_left > 0;
			if (s_lean != was_lean)
				GSFrameGenLog::Write("[mv] GS thread %.0f%% at %.1f%% speed: texture coordinate pairing %s", gs, speed, s_lean ? "off" : "on");
			s_slow_seconds = slow ? s_slow_seconds + 1.0f : std::max(0.0f, s_slow_seconds - 0.25f);
			if (GSConfig.FrameGenMotionVectors != 0 || s_slow_seconds < AUTO_SLOW_SECONDS)
				return;
			s_auto_light = true;
			s_calm_seconds = 0.0f;
			const bool early = s_auto_back != 0 && Common::Timer::ConvertValueToSeconds(now - s_auto_back) < AUTO_TOO_EARLY_SECONDS;
			s_back_seconds = early ? std::min(s_back_seconds * 2.0f, AUTO_BACK_SECONDS_MAX) : AUTO_BACK_SECONDS;
			GSFrameGenLog::Write("[mv] automatic motion vectors: speed %.1f%% with the GS thread at %.0f%% (%.2f slow seconds), light mode, back after %.0f calm seconds",
				speed, gs, s_slow_seconds, s_back_seconds);
			Host::AddKeyedOSDMessage("FrameGenMotionVectors",
				TRANSLATE_STR("GS", "XeSS frame generation: light mode (the emulator could not keep full speed)."),
				Host::OSD_INFO_DURATION);
		}
	} // namespace

	// Only the GS thread touches the recording gate. Resume at a field boundary.
	static bool s_recording = false;

	bool RecordsDraws()
	{
		return s_recording && IsEnabled() && !LiteMode();
	}

	bool LightModeActive(bool* automatic)
	{
		if (automatic)
			*automatic = GSConfig.FrameGenMotionVectors == 0 && s_auto_light;
		return LiteMode();
	}

	// ---- Asynchronous recording ----
	// The GS thread appends each draw (registers, raw GSVertex array, indices) to an arena and hands full arenas to
	// one recording thread, which converts and files them in order (vsyncs travel through the same stream, they
	// close the recording window). Everything AddDraw touches belongs to that thread while it runs: EndFrame and
	// Reset wait for it to go idle first. Needs proper testing for games with very many small draws.
	namespace
	{
		struct RawDraw
		{
			GIFRegTEX0 tex0; // matching key: made from the contents when they are known
			GIFRegTEX0 tex;
			GIFRegFRAME frame;
			GIFRegZBUF zbuf;
			GIFRegTEST test;
			u32 prim;
			s32 ofx, ofy;
			u32 vfirst, vcount; // into Arena::vertices
			u32 ifirst, icount; // into Arena::indices
			bool tme, abe, fst;
			bool vsync; // marker: close the recording window (no draw)
			bool respec = false; // marker: the frame on screen changed, match the frames being built again
		};
		struct Arena
		{
			std::vector<RawDraw> draws;
			std::vector<GSVertex> vertices;
			std::vector<u16> indices;
			void Clear()
			{
				draws.clear();
				vertices.clear();
				indices.clear();
			}
		};
		struct Recorder
		{
			std::mutex mutex;
			std::condition_variable work_cv, idle_cv;
			std::deque<std::unique_ptr<Arena>> queue, pool;
			std::unique_ptr<Arena> current;
			bool busy = false;
			bool started = false;
			bool stop = false;
			std::thread thread;
			std::atomic<u64> worker_ticks{0}; // conversion time on the recording thread (log)
		};

		Recorder& R()
		{
			static Recorder r;
			return r;
		}
		constexpr size_t ARENA_SUBMIT_VERTICES = 8192; // small arenas: little left to convert when EndFrame waits

		/// The frame in src is what dst shows from now on: set it aside, whatever is drawn into src later is the next one.
		/// Needs proper testing with games that compose the picture from several buffers.
		void SealFrame(Frame& src, u32 src_fbp, const Frame& dst, u32 dst_fbp)
		{
			if (src.num3d == 0 || dst.num3d > 0 || s_direct_age < 8 || s_shown_area <= 0.0f || IsFlipped(src_fbp) ||
				std::find(s_shown_fbps.begin(), s_shown_fbps.end(), dst_fbp) == s_shown_fbps.end())
				return;
			Sealed& s = s_sealed[dst_fbp];
			if (s.frame.num3d > 0 && s.window == s_frame_count)
			{
				// About as much 3D again is a whole new frame (games that don't wait for the vsync): that one is shown.
				if (s.src_fbp == src_fbp && src.num3d * 2 < s.frame.num3d)
				{
					// More was drawn after the first copy of this frame, and copied again.
					for (const Draw& d : src.draws)
						s.frame.Append(src, d);
					src.Clear();
					return;
				}
				if (s.src_fbp != src_fbp && src.num3d <= s.frame.num3d)
				{
					src.Clear(); // shown too, but the other one is the scene
					return;
				}
			}
			std::swap(s.frame, src);
			src.Clear();
			s.src_fbp = src_fbp;
			s.window = s_frame_count;
		}

		/// A frame of this buffer waits to be shown: the one being drawn can't be matched with it yet.
		bool WaitsForSealed(u32 fbp)
		{
			for (const auto& [dst, s] : s_sealed)
			{
				if (s.src_fbp == fbp && s.frame.num3d > 0)
					return true;
			}
			return false;
		}

		/// Remembers draws that copy another recorded buffer: the copy can stretch it (a 448 line scene shown on 512 lines).
		/// The copy may come before the 3D of the next frame, so the source can be empty here.
		void NoteCopy(const RawDraw& rd, const GSVertex* vtx, const u16* idx)
		{
			const u32 src_fbp = rd.tex.TBP0 >> 5;
			if (!rd.tme || rd.icount < 2 || (rd.tex.TBP0 & 31) != 0 || src_fbp == rd.frame.FBP)
				return;
			const auto it_src = s_building.find(src_fbp);
			const auto it_dst = s_building.find(rd.frame.FBP);
			if (it_src == s_building.end() || it_dst == s_building.end() || it_dst->second.copies.size() >= 256)
				return;
			GSVector4 dst(1e30f, 1e30f, -1e30f, -1e30f), src = dst;
			GSVector2 p0(0.0f, 0.0f), t0(0.0f, 0.0f);
			float flip = 0.0f;
			for (u32 i = 0; i < rd.icount; i++)
			{
				const GSVertex& v = vtx[idx[i]];
				const GSVector2 p((static_cast<float>(v.XYZ.X) - static_cast<float>(rd.ofx)) / 16.0f,
					(static_cast<float>(v.XYZ.Y) - static_cast<float>(rd.ofy)) / 16.0f);
				GSVector2 t(static_cast<float>(v.U) / 16.0f, static_cast<float>(v.V) / 16.0f);
				if (!rd.fst)
				{
					// A sprite takes the Q of its second vertex for both.
					const float q = (rd.prim == GS_SPRITE) ? vtx[idx[i | 1]].RGBAQ.Q : v.RGBAQ.Q;
					if (!(q > 0.0f) || !(q < std::numeric_limits<float>::infinity()))
						return;
					t = GSVector2(v.ST.S / q * static_cast<float>(1u << rd.tex.TW), v.ST.T / q * static_cast<float>(1u << rd.tex.TH));
				}
				dst = GSVector4(std::min(dst.x, p.x), std::min(dst.y, p.y), std::max(dst.z, p.x), std::max(dst.w, p.y));
				src = GSVector4(std::min(src.x, t.x), std::min(src.y, t.y), std::max(src.z, t.x), std::max(src.w, t.y));
				if (i == 0)
				{
					p0 = p;
					t0 = t;
				}
				else
				{
					flip = std::min({flip, (p.x - p0.x) * (t.x - t0.x), (p.y - p0.y) * (t.y - t0.y)});
				}
			}
			// Mirrored copies and anything that isn't a plain rectangle are left alone.
			if (flip < -1.0f || !(dst.z - dst.x >= 1.0f) || !(dst.w - dst.y >= 1.0f) || !(src.z - src.x >= 1.0f) || !(src.w - src.y >= 1.0f))
				return;
			it_dst->second.copies.push_back({src_fbp, !rd.abe, it_src->second.num3d, dst, src});
			if ((dst.z - dst.x) * (dst.w - dst.y) >= s_shown_area * 0.5f)
				SealFrame(it_src->second, src_fbp, it_dst->second, rd.frame.FBP);
		}

		void ConvertDraw(const RawDraw& rd, const GSVertex* vtx, const u16* idx)
		{
			thread_local std::vector<GSVector2> s_positions;
			thread_local std::vector<float> s_depth, s_q;
			thread_local std::vector<u64> s_uv;
			const u32 count = rd.icount;
			s_positions.resize(count);
			s_depth.resize(count);
			s_q.resize(count);
			s_uv.resize(count);
			const bool has_q = rd.tme && !rd.fst;
			const float ofx = static_cast<float>(rd.ofx), ofy = static_cast<float>(rd.ofy);
			const u32 zfmt = rd.zbuf.PSM & 0xF;
			const float inv_zmax = (zfmt == 0) ? (1.0f / 4294967295.0f) : (zfmt == 1) ? (1.0f / 16777215.0f) :
			                                                                            (1.0f / 65535.0f);
			const bool tri = (rd.prim == GS_TRIANGLELIST || rd.prim == GS_TRIANGLESTRIP || rd.prim == GS_TRIANGLEFAN);
			const bool want_uv = tri && !rd.zbuf.ZMSK && rd.tme;
			const bool stq = want_uv && !rd.fst;
			for (u32 i = 0; i < count; i++)
			{
				const GSVertex& v = vtx[idx[i]];
				s_positions[i] = GSVector2((static_cast<float>(v.XYZ.X) - ofx) * (1.0f / 16.0f),
					(static_cast<float>(v.XYZ.Y) - ofy) * (1.0f / 16.0f));
				s_depth[i] = static_cast<float>(v.XYZ.Z) * inv_zmax;
				const float q = v.RGBAQ.Q;
				const bool q_ok = q > 0.0f && q < std::numeric_limits<float>::infinity();
				s_q[i] = (has_q && q_ok) ? q : -1.0f;
				u64 key = NO_UV;
				if (stq)
				{
					if (q_ok)
					{
						const float inv_q = 8192.0f / q;
						const float su = v.ST.S * inv_q, tv = v.ST.T * inv_q;
						if (std::abs(su) < 1.0e9f && std::abs(tv) < 1.0e9f)
							key = (static_cast<u64>(static_cast<u32>(static_cast<s32>(std::lrintf(su)))) << 32) |
							      static_cast<u32>(static_cast<s32>(std::lrintf(tv)));
					}
				}
				else if (want_uv)
				{
					key = (static_cast<u64>(v.U) << 32) | v.V;
				}
				s_uv[i] = key;
			}
			AddDraw(rd.tex0, rd.frame, rd.zbuf, rd.test, rd.prim, rd.tme, rd.abe, s_positions.data(), s_depth.data(), s_q.data(),
				count, s_uv.data());
			NoteCopy(rd, vtx, idx);
		}

		void Respeculate();

		void RecorderThread()
		{
			Recorder& r = R();
			t_speculate = true;
			for (;;)
			{
				std::unique_ptr<Arena> a;
				{
					std::unique_lock lock(r.mutex);
					r.work_cv.wait(lock, [&r]() { return r.stop || !r.queue.empty(); });
					if (r.stop)
						return;
					a = std::move(r.queue.front());
					r.queue.pop_front();
					r.busy = true;
				}
				const u64 t0 = Common::Timer::GetCurrentValue();
				for (const RawDraw& rd : a->draws)
				{
					if (rd.respec)
						Respeculate();
					else if (rd.vsync)
						s_window_fbps.clear();
					else
						ConvertDraw(rd, a->vertices.data() + rd.vfirst, a->indices.data() + rd.ifirst);
				}
				r.worker_ticks.fetch_add(Common::Timer::GetCurrentValue() - t0, std::memory_order_relaxed);
				a->Clear();
				{
					std::lock_guard lock(r.mutex);
					r.pool.push_back(std::move(a));
					r.busy = false;
					if (r.queue.empty())
						r.idle_cv.notify_all();
				}
			}
		}

		Arena& CurrentArena()
		{
			Recorder& r = R();
			if (!r.started)
			{
				r.started = true;
				r.thread = std::thread(RecorderThread);
			}
			if (!r.current)
			{
				std::lock_guard lock(r.mutex);
				if (!r.pool.empty())
				{
					r.current = std::move(r.pool.back());
					r.pool.pop_back();
				}
				else
				{
					r.current = std::make_unique<Arena>();
				}
			}
			return *r.current;
		}

		void SubmitArena()
		{
			Recorder& r = R();
			if (!r.current || r.current->draws.empty())
				return;
			{
				std::lock_guard lock(r.mutex);
				r.queue.push_back(std::move(r.current));
			}
			r.work_cv.notify_one();
		}

		// GS thread: everything recorded so far is filed when this returns.
		void DrainRecorder()
		{
			Recorder& r = R();
			if (!r.started)
				return;
			SubmitArena();
			std::unique_lock lock(r.mutex);
			r.idle_cv.wait(lock, [&r]() { return r.queue.empty() && !r.busy; });
		}

		bool s_respec_pending = false;
	} // namespace

	void RecordRaw(const GIFRegTEX0& tex0, const GIFRegTEX0& tex, const GIFRegFRAME& frame, const GIFRegZBUF& zbuf, const GIFRegTEST& test,
		u32 prim, bool tme, bool abe, bool fst, int ofx, int ofy, const GSVertex* vertices, u32 vertex_count,
		const u16* indices, u32 index_count)
	{
		// Only triangles and sprites are used (AddDraw drops the rest).
		const bool tri = (prim == GS_TRIANGLELIST || prim == GS_TRIANGLESTRIP || prim == GS_TRIANGLEFAN);
		if ((!tri && prim != GS_SPRITE) || index_count == 0)
			return;
		Arena& a = CurrentArena();
		RawDraw rd;
		rd.tex0 = tex0;
		rd.tex = tex;
		rd.frame = frame;
		rd.zbuf = zbuf;
		rd.test = test;
		rd.prim = prim;
		rd.ofx = ofx;
		rd.ofy = ofy;
		rd.tme = tme;
		rd.abe = abe;
		rd.fst = fst;
		rd.vsync = false;
		rd.vfirst = static_cast<u32>(a.vertices.size());
		rd.vcount = vertex_count;
		rd.ifirst = static_cast<u32>(a.indices.size());
		rd.icount = index_count;
		a.vertices.insert(a.vertices.end(), vertices, vertices + vertex_count);
		a.indices.insert(a.indices.end(), indices, indices + index_count);
		a.draws.push_back(rd);
		if (a.vertices.size() >= ARENA_SUBMIT_VERTICES)
			SubmitArena();
	}

	double TakeRecorderThreadMs()
	{
		return Common::Timer::ConvertValueToMilliseconds(R().worker_ticks.exchange(0, std::memory_order_relaxed));
	}

	namespace
	{
		class Workers
		{
		public:
			class Task
			{
			public:
				Task() = default;
				explicit Task(std::shared_ptr<std::atomic<bool>> done)
					: m_done(std::move(done))
				{
				}
				/// Blocks until the task ran; the caller helps with queued work meanwhile.
				void Wait()
				{
					if (m_done)
						Workers::Get().HelpUntil([this]() { return m_done->load(std::memory_order_acquire); });
					m_done.reset();
				}

			private:
				std::shared_ptr<std::atomic<bool>> m_done;
			};

			static inline Workers* s_instance = nullptr;

			static void Shutdown()
			{
				if (!s_instance)
					return;
				{
					std::lock_guard lock(s_instance->m_mutex);
					s_instance->m_stop = true;
				}
				s_instance->m_cv.notify_all();
				for (auto& thread : s_instance->m_threads)
					thread.join();
				delete s_instance;
				s_instance = nullptr;
			}

			static Workers& Get()
			{

				static std::mutex creation_mutex;
				std::lock_guard lock(creation_mutex);
				if (!s_instance)
					s_instance = new Workers();
				return *s_instance;
			}

			u32 Threads() const { return static_cast<u32>(m_threads.size()); }

			Task Async(std::function<void()> fn)
			{
				auto done = std::make_shared<std::atomic<bool>>(false);
				Push([fn = std::move(fn), done]() {
					fn();
					done->store(true, std::memory_order_release);
				});
				return Task(done);
			}

			/// Runs fn(0..count-1) on the workers and the calling thread, returns when all are done.
			void ParallelFor(size_t count, const std::function<void(size_t)>& fn)
			{
				if (count <= 1 || m_threads.empty())
				{
					for (size_t i = 0; i < count; i++)
						fn(i);
					return;
				}
				auto remaining = std::make_shared<std::atomic<size_t>>(count);
				for (size_t i = 1; i < count; i++)
				{
					Push([&fn, i, remaining]() {
						fn(i);
						remaining->fetch_sub(1, std::memory_order_acq_rel);
					});
				}
				fn(0);
				remaining->fetch_sub(1, std::memory_order_acq_rel);
				HelpUntil([&remaining]() { return remaining->load(std::memory_order_acquire) == 0; });
			}

			template <typename Pred>
			void HelpUntil(const Pred& done)
			{
				while (!done())
				{
					std::function<void()> job;
					{
						std::lock_guard lock(m_mutex);
						if (!m_queue.empty())
						{
							job = std::move(m_queue.front());
							m_queue.pop_front();
						}
					}
					if (job)
						job();
					else
						std::this_thread::yield();
				}
			}

		private:
			Workers()
			{
				// Leave cores for the EE, VU and GS threads. Needs proper testing on CPUs with few cores.
				const u32 hw = std::max(1u, std::thread::hardware_concurrency());
				const u32 n = std::clamp<u32>(hw > 4 ? hw - 4 : 1, 1, 8);
				for (u32 i = 0; i < n; i++)
					m_threads.emplace_back([this]() { Run(); });
			}

			void Push(std::function<void()> job)
			{
				{
					std::lock_guard lock(m_mutex);
					m_queue.push_back(std::move(job));
				}
				m_cv.notify_one();
			}

			void Run()
			{
				for (;;)
				{
					std::function<void()> job;
					{
						std::unique_lock lock(m_mutex);
						m_cv.wait(lock, [this]() { return m_stop || !m_queue.empty(); });
						if (m_stop && m_queue.empty())
							return;
						job = std::move(m_queue.front());
						m_queue.pop_front();
					}
					job();
				}
			}

			bool m_stop = false;
			std::vector<std::thread> m_threads;
			std::mutex m_mutex;
			std::condition_variable m_cv;
			std::deque<std::function<void()>> m_queue;
		};
	} // namespace

	namespace
	{
		using PrevByKey = std::unordered_multimap<u64, u32>;

		/// 3D draws of a frame by signature.
		void BuildPrevIndex(const Frame& prev, PrevByKey& out)
		{
			out.clear();
			out.reserve(prev.draws.size());
			for (u32 i = 0; i < prev.draws.size(); i++)
			{
				if (prev.draws[i].is3d)
					out.emplace(prev.draws[i].key, i);
			}
		}

		// Where the last frame's camera motion says a draw was. In a fast turn the nearest candidate at the same place on
		// screen is often another instance (fence posts, trees); in a steady turn this points at the right one. Objects
		// that move with the camera (the player) don't follow it, so a candidate scores by the better of both distances.
		// The recording thread reads it while EndFrame stores the next one: slots, never written while current.
		struct Prediction
		{
			double h[9], tau[3];
			float q_ref = 0.0f;
			float depth_ref = 0.0f; // rho from depth when > 0
			bool parallax = false;
			bool valid = false;
		};
		std::array<Prediction, 4> s_predictions;
		std::atomic<u32> s_prediction{0};

		GSVector2 PredictPrev(const Prediction& m, const Draw& d, const GSVector2& p)
		{
			if (!m.valid)
				return p;
			double rho = 0.0;
			if (m.parallax)
			{
				if (m.depth_ref > 0.0f)
					rho = d.z_mid / m.depth_ref;
				else if (d.q_mid > 0.0f && m.q_ref > 0.0f)
					rho = d.q_mid / m.q_ref;
			}
			const double w = m.h[6] * p.x + m.h[7] * p.y + m.h[8] + rho * m.tau[2];
			if (!(w > 1e-6))
				return p;
			return GSVector2(static_cast<float>((m.h[0] * p.x + m.h[1] * p.y + m.h[2] + rho * m.tau[0]) / w),
				static_cast<float>((m.h[3] * p.x + m.h[4] * p.y + m.h[5] + rho * m.tau[1]) / w));
		}

		/// Squared travel of a candidate: from the same place on screen or from the predicted one, whichever is closer.
		float Travel2(const GSVector2& prev, const GSVector2& cur, const GSVector2& predicted)
		{
			const float ax = prev.x - cur.x, ay = prev.y - cur.y;
			const float bx = prev.x - predicted.x, by = prev.y - predicted.y;
			return std::min(ax * ax + ay * ay, bx * bx + by * by);
		}

		struct MatchTry
		{
			const Draw* match = nullptr;
			u32 idx = 0;
			bool any_key = false, any_count = false;
			float best_dist = 0.0f;
		};

		/// The closest previous draw with the same signature and vertex count, if its vertices move consistently.
		/// used: skip previous draws already taken (the greedy pass in draw order), or null.
		MatchTry TryMatch(const Frame& cur, const Draw& d, const Frame& prev, const PrevByKey& by_key, const std::vector<bool>* used)
		{
			const float max_d2 = s_tuning.match_distance * s_tuning.match_distance;
			const float dev2 = s_tuning.vertex_deviation * s_tuning.vertex_deviation;
			MatchTry t;
			t.best_dist = max_d2;
			const GSVector2 predicted = PredictPrev(s_predictions[s_prediction.load(std::memory_order_acquire)], d, d.centroid);
			const auto [begin, end] = by_key.equal_range(d.key);
			for (auto it = begin; it != end; ++it)
			{
				t.any_key = true;
				const Draw& p = prev.draws[it->second];
				if ((used && (*used)[it->second]) || p.count != d.count)
					continue;
				t.any_count = true;
				const float dist = Travel2(p.centroid, d.centroid, predicted);
				if (dist < t.best_dist)
				{
					t.best_dist = dist;
					t.idx = it->second;
					t.match = &p;
				}
			}
			if (t.match)
			{
				// Reject pairings where the per-vertex motion is inconsistent with the draw's.
				const float cdx = d.centroid.x - t.match->centroid.x;
				const float cdy = d.centroid.y - t.match->centroid.y;
				const GSVector2* va = cur.positions.data() + d.first;
				const GSVector2* vb = prev.positions.data() + t.match->first;
				for (u32 i = 0; i < d.count; i++)
				{
					const float ex = (va[i].x - vb[i].x) - cdx;
					const float ey = (va[i].y - vb[i].y) - cdy;
					if (ex * ex + ey * ey > dev2)
					{
						t.match = nullptr;
						break;
					}
				}
			}
			return t;
		}

		// Streaming matcher: the recording thread runs the greedy match of every 3D draw as it comes in, in draw order,
		// against the frame on screen, which is what EndFrame matches against when this frame is displayed next. When
		// the frame on screen changes, the frames being built are matched again (Respeculate). EndFrame then takes the
		// results as they are. s_current only changes in EndFrame/Reset, which wait for the recording thread first.
		// Only buffers that were displayed recently are matched (not shadow maps or reflections).
		// Needs proper testing with games that change the tuning or switch buffers mid-frame.
		PrevByKey s_spec_index;
		u64 s_spec_index_serial = 0;
		std::array<u32, 4> s_hot_fbps = {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu}; // recent source buffers

		bool IsHotFbp(u32 fbp)
		{
			return std::find(s_hot_fbps.begin(), s_hot_fbps.end(), fbp) != s_hot_fbps.end();
		}

		void NoteHotFbp(u32 fbp)
		{
			if (IsHotFbp(fbp))
				return;
			std::rotate(s_hot_fbps.rbegin(), s_hot_fbps.rbegin() + 1, s_hot_fbps.rend());
			s_hot_fbps[0] = fbp;
		}

		void EnsureSpecIndex()
		{
			if (s_spec_index_serial != s_current.serial)
			{
				BuildPrevIndex(s_current, s_spec_index);
				s_spec_index_serial = s_current.serial;
			}
		}

		void StoreResult(Draw& d, const MatchTry& t)
		{
			d.spec_serial = s_current.serial;
			d.spec_idx = t.idx;
			d.spec_dist = t.best_dist;
			d.spec_flags = (t.match ? 1 : 0) | (t.any_key ? 2 : 0) | (t.any_count ? 4 : 0);
			d.spec_uv_n = 0;
		}

		/// Count or outlier rejection: EndFrame retries these by texture coordinates.
		bool WantsUV(const MatchTry& t)
		{
			const float max_d2 = s_tuning.match_distance * s_tuning.match_distance;
			return !s_lean && !t.match && t.any_key && (!t.any_count || t.best_dist < max_d2);
		}

		/// The two nearest free previous draws for a texture coordinate pairing (as EndFrame's pass picks them).
		u32 UVCandidates(const Draw& d, const std::vector<bool>& used, u32 out[2])
		{
			const float max_d2 = s_tuning.match_distance * s_tuning.match_distance;
			thread_local std::vector<std::pair<float, u32>> cands;
			cands.clear();
			const GSVector2 center((d.bbox.x + d.bbox.z) * 0.5f, (d.bbox.y + d.bbox.w) * 0.5f);
			const GSVector2 predicted = PredictPrev(s_predictions[s_prediction.load(std::memory_order_acquire)], d, center);
			const auto [begin, end] = s_spec_index.equal_range(d.key);
			for (auto it = begin; it != end; ++it)
			{
				if (used[it->second])
					continue;
				const Draw& p = s_current.draws[it->second];
				if (p.count * 2 < d.count || d.count * 2 < p.count)
					continue;
				const float dist = Travel2(GSVector2((p.bbox.x + p.bbox.z) * 0.5f, (p.bbox.y + p.bbox.w) * 0.5f), center, predicted);
				if (dist < max_d2)
					cands.emplace_back(dist, it->second);
			}
			const u32 n = static_cast<u32>(std::min<size_t>(2, cands.size()));
			std::partial_sort(cands.begin(), cands.begin() + n, cands.end());
			for (u32 c = 0; c < n; c++)
				out[c] = cands[c].second;
			return n;
		}

		struct UVJob
		{
			u32 draw = 0;
			u32 cand[2] = {};
			u32 n = 0;
			SpecUV res[2] = {};
			std::vector<GSVector2> out[2];
		};

		void ComputeUV(const Frame& f, UVJob& j)
		{
			const float dev = std::min(s_tuning.vertex_deviation, 16.0f);
			const Draw& d = f.draws[j.draw];
			for (u32 c = 0; c < j.n; c++)
			{
				j.res[c].cand = j.cand[c];
				j.res[c].ok = PairByUVCore(f, d, s_current, s_current.draws[j.cand[c]], dev, &j.res[c].median, j.out[c]);
			}
		}

		void CommitUV(Frame& f, UVJob& j)
		{
			Draw& d = f.draws[j.draw];
			d.spec_uv_first = static_cast<u32>(f.spec_uv.size());
			d.spec_uv_n = static_cast<u8>(j.n);
			for (u32 c = 0; c < j.n; c++)
			{
				SpecUV su = j.res[c];
				su.out_first = static_cast<u32>(f.spec_uv_pos.size());
				if (su.ok)
					f.spec_uv_pos.insert(f.spec_uv_pos.end(), j.out[c].begin(), j.out[c].begin() + d.count);
				f.spec_uv.push_back(su);
			}
		}

		/// The greedy match of a whole frame against s_current, in draw order (Workers for the heavy parts).
		void Rematch(Frame& f)
		{
			EnsureSpecIndex();
			f.spec_used.assign(s_current.draws.size(), false);
			f.spec_used_serial = s_current.serial;
			f.spec_uv.clear();
			f.spec_uv_pos.clear();
			f.spec_draws = 0;

			// Every draw's best candidate, ignoring what the others take, in parallel. In draw order afterwards, a
			// candidate nobody took yet is what the greedy pass would pick; the greedy search runs again only when it
			// can differ: the nearest candidate is taken, or every candidate with the same vertex count was too far
			// (taken ones then don't count for the rejection reason).
			static std::vector<MatchTry> tries; // not thread_local: the workers write into it
			tries.assign(f.draws.size(), MatchTry{});
			const size_t n = f.draws.size();
			const size_t chunks = std::max<size_t>(1, std::min<size_t>(Workers::Get().Threads() + 1, n / 64));
			Workers::Get().ParallelFor(chunks, [&](size_t c) {
				for (size_t i = n * c / chunks, e = n * (c + 1) / chunks; i < e; i++)
				{
					if (f.draws[i].is3d)
						tries[i] = TryMatch(f, f.draws[i], s_current, s_spec_index, nullptr);
				}
			});
			const float max_d2 = s_tuning.match_distance * s_tuning.match_distance;
			static std::vector<UVJob> jobs; // recording thread only (workers fill it)
			size_t njobs = 0;
			for (size_t i = 0; i < n; i++)
			{
				Draw& d = f.draws[i];
				if (!d.is3d)
					continue;
				MatchTry t = tries[i];
				if ((t.best_dist < max_d2) ? f.spec_used[t.idx] : t.any_count)
					t = TryMatch(f, d, s_current, s_spec_index, &f.spec_used);
				if (t.match)
					f.spec_used[t.idx] = true;
				StoreResult(d, t);
				f.spec_draws++;
				if (WantsUV(t))
				{
					if (jobs.size() <= njobs)
						jobs.emplace_back();
					jobs[njobs].draw = static_cast<u32>(i);
					njobs++;
				}
			}
			// Texture coordinate pairings after all full matches (they keep priority), like EndFrame's pass.
			for (size_t k = 0; k < njobs; k++)
				jobs[k].n = UVCandidates(f.draws[jobs[k].draw], f.spec_used, jobs[k].cand);
			const size_t uchunks = std::max<size_t>(1, std::min<size_t>(Workers::Get().Threads() + 1, njobs / 8));
			Workers::Get().ParallelFor(uchunks, [&](size_t c) {
				for (size_t k = njobs * c / uchunks, e = njobs * (c + 1) / uchunks; k < e; k++)
					ComputeUV(f, jobs[k]);
			});
			for (size_t k = 0; k < njobs; k++)
				CommitUV(f, jobs[k]);
		}

		/// A new draw (not in f.draws yet): its greedy match, continuing the frame's.
		void Speculate(Frame& f, Draw& d)
		{
			if (!t_speculate || !d.is3d || !s_has_current || s_current.serial == 0 || !IsHotFbp(d.fbp))
				return;
			if (f.spec_used_serial != s_current.serial)
				Rematch(f); // matched against another frame (or not at all) so far
			const MatchTry t = TryMatch(f, d, s_current, s_spec_index, &f.spec_used);
			if (t.match)
				f.spec_used[t.idx] = true;
			StoreResult(d, t);
			f.spec_draws++;
			if (WantsUV(t))
			{
				// Draws still to come can take these candidates; EndFrame pairs those draws itself then.
				thread_local UVJob j;
				j.draw = static_cast<u32>(f.draws.size());
				j.n = UVCandidates(d, f.spec_used, j.cand);
				f.draws.push_back(d); // ComputeUV/CommitUV work on f.draws
				ComputeUV(f, j);
				CommitUV(f, j);
				d = f.draws.back();
				f.draws.pop_back();
			}
		}

		/// The frame on screen changed: match the buffers being built again.
		void Respeculate()
		{
			if (!s_has_current || s_current.serial == 0)
				return;
			for (auto& [fbp, f] : s_building)
			{
				if (IsHotFbp(fbp) && f.num3d > 0)
					Rematch(f);
			}
			for (auto& [dst, s] : s_sealed)
			{
				if (IsHotFbp(s.src_fbp) && s.frame.num3d > 0)
					Rematch(s.frame);
			}
		}
	} // namespace

	void AddDraw(const GIFRegTEX0& tex0, const GIFRegFRAME& frame, const GIFRegZBUF& zbuf, const GIFRegTEST& test,
		u32 prim, bool tme, bool abe, const GSVector2* positions, const float* depth, const float* q, u32 count,
		const u64* uv)
	{
		const bool tri = (prim == GS_TRIANGLELIST || prim == GS_TRIANGLESTRIP || prim == GS_TRIANGLEFAN);
		const bool sprite = (prim == GS_SPRITE);
		if (!tri && !sprite)
			return;

		// Draws go straight into the frame being built for their framebuffer.
		if (frame.FBP != s_cached_fbp || !s_cached_frame)
		{
			s_cached_fbp = frame.FBP;
			s_cached_frame = &s_building[frame.FBP];
		}
		Frame& f = *static_cast<Frame*>(s_cached_frame);
		if (std::find(s_window_fbps.begin(), s_window_fbps.end(), frame.FBP) == s_window_fbps.end())
		{
			s_window_fbps.push_back(frame.FBP);
			if (f.positions.size() > MAX_BUILDING_VERTICES || f.windows >= MAX_BUILDING_WINDOWS)
				f.Clear(); // never displayed (render target, shadow map...): drop old draws
			f.windows++;
		}
		if (f.positions.size() > MAX_BUILDING_VERTICES)
			return;

		Draw d;
		d.key = MakeKey(tex0, frame, zbuf, prim, tme, abe);
		d.fbp = frame.FBP;
		d.first = static_cast<u32>(f.positions.size());
		d.depth_test = test.ZTE && (test.ZTST == ZTST_GEQUAL || test.ZTST == ZTST_GREATER);
		// Only depth-writing triangles describe visible, stable surfaces. Sprites are mostly HUD
		// and post-processing; transparent effects usually don't write Z. The rest is only kept
		// for HUD detection.
		d.is3d = tri && !zbuf.ZMSK;
		// A depth test at the nearest depth without writing it passes everywhere: HUD. NFSU draws all its HUD so, and
		// the HUD-less image was taken after it, letting XeFG interpolate the speedometer.
		d.on_top = d.depth_test && zbuf.ZMSK;
		for (u32 i = 0; i < count && d.on_top; i++)
			d.on_top = depth[i] >= 0.99999f;

		if (tri)
		{
			d.count = count - (count % 3);
			if (d.count < 3)
				return;
			f.positions.insert(f.positions.end(), positions, positions + d.count);
			f.depth.insert(f.depth.end(), depth, depth + d.count);
			f.q.insert(f.q.end(), q, q + d.count);
			if (uv)
				f.uv.insert(f.uv.end(), uv, uv + d.count);
			else
				f.uv.insert(f.uv.end(), d.count, NO_UV);
		}
		else
		{
			// Sprites: two vertices (corners) per sprite, expanded to two triangles.
			const u32 sprites = count / 2;
			if (sprites == 0)
				return;
			d.count = sprites * 6;
			for (u32 i = 0; i < sprites; i++)
			{
				const GSVector2& a = positions[i * 2];
				const GSVector2& b = positions[i * 2 + 1];
				const GSVector2 c[6] = {GSVector2(a.x, a.y), GSVector2(b.x, a.y), GSVector2(a.x, b.y), GSVector2(b.x, a.y),
					GSVector2(b.x, b.y), GSVector2(a.x, b.y)};
				f.positions.insert(f.positions.end(), c, c + 6);
				// Corner keys: U in the high half, V in the low half, combined like the positions.
				const u64 ua = uv ? uv[i * 2] : NO_UV, ub = uv ? uv[i * 2 + 1] : NO_UV;
				if (ua == NO_UV || ub == NO_UV)
				{
					f.uv.insert(f.uv.end(), 6, NO_UV);
				}
				else
				{
					const u64 H = 0xFFFFFFFF00000000ull, L = 0xFFFFFFFFull;
					const u64 k[6] = {ua, (ub & H) | (ua & L), (ua & H) | (ub & L), (ub & H) | (ua & L), ub, (ua & H) | (ub & L)};
					f.uv.insert(f.uv.end(), k, k + 6);
				}
			}
			f.depth.insert(f.depth.end(), d.count, 1.0f);
			f.q.insert(f.q.end(), d.count, -1.0f);
		}

		float sx = 0.0f, sy = 0.0f;
		GSVector4 bb(1e30f, 1e30f, -1e30f, -1e30f);
		const GSVector2* p = f.positions.data() + d.first;
		for (u32 i = 0; i < d.count; i++)
		{
			sx += p[i].x;
			sy += p[i].y;
			bb.x = std::min(bb.x, p[i].x);
			bb.y = std::min(bb.y, p[i].y);
			bb.z = std::max(bb.z, p[i].x);
			bb.w = std::max(bb.w, p[i].y);
		}
		d.centroid = GSVector2(sx / static_cast<float>(d.count), sy / static_cast<float>(d.count));
		d.bbox = bb;
		d.q_mid = f.q[d.first + d.count / 2];
		d.z_mid = f.depth[d.first + d.count / 2];
		// Otherwise it is matched when the sealed frame gets on screen (Respeculate).
		if (s_sealed.empty() || !WaitsForSealed(d.fbp))
			Speculate(f, d);
		f.draws.push_back(d);
		f.num3d += d.is3d ? 1 : 0;
	}

	bool IsSDKDebugView(u8 view)
	{
		return view >= static_cast<u8>(DebugView::XeFGTagInterpolated) &&
		       view <= static_cast<u8>(DebugView::XeFGOnlyInterpolatedFailBlack);
	}

	// Drops every recorded frame: what is on screen no longer follows from them.
	static void ClearFrames()
	{
		DrainRecorder();
		s_window_fbps.clear();
		s_cached_frame = nullptr;
		s_building.clear();
		s_sealed.clear();
		s_seal_age = 0xFFFFFFFFu;
		s_current.Clear();
		s_previous.Clear();
		s_incoming.Clear();
		s_has_current = false;
		s_has_previous = false;
		s_direct_age = 0xFFFFFFFFu;
		s_spec_index.clear();
		s_spec_index_serial = 0;
		s_hot_fbps.fill(0xFFFFFFFFu);
	}

	void OnVSync()
	{
		s_recording = true;
		UpdateAutoMode();
		// Back from the light mode: the recorded frames are from before it, and the one being drawn is incomplete.
		static bool s_was_lite = false;
		if (s_was_lite && !LiteMode())
			ClearFrames();
		s_was_lite = LiteMode();
		if (s_was_lite)
			return;
		s_vsyncs_since_new++;
		Arena& a = CurrentArena();
		RawDraw rd = {};
		rd.vsync = true;
		a.draws.push_back(rd);
		SubmitArena(); // the recording thread works through the frame while the GS thread goes on
	}

	/// Scale and offset of the copy of src_fbp into the displayed buffer, or identity. The largest copy if it covers half
	/// the picture, otherwise all of them together (copies drawn in strips). Needs proper testing per game.
	static GSVector4 FitCopy(const std::vector<Copy>& copies, u32 src_fbp, const GSVector4& fb_rect)
	{
		const GSVector4 identity(1.0f, 1.0f, 0.0f, 0.0f);
		const auto area = [](const GSVector4& r) { return (r.z - r.x) * (r.w - r.y); };
		for (const bool opaque : {true, false})
		{
			GSVector4 dst(1e30f, 1e30f, -1e30f, -1e30f), src = dst;
			const Copy* largest = nullptr;
			for (const Copy& c : copies)
			{
				if (c.src_fbp != src_fbp || c.opaque != opaque)
					continue;
				if (!largest || area(c.dst) > area(largest->dst))
					largest = &c;
				dst = GSVector4(std::min(dst.x, c.dst.x), std::min(dst.y, c.dst.y), std::max(dst.z, c.dst.z), std::max(dst.w, c.dst.w));
				src = GSVector4(std::min(src.x, c.src.x), std::min(src.y, c.src.y), std::max(src.z, c.src.z), std::max(src.w, c.src.w));
			}
			if (!largest)
				continue;
			const float half = area(fb_rect) * 0.5f;
			if (area(largest->dst) >= half)
			{
				dst = largest->dst;
				src = largest->src;
			}
			else if (area(dst) < half)
			{
				continue;
			}
			const float sx = (dst.z - dst.x) / (src.z - src.x), sy = (dst.w - dst.y) / (src.w - src.y);
			if (!(sx > 0.25f && sx < 4.0f && sy > 0.25f && sy < 4.0f))
				continue;
			const GSVector4 fit(sx, sy, dst.x - src.x * sx, dst.y - src.y * sy);
			// A pixel or so of difference is the copy's own filtering offset.
			const auto same = [](float s, float o, float end) { return std::abs(o) < 1.5f && std::abs(end * s + o - end) < 1.5f; };
			return (same(sx, fit.z, src.z) && same(sy, fit.w, src.w)) ? identity : fit;
		}
		return identity;
	}

	/// Takes the frame that became visible since the last call out of s_building into s_current.
	/// Returns false when the display still shows the same frame.
	static bool TakeNewFrame(u32 display_fbp, const GSVector4& fb_rect, Frame& out, bool* used_fallback)
	{
		*used_fallback = false;
		const auto it_display = s_building.find(display_fbp);
		if (it_display != s_building.end() && it_display->second.num3d > 0)
		{
			// Swap instead of move/erase: both sides keep their vector capacity frame to frame.
			std::swap(out, it_display->second);
			it_display->second.Clear();
			s_direct_age = 0;
			s_sealed.clear();
			s_seal_age = 0xFFFFFFFFu;
			return true;
		}

		// The game renders straight into the displayed buffers: no 3D draws there means the
		// buffer has not been flipped yet (25/30 fps games), so the same frame is still shown.
		if (s_direct_age < 8)
		{
			s_direct_age++;
			return false;
		}
		s_direct_age = std::min(s_direct_age, 0xFFFFFFF0u) + 1;

		// Fallback: the game renders 3D to an off-screen buffer and copies it to the display
		// buffer with sprites. A new frame is shown only when something was drawn into the display
		// buffer (the copy): the one sealed at the copy, or, when no copy is seen, the buffer with the most 3D draws.
		// Needs proper testing per game.
		if (it_display == s_building.end() || it_display->second.draws.empty())
			return false;
		// The count is per recorded vsync: a side target that is never displayed (reflection, shadow) keeps
		// accumulating, and by the total it ended up ahead of the scene every few dozen frames. That one frame matched
		// nothing, so the history was reset twice and the output dropped from 180 to 60 fps for 35 ms (seen as a
		// flicker on VRR displays). Needs proper testing with games that take several vsyncs per frame.
		const auto rate = [](const Frame& f) { return static_cast<float>(f.num3d) / static_cast<float>(std::max(f.windows, 1u)); };
		u32 src_fbp = 0;
		const auto it_sealed = s_sealed.find(display_fbp);
		if (it_sealed != s_sealed.end() && it_sealed->second.frame.num3d > 0)
		{
			src_fbp = it_sealed->second.src_fbp;
			std::swap(out, it_sealed->second.frame);
			it_sealed->second.frame.Clear();
			s_seal_age = 0;
		}
		else if (s_seal_age < 8)
		{
			s_seal_age++;
			return false; // no new copy: the same frame is still shown
		}
		else
		{
			auto best = s_building.end();
			for (auto it = s_building.begin(); it != s_building.end(); ++it)
			{
				if (it->first != display_fbp && it->second.num3d > 0 && !IsFlipped(it->first) && (best == s_building.end() || rate(it->second) > rate(best->second)))
					best = it;
			}
			if (best == s_building.end())
				return false;

			// Copied while it was empty and drawn afterwards: what is on screen is the frame before. Leave this one for its
			// copy to seal (taking it here would empty the buffer before every copy).
			for (const Copy& c : it_display->second.copies)
			{
				if (c.src_fbp == best->first && c.src3d == 0 && (c.dst.z - c.dst.x) * (c.dst.w - c.dst.y) >= s_shown_area * 0.5f)
				{
					it_display->second.Clear();
					s_seal_age = 0;
					return false;
				}
			}
			src_fbp = best->first;
			std::swap(out, best->second);
			best->second.Clear();
		}
		// What was drawn into the display buffer (the copy and the HUD) comes after the 3D, in the 3D's own pixels.
		Frame& display = it_display->second;
		const GSVector4 fit = FitCopy(display.copies, src_fbp, fb_rect);
		out.to_display = fit;
		const size_t first_vertex = out.positions.size(), first_draw = out.draws.size();
		for (const Draw& d : display.draws)
			out.Append(display, d);
		if (fit.x != 1.0f || fit.y != 1.0f || fit.z != 0.0f || fit.w != 0.0f)
		{
			const auto back = [&fit](const GSVector2& p) { return GSVector2((p.x - fit.z) / fit.x, (p.y - fit.w) / fit.y); };
			for (size_t i = first_vertex; i < out.positions.size(); i++)
				out.positions[i] = back(out.positions[i]);
			for (size_t i = first_draw; i < out.draws.size(); i++)
			{
				Draw& d = out.draws[i];
				const GSVector2 a = back(GSVector2(d.bbox.x, d.bbox.y)), b = back(GSVector2(d.bbox.z, d.bbox.w));
				d.bbox = GSVector4(a.x, a.y, b.x, b.y);
				d.centroid = back(d.centroid);
			}
		}
		display.Clear();
		*used_fallback = true;
		return true;
	}

	// ---------------------------------------------------------------------------------------------
	// Camera estimation
	//
	// For a camera that rotates by R and translates by t, a point seen at pixel x in the current
	// frame was at
	//     x_prev ~ K R K^-1 x + rho * K t        (rho = 1/w, the vertex' inverse depth)
	// in the previous frame ("plane + parallax"). PS2 games hand the GS Q = 1/w with every vertex
	// for perspective-correct texturing, so rho is known up to a constant scale, which K t absorbs.
	// We fit the 11 parameters (H = K R K^-1 up to scale, tau = K t) linearly with RANSAC on the
	// matched vertices. Far points (rho -> 0) only see H, which is also the motion of the sky.
	// When Q is not usable (no STQ texturing, constant Q) we fall back to the homography alone,
	// fitted on the farthest vertices (pure rotation).
	// Needs proper testing: games that scale Q, or that use Q for something else.
	// ---------------------------------------------------------------------------------------------

	namespace
	{
		struct CameraModel
		{
			double h[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
			double tau[3] = {0, 0, 0};

			GSVector2 Apply(const GSVector2& p, double rho = 0.0) const
			{
				const double w = h[6] * p.x + h[7] * p.y + h[8] + rho * tau[2];
				if (std::abs(w) < 1e-9)
					return p;
				return GSVector2(static_cast<float>((h[0] * p.x + h[1] * p.y + h[2] + rho * tau[0]) / w),
					static_cast<float>((h[3] * p.x + h[4] * p.y + h[5] + rho * tau[1]) / w));
			}

			/// Rotation angle (degrees) of H = K R K^-1: H is similar to R, so trace(H / det^1/3) = 1 + 2 cos(angle).
			float RotationDegrees() const
			{
				const double det = h[0] * (h[4] * h[8] - h[5] * h[7]) - h[1] * (h[3] * h[8] - h[5] * h[6]) +
				                   h[2] * (h[3] * h[7] - h[4] * h[6]);
				if (!(std::abs(det) > 1e-12))
					return 0.0f;
				const double tr = (h[0] + h[4] + h[8]) / std::cbrt(det);
				return static_cast<float>(std::acos(std::clamp((tr - 1.0) * 0.5, -1.0, 1.0)) * (180.0 / 3.14159265358979323846));
			}
		};

		struct Sample
		{
			GSVector2 cur;
			GSVector2 prev;
			float depth;
			float rho; // normalized inverse depth, < 0 when unknown
		};

		constexpr int MAX_UNKNOWNS = 11;

		// Solves the n x n system a * x = b (Gaussian elimination, partial pivoting).
		bool SolveN(int n, double a[MAX_UNKNOWNS][MAX_UNKNOWNS], double b[MAX_UNKNOWNS], double x[MAX_UNKNOWNS])
		{
			double max_diag = 0.0;
			for (int i = 0; i < n; i++)
				max_diag = std::max(max_diag, std::abs(a[i][i]));
			const double eps = std::max(1e-300, max_diag * 1e-11);
			for (int c = 0; c < n; c++)
			{
				int piv = c;
				for (int r = c + 1; r < n; r++)
				{
					if (std::abs(a[r][c]) > std::abs(a[piv][c]))
						piv = r;
				}
				if (std::abs(a[piv][c]) < eps)
					return false;
				if (piv != c)
				{
					for (int k = 0; k < n; k++)
						std::swap(a[c][k], a[piv][k]);
					std::swap(b[c], b[piv]);
				}
				for (int r = c + 1; r < n; r++)
				{
					const double f = a[r][c] / a[c][c];
					for (int k = c; k < n; k++)
						a[r][k] -= f * a[c][k];
					b[r] -= f * b[c];
				}
			}
			for (int r = n - 1; r >= 0; r--)
			{
				double s = b[r];
				for (int k = r + 1; k < n; k++)
					s -= a[r][k] * x[k];
				x[r] = s / a[r][r];
			}
			return true;
		}

		// Least squares fit (h33 = 1) of the homography (8 unknowns) or the plane + parallax model
		// (11 unknowns), in coordinates normalized around 'center' / 'scale' for conditioning.
		bool FitModel(const Sample* const* s, size_t count, bool parallax, const GSVector2& center, double scale, CameraModel* out)
		{
			const int n = parallax ? 11 : 8;
			double ata[MAX_UNKNOWNS][MAX_UNKNOWNS] = {};
			double atb[MAX_UNKNOWNS] = {};
			for (size_t i = 0; i < count; i++)
			{
				const double x = (s[i]->cur.x - center.x) * scale;
				const double y = (s[i]->cur.y - center.y) * scale;
				const double u = (s[i]->prev.x - center.x) * scale;
				const double v = (s[i]->prev.y - center.y) * scale;
				const double r = parallax ? s[i]->rho : 0.0;
				const double r0[MAX_UNKNOWNS] = {x, y, 1, 0, 0, 0, -u * x, -u * y, r, 0, -u * r};
				const double r1[MAX_UNKNOWNS] = {0, 0, 0, x, y, 1, -v * x, -v * y, 0, r, -v * r};
				for (int j = 0; j < n; j++)
				{
					for (int k = 0; k < n; k++)
						ata[j][k] += r0[j] * r0[k] + r1[j] * r1[k];
					atb[j] += r0[j] * u + r1[j] * v;
				}
			}
			double p[MAX_UNKNOWNS] = {};
			if (!SolveN(n, ata, atb, p))
				return false;

			// Denormalize: H = T^-1 * Hn * T, tau = T^-1 * tau_n, with T = scale * (p - center).
			const double sc = scale, cx = center.x, cy = center.y;
			const double hn[9] = {p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7], 1.0};
			const double t[9] = {sc, 0, -sc * cx, 0, sc, -sc * cy, 0, 0, 1};
			const double ti[9] = {1 / sc, 0, cx, 0, 1 / sc, cy, 0, 0, 1};
			double m[9];
			for (int rr = 0; rr < 3; rr++)
				for (int c = 0; c < 3; c++)
					m[rr * 3 + c] = hn[rr * 3 + 0] * t[0 * 3 + c] + hn[rr * 3 + 1] * t[1 * 3 + c] + hn[rr * 3 + 2] * t[2 * 3 + c];
			for (int rr = 0; rr < 3; rr++)
				for (int c = 0; c < 3; c++)
					out->h[rr * 3 + c] = ti[rr * 3 + 0] * m[0 * 3 + c] + ti[rr * 3 + 1] * m[1 * 3 + c] + ti[rr * 3 + 2] * m[2 * 3 + c];
			const double tn[3] = {parallax ? p[8] : 0.0, parallax ? p[9] : 0.0, parallax ? p[10] : 0.0};
			for (int rr = 0; rr < 3; rr++)
				out->tau[rr] = ti[rr * 3 + 0] * tn[0] + ti[rr * 3 + 1] * tn[1] + ti[rr * 3 + 2] * tn[2];
			return true;
		}

		constexpr u32 CAMERA_MAX_SAMPLES = 600; // keeps the GS thread cost around 1 ms
		constexpr u32 CAMERA_MIN_SAMPLES = 24;
		constexpr u32 CAMERA_RANSAC_ITERATIONS = 48;
		constexpr u32 PARALLAX_RANSAC_ITERATIONS = 64;
		constexpr u32 RANSAC_EARLY_EXIT_PERCENT = 90; // stop once a model explains this share of the samples
		constexpr float CAMERA_INLIER_PX = 1.5f; // GS pixels
		constexpr float CAMERA_FAR_FRACTION = 0.4f; // homography: farthest 40% of the matched vertices
		constexpr float CAMERA_MAX_MOTION_PX = 160.0f; // reject estimates moving the frame corners more

		std::vector<const Sample*> EvenSubsample(const std::vector<const Sample*>& in, u32 max)
		{
			if (in.size() <= max)
				return in;
			std::vector<const Sample*> out;
			out.reserve(max);
			const double step = static_cast<double>(in.size()) / max;
			for (u32 i = 0; i < max; i++)
				out.push_back(in[static_cast<size_t>(i * step)]);
			return out;
		}

		struct CameraFit
		{
			CameraModel model;
			bool valid = false;
			u32 inliers = 0; // on its own sample set
			u32 samples = 0;
			u32 eval_inliers = 0; // on the common evaluation set
		};

		// RANSAC over 'set' with minimal samples of 'minimal' points.
		CameraFit Ransac(const std::vector<const Sample*>& set, bool parallax, u32 iterations, const GSVector2& center, double scale)
		{
			CameraFit fit;
			fit.samples = static_cast<u32>(set.size());
			if (set.size() < CAMERA_MIN_SAMPLES)
				return fit;
			const int minimal = parallax ? 6 : 4;

			// Fixed-seed LCG, so the result is deterministic for a given frame.
			u32 rng = 0x9E3779B9u ^ static_cast<u32>(set.size()) ^ (parallax ? 0x5bd1e995u : 0u);
			const auto next = [&rng](u32 n) {
				rng = rng * 1664525u + 1013904223u;
				return (rng >> 8) % n;
			};
			const float thr2 = CAMERA_INLIER_PX * CAMERA_INLIER_PX;
			const auto count_inliers = [&](const CameraModel& m, std::vector<const Sample*>* list) {
				u32 n = 0;
				for (const Sample* s : set)
				{
					const GSVector2 q = m.Apply(s->cur, parallax ? s->rho : 0.0);
					const float dx = q.x - s->prev.x, dy = q.y - s->prev.y;
					if (dx * dx + dy * dy <= thr2)
					{
						n++;
						if (list)
							list->push_back(s);
					}
				}
				return n;
			};

			CameraModel best;
			u32 best_inliers = 0;
			for (u32 it = 0; it < iterations; it++)
			{
				const Sample* sample[6];
				for (int k = 0; k < minimal; k++)
					sample[k] = set[next(static_cast<u32>(set.size()))];
				CameraModel m;
				if (!FitModel(sample, minimal, parallax, center, scale, &m))
					continue;
				const u32 n = count_inliers(m, nullptr);
				if (n > best_inliers)
				{
					best_inliers = n;
					best = m;
					if (best_inliers * 100 >= set.size() * RANSAC_EARLY_EXIT_PERCENT)
						break;
				}
			}
			if (best_inliers < CAMERA_MIN_SAMPLES || best_inliers * 10 < set.size() * 4) // < 40% inliers
				return fit;

			std::vector<const Sample*> inliers;
			inliers.reserve(best_inliers);
			count_inliers(best, &inliers);
			CameraModel refined;
			if (FitModel(inliers.data(), inliers.size(), parallax, center, scale, &refined))
				best = refined;
			fit.inliers = count_inliers(best, nullptr);
			fit.model = best;
			fit.valid = fit.inliers >= CAMERA_MIN_SAMPLES;
			return fit;
		}

		u32 CountInliers(const CameraModel& m, bool parallax, const std::vector<const Sample*>& set)
		{
			const float thr2 = CAMERA_INLIER_PX * CAMERA_INLIER_PX;
			u32 n = 0;
			for (const Sample* s : set)
			{
				const GSVector2 q = m.Apply(s->cur, parallax ? s->rho : 0.0);
				const float dx = q.x - s->prev.x, dy = q.y - s->prev.y;
				n += (dx * dx + dy * dy <= thr2) ? 1 : 0;
			}
			return n;
		}

		bool CornersSane(const CameraModel& m, const GSVector4& fb_rect)
		{
			const GSVector2 corners[4] = {GSVector2(fb_rect.x, fb_rect.y), GSVector2(fb_rect.z, fb_rect.y),
				GSVector2(fb_rect.x, fb_rect.w), GSVector2(fb_rect.z, fb_rect.w)};
			for (const GSVector2& c : corners)
			{
				const GSVector2 q = m.Apply(c);
				const float dx = q.x - c.x, dy = q.y - c.y;
				if (!(dx * dx + dy * dy <= CAMERA_MAX_MOTION_PX * CAMERA_MAX_MOTION_PX)) // also catches NaN
					return false;
			}
			return true;
		}

		struct CameraResult
		{
			CameraModel model;
			CameraModel homography; // rotation-only model, for vertices without inverse depth
			bool homography_valid = false;
			CameraKind kind = CameraKind::None;
			u32 samples = 0;
			u32 inliers = 0;
			u32 eval_samples = 0;
			u32 eval_inliers_h = 0;
			u32 eval_inliers_p = 0;
			float rho_median_q = 0.0f; // Q value that maps to rho = 1
			float q_p10 = 0.0f, q_p90 = 0.0f, depth_p10 = 0.0f, depth_p90 = 0.0f; // diagnostics
			u32 rho_valid = 0; // matched vertices with a usable Q
			// rho from depth when the vertex has no Q: rho = a + b * depth (fitted on matched vertices).
			bool depth_to_rho_valid = false;
			double depth_to_rho_a = 0.0, depth_to_rho_b = 0.0, depth_rho_r2 = 0.0;
			// Parallax with rho = depth / depth_median instead of Q. PS2 Z is usually A + B / w, which
			// the model absorbs (H takes A, tau takes B), so this works without knowing A and B.
			// The sky (w = infinity) is approximated by the farthest matched depth.
			bool rho_from_depth = false;
			float depth_median = 0.0f;
			float depth_far = 0.0f;
			u32 eval_inliers_pz = 0;
		};
	} // namespace

	static CameraResult EstimateCamera(std::vector<Sample>& samples, const GSVector4& fb_rect)
	{
		CameraResult res;
		if (samples.size() < CAMERA_MIN_SAMPLES)
			return res;

		const GSVector2 center((fb_rect.x + fb_rect.z) * 0.5f, (fb_rect.y + fb_rect.w) * 0.5f);
		const double scale = 2.0 / std::max(1.0f, std::max(fb_rect.z - fb_rect.x, fb_rect.w - fb_rect.y));

		// ---- Normalize Q into rho (median 1) and relate it to depth. ----
		std::vector<float> qs;
		qs.reserve(samples.size());
		for (const Sample& s : samples)
		{
			if (s.rho > 0.0f)
				qs.push_back(s.rho);
		}
		res.rho_valid = static_cast<u32>(qs.size());
		bool rho_usable = false;
		if (qs.size() >= CAMERA_MIN_SAMPLES * 2)
		{
			const size_t mid = qs.size() / 2;
			std::nth_element(qs.begin(), qs.begin() + mid, qs.end());
			const float median = qs[mid];
			const size_t p10i = qs.size() / 10, p90i = qs.size() - 1 - qs.size() / 10;
			std::nth_element(qs.begin(), qs.begin() + p10i, qs.end());
			const float p10 = qs[p10i];
			std::nth_element(qs.begin(), qs.begin() + p90i, qs.end());
			const float p90 = qs[p90i];
			res.rho_median_q = median;
			res.q_p10 = p10;
			res.q_p90 = p90;
			// Parallax needs real depth variation; constant Q (affine texturing) is degenerate.
			rho_usable = median > 0.0f && p90 > p10 * 1.15f;
			if (median > 0.0f)
			{
				const float inv = 1.0f / median;
				double sd = 0, sr = 0, sdd = 0, srr = 0, sdr = 0;
				u32 n = 0;
				for (Sample& s : samples)
				{
					if (s.rho <= 0.0f)
						continue;
					s.rho *= inv;
					sd += s.depth;
					sr += s.rho;
					sdd += static_cast<double>(s.depth) * s.depth;
					srr += static_cast<double>(s.rho) * s.rho;
					sdr += static_cast<double>(s.depth) * s.rho;
					n++;
				}
				const double vd = sdd - sd * sd / n, vr = srr - sr * sr / n, cv = sdr - sd * sr / n;
				if (vd > 1e-12 && vr > 1e-12)
				{
					res.depth_rho_r2 = (cv * cv) / (vd * vr);
					res.depth_to_rho_b = cv / vd;
					res.depth_to_rho_a = (sr - res.depth_to_rho_b * sd) / n;
					res.depth_to_rho_valid = res.depth_rho_r2 > 0.9;
				}
			}
		}

		// ---- Homography on the farthest vertices (rotation only). ----
		std::vector<float> sorted;
		sorted.reserve(samples.size());
		for (const Sample& s : samples)
			sorted.push_back(s.depth);
		const size_t cut = std::min(sorted.size() - 1, static_cast<size_t>(sorted.size() * CAMERA_FAR_FRACTION));
		std::nth_element(sorted.begin(), sorted.begin() + cut, sorted.end());
		const float far_limit = sorted[cut];
		{
			std::vector<float> ds = sorted;
			std::nth_element(ds.begin(), ds.begin() + ds.size() / 10, ds.end());
			res.depth_p10 = ds[ds.size() / 10];
			std::nth_element(ds.begin(), ds.begin() + (ds.size() - 1 - ds.size() / 10), ds.end());
			res.depth_p90 = ds[ds.size() - 1 - ds.size() / 10];
		}
		std::vector<const Sample*> far;
		std::vector<const Sample*> with_rho;
		far.reserve(samples.size());
		for (const Sample& s : samples)
		{
			if (s.depth <= far_limit)
				far.push_back(&s);
			if (rho_usable && s.rho > 0.0f)
				with_rho.push_back(&s);
		}
		far = EvenSubsample(far, CAMERA_MAX_SAMPLES);

		// The three fits (rotation, parallax with Q, parallax with depth) are independent: the two parallax ones run on
		// other workers while this one fits the rotation (the estimate otherwise holds up the GS thread ~1 ms).
		std::vector<Sample> zsamples;
		std::vector<const Sample*> zset;
		{
			std::vector<float> ds = sorted;
			std::nth_element(ds.begin(), ds.begin() + ds.size() / 2, ds.end());
			res.depth_median = ds[ds.size() / 2];
			res.depth_far = *std::min_element(ds.begin(), ds.end());
		}
		const bool z_usable = res.depth_median > 0.0f && res.depth_p90 > res.depth_p10 * 1.15f;
		if (z_usable)
		{
			const float inv = 1.0f / res.depth_median;
			zsamples.reserve(samples.size());
			for (const Sample& s : samples)
				zsamples.push_back({s.cur, s.prev, s.depth, s.depth * inv});
			zset.reserve(zsamples.size());
			for (const Sample& s : zsamples)
				zset.push_back(&s);
			zset = EvenSubsample(zset, CAMERA_MAX_SAMPLES);
		}
		if (rho_usable)
			with_rho = EvenSubsample(with_rho, CAMERA_MAX_SAMPLES);
		CameraFit pfit, zfit;
		Workers::Task ptask, ztask;
		if (rho_usable)
			ptask = Workers::Get().Async([&]() { pfit = Ransac(with_rho, true, PARALLAX_RANSAC_ITERATIONS, center, scale); });
		if (z_usable)
			ztask = Workers::Get().Async([&]() { zfit = Ransac(zset, true, PARALLAX_RANSAC_ITERATIONS, center, scale); });
		CameraFit hfit = Ransac(far, false, CAMERA_RANSAC_ITERATIONS, center, scale);
		ptask.Wait();
		ztask.Wait();
		hfit.valid = hfit.valid && CornersSane(hfit.model, fb_rect);
		res.homography = hfit.model;
		res.homography_valid = hfit.valid;

		// ---- Plane + parallax on every matched vertex with Q. ----
		if (rho_usable)
		{
			pfit.valid = pfit.valid && CornersSane(pfit.model, fb_rect);

			// Compare both on the same set (all depths): the homography only explains far points
			// when the camera translates, the parallax model should explain near ones too.
			res.eval_samples = static_cast<u32>(with_rho.size());
			res.eval_inliers_h = hfit.valid ? CountInliers(hfit.model, false, with_rho) : 0;
			res.eval_inliers_p = pfit.valid ? CountInliers(pfit.model, true, with_rho) : 0;
		}

		// ---- Plane + parallax with depth as inverse depth. ----
		if (z_usable)
		{
			zfit.valid = zfit.valid && CornersSane(zfit.model, fb_rect);
			res.eval_inliers_pz = zfit.valid ? CountInliers(zfit.model, true, zset) : 0;
			// Compare against the rotation model on the same set.
			const u32 h_on_z = hfit.valid ? CountInliers(hfit.model, false, zset) : 0;
			if (!rho_usable)
			{
				res.eval_samples = static_cast<u32>(zset.size());
				res.eval_inliers_h = h_on_z;
			}
			zfit.eval_inliers = h_on_z; // reused below as the rotation baseline for this set
		}

		const bool q_better = pfit.valid && res.eval_inliers_p * 10 >= res.eval_inliers_h * 11; // at least 10% better
		const bool z_better = zfit.valid && res.eval_inliers_pz * 10 >= zfit.eval_inliers * 11 &&
		                      (!q_better || res.eval_inliers_pz * res.eval_samples > res.eval_inliers_p * zfit.samples);
		if (z_better)
		{
			res.kind = CameraKind::Parallax;
			res.rho_from_depth = true;
			res.model = zfit.model;
			res.samples = zfit.samples;
			res.inliers = zfit.inliers;
		}
		else if (q_better)
		{
			res.kind = CameraKind::Parallax;
			res.model = pfit.model;
			res.samples = pfit.samples;
			res.inliers = pfit.inliers;
		}
		else if (hfit.valid)
		{
			res.kind = CameraKind::Homography;
			res.model = hfit.model;
			res.samples = hfit.samples;
			res.inliers = hfit.inliers;
		}
		else
		{
			res.samples = std::max(hfit.samples, pfit.samples);
		}
		return res;
	}

	bool IsInputDebugView(u8 view)
	{
		return view == static_cast<u8>(DebugView::MotionVectors) || view == static_cast<u8>(DebugView::Depth) ||
		       view == static_cast<u8>(DebugView::MotionSource);
	}

	static const char* CameraKindName(CameraKind k)
	{
		switch (k)
		{
			case CameraKind::Homography:
				return "rotation";
			case CameraKind::Parallax:
				return "3d";
			default:
				return "none";
		}
	}

	// ---------------------------------------------------------------------------------------------
	// Worker threads for the motion vector build (GS thread time is the emulator's bottleneck).
	// ---------------------------------------------------------------------------------------------

	const Output& EndFrame(const DisplayMapping& mapping)
	{
		DisplayMapping m = mapping;
		const u64 t_drain = Common::Timer::GetCurrentValue();
		DrainRecorder();
		s_shown_area = (m.fb_rect.z - m.fb_rect.x) * (m.fb_rect.w - m.fb_rect.y);
		{
			size_t slot = std::find(s_shown_fbps.begin(), s_shown_fbps.end(), m.fbp) - s_shown_fbps.begin();
			if (slot == s_shown_fbps.size())
				slot = std::min_element(s_shown_when.begin(), s_shown_when.end()) - s_shown_when.begin();
			s_shown_fbps[slot] = m.fbp;
			s_shown_when[slot] = s_frame_count;
		}
		// On every return: a new frame on screen sends the frames being built for matching again.
		struct RespecOnReturn
		{
			~RespecOnReturn()
			{
				if (!s_respec_pending)
					return;
				s_respec_pending = false;
				RawDraw rd = {};
				rd.respec = true;
				CurrentArena().draws.push_back(rd);
				SubmitArena();
			}
		} respec_on_return;
		const u64 frame_no = s_frame_count++;
		const bool verbose = GSFrameGenLog::IsVerboseFrame(frame_no);
		const u64 t_start = Common::Timer::GetCurrentValue();

		// Keep the vertex/batch storage, reset everything else.
		{
			Output tmp;
			tmp.vertices = std::move(s_output.vertices);
			tmp.batches = std::move(s_output.batches);
			tmp.vertices.clear();
			tmp.batches.clear();
			s_output = std::move(tmp);
		}
		if (LiteMode())
		{
			// Zero motion everywhere, but a valid frame: XeFG keeps its history and interpolates on its own.
			s_output.valid = true;
			GSFrameGenStats::Stats& st = GSFrameGenStats::Get();
			st.total_draws = st.matched_draws = st.camera_draws = st.hud_draws = 0;
			return s_output;
		}

		bool used_fallback = false;
		s_incoming.Clear(); // keeps its capacity
		const bool new_frame = TakeNewFrame(m.fbp, m.fb_rect, s_incoming, &used_fallback);
		if (new_frame)
		{
			if (s_has_current)
			{
				std::swap(s_previous, s_current);
				s_has_previous = true;
			}
			std::swap(s_current, s_incoming);
			s_current.serial = ++s_serial;
			s_has_current = true;
			s_respec_pending = true; // queued when EndFrame returns: it still reads s_spec_index
			s_frame_period = s_vsyncs_since_new;
			s_vsyncs_since_new = 0;
			s_presents_since_new = 0;
		}
		else
		{
			s_presents_since_new++;
		}
		// 2D only (menus, videos, loading screens): no new 3D frame for half a second, or none yet. XeFG then gets zero
		// motion and blends on its own, instead of a history reset every frame (or the last 3D frame's stale layout).
		// Needs proper testing with games that show 3D at very low frame rates.
		{
			static bool s_was_2d = false;
			const bool flat = !new_frame && (!s_has_current || s_vsyncs_since_new > 30);
			if (flat != s_was_2d)
			{
				GSFrameGenLog::Write("[mv %llu] %s", static_cast<unsigned long long>(frame_no),
					flat ? "2D only (menu or video): zero motion" : "3D frames again");
				s_was_2d = flat;
			}
			if (flat)
			{
				s_output.valid = true;
				s_output.flat_2d = true;
				s_output.same_frame = true;
				GSFrameGenStats::Stats& st = GSFrameGenStats::Get();
				st.total_draws = st.matched_draws = st.camera_draws = st.hud_draws = 0;
				return s_output;
			}
		}
		const Frame* cur = s_has_current ? &s_current : nullptr;
		// The displayed rectangle in the pixels of the buffer the 3D was drawn in: from here on everything is in those.
		if (cur)
		{
			const GSVector4& f = cur->to_display;
			m.fb_rect = GSVector4((m.fb_rect.x - f.z) / f.x, (m.fb_rect.y - f.w) / f.y, (m.fb_rect.z - f.z) / f.x, (m.fb_rect.w - f.w) / f.y);
			static GSVector4 s_logged(1.0f, 1.0f, 0.0f, 0.0f);
			static u32 s_logs = 0;
			if ((f.x != s_logged.x || f.y != s_logged.y || f.z != s_logged.z || f.w != s_logged.w) && s_logs < 50)
			{
				s_logs++;
				GSFrameGenLog::Write("[mv %llu] the copy to the display buffer scales the picture: %.4f x %.4f, offset %.2f, %.2f",
					static_cast<unsigned long long>(frame_no), f.x, f.y, f.z, f.w);
				s_logged = f;
			}
		}
		s_output.used_fallback = used_fallback;
		s_output.same_frame = !new_frame;
		s_output.frame_serial = s_current.serial;
		s_output.frame_vsyncs = s_frame_period;

		if (verbose)
		{
			std::string bufs;
			for (const auto& [fbp, f] : s_building)
			{
				char tmp[112];
				std::snprintf(tmp, sizeof(tmp), " [fbp=0x%X draws=%zu 3d=%u vsyncs=%u]", fbp, f.draws.size(), f.num3d, f.windows);
				bufs += tmp;
			}
			GSFrameGenLog::Write("[mv %llu] display fbp=0x%X %s, still building:%s", static_cast<unsigned long long>(frame_no), m.fbp,
				new_frame ? (used_fallback ? "new frame (fallback buffer)" : "new frame") : "same frame", bufs.empty() ? " (none)" : bufs.c_str());
			GSFrameGenLog::Write("[mv %llu] map fb_rect=(%.1f,%.1f,%.1f,%.1f) merge_dst=(%.1f,%.1f,%.1f,%.1f) merge_size=%.0fx%.0f "
								 "src_uv=(%.4f,%.4f,%.4f,%.4f) draw_rect=(%.1f,%.1f,%.1f,%.1f) window=%dx%d",
				static_cast<unsigned long long>(frame_no), m.fb_rect.x, m.fb_rect.y, m.fb_rect.z, m.fb_rect.w, m.merge_dst.x,
				m.merge_dst.y, m.merge_dst.z, m.merge_dst.w, m.merge_size.x, m.merge_size.y, m.src_uv.x, m.src_uv.y, m.src_uv.z,
				m.src_uv.w, m.draw_rect.x, m.draw_rect.y, m.draw_rect.z, m.draw_rect.w, m.window_size.x, m.window_size.y);
		}

		GSFrameGenStats::Stats& stats = GSFrameGenStats::Get();

		if (!cur || m.fb_rect.z <= m.fb_rect.x || m.fb_rect.w <= m.fb_rect.y || m.merge_size.x <= 0.0f ||
			m.src_uv.z <= m.src_uv.x || m.src_uv.w <= m.src_uv.y || m.window_size.x <= 0 || m.window_size.y <= 0)
		{
			s_has_previous = false;
			if (verbose)
				GSFrameGenLog::Write("[mv %llu] SKIP: %s", static_cast<unsigned long long>(frame_no),
					cur ? "invalid display mapping" : "no recorded draws");
			stats.total_draws = stats.matched_draws = stats.camera_draws = stats.hud_draws = 0;
			stats.camera_valid = false;
			stats.camera_kind = CameraKind::None;
			return s_output;
		}
		s_output.source_fbp = cur->draws.empty() ? 0 : cur->draws.front().fbp;
		if (new_frame && !cur->draws.empty())
			NoteHotFbp(cur->draws.front().fbp);

		// GS framebuffer pixel -> window pixel (affine, per axis):
		//   merged = dst.xy + (fb - fb_rect.xy) * dst_size / fb_size
		//   window = draw.xy + (merged / merge_size - uv.xy) / uv_size * draw_size
		const auto axis = [](float fb0, float fb1, float dst0, float dst1, float msize, float uv0, float uv1,
							  float dr0, float dr1, float* out_scale, float* out_offset) {
			const float k = (dr1 - dr0) / ((uv1 - uv0) * msize);
			const float s = (dst1 - dst0) / (fb1 - fb0);
			*out_scale = s * k;
			*out_offset = dr0 + (dst0 - fb0 * s) * k - uv0 * (dr1 - dr0) / (uv1 - uv0);
		};
		float scale_x, scale_y, offset_x, offset_y;
		axis(m.fb_rect.x, m.fb_rect.z, m.merge_dst.x, m.merge_dst.z, m.merge_size.x, m.src_uv.x, m.src_uv.z,
			m.draw_rect.x, m.draw_rect.z, &scale_x, &offset_x);
		axis(m.fb_rect.y, m.fb_rect.w, m.merge_dst.y, m.merge_dst.w, m.merge_size.y, m.src_uv.y, m.src_uv.w,
			m.draw_rect.y, m.draw_rect.w, &scale_y, &offset_y);
		const auto to_window = [&](const GSVector2& p) {
			return GSVector2(p.x * scale_x + offset_x, p.y * scale_y + offset_y);
		};

		const GSVector2 inv_window(2.0f / static_cast<float>(m.window_size.x), 2.0f / static_cast<float>(m.window_size.y));

		// A repeated frame is matched with itself (zero motion) instead of resetting the history.
		const Frame* prevf = new_frame ? &s_previous : &s_current;
		const bool can_match = new_frame ? s_has_previous : true;
		double motion_sum = 0.0;
		u32 motion_samples = 0;

		// ---- 1. Match every 3D draw with the previous frame. ----
		const u64 t_setup = Common::Timer::GetCurrentValue();
		// The recording thread usually indexed prevf already (it was on screen while this frame came in).
		static PrevByKey s_local_index;
		const bool reuse_index = can_match && prevf->serial != 0 && s_spec_index_serial == prevf->serial;
		if (can_match && !reuse_index)
			BuildPrevIndex(*prevf, s_local_index);
		const PrevByKey& prev_by_key = reuse_index ? s_spec_index : s_local_index;
		std::vector<bool> prev_used;
		if (can_match)
			prev_used.assign(prevf->draws.size(), false);

		std::vector<const Draw*> matches(cur->draws.size(), nullptr);
		std::vector<u8> rejected(cur->draws.size(), 0); // 1 = count, 2 = outlier: retried by texture coordinates
		std::vector<u8> rej_reason(cur->draws.size(), 0); // 1 count, 2 outlier, 3 no key, 4 distance (stats only)
		u32 last3d = 0;
		bool any3d = false;

		const float max_d2 = s_tuning.match_distance * s_tuning.match_distance;
		const auto try_match = [&](size_t di, bool respect_used) {
			return TryMatch(*cur, cur->draws[di], *prevf, prev_by_key, respect_used ? &prev_used : nullptr);
		};

		// The recording thread usually ran the whole greedy match already (Rematch/Speculate): take it as is. Else every
		// draw's best candidate ignoring what the others take, on the workers; in draw order afterwards a candidate
		// nobody took yet is what the greedy pass would pick, the rest searches again (same result as a sequential pass).
		const bool streamed = can_match && prevf->serial != 0 && cur->spec_used_serial == prevf->serial &&
		                      cur->spec_draws == cur->num3d;
		std::vector<MatchTry> tries;
		u32 spec_used = 0, dbg_retries = 0;
		std::atomic<u32> dbg_uv_live{0}, dbg_uv_spec{0}, dbg_uv_jobs{0};
		if (can_match)
		{
			tries.resize(cur->draws.size());
			if (streamed)
			{
				for (size_t di = 0; di < cur->draws.size(); di++)
				{
					const Draw& d = cur->draws[di];
					if (!d.is3d)
						continue;
					MatchTry& t = tries[di];
					t.match = (d.spec_flags & 1) ? &prevf->draws[d.spec_idx] : nullptr;
					t.idx = d.spec_idx;
					t.any_key = (d.spec_flags & 2) != 0;
					t.any_count = (d.spec_flags & 4) != 0;
					t.best_dist = d.spec_dist;
					spec_used++;
				}
			}
			else
			{
				const size_t n = cur->draws.size();
				const size_t mchunks = std::max<size_t>(1, std::min<size_t>(Workers::Get().Threads() + 1, n / 64));
				Workers::Get().ParallelFor(mchunks, [&](size_t c) {
					for (size_t di = n * c / mchunks, e = n * (c + 1) / mchunks; di < e; di++)
					{
						if (cur->draws[di].is3d)
							tries[di] = try_match(di, false);
					}
				});
			}
		}
		s_output.matched_streamed = spec_used;
		const u64 t_tries = Common::Timer::GetCurrentValue();

		for (size_t di = 0; di < cur->draws.size(); di++)
		{
			const Draw& d = cur->draws[di];
			if (!d.is3d)
				continue;
			last3d = static_cast<u32>(di);
			any3d = true;
			s_output.total_draws++;
			if (!can_match)
				continue;

			MatchTry t = tries[di];
			// The greedy search can only differ when the nearest candidate is taken, or when every candidate with the
			// same vertex count was too far (taken ones then don't count for the rejection reason).
			if (!streamed && ((t.best_dist < max_d2) ? prev_used[t.idx] : t.any_count))
			{
				t = try_match(di, true);
				dbg_retries++;
			}
			if (t.match)
			{
				prev_used[t.idx] = true;
				s_output.matched_draws++;
				matches[di] = t.match;
			}
			else if (t.any_count && t.best_dist < max_d2)
			{
				s_output.rej_outlier++;
				rejected[di] = 2;
				rej_reason[di] = 2;
			}
			else if (!t.any_key)
			{
				s_output.rej_no_key++;
				rej_reason[di] = 3;
			}
			else if (!t.any_count)
			{
				s_output.rej_count++;
				rejected[di] = 1;
				rej_reason[di] = 1;
			}
			else
			{
				s_output.rej_distance++;
				rej_reason[di] = 4;
			}
		}

		const u64 t_greedy = Common::Timer::GetCurrentValue();
		// ---- 2. Camera estimate from (a regular subsample of) the matched vertices. ----
		// Runs on a worker thread during passes 1b and 1c and while the matched geometry is emitted below: it only uses the
		// full matches found so far.
		CameraResult cam;
		std::vector<Sample> samples;
		double camera_ms = 0.0;
		const bool want_camera = can_match && new_frame;
		if (want_camera)
		{
			constexpr size_t MAX_CAMERA_INPUT = 4096;
			size_t matched_vertices = 0;
			for (size_t di = 0; di < cur->draws.size(); di++)
				matched_vertices += matches[di] ? cur->draws[di].count : 0;
			const size_t stride = std::max<size_t>(1, (matched_vertices + MAX_CAMERA_INPUT - 1) / MAX_CAMERA_INPUT);
			samples.reserve(std::min(matched_vertices, MAX_CAMERA_INPUT + 1));
			size_t n = 0;
			for (size_t di = 0; di < cur->draws.size(); di++)
			{
				const Draw* match = matches[di];
				if (!match)
					continue;
				const Draw& d = cur->draws[di];
				for (u32 i = 0; i < d.count; i++, n++)
				{
					if (n % stride == 0)
						samples.push_back({cur->positions[d.first + i], prevf->positions[match->first + i], cur->depth[d.first + i],
							cur->q[d.first + i]});
				}
			}
		}
		const GSVector4 fb_rect = m.fb_rect;
		Workers::Task camera_task;
		if (want_camera)
		{
			camera_task = Workers::Get().Async([&cam, &samples, &camera_ms, fb_rect]() {
				const u64 t0 = Common::Timer::GetCurrentValue();
				cam = EstimateCamera(samples, fb_rect);
				camera_ms = Common::Timer::ConvertValueToMilliseconds(Common::Timer::GetCurrentValue() - t0);
			});
		}

		// ---- 1b. Draws whose vertex list changed: pair vertices by texture coordinates. ----
		// After all full matches, so they keep priority over the previous draws. The previous draw is the nearest
		// unused one with the same signature (bounding box centers: the centroid moves when vertices come and go).
		static std::vector<GSVector2> s_partial_prev;
		s_partial_prev.clear();
		std::vector<u32> partial_first(cur->draws.size(), 0xFFFFFFFFu);
		if (can_match && !s_lean && !cur->uv.empty() && !prevf->uv.empty())
		{
			struct Job
			{
				u32 draw;
				u32 cand[2];
				u32 ncand;
				GSVector2 ref;
				s32 chosen = -1;
				std::vector<GSVector2> out;
			};
			static std::vector<Job> s_jobs; // keeps the 'out' buffers between frames
			size_t njobs = 0;
			const float max_d2 = s_tuning.match_distance * s_tuning.match_distance;
			std::vector<std::pair<float, u32>> cands;
			for (size_t di = 0; di < cur->draws.size(); di++)
			{
				if (!rejected[di])
					continue;
				const Draw& d = cur->draws[di];
				const GSVector2 center((d.bbox.x + d.bbox.z) * 0.5f, (d.bbox.y + d.bbox.w) * 0.5f);
				const GSVector2 predicted = PredictPrev(s_predictions[s_prediction.load(std::memory_order_acquire)], d, center);
				cands.clear();
				const auto [begin, end] = prev_by_key.equal_range(d.key);
				for (auto it = begin; it != end; ++it)
				{
					if (prev_used[it->second])
						continue;
					const Draw& p = prevf->draws[it->second];
					if (p.count * 2 < d.count || d.count * 2 < p.count) // clipping/LOD changes, not another object
						continue;
					const float dist = Travel2(GSVector2((p.bbox.x + p.bbox.z) * 0.5f, (p.bbox.y + p.bbox.w) * 0.5f), center, predicted);
					if (dist < max_d2)
						cands.emplace_back(dist, it->second);
				}
				if (cands.empty())
					continue;
				// Reference motion: the nearest fully matched draws in draw order (parts of the same model are drawn
				// together). No neighbour, no pairing.
				GSVector2 ref(0.0f, 0.0f);
				u32 refs = 0;
				for (size_t k = 1; k <= 6 && refs < 2; k++)
				{
					for (const size_t n : {di - k, di + k})
					{
						if (n >= cur->draws.size() || !matches[n])
							continue;
						const Draw& nd = cur->draws[n];
						ref.x += matches[n]->centroid.x - nd.centroid.x;
						ref.y += matches[n]->centroid.y - nd.centroid.y;
						refs++;
					}
				}
				if (!refs)
					continue;
				std::sort(cands.begin(), cands.end());
				if (s_jobs.size() <= njobs)
					s_jobs.emplace_back();
				Job& j = s_jobs[njobs++];
				j.draw = static_cast<u32>(di);
				j.ncand = static_cast<u32>(std::min<size_t>(2, cands.size()));
				for (u32 c = 0; c < j.ncand; c++)
					j.cand[c] = cands[c].second;
				j.ref = GSVector2(ref.x / refs, ref.y / refs);
				j.chosen = -1;
			}

			const float dev = std::min(s_tuning.vertex_deviation, 16.0f);
			const size_t pchunks = std::max<size_t>(1, std::min<size_t>(Workers::Get().Threads() + 1, njobs / 8));
			dbg_uv_jobs = static_cast<u32>(njobs);
			Workers::Get().ParallelFor(pchunks, [&](size_t c) {
				for (size_t k = njobs * c / pchunks, e = njobs * (c + 1) / pchunks; k < e; k++)
				{
					Job& j = s_jobs[k];
					const Draw& d = cur->draws[j.draw];
					for (u32 n = 0; n < j.ncand && j.chosen < 0; n++)
					{
						const SpecUV* su = nullptr;
						if (streamed)
						{
							for (u32 k = 0; k < d.spec_uv_n && !su; k++)
							{
								if (cur->spec_uv[d.spec_uv_first + k].cand == j.cand[n])
									su = &cur->spec_uv[d.spec_uv_first + k];
							}
						}
						(su ? dbg_uv_spec : dbg_uv_live)++;
						if (su)
						{
							if (su->ok && AgreesWithRef(su->median, j.ref))
							{
								j.out.assign(cur->spec_uv_pos.begin() + su->out_first, cur->spec_uv_pos.begin() + su->out_first + d.count);
								j.chosen = static_cast<s32>(j.cand[n]);
							}
						}
						else if (PairByUV(*cur, d, *prevf, prevf->draws[j.cand[n]], dev, j.ref, j.out))
						{
							j.chosen = static_cast<s32>(j.cand[n]);
						}
					}
				}
			});

			// In draw order; two draws paired with the same previous draw: the first one keeps it.
			for (size_t k = 0; k < njobs; k++)
			{
				const Job& j = s_jobs[k];
				if (j.chosen < 0 || prev_used[j.chosen])
					continue;
				prev_used[j.chosen] = true;
				const Draw& d = cur->draws[j.draw];
				partial_first[j.draw] = static_cast<u32>(s_partial_prev.size());
				s_partial_prev.insert(s_partial_prev.end(), j.out.begin(), j.out.begin() + d.count);
				s_output.matched_draws++;
				s_output.matched_uv++;
				if (rejected[j.draw] == 1)
					s_output.rej_count--;
				else
					s_output.rej_outlier--;
			}
		}

		// ---- 1c. Multi-pass materials: a draw that repeats the vertices of a matched draw (reflection or detail pass of
		// the same mesh) moves like it. Same vertex count and bit-identical positions, looked up by a hash of three of
		// them. Needs proper testing in games that redraw a mesh with changes.
		std::vector<u8> is_sibling;
		if (can_match)
		{
			const auto pos_key = [&](const Draw& d) {
				const GSVector2* pp = cur->positions.data() + d.first;
				u64 h = 1469598103934665603ull ^ d.count;
				for (const u32 i : {0u, d.count / 2, d.count - 1})
				{
					u64 bits;
					std::memcpy(&bits, &pp[i], sizeof(bits));
					h = (h ^ bits) * 1099511628211ull;
				}
				return h;
			};
			std::unordered_map<u64, u32> by_pos;
			by_pos.reserve(cur->draws.size());
			for (size_t di = 0; di < cur->draws.size(); di++)
			{
				const Draw& d = cur->draws[di];
				if (d.is3d && d.count && (matches[di] || partial_first[di] != 0xFFFFFFFFu))
					by_pos.emplace(pos_key(d), static_cast<u32>(di));
			}
			if (!by_pos.empty())
			{
				for (size_t di = 0; di < cur->draws.size(); di++)
				{
					const Draw& d = cur->draws[di];
					if (!d.is3d || !d.count || matches[di] || partial_first[di] != 0xFFFFFFFFu)
						continue;
					const auto it = by_pos.find(pos_key(d));
					if (it == by_pos.end())
						continue;
					const Draw& sd = cur->draws[it->second];
					if (sd.count != d.count || std::memcmp(cur->positions.data() + sd.first, cur->positions.data() + d.first,
												   sizeof(GSVector2) * d.count) != 0)
						continue;
					matches[di] = matches[it->second];
					partial_first[di] = partial_first[it->second];
					if (is_sibling.empty())
						is_sibling.assign(cur->draws.size(), 0);
					is_sibling[di] = 1;
					s_output.matched_draws++;
					s_output.matched_sibling++;
					switch (rej_reason[di])
					{
						case 1:
							s_output.rej_count--;
							break;
						case 2:
							s_output.rej_outlier--;
							break;
						case 3:
							s_output.rej_no_key--;
							break;
						case 4:
							s_output.rej_distance--;
							break;
						default:
							break;
					}
				}
			}
		}

		const u64 t_matched = Common::Timer::GetCurrentValue();

		// ---- 3. Vertex layout: [background grid][3D geometry in draw order]. ----
		// The grid is reserved up front (the camera result is not known yet) and dropped if there is none.
		constexpr u32 GX = 32, GY = 18;
		const u32 grid_vertices = want_camera ? GX * GY * 6 : 0;
		struct DrawOut
		{
			u32 draw; // index into cur->draws
			u32 first; // first output vertex
		};
		std::vector<DrawOut> outs;
		outs.reserve(cur->draws.size());
		u32 total = grid_vertices;
		if (grid_vertices)
			s_output.batches.push_back({0, grid_vertices, false});
		for (size_t di = 0; di < cur->draws.size(); di++)
		{
			const Draw& d = cur->draws[di];
			if (!d.is3d)
				continue;
			if (s_output.batches.size() <= (grid_vertices ? 1u : 0u) || s_output.batches.back().depth_test != d.depth_test)
				s_output.batches.push_back({total, 0, d.depth_test});
			outs.push_back({static_cast<u32>(di), total});
			total += d.count;
			s_output.batches.back().vertex_count += d.count;
		}
		s_output.vertices.resize(total);
		OutVertex* const out_v = s_output.vertices.data();

		// Window-space writers (camera estimates, extras) go back to GS pixels: the mapping is affine per axis.
		s_output.gs_to_window = GSVector4(scale_x, scale_y, offset_x, offset_y);
		const float inv_sx = 1.0f / scale_x, inv_sy = 1.0f / scale_y;
		const auto make_vertex = [&](OutVertex& v, const GSVector2& win, float depth, const GSVector2& mv, u32 color) {
			v.cur = GSVector2((win.x - offset_x) * inv_sx, (win.y - offset_y) * inv_sy);
			v.prev = GSVector2(v.cur.x + mv.x * inv_sx, v.cur.y + mv.y * inv_sy);
			v.depth = std::clamp(depth, 0.0f, 1.0f);
			v.c = color;
		};

		// ---- 3a. Geometry: matched motion now (in parallel), unmatched waits for the camera. ----
		struct ChunkStats
		{
			double sum = 0.0;
			u32 samples = 0;
			float max = 0.0f;
		};
		// Chunks of about the same number of vertices (outs[k].first is the running vertex count): a few huge
		// draws (terrain) otherwise keep one worker busy while the others wait.
		const size_t chunks = std::max<size_t>(1, std::min<size_t>(Workers::Get().Threads() + 1, outs.size() / 16));
		std::vector<size_t> chunk_begin(chunks + 1, outs.size());
		{
			const u32 geo_first = grid_vertices, geo_total = total - grid_vertices;
			for (size_t c = 0; c < chunks; c++)
			{
				const u32 target = geo_first + static_cast<u32>(static_cast<u64>(geo_total) * c / chunks);
				chunk_begin[c] = static_cast<size_t>(std::lower_bound(outs.begin(), outs.end(), target,
														 [](const DrawOut& o, u32 t) { return o.first < t; }) -
													 outs.begin());
			}
		}
		std::vector<ChunkStats> chunk_stats(chunks);
		Workers::Get().ParallelFor(chunks, [&](size_t c) {
			ChunkStats& cs = chunk_stats[c];
			const size_t begin = chunk_begin[c], end = chunk_begin[c + 1];
			for (size_t k = begin; k < end; k++)
			{
				const Draw& d = cur->draws[outs[k].draw];
				const Draw* match = matches[outs[k].draw];
				const u32 pf = partial_first[outs[k].draw];
				OutVertex* v = out_v + outs[k].first;
				const GSVector2* cp = cur->positions.data() + d.first;
				const float* cd = cur->depth.data() + d.first;
				if (match || pf != 0xFFFFFFFFu)
				{
					// Motion vectors point from the current frame to the previous one (window pixels after the shader).
					const GSVector2* pp = match ? (prevf->positions.data() + match->first) : (s_partial_prev.data() + pf);
					for (u32 i = 0; i < d.count; i++)
					{
						v[i].cur = cp[i];
						v[i].prev = pp[i];
						v[i].depth = std::clamp(cd[i], 0.0f, 1.0f);
						v[i].c = 0xFFFFFFFFu; // COVERAGE_MATCHED
					}
					// Motion statistics (log / overlay) from every 8th vertex.
					for (u32 i = 0; i < d.count; i += 8)
					{
						const float mx = (pp[i].x - cp[i].x) * scale_x, my = (pp[i].y - cp[i].y) * scale_y;
						const float len = std::sqrt(mx * mx + my * my);
						cs.sum += len;
						cs.samples++;
						cs.max = std::max(cs.max, len);
					}
				}
				else
				{
					for (u32 i = 0; i < d.count; i++)
					{
						v[i].cur = cp[i];
						v[i].prev = cp[i];
						v[i].depth = std::clamp(cd[i], 0.0f, 1.0f);
						v[i].c = 0x80808080u; // COVERAGE_UNMATCHED
					}
				}
			}
		});
		for (const ChunkStats& cs : chunk_stats)
		{
			motion_sum += cs.sum;
			motion_samples += cs.samples;
			s_output.max_motion_px = std::max(s_output.max_motion_px, cs.max);
		}

		const u64 t_wait = Common::Timer::GetCurrentValue();
		camera_task.Wait();
		const u64 t_camera = Common::Timer::GetCurrentValue(); // time spent waiting for the camera after the emission
		s_output.camera_kind = cam.kind;
		s_output.camera_valid = (cam.kind != CameraKind::None);
		s_output.camera_samples = cam.samples;
		s_output.camera_inliers = cam.inliers;

		// Previous position of a pixel under the camera estimate. background = no geometry (sky).
		const auto camera_prev = [&](const GSVector2& fb, float depth, float q, bool background) {
			if (cam.kind != CameraKind::Parallax)
				return cam.model.Apply(fb);
			double rho = -1.0;
			if (cam.rho_from_depth)
				rho = (background ? cam.depth_far : depth) / cam.depth_median;
			else if (background)
				rho = 0.0;
			else if (q > 0.0f && cam.rho_median_q > 0.0f)
				rho = q / cam.rho_median_q;
			else if (cam.depth_to_rho_valid)
				rho = std::max(0.0, cam.depth_to_rho_a + cam.depth_to_rho_b * depth);
			if (rho >= 0.0)
				return cam.model.Apply(fb, rho);
			return cam.homography_valid ? cam.homography.Apply(fb) : cam.model.Apply(fb);
		};

		if (new_frame && cam.kind != CameraKind::None)
		{
			const u32 slot = (s_prediction.load(std::memory_order_relaxed) + 1) % s_predictions.size();
			Prediction& p = s_predictions[slot];
			std::copy(std::begin(cam.model.h), std::end(cam.model.h), p.h);
			std::copy(std::begin(cam.model.tau), std::end(cam.model.tau), p.tau);
			p.parallax = cam.kind == CameraKind::Parallax;
			p.q_ref = cam.rho_median_q;
			p.depth_ref = cam.rho_from_depth ? cam.depth_median : 0.0f;
			p.valid = true;
			s_prediction.store(slot, std::memory_order_release);
		}

		// A draw with several possible partners whose match contradicts a good camera estimate by a lot, and that did not
		// stay in place on screen either (the player does), was paired with another instance: it takes the camera's motion.
		// Needs proper testing with fast objects that share their texture with others.
		if (new_frame && can_match && s_output.camera_valid && cam.inliers * 10 >= cam.samples * 8)
		{
			constexpr float MAX_DEVIATION2 = 20.0f * 20.0f, IN_PLACE2 = 8.0f * 8.0f; // GS pixels
			for (size_t di = 0; di < cur->draws.size(); di++)
			{
				const Draw& d = cur->draws[di];
				const Draw* match = matches[di];
				if (!match || partial_first[di] != 0xFFFFFFFFu)
					continue;
				const float tx = match->centroid.x - d.centroid.x, ty = match->centroid.y - d.centroid.y;
				if (tx * tx + ty * ty < IN_PLACE2)
					continue;
				const GSVector2 e = camera_prev(d.centroid, d.z_mid, d.q_mid, false);
				const float dx = e.x - match->centroid.x, dy = e.y - match->centroid.y;
				if (dx * dx + dy * dy < MAX_DEVIATION2)
					continue;
				// Only if the right partner is there: another candidate close to where the camera says. Without one the
				// estimate itself is wrong for this draw (a close, fast part of the scene) and the match is the better guess.
				bool other = false;
				const auto [begin, end] = prev_by_key.equal_range(d.key);
				for (auto it = begin; it != end && !other; ++it)
				{
					const Draw& c = prevf->draws[it->second];
					const float cx = e.x - c.centroid.x, cy = e.y - c.centroid.y;
					other = &c != match && c.count == d.count && cx * cx + cy * cy < IN_PLACE2;
				}
				if (!other)
					continue;
				matches[di] = nullptr;
				s_output.matched_draws--;
				s_output.rej_outlier++;
			}
		}

		// Per-pixel camera (see Output::pixel_camera): the same rho as camera_prev, or < 0 when camera_prev would
		// fall back to the rotation-only model (that draw then keeps the per-vertex motion).
		const bool pixel_camera = s_output.camera_valid;
		const auto camera_rho = [&](float depth, float q, bool background) -> double {
			if (cam.kind != CameraKind::Parallax)
				return 0.0; // homography only: tau is zero
			if (cam.rho_from_depth)
				return (background ? cam.depth_far : depth) / cam.depth_median;
			if (background)
				return 0.0;
			if (q > 0.0f && cam.rho_median_q > 0.0f)
				return q / cam.rho_median_q;
			if (cam.depth_to_rho_valid)
				return std::max(0.0, cam.depth_to_rho_a + cam.depth_to_rho_b * depth);
			return -1.0;
		};
		// rho rides in the motion slot (the shader sees t.x = rho), red = 1 flags it (alpha keeps the coverage).
		const auto make_rho_vertex = [&](OutVertex& v, const GSVector2& win, float depth, double rho, u32 coverage) {
			make_vertex(v, win, depth, GSVector2(static_cast<float>(rho), 0.0f), coverage | 0xFFu);
		};
		if (pixel_camera)
		{
			s_output.pixel_camera = true;
			for (int r = 0; r < 3; r++)
			{
				for (int k = 0; k < 3; k++)
					s_output.cam_model[r * 4 + k] = static_cast<float>(cam.model.h[r * 3 + k]);
				s_output.cam_model[r * 4 + 3] = static_cast<float>(cam.model.tau[r]);
			}
		}

		// ---- 3b. Background grid, at the farthest depth, drawn first without depth test. ----
		if (grid_vertices)
		{
			if (!s_output.camera_valid)
			{
				s_output.batches.front().vertex_count = 0;
			}
			else
			{
				OutVertex* v = out_v;
				const auto grid_vertex = [&](u32 ix, u32 iy) {
					const GSVector2 fb(m.fb_rect.x + (m.fb_rect.z - m.fb_rect.x) * ix / GX,
						m.fb_rect.y + (m.fb_rect.w - m.fb_rect.y) * iy / GY);
					const GSVector2 win = to_window(fb);
					if (pixel_camera)
					{
						make_rho_vertex(*v++, win, 0.0f, camera_rho(0.0f, -1.0f, true), 0x40404000u); // COVERAGE_CAMERA_BACKGROUND
						return;
					}
					const GSVector2 prev = to_window(camera_prev(fb, 0.0f, -1.0f, true));
					make_vertex(*v++, win, 0.0f, GSVector2(prev.x - win.x, prev.y - win.y), 0x40404040u); // COVERAGE_CAMERA_BACKGROUND
				};
				for (u32 y = 0; y < GY; y++)
				{
					for (u32 x = 0; x < GX; x++)
					{
						grid_vertex(x, y);
						grid_vertex(x + 1, y);
						grid_vertex(x, y + 1);
						grid_vertex(x + 1, y);
						grid_vertex(x + 1, y + 1);
						grid_vertex(x, y + 1);
					}
				}
			}
		}

		// ---- 3c. Unmatched geometry gets the camera motion. ----
		if (s_output.camera_valid)
		{
			// On the workers: in heavy scenes this serial loop took the GS thread close to 1 ms.
			std::atomic<u32> n_cam{0};
			Workers::Get().ParallelFor(chunks, [&](size_t chunk) {
				for (size_t oi = chunk_begin[chunk]; oi < chunk_begin[chunk + 1]; oi++)
				{
					const DrawOut& o = outs[oi];
					if (matches[o.draw] || partial_first[o.draw] != 0xFFFFFFFFu)
						continue;
					const Draw& d = cur->draws[o.draw];
					n_cam++;
					OutVertex* v = out_v + o.first;
					if (pixel_camera)
					{
						bool ok = true;
						for (u32 i = 0; i < d.count && ok; i++)
							ok = camera_rho(cur->depth[d.first + i], cur->q[d.first + i], false) >= 0.0;
						if (ok)
						{
							for (u32 i = 0; i < d.count; i++)
							{
								const float z = cur->depth[d.first + i];
								make_rho_vertex(v[i], to_window(cur->positions[d.first + i]), z, camera_rho(z, cur->q[d.first + i], false),
									0xBFBFBF00u); // COVERAGE_CAMERA_GEOMETRY (estimated)
							}
							continue;
						}
					}
					for (u32 i = 0; i < d.count; i++)
					{
						const GSVector2& fb_pos = cur->positions[d.first + i];
						const GSVector2 cur_px = to_window(fb_pos);
						const GSVector2 prev_px = to_window(camera_prev(fb_pos, cur->depth[d.first + i], cur->q[d.first + i], false));
						make_vertex(v[i], cur_px, cur->depth[d.first + i], GSVector2(prev_px.x - cur_px.x, prev_px.y - cur_px.y),
							0xBFBFBFBFu); // COVERAGE_CAMERA_GEOMETRY (estimated)
					}
				}
			});
			s_output.camera_draws += n_cam;
		}
		(void)t_wait;

		// ---- HUD detection: 2D draws after the last 3D draw (for the log / overlay). ----
		// The HUD itself is handled by XeFG from the HUD-less color captured at the 3D -> 2D
		// transition (see GSRendererHW), not with motion vectors.
		u32 hud_2d_before = 0, hud_2d_after = 0, hud_too_big = 0, hud_offscreen = 0;
		if (any3d)
		{
			const float fb_area = (m.fb_rect.z - m.fb_rect.x) * (m.fb_rect.w - m.fb_rect.y);
			for (size_t di = 0; di < cur->draws.size(); di++)
			{
				const Draw& d = cur->draws[di];
				if (d.is3d)
					continue;
				if (di < last3d)
				{
					hud_2d_before++;
					continue;
				}
				hud_2d_after++;
				const float x0 = std::max(d.bbox.x, m.fb_rect.x), y0 = std::max(d.bbox.y, m.fb_rect.y);
				const float x1 = std::min(d.bbox.z, m.fb_rect.z), y1 = std::min(d.bbox.w, m.fb_rect.w);
				if (x1 <= x0 || y1 <= y0)
					hud_offscreen++;
				else if ((x1 - x0) * (y1 - y0) > fb_area * s_tuning.hud_area_fraction)
					hud_too_big++;
				else
					s_output.hud_draws++;
			}
		}
		// Window rectangle of the framebuffer, for mapping the HUD-less capture.
		{
			const GSVector2 a = to_window(GSVector2(m.fb_rect.x, m.fb_rect.y));
			const GSVector2 b = to_window(GSVector2(m.fb_rect.z, m.fb_rect.w));
			s_output.fb_rect = m.fb_rect;
			s_output.fb_window_rect = GSVector4(a.x, a.y, b.x, b.y);
		}
		s_output.camera_ms = static_cast<float>(camera_ms);

		const u64 t_end = Common::Timer::GetCurrentValue();
		s_output.valid = !s_output.vertices.empty();
		// No previous frame or a big drop in matches usually means a scene cut.
		s_output.reset_history = !can_match ||
		                         (s_output.total_draws >= 16 && s_output.matched_draws * 8 < s_output.total_draws);
		s_output.avg_motion_px = motion_samples ? static_cast<float>(motion_sum / motion_samples) : 0.0f;
		const float angle = s_output.camera_valid ? cam.model.RotationDegrees() : 0.0f;
		if (new_frame && s_output.camera_valid)

			stats.total_draws = s_output.total_draws;
		stats.matched_draws = s_output.matched_draws;
		stats.camera_draws = s_output.camera_draws;
		stats.hud_draws = s_output.hud_draws;
		stats.avg_motion_px = s_output.avg_motion_px;
		stats.camera_valid = s_output.camera_valid;
		stats.camera_kind = cam.kind;
		stats.camera_inliers = s_output.camera_inliers;
		stats.camera_samples = s_output.camera_samples;
		stats.camera_angle_deg = angle;
		stats.reset_history = s_output.reset_history;
		stats.frame_vsyncs = s_frame_period;

		if (verbose)
		{
			GSFrameGenLog::Write("[mv %llu] src fbp=0x%X%s%s period=%u vsyncs draws=%u matched=%u uv=%u siblings=%u camera=%u%s (no_key=%u count=%u dist=%u outlier=%u) "
								 "hud=%u verts=%zu batches=%zu motion avg=%.2fpx max=%.2fpx reset=%d scale=(%.4f,%.4f) offset=(%.2f,%.2f)",
				static_cast<unsigned long long>(frame_no), s_output.source_fbp, used_fallback ? " (fallback)" : "",
				new_frame ? "" : " SAME_FRAME", s_frame_period, s_output.total_draws, s_output.matched_draws, s_output.matched_uv,
				s_output.matched_sibling, s_output.camera_draws, s_output.pixel_camera ? " per-pixel" : "", s_output.rej_no_key,
				s_output.rej_count, s_output.rej_distance, s_output.rej_outlier, s_output.hud_draws, s_output.vertices.size(),
				s_output.batches.size(), s_output.avg_motion_px, s_output.max_motion_px, s_output.reset_history ? 1 : 0, scale_x,
				scale_y, offset_x, offset_y);
			GSFrameGenLog::Write("[mv %llu] cpu: drain=%.2fms match=%.2fms (setup %.2f tries %.2f greedy %.2f/%u retries uv %.2f/%u jobs %u live %u ahead, streamed %u of %u) camera=%.2fms (worker) | emit+wait=%.2fms camera-dependent=%.2fms | "
								 "%u worker threads, %zu vertices",
				static_cast<unsigned long long>(frame_no), Common::Timer::ConvertValueToMilliseconds(t_start - t_drain),
				Common::Timer::ConvertValueToMilliseconds(t_matched - t_start), Common::Timer::ConvertValueToMilliseconds(t_setup - t_start),
				Common::Timer::ConvertValueToMilliseconds(t_tries - t_setup), Common::Timer::ConvertValueToMilliseconds(t_greedy - t_tries), dbg_retries,
				Common::Timer::ConvertValueToMilliseconds(t_matched - t_greedy), dbg_uv_jobs.load(), dbg_uv_live.load(), dbg_uv_spec.load(), s_output.matched_streamed, s_output.total_draws, camera_ms,
				Common::Timer::ConvertValueToMilliseconds(t_camera - t_matched), Common::Timer::ConvertValueToMilliseconds(t_end - t_camera),
				Workers::Get().Threads(), s_output.vertices.size());
			GSFrameGenLog::Write("[mv %llu] hud: last 3D draw #%u of %zu, 2D draws before=%u after=%u (too big=%u offscreen=%u, used=%u)",
				static_cast<unsigned long long>(frame_no), last3d, cur->draws.size(), hud_2d_before, hud_2d_after, hud_too_big,
				hud_offscreen, s_output.hud_draws);
			if (new_frame)
			{
				const double* h = cam.model.h;
				const double* t = cam.model.tau;
				GSFrameGenLog::Write("[mv %llu] camera model=%s inliers=%u/%u rot=%.3fdeg | q_valid=%u q p10/50/90=%.4g/%.4g/%.4g "
									 "depth p10/90=%.6f/%.6f depth~rho r2=%.3f | all-depth inliers: rotation=%u 3d(Q)=%u 3d(Z)=%u of %u rho=%s | H=[%.5f %.5f %.3f; %.5f %.5f %.3f; "
									 "%.7f %.7f %.3f] tau=(%.3f %.3f %.6f)",
					static_cast<unsigned long long>(frame_no), CameraKindName(cam.kind), cam.inliers, cam.samples, angle,
					cam.rho_valid, cam.q_p10, cam.rho_median_q, cam.q_p90, cam.depth_p10, cam.depth_p90, cam.depth_rho_r2, cam.eval_inliers_h, cam.eval_inliers_p, cam.eval_inliers_pz, cam.eval_samples,
					cam.kind != CameraKind::Parallax ? "-" : (cam.rho_from_depth ? "Z" : "Q"),
					h[0], h[1], h[2], h[3], h[4], h[5], h[6], h[7], h[8], t[0], t[1], t[2]);
			}
		}

		return s_output;
	}

	void Shutdown()
	{
		Reset();
		Recorder& recorder = R();
		if (recorder.started)
		{
			{
				std::lock_guard lock(recorder.mutex);
				recorder.stop = true;
			}
			recorder.work_cv.notify_all();
			recorder.thread.join();
			recorder.started = false;
			recorder.stop = false;
			recorder.pool.clear();
			recorder.current.reset();
		}
		Workers::Shutdown();
	}

	void Reset()
	{
		if (!std::exchange(s_recording, false))
			return;
		ClearFrames();
		ResetAutoMode();
		s_output = {};
		GSFrameGenLog::Write("[mv] Reset (renderer reset / savestate)");
	}
} // namespace GSMotionVectors

namespace GSFrameGenStats
{
	Stats& Get()
	{
		static Stats s_stats;
		return s_stats;
	}
} // namespace GSFrameGenStats
