// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "GSTextureCache.h"
#include <bit>
#include "common/ScopedGuard.h"
#include "GSTextureReplacements.h"
#include "GSRendererHW.h"
#include "GS/GSState.h"
#include "GS/GSGL.h"
#include "GS/GSPerfMon.h"
#include "GS/GSUtil.h"
#include "GS/GSXXH.h"

#include "common/Console.h"
#include "common/BitUtils.h"
#include "common/HashCombine.h"
#include "common/SmallString.h"
#include "common/StringUtil.h"

#include "fmt/format.h"

#include <algorithm>
#include <array>
#include <memory>
#include <cinttypes>
#include <math.h>

#ifdef __APPLE__
#include <stdlib.h>
#else
#include <malloc.h>
#endif

std::unique_ptr<GSTextureCache> g_texture_cache;

static constexpr u32 UNSWIZZLE_BUFFER_SIZE = 9u * 1024u * 1024u;
static u8* s_unswizzle_buffer;

/// List of candidates for purging when the hash cache gets too large.
static constexpr u32 NORMAL_HASH_CACHE_AGE = 30;
static std::vector<std::pair<GSTextureCache::HashCacheMap::iterator, s32>> s_hash_cache_purge_list;

static int GetFloorPageDelta(const int block_delta)
{
	constexpr int blocks_per_page = 32;
	const int page_delta = (block_delta >= 0) ? (block_delta / blocks_per_page) : -((-block_delta + blocks_per_page - 1) / blocks_per_page);
	return page_delta;
}

static bool IsDirectXRenderer(const GSRendererType renderer)
{
	bool is_directx = false;

	switch (renderer)
	{
		case GSRendererType::Auto:
		case GSRendererType::Null:
		case GSRendererType::OGL:
		case GSRendererType::SW:
		case GSRendererType::VK:
		case GSRendererType::Metal:
		{
			break;
		}
		case GSRendererType::DX11:
		case GSRendererType::DX12:
		{
			is_directx = true;
			break;
		}
	}

	return is_directx;
}

struct TargetSurfaceDescriptor
{
	int target_type;
	GSTexture::Usage usage;
	GSTexture::Format format;
};

static TargetSurfaceDescriptor GetTargetSurfaceDescriptor(const int type)
{
	switch (type)
	{
		case GSTextureCache::RenderTarget:
		{
			return {GSTextureCache::RenderTarget, GSTexture::FeedbackTarget, GSTexture::Format::Color};
		}
		case GSTextureCache::DepthStencil:
		{
			return {GSTextureCache::DepthStencil, g_gs_device->GetDepthStencilUsage(), GSTexture::Format::DepthStencil};
		}
		default:
		{
			pxFailRel("Invalid texture-cache target type.");
			return {GSTextureCache::DepthStencil, g_gs_device->GetDepthStencilUsage(), GSTexture::Format::DepthStencil};
		}
	}
}

#ifdef PCSX2_DEVBUILD
// We can only set one texture name per command buffer, which would break our fancy texture cache RT/DS/texture naming.
// So, when debug device is enabled, don't reuse any textures that are drawable.
PCSX2_FORCE_INLINE static bool PreferReusedLabelledTexture()
{
	return !GSConfig.UseDebugDevice;
}
#else
PCSX2_FORCE_INLINE static constexpr bool PreferReusedLabelledTexture()
{
	return true;
}
#endif

GSTextureCache::GSTextureCache()
{
	// In theory 4MB is enough but 9MB is safer for overflow (8MB
	// isn't enough in custom resolution)
	// Test: onimusha 3 PAL 60Hz
	s_unswizzle_buffer = static_cast<u8*>(_aligned_malloc(UNSWIZZLE_BUFFER_SIZE, VECTOR_ALIGNMENT));
	pxAssertRel(s_unswizzle_buffer, "Failed to allocate unswizzle buffer");

	m_surface_offset_cache.reserve(S_SURFACE_OFFSET_CACHE_MAX_SIZE);
}

GSTextureCache::~GSTextureCache()
{
	RemoveAll(true, true, true);

	s_hash_cache_purge_list = {};
	_aligned_free(s_unswizzle_buffer);
}

void GSTextureCache::CopySnapshotVRAM(u8* destination)
{
	GSLocalMemory& memory = g_gs_renderer->m_mem;
	std::vector<Target*> pending;
	for (const int type : {DepthStencil, RenderTarget})
	{
		for (Target* const target : m_dst[type])
		{
			if (!target->m_drawn_since_read.rempty())
			{
				pending.push_back(target);
			}
		}
	}
	if (pending.empty())
	{
		std::memcpy(destination, memory.m_vm8, memory.m_vmsize);
		return;
	}

	// A target and an older interpretation of its pages may coexist.
	// Apply newer writes last. Read() skips CPU-dirty intersections and
	// masks channels that are not owned by this target.
	std::stable_sort(pending.begin(), pending.end(), [](const Target* lhs, const Target* rhs) {
		return lhs->m_last_draw < rhs->m_last_draw;
	});

	// Read() needs wrapped, aligned VRAM. The archive buffer provides
	// neither. Restore the live bytes before resuming emulation.
	const std::unique_ptr<u8[]> original = std::make_unique_for_overwrite<u8[]>(memory.m_vmsize);
	std::memcpy(original.get(), memory.m_vm8, memory.m_vmsize);
	const ScopedGuard restore([&memory, &original]() {
		std::memcpy(memory.m_vm8, original.get(), memory.m_vmsize);
	});
	for (Target* const target : pending)
	{
		Read(target, target->m_drawn_since_read);
	}
	std::memcpy(destination, memory.m_vm8, memory.m_vmsize);
}

void GSTextureCache::ReadbackAll()
{
	for (int type = 0; type < 2; type++)
	{
		for (Target* const t : m_dst[type])
		{
			Read(t, t->m_drawn_since_read);
		}
	}
}

void GSTextureCache::RemoveAll(bool sources, bool targets, bool hash_cache)
{
	InvalidateTemporaryZ();

	if (sources || targets)
	{
		m_src.RemoveAll();
		m_private_index_image.reset();
		m_private_color_images = {};
		m_palette_map.Clear();
		m_source_memory_usage = 0;
	}

	if (targets)
	{
		for (int type = 0; type < 2; type++)
		{
			for (const Target* const t : m_dst[type])
			{
				delete t;
			}

			m_dst[type].clear();
		}

		m_target_heights.clear();
		m_surface_offset_cache.clear();
		m_target_memory_usage = 0;
	}

	if (hash_cache)
	{
		if (m_adaptive_stats.samples || m_adaptive_stats.late_hits || m_adaptive_stats.rejected || m_adaptive_stats.pressure_evictions)
		{
			Console.WriteLnFmt("Adaptive texture cache: {} budget samples, peak sampled cache {} bytes, minimum sampled cap {} bytes, "
			                   "{} late hits, {} admissions declined, {} pressure evictions.",
				m_adaptive_stats.samples, m_adaptive_stats.peak_cache_bytes, m_adaptive_stats.min_cache_budget,
				m_adaptive_stats.late_hits, m_adaptive_stats.rejected, m_adaptive_stats.pressure_evictions);
			m_adaptive_stats = {};
		}
		for (const HashCacheMap::value_type& it : m_hash_cache)
		{
			g_gs_device->Recycle(it.second.texture);
		}

		m_hash_cache.clear();
		m_hash_cache_memory_usage = 0;
		m_hash_cache_replacement_memory_usage = 0;
		m_hash_cache_budget.reset();
		m_budget_sample_countdown = 0;
	}
}

bool GSTextureCache::FullRectDirty(Target* target, u32 rgba_mask)
{
	// One complete dirty rect, not pieces (Add dirty rect function should be able to join these all together).
	if (target->m_dirty.size() == 1 && (rgba_mask & target->m_dirty[0].rgba._u32) == rgba_mask && target->m_valid.rintersect(target->m_dirty[0].r).eq(target->m_valid))
	{
		if (rgba_mask == 0x8 && target->m_TEX0.PSM == PSMCT32)
		{
			target->m_valid_alpha_high = false;
			target->m_valid_alpha_low = false;
			return false;
		}
		return true;
	}

	// Check drawn areas on dst matches.
	if (target->m_was_dst_matched && target->m_dirty.size() == 1 && target->m_drawn_since_read.rintersect(target->m_dirty[0].r).eq(target->m_drawn_since_read))
	{
		return true;
	}

	return false;
}

bool GSTextureCache::FullRectDirty(Target* target)
{
	return FullRectDirty(target, GSUtil::GetChannelMask(target->m_TEX0.PSM));
}

void GSTextureCache::AddDirtyRectTarget(Target* target, GSVector4i rect, u32 psm, u32 bw, RGBAMask rgba, bool req_linear)
{
	bool skipdirty = false;
	bool canskip = true;

	if (rect.rempty())
	{
		return;
	}

	std::vector<GSDirtyRect>::iterator it = target->m_dirty.end();
	while (it != target->m_dirty.begin())
	{
		--it;
		if (it[0].bw == bw && it[0].psm == psm && it[0].rgba._u32 == rgba._u32 && it[0].req_linear == req_linear)
		{
			if (it[0].r.rintersect(rect).eq(rect) && canskip)
			{
				skipdirty = true;
				break;
			}
			// Merge only when the union really is a rectangle. Clipping to
			// the current valid area can hide gaps exposed by a later resize.
			const GSVector4i& old = it->r;
			const bool vertical = old.xzxz().eq(rect.xzxz()) && old.y <= rect.w && rect.y <= old.w;
			const bool horizontal = old.ywyw().eq(rect.ywyw()) && old.x <= rect.z && rect.x <= old.z;
			if (vertical || horizontal || old.rintersect(rect).eq(old))
			{
				rect = rect.runion(it[0].r);
				it = target->m_dirty.erase(it);
				canskip = false;
				continue;
			}
		}
	}

	if (!skipdirty)
	{
		GL_INS("TC: Dirty rect added for BP %x rect %d,%d->%d->%d", target->m_TEX0.TBP0, rect.x, rect.y, rect.z, rect.w);
		target->m_dirty.push_back(GSDirtyRect(rect, psm, bw, rgba, req_linear));

		// Only the newly inserted span can have added coverage. Its
		// aligned upload bounds may include pixels that the GPU still owns.
		const GSVector4i drawn = target->m_drawn_since_read;
		if (!drawn.rempty())
		{
			const u32 required = GSUtil::GetChannelMask(target->m_TEX0.PSM);
			const GSVector4i written = target->m_dirty.back().GetDirtyRect(target->m_TEX0, false);
			if ((rgba._u32 & required) == required && written.rintersect(drawn).eq(drawn))
			{
				target->m_drawn_since_read = GSVector4i::zero();
			}
		}
	}
}

void GSTextureCache::ResizeTarget(Target* t, GSVector4i rect, u32 tbp, u32 psm, u32 tbw)
{
	// Valid area isn't the whole texture anyway, no point in expanding.
	if (t->m_valid.z < t->m_unscaled_size.x || t->m_valid.w < t->m_unscaled_size.y)
	{
		return;
	}

	const GSVector2i size_delta = {std::max(0, (rect.z - t->m_valid.z)), std::max(0, (rect.w - t->m_valid.w))};
	// If it's 1 row, it's probably the texture bounds accounting for bilinear, ignore it.
	if (size_delta.x > 1 || size_delta.y > 1)
	{
		RGBAMask rgba;
		rgba._u32 = GSUtil::GetChannelMask(t->m_TEX0.PSM);
		// Dirty the expanded areas.
		AddDirtyRectTarget(t, GSVector4i(t->m_valid.x, t->m_valid.w, t->m_valid.z + std::max(0, size_delta.x), t->m_valid.w + std::max(0, size_delta.y)), t->m_TEX0.PSM, t->m_TEX0.TBW, rgba);
		AddDirtyRectTarget(t, GSVector4i(t->m_valid.z, t->m_valid.y, t->m_valid.z + std::max(0, size_delta.x), t->m_valid.w), t->m_TEX0.PSM, t->m_TEX0.TBW, rgba);
		const GSVector4i valid_rect = {t->m_valid.x, t->m_valid.y, t->m_valid.z + std::max(0, size_delta.x), t->m_valid.w + std::max(0, size_delta.y)};
		// Resizes of edges due to bilinear filtering and tex is rt could cause bad valid rects.
		t->UpdateValidity(valid_rect, size_delta.x > 2 || size_delta.y > 2);
		GetTargetSize(tbp, tbw, psm, valid_rect.z, valid_rect.w);
		const int new_w = std::max(t->m_unscaled_size.x, valid_rect.z);
		const int new_h = std::max(t->m_unscaled_size.y, valid_rect.w);
		t->ResizeTexture({.unscaled_size = GSVector2i(new_w, new_h)});
	}
}


bool GSTextureCache::CanTranslate(u32 bp, u32 bw, u32 can_translate_source_pixel_storage_mode, GSVector4i r,
	u32 dbp, u32 can_translate_destination_pixel_storage_mode, u32 dbw)
{
	const GSVector2i src_page_size = GSLocalMemory::m_psm[can_translate_source_pixel_storage_mode].pgs;
	const GSVector2i dst_page_size = GSLocalMemory::m_psm[can_translate_destination_pixel_storage_mode].pgs;
	const u32 src_bw = std::max(1U, bw);
	const u32 dst_bw = std::max(1U, dbw);
	const bool block_layout_match = GSLocalMemory::m_psm[can_translate_source_pixel_storage_mode].bpp ==
	                                GSLocalMemory::m_psm[can_translate_destination_pixel_storage_mode].bpp;
	const bool bp_page_aligned_bp = ((bp & ~((1u << 5u) - 1u)) == bp) || bp == dbp || (block_layout_match && src_bw == dst_bw);
	const GSVector4i page_mask(GSVector4i((src_page_size.x - 1), (src_page_size.y - 1)).xyxy());
	const GSVector4i masked_rect(r & ~page_mask);
	const int src_pixel_width = static_cast<int>(src_bw * 64u);
	const int dst_pixel_width = static_cast<int>(dst_bw * 64u);
	// We can do this if:
	// The page width matches.
	// The rect width is less than the width of the destination texture and the height is less than or equal to 1 page high.
	// The rect width and height is equal to the page size and it covers the width of the incoming bw, so lines are sequential.
	const bool page_aligned_rect = masked_rect.xyxy().eq(r.xyxy());
	const bool width_match = (src_pixel_width / src_page_size.x) == (dst_pixel_width / dst_page_size.x);
	const bool sequential_pages = page_aligned_rect && r.x == 0 && r.z == src_pixel_width;
	const bool single_row = ((src_pixel_width / src_page_size.x) <= (dst_pixel_width / dst_page_size.x)) && r.width() <= src_pixel_width && r.height() <= src_page_size.y;
	const bool single_page_aligned = page_aligned_rect && r.z <= src_page_size.x && r.w <= src_page_size.y;
	if (block_layout_match)
	{
		// Same swizzle, so as long as the block is aligned and it's not a crazy size, we can translate it.
		return bp_page_aligned_bp && (width_match || single_row || single_page_aligned || sequential_pages);
	}
	else
	{
		// If the format is different, the rect needs to additionally aligned to the pages.
		return bp_page_aligned_bp && page_aligned_rect && (single_row || single_page_aligned || width_match || sequential_pages);
	}
}

GSVector4i GSTextureCache::TranslateAlignedRectByPage(u32 tbp, u32 tebp, u32 aligned_translation_target_buffer_width,
	u32 tpsm, GSVector4i t_r, u32 sbp, u32 aligned_translation_source_pixel_storage_mode, u32 sbw,
	GSVector4i src_r, bool is_invalidation)
{
	const GSVector2i src_page_size = GSLocalMemory::m_psm[aligned_translation_source_pixel_storage_mode].pgs;
	const GSVector2i dst_page_size = GSLocalMemory::m_psm[tpsm].pgs;
	const int clamped_sbw = static_cast<int>(std::max(1U, sbw));
	const int clamped_tbw = static_cast<int>(std::max(1U, aligned_translation_target_buffer_width));
	const int src_bw = clamped_sbw * 64;
	const int dst_bw = clamped_tbw * 64;
	const GSLocalMemory::psm_t& s_psm = GSLocalMemory::m_psm[aligned_translation_source_pixel_storage_mode];
	const GSLocalMemory::psm_t& t_psm = GSLocalMemory::m_psm[tpsm];
	const int src_pgw = std::max(1, src_bw / src_page_size.x);
	const int dst_pgw = std::max(1, dst_bw / dst_page_size.x);
	GSVector4i in_rect = src_r;

	if (sbp < tebp && tebp < tbp)
	{
		sbp += 0x4000;
	}
	// DST = the target we're trying to fit in to.
	// SRC = the format being requested, so we want to from SRC to DST.
	constexpr int blocks_per_page = static_cast<int>(GS_BLOCKS_PER_PAGE);
	const int block_delta = static_cast<int>(sbp) - static_cast<int>(tbp);
	const int block_offset = ((block_delta % blocks_per_page) + blocks_per_page) % blocks_per_page;
	int page_offset = (block_delta - block_offset) / blocks_per_page;

	if (!(s_psm.bpp == t_psm.bpp) || block_offset)
	{
		if (block_offset)
		{
			in_rect = in_rect.ralign<Align_Outside>(s_psm.bs);
		}
		else
		{
			in_rect = in_rect.ralign<Align_Outside>(s_psm.pgs);
		}

		// Convert rect down in to pages and blocks.
		const GSVector4i in_pages = GSVector4i(in_rect.x / s_psm.pgs.x, in_rect.y / s_psm.pgs.y, in_rect.z / s_psm.pgs.x, in_rect.w / s_psm.pgs.y);
		in_rect -= GSVector4i(in_pages.x * s_psm.pgs.x, in_pages.y * s_psm.pgs.y, in_pages.z * s_psm.pgs.x, in_pages.w * s_psm.pgs.y);
		// Handle a minimum of 1 block, they are a different shape between 16 and 32bit. 8x8 vs 16x8.
		// FIXME: Block layouts are different between 32bit/8bit and other formats (8x4 instead of 4x8), so this could be a problem if the game invalidates too much.
		const GSVector4i in_blocks = GSVector4i(in_rect.x / s_psm.bs.x, in_rect.y / s_psm.bs.y, (in_rect.z + (s_psm.bs.x - 1)) / s_psm.bs.x, (in_rect.w + (s_psm.bs.y - 1)) / s_psm.bs.y);

		// Project Snowblind and Tomb Raider access the rect offset by 1 page and use a region to correct it, we need to account for that here.
		in_rect = GSVector4i(in_pages.x * t_psm.pgs.x, in_pages.y * t_psm.pgs.y, in_pages.z * t_psm.pgs.x, in_pages.w * t_psm.pgs.y);
		in_rect += GSVector4i(in_blocks.x * t_psm.bs.x, in_blocks.y * t_psm.bs.y, in_blocks.z * t_psm.bs.x, in_blocks.w * t_psm.bs.y);

		if (in_rect.rempty())
		{
			DevCon.Warning("Error translating rect");
			return GSVector4i::zero();
		}

		const bool block_matched_format = s_psm.bpp == t_psm.bpp && (clamped_sbw == clamped_tbw || clamped_sbw == 1);
		// If there is block offset left over, try to adjust to that.
		if (block_matched_format)
		{
			GSVector4i b2a_offset = GSVector4i::zero();

			// Compute surface offset elements used for caching.
			SurfaceOffsetKey sok;
			sok.elems[0].bp = sbp;
			sok.elems[0].bw = sbw;
			sok.elems[0].psm = aligned_translation_source_pixel_storage_mode;
			sok.elems[0].rect = src_r;
			sok.elems[1].bp = tbp;
			sok.elems[1].bw = aligned_translation_target_buffer_width;
			sok.elems[1].psm = tpsm;
			sok.elems[1].rect = t_r;

			// Check cache if we have an offset, if we do use that, otherwise create a new one.
			const decltype(m_surface_offset_cache)::const_iterator it = m_surface_offset_cache.find(sok);
			if (it != m_surface_offset_cache.end())
			{
				b2a_offset = it->second.b2a_offset;
				in_rect = (in_rect + b2a_offset.xyxy()).max_i32(GSVector4i(0));
			}
			else
			{
				// No offset found, create a new one.
				const int y_page_offset = (page_offset / (src_bw / s_psm.pgs.x)) * s_psm.pgs.y;
				const GSVector4i target_rect = GSVector4i(0, y_page_offset, src_bw, 2048);
				bool new_b2a_offset_found = false;
				for (b2a_offset.y = target_rect.y; b2a_offset.y < target_rect.w; b2a_offset.y += s_psm.bs.y)
				{
					for (b2a_offset.x = target_rect.x; b2a_offset.x < target_rect.z; b2a_offset.x += s_psm.bs.x)
					{
						const u32 a_candidate_bp = s_psm.info.bn(b2a_offset.x, b2a_offset.y, tbp, sbw);
						if (sbp == a_candidate_bp)
						{
							new_b2a_offset_found = true;
							break;
						}
					}
					if (new_b2a_offset_found)
					{
						break;
					}
				}

				// Offset found/created, add it to cache then update the in_rect with the offset.
				if (new_b2a_offset_found)
				{
					SurfaceOffset so;
					so.is_valid = true;
					so.b2a_offset = b2a_offset;

					// Clear cache if size too big.
					if (m_surface_offset_cache.size() + 1 > S_SURFACE_OFFSET_CACHE_MAX_SIZE)
					{
						m_surface_offset_cache.clear();
					}

					m_surface_offset_cache.emplace(std::make_pair(sok, so));
					in_rect = (in_rect + b2a_offset.xyxy()).max_i32(GSVector4i(0));
				}
			}
		}
	}

	GSVector4i new_rect = GSVector4i::zero();

	if (src_pgw != dst_pgw)
	{
		const int horizontal_dst_page_offset = page_offset % clamped_tbw;
		const bool single_row = ((src_pgw + horizontal_dst_page_offset) <= clamped_tbw) && (in_rect.height() <= dst_page_size.y);
		const bool single_page = (in_rect.width() <= t_psm.pgs.x) && (in_rect.height() <= t_psm.pgs.y);
		const int vertical_offset = in_rect.y / t_psm.pgs.y;
		const int horizontal_offset = in_rect.x / t_psm.pgs.x;
		const int rect_offset = horizontal_offset + (vertical_offset * src_pgw);
		const int rect_pages = std::max(((in_rect.width() / t_psm.pgs.x) % src_pgw) + ((in_rect.height() / t_psm.pgs.y) * src_pgw), 1);
		page_offset += rect_offset;
		in_rect -= GSVector4i(horizontal_offset * t_psm.pgs.x, vertical_offset * t_psm.pgs.y).xyxy();

		if (sbw == 0) // Intentionally check this separately
		{
			// BW == 0 loops vertically on the first page. So just copy the whole page vertically.
			if (in_rect.z > dst_page_size.x)
			{
				new_rect.x = 0;
				new_rect.z = (dst_page_size.x);
			}
			else
			{
				new_rect.x = in_rect.x;
				new_rect.z = in_rect.z;
			}
			if (in_rect.w > dst_page_size.y)
			{
				new_rect.y = 0;
				new_rect.w = dst_page_size.y;
			}
			else
			{
				new_rect.y = in_rect.y;
				new_rect.w = in_rect.w;
			}
		}
		else if (src_pgw == 1 && (horizontal_dst_page_offset + rect_pages) <= clamped_tbw) // Intentionally check this separately
		{
			new_rect.x = (horizontal_dst_page_offset * t_psm.pgs.x) + in_rect.x;
			new_rect.z = new_rect.x + (rect_pages * t_psm.pgs.x);
			new_rect.y = (page_offset / dst_pgw) * t_psm.pgs.y;
			new_rect.w = new_rect.y + t_psm.pgs.y;
		}
		else if (single_row || single_page) // Single page and single row should be handled the same here
		{
			//The offsets will move this to the right place
			const GSVector2i start_page = GSVector2i(page_offset % dst_pgw, page_offset / dst_pgw);
			new_rect.x = (start_page.x * t_psm.pgs.x) + in_rect.x;
			new_rect.z = (start_page.x * t_psm.pgs.x) + in_rect.z;
			new_rect.y = (start_page.y * t_psm.pgs.y) + in_rect.y;
			new_rect.w = (start_page.y * t_psm.pgs.y) + in_rect.w;
		}
		else
		{


			// Fills full length, so count pages based on the width, adjust rect to fill original rect.
			// Battle Assault 3 does a move with BW 7 instead of 8 and does 448x512, instead of 512x448. Same result, but confusing for us.
			if ((in_rect.width() / dst_page_size.x) == src_pgw)
			{
				// The width is mismatched to the page.
				if (!is_invalidation && GSConfig.UserHacks_TextureInsideRt < GSTextureInRtMode::MergeTargets)
				{
					DevCon.Warning("Uneven pages mess up sbp %x dbp %x spgw %d dpgw %d src fmt %d dst fmt %d src_rect %d, %d, %d, %d draw %lld", sbp, tbp, src_pgw, dst_pgw, aligned_translation_source_pixel_storage_mode, tpsm, in_rect.x, in_rect.y, in_rect.z, in_rect.w, GSState::s_n);
					return GSVector4i::zero();
				}

				const GSVector2i start_page = GSVector2i(page_offset % dst_pgw, page_offset / dst_pgw);
				int page_count = (in_rect.height() / dst_page_size.y) * src_pgw;

				// Round up to a whole row, it's better than the alternative.
				// Busin 0 - Wizardry Alternative Neo moves with non even rows.
				const int horizontal_offset = (page_count % dst_pgw);
				if (horizontal_offset)
				{
					page_count += dst_pgw - horizontal_offset;
				}

				const int new_height = (page_count / dst_pgw) * dst_page_size.y;
				new_rect.x = 0;
				new_rect.z = dst_pgw * dst_page_size.x;
				new_rect.y = start_page.y * dst_page_size.y;
				new_rect.w = new_rect.y + new_height;
			}
			else
			{
				//TODO: Maybe control dirty blocks directly and add them page at a time for better granularity.
				const GSVector2i start_page = GSVector2i((page_offset + rect_offset) % dst_pgw, page_offset / dst_pgw);
				// Not easily translatable full pages and make sure the height is rounded upto encompass the half row.
				new_rect.x = start_page.x * dst_page_size.x;
				new_rect.z = new_rect.x + in_rect.z;
				new_rect.y = start_page.y * dst_page_size.y;
				new_rect.w = new_rect.y + in_rect.w;
			}
		}
	}
	else if (!block_offset) // Widths match
	{
		const int horizontal_dst_page_offset = page_offset % clamped_tbw;
		const int vertical_dst_page_offset = page_offset / clamped_tbw;
		const GSVector4i offset_rect(horizontal_dst_page_offset * t_psm.pgs.x, vertical_dst_page_offset * t_psm.pgs.y);
		new_rect = in_rect + offset_rect.xyxy();
	}
	else
	{
		new_rect = in_rect;
	}

	if (new_rect.z > dst_bw)
	{
		if (new_rect.x >= dst_bw)
		{
			new_rect.x -= dst_bw;
			new_rect.z -= dst_bw;
			new_rect.y += t_psm.pgs.y;
			new_rect.w += t_psm.pgs.y;
		}
		else
		{
			new_rect.z = (dst_pgw * dst_page_size.x);
			new_rect.w += dst_page_size.y;
		}
	}
	return new_rect;
}

/*
GSVector4i GSTextureCache::TranslateAlignedRectByPage(u32 tbp, u32 tebp, u32 tbw, u32 tpsm, u32 sbp, u32 spsm, u32 sbw, GSVector4i src_r, bool is_invalidation)
{
	const GSVector2i src_page_size = GSLocalMemory::m_psm[spsm].pgs;
	const GSVector2i dst_page_size = GSLocalMemory::m_psm[tpsm].pgs;
	const int src_bw = static_cast<int>(std::max(1U, sbw) * 64);
	const int dst_bw = static_cast<int>(std::max(1U, tbw) * 64);
	const int src_pgw = std::max(1, src_bw / src_page_size.x);
	const int dst_pgw = std::max(1, dst_bw / dst_page_size.x);
	GSVector4i in_rect = src_r;

	if (sbp < tebp && tebp < tbp)
		sbp += 0x4000;

	int page_offset = (static_cast<int>(sbp) - static_cast<int>(tbp)) >> 5;
	bool single_page = (in_rect.width() / src_page_size.x) <= 1 && (in_rect.height() / src_page_size.y) <= 1;
	if (!single_page)
	{
		const int inc_vertical_offset = (page_offset / src_pgw) * src_page_size.y;
		const int inc_horizontal_offset = (page_offset % src_pgw) * src_page_size.x;
		in_rect = (in_rect + GSVector4i(0, inc_vertical_offset).xyxy()).max_i32(GSVector4i(0));
		in_rect = (in_rect + GSVector4i(inc_horizontal_offset, 0).xyxy()).max_i32(GSVector4i(0));

		// Project Snowblind and Tomb Raider access the rect offset by 1 page and use a region to correct it, we need to account for that here.
		if (in_rect.x >= (src_pgw * src_page_size.x))
		{
			in_rect.z -= src_pgw * src_page_size.x;
			in_rect.x -= src_pgw * src_page_size.x;
			in_rect.y += src_page_size.y;
			in_rect.w += src_page_size.y;
		}
		page_offset = 0;
		single_page = (in_rect.width() / src_page_size.x) <= 1 && (in_rect.height() / src_page_size.y) <= 1;
	}
	const int vertical_offset = (page_offset / dst_pgw) * dst_page_size.y;
	int horizontal_offset = (page_offset % dst_pgw) * dst_page_size.x;
	const GSVector4i rect_pages = GSVector4i(in_rect.x / src_page_size.x, in_rect.y / src_page_size.y, (in_rect.z + src_page_size.x - 1) / src_page_size.x, (in_rect.w + (src_page_size.y - 1)) / src_page_size.y);
	const bool block_layout_match = GSLocalMemory::m_psm[spsm].bpp == GSLocalMemory::m_psm[tpsm].bpp;
	GSVector4i new_rect = {};

	if (src_pgw != dst_pgw || sbw == 0)
	{
		if (sbw == 0) // Intentionally check this separately
		{
			// BW == 0 loops vertically on the first page. So just copy the whole page vertically.
			if (in_rect.z > dst_page_size.x)
			{
				new_rect.x = 0;
				new_rect.z = (dst_page_size.x);
			}
			else
			{
				new_rect.x = in_rect.x;
				new_rect.z = in_rect.z;
			}
			if (in_rect.w > dst_page_size.y)
			{
				new_rect.y = 0;
				new_rect.w = dst_page_size.y;
			}
			else
			{
				new_rect.y = in_rect.y;
				new_rect.w = in_rect.w;
			}
		}
		else if (static_cast<int>(src_pgw) == rect_pages.width())
		{

			const int totalpages = rect_pages.width() * rect_pages.height();
			const bool full_rows = in_rect.width() == (src_pgw * src_page_size.x);
			const bool single_row = in_rect.x == 0 && in_rect.y == 0 && totalpages <= dst_pgw;
			const bool uneven_pages = (horizontal_offset || (totalpages % dst_pgw) != 0) && !single_row;

			// Less than or equal a page and the block layout matches, just copy the rect
			if (block_layout_match && single_page)
			{
				new_rect = in_rect;
			}
			else if (uneven_pages)
			{
				// Results won't be square, if it's not invalidation, it's a texture, which is problematic to translate, so let's not (FIFA 2005).
				if (!is_invalidation)
				{
					DevCon.Warning("Uneven pages mess up sbp %x dbp %x spgw %d dpgw %d", sbp, tbp, src_pgw, dst_pgw);
					return GSVector4i::zero();
				}

				//TODO: Maybe control dirty blocks directly and add them page at a time for better granularity.
				const u32 start_y_page = (rect_pages.y * src_pgw) / dst_pgw;
				const u32 end_y_page = ((rect_pages.w * src_pgw) + (dst_pgw - 1)) / dst_pgw;

				// Not easily translatable full pages and make sure the height is rounded upto encompass the half row.
				horizontal_offset = 0;
				new_rect.x = 0;
				new_rect.z = (dst_pgw * dst_page_size.x);
				new_rect.y = (start_y_page * dst_page_size.y);
				new_rect.w = (end_y_page * dst_page_size.y);
			}
			else
			{
				const u32 start_y_page = (rect_pages.y * src_bw) / dst_bw;
				// Full rows in original rect, so pages are sequential
				if (single_row || full_rows)
				{
					new_rect.x = 0;
					new_rect.z = std::min(totalpages * dst_page_size.x, dst_pgw * dst_page_size.x);
					new_rect.y = start_y_page * dst_page_size.y;
					new_rect.w = new_rect.y + (((totalpages + (dst_pgw - 1)) / dst_pgw) * dst_page_size.y);
				}
				else
				{
					DevCon.Warning("Panic! How did we get here?");
				}
			}
		}
		else if (single_page)
		{
			//The offsets will move this to the right place
			new_rect = GSVector4i(rect_pages.x * dst_page_size.x, rect_pages.y * dst_page_size.y, rect_pages.z * dst_page_size.x, rect_pages.w * dst_page_size.y);
		}
		else
			return GSVector4i::zero();
	}
	else
	{
		if (block_layout_match)
		{
			new_rect = in_rect;
			// The width is mismatched to the page.
			// Kinda scary but covering the whole row and the next one should be okay? :/ (Check with MVP 07, sbp == 0x39a0)
			if (rect_pages.z > dst_pgw)
			{
				if (!is_invalidation)
					return GSVector4i::zero();

				// const u32 offset = rect_pages.z - (dst_pgw);
				new_rect.x = 0;
				new_rect.z = dst_pgw * dst_page_size.x;
				new_rect.w += dst_page_size.y;
			}
		}
		else
		{
			new_rect = GSVector4i(rect_pages.x * dst_page_size.x, rect_pages.y * dst_page_size.y, rect_pages.z * dst_page_size.x, rect_pages.w * dst_page_size.y);
		}
	}

	new_rect = (new_rect + GSVector4i(0, vertical_offset).xyxy()).max_i32(GSVector4i(0));
	new_rect = (new_rect + GSVector4i(horizontal_offset, 0).xyxy()).max_i32(GSVector4i(0));

	if (new_rect.z > (static_cast<int>(tbw) * dst_page_size.x))
	{
		new_rect.z = (dst_pgw * dst_page_size.x);
		new_rect.w += dst_page_size.y;
	}

	return new_rect;
}*/

GSVector4i GSTextureCache::TranslateAlignedRectByPage(Target* t, u32 sbp, u32 spsm, u32 sbw, GSVector4i src_r, bool is_invalidation)
{
	return TranslateAlignedRectByPage(t->m_TEX0.TBP0, t->m_end_block, t->m_TEX0.TBW, t->m_TEX0.PSM, t->m_valid, sbp, spsm, sbw, src_r, is_invalidation);
}

void GSTextureCache::DirtyRectByPage(u32 sbp, u32 spsm, u32 sbw, Target* t, GSVector4i src_r)
{
	if (src_r.rempty())
	{
		return;
	}

	const u32 start_bp = GSLocalMemory::GetStartBlockAddress(sbp, sbw, spsm, src_r);
	const u32 end_bp = GSLocalMemory::GetEndBlockAddress(sbp, sbw, spsm, src_r);
	GL_INS("TC: Invalidating BP: 0x%x (%x -> %x) BW: %d PSM %s Target BP: 0x%x BW %x PSM %s", sbp, start_bp, end_bp, sbw, GSUtil::GetPSMName(spsm), t->m_TEX0.TBP0, t->m_TEX0.TBW, GSUtil::GetPSMName(t->m_TEX0.PSM));

	// If the whole thing is covered, just invalidate the whole rect.
	if (start_bp <= t->m_TEX0.TBP0 && end_bp >= t->UnwrappedEndBlock())
	{
		RGBAMask rgba;
		rgba._u32 = GSUtil::GetChannelMask(spsm);
		// FIXME: This could be a problem if used when the valid area is smaller than dirty area and it needs the data during expansion on a later draw.
		// This happens on Kamen Rider - Seigi no Keifu if the invalidatevideomem function was to use this function for depth clearing.
		AddDirtyRectTarget(t, t->m_valid, t->m_TEX0.PSM, t->m_TEX0.TBW, rgba);
		return;
	}

	const GSLocalMemory::psm_t* src_info = &GSLocalMemory::m_psm[spsm];
	const GSLocalMemory::psm_t* dst_info = &GSLocalMemory::m_psm[t->m_TEX0.PSM];
	const int dst_width = std::max(static_cast<int>(t->m_TEX0.TBW * 64), 64);

	int src_width = std::max(static_cast<int>(sbw * 64), 64);
	u32 src_psm = spsm;

	GSVector4i in_rect = src_r;
	u32 target_bp = t->m_TEX0.TBP0;
	int block_offset = static_cast<int>(sbp) - static_cast<int>(target_bp);
	// Different format needs to be page aligned, unless the block layout matches, then we can block align
	// Might be able to translate the original rect.
	if (!(src_info->bpp == dst_info->bpp) || block_offset)
	{
		const int src_bpp = src_info->bpp;
		const bool column_align = !block_offset && src_r.z <= src_info->cs.x && src_r.w <= src_info->cs.y && src_info->depth == dst_info->depth;

		if (block_offset && src_info->bpp == dst_info->bpp)
		{
			in_rect = in_rect.ralign<Align_Outside>(src_info->bs);
		}
		else if (column_align)
		{
			in_rect = in_rect.ralign<Align_Outside>(src_info->cs);
		}
		else
		{
			in_rect = in_rect.ralign<Align_Outside>(src_info->pgs);
		}

		// Convert rect down in to pages and blocks.
		const GSVector4i in_pages = GSVector4i(in_rect.x / src_info->pgs.x, in_rect.y / src_info->pgs.y, in_rect.z / src_info->pgs.x, in_rect.w / src_info->pgs.y);
		in_rect -= GSVector4i(in_pages.x * src_info->pgs.x, in_pages.y * src_info->pgs.y, in_pages.z * src_info->pgs.x, in_pages.w * src_info->pgs.y);
		// Handle a minimum of 1 block, they are a different shape between 16 and 32bit. 8x8 vs 16x8.
		// FIXME: Block layouts are different between 32bit/8bit and other formats (8x4 instead of 4x8), so this could be a problem if the game invalidates too much.
		const GSVector4i in_blocks = GSVector4i(in_rect.x / src_info->bs.x, in_rect.y / src_info->bs.y, (in_rect.z + (src_info->bs.x - 1)) / src_info->bs.x, (in_rect.w + (src_info->bs.y - 1)) / src_info->bs.y);

		src_psm = t->m_TEX0.PSM;
		src_info = &GSLocalMemory::m_psm[src_psm];

		// Translate back to the new(dst) format.
		in_rect = GSVector4i(in_pages.x * src_info->pgs.x, in_pages.y * src_info->pgs.y, in_pages.z * src_info->pgs.x, in_pages.w * src_info->pgs.y);
		if (column_align)
		{
			in_rect += GSVector4i(in_blocks.x * src_info->cs.x, in_blocks.y * src_info->cs.y, in_blocks.z * src_info->cs.x, in_blocks.w * src_info->cs.y);
		}
		else
		{
			in_rect += GSVector4i(in_blocks.x * src_info->bs.x, in_blocks.y * src_info->bs.y, in_blocks.z * src_info->bs.x, in_blocks.w * src_info->bs.y);
		}

		if (in_rect.rempty())
		{
			return;
		}

		if (src_bpp < 16 || dst_info->bpp < 16)
		{
			// FIXME: This could break down if the width is 1 (64 pixels) as this is half a page in memory, but I don't have a good solution right now.
			if (dst_info->bpp >= 16 && (src_width % 128) == 0)
			{
				src_width = std::max(src_width / 2, 64);
			}
			else if (dst_info->bpp < 16)
			{
				src_width *= 2;
			}
		}
	}

	// This will round up pages for smaller formats such as PSMT8 and PSMT4.
	// FIXME: Is this a problem? Does having buffer widths less than pages in size throw a real spanner in the works?
	const int src_pg_width = std::max((src_width + (src_info->pgs.x - 1)) / src_info->pgs.x, 1);
	const int dst_pg_width = std::max((dst_width + (dst_info->pgs.x - 1)) / dst_info->pgs.x, 1);

	constexpr int blocks_per_page = static_cast<int>(GS_BLOCKS_PER_PAGE);
	const int initial_block_remainder = ((block_offset % blocks_per_page) + blocks_per_page) % blocks_per_page;
	const int page_offset = (block_offset - initial_block_remainder) / blocks_per_page;
	// remove any hoizontal offset, this is added back on later.
	int start_page = page_offset + (in_rect.x / src_info->pgs.x) + ((in_rect.y / src_info->pgs.y) * std::max(static_cast<int>(src_width / 64), 1));
	const int horizontal_pages = (start_page % src_pg_width);
	start_page -= horizontal_pages;

	// Pages aligned.
	const GSVector4i page_mask(GSVector4i((src_info->pgs.x - 1), (src_info->pgs.y - 1)).xyxy());
	const GSVector4i page_masked_rect(in_rect & ~page_mask);

	const bool page_aligned_rect = page_masked_rect.eq(in_rect);

	// Blocks aligned.
	const GSVector4i block_mask(GSVector4i((src_info->bs.x - 1), (src_info->bs.y - 1)).xyxy());
	const GSVector4i block_masked_rect(in_rect & ~block_mask);

	const bool block_aligned_rect = block_masked_rect.eq(in_rect);

	int x_offset = 0;
	int y_offset = 0;

	// Deal with the page offset first, this will have the largest stride.
	if (page_offset)
	{
		const int inc_vertical_offset = (page_offset / src_pg_width) * src_info->pgs.y;
		const int inc_horizontal_offset = (page_offset % src_pg_width) * src_info->pgs.x;
		in_rect = (in_rect + GSVector4i(0, inc_vertical_offset).xyxy()).max_i32(GSVector4i(0));
		if (inc_horizontal_offset)
		{
			if (inc_horizontal_offset > 0)
			{
				const int max_horizontal_adjust = std::min(src_width - in_rect.z, inc_horizontal_offset);
				in_rect = (in_rect + GSVector4i(max_horizontal_adjust, 0).xyxy()).max_i32(GSVector4i(0));
				const int h_page_offset = (inc_horizontal_offset / src_info->pgs.x);
				sbp -= h_page_offset * blocks_per_page;

				if (max_horizontal_adjust == 0)
				{
					x_offset = inc_horizontal_offset;
				}
			}
			else if (inc_horizontal_offset < 0)
			{
				const int max_horizontal_adjust = std::min(in_rect.x, std::abs(inc_horizontal_offset));
				in_rect = (in_rect - GSVector4i(max_horizontal_adjust, 0).xyxy()).max_i32(GSVector4i(0));
				const int h_page_offset = (max_horizontal_adjust / src_info->pgs.x);
				sbp += h_page_offset * blocks_per_page;
			}
		}
		const int vertical_offset = (inc_vertical_offset / src_info->pgs.y) * src_pg_width;

		if (start_page < 0 && in_rect.x == 0 && in_rect.y == 0)
		{
			start_page -= vertical_offset;
		}

		sbp -= vertical_offset * blocks_per_page;
		// Update the block offset.
		block_offset = static_cast<int>(sbp) - static_cast<int>(target_bp);
	}

	if (!x_offset)
	{
		start_page += horizontal_pages;
	}

	const bool matched_format = (src_info->bpp == dst_info->bpp);
	const bool block_matched_format = matched_format && block_aligned_rect;
	const bool req_depth_offset = (src_info->depth > 0 && !page_aligned_rect);
	bool address_offset = block_offset > 0;
	// If there is block offset left over, try to adjust to that.
	if (block_matched_format && (block_offset || req_depth_offset))
	{
		if (block_offset > 0 || req_depth_offset)
		{
			const int xblocks = in_rect.width() / src_info->bs.x;
			const int yblocks = in_rect.height() / src_info->bs.y;
			// if !(block_offset & 0x7) is false, this is technically incorrect, but FFX hates it and starts making a mess, so it's better this way without adding complexity.
			// TODO maybe: Add per block invalidation? ugh, would have to keep that to small blocks. 2 blocks in the case of FFX.
			if ((xblocks <= (src_info->pgs.x / src_info->bs.x) && yblocks <= (src_info->pgs.y / src_info->bs.y)) || req_depth_offset)
			{
				GSVector4i b2a_offset = GSVector4i::zero();
				const GSVector4i target_rect = GSVector4i(0, 0, src_info->pgs.x, src_info->pgs.y);
				bool new_b2a_offset_found = false;
				bool cache_b2a_offset_found = false;

				// Compute surface offset elements used for caching.
				SurfaceOffsetKey sok;
				sok.elems[0].bp = sbp;
				sok.elems[0].bw = sbw;
				sok.elems[0].psm = spsm;
				sok.elems[0].rect = src_r;
				sok.elems[1].bp = t->m_TEX0.TBP0;
				sok.elems[1].bw = t->m_TEX0.TBW;
				sok.elems[1].psm = t->m_TEX0.PSM;
				sok.elems[1].rect = t->m_valid;

				// Check cache if we have an offset, if we do use that, otherwise create a new one.
				const decltype(m_surface_offset_cache)::const_iterator it = m_surface_offset_cache.find(sok);
				if (it != m_surface_offset_cache.end())
				{
					b2a_offset = it->second.b2a_offset;
					cache_b2a_offset_found = true;
				}
				else
				{
					// No offset found, create a new one.
					for (b2a_offset.y = target_rect.y; b2a_offset.y < target_rect.w; b2a_offset.y += src_info->bs.y)
					{
						for (b2a_offset.x = target_rect.x; b2a_offset.x < target_rect.z; b2a_offset.x += src_info->bs.x)
						{
							const u32 a_candidate_bp = src_info->info.bn(b2a_offset.x, b2a_offset.y, target_bp, src_pg_width);
							if (sbp == a_candidate_bp)
							{
								new_b2a_offset_found = true;
								break;
							}
						}
						if (new_b2a_offset_found)
						{
							break;
						}
					}
				}

				// Offset found/created.
				if (cache_b2a_offset_found || new_b2a_offset_found)
				{
					// Add it to cache then update the in_rect with the offset.
					if (!cache_b2a_offset_found)
					{
						SurfaceOffset so;
						so.is_valid = true;
						so.b2a_offset = b2a_offset;

						// Clear cache if size too big.
						if (m_surface_offset_cache.size() + 1 > S_SURFACE_OFFSET_CACHE_MAX_SIZE)
						{
							m_surface_offset_cache.clear();
						}

						m_surface_offset_cache.emplace(std::make_pair(sok, so));
					}

					if (b2a_offset.x && (b2a_offset.x + in_rect.z) > src_width)
					{
						if ((b2a_offset.x + in_rect.z) <= dst_width)
						{
							x_offset += b2a_offset.x;
						}

						b2a_offset.x = 0;
					}
					address_offset = false;
					in_rect = (in_rect + b2a_offset.xyxy()).max_i32(GSVector4i(0));

					if (block_offset > 0 && !req_depth_offset)
					{
						sbp = dst_info->info.bn(b2a_offset.x + x_offset, b2a_offset.y, target_bp, t->m_TEX0.TBW);
						// Adjust the target BP to be pointing to the position without the offset.
						target_bp = dst_info->info.bn(b2a_offset.x, b2a_offset.y, target_bp, t->m_TEX0.TBW);
					}
				}
			}
			else
			{
				in_rect = in_rect.ralign<Align_Outside>(src_info->pgs);
			}
		}
		else
		{
			in_rect = in_rect.ralign<Align_Outside>(src_info->pgs);
		}
	}

	// Match the space for the width of the buffer, based on 64 pixels (1 page) for all formats, except PSMT8/4 which is half.
	// So multiply the others when comparing, so we don't lose "off by 1 width" comparison.
	const int adjusted_src_width = (src_info->bpp >= 16) ? src_width * 2 : src_width;
	const int adjusted_dst_width = (dst_info->bpp >= 16) ? dst_width * 2 : dst_width;

	const bool width_okay = (adjusted_src_width == adjusted_dst_width) || (in_rect.z <= dst_width && in_rect.w <= src_info->pgs.y);

	RGBAMask rgba;
	rgba._u32 = GSUtil::GetChannelMask(spsm);

	// Pick if we can do the fast or slow way.
	if ((matched_format || page_aligned_rect || block_matched_format) && width_okay && sbp == target_bp)
	{
		in_rect = in_rect.rintersect(t->m_valid);

		if (!in_rect.rempty())
		{
			AddDirtyRectTarget(t, in_rect, t->m_TEX0.PSM, t->m_TEX0.TBW, rgba);
		}
	}
	else // Slow way.
	{
		const int page_draw = (std::max(src_info->pgs.x, in_rect.width()) + (src_info->pgs.x - 1)) / src_info->pgs.x;
		const int page_skip = src_pg_width - page_draw;
		const int vertical_pages = (std::max(src_info->pgs.y, in_rect.height()) / src_info->pgs.y);
		const int horisontal_pages = (std::max(src_info->pgs.x, in_rect.width()) / src_info->pgs.x);
		const int totalpages = vertical_pages * horisontal_pages + (page_skip * (vertical_pages - 1));
		const bool single_width = page_draw == 1;

		// We can use the offset here for the X to pick the right function.
		if (block_offset || req_depth_offset)
		{
			const int block_x = in_rect.x % src_info->pgs.x;
			const int block_y = in_rect.y % src_info->pgs.y;
			x_offset += block_x;
			y_offset += block_y;

			if (address_offset)
			{
				const int blocks_wide = src_info->pgs.x / src_info->bs.x;
				const int block_x_offset = (block_offset % blocks_wide) * src_info->bs.x;
				const int block_y_offset = (block_offset / blocks_wide) * src_info->bs.y;

				x_offset += block_x_offset;
				y_offset += block_y_offset;
			}

			if (block_x)
			{
				in_rect = GSVector4i(in_rect.x - block_x, in_rect.y, in_rect.z - block_x, in_rect.w);
			}
			if (block_y)
			{
				in_rect = GSVector4i(in_rect.x, in_rect.y - block_y, in_rect.z, in_rect.w - block_y);
			}
		}
		// Managed to page align everything, easier to deal with.
		// If sbp is offset, make sure the target_bp is too, that means we've already dealt with the offset.
		if (((sbp % GS_BLOCKS_PER_PAGE) == 0u || sbp == target_bp) && !x_offset && (in_rect.z <= src_width || (in_rect.z % src_width) == 0) &&
			((src_width % src_info->pgs.x) == 0 || totalpages == 1) && (in_rect.x % src_info->pgs.x) == 0)
		{
			//const int start_page = (in_rect.x / src_info->pgs.x) + ((in_rect.y / src_info->pgs.y) * src_pg_width);
			const int end_page = start_page + totalpages;
			const int width = ((totalpages == 1 || single_width) && matched_format) ? in_rect.width() : dst_info->pgs.x;
			const int height = (totalpages == 1 && matched_format) ? in_rect.height() : dst_info->pgs.y;
			GSVector4i new_rect = GSVector4i::zero();

			int drawn = 0;
			for (int page = start_page; page < end_page; page++)
			{
				new_rect.x = x_offset + (page % dst_pg_width) * dst_info->pgs.x;
				new_rect.z = new_rect.x + width;
				new_rect.y = y_offset + (page / dst_pg_width) * dst_info->pgs.y;
				new_rect.w = new_rect.y + height;
				new_rect = new_rect.rintersect(t->m_valid);

				if (!new_rect.rempty())
				{
					AddDirtyRectTarget(t, new_rect, t->m_TEX0.PSM, t->m_TEX0.TBW, rgba);
				}

				drawn++;
				if (drawn == page_draw)
				{
					drawn = 0;
					page += page_skip;
				}
			}
		}
		else
		{
			const int rect_x_offset = in_rect.x % dst_info->pgs.x;
			if (rect_x_offset != 0)
			{
				in_rect.x -= rect_x_offset;
				in_rect.z -= rect_x_offset;
				x_offset += rect_x_offset;
			}
			const int rect_y_offset = in_rect.y % dst_info->pgs.y;
			if (rect_y_offset != 0)
			{
				in_rect.y -= rect_y_offset;
				in_rect.w -= rect_y_offset;
				y_offset += rect_y_offset;
			}

			const int offset_pages = (x_offset / dst_info->pgs.x);
			const int new_start_page = offset_pages + start_page;
			const int end_page = new_start_page + totalpages;
			const int width = ((totalpages == 1 || single_width) && matched_format) ? in_rect.width() : dst_info->pgs.x;
			const int height = (totalpages == 1 && matched_format) ? in_rect.height() : dst_info->pgs.y;

			GSVector4i new_rect = GSVector4i::zero();
			x_offset -= offset_pages * dst_info->pgs.x;

			int drawn = 0;
			for (int page = new_start_page; page < end_page; page++)
			{
				int overflow = 0;
				new_rect.x = x_offset + (page % dst_pg_width) * dst_info->pgs.x;

				int x_end_pos = new_rect.x + width;
				if (x_end_pos > dst_width)
				{
					overflow = x_end_pos - dst_width;
					x_end_pos = dst_width;
				}
				new_rect.z = std::min(x_end_pos, dst_width);
				new_rect.y = y_offset + (page / dst_pg_width) * dst_info->pgs.y;
				new_rect.w = new_rect.y + height;
				new_rect = new_rect.rintersect(t->m_valid);

				if (!new_rect.rempty())
				{
					AddDirtyRectTarget(t, new_rect, t->m_TEX0.PSM, t->m_TEX0.TBW, rgba);
				}

				if (overflow)
				{
					new_rect.x = 0;
					new_rect.z = overflow;
					new_rect.y = ((page + 1) / dst_pg_width) * dst_info->pgs.y;
					new_rect.w = new_rect.y + height;
					new_rect = new_rect.rintersect(t->m_valid);

					if (!new_rect.rempty())
					{
						AddDirtyRectTarget(t, new_rect, t->m_TEX0.PSM, t->m_TEX0.TBW, rgba);
					}
				}

				drawn++;
				if (drawn == page_draw)
				{
					drawn = 0;
					page += page_skip;
				}
			}
		}
	}
}

PCSX2_RELEASE_INLINE static GSTextureCache::Source* FindSourceInMap(const GIFRegTEX0& TEX0, const GIFRegTEXA& TEXA,
	const GSLocalMemory::psm_t& psm_s, const u32* clut, const GSTexture* gpu_clut, const GSVector2i& compare_lod,
	const GSTextureCache::SourceRegion& region, u32 fixed_tex0, FastList<GSTextureCache::Source*>& map, const GIFRegCLAMP& CLAMP, GSVector4i read_area)
{
	GSTextureCache::Source* best_s = nullptr;

	for (FastListIterator<GSTextureCache::Source*> i = map.begin(); i != map.end(); ++i)
	{
		GSTextureCache::Source* s = *i;
		if (((TEX0.U32[0] ^ s->m_TEX0.U32[0]) | ((TEX0.U32[1] ^ s->m_TEX0.U32[1]) & 3u)) != 0) // TBP0 TBW PSM TW TH
		{
			continue;
		}

		// Target are converted (AEM & palette) on the fly by the GPU. They don't need extra check
		if (!s->m_target)
		{
			if (psm_s.pal > 0)
			{
				// If we're doing GPU CLUT, we don't want to use the CPU-converted version.
				if (gpu_clut && !s->m_palette)
				{
					continue;
				}

				// We request a palette texture (psm_s.pal). If the texture was
				// converted by the CPU (!s->m_palette), we need to ensure
				// palette content is the same.
				if (!s->m_palette && !s->ClutMatch({clut, psm_s.pal}))
				{
					continue;
				}
			}
			else
			{
				// We request a 24/16 bit RGBA texture. Alpha expansion was done by
				// the CPU.  We need to check that TEXA is identical
				if (psm_s.fmt > 0 && s->m_TEXA.U64 != TEXA.U64)
				{
					continue;
				}
			}

			// When fixed tex0 is used, we must find a matching region texture. The base likely
			// doesn't contain to the correct region. Bit cheeky here, avoid a logical or by
			// adding the invalid tex0 bit in.

			if (((s->m_region.bits | fixed_tex0) != 0))
			{
				const bool is_clamped = CLAMP.WMS == CLAMP_CLAMP && CLAMP.WMT == CLAMP_CLAMP;
				if (is_clamped && s->m_region.GetMinX() == 0 && s->m_region.GetMinY() == 0)
				{
					const GSVector4i read_region = GSVector4i(0, 0, read_area.z, read_area.w);
					const int texture_width = static_cast<int>(1u << s->m_TEX0.TW);
					const int texture_height = static_cast<int>(1u << s->m_TEX0.TH);
					const GSVector4i region_area = GSVector4i(s->m_region.GetMinX(), s->m_region.GetMinY(), s->m_region.HasX() ? s->m_region.GetMaxX() : texture_width, s->m_region.HasY() ? s->m_region.GetMaxY() : texture_height);

					if (!region_area.rintersect(read_region).eq(read_region))
					{
						continue;
					}
				}
				else if (((s->m_region.bits | fixed_tex0) != 0) && s->m_region.bits != region.bits)
				{
					continue;
				}
			}

			// Same base mip texture, but we need to check that MXL was the same as well.
			// When mipmapping is off, this will be 0,0 vs 0,0.
			if (s->m_lod != compare_lod)
			{
				continue;
			}
		}

		map.MoveFront(i.Index());
		return s;
	}

	if (best_s != nullptr)
	{
		return best_s;
	}
	else
	{
		return nullptr;
	}
}

GSTextureCache::Source* GSTextureCache::LookupDepthSource(const bool is_depth, const GIFRegTEX0& TEX0, const GIFRegTEXA& TEXA, const GIFRegCLAMP& CLAMP, const GSVector4i& r, const bool possible_shuffle, const bool linear, const GIFRegFRAME& frame, bool req_color, bool req_alpha, bool palette)
{
	if (GSConfig.UserHacks_DisableDepthSupport)
	{
		GL_CACHE("TC: LookupDepthSource not supported (0x%x, F:0x%x)", TEX0.TBP0, TEX0.PSM);
		return nullptr;
	}

	GL_CACHE("TC: Lookup Depth Source <%d,%d => %d,%d> (0x%x, %s, BW: %u, CBP: 0x%x, TW: %d, TH: %d)", r.x, r.y, r.z,
		r.w, TEX0.TBP0, GSUtil::GetPSMName(TEX0.PSM), TEX0.TBW, TEX0.CBP, 1 << TEX0.TW, 1 << TEX0.TH);

	const SourceRegion region = SourceRegion::Create(TEX0, CLAMP);
	const GSLocalMemory::psm_t& psm_s = GSLocalMemory::m_psm[TEX0.PSM];
	// Yes, this can get called with color PSMs that have palettes
	const u32* const clut = g_gs_renderer->m_mem.m_clut;
	const GSTexture* const gpu_clut = (psm_s.pal > 0) ? g_gs_renderer->m_mem.m_clut.GetGPUTexture() : nullptr;
	Source* src = FindSourceInMap(TEX0, TEXA, psm_s, clut, gpu_clut, GSVector2i(0, 0), region,
		region.IsFixedTEX0(TEX0), m_src.m_map[TEX0.TBP0 / GS_BLOCKS_PER_PAGE], CLAMP, r);
	if (src)
	{
		GL_CACHE("TC: src hit: (0x%x, %s)", TEX0.TBP0, GSUtil::GetPSMName(TEX0.PSM));
		src->Update(r);
		return src;
	}

	Target* dst = nullptr;

	// Check only current frame, I guess it is only used as a postprocessing effect
	const u32 bp = TEX0.TBP0;
	const u32 psm = TEX0.PSM;
	bool inside_target = false;
	const GSVector4i target_rc(r);

	GSVector4i block_boundary_rect = target_rc;
	const unsigned int block_width = static_cast<unsigned int>(psm_s.bs.x);
	const unsigned int block_height = static_cast<unsigned int>(psm_s.bs.y);
	block_boundary_rect.x = Common::AlignDown(block_boundary_rect.x, block_width);
	block_boundary_rect.y = Common::AlignDown(block_boundary_rect.y, block_height);
	// Round up to the nearst block boundary for lookup to avoid problems due to bilinear and inclusive rects.
	block_boundary_rect.z = std::max(target_rc.x + 1, Common::AlignDown(block_boundary_rect.z + (psm_s.bs.x / 2), block_width));
	block_boundary_rect.w = std::max(target_rc.y + 1, Common::AlignDown(block_boundary_rect.w + (psm_s.bs.y / 2), block_height));

	for (auto t : m_dst[DepthStencil])
	{
		if (!t->m_used || (!t->m_dirty.empty() && !is_depth))
		{
			continue;
		}

		if (GSUtil::HasSharedBits(bp, psm, t->m_TEX0.TBP0, t->m_TEX0.PSM))
		{
			GL_INS("TC: Found target in Depth list BP: %x but is RenderTarget", t->m_TEX0.TBP0);
			if (t->m_age == 0)
			{
				// Perfect Match
				dst = t;
				inside_target = false;
				break;
			}
			else if (t->m_age == 1)
			{
				// Better than nothing (Full Spectrum Warrior)
				dst = t;
				inside_target = false;
			}
		}
		else if (!dst && bp >= t->m_TEX0.TBP0 && bp < t->m_end_block)
		{
			const bool can_translate = CanTranslate(bp, TEX0.TBW, psm, r, t->m_TEX0.TBP0, t->m_TEX0.PSM, t->m_TEX0.TBW);
			const bool swizzle_match = psm_s.depth == GSLocalMemory::m_psm[t->m_TEX0.PSM].depth;
			GSVector4i new_rect = block_boundary_rect;

			if (can_translate)
			{
				if (swizzle_match)
				{
					block_boundary_rect = TranslateAlignedRectByPage(t, bp, psm, TEX0.TBW, new_rect);
				}
				else
				{
					const GSVector2i src_page_size = psm_s.pgs;
					new_rect = new_rect.ralign<Align_Outside>(src_page_size);
					block_boundary_rect = TranslateAlignedRectByPage(t, Common::AlignDown(bp, GS_BLOCKS_PER_PAGE), psm, TEX0.TBW, new_rect);
				}

				if (!block_boundary_rect.rempty())
				{
					dst = t;
					inside_target = true;
				}
			}
		}
	}

	if (dst && psm_s.trbpp != 24 && !dst->HasValidAlpha())
	{
		for (Target* t : m_dst[RenderTarget])
		{
			if (t->m_age <= 1 && t->m_TEX0.TBP0 == bp && t->m_TEX0.TBW == TEX0.TBW && t->HasValidAlpha())
			{
				GL_CACHE("TC: depth: Using RT %x instead of depth because of missing alpha", t->m_TEX0.TBP0);

				// Have to update here, because this is a source, it won't Update().
				if (FullRectDirty(t, 0x7))
				{
					t->Update();
				}
				else if (!t->m_valid_rgb || dst->m_unscaled_size != t->m_unscaled_size)
				{
					if (dst->m_unscaled_size != t->m_unscaled_size)
					{
						t->ResizeTexture({.unscaled_size = t->m_unscaled_size});
					}

					CopyRGBFromDepthToColor(t, dst);
				}

				t->m_valid = t->m_valid.runion(dst->m_valid);
				dst = t;

				// Don't need to de-RTA here as we were actually copying the RGB over, preserving the existing alpha.
				inside_target = false;
				break;
			}
		}
	}

	if (!dst && is_depth)
	{
		// Retry on the render target (Silent Hill 4)
		for (auto t : m_dst[RenderTarget])
		{
			// FIXME: do I need to allow m_age == 1 as a potential match (as DepthStencil) ???
			if (t->m_age <= 1 && t->m_used && t->m_dirty.empty() && GSUtil::HasSharedBits(bp, psm, t->m_TEX0.TBP0, t->m_TEX0.PSM))
			{
				dst = t;
				inside_target = false;
				break;
			}
		}
	}

	if (dst)
	{
		GL_CACHE("TC: depth: dst %s hit: (0x%x, %s)", to_string(dst->m_type),
			TEX0.TBP0, GSUtil::GetPSMName(psm));

		// Create a shared texture source
		src = new Source(TEX0, TEXA);
		src->m_texture = dst->m_texture;
		src->m_scale = dst->m_scale;
		src->m_unscaled_size = dst->m_unscaled_size;
		src->m_shared_texture = true;
		src->m_target = true; // So renderer can check if a conversion is required
		src->m_target_direct = true;
		src->m_from_target = dst; // avoid complex condition on the renderer
		src->m_from_target_TEX0 = dst->m_TEX0;
		src->m_32_bits_fmt = dst->m_32_bits_fmt;
		src->m_valid_rect = dst->m_valid;
		src->m_end_block = dst->m_end_block;

		if (inside_target)
		{
			// Need to set it up as a region target.
			src->m_region.SetX(block_boundary_rect.x, std::max(src->m_from_target->m_valid.z, block_boundary_rect.z));
			src->m_region.SetY(block_boundary_rect.y, std::max(src->m_from_target->m_valid.w, block_boundary_rect.w));
		}

		if (GSRendererHW::GetInstance()->IsTBPFrameOrZ(dst->m_TEX0.TBP0))
		{
			m_temporary_source = src;
		}
		else
		{
			src->SetPages();
			m_src.Add(src);
		}

		if (palette)
		{
			AttachPaletteToSource(src, psm_s.pal, true, true);
		}
	}
	else
	{
		// This is a bit of a worry, since it could load junk from local memory... but it's better than skipping the draw.
		return is_depth ? LookupSource(false, TEX0, TEXA, CLAMP, r, nullptr, possible_shuffle, linear, frame, req_color, req_alpha) : nullptr;
	}

	pxAssert(src->m_texture);
	pxAssert(src->m_scale == (dst ? dst->m_scale : 1.0f));

	return src;
}

GSTextureCache::Source* GSTextureCache::LookupBankSource(GSLocalMemory& memory, u64 generation,
	const GIFRegTEX0& tex0, const GIFRegTEXA& texa)
{
	if (tex0.TW > 10 || tex0.TH > 10)
		return nullptr;

	const GSVector4i rect(0, 0, 1 << tex0.TW, 1 << tex0.TH);
	const auto& psm = GSLocalMemory::m_psm[tex0.PSM];
	const bool indexed = psm.pal != 0;
	InvalidateTemporarySource();
	if (!m_bank_image || m_bank_generation != generation || m_bank_tex0 != tex0.U64 || m_bank_texa != texa.U64)
	{
		// Decode whole swizzled blocks, then upload only the declared dimensions.
		const GSVector4i blocks = rect.ralign<Align_Outside>(psm.bs);
		const int pitch = blocks.z * (indexed ? 1 : 4);
		const auto read = indexed ? psm.rtxP : psm.rtx;
		if (!read || pitch <= 0 || blocks.w <= 0 || static_cast<size_t>(pitch) * blocks.w > UNSWIZZLE_BUFFER_SIZE)
			return nullptr;
		read(memory, memory.GetOffset(tex0.TBP0, tex0.TBW, tex0.PSM), blocks, s_unswizzle_buffer, pitch, texa);
		const auto format = indexed ? GSTexture::Format::UNorm8 : GSTexture::Format::Color;
		std::unique_ptr<GSTexture> image(g_gs_device->CreateTexture(rect.z, rect.w, 1, format));
		if (!image || !image->Update(rect, s_unswizzle_buffer, pitch))
			return nullptr;
		m_bank_image = std::move(image);
		m_bank_generation = generation;
		m_bank_tex0 = tex0.U64;
		m_bank_texa = texa.U64;
	}

	Source* const src = new Source(tex0, texa);
	m_temporary_source = src;
	src->m_texture = m_bank_image.get();
	src->m_scale = 1.0f;
	src->m_shared_texture = true;
	src->m_complete_layers = 1;
	src->m_valid_rect = rect;
	src->m_unscaled_size = GSVector2i(rect.z, rect.w);
	if (indexed)
	{
		if (GSTexture* gpu_clut = g_gs_renderer->m_mem.m_clut.GetGPUTexture())
			AttachPaletteToSource(src, gpu_clut);
		else
		{
			src->m_palette_obj = m_palette_map.LookupPalette(psm.pal, true);
			src->m_palette = src->m_palette_obj->GetPaletteGSTexture();
			src->m_alpha_minmax = src->m_palette_obj->GetAlphaMinMax();
			src->m_valid_alpha_minmax = true;
		}
	}
	return src;
}

GSTextureCache::Source* GSTextureCache::LookupPrivateSource(const GSState::PrivateIndexedTexture& atlas, u64 generation,
	const GIFRegTEX0& tex0, const GIFRegTEXA& texa)
{
	const GSVector4i rect(0, 0, atlas.WIDTH, atlas.SAMPLE_HEIGHT);
	if (m_private_index_generation != generation)
	{
		m_private_index_image.reset();
		m_private_color_images = {};
		m_private_index_generation = generation;
	}

	GSTexture* gpu_clut = g_gs_renderer->m_mem.m_clut.GetGPUTexture();
	const bool paltex = GSConfig.GPUPaletteConversion || gpu_clut;
	std::shared_ptr<Palette> palette;
	if (!gpu_clut)
		palette = m_palette_map.LookupPalette(256, paltex);

	GSTexture* texture;
	if (paltex)
	{
		if (!m_private_index_image)
		{
			std::unique_ptr<GSTexture> image(g_gs_device->CreateTexture(rect.z, rect.w, 1, GSTexture::Format::UNorm8));
			if (!image || !image->Update(rect, atlas.indices.data(), atlas.WIDTH))
				return nullptr;
			m_private_index_image = std::move(image);
			g_perfmon.Put(GSPerfMon::PrivateIndexImageUploads, 1);
		}
		texture = m_private_index_image.get();
	}
	else
	{
		// Preserve native color filtering when the ordinary source uses CPU palette expansion.
		if (m_private_color_images[1].palette == palette)
			std::swap(m_private_color_images[0], m_private_color_images[1]);
		if (m_private_color_images[0].palette != palette)
		{
			const u32* clut = g_gs_renderer->m_mem.m_clut;
			std::vector<u32> colors(atlas.indices.size());
			std::transform(atlas.indices.begin(), atlas.indices.end(), colors.begin(),
				[clut](u8 index) { return clut[index]; });
			std::unique_ptr<GSTexture> image(g_gs_device->CreateTexture(rect.z, rect.w, 1, GSTexture::Format::Color));
			if (!image || !image->Update(rect, colors.data(), atlas.WIDTH * sizeof(u32)))
				return nullptr;
			m_private_color_images[1] = std::move(m_private_color_images[0]);
			m_private_color_images[0] = {palette, std::move(image)};
			g_perfmon.Put(GSPerfMon::PrivateIndexImageUploads, 1);
		}
		texture = m_private_color_images[0].texture.get();
	}

	g_perfmon.Put(GSPerfMon::PrivateTextureBinds, 1);
	InvalidateTemporarySource();
	Source* const src = new Source(tex0, texa);
	m_temporary_source = src;
	src->m_texture = texture;
	src->m_scale = 1.0f;
	src->m_shared_texture = true;
	src->m_complete_layers = 1;
	src->m_valid_rect = rect;
	src->m_unscaled_size = GSVector2i(rect.z, rect.w);
	if (gpu_clut)
		AttachPaletteToSource(src, gpu_clut);
	else
	{
		src->m_palette_obj = std::move(palette);
		src->m_palette = paltex ? src->m_palette_obj->GetPaletteGSTexture() : nullptr;
		src->m_alpha_minmax = src->m_palette_obj->GetAlphaMinMax();
		src->m_valid_alpha_minmax = true;
	}
	return src;
}

GSTextureCache::Source* GSTextureCache::LookupSource(const bool is_color, const GIFRegTEX0& TEX0, const GIFRegTEXA& TEXA, const GIFRegCLAMP& CLAMP, const GSVector4i& r, const GSVector2i* lod, const bool possible_shuffle, const bool linear, const GIFRegFRAME& frame, bool req_color, bool req_alpha)
{
	GL_CACHE("TC: Lookup Source <%d,%d => %d,%d> (0x%x, %s, BW: %u, CBP: 0x%x, TW: %d, TH: %d)", r.x, r.y, r.z, r.w, TEX0.TBP0, GSUtil::GetPSMName(TEX0.PSM), TEX0.TBW, TEX0.CBP, 1 << TEX0.TW, 1 << TEX0.TH);

	const GSLocalMemory::psm_t& psm_s = GSLocalMemory::m_psm[TEX0.PSM];
	//const GSLocalMemory::psm_t& cpsm = psm.pal > 0 ? GSLocalMemory::m_psm[TEX0.CPSM] : psm;

	const u32* const clut = g_gs_renderer->m_mem.m_clut;
	GSTexture* const gpu_clut = (psm_s.pal > 0) ? g_gs_renderer->m_mem.m_clut.GetGPUTexture() : nullptr;

	SourceRegion region = SourceRegion::Create(TEX0, CLAMP);

	// Prevent everything going to rubbish if a game somehow sends a TW/TH above 10, and region isn't being used.
	if ((TEX0.TW > 10 && !region.HasX()) || (TEX0.TH > 10 && !region.HasY()))
	{
		GL_CACHE("TC: Invalid TEX0 size %ux%u without region, aborting draw.", TEX0.TW, TEX0.TH);
		return nullptr;
	}

	// Invalid values show up in dumps but it's unclear if it's a core issue or a bug in the games.
	// Return a temporary source to prevent the lookup from corrupting the TC.
	if (TEX0.TBW > 32 && !GSUtil::IsValidPSM(static_cast<int>(TEX0.PSM)))
	{
		GL_CACHE("TC: Invalid TEX0 (TBW=%d, PSM=%x), using temporary source.", TEX0.TBW, TEX0.PSM);
		return CreateSource(TEX0, TEXA, CLAMP, nullptr, 0, 0, nullptr, nullptr, nullptr, SourceRegion(), true);
	}

	const GSVector2i compare_lod(lod ? *lod : GSVector2i(0, 0));
	Source* src = nullptr;

	// Region textures might be placed in a different page, so check that first.
	const u32 lookup_page = TEX0.TBP0 / GS_BLOCKS_PER_PAGE;
	const int texture_width = static_cast<int>(1u << TEX0.TW);
	const int texture_height = static_cast<int>(1u << TEX0.TH);
	const bool is_fixed_tex0 = region.IsFixedTEX0(texture_width, texture_height);
	if (region.GetMinX() != 0 || region.GetMinY() != 0)
	{
		const GSOffset offset(psm_s.info, TEX0.TBP0, TEX0.TBW, TEX0.PSM);
		const u32 region_page = offset.bn(region.GetMinX(), region.GetMinY()) / GS_BLOCKS_PER_PAGE;
		if (lookup_page != region_page)
		{
			src = FindSourceInMap(TEX0, TEXA, psm_s, clut, gpu_clut, compare_lod, region, is_fixed_tex0, m_src.m_map[region_page], CLAMP, r);
		}
	}
	if (!src)
	{
		src = FindSourceInMap(TEX0, TEXA, psm_s, clut, gpu_clut, compare_lod, region, is_fixed_tex0, m_src.m_map[lookup_page], CLAMP, r);
	}

	if (src && src->m_from_target && GSConfig.UserHacks_TextureInsideRt >= GSTextureInRtMode::MergeTargets && GSLocalMemory::GetUnwrappedEndBlockAddress(TEX0.TBP0, TEX0.TBW, TEX0.PSM, r) > src->m_from_target->m_end_block)
	{
		m_src.RemoveAt(src);
		src = nullptr;
	}

	Target* dst = nullptr;
	int x_offset = 0;
	int y_offset = 0;

	// Indicates that in looking for targets that match the source BP, we found a perfect BP match
	// but the target's valid area was outside the required area for the source. In such cases
	// we want to create a temporary source and load the data from memory.
	bool target_bp_hit_outside_valid_area = false;

#ifdef DISABLE_HW_TEXTURE_CACHE
	if (0)
#else
	if (!src && (GSConfig.UserHacks_CPUFBConversion || TEX0.PSM != PSMT4))
#endif
	{
		const u32 bp = TEX0.TBP0;
		const u32 psm = TEX0.PSM;
		const u32 bw = TEX0.TBW;

		GSVector4i req_rect = r;

		// The read area might be offset but the start of the texture is at the beginning of the space.
		req_rect.x = region.HasX() ? region.GetMinX() : 0;
		req_rect.y = region.HasY() ? region.GetMinY() : 0;

		GSVector4i block_boundary_rect = req_rect;
		const unsigned int block_width = static_cast<unsigned int>(psm_s.bs.x);
		const unsigned int block_height = static_cast<unsigned int>(psm_s.bs.y);
		block_boundary_rect.x = Common::AlignDown(block_boundary_rect.x, block_width);
		block_boundary_rect.y = Common::AlignDown(block_boundary_rect.y, block_height);
		// Round up to the nearst block boundary for lookup to avoid problems due to bilinear and inclusive rects.
		block_boundary_rect.z = std::max(req_rect.x + 1, Common::AlignDown(block_boundary_rect.z + (psm_s.bs.x / 2), block_width));
		block_boundary_rect.w = std::max(req_rect.y + 1, Common::AlignDown(block_boundary_rect.w + (psm_s.bs.y / 2), block_height));

		// Arc the Lad finds the wrong surface here when looking for a depth stencil.
		// Since we're currently not caching depth stencils (check ToDo in CreateSource) we should not look for it here.

		// (Simply not doing this code at all makes a lot of previsouly missing stuff show (but breaks pretty much everything
		// else.)

		bool found_t = false;
		bool tex_merge_rt = false;
		FastList<Target*>& list = m_dst[RenderTarget];
		for (FastListIterator<Target*> i = list.begin(); i != list.end(); ++i)
		{
			Target* t = *i;
			// Make sure it is page aligned, otherwise things get messy with the pixel order (Tomb Raider Legend).
			if (t->m_used)
			{
				//const bool overlaps = t->Inside(bp, bw, psm, block_boundary_rect);
				const bool overlaps = t->Overlaps(bp, bw, psm, block_boundary_rect);
				// Try to make sure the target has available what we need, be careful of self referencing frames with font in the alpha.
				// Also is we have already found a target which we had to offset in to by using a region or exact address,
				// it's probable that's more correct than being inside (Tomb Raider Legends + Project Snowblind)
				// Vakyrie Profile 2 also has some in draws which get done on a different target due to a slight offset, so we need to make sure we have the newer one.
				if (!overlaps || (found_t && (GSState::s_n - dst->m_last_draw) < (GSState::s_n - t->m_last_draw)))
				{
					continue;
				}

				// If the BP is offset in to a page and the format does not match, trying to match up the correct position is very difficult since we don't swizzle.
				// Tomb Raider Legends does a block level BP in PSMT8 over a C16 target, which is just a nightmare to get right.
				// Baldurs Gate used to have this too, but now we can translate HW moves inside targets when the format matches.
				constexpr u32 addr_mask = GS_BLOCKS_PER_PAGE - 1;
				if (((bp & addr_mask) != (t->m_TEX0.TBP0 & addr_mask)) && (bp & addr_mask))
				{
					continue;
				}

				const bool width_match = (std::max(64U, bw * 64U) >> GSLocalMemory::m_psm[psm].info.pageShiftX()) ==
				                         (std::max(64U, t->m_TEX0.TBW * 64U) >> GSLocalMemory::m_psm[t->m_TEX0.PSM].info.pageShiftX());

				// Check for transfers that may have occurred within the textures valid area or completely outside it.
				// Transfers completely outside the valid area may not have been given a dirty rect, so we need both checks.
				const bool t_maybe_dirty = !t->m_dirty.empty() || !t->OverlapsValid(bp, bw, psm, req_rect);

				if (bp == t->m_TEX0.TBP0 && t_maybe_dirty && GSUtil::GetChannelMask(psm) == GSUtil::GetChannelMask(t->m_TEX0.PSM) && !GSRendererHW::GetInstance()->m_draw_transfers.empty())
				{
					bool can_use = true;

					if (!possible_shuffle && !(GSLocalMemory::m_psm[TEX0.PSM].bpp == 16 && GSLocalMemory::m_psm[t->m_TEX0.PSM].bpp == 32) && !width_match && t_maybe_dirty && !t->m_dirty.GetTotalRect(t->m_TEX0, t->m_unscaled_size).eq(t->m_valid))
					{
						std::vector<GSState::GSUploadQueue>::reverse_iterator iter;

						const u64 start_draw = GSRendererHW::GetInstance()->m_draw_transfers.back().draw;

						for (iter = GSRendererHW::GetInstance()->m_draw_transfers.rbegin(); iter != GSRendererHW::GetInstance()->m_draw_transfers.rend();)
						{
							if (TEX0.TBP0 == iter->blit.DBP && GSUtil::HasCompatibleBits(iter->blit.DPSM, TEX0.PSM) && req_rect.rintersect(iter->rect).eq(req_rect))
							{
								can_use = false;
								break;
							}

							// Give up after checking recent draws
							if (start_draw - iter->draw > 0)
							{
								break;
							}

							++iter;
						}
					}

					if (!can_use)
					{
						InvalidateSourcesFromTarget(t);
						i = list.erase(i);
						delete t;
						continue;
					}
				}

				// Typical bug (MGS3 blue cloud):
				// 1/ RT used as 32 bits => alpha channel written
				// 2/ RT used as 24 bits => no update of alpha channel
				// 3/ Lookup of texture that used alpha channel as index, HasSharedBits will return false
				//    because of the previous draw call format
				//
				// Solution: consider the RT as 32 bits if the alpha was used in the past
				// We can render to the target as C32, but mask alpha, in which case, pretend like it doesn't have any.
				const u32 t_psm = t->HasValidAlpha() ? t->m_TEX0.PSM & ~0x1u : ((t->m_TEX0.PSM == PSMCT32) ? PSMCT24 : t->m_TEX0.PSM);
				bool rect_clean = GSUtil::HasSameSwizzleBits(psm, t_psm) || (t_psm == PSMCT32 && GSLocalMemory::m_psm[psm].bpp == 16 && possible_shuffle);
				const bool tex_overlaps = bp >= t->m_TEX0.TBP0 && bp < t->UnwrappedEndBlock();
				const bool real_fmt_match = (GSLocalMemory::m_psm[psm].trbpp == 16) == (t->m_32_bits_fmt == false);
				if (rect_clean && tex_overlaps && !t->m_dirty.empty() && width_match)
				{
					GSVector4i new_rect = req_rect;

					if (linear)
					{
						new_rect.z -= 1;
						new_rect.w -= 1;
					}

					bool partial = false;
					// If it's compatible and page aligned, then handle it this way.
					// It's quicker, and Surface Offsets can get it wrong.
					// Example doing PSMT8H to C32, BP 0x1c80, TBP 0x1d80, incoming rect 0,128 -> 128,256
					// Surface offsets translates it to 0, 128 -> 128, 128, not 0, 0 -> 128, 128.
					if (bp > t->m_TEX0.TBP0)
					{
						const GSVector2i page_size = GSLocalMemory::m_psm[t->m_TEX0.PSM].pgs;
						const bool can_translate = CanTranslate(bp, bw, psm, new_rect, t->m_TEX0.TBP0, t->m_TEX0.PSM, t->m_TEX0.TBW);
						const bool swizzle_match = GSLocalMemory::m_psm[psm].depth == GSLocalMemory::m_psm[t->m_TEX0.PSM].depth;

						if (can_translate)
						{
							if (swizzle_match)
							{
								new_rect = TranslateAlignedRectByPage(t, bp, psm, bw, new_rect);
							}
							else
							{
								// If it's not page aligned, grab the whole pages it covers, to be safe.
								if (GSLocalMemory::m_psm[psm].bpp != GSLocalMemory::m_psm[t->m_TEX0.PSM].bpp)
								{
									const GSVector2i dst_page_size = GSLocalMemory::m_psm[psm].pgs;
									new_rect = GSVector4i(new_rect.x / page_size.x, new_rect.y / page_size.y, (new_rect.z + (page_size.x - 1)) / page_size.x, (new_rect.w + (page_size.y - 1)) / page_size.y);
									new_rect = GSVector4i(new_rect.x * dst_page_size.x, new_rect.y * dst_page_size.y, new_rect.z * dst_page_size.x, new_rect.w * dst_page_size.y);
								}
								else
								{
									new_rect = new_rect.ralign<Align_Outside>(page_size);
								}
								new_rect = TranslateAlignedRectByPage(t, Common::AlignDown(bp, GS_BLOCKS_PER_PAGE), psm, bw, new_rect);
							}

							rect_clean = !new_rect.eq(GSVector4i::zero());
						}
						else
						{
							SurfaceOffsetKey sok;
							sok.elems[0].bp = bp;
							sok.elems[0].bw = bw;
							sok.elems[0].psm = psm;
							sok.elems[0].rect = new_rect;
							sok.elems[1].bp = t->m_TEX0.TBP0;
							sok.elems[1].bw = t->m_TEX0.TBW;
							sok.elems[1].psm = t->m_TEX0.PSM;
							sok.elems[1].rect = t->m_valid;

							const SurfaceOffset so = ComputeSurfaceOffset(sok);
							if (so.is_valid)
							{
								new_rect = so.b2a_offset;
							}
						}
					}

					if (rect_clean)
					{
						bool can_use = true;
						for (const GSDirtyRect& dirty : t->m_dirty)
						{
							const GSVector4i dirty_rect = dirty.GetDirtyRect(t->m_TEX0, t->m_TEX0.PSM != dirty.psm);
							if (!dirty_rect.rintersect(new_rect).rempty())
							{
								rect_clean = false;

								if (!dirty_rect.rintersect(t->m_valid).eq(t->m_valid) || GSUtil::GetChannelMask(t->m_TEX0.PSM) != t->m_dirty.GetDirtyChannels())
								{
									partial |= !new_rect.rintersect(dirty_rect).eq(new_rect) || dirty_rect.eq(new_rect);
								}
								else // Nothing is valid anymore, kill it.
								{
									can_use = false;
								}
								break;
							}
						}

						if (!can_use)
						{
							InvalidateSourcesFromTarget(t);
							i = list.erase(i);
							delete t;
							continue;
						}
					}

					const u32 channel_mask = GSUtil::GetChannelMask(psm);
					const u32 channels = t->m_dirty.GetDirtyChannels() & channel_mask;
					const bool dirty_overlap = !t->m_dirty.GetTotalRect(t->m_TEX0, t->m_unscaled_size).rintersect(new_rect).rempty();
					// If the source is reading the rt, make sure it's big enough.
					if (!possible_shuffle && t && GSUtil::HasCompatibleBits(psm, t->m_TEX0.PSM) && real_fmt_match)
					{
						// Be careful if a new texture has been uploaded that expands the current one (Valkyrie Profile 2 does this)
						const GSVector4i dirty_rect = (!t->m_dirty.empty() && bw == t->m_TEX0.TBW) ? t->m_dirty.GetTotalRect(t->m_TEX0, GSVector2i(new_rect.z, new_rect.w)) : GSVector4i(GSVector4(t->m_valid) * GSVector4(2));
						// Try to clamp the size of the target when using repeat, we don't want it getting too huge.
						GSVector4i resize_rect = new_rect;
						if (CLAMP.WMS == 0 || CLAMP.WMS == 3)
						{
							resize_rect.z = std::min(resize_rect.z, static_cast<int>(t->m_TEX0.TBW) * 64);
						}
						if ((CLAMP.WMT == 0 || CLAMP.WMT == 3) && resize_rect.w > (t->m_valid.w * 2))
						{
							resize_rect.w = std::min(resize_rect.w, std::max(t->m_valid.w * 2, dirty_rect.w));
						}

						if (t->Overlaps(bp, bw, psm, new_rect))
						{
							ResizeTarget(t, resize_rect, bp, psm, bw);
						}
					}
					// If not all channels are clean/dirty or only part of the rect is dirty, we need to update the target.
					if (dirty_overlap && ((channels & channel_mask) != channel_mask || partial))
					{
						t->Update();
						rect_clean = true;
					}

					if (linear)
					{
						new_rect.z += 1;
						new_rect.w += 1;
					}
				}
				else
				{
					rect_clean = t->m_dirty.empty();
					if (!possible_shuffle && frame.Block() != t->m_TEX0.TBP0 && rect_clean && bp == t->m_TEX0.TBP0 && t && GSUtil::HasCompatibleBits(psm, t->m_TEX0.PSM) && width_match && real_fmt_match)
					{
						if (!tex_merge_rt && t->Overlaps(bp, bw, psm, req_rect))
						{
							// Resize but be careful of +bilinear in req_rect, as it can screw valid areas.
							if (psm_s.bpp == GSLocalMemory::m_psm[t->m_TEX0.PSM].bpp && !block_boundary_rect.rintersect(t->m_valid).eq(block_boundary_rect))
							{
								RGBAMask rgba_mask;
								rgba_mask.c.a = req_alpha;
								rgba_mask.c.r = rgba_mask.c.g = rgba_mask.c.b = req_color;
								if (block_boundary_rect.z > t->m_valid.z)
								{
									AddDirtyRectTarget(t, GSVector4i(t->m_valid.z, t->m_valid.y, block_boundary_rect.z, std::max(block_boundary_rect.w, t->m_valid.w)), t->m_TEX0.PSM, t->m_TEX0.TBW, rgba_mask);
								}
								if (block_boundary_rect.w > t->m_valid.w)
								{
									AddDirtyRectTarget(t, GSVector4i(t->m_valid.x, t->m_valid.w, std::max(block_boundary_rect.z, t->m_valid.z), block_boundary_rect.w), t->m_TEX0.PSM, t->m_TEX0.TBW, rgba_mask);
								}
							}

							// Try to clamp the size of the target when using repeat, we don't want it getting too huge.
							GSVector4i resize_rect = req_rect;
							if (CLAMP.WMS == 0 || CLAMP.WMS == 3)
							{
								resize_rect.z = std::min(resize_rect.z, static_cast<int>(t->m_TEX0.TBW) * 64);
							}
							if ((CLAMP.WMT == 0 || CLAMP.WMT == 3) && resize_rect.w > (t->m_valid.w * 2))
							{
								resize_rect.w = std::min(resize_rect.w, t->m_valid.w * 2);
							}

							if (!t->m_valid.rintersect(resize_rect).eq(resize_rect))
							{
								// Resize including the extra pixel for bilinear.
								ResizeTarget(t, resize_rect, bp, psm, bw);
							}
						}
					}
				}

				if (t->m_TEX0.TBP0 != frame.Block() && !possible_shuffle && bp > t->m_TEX0.TBP0 && t->Overlaps(bp, bw, psm, req_rect) && GSUtil::GetChannelMask(psm) == GSUtil::GetChannelMask(t->m_TEX0.PSM) && !width_match)
				{
					GSVector4i new_rect = req_rect;

					if (linear)
					{
						new_rect.z -= 1;
						new_rect.w -= 1;
					}

					const GSLocalMemory::psm_t* src_info = &GSLocalMemory::m_psm[psm];
					const int block_offset = static_cast<int>(bp) - static_cast<int>(t->m_TEX0.TBP0);
					constexpr int blocks_per_page = static_cast<int>(GS_BLOCKS_PER_PAGE);
					const int block_remainder = ((block_offset % blocks_per_page) + blocks_per_page) % blocks_per_page;
					const int page_offset = (block_offset - block_remainder) / blocks_per_page;
					const int start_page = page_offset + (new_rect.x / src_info->pgs.x) + ((new_rect.y / src_info->pgs.y) * std::max(static_cast<int>(bw), 1));
					const int src_page_width = std::max(static_cast<int>((bw * 64) / src_info->pgs.x), 1);
					const int dst_page_width = std::max(static_cast<int>((t->m_TEX0.TBW * 64) / GSLocalMemory::m_psm[t->m_TEX0.PSM].pgs.x), 1);
					if (((start_page % dst_page_width) + src_page_width) > dst_page_width)
					{
						const u32 read_start = GSLocalMemory::GetStartBlockAddress(bp, bw, psm, new_rect);
						const u32 read_end = GSLocalMemory::GetEndBlockAddress(bp, bw, psm, new_rect);

						if (read_start > t->m_TEX0.TBP0 && read_end < t->m_end_block)
						{
							// Probably a bad overlapping target.
							InvalidateSourcesFromTarget(t);
							i = list.erase(i);
							delete t;
							continue;
						}
					}
				}

				bool overlapping_dirty = true;

				if (!rect_clean)
				{
					const u32 read_start = GSLocalMemory::GetStartBlockAddress(bp, bw, psm, block_boundary_rect);
					const u32 read_end = GSLocalMemory::GetUnwrappedEndBlockAddress(bp, bw, psm, block_boundary_rect);
					const GSVector4i dirty_rect = t->m_dirty.GetTotalRect(t->m_TEX0, t->m_unscaled_size);
					const u32 dirty_start = GSLocalMemory::GetStartBlockAddress(t->m_TEX0.TBP0, t->m_TEX0.TBW, t->m_TEX0.PSM, dirty_rect);
					const u32 dirty_end = GSLocalMemory::GetUnwrappedEndBlockAddress(t->m_TEX0.TBP0, t->m_TEX0.TBW, t->m_TEX0.PSM, dirty_rect);

					overlapping_dirty = read_start <= dirty_end && read_end >= dirty_start;

					if (overlapping_dirty && (psm == PSMT8 || psm == PSMT4))
					{
						continue;
					}
				}

				const bool t_clean = ((t->m_dirty.GetDirtyChannels() & GSUtil::GetChannelMask(psm)) == 0) || rect_clean;
				const u32 color_psm = ((psm & 0x30u) == 0x30u) ? (psm & ~0x30u) : psm;
				const u32 tex_color_psm = ((t->m_TEX0.PSM & 0x30u) == 0x30u) ? (t->m_TEX0.PSM & ~0x30u) : t->m_TEX0.PSM;
				const bool can_convert = (GSUtil::HasCompatibleBits(psm, t_psm) && ((bw == t->m_TEX0.TBW) || (bw <= 1 && req_rect.w < GSLocalMemory::m_psm[psm].pgs.y))) ||
				                         (possible_shuffle && ((bw == t->m_TEX0.TBW) || (bw == (t->m_TEX0.TBW * 2) || bw <= 2)) && GSLocalMemory::m_psm[t->m_TEX0.PSM].bpp == 32);

				if (t->m_was_dst_matched)
				{
					// If we don't need alpha, or the alpha is valid
					const bool indexed_format = psm_s.trbpp < 16;
					const bool alpha_ok = (!indexed_format && (!req_alpha || req_alpha == (t->m_valid_alpha_low || t->m_valid_alpha_high))) || (indexed_format && (t->m_valid_alpha_low || t->m_valid_alpha_high));
					if (((!indexed_format && req_color) || (psm == PSMT8 || psm == PSMT4)) && alpha_ok && !t->m_valid_rgb)
					{
						GL_CACHE("TC: Attempt to repopulate RGB for target [%x] on source lookup", t->m_TEX0.TBP0);
						for (Target* dst_match : m_dst[DepthStencil])
						{
							// Be careful of dirty overlap on the targets, we don't really want dirty data.
							if (dst_match->m_TEX0.TBP0 != t->m_TEX0.TBP0 || !dst_match->m_valid_rgb || (!dst_match->m_dirty.empty() && !dst_match->m_dirty.GetTotalRect(dst_match->m_TEX0, dst_match->m_unscaled_size).rintersect(block_boundary_rect).rempty()))
							{
								continue;
							}

							if (!CopyRGBFromDepthToColor(t, dst_match))
							{
								// If we can't update it, then just read back the valid data.
								DevCon.Warning("Failed to update dst matched texture");
							}
							t->m_valid_rgb = true;
							t->m_TEX0 = dst_match->m_TEX0;
							break;
						}
					}
				}

				// Match if we haven't already got a tex in rt
				if (((!t_clean && can_convert) || t_clean || !overlapping_dirty) && GSUtil::HasSharedBits(bp, psm, t->m_TEX0.TBP0, t_psm))
				{
					bool match = true;
					if (found_t && (bw != t->m_TEX0.TBW || t->m_TEX0.PSM != psm))
					{
						match = false;
					}

					// Situations where font has been uploaded to the alpha channel and they use a different buffer width, this can't currently be translated correctly.
					const GSLocalMemory::psm_t req_psm = GSLocalMemory::m_psm[psm];
					if (!possible_shuffle && req_psm.trbpp <= 8 && req_psm.bpp == 32 && t->m_TEX0.TBW != bw && static_cast<int>(bw * 64) != t->m_valid.z && r.w > req_psm.pgs.y)
					{
						match = false;
					}

					// Different swizzle, different width, and dirty, so probably not what we want.
					//	DevCon.Warning("Expected %x Got %x shuffle %d draw %d", psm, t_psm, possible_shuffle, GSState::s_n);
					if (match)
					{
						// It is a complex to convert the code in shader. As a reference, let's do it on the CPU,
						// it will be slow but can work even with upscaling, also fine tune it so it's not enabled when not needed.
						if (psm == PSMT4 || (psm == PSMT8H && GSLocalMemory::m_psm[t->m_TEX0.PSM].bpp == 16))
						{
							// Enable readbacks on PSMT4 as we don't have a dedicated shader (Beyond Good and Evil and Stuntman).
							// Enable readbacks on PSMT8H 16bit as we don't have a dedicated shader (History Channel - Battle for the Pacific, Sea World - Shamu's Big Adventure).
							// Note: Stuntman no longer hits the PSMT4 code path.
							// Note2: Harry Potter is now properly handled with shader conversion and no need to enable frame buffer conversion.
							if (!t->m_drawn_since_read.rempty())
							{
								t->UnscaleRTAlpha();

								if (Read(t, t->m_drawn_since_read))
								{
									t->m_drawn_since_read = GSVector4i::zero();
								}
							}
						}
						else
						{
							const bool outside_target = !t->OverlapsValid(bp, bw, psm, r);

							if (!possible_shuffle && outside_target)
							{
								// Hit a target but source required area outside the target's valid area.
								target_bp_hit_outside_valid_area = true;
								GL_CACHE(
									"TC: LookupSource: Target BP match but outside valid area;"
									" Source=(BP=%04x, BW=%d, PSM=%s, req=(%x,%x - %x,%x));"
									" Target=(BP=%04x, BW=%d, PSM=%s, valid_area=(%x,%x - %x,%x))",
									bp, bw, GSUtil::GetPSMName(psm), r.x, r.y, r.z, r.w,
									t->m_TEX0.TBP0, t->m_TEX0.TBW, GSUtil::GetPSMName(t->m_TEX0.PSM),
									t->m_valid.x, t->m_valid.y, t->m_valid.z, t->m_valid.w);
								continue;
							}
							else
							{
								if (!t->HasValidBitsForFormat(psm, req_color, req_alpha, t->m_TEX0.TBW == TEX0.TBW) && !(possible_shuffle && GSLocalMemory::m_psm[psm].bpp == 16 && GSLocalMemory::m_psm[t->m_TEX0.PSM].bpp == 32))
								{
									continue;
								}

								dst = t;

								found_t = true;
								x_offset = 0;
								y_offset = 0;

								const bool req_rearrange = GSConfig.UserHacks_TargetPageRearranging && !possible_shuffle && bw > 1 && psm == t->m_TEX0.PSM && bw != t->m_TEX0.TBW &&
								                           (r.z > static_cast<int>(t->m_TEX0.TBW * 64) || ((r.w + (GSLocalMemory::m_psm[psm].pgs.y - 1)) / GSLocalMemory::m_psm[psm].pgs.y) > 1);

								if (GSConfig.UserHacks_TextureInsideRt >= GSTextureInRtMode::MergeTargets && GSLocalMemory::GetUnwrappedEndBlockAddress(bp, bw, psm, req_rect) > dst->m_end_block)
								{
									continue;
								}
								else
								{
									tex_merge_rt = req_rearrange;
									break;
								}
							}
						}
					}
				}
				// Make sure the texture actually is INSIDE the RT, it's possibly not valid if it isn't.
				// Also check BP >= TBP, create source isn't equpped to expand it backwards and all data comes from the target. (GH3)
				else if (GSConfig.UserHacks_TextureInsideRt >= GSTextureInRtMode::InsideTargets &&
						 (GSLocalMemory::m_psm[color_psm].bpp >= 16 || (/*possible_shuffle &&*/ GSLocalMemory::m_psm[color_psm].bpp == 8 && GSLocalMemory::m_psm[t->m_TEX0.PSM].bpp >= 16)) && // Channel shuffles or non indexed lookups.
						 t->m_age <= 1 && (!found_t || t->m_last_draw > dst->m_last_draw) /*&& CanTranslate(bp, bw, psm, block_boundary_rect, t->m_TEX0.TBP0, t->m_TEX0.PSM, t->m_TEX0.TBW)*/)
				{
					const u32 end_block = GSLocalMemory::GetEndBlockAddress(bp, TEX0.TBW, TEX0.PSM, r);
					const u32 adj_bp = (end_block < t->m_TEX0.TBP0 && t->UnwrappedEndBlock() > GS_MAX_BLOCKS) ? (bp + GS_MAX_BLOCKS) : bp;
					const u32 rt_tbw = std::max(1U, t->m_TEX0.TBW);
					const u32 horz_page_offset = ((adj_bp - t->m_TEX0.TBP0) / GS_BLOCKS_PER_PAGE) % rt_tbw;

					if (GSLocalMemory::m_psm[psm].bpp == GSLocalMemory::m_psm[t->m_TEX0.PSM].bpp && bw != rt_tbw && block_boundary_rect.height() > GSLocalMemory::m_psm[psm].pgs.y)
					{
						continue;
					}

					// Reading 16bit as 32bit, or vice versa (when there isn't a shuffle) isn't really possible and no conversion is done.
					if (!possible_shuffle && std::abs(GSLocalMemory::m_psm[psm].bpp - GSLocalMemory::m_psm[t->m_TEX0.PSM].bpp) == 16)
					{
						continue;
					}

					if (GSLocalMemory::m_psm[color_psm].bpp == 16 && GSLocalMemory::m_psm[t->m_TEX0.PSM].bpp == 32 && bw != 1 &&
						((t->m_TEX0.TBW < (horz_page_offset + ((block_boundary_rect.z + GSLocalMemory::m_psm[psm].pgs.x - 1) / GSLocalMemory::m_psm[psm].pgs.x)) ||
							(t->m_TEX0.TBW != bw && block_boundary_rect.w > GSLocalMemory::m_psm[psm].pgs.y))))
					{
						DbgCon.Warning("BP %x - 16bit bad match for target bp %x bw %d src %d format %d", adj_bp, t->m_TEX0.TBP0, t->m_TEX0.TBW, bw, t->m_TEX0.PSM);
						continue;
					}
					// Keep note that 2 bw is basically 1 normal page, as bw is in 64 pixels, and 8bit pages are 128 pixels wide, aka 2 bw.
					// Also check for 4HH/HL and 8H which use the alpha channel, if the page order is wrong this can cause problems as well (Jak X font).
					else if (!possible_shuffle && GSLocalMemory::m_psm[psm].trbpp <= 8 &&
							 (GSUtil::GetChannelMask(t->m_TEX0.PSM) != 0xF ||
								 ((GSLocalMemory::m_psm[t->m_TEX0.PSM].bpp != 16 || GSLocalMemory::m_psm[psm].bpp < 16) &&
									 (!(block_boundary_rect.w <= GSLocalMemory::m_psm[psm].pgs.y &&
										  ((GSLocalMemory::m_psm[psm].bpp == 32) ? bw : ((bw + 1) / 2)) <= t->m_TEX0.TBW) &&
										 !(((GSLocalMemory::m_psm[psm].bpp == 32) ? bw : ((bw + 1) / 2)) == rt_tbw)))))
					{
						DbgCon.Warning("BP %x - 8bit bad match for target bp %x bw %d src %d format %d", adj_bp, t->m_TEX0.TBP0, t->m_TEX0.TBW, bw, t->m_TEX0.PSM);
						continue;
					}
					else if (!possible_shuffle && GSLocalMemory::m_psm[psm].bpp <= 8 && TEX0.TBW == 1)
					{
						DbgCon.Warning("Too small for relocation, skipping");
						continue;
					}

					// PSM equality needed because CreateSource does not handle PSM conversion.
					// Only inclusive hit to limit false hits.
					GSVector4i rect = block_boundary_rect;
					const u32 src_bw = bw;
					u32 src_psm = psm;

					// If the input is C16 and it's actually a shuffle of 32bits we need to correct the size.
					if ((tex_color_psm & 0xFu) <= PSMCT24 && (psm & 0x7u) == PSMCT16)
					{
						if (possible_shuffle)
						{
							src_psm = t->m_TEX0.PSM;
							// If it's taking double width for the shuffle, half that.
							if (src_bw == (rt_tbw * 2))
							{
								rect.x /= 2;
								rect.z /= 2;
							}
							else
							{
								rect.y /= 2;
								rect.w /= 2;
							}
						}
						else // Formats are not compatible for normal draws, only shuffles.
						{
							continue;
						}
					}
					if (adj_bp > t->m_TEX0.TBP0)
					{
						if (!region.HasEither() && GSLocalMemory::m_psm[psm].bpp == 32 && (t->m_TEX0.TBW - (((adj_bp - t->m_TEX0.TBP0) / GS_BLOCKS_PER_PAGE) % rt_tbw)) < static_cast<u32>((block_boundary_rect.width() + 63) / 64))
						{
							DbgCon.Warning("Bad alignmenet");
							continue;
						}

						// Make sure it's inside if not a shuffle, sometimes valid areas can get messy, like TOCA Race Driver 2 where it goes over to 480, but it's rounded up to 512 in the shuffle.
						if (!possible_shuffle && !t->Inside(adj_bp, bw, psm, block_boundary_rect))
						{
							continue;
						}

						GSVector4i new_rect = (GSLocalMemory::m_psm[color_psm].bpp != GSLocalMemory::m_psm[t->m_TEX0.PSM].bpp && (psm & 0x7u) != PSMCT16) ? block_boundary_rect : rect;

						const bool can_translate = CanTranslate(adj_bp, bw, src_psm, new_rect, t->m_TEX0.TBP0, t->m_TEX0.PSM, rt_tbw);
						if (can_translate)
						{
							const bool swizzle_match = GSLocalMemory::m_psm[src_psm].depth == GSLocalMemory::m_psm[t->m_TEX0.PSM].depth;
							const GSVector2i& page_size = GSLocalMemory::m_psm[t->m_TEX0.PSM].pgs;
							const GSVector4i page_mask(GSVector4i((page_size.x - 1), (page_size.y - 1)).xyxy());
							rect = new_rect & ~page_mask;

							if (swizzle_match)
							{
								rect = TranslateAlignedRectByPage(t->m_TEX0.TBP0, t->m_end_block, rt_tbw, t->m_TEX0.PSM, t->m_valid, adj_bp, src_psm, bw, new_rect);
								rect.x -= new_rect.x;
								rect.y -= new_rect.y;
							}
							else
							{
								// If it's not page aligned, grab the whole pages it covers, to be safe.
								if (GSLocalMemory::m_psm[psm].bpp != GSLocalMemory::m_psm[t->m_TEX0.PSM].bpp)
								{
									const GSVector2i& dst_page_size = GSLocalMemory::m_psm[t->m_TEX0.PSM].pgs;
									new_rect = GSVector4i(new_rect.x / page_size.x, new_rect.y / page_size.y, (new_rect.z + (page_size.x - 1)) / page_size.x, (new_rect.w + (page_size.y - 1)) / page_size.y);
									new_rect = GSVector4i(new_rect.x * dst_page_size.x, new_rect.y * dst_page_size.y, new_rect.z * dst_page_size.x, new_rect.w * dst_page_size.y);
								}
								else
								{
									new_rect = new_rect.ralign<Align_Outside>(page_size);
								}
								rect = TranslateAlignedRectByPage(t, Common::AlignDown(adj_bp, GS_BLOCKS_PER_PAGE), src_psm, bw, new_rect);
								rect.x -= Common::AlignDown(new_rect.x, static_cast<unsigned int>(page_size.x));
								rect.y -= Common::AlignDown(new_rect.y, static_cast<unsigned int>(page_size.y));
							}

							//rect = rect.rintersect(t->m_valid);

							if (rect.rintersect(t->m_valid - GSVector4i(0, 1).xyxy()).rempty())
							{
								continue;
							}

							if (!t->m_dirty.empty())
							{
								const GSVector4i dirty_rect = t->m_dirty.GetTotalRect(t->m_TEX0, GSVector2i(rect.z, rect.w)).rintersect(rect);
								if (dirty_rect.eq(rect))
								{
									continue;
								}
							}

							if (!t->HasValidBitsForFormat(psm, req_color, req_alpha, rt_tbw == TEX0.TBW) && !(possible_shuffle && GSLocalMemory::m_psm[psm].bpp == 16 && GSLocalMemory::m_psm[t->m_TEX0.PSM].bpp == 32))
							{
								continue;
							}

							x_offset = rect.x;
							y_offset = rect.y;
							dst = t;
							tex_merge_rt = false;
							found_t = true;
							if (dst->m_TEX0.TBP0 == frame.Block() && possible_shuffle)
							{
								break;
							}
							else
							{
								continue;
							}
						}
						else
						{
							const SurfaceOffsetKeyElem source_key = {
								.psm = src_psm,
								.bp = adj_bp,
								.bw = bw,
								.rect = new_rect,
							};
							SurfaceOffset so = ComputeSurfaceOffset(source_key, t);
							if (!so.is_valid && t->Wraps())
							{
								// Improves Beyond Good & Evil shadow.
								const u32 bp_unwrap = bp + GSTextureCache::MAX_BP + 0x1;
								const SurfaceOffsetKeyElem unwrapped_source_key = {
									.psm = src_psm,
									.bp = bp_unwrap,
									.bw = bw,
									.rect = new_rect,
								};
								so = ComputeSurfaceOffset(unwrapped_source_key, t);
							}
							if (so.is_valid)
							{
								if (!t->HasValidBitsForFormat(psm, req_color, req_alpha, rt_tbw == TEX0.TBW) && !(possible_shuffle && GSLocalMemory::m_psm[psm].bpp == 16 && GSLocalMemory::m_psm[t->m_TEX0.PSM].bpp == 32))
								{
									continue;
								}

								dst = t;
								// Offset from Target to Source in Target coords.
								x_offset = so.b2a_offset.x;
								y_offset = so.b2a_offset.y;
								tex_merge_rt = false;
								found_t = true;
								// Keep looking, just in case there is an exact match (Situation: Target frame drawn inside target frame, current makes a separate texture)
								if (dst->m_TEX0.TBP0 == frame.Block() && possible_shuffle)
								{
									break;
								}
								else
								{
									continue;
								}
							}
						}
					}
					else
					{

						// Some games, such as Tomb Raider: Underworld, and Destroy All Humans shift the texture pointer
						// back behind the framebuffer, but then offset their texture coordinates to compensate. Why they
						// do this, I have no idea... but it's usually only a page wide/high of an offset. Thankfully,
						// they also seem to set region clamp with the offset as well, so we can use that to find the target
						// that they're expecting to read from. Example from Tomb Raider: TBP0 0xee0 with a TBW of 8, MINU/V
						// of 64,32, which means 9 pages down, or 0x1000, which lines up with the main framebuffer. Originally
						// I had a check on the end block too, but since the game's a bit rude, it channel shuffles into new
						// targets that it never regularly draws to, which means the end block for them won't be correct.
						// Omitting that check here seemed less risky than blowing CS targets out...
						const GSLocalMemory::psm_t& source_format = GSLocalMemory::m_psm[src_psm];
						const GSVector2i& page_size = source_format.pgs;
						const u32 target_bp = t->m_TEX0.TBP0;
						// A zero stride cannot locate a different row. Leave it to the
						// normal merge/readback paths without taking a remainder by zero.
						const bool aligned_region = bw && bp < target_bp && region.HasX() && region.HasY() &&
						                            !(region.GetMinX() & (page_size.x - 1)) && !(region.GetMinY() & (page_size.y - 1));
						const u32 offset_bp = aligned_region ?
						                          source_format.info.bn(region.GetMinX(), region.GetMinY(), bp, bw) :
						                          0;
						const u32 page_delta = offset_bp >= target_bp ? (offset_bp - target_bp) / GS_BLOCKS_PER_PAGE : 0;
						if (aligned_region && offset_bp >= target_bp &&
							(offset_bp == target_bp || (page_delta % bw) + (rect.width() / page_size.x) <= bw))
						{
							GL_CACHE("TC: Target 0x%x detected in front of TBP 0x%x with %d,%d offset (%d pages)",
								t->m_TEX0.TBP0, TEX0.TBP0, region.GetMinX(), region.GetMinY(),
								(region.GetMinY() / page_size.y) * TEX0.TBW + (region.GetMinX() / page_size.x));

							if (!t->HasValidBitsForFormat(psm, req_color, req_alpha, t->m_TEX0.TBW == TEX0.TBW) && !(possible_shuffle && GSLocalMemory::m_psm[psm].bpp == 16 && GSLocalMemory::m_psm[t->m_TEX0.PSM].bpp == 32))
							{
								continue;
							}

							x_offset = static_cast<int>((page_delta % bw) * static_cast<u32>(page_size.x)) - region.GetMinX();
							y_offset = static_cast<int>((page_delta / bw) * static_cast<u32>(page_size.y)) - region.GetMinY();
							dst = t;
							tex_merge_rt = false;
							found_t = true;

							// Catwoman offsets the RT as well as the texture.
							if (GSRendererHW::GetInstance()->GetCachedCtx()->FRAME.Block() == TEX0.TBP0)
							{
								// Should be page aligned.
								pxAssert(((t->m_TEX0.TBP0 - TEX0.TBP0) % GS_BLOCKS_PER_PAGE) == 0);
								const s32 page_offset = static_cast<s32>((t->m_TEX0.TBP0 - TEX0.TBP0) / GS_BLOCKS_PER_PAGE);
								GL_CACHE("TC: RT also in front of TBP, offsetting draw by %d pages and [%d,%d].", page_offset, x_offset, y_offset);
								GSRendererHW::GetInstance()->OffsetDraw(page_offset, page_offset, x_offset, y_offset);
								break;
							}

							if (dst->m_TEX0.TBP0 == frame.Block() && possible_shuffle)
							{
								break;
							}
							else
							{
								continue;
							}
						}

						// Strictly speaking this path is no longer needed, but I'm leaving it here for now because Guitar
						// Hero III needs it to merge crowd textures.
						else if (GSConfig.UserHacks_TextureInsideRt >= GSTextureInRtMode::MergeTargets && !tex_merge_rt)
						{
							dst = t;
							x_offset = 0;
							y_offset = 0;
							tex_merge_rt = true;

							// Prefer a target inside over a target outside.
							found_t = false;
							if (dst->m_TEX0.TBP0 == frame.Block() && possible_shuffle)
							{
								break;
							}
							else
							{
								continue;
							}
						}
						// Else read it back, might be our only choice. Ridge Racer writes to the right side of 0x1a40 for headlights, then tries to access it with the base of 0x9a0
						// naturally, it misses here. But let's make sure the formats match well enough. coordinates could be too low by half a pixel when on the edge of the screen, so need a conservitive rect.
						else if (bw == t->m_TEX0.TBW && GSLocalMemory::m_psm[psm].bpp == GSLocalMemory::m_psm[t->m_TEX0.PSM].bpp && t->Inside(bp, bw, psm, r.ralign<Align_Inside>(psm_s.bs)))
						{
							if (!t->HasValidBitsForFormat(psm, req_color, req_alpha, true))
							{
								continue;
							}

							GIFRegCLAMP fake_CLAMP;
							fake_CLAMP.WMS = CLAMP_REGION_CLAMP;
							fake_CLAMP.WMT = CLAMP_REGION_CLAMP;
							fake_CLAMP.MINU = 0;
							fake_CLAMP.MINV = 0;
							fake_CLAMP.MAXV = std::min(static_cast<u32>(1u << TEX0.TH), 1022u);
							fake_CLAMP.MAXU = std::min(static_cast<u32>(1u << TEX0.TW), 1022u);
							region = SourceRegion::Create(TEX0, fake_CLAMP);

							const GSVector4i custom_offset_rect = TranslateAlignedRectByPage(t, bp, psm, bw, block_boundary_rect);
							x_offset = custom_offset_rect.x;
							y_offset = custom_offset_rect.y;
							dst = t;
							tex_merge_rt = false;
							found_t = true;
						}
					}
				}
			}
		}

		// Pure depth texture format will be fetched by LookupDepthSource.
		// However guess what, some games (GoW) read the depth as a standard
		// color format (instead of a depth format). All pixels are scrambled
		// (because color and depth don't have same location). They don't care
		// pixel will be several draw calls later.
		//
		// Sigh... They don't help us.

		if (!found_t && !dst && !GSConfig.UserHacks_DisableDepthSupport && !target_bp_hit_outside_valid_area)
		{
			// Let's try a trick to avoid to use wrongly a depth buffer
			// Unfortunately, I don't have any Arc the Lad testcase
			//
			// 1/ Check only current frame, I guess it is only used as a postprocessing effect
			if (is_color)
			{
				for (auto t : m_dst[DepthStencil])
				{
					if (t->m_age <= 1 && t->m_used && t->m_dirty.empty() && GSUtil::HasSharedBits(psm, t->m_TEX0.PSM) && t->Inside(bp, bw, psm, block_boundary_rect))
					{
						GL_INS("TC: Warning depth format read as color format. Pixels will be scrambled");
						// Let's fetch a depth format texture. Rational, it will avoid the texture allocation and the
						// rescaling of the current function.
						if (psm_s.bpp > 8)
						{
							GIFRegTEX0 depth_TEX0;
							depth_TEX0.U32[0] = TEX0.U32[0] | (0x30u << 20u);
							depth_TEX0.U32[1] = TEX0.U32[1];
							src = LookupDepthSource(false, depth_TEX0, TEXA, CLAMP, block_boundary_rect, possible_shuffle, linear, frame, req_color, req_alpha);

							if (src != nullptr)
							{

								if (TEX0.PSM == PSMT8H)
								{
									// Attach palette for GPU texture conversion
									AttachPaletteToSource(src, psm_s.pal, true, true);
								}

								return src;
							}
						}
						else
						{
							if (!possible_shuffle && TEX0.PSM == PSMT8 && (GSLocalMemory::m_psm[t->m_TEX0.PSM].bpp != 32 || !(t->m_valid_alpha_high && t->m_valid_alpha_low && t->m_valid_rgb)))
							{
								continue;
							}
							else
							{
								src = LookupDepthSource(false, TEX0, TEXA, CLAMP, block_boundary_rect, possible_shuffle, linear, frame, req_color, req_alpha, true);

								if (src != nullptr)
								{
									if (TEX0.PSM == PSMT8H)
									{
										// Attach palette for GPU texture conversion
										AttachPaletteToSource(src, psm_s.pal, true, true);
									}

									return src;
								}
							}
						}
					}
				}
			}
		}

		if (tex_merge_rt)
		{
			src = CreateMergedSource(TEX0, TEXA, region, dst->m_scale);
		}
	}

	GSVector4i rect = r;

	if (!src)
	{
#ifdef ENABLE_OGL_DEBUG
		if (dst)
		{
			GL_CACHE("TC: dst %s hit (OFF <%d,%d>): (0x%x, %s)",
				to_string(dst->m_type),
				x_offset,
				y_offset,
				TEX0.TBP0,
				GSUtil::GetPSMName(TEX0.PSM));
		}
		else
		{
			GL_CACHE("TC: src miss (0x%x, 0x%x, %s)", TEX0.TBP0, psm_s.pal > 0 ? TEX0.CBP : 0, GSUtil::GetPSMName(TEX0.PSM));
		}
#endif
		// This is for the condition where the target doesn't exist on a shuffle and it needs to load from memory.
		// The Godfather clears the depth buffer with a normal clear, so our depth target gets deleted, then because it finds no target
		// it assumes it really is 16bits, causing the texture to be full of garbage, and our shuffle handling becomes a mess.
		// In this case it's actually C24, but let's just assume it means C32, it shouldn't matter in this case.
		GIFRegTEX0 src_TEX0 = TEX0;
		if (possible_shuffle && !dst && psm_s.bpp == 16)
		{
			if (frame.FBW == src_TEX0.TBW && frame.FBW <= 14)
			{
				rect.y /= 2;
				rect.w /= 2;

				if (region.HasY())
				{
					const s32 min_y = region.GetMinY() / 2;
					const s32 max_y = region.GetMaxY() / 2;

					region.ClearY();
					region.SetY(min_y, max_y);
				}
			}
			else
			{
				rect.x /= 2;
				rect.z /= 2;

				if (region.HasX())
				{
					const s32 min_x = region.GetMinX() / 2;
					const s32 max_x = region.GetMaxX() / 2;

					region.ClearX();
					region.SetX(min_x, max_x);
				}
			}
			if (TEX0.TBP0 == frame.Block())
			{
				GIFRegTEX0 target_TEX0;
				target_TEX0.TBP0 = frame.Block();
				target_TEX0.PSM = PSMCT32;
				target_TEX0.TBW = frame.FBW;

				if (target_TEX0.TBW > 14)
				{
					target_TEX0.TBW /= 2;
				}

				dst = g_texture_cache->CreateTarget(target_TEX0, GSVector2i(rect.z, rect.w), GSVector2i(rect.z, rect.w), GSRendererHW::GetInstance()->GetUpscaleMultiplier(),
					GSLocalMemory::m_psm[TEX0.PSM].depth ? DepthStencil : RenderTarget, true, 0, false, true, possible_shuffle, rect, nullptr);
			}
			else
			{
				src_TEX0.PSM = PSMCT32;
			}
		}

		src = CreateSource(src_TEX0, TEXA, CLAMP, dst, x_offset, y_offset, lod, &rect, gpu_clut, region, target_bp_hit_outside_valid_area && TEX0.PSM != PSMT8);
		if (!src) [[unlikely]]
		{
			return nullptr;
		}
	}
	else
	{
		GL_CACHE("TC: src hit: (0x%x, 0x%x, %s)",
			TEX0.TBP0, psm_s.pal > 0 ? TEX0.CBP : 0,
			GSUtil::GetPSMName(TEX0.PSM));

		// If it's an old source made from target make sure it isn't a palette,
		// alphas need to be used from the palette then.
		// If it's from a target, we need to make sure the alpha information is up to date,
		// especially in 16/24 bit formats where it can change draw to draw.
		// Guard against merged targets which don't actually link.
		if (!src->m_palette && src->m_target && src->m_from_target)
		{
			src->m_valid_alpha_minmax = true;
			if (src->m_target_direct)
			{
				src->m_scale = src->m_from_target->GetScale();
			}

			if ((src->m_TEX0.PSM & 0xFu) == PSMCT24)
			{
				src->m_alpha_minmax.first = TEXA.AEM ? 0 : TEXA.TA0;
				src->m_alpha_minmax.second = TEXA.TA0;
			}
			else
			{
				src->m_alpha_minmax.first = src->m_from_target->m_alpha_min;
				src->m_alpha_minmax.second = src->m_from_target->m_alpha_max;

				if (!src->m_32_bits_fmt)
				{
					const bool using_both = (static_cast<u32>(src->m_alpha_minmax.first) ^ static_cast<u32>(src->m_alpha_minmax.second)) & 128u;
					const bool using_ta1 = (src->m_alpha_minmax.second & 128u);

					src->m_alpha_minmax.first = TEXA.AEM ? 0 : (using_both ? std::min(TEXA.TA1, TEXA.TA0) : (using_ta1 ? TEXA.TA1 : TEXA.TA0));
					src->m_alpha_minmax.second = (using_both ? std::max(TEXA.TA1, TEXA.TA0) : (using_ta1 ? TEXA.TA1 : TEXA.TA0));
				}
			}
		}

		if (src->m_from_target && src->m_target_direct)
		{
			GSVector4i req_rect = r;

			// The read area might be offset but the start of the texture is at the beginning of the space.
			req_rect.x = region.HasX() ? region.GetMinX() : 0;
			req_rect.y = region.HasY() ? region.GetMinY() : 0;

			const bool dirty_overlap = !src->m_from_target->m_dirty.GetTotalRect(src->m_from_target->m_TEX0, src->m_from_target->m_unscaled_size).rintersect(req_rect).rempty();

			if (dirty_overlap)
			{
				src->m_from_target->Update();
			}

			if (src->m_region.HasEither())
			{
				const int texture_width = static_cast<int>(1u << TEX0.TW);
				const int texture_height = static_cast<int>(1u << TEX0.TH);

				if (src->m_from_target->m_TEX0.TBP0 == src->m_TEX0.TBP0)
				{
					src->m_region.bits = 0;
					src->m_region.SetX(0, region.HasX() ? region.GetMaxX() : texture_width);
					src->m_region.SetY(0, region.HasY() ? region.GetMaxY() : texture_height);
				}
				else if (src->m_TEX0.TBP0 > src->m_from_target->m_TEX0.TBP0)
				{
					const GSVector4i dst_offset = TranslateAlignedRectByPage(src->m_from_target, src->m_TEX0.TBP0, src->m_TEX0.PSM, src->m_TEX0.TBW, GSVector4i(0, 0, 1, 1), false);
					src->m_region.bits = 0;
					src->m_region.SetX(dst_offset.x, dst_offset.x + (region.HasX() ? std::min(region.GetMaxX(), texture_width) : texture_width));
					src->m_region.SetY(dst_offset.y, dst_offset.y + (region.HasY() ? std::min(region.GetMaxY(), texture_height) : texture_height));
				}
			}
		}

		if (gpu_clut)
		{
			AttachPaletteToSource(src, gpu_clut);
		}
		else if (src->m_palette && (!src->m_palette_obj || !src->ClutMatch({clut, psm_s.pal})))
		{
			AttachPaletteToSource(src, psm_s.pal, true, true);
		}
	}

	src->Update(rect);
	return src;
}

GSTextureCache::Target* GSTextureCache::FindTargetOverlap(Target* target, int type, int overlap_pixel_storage_mode)
{
	for (auto t : m_dst[type])
	{
		// Only checks that the texure starts at the requested bp, which shares data. Size isn't considered.
		if (t != target && t->m_TEX0.TBW == target->m_TEX0.TBW && t->m_TEX0.TBP0 >= target->m_TEX0.TBP0 &&
			t->UnwrappedEndBlock() <= target->UnwrappedEndBlock() && GSUtil::HasCompatibleBits(t->m_TEX0.PSM, overlap_pixel_storage_mode))
		{
			return t;
		}
	}
	return nullptr;
}

GSVector2i GSTextureCache::ScaleRenderTargetSize(const GSVector2i& sz, float scale)
{
	return GSVector2i(static_cast<int>(std::ceil(static_cast<float>(sz.x) * scale)),
		static_cast<int>(std::ceil(static_cast<float>(sz.y) * scale)));
}

void GSTextureCache::CombineAlignedInsideTargets(Target* target, GSTextureCache::Source* src)
{
	// Don't combine targets if Tex in RT is off, it will just fail to find them and make a new one, causing a loop of copies.
	if (GSConfig.UserHacks_TextureInsideRt < GSTextureInRtMode::InsideTargets)
	{
		return;
	}

	auto& list = m_dst[target->m_type];

	for (auto i = list.begin(); i != list.end();)
	{
		Target* t = *i;

		if (t != target)
		{
			const GSVector4i t_check_rect = t->m_drawn_since_read.eq(GSVector4i::zero()) ? t->m_valid : t->m_drawn_since_read;
			// Target not contained, skip it.
			// Go from the drawn rect rather than valid as this can be false if expanded by LookupDisplayTarget, we use this metric for the copy anyway.
			if (t->m_TEX0.TBP0 < target->m_TEX0.TBP0 || GSLocalMemory::GetUnwrappedEndBlockAddress(t->m_TEX0.TBP0, t->m_TEX0.TBW, t->m_TEX0.PSM, t_check_rect) > target->UnwrappedEndBlock())
			{
				i++;
				continue;
			}
			// Formats match
			if ((t->m_TEX0.TBW == target->m_TEX0.TBW || t->m_TEX0.TBW == 1) && GSLocalMemory::m_psm[t->m_TEX0.PSM].bpp == GSLocalMemory::m_psm[target->m_TEX0.PSM].bpp)
			{
				const GSLocalMemory::psm_t& t_psm = GSLocalMemory::m_psm[target->m_TEX0.PSM];
				const u32 block_offset = static_cast<u32>(t->m_TEX0.TBP0) - static_cast<u32>(target->m_TEX0.TBP0);
				const u32 block_page_offset = block_offset >> 5u;
				const u32 page_offset = block_page_offset % std::max(1U, target->m_TEX0.TBW);
				const u32 page_width = (t->m_valid.z + (t_psm.pgs.x - 1)) / t_psm.pgs.x;

				if ((page_offset + page_width) <= target->m_TEX0.TBW)
				{
					if (t->m_last_draw > target->m_last_draw || t->m_valid.rintersect(target->m_valid).rempty())
					{
						if (!t->m_drawn_since_read.rempty())
						{
							t->Update();

							const u32 vertical_offset = (block_page_offset / std::max(1U, target->m_TEX0.TBW)) * static_cast<u32>(t_psm.pgs.y);
							const u32 horizontal_offset = page_offset * static_cast<u32>(t_psm.pgs.x);
							const GSVector4i target_drect_unscaled = t->m_drawn_since_read + GSVector4i(static_cast<int>(horizontal_offset), static_cast<int>(vertical_offset)).xyxy();

							const GSVector4 source_rect = GSVector4(t->m_drawn_since_read) / GSVector4(t->m_unscaled_size).xyxy();
							const GSVector4 target_drect = GSVector4(target_drect_unscaled) * target->m_scale;

							const bool valid_color = t->m_valid_rgb;
							const bool has_alpha_channel = (static_cast<u32>(GSUtil::GetChannelMask(t->m_TEX0.PSM)) & 0x8u) != 0u;
							const bool valid_alpha = (t->m_valid_alpha_high || t->m_valid_alpha_low) && has_alpha_channel;

							GL_CACHE("Combining %x-%x in to %x-%x draw %lld", t->m_TEX0.TBP0, t->m_end_block, target->m_TEX0.TBP0, target->m_end_block, GSState::s_n);

							if (target->m_type == RenderTarget)
							{
								g_gs_device->StretchRectAutoMask(t->m_texture, source_rect, target->m_texture,
									target_drect, valid_color, valid_color, valid_color, valid_alpha);
							}
							else
							{
								if (!valid_color || (!valid_alpha && has_alpha_channel))
								{
									GL_CACHE("Warning: CombineAlignedInsideTargets: Depth copy with invalid lower 24 bits or invalid upper 8 bits.");
								}
								g_gs_device->StretchRectAuto(t->m_texture, source_rect, target->m_texture, target_drect, Nearest);
							}

							target->m_valid_rgb |= t->m_valid_rgb;
							target->m_valid_alpha_high |= t->m_valid_alpha_high;
							target->m_valid_alpha_low |= t->m_valid_alpha_low;

							target->UpdateValidity(target_drect_unscaled);
							target->UpdateDrawn(target_drect_unscaled);
						}
					}

					if (src && src->m_from_target == t)
					{
						src->m_texture = t->m_texture;
						src->m_from_target = target;
						src->m_shared_texture = false;
						src->m_target_direct = false;
						t->m_texture = nullptr;
					}

					InvalidateSourcesFromTarget(t);
					i = list.erase(i);
					delete t;

					continue;
				}
			}
		}
		i++;
	}
}

GSTextureCache::RescaleHelper::RescaleHelper(const GSVector2i& size, float scale)
	: m_size(size)
	, m_scale(scale)
{
}

void GSTextureCache::RescaleHelper::CalcRescale(const Target* tgt)
{
	// TODO Possible optimization: rescale only the validity rectangle of the old target texture into the new one.
	m_clear = (m_size.x > tgt->m_unscaled_size.x || m_size.y > tgt->m_unscaled_size.y);
	SetNewSize(m_size.max(tgt->m_unscaled_size), m_scale);
	m_dRect = (GSVector4(GSVector4i::loadh(tgt->m_unscaled_size)) * GSVector4(m_scale)).ceil();
	GL_INS("TC: Rescale: %dx%d: %dx%d @ %f -> %dx%d @ %f",
		tgt->m_unscaled_size.x, tgt->m_unscaled_size.y,
		tgt->m_texture->GetWidth(), tgt->m_texture->GetHeight(), tgt->m_scale,
		m_new_scaled_size.x, m_new_scaled_size.y, m_scale);
}

void GSTextureCache::RescaleHelper::SetNewSize(const GSVector2i& new_size, float scale)
{
	m_new_size = new_size;
	m_new_scaled_size = ScaleRenderTargetSize(new_size, scale);
}

GSTextureCache::Target* GSTextureCache::LookupDrawTarget(GIFRegTEX0 TEX0, const GSVector2i& size, float scale, int draw_target_type,
	bool used, u32 fbmask, bool preload, bool preserve_rgb, bool preserve_alpha, const GSVector4i draw_rect,
	bool is_shuffle, bool possible_clear, bool preserve_scale, GSTextureCache::Source* src, GSTextureCache::Target* ds, int offset)
{
	const GSLocalMemory::psm_t& psm_s = GSLocalMemory::m_psm[TEX0.PSM];
	const u32 bp = TEX0.TBP0;

	RescaleHelper rescaler(size, scale);

	Target* dst = nullptr;
	Target* dst_match = nullptr;

	const GSVector4i min_rect = draw_rect.max_u32(GSVector4i(0, 0, draw_rect.x, draw_rect.y));

	// Two iterations: one for the same type and one for the opposite type.
	for (int iteration = 0; iteration < 2; iteration++)
	{
		if (dst != nullptr)
		{
			break;
		}

		auto& new_dst = iteration == 0 ? dst : dst_match;
		FastList<Target*>* const list = &m_dst[iteration == 0 ? draw_target_type : (1 - draw_target_type)];
		for (auto i = list->begin(); i != list->end();)
		{
			Target* t = *i;
			if (bp == t->m_TEX0.TBP0)
			{
				bool can_use = true;

				if (new_dst && ((GSState::s_n - new_dst->m_last_draw) < (GSState::s_n - t->m_last_draw) && new_dst->m_TEX0.TBP0 <= bp))
				{
					DevCon.Warning("Ignoring target at %x as one at %x is newer", t->m_TEX0.TBP0, new_dst->m_TEX0.TBP0);
					i++;
					continue;
				}

				// If there's no valid RGB, it can't be interchanged between RT and Depth
				if (iteration == 1)
				{
					const u32 valid_mask = (t->m_valid_rgb ? 0x7u : 0x0u) | ((t->m_valid_alpha_low || t->m_valid_alpha_high) ? 0x8u : 0x0u);
					if ((!(valid_mask & GSUtil::GetChannelMask(TEX0.PSM)) || (!is_shuffle && TEX0.TBW < (t->m_TEX0.TBW / 2))) ||
						(!is_shuffle && GSLocalMemory::m_psm[t->m_TEX0.PSM].bpp != GSLocalMemory::m_psm[TEX0.PSM].bpp))
					{
						if (!preserve_rgb && !preserve_alpha && (!src || src->m_from_target != t) && (valid_mask & GSUtil::GetChannelMask(TEX0.PSM)))
						{
							InvalidateSourcesFromTarget(t);
							i = list->erase(i);
							delete t;
						}
						else
						{
							i++;
						}
						continue;
					}
				}

				// if It's an old target and it's being completely overwritten, kill it.
				// Dragon Quest 8 reuses a render-target sized buffer as a single-page buffer, without clearing it. But,
				// it does dirty it by writing over the 64x64 region. So while we can't use this heuristic for tossing
				// targets at BW=1 because it breaks other games, we can when the *new* buffer area is completely dirty.
				if (((!preserve_rgb && !preserve_alpha) || (t->m_was_dst_matched && fbmask == 0xffffff)) && TEX0.TBW != t->m_TEX0.TBW)
				{
					// Old targets or shrunk targets where Y draw height goes outside the page.
					if (TEX0.TBW > 1 && (t->m_age >= 1 || (draw_target_type == RenderTarget && draw_rect.w > GSLocalMemory::m_psm[t->m_TEX0.PSM].pgs.y && TEX0.TBW < t->m_TEX0.TBW)))
					{
						can_use = false;
					}
					else if (!t->m_dirty.empty())
					{
						const GSVector4i size_rect = GSVector4i::loadh(size);
						can_use = !t->m_dirty.GetTotalRect(TEX0, size).rintersect(size_rect).eq(size_rect);
					}
				}
				else if (!GSConfig.UserHacks_TargetPageRearranging && draw_target_type == RenderTarget && (fbmask == 0xffffff && !t->m_was_dst_matched && TEX0.TBW != t->m_TEX0.TBW))
				{
					// When returning to being matched with the Z buffer in width, we need to make sure the RGB is up to date as it could get used later (Hitman Contracts).
					const FastList<Target*>& rev_list = m_dst[1 - draw_target_type];
					for (auto j = rev_list.begin(); j != rev_list.end(); ++j)
					{
						const Target* const ds = *j;

						if (t->m_TEX0.TBP0 != ds->m_TEX0.TBP0 || !ds->m_valid_rgb || TEX0.TBW != ds->m_TEX0.TBW)
						{
							continue;
						}

						t->m_was_dst_matched = true;
						t->m_valid_rgb = false;
						break;
					}
				}
				// TODO: What might be a nicer sohe FBW
				// 2. The dirty+valid rects will need to also be rearranged
				// 3. This could mean larger talution than this, is to rearrange the targets to match the new layout, however this comes with some caviets:
				// 1. They can draw wider than trgets hanging around more
				// 4. Sources which reference a target may become invalid and will need to be removed
				// 5. Potential performance implications from additional render passes/copying
				//
				// But the bonuses are:
				// 1. Rearranging the page layout will fix quite a few games which do this
				// 2. Preserved data will be in the correct place (in most cases)
				// 3. Less deleting sources/targets
				// 4. We can basically do clears in hardware, if they aren't insane ones
				bool dirtied_area = !t->m_dirty.empty();

				// Check it covers the whole area of the new draw
				if (!is_shuffle && dirtied_area)
				{
					const u32 draw_start = GSLocalMemory::GetStartBlockAddress(TEX0.TBP0, TEX0.TBW, TEX0.PSM, draw_rect);
					const u32 draw_end = GSLocalMemory::GetEndBlockAddress(TEX0.TBP0, TEX0.TBW, TEX0.PSM, draw_rect);

					const GSVector4i dirty_rect = t->m_dirty.GetTotalRect(t->m_TEX0, t->m_unscaled_size);
					const u32 dirty_start = GSLocalMemory::GetStartBlockAddress(t->m_TEX0.TBP0, t->m_TEX0.TBW, t->m_TEX0.PSM, dirty_rect);
					const u32 dirty_end = GSLocalMemory::GetEndBlockAddress(t->m_TEX0.TBP0, t->m_TEX0.TBW, t->m_TEX0.PSM, dirty_rect);

					if (dirty_end < draw_end || dirty_start > draw_start)
					{
						dirtied_area = false;
					}
				}

				if (can_use && ((!is_shuffle && dirtied_area) || (is_shuffle && src && GSLocalMemory::m_psm[src->m_TEX0.PSM].bpp == 8 && GSLocalMemory::m_psm[t->m_TEX0.PSM].bpp == 16)) && ((preserve_alpha && preserve_rgb) || (draw_rect.w > GSLocalMemory::m_psm[t->m_TEX0.PSM].pgs.y && !possible_clear)) && TEX0.TBW != t->m_TEX0.TBW)
				{
					can_use = false;
				}

				if (can_use)
				{
					if (used)
					{
						list->MoveFront(i.Index());
					}

					new_dst = t;
					new_dst->m_32_bits_fmt |= (psm_s.bpp != 16);

					break;
				}
				else if (!(src && src->m_from_target == t))
				{
					GL_INS("TC: Deleting RT BP 0x%x BW %d PSM %s due to change in target", t->m_TEX0.TBP0, t->m_TEX0.TBW, GSUtil::GetPSMName(t->m_TEX0.PSM));
					InvalidateSourcesFromTarget(t);
					i = list->erase(i);
					delete t;

					continue;
				}
			}
			// Probably pointing to half way through the target
			else if (!min_rect.rempty() && GSConfig.UserHacks_TextureInsideRt >= GSTextureInRtMode::InsideTargets)
			{
				// Some games misuse the scissor so it ends up valid 1 pixel over, which causes hell for us. So check if it still overlaps without the extra pixel.
				const GSVector4i adjusted_valid = GSVector4i(t->m_valid.x, t->m_valid.y, std::min(t->m_valid.z, static_cast<int>(t->m_TEX0.TBW) * 64), t->m_valid.w - 1);
				u32 adjusted_endblock = GSLocalMemory::GetUnwrappedEndBlockAddress(t->m_TEX0.TBP0, t->m_TEX0.TBW, t->m_TEX0.PSM, adjusted_valid);
				if (adjusted_endblock <= bp)
				{
					i++;
					continue;
				}
				const GSVector4i adjusted_rect = GSVector4i(min_rect.x, min_rect.y, std::min(min_rect.z, static_cast<int>(t->m_TEX0.TBW) * 64), min_rect.w - 1);
				// Also check the offset from the bp to the current request to see if it overlaps the begining of the selected target.
				adjusted_endblock = GSLocalMemory::GetUnwrappedEndBlockAddress(TEX0.TBP0, TEX0.TBW, TEX0.PSM, adjusted_rect);
				if (adjusted_endblock <= t->m_TEX0.TBP0)
				{
					i++;
					continue;
				}

				const GSLocalMemory::psm_t& s_psm = GSLocalMemory::m_psm[TEX0.PSM];
				const u32 target_start_block = static_cast<u32>(t->m_TEX0.TBP0);
				const u32 request_block_offset = (bp >= target_start_block) ? (bp - target_start_block) : (target_start_block - bp);
				const u32 widthpage_offset = (request_block_offset >> 5u) % std::max(t->m_TEX0.TBW, 1U);
				const bool is_aligned_ok = widthpage_offset == 0 || ((min_rect.width() <= static_cast<int>((t->m_TEX0.TBW - widthpage_offset) * 64) && (t->m_TEX0.TBW == TEX0.TBW || TEX0.TBW == 1)) && bp >= t->m_TEX0.TBP0);
				const bool no_target_or_newer = (!new_dst || ((GSState::s_n - new_dst->m_last_draw) < (GSState::s_n - t->m_last_draw)));
				const bool width_match = (t->m_TEX0.TBW == TEX0.TBW || (TEX0.TBW == 1 && draw_rect.w <= GSLocalMemory::m_psm[t->m_TEX0.PSM].pgs.y));
				const bool ds_offset = !ds || offset != 0;
				const bool is_double_buffer = TEX0.TBP0 == ((((t->m_end_block + 1) - t->m_TEX0.TBP0) / 2) + t->m_TEX0.TBP0);
				const bool source_match = src && src->m_TEX0.TBP0 <= bp && src->m_end_block > bp && src->m_TEX0.TBW == TEX0.TBW && src->m_from_target && src->m_from_target == t && t->Inside(bp, TEX0.TBW, TEX0.PSM, min_rect);
				const bool was_used_last_draw = t->m_last_draw == (GSState::s_n - 1);
				// if it's a shuffle, some games tend to offset back by a page, such as Tomb Raider, for no disernable reason, but it then causes problems.
				// This can also happen horizontally (Catwoman moves everything one page left with shuffles), but this is too messy to deal with right now.
				const u32 shuffle_row_mask = static_cast<u32>(s_psm.pgs.y - 1);
				const int shuffle_row_remainder = static_cast<int>(static_cast<u32>(min_rect.w) & shuffle_row_mask);
				const bool overlaps = t->Overlaps(bp, TEX0.TBW, TEX0.PSM, min_rect) || (is_shuffle && src && GSLocalMemory::m_psm[src->m_TEX0.PSM].bpp == 8 && t->Overlaps(bp, TEX0.TBW, TEX0.PSM, min_rect + GSVector4i(0, 0, 0, s_psm.pgs.y - shuffle_row_remainder)));
				if (source_match || (no_target_or_newer && is_aligned_ok && width_match && overlaps && (is_shuffle || ds_offset || is_double_buffer || was_used_last_draw)))
				{
					// If it overlaps but the target is huge and the Z isn't offset, we need to split the buffer, so let's shrink this one down.
					// 896 is just 448 * 2,just gives the buffer chance to be larger than normal, in case they do something like 640x640, or something ridiculous.
					const u32 target_block_span = (t->m_end_block + 1u) - target_start_block;
					const u32 target_midpoint_block = (target_block_span >> 1u) + target_start_block;
					if (!is_shuffle && (ds && offset == 0 && (t->m_valid.w >= 896) && target_midpoint_block <= bp))
					{
						const u32 local_page_offset = (bp - target_start_block) >> 5u;
						const u32 local_row_offset = (local_page_offset / std::max(t->m_TEX0.TBW, 1U)) * static_cast<u32>(s_psm.pgs.y);
						const int local_offset = static_cast<int>(local_row_offset);
						// If the ds was derrived from the current target and we plan on splitting it, we need to separate them out so now the first half is just the DS.
						if (ds->m_was_dst_matched && ds->m_TEX0.TBP0 == t->m_TEX0.TBP0)
						{
							ds->m_was_dst_matched = false;
							ds->m_valid.w -= local_offset;
							ds->ResizeValidity(ds->m_valid);
						}
						new_dst = CreateTarget(TEX0, GSVector2i(t->m_valid.z, t->m_valid.w - local_offset), GSVector2i(t->m_valid.z, t->m_valid.w - local_offset), rescaler.m_scale, draw_target_type, true, fbmask, false, false, preserve_rgb || preserve_alpha, GSVector4i::zero(), src);
						if (new_dst)
						{
							new_dst->m_32_bits_fmt |= (psm_s.bpp != 16);
						}

						break;
					}

					// I know what you're thinking, and I hate the guy who wrote it too (me). Project Snowblind, Tomb Raider etc decide to offset where they're drawing using a channel shuffle, and this gets messy, so best just to kill the old target.
					if (is_shuffle && src && src->m_TEX0.PSM == PSMT8 && GSRendererHW::GetInstance()->m_context->FRAME.FBW == 1 && t->m_last_draw != (GSState::s_n - 1) && src->m_from_target && (src->m_from_target->m_TEX0.TBP0 == src->m_TEX0.TBP0 || (static_cast<u32>(GetFloorPageDelta(static_cast<int>(src->m_TEX0.TBP0) - static_cast<int>(src->m_from_target->m_TEX0.TBP0))) % std::max(src->m_from_target->m_TEX0.TBW, 1U) == 0u)) && widthpage_offset && src->m_from_target != t)
					{
						if (iteration == 0)
						{
							GL_INS("TC: Deleting RT BP 0x%x BW %d PSM %s offset overwrite shuffle", t->m_TEX0.TBP0, t->m_TEX0.TBW, GSUtil::GetPSMName(t->m_TEX0.PSM));
							InvalidateSourcesFromTarget(t);
							i = list->erase(i);
							delete t;
						}
						else
						{
							i++;
						}
						continue;
					}

					if (!is_shuffle && (!GSUtil::HasSameSwizzleBits(t->m_TEX0.PSM, TEX0.PSM) ||
										   ((widthpage_offset % std::max(t->m_TEX0.TBW, 1U)) != 0 && ((widthpage_offset + (min_rect.width() + (s_psm.pgs.x - 1)) / s_psm.pgs.x)) > t->m_TEX0.TBW)))
					{
						const int page_offset = TEX0.TBP0 - t->m_TEX0.TBP0;
						const int number_pages = page_offset / 32;
						const int target_buffer_width = static_cast<int>(std::max(t->m_TEX0.TBW, 1u));
						const int row_offset = number_pages / target_buffer_width;
						const int page_height = GSLocalMemory::m_psm[t->m_TEX0.PSM].pgs.y;
						const int vertical_position = row_offset * page_height;

						if (src && src->m_from_target == t && src->m_target_direct && vertical_position >= t->m_valid.w / 2)
						{
							// Valids and drawn since last read doesn't match, keep the target but resize it.
							src->m_valid_rect.w = std::min(vertical_position, src->m_valid_rect.w);
							t->m_valid.w = std::min(vertical_position, t->m_valid.w);
							t->ResizeValidity(t->m_valid);
							t->ResizeDrawn(t->m_valid);
							++i;
						}
						else
						{
							if (iteration == 0)
							{
								GL_INS("TC: Deleting RT BP 0x%x BW %d PSM %s due to change in target", t->m_TEX0.TBP0, t->m_TEX0.TBW, GSUtil::GetPSMName(t->m_TEX0.PSM));
								InvalidateSourcesFromTarget(t);
								i = list->erase(i);
								delete t;
							}
							else
							{
								i++;
							}
						}

						continue;
					}

					GSVector4i lookup_rect = min_rect;

					if (is_shuffle)
					{
						lookup_rect = lookup_rect.andnot(GSVector4i(8));
					}

					const GSVector4i translated_rect = GSVector4i(0, 0, 0, 0).max_i32(TranslateAlignedRectByPage(t, TEX0.TBP0, TEX0.PSM, TEX0.TBW, lookup_rect));
					const GSVector4i dirty_rect = t->m_dirty.empty() ? GSVector4i::zero() : t->m_dirty.GetTotalRect(t->m_TEX0, t->m_unscaled_size);
					const bool all_dirty = dirty_rect.eq(t->m_valid);


					if (!is_shuffle && !dirty_rect.rempty() && (!preserve_alpha && !preserve_rgb) && (GSState::s_n - 3) > t->m_last_draw)
					{
						GL_INS("TC: Deleting RT BP 0x%x BW %d PSM %s due to dirty areas not preserved (Likely change in target)", t->m_TEX0.TBP0, t->m_TEX0.TBW, GSUtil::GetPSMName(t->m_TEX0.PSM));
						InvalidateSourcesFromTarget(t);
						i = list->erase(i);
						delete t;

						continue;
					}

					if (!all_dirty && ((translated_rect.w <= t->m_valid.w) || widthpage_offset == 0 || (GSState::s_n - 3) <= t->m_last_draw))
					{
						if (TEX0.TBW == t->m_TEX0.TBW && !is_shuffle && widthpage_offset == 0 && ((min_rect.w + 63) / 64) > 1)
						{
							// Beyond Good and Evil does this awful thing where it puts one framebuffer at 0xf00, with the first row of pages blanked out, and the whole thing goes down to 0x2080
							// which is a problem, because it then puts the Z buffer at 0x1fc0, then offsets THAT by 1 row of pages, so it starts at, you guessed it, 2080.
							// So let's check the *real* start.
							const u32 real_start_address = GSLocalMemory::GetStartBlockAddress(t->m_TEX0.TBP0, t->m_TEX0.TBW, t->m_TEX0.PSM, t->m_drawn_since_read);
							const u32 new_end_address = GSLocalMemory::GetEndBlockAddress(TEX0.TBP0, TEX0.TBW, TEX0.PSM, min_rect);

							// Not really overlapping.
							if (real_start_address > new_end_address)
							{
								i++;
								continue;
							}
						}

						//DevCon.Warning("Here draw %d wanted %x PSM %x got %x PSM %x offset of %d pages width %d pages draw width %d", GSState::s_n, bp, TEX0.PSM, t->m_TEX0.TBP0, t->m_TEX0.PSM, (bp - t->m_TEX0.TBP0) >> 5, t->m_TEX0.TBW, draw_rect.width());
						new_dst = t;
						new_dst->m_32_bits_fmt |= (psm_s.bpp != 16);

						//Continue just in case there's a newer target
						if (used)
						{
							list->MoveFront(i.Index());
						}
						if (t->m_TEX0.TBP0 <= bp || GSLocalMemory::GetStartBlockAddress(TEX0.TBP0, TEX0.TBW, TEX0.PSM, min_rect) >= bp)
						{
							break;
						}
						else
						{
							continue;
						}
					}
				}
			}

			i++;
		}
	}

	if (dst)
	{
		dst = ProcessTargetAfterLookup(rescaler, dst, TEX0, size, draw_target_type, used, fbmask, false, preload, preserve_rgb,
			preserve_alpha, draw_rect, is_shuffle, possible_clear, preserve_scale, src, ds, offset);
	}
	else if (!GSConfig.UserHacks_DisableDepthSupport)
	{
		if (!dst_match)
		{
			const int rev_type = (draw_target_type == DepthStencil) ? RenderTarget : DepthStencil;
			// Depth stencil/RT can be an older RT/DS but only check recent RT/DS to avoid to pick
			// some bad data.
			FastList<Target*>& rev_list = m_dst[rev_type];
			for (FastListIterator<Target*> i = rev_list.begin(); i != rev_list.end(); ++i)
			{
				Target* t = *i;
				// Don't pull in targets without valid lower 24 bits unless the Z is 32bits and the alpha is valid, it makes no sense to convert them otherwise.
				// FIXME: Technically the difference in size is fine, but if the target gets reinterpreted, the hw renderer doesn't rearrange the target.
				// This does cause some extra uploads in some games (like Burnout), but without this, bad data gets displayed in games like Transformers.
				if (bp != t->m_TEX0.TBP0 || (!t->m_valid_rgb && (!(GSUtil::GetChannelMask(TEX0.PSM) & 0x8u) || !(t->m_valid_alpha_low || t->m_valid_alpha_high))) ||
					(!is_shuffle && t->m_TEX0.TBW != TEX0.TBW && (possible_clear || ((~GSLocalMemory::m_psm[t->m_TEX0.PSM].fmsk | fbmask) == 0xffffffff))))
				{
					continue;
				}
				// If the format is completely different, but it's the same location, it's likely just overwriting it, so get rid.
				// Make sure it's not currently in use, that could be bad.
				if (!is_shuffle && (!ds || (ds != t)) &&
					t->m_TEX0.TBW != TEX0.TBW && TEX0.TBW != 1 && !preserve_rgb && min_rect.w > GSLocalMemory::m_psm[t->m_TEX0.PSM].pgs.y)
				{
					if (src && src->m_target && src->m_from_target == t && src->m_target_direct)
					{
						src->m_target_direct = false;
						src->m_shared_texture = false;
						t->m_texture = nullptr;
					}

					GL_CACHE("TC: Deleting Z draw %d", GSState::s_n);
					InvalidateSourcesFromTarget(t);
					i = rev_list.erase(i);
					delete t;
					continue;
				}
				const GSLocalMemory::psm_t& t_psm_s = GSLocalMemory::m_psm[t->m_TEX0.PSM];
				if (t_psm_s.bpp != psm_s.bpp)
				{
					bool remove_target = possible_clear || (used && !is_shuffle);

					// If we have a BW change, and it's not a multiple of 2 (for a shuffle), the game's going to get a jigsaw
					// puzzle of pages and can't be expecting to have legitimate data. Tokimeki Memorial 3 reuses a BW 17
					// buffer as BW 10, and if we don't discard the BW 17 buffer, the BW 10 buffer ends up twice the size.
					const u32 shuffle_bw = (psm_s.bpp > t_psm_s.bpp) ? (TEX0.TBW / 2u) : (TEX0.TBW * 2u);
					if (t->m_TEX0.TBW != TEX0.TBW && (t->m_TEX0.TBW != shuffle_bw && !is_shuffle))
					{
						// But we'll make sure the whole existing target's actually being drawn over to be safe.
						const u32 end_block = GSLocalMemory::GetUnwrappedEndBlockAddress(TEX0.TBP0, TEX0.TBW, TEX0.PSM, draw_rect);
						if (end_block >= t->UnwrappedEndBlock())
						{
							GL_CACHE("TC: Not converting %s at %x TBW %u with end block of %x when we're drawing through %x",
								to_string(rev_type), t->m_TEX0.TBP0, t->m_TEX0.TBW, t->UnwrappedEndBlock(), end_block);
							remove_target = true;
						}
					}

					// Probably an old target, get rid of it.
					if (remove_target)
					{
						// DT Racer hits this path and causes a crash when RT in RT is disabled,
						// so let's make sure source and target texture isn't linked/shared before deleting the target.
						if (src && src->m_target && src->m_from_target == t && src->m_target_direct)
						{
							src->m_target_direct = false;
							src->m_shared_texture = false;
							t->m_texture = nullptr;
						}

						InvalidateSourcesFromTarget(t);
						i = rev_list.erase(i);
						delete t;
						continue;
					}
				}

				if (t->m_age == 0)
				{
					dst_match = t;
					break;
				}
				else if (t->m_age == 1 && (preserve_rgb || (preserve_alpha && (t->m_valid_alpha_low || t->m_valid_alpha_high))))
				{
					dst_match = t;
				}
			}
		}

		if (dst_match)
		{
			// dst_match, we only want to use a matched target if it's actually being used.

			rescaler.CalcRescale(dst_match);

			// If we don't need A, and the existing target doesn't have valid alpha, don't bother converting it.
			const bool has_alpha = dst_match->HasValidAlpha();
			const bool preserve_target = (preserve_rgb || (preserve_alpha && has_alpha)) ||
			                             !draw_rect.rintersect(dst_match->m_valid).eq(dst_match->m_valid);

			bool half_width = false;

			if (GSLocalMemory::m_psm[TEX0.PSM].bpp == 32 && GSLocalMemory::m_psm[dst_match->m_TEX0.PSM].bpp == 16)
			{
				if (dst_match->m_valid.z == ((TEX0.TBW * 64) * 2))
				{
					half_width = true;
				}
			}

			// Clear instead of invalidating if there is anything which isn't touched.
			rescaler.m_clear |= (!preserve_target && fbmask != 0);
			GIFRegTEX0 new_TEX0;
			new_TEX0.TBP0 = GSConfig.UserHacks_TextureInsideRt >= GSTextureInRtMode::InsideTargets ? dst_match->m_TEX0.TBP0 : TEX0.TBP0;
			new_TEX0.TBW = (!half_width) ? dst_match->m_TEX0.TBW : TEX0.TBW;
			new_TEX0.PSM = is_shuffle ? dst_match->m_TEX0.PSM : TEX0.PSM;

			const TargetCreateParams target_create_params{
				.texture_register = new_TEX0,
				.unscaled_size = rescaler.m_new_size,
				.scale = rescaler.m_scale,
				.target_type = draw_target_type,
				.clear = rescaler.m_clear,
			};
			dst = Target::Create(target_create_params);
			if (!dst)
			{
				return nullptr;
			}

			dst->m_32_bits_fmt = dst_match->m_32_bits_fmt;
			dst->OffsetHack_modxy = dst_match->OffsetHack_modxy;
			dst->m_end_block = dst_match->m_end_block; // If we're copying the size, we need to keep the end block.
			dst->m_valid = dst_match->m_valid;
			dst->m_valid_alpha_low = dst_match->m_valid_alpha_low; //&& psm_s.trbpp != 24;
			dst->m_valid_alpha_high = dst_match->m_valid_alpha_high; //&& psm_s.trbpp != 24;
			dst->m_valid_rgb = dst_match->m_valid_rgb && (dst->m_TEX0.TBW == TEX0.TBW || min_rect.w <= GSLocalMemory::m_psm[dst_match->m_TEX0.PSM].pgs.y);
			dst->m_was_dst_matched = !dst_match->m_was_dst_matched;
			dst_match->m_valid_rgb = preserve_rgb;

			if (GSLocalMemory::m_psm[dst->m_TEX0.PSM].bpp == 16 && GSLocalMemory::m_psm[dst_match->m_TEX0.PSM].bpp > 16)
			{
				dst->m_TEX0.TBW = dst_match->m_TEX0.TBW; // Be careful of shuffles of the depth as C16, but using a buffer width of 16 (Mercenaries).
			}
			else if (GSLocalMemory::m_psm[dst->m_TEX0.PSM].bpp == 32 && GSLocalMemory::m_psm[dst_match->m_TEX0.PSM].bpp == 16)
			{
				// If we're coming from a 16bit target to 32bit, one of the dimensions is smaller.
				if (half_width)
				{
					dst->m_valid.z /= 2;
				}
				else
				{
					dst->m_valid.w /= 2;
				}

				dst->UpdateValidity(dst->m_valid);
			}

			// m_32_bits_fmt gets set on a shuffle or if the format isn't 16bit.
			// In this case it needs to make sure it isn't part of a shuffle, where it needs to be interpreted as 32bits.
			const bool fmt_16_bits = (psm_s.bpp == 16 && GSLocalMemory::m_psm[dst_match->m_TEX0.PSM].bpp == 16 && !dst->m_32_bits_fmt);

			const u32 src_bpp = fmt_16_bits ? 16 : 32;

			u32 dst_bpp;

			if (draw_target_type == DepthStencil)
			{
				GL_CACHE("TC: Lookup Target(Depth) %dx%d, hit Color (0x%x, TBW %d, %s was %s)",
					rescaler.m_new_size.x, rescaler.m_new_size.y,
					bp, TEX0.TBW, GSUtil::GetPSMName(TEX0.PSM), GSUtil::GetPSMName(dst_match->m_TEX0.PSM));
				dst_bpp = fmt_16_bits ? 16 : psm_s.trbpp;
			}
			else
			{
				GL_CACHE("TC: Lookup Target(Color) %dx%d, hit Depth (0x%x, TBW %d, FBMSK %0x, %s was %s)",
					rescaler.m_new_size.x, rescaler.m_new_size.y, bp, TEX0.TBW, fbmask,
					GSUtil::GetPSMName(TEX0.PSM), GSUtil::GetPSMName(dst_match->m_TEX0.PSM));
				dst_bpp = fmt_16_bits ? 16 : 32;
			}

			if (!preserve_target)
			{
				GL_INS("TC: Not converting existing %s[%x] because it's fully overwritten.", to_string(!draw_target_type), dst->m_TEX0.TBP0);
			}
			else
			{
				// The old target's going to get invalidated (at least until we handle concurrent frame+depth at the same BP),
				// so just move the dirty rects across, unless the format is diffent, in which case we need to update it.
				if (dst->m_TEX0.PSM != dst_match->m_TEX0.PSM)
				{
					dst_match->Update();
				}

				dst->m_dirty = std::move(dst_match->m_dirty);
				dst_match->m_dirty = {};
				dst->m_alpha_max = dst_match->m_alpha_max;
				dst->m_alpha_min = dst_match->m_alpha_min;

				// Don't bother copying the old target in if the whole thing is dirty.
				if (dst->m_dirty.empty() || (~dst->m_dirty.GetDirtyChannels() & GSUtil::GetChannelMask(TEX0.PSM)) != 0 ||
					!dst->m_dirty.GetDirtyRect(0, TEX0, dst->GetUnscaledRect(), false).eq(dst->GetUnscaledRect()))
				{
					// If the old target was cleared, simply propagate that through.
					if (dst_match->m_texture->GetState() == GSTexture::State::Cleared)
					{
						if (draw_target_type == DepthStencil)
						{
							const u32 cc = dst_match->m_texture->GetClearColor();
							const float cd = ConvertColorToDepth(cc, src_bpp, dst_bpp);
							GL_INS("TC: Convert clear color[%08X] to depth[%f]", cc, cd);
							g_gs_device->ClearDepth(dst->m_texture, cd);
						}
						else
						{
							const float cd = dst_match->m_texture->GetClearDepth();
							const u32 cc = ConvertDepthToColor(cd, dst_bpp);
							GL_INS("TC: Convert clear depth[%f] to color[%08X]", cd, cc);
							g_gs_device->ClearRenderTarget(dst->m_texture, cc);
						}
					}
					else if (dst_match->m_texture->GetState() == GSTexture::State::Dirty)
					{
						dst_match->UnscaleRTAlpha();
						g_gs_device->StretchRectAuto(dst_match->m_texture, FullSrcRect, dst->m_texture,
							rescaler.m_dRect, Nearest, src_bpp, dst_bpp);
					}
				}

				// Now pull in any dirty areas in the new format.
				dst->Update();
			}
		}
	}

	if (dst)
	{
		dst->m_used |= used;
		dst->readbacks_since_draw = 0;

		pxAssert(dst->m_texture && dst->m_scale == rescaler.m_scale);
	}

	return dst;
}

GSTextureCache::Target* GSTextureCache::ProcessTargetAfterLookup(RescaleHelper& rescaler, Target* dst, GIFRegTEX0 TEX0, const GSVector2i& size,
	int type, bool used, u32 fbmask, bool is_frame, bool preload, bool preserve_rgb, bool preserve_alpha,
	const GSVector4i draw_rect, bool is_shuffle, bool possible_clear, bool preserve_scale,
	GSTextureCache::Source* src, GSTextureCache::Target* ds, int offset)
{
	pxAssert(dst);

	const GSLocalMemory::psm_t& psm_s = GSLocalMemory::m_psm[TEX0.PSM];
	const u32 bp = TEX0.TBP0;

#ifdef ENABLE_OGL_DEBUG
	if (type == DepthStencil)
	{
		GL_CACHE("TC: Lookup Target(Depth) %dx%d (0x%x, BW:%u, %s) hit (0x%x, BW:%d, %s)", size.x, size.y, bp,
			TEX0.TBW, GSUtil::GetPSMName(TEX0.PSM), dst->m_TEX0.TBP0, dst->m_TEX0.TBW, GSUtil::GetPSMName(dst->m_TEX0.PSM));
	}
	else
	{
		GL_CACHE("TC: Lookup %s(Color) %dx%d (0x%x, BW:%u, FBMSK %08x, %s) hit (0x%x, BW:%d, %s)",
			is_frame ? "Frame" : "Target", size.x, size.y, bp, TEX0.TBW, fbmask, GSUtil::GetPSMName(TEX0.PSM),
			dst->m_TEX0.TBP0, dst->m_TEX0.TBW, GSUtil::GetPSMName(dst->m_TEX0.PSM));
	}
#endif

	if (dst->m_scale != rescaler.m_scale && (!preserve_scale || (type == RenderTarget && (is_shuffle || !dst->m_downscaled || TEX0.TBW != dst->m_TEX0.TBW))))
	{
		rescaler.CalcRescale(dst);
		GSTexture* tex = g_gs_device->CreateCompatible(dst->m_texture, rescaler.m_new_scaled_size, rescaler.m_clear);
		if (!tex)
		{
			return nullptr;
		}

		if (rescaler.m_scale == 1.0f && type == RenderTarget)
		{
			// When using native HPO, the top-left column/row of pixels are often not drawn. Clamp these away to avoid sampling black,
			// causing bleeding into the edges of the downsampled texture.
			const u32 downsample_factor = static_cast<u32>(dst->GetScale());
			const int downsample_extent = static_cast<int>(downsample_factor);
			const GSVector2i clamp_min = (GSConfig.UserHacks_HalfPixelOffset != GSHalfPixelOffset::Native) ?
			                                 GSVector2i(0, 0) :
			                                 GSVector2i(downsample_extent, downsample_extent);

			const GSVector4 dRect = GSVector4(dst->GetUnscaledRect());

			g_gs_device->FilteredDownsampleTexture(dst->m_texture, tex, downsample_factor, clamp_min, dRect);
		}
		else
		{
			g_gs_device->StretchRectAuto(dst->m_texture, FullSrcRect, tex, rescaler.m_dRect,
				BilnIf(type == RenderTarget && !preserve_scale));
		}

		m_target_memory_usage = (m_target_memory_usage - dst->m_texture->GetMemUsage()) + tex->GetMemUsage();

		// If we're changing resolution scale, just toss the texture, it's not going to get reused.
		if ((!GSConfig.UserHacks_NativePaletteDraw && !dst->m_downscaled && rescaler.m_scale != 1.0f) ||
			(dst->m_scale != 1.0f && rescaler.m_scale != 1.0f))
		{
			delete dst->m_texture;
		}
		else
		{
			g_gs_device->Recycle(dst->m_texture);
		}

		dst->m_texture = tex;
		dst->m_scale = rescaler.m_scale;
		dst->m_unscaled_size = rescaler.m_new_size;
		dst->m_downscaled = rescaler.m_scale == 1.0f && g_gs_renderer->GetUpscaleMultiplier() > 1.0f;

		if (src && src->m_target && src->m_from_target == dst && src->m_shared_texture)
		{
			src->m_texture = dst->m_texture;
			src->m_scale = dst->m_scale;
		}
	}
	else if (dst->m_scale != rescaler.m_scale)
	{
		rescaler.m_scale = dst->m_scale;
	}

	// Game is changing from 32bit depth to 24bit, meaning any top values in the depth will no longer be valid, I hope no games rely on these values being maintained, else we're screwed.
	if (type == DepthStencil && dst->m_type == DepthStencil && GSLocalMemory::m_psm[dst->m_TEX0.PSM].trbpp == 32 && GSLocalMemory::m_psm[TEX0.PSM].trbpp == 24 && dst->m_alpha_max > 0)
	{
		rescaler.CalcRescale(dst);
		GSTexture* tex = g_gs_device->CreateCompatible(dst->m_texture, rescaler.m_new_scaled_size, false);
		if (!tex)
		{
			return nullptr;
		}
		g_gs_device->StretchRectAuto(dst->m_texture, FullSrcRect, tex, rescaler.m_dRect, Nearest, 32, 24);
		g_gs_device->Recycle(dst->m_texture);

		dst->m_texture = tex;
		dst->m_alpha_min = 0;
		dst->m_alpha_max = 0;
	}
	else if ((used || type == GSTextureCache::DepthStencil) && (std::abs(static_cast<s16>(GSLocalMemory::m_psm[dst->m_TEX0.PSM].bpp - GSLocalMemory::m_psm[TEX0.PSM].bpp)) == 16))
	{
		dst->Update(dst->m_alpha_max <= 128);

		const bool scale_down = GSLocalMemory::m_psm[dst->m_TEX0.PSM].bpp > GSLocalMemory::m_psm[TEX0.PSM].bpp;
		bool req_copy = true;
		rescaler.SetNewSize(dst->m_unscaled_size, dst->m_scale);
		rescaler.m_dRect = (GSVector4(dst->m_valid) * GSVector4(dst->m_scale)).ceil();
		const GSVector4 source_rect = GSVector4(
			static_cast<float>(dst->m_valid.x) / static_cast<float>(dst->m_unscaled_size.x),
			static_cast<float>(dst->m_valid.y) / static_cast<float>(dst->m_unscaled_size.y),
			static_cast<float>(dst->m_valid.z) / static_cast<float>(dst->m_unscaled_size.x),
			static_cast<float>(dst->m_valid.w) / static_cast<float>(dst->m_unscaled_size.y));
		if (!is_shuffle || GSLocalMemory::m_psm[dst->m_TEX0.PSM].bpp == 16)
		{
			if (scale_down)
			{
				dst->m_valid.y *= 2;
				dst->m_valid.w *= 2;
				rescaler.m_dRect.y *= 2;
				rescaler.m_dRect.w *= 2;

				if (rescaler.m_new_size.y < dst->m_valid.w)
				{
					rescaler.m_new_size.y = dst->m_valid.w;
					rescaler.SetNewSize(rescaler.m_new_size, dst->m_scale);
					// Using our resize texture only really works if we're scaling exactly.
					req_copy = source_rect.w != 1.0f;
				}
			}
			else
			{
				rescaler.m_dRect.y /= 2;
				rescaler.m_dRect.w /= 2;
				dst->m_valid.y /= 2;
				dst->m_valid.w /= 2;
				req_copy = true;
				/*new_size.y /= 2;
				new_scaled_size.y = new_size.y * dst->m_scale;*/
			}
		}
		if (!is_shuffle)
		{
			GL_INS("TC: Convert to 16bit: %dx%d: %dx%d @ %f -> %dx%d @ %f",
				dst->m_unscaled_size.x, dst->m_unscaled_size.y,
				dst->m_texture->GetWidth(), dst->m_texture->GetHeight(), dst->m_scale,
				rescaler.m_new_scaled_size.x, rescaler.m_new_scaled_size.y, rescaler.m_scale);

			if (src && src->m_from_target && src->m_from_target == dst)
			{
				src->m_texture = dst->m_texture;
				src->m_target_direct = false;
				src->m_shared_texture = false;

				if (!req_copy)
				{
					dst->ResizeTexture({
						.unscaled_size = rescaler.m_new_size,
						.require_new_rect = true,
						.new_rect = GSVector4i(rescaler.m_dRect),
						.old_texture_disposition = TargetOldTextureDisposition::Keep,
					});
				}
				else
				{
					GSTexture* tex = g_gs_device->CreateCompatible(dst->m_texture, rescaler.m_new_scaled_size, rescaler.m_clear);
					if (!tex)
					{
						return nullptr;
					}

					g_gs_device->StretchRectAuto(dst->m_texture, source_rect, tex, rescaler.m_dRect, Nearest);

					m_target_memory_usage = m_target_memory_usage + tex->GetMemUsage();

					// Don't kill the target here as it's being used for the source.
					dst->m_texture = tex;
					dst->m_unscaled_size = rescaler.m_new_size;
				}
			}
			else
			{
				if (!req_copy)
				{
					dst->ResizeTexture({
						.unscaled_size = rescaler.m_new_size,
						.require_new_rect = true,
						.new_rect = GSVector4i(rescaler.m_dRect),
					});
				}
				else
				{
					GSTexture* tex = g_gs_device->CreateCompatible(dst->m_texture, rescaler.m_new_scaled_size, rescaler.m_clear);
					if (!tex)
					{
						return nullptr;
					}

					g_gs_device->StretchRectAuto(dst->m_texture, source_rect, tex, rescaler.m_dRect, Nearest);

					m_target_memory_usage = (m_target_memory_usage - dst->m_texture->GetMemUsage()) + tex->GetMemUsage();

					g_gs_device->Recycle(dst->m_texture);

					dst->m_texture = tex;
					dst->m_unscaled_size = rescaler.m_new_size;
				}
			}
		}

		// New format or doing a shuffle to a 32bit target that used to be 16bit
		if ((!is_shuffle && (GSLocalMemory::m_psm[dst->m_TEX0.PSM].bpp != GSLocalMemory::m_psm[TEX0.PSM].bpp || GSLocalMemory::m_psm[dst->m_TEX0.PSM].depth != GSLocalMemory::m_psm[TEX0.PSM].depth)) ||
			(is_shuffle && GSLocalMemory::m_psm[dst->m_TEX0.PSM].bpp == 16))
		{
			if (GSLocalMemory::m_psm[dst->m_TEX0.PSM].depth != GSLocalMemory::m_psm[TEX0.PSM].depth || dst->m_TEX0.TBW != TEX0.TBW)
			{
				dst->m_32_bits_fmt = GSLocalMemory::m_psm[TEX0.PSM].bpp != 16;
			}

			if (!is_shuffle || (is_shuffle && GSLocalMemory::m_psm[dst->m_TEX0.PSM].bpp == 16))
			{
				dst->m_TEX0.PSM = TEX0.PSM;
				if (!GSConfig.UserHacks_TargetPageRearranging)
				{
					dst->m_TEX0.TBW = TEX0.TBW;
				}
			}
		}
		// LEGO Dome Racers does a copy to a target as 8bit in alpha only, this doesn't really work great for us, so let's make it 32bit with invalid RGB.
		else if (dst->m_TEX0.PSM == PSMT8H)
		{
			dst->m_TEX0.PSM = PSMCT32;
			dst->m_valid_rgb = false;
		}
	}

	// If our RGB was invalidated, we need to pull it from depth.
	// Terminator 3 will reuse our dst_matched target with the RGB masked, then later use the full ARGB area, so we need to update the depth.
	const bool preserve_target = preserve_rgb || preserve_alpha;
	const u32 mask = GSLocalMemory::m_psm[TEX0.PSM].fmsk;

	if ((preserve_target || !dst->m_valid.rintersect(draw_rect).eq(dst->m_valid)) &&
		!dst->m_valid_rgb && !FullRectDirty(dst, 0x7) &&
		(GSLocalMemory::m_psm[TEX0.PSM].trbpp < 24 || ((fbmask & 0x00FFFFFFu) != 0x00FFFFFFu)))
	{
		// Neo Contra clears 0x1400 with Z16S, then uses that address to upload C32 frames, this gets confused and makes a mess of it.
		// TODO: Look in to making sure bad format conversions don't happen.
		if (!is_frame)
		{
			GL_CACHE("TC: Attempt to repopulate RGB for %s[%x]", to_string(type), dst->m_TEX0.TBP0);
			for (Target* dst_match : m_dst[1 - type])
			{
				if (dst_match->m_TEX0.TBP0 != dst->m_TEX0.TBP0 || !dst_match->m_valid_rgb)
				{
					continue;
				}

				dst->m_TEX0.TBW = dst_match->m_TEX0.TBW;
				// Force the valid rect to the new size in case of shrinkage.
				dst->m_valid = dst_match->m_valid;
				dst->UpdateValidity(dst_match->m_valid);

				if (type == RenderTarget)
				{
					dst_match->m_valid_rgb = (fbmask & mask) == (mask & 0x00FFFFFFu);
					dst->m_was_dst_matched = true;
					if (!CopyRGBFromDepthToColor(dst, dst_match))
					{
						// Needed new texture and memory allocation failed.
						return nullptr;
					}
				}
				else
				{
					dst_match->m_valid_rgb &= (fbmask & mask) == (mask & 0x00FFFFFFu);
					dst->Update();

					if (!dst->ResizeTexture({.unscaled_size = dst_match->m_unscaled_size}))
					{
						// Needed new texture and memory allocation failed.
						return nullptr;
					}

					g_gs_device->StretchRectAuto(dst_match->m_texture, GSVector4(0, 0, 1, 1),
						dst->m_texture, GSVector4(dst->GetUnscaledRect()) * GSVector4(dst->GetScale()),
						Nearest, 32, GSLocalMemory::m_psm[dst->m_TEX0.PSM].trbpp);

					dst_match->m_valid_rgb = !used;
					dst_match->m_was_dst_matched = true;
					dst->m_valid_rgb = true;
					dst->m_32_bits_fmt = dst_match->m_32_bits_fmt;
				}
				break;
			}
		}

		if (!dst->m_valid_rgb && ((fbmask & 0x00FFFFFFu) & mask) != (mask & 0x00FFFFFFu))
		{
			GL_CACHE("TC: Cannot find RGB target for %s[%x], clearing.", to_string(type), dst->m_TEX0.TBP0);

			// We couldn't get RGB from any depth targets. So clear and preload.
			// Unfortunately, we still have an alpha channel to preserve, and we can't clear RGB...
			// So, create a new target, clear/preload it, and copy RGB in.
			GSTexture* tex = g_gs_device->CreateCompatible(dst->m_texture, true);
			if (!tex)
			{
				return nullptr;
			}

			std::swap(dst->m_texture, tex);
			PreloadTarget(TEX0, size, GSVector2i(dst->m_valid.z, dst->m_valid.w), is_frame, preload,
				preserve_target, draw_rect, dst, src);
			g_gs_device->StretchRectAutoMask(tex, GSVector4::cxpr(0.0f, 0.0f, 1.0f, 1.0f), dst->m_texture,
				GSVector4(dst->m_texture->GetRect()), false, false, false, true);
			g_gs_device->Recycle(tex);
			dst->m_valid_rgb = true;
		}
	}

	// Drop dirty rect if we're overwriting the whole target.
	if (!preserve_target && draw_rect.rintersect(dst->m_valid).eq(dst->m_valid))
	{
		// Preserve alpha if this is a 32-bit target being used as 24-bit.
		const bool dont_invalidate_alpha = (dst->HasValidAlpha() && (psm_s.fmt == GSLocalMemory::PSM_FMT_24 || (fbmask & 0xFF000000u) != 0));
		if (dont_invalidate_alpha)
		{
			GL_INS("TC: Preserving alpha on 24-bit/masked %s[%x] because it was previously valid.", to_string(type), dst->m_TEX0.TBP0);

			// We can still toss all dirty RGB writes though. Gotta save those uploads.
			if (!dst->m_dirty.empty())
			{
				GL_INS("TC: Clearing RGB dirty list for %s[%x] because we're overwriting the whole target.", to_string(type), dst->m_TEX0.TBP0);
				for (s32 i = static_cast<s32>(dst->m_dirty.size()) - 1; i >= 0; i--)
				{
					if (!dst->m_dirty[i].rgba.c.a)
					{
						dst->m_dirty.erase(dst->m_dirty.begin() + static_cast<GSDirtyRectList::difference_type>(i));
					}
				}
			}
		}
		else
		{
			if (!dst->m_dirty.empty() && bp == dst->m_TEX0.TBP0)
			{
				GL_INS("TC: Clearing dirty list for %s[%x] because we're overwriting the whole target.", to_string(type), dst->m_TEX0.TBP0);
				dst->m_dirty.clear();
			}

			// And invalidate the target, we're drawing over it so we don't care what's there.
			// We can't do this when upscaling, because of the vertex offset, the top/left rows often aren't drawn.
			GL_INS("TC: Invalidating%s target %s[%x] because it's completely overwritten.", to_string(type),
				(rescaler.m_scale > 1.0f && GSConfig.UserHacks_HalfPixelOffset >= GSHalfPixelOffset::Native) ? "[clearing] " : "", dst->m_TEX0.TBP0);
			if (rescaler.m_scale > 1.0f && GSConfig.UserHacks_HalfPixelOffset < GSHalfPixelOffset::Native)
			{
				if (dst->m_type == RenderTarget)
				{
					g_gs_device->ClearRenderTarget(dst->m_texture, 0);
				}
				else
				{
					g_gs_device->ClearDepth(dst->m_texture, 0.0f);
				}
			}
			else
			{
				g_gs_device->InvalidateRenderTarget(dst->m_texture);
			}
		}
	}

	return dst;
}

GSTextureCache::Target* GSTextureCache::CreateTarget(GIFRegTEX0 TEX0, const GSVector2i& size, const GSVector2i& valid_size, float scale, int type,
	bool used, u32 fbmask, bool is_frame, bool preload, bool preserve_target, const GSVector4i draw_rect, GSTextureCache::Source* src)
{
#ifdef ENABLE_OGL_DEBUG
	if (type == DepthStencil)
	{
		GL_CACHE("TC: Lookup Target(Depth) %dx%d, miss (0x%x, TBW %d, %s) draw %lld", size.x, size.y, TEX0.TBP0,
			TEX0.TBW, GSUtil::GetPSMName(TEX0.PSM), g_gs_renderer->s_n);
	}
	else
	{
		GL_CACHE("TC: Lookup %s(Color) %dx%d FBMSK %08x, miss (0x%x, TBW %d, %s) draw %lld", is_frame ? "Frame" : "Target",
			size.x, size.y, fbmask, TEX0.TBP0, TEX0.TBW, GSUtil::GetPSMName(TEX0.PSM), g_gs_renderer->s_n);
	}
#endif
	// Avoid making garbage targets (usually PCRTC).
	if (GSVector4i::loadh(size).rempty())
	{
		return nullptr;
	}

	const TargetCreateParams target_create_params{
		.texture_register = TEX0,
		.unscaled_size = size,
		.scale = scale,
		.target_type = type,
		.clear = true,
	};
	Target* dst = Target::Create(target_create_params);
	if (!dst) [[unlikely]]
	{
		return nullptr;
	}

	const bool was_clear = PreloadTarget(TEX0, size, valid_size, is_frame, preload, preserve_target, draw_rect, dst, src);

	dst->m_is_frame = is_frame;

	dst->m_used |= used;

	if (!is_frame)
	{
		// Not having this valid could make things explode, but I do enjoy watching the world burn (and this is actually more correct).
		const u32 mask = GSLocalMemory::m_psm[TEX0.PSM].fmsk;
		dst->m_valid_rgb |= GSLocalMemory::m_psm[TEX0.PSM].depth || ((fbmask & 0x00FFFFFFu) & mask) != (mask & 0x00FFFFFFu) || (dst->m_dirty.GetDirtyChannels() & 0x7u);

		// If there is an opposite target without valid RGB, we need to match them up
		const FastList<Target*>& rev_list = m_dst[1 - type];
		for (FastListIterator<Target*> j = rev_list.begin(); j != rev_list.end();)
		{
			Target* const rev_t = *j;
			if (rev_t->m_TEX0.TBP0 == dst->m_TEX0.TBP0 && GSLocalMemory::m_psm[rev_t->m_TEX0.PSM].bpp == GSLocalMemory::m_psm[dst->m_TEX0.PSM].bpp)
			{
				if (!rev_t->m_valid_rgb && dst->m_valid_rgb)
				{
					rev_t->m_was_dst_matched = true;
				}

				break;
			}
			++j;
		}

		const int bpp = GSLocalMemory::m_psm[TEX0.PSM].trbpp;

		// If the alpha is masked and preloaded, we need to say it's valid else textures might fail to use the whole texture if RGB is valid.
		if (((fbmask & 0xFF000000u) & mask) != (mask & 0xFF000000u) && bpp != 24)
		{
			dst->m_valid_alpha_high |= ((~(fbmask & mask) & 0xf0000000u) & mask) != 0u;
			dst->m_valid_alpha_low |= ((~(fbmask & mask) & 0x0f000000u) & mask) != 0u;

			if (bpp == 16)
			{
				dst->m_valid_alpha_low = dst->m_valid_alpha_high;
			}
		}
		else if ((dst->m_dirty.GetDirtyChannels() & 0x8u) && bpp != 24)
		{
			if (!preload || was_clear)
			{
				dst->m_valid_alpha_high = true;
				dst->m_valid_alpha_low = true;
			}
			else
			{
				std::vector<GSState::GSUploadQueue>::reverse_iterator iter;
				const u64 start_draw = GSState::s_n;
				const u32 tex_end = GSLocalMemory::GetUnwrappedEndBlockAddress(TEX0.TBP0, TEX0.TBW, TEX0.PSM, GSVector4i::loadh(size));
				for (iter = GSRendererHW::GetInstance()->m_draw_transfers.rbegin(); iter != GSRendererHW::GetInstance()->m_draw_transfers.rend();)
				{
					const u32 transfer_end = GSLocalMemory::GetUnwrappedEndBlockAddress(iter->blit.DBP, iter->blit.DBW, iter->blit.DPSM, iter->rect);
					// If the format, and location doesn't overlap
					if (TEX0.TBP0 == iter->blit.DBP && GSUtil::HasCompatibleBits(iter->blit.DPSM, TEX0.PSM) && (iter->blit.DBW == dst->m_TEX0.TBW || (transfer_end >= tex_end && (iter->blit.DBW * 64) == iter->rect.z)))
					{
						dst->m_valid_alpha_high |= iter->blit.DPSM != PSMT4HL;
						dst->m_valid_alpha_low |= iter->blit.DPSM != PSMT4HH;
						break;
					}

					if ((start_draw - iter->draw) > 100u)
					{
						break;
					}

					++iter;
				}
			}
		}
		if (was_clear)
		{
			GL_INS("TC: Clear dirty list on new target %x, because it was a zero clear", TEX0.TBP0);
			dst->m_dirty.clear();
		}
	}

	dst->readbacks_since_draw = 0;

	dst->m_last_draw = GSState::s_n;

	if (dst->m_dirty.empty() && GSLocalMemory::m_psm[TEX0.PSM].depth == 0 && (GSUtil::GetChannelMask(TEX0.PSM) & 0x8u))
	{
		dst->m_rt_alpha_scale = true;
	}
	else
	{
		dst->m_last_draw += 1; // If we preload and it needs to decorrect and we couldn't catch it early, we need to make sure it decorrects the data.
	}

	CombineAlignedInsideTargets(dst, src);

	pxAssert(dst && dst->m_texture && dst->m_scale == scale);
	return dst;
}

bool GSTextureCache::PreloadTarget(GIFRegTEX0 TEX0, const GSVector2i& size, const GSVector2i& valid_size, bool is_frame,
	bool preload, bool preserve_target, const GSVector4i draw_rect, Target* dst, GSTextureCache::Source* src)
{
	const GSLocalMemory::psm_t& psm_s = GSLocalMemory::m_psm[TEX0.PSM];
	const bool supported_fmt = !GSConfig.UserHacks_DisableDepthSupport || psm_s.depth == 0;
	std::optional<bool> hw_clear;
	const bool valid_draw_size = TEX0.TBW > 0 || (psm_s.pgs.x >= size.x && psm_s.pgs.y >= size.y);

	if (valid_draw_size && supported_fmt)
	{
		const GSVector4i newrect = GSVector4i::loadh(size);
		const u32 rect_end = GSLocalMemory::GetUnwrappedEndBlockAddress(TEX0.TBP0, TEX0.TBW, TEX0.PSM, newrect);

		RGBAMask rgba;
		rgba._u32 = GSUtil::GetChannelMask(TEX0.PSM);

		dst->UpdateValidity(GSVector4i::loadh(valid_size));

		if (!is_frame && !preload /* && !(src && src->m_TEX0.TBP0 == dst->m_TEX0.TBP0)*/)
		{
			if ((preserve_target || !draw_rect.eq(GSVector4i::loadh(valid_size))) && !GSRendererHW::GetInstance()->m_draw_transfers.empty())
			{
				std::vector<GSState::GSUploadQueue>& transfers = GSRendererHW::GetInstance()->m_draw_transfers;
				const u64 last_draw = transfers.back().draw;
				GSVector4i eerect = GSVector4i::zero();

				for (std::vector<GSState::GSUploadQueue>::reverse_iterator iter = transfers.rbegin(); iter != transfers.rend(); ++iter)
				{
					// Would be nice to make this 100, but B-Boy seems to rely on data uploaded ~200 draws ago. Making it bigger for now to be safe.
					if (last_draw - iter->draw > 500)
					{
						break;
					}

					const u32 transfer_end = GSLocalMemory::GetUnwrappedEndBlockAddress(iter->blit.DBP, iter->blit.DBW, iter->blit.DPSM, iter->rect);
					const u32 transfer_start = GSLocalMemory::GetStartBlockAddress(iter->blit.DBP, iter->blit.DBW, iter->blit.DPSM, iter->rect);
					// If the format, and location doesn't overlap
					if (transfer_end >= TEX0.TBP0 && transfer_start <= rect_end && GSUtil::HasCompatibleBits(iter->blit.DPSM, TEX0.PSM))
					{
						GSVector4i targetr = {};
						const bool can_translate = CanTranslate(iter->blit.DBP, iter->blit.DBW, iter->blit.DPSM, iter->rect, TEX0.TBP0, TEX0.PSM, TEX0.TBW);
						const bool swizzle_match = GSLocalMemory::m_psm[iter->blit.DPSM].depth == GSLocalMemory::m_psm[TEX0.PSM].depth;
						if (can_translate)
						{
							if (swizzle_match)
							{
								targetr = TranslateAlignedRectByPage(dst, iter->blit.DBP, iter->blit.DPSM, iter->blit.DBW, iter->rect, true);
							}
							else
							{
								// If it's not page aligned, grab the whole pages it covers, to be safe.
								GSVector4i new_rect = iter->rect;
								const GSVector2i page_size = GSLocalMemory::m_psm[iter->blit.DPSM].pgs;

								if (GSLocalMemory::m_psm[iter->blit.DPSM].bpp != GSLocalMemory::m_psm[TEX0.PSM].bpp)
								{
									const GSVector2i dst_page_size = GSLocalMemory::m_psm[iter->blit.DPSM].pgs;
									new_rect = GSVector4i(new_rect.x / page_size.x, new_rect.y / page_size.y, (new_rect.z + (page_size.x - 1)) / page_size.x, (new_rect.w + (page_size.y - 1)) / page_size.y);
									new_rect = GSVector4i(new_rect.x * dst_page_size.x, new_rect.y * dst_page_size.y, new_rect.z * dst_page_size.x, new_rect.w * dst_page_size.y);
								}
								else
								{
									new_rect = new_rect.ralign<Align_Outside>(page_size);
								}
								targetr = TranslateAlignedRectByPage(dst, Common::AlignDown(static_cast<u32>(iter->blit.DBP), GS_BLOCKS_PER_PAGE), iter->blit.DPSM, iter->blit.DBW, new_rect, true);
							}
						}
						else
						{
							GSTextureCache::SurfaceOffsetKey sok;
							sok.elems[0].bp = iter->blit.DBP;
							sok.elems[0].bw = iter->blit.DBW;
							sok.elems[0].psm = iter->blit.DPSM;
							sok.elems[0].rect = iter->rect;
							sok.elems[1].bp = TEX0.TBP0;
							sok.elems[1].bw = TEX0.TBW;
							sok.elems[1].psm = TEX0.PSM;
							sok.elems[1].rect = newrect;

							// Calculate the rect offset if the BP doesn't match.
							targetr = (iter->blit.DBP == TEX0.TBP0) ? iter->rect : ComputeSurfaceOffset(sok).b2a_offset;
						}

						if (eerect.rempty())
						{
							eerect = targetr;
						}
						else
						{
							eerect = eerect.runion(targetr);
						}

						const bool transfer_is_clear = iter->transfer_type == GSRendererHW::GetInstance()->EEGS_TransferType::Clear;
						// Later writes might be partial over a previously cleared area. We want to upload in these cases.
						hw_clear = hw_clear.has_value() ? (hw_clear.value() && transfer_is_clear) : transfer_is_clear;

						// When the write covers the entire target, don't bother checking any earlier writes.
						if (iter->blit.DBP <= TEX0.TBP0 && transfer_end >= rect_end)
						{
							// If it was an exact upload then we can assume this the target size.
							if (iter->blit.DBP == TEX0.TBP0 && iter->blit.DBW == TEX0.TBW && iter->blit.DPSM == TEX0.PSM)
							{
								dst->UpdateValidity(iter->rect);
							}

							// Some games clear RT and Z at the same time, only erase if it's specifically this target.
							if (iter->blit.DBP == TEX0.TBP0 && transfer_end == rect_end)
							{
								transfers.erase(iter.base() - 1);
							}

							break;
						}

						if (eerect.rintersect(newrect).eq(newrect))
						{
							break;
						}
					}
				}

				// It's possible some games (like Valkyrie Profile 2) will dirty an area outside of the valid area, which we don't care about.
				eerect = eerect.rintersect(newrect);

				if (!eerect.rempty())
				{
					const GSVector4i save_rect = preserve_target ? newrect : eerect;

					GL_INS("TC: Preloading the RT DATA from updated GS Memory");

					AddDirtyRectTarget(dst, save_rect, TEX0.PSM, TEX0.TBW, rgba, GSLocalMemory::m_psm[TEX0.PSM].trbpp >= 16);
				}
			}
		}
		else
		{
			if (!GSRendererHW::GetInstance()->m_draw_transfers.empty())
			{
				std::vector<GSState::GSUploadQueue>& transfers = GSRendererHW::GetInstance()->m_draw_transfers;

				for (std::vector<GSState::GSUploadQueue>::reverse_iterator iter = transfers.rbegin(); iter != transfers.rend(); ++iter)
				{
					if (iter->draw < (GSState::s_n - 1))
					{
						break;
					}

					if (iter->transfer_type == GSRendererHW::GetInstance()->EEGS_TransferType::Clear && iter->blit.DBP == TEX0.TBP0 && iter->blit.DBW == TEX0.TBW)
					{
						hw_clear = true;
						transfers.erase(std::next(iter).base());
						break;
					}
				}
			}
			GL_INS("TC: Preloading the RT DATA");

			// Don't set valid here, because we have no guarantee this is the data we want.
			AddDirtyRectTarget(dst, newrect, TEX0.PSM, TEX0.TBW, rgba, GSLocalMemory::m_psm[TEX0.PSM].trbpp >= 16);
		}
	}

	const GSVector4i dst_valid = dst->m_valid.rempty() ? GSVector4i::loadh(valid_size) : dst->m_valid;
	u32 dst_end_block = GSLocalMemory::GetEndBlockAddress(dst->m_TEX0.TBP0, dst->m_TEX0.TBW, dst->m_TEX0.PSM, dst_valid);
	if (dst_end_block < dst->m_TEX0.TBP0)
	{
		dst_end_block += GS_MAX_BLOCKS;
	}

	// Check all old targets to determine if we can load from them.
	// May remove old targets than can be incorporated into the new one.
	if (psm_s.depth == 0)
	{
		// New target is a color format.
		for (int type = 0; type < 2; type++)
		{
			FastList<Target*>& list = m_dst[type];
			for (FastListIterator<Target*> i = list.begin(); i != list.end();)
			{
				const FastListIterator<Target*> j = i;
				Target* old_dst = *j;

				// Don't modify the target we're preloading here.
				if (dst == old_dst)
				{
					i++;
					continue;
				}

				// Make sure there's sufficient compatibility/overlap between the old target and the new target
				// to warrant loading from the old target.
				const u32 old_buffer_width = std::max(1U, old_dst->m_TEX0.TBW);

				if (old_dst->m_TEX0.PSM != dst->m_TEX0.PSM ||
					!old_dst->Overlaps(dst->m_TEX0.TBP0, dst->m_TEX0.TBW, dst->m_TEX0.PSM, dst_valid))
				{
					if (old_dst->m_TEX0.TBP0 == dst->m_TEX0.TBP0 && dst_end_block >= old_dst->m_end_block && (!src || !src->m_target || src->m_from_target != old_dst))
					{
						InvalidateSourcesFromTarget(old_dst);
						i = list.erase(j);
						delete old_dst;
						continue;
					}

					if (old_dst->Overlaps(dst->m_TEX0.TBP0, dst->m_TEX0.TBW, dst->m_TEX0.PSM, dst_valid))
					{
						const GSLocalMemory::psm_t& psm_o = GSLocalMemory::m_psm[old_dst->m_TEX0.PSM];
						if (dst->m_TEX0.TBP0 > old_dst->m_TEX0.TBP0)
						{
							const int block_diff = dst->m_TEX0.TBP0 - old_dst->m_TEX0.TBP0;
							const u32 old_pages_wide = old_buffer_width * 64 / psm_o.pgs.x;
							const int blocks_per_row = static_cast<int>(GS_BLOCKS_PER_PAGE * old_pages_wide);
							if ((block_diff % blocks_per_row) == 0) // Check for left alignment.
							{
								const int new_height = (block_diff / blocks_per_row) * psm_o.pgs.y;
								old_dst->m_valid = old_dst->m_valid.rintersect(GSVector4i(old_dst->m_valid.x, old_dst->m_valid.y, old_dst->m_valid.z, new_height));
								old_dst->ResizeValidity(old_dst->m_valid);
							}
						}
						else // new target is behind the old one, so need to move the start of the old one to the end block of the new.
						{
							const int block_diff = static_cast<int>(dst_end_block) - static_cast<int>(old_dst->m_TEX0.TBP0);
							const u32 old_pages_wide = old_buffer_width * 64 / psm_o.pgs.x;
							const int blocks_per_row = static_cast<int>(GS_BLOCKS_PER_PAGE * old_pages_wide);

							if ((block_diff % blocks_per_row) == 0) // Check for left alignment.
							{
								const int change_height = (block_diff / blocks_per_row) * psm_o.pgs.y;
								old_dst->m_valid = old_dst->m_valid.rintersect(GSVector4i(old_dst->m_valid.x, old_dst->m_valid.y, old_dst->m_valid.z, old_dst->m_valid.w - change_height));
								old_dst->m_TEX0.TBP0 += block_diff;

								const int scaled_width = static_cast<int>(static_cast<float>(old_dst->m_unscaled_size.x) * old_dst->m_scale);
								const int scaled_height = static_cast<int>(static_cast<float>(old_dst->m_unscaled_size.y) * old_dst->m_scale);
								const GSVector2i new_scaled_size = GSVector2i(scaled_width, scaled_height);
								if (GSTexture* tex = g_gs_device->CreateCompatible(dst->m_texture, new_scaled_size, true))
								{
									const int height_offset = static_cast<int>(static_cast<float>(change_height) * old_dst->m_scale);
									const int copy_width = static_cast<int>(static_cast<float>(old_dst->GetUnscaledWidth()) * old_dst->m_scale);
									const int copy_height = static_cast<int>(static_cast<float>(old_dst->GetUnscaledHeight()) * old_dst->m_scale);
									g_gs_device->CopyRect(old_dst->m_texture, tex, GSVector4i(0, height_offset, copy_width, copy_height), 0, 0);

									g_gs_device->Recycle(old_dst->m_texture);
									old_dst->m_texture = tex;
								}
							}
						}
					}
					i++;
					continue;
				}

				const u32 old_start_block = static_cast<u32>(old_dst->m_TEX0.TBP0);
				const u32 new_start_block = static_cast<u32>(dst->m_TEX0.TBP0);
				const u32 block_distance = (old_start_block >= new_start_block) ? (old_start_block - new_start_block) : (new_start_block - old_start_block);
				const u32 page_diff = block_distance / GS_BLOCKS_PER_PAGE;
				const u32 new_buffer_width = std::max(1U, dst->m_TEX0.TBW);

				// Handle cases where the buffer widths don't match.
				if (new_buffer_width != old_buffer_width)
				{
					i++;

					// Probably best we don't poke the beast if it's being used as the current source.
					if (src && src->m_target_direct && src->m_from_target == old_dst)
					{
						continue;
					}

					// Check if the new target points to the left edge of the old target and try to resize the old target.
					if (dst->m_TEX0.TBP0 > old_dst->m_TEX0.TBP0 && dst_end_block >= old_dst->UnwrappedEndBlock())
					{
						const int block_diff = dst->m_TEX0.TBP0 - old_dst->m_TEX0.TBP0;
						const u32 old_pages_wide = old_buffer_width * 64 / psm_s.pgs.x;
						const int blocks_per_row = static_cast<int>(GS_BLOCKS_PER_PAGE * old_pages_wide);
						if ((block_diff % blocks_per_row) == 0) // Check for left alignment.
						{
							const int new_height = (block_diff / blocks_per_row) * psm_s.pgs.y;
							old_dst->m_valid = old_dst->m_valid.rintersect(GSVector4i(0, 0, old_dst->GetUnscaledWidth(), new_height));
							if (old_dst->m_valid.rempty())
							{
								InvalidateSourcesFromTarget(old_dst);
								i = list.erase(j);
								delete old_dst;
							}
						}
						continue;
					}

					// Check if this got messed with at some point, if it did just nuke it.
					if (!preserve_target && old_dst->m_age > 0)
					{
						InvalidateSourcesFromTarget(old_dst);
						i = list.erase(j);
						delete old_dst;
					}

					continue;
				}

				// Old and new buffer widths are identical at this point.
				// Determine whether we can merge the two targets in some way or discard the old target.

				// If the two targets are misaligned, it's likely a relocation, so we can just kill the old target.
				// Kill targets that are overlapping new targets, but ignore the copy if the old target is dirty because we favour GS memory.
				const u32 horizontal_page_offset_start = page_diff % new_buffer_width;
				const u32 horizontal_page_offset_end = horizontal_page_offset_start + (draw_rect.width() / psm_s.pgs.x);
				if (horizontal_page_offset_start > 0 && horizontal_page_offset_end > new_buffer_width && !old_dst->m_dirty.empty())
				{
					InvalidateSourcesFromTarget(old_dst);
					i = list.erase(j);
					delete old_dst;

					continue;
				}

				// Could be overwriting a double buffer, so if it's the second half of it, just reduce the size down to half.
				// Don't split/resize buffer when TBW is 0, textures wrap within a single page.
				const u32 old_midpoint_start_block = static_cast<u32>(old_dst->m_TEX0.TBP0);
				const u32 old_block_span = (old_dst->UnwrappedEndBlock() + 1u) - old_midpoint_start_block;
				const u32 old_midpoint = (old_block_span / 2u) + old_midpoint_start_block;
				if (dst->m_TEX0.TBP0 == old_midpoint && dst->m_TEX0.TBW == old_dst->m_TEX0.TBW && dst->m_TEX0.TBW != 0)
				{
					GSVector4i new_valid = old_dst->m_valid;
					new_valid.w /= 2;
					if (preserve_target && old_dst->m_scale == dst->m_scale && dst->m_type == old_dst->m_type && !new_valid.rcontains(old_dst->m_drawn_since_read))
					{
						// Clamp the copy inside the source and destination.
						const GSVector4i copy_rect = GSVector4i(GSVector4((new_valid + GSVector4i(0, new_valid.w).xyxy()).rintersect(old_dst->m_drawn_since_read).rintersect(GSVector4i(0, 0, dst->m_unscaled_size.x, new_valid.w + dst->m_unscaled_size.y))) * dst->m_scale);
						// Copy over the double buffer data, in case we need it.
						// Clear the dirty first
						bool copy_target = true;

						if (!old_dst->m_dirty.empty())
						{
							const GSVector4i old_dirty = old_dst->m_dirty.GetTotalRect(old_dst->m_TEX0, old_dst->m_unscaled_size);
							if (copy_rect.rintersect(old_dirty).eq(copy_rect))
							{
								copy_target = false;
								// This might do nothing, but no point in copying from the target if this area is completel dirty.
								RGBAMask rgba;
								rgba._u32 = GSUtil::GetChannelMask(dst->m_TEX0.PSM);
								AddDirtyRectTarget(dst, copy_rect - GSVector4i(0, new_valid.w).xyxy(), dst->m_TEX0.PSM, dst->m_TEX0.TBW, rgba, GSLocalMemory::m_psm[dst->m_TEX0.PSM].trbpp >= 16);
							}
						}

						if (copy_target)
						{
							// Copy over the double buffer data, in case we need it.
							// Clear the dirty first
							old_dst->Update();

							if (dst->m_valid.rintersect(copy_rect - GSVector4i(0, new_valid.w).xyxy()).eq(dst->m_valid))
							{
								dst->m_dirty.clear();
							}
							else
							{
								dst->Update();
							}

							dst->m_valid_rgb = old_dst->m_valid_rgb;
							dst->m_valid_alpha_low = old_dst->m_valid_alpha_low;
							dst->m_valid_alpha_high = old_dst->m_valid_alpha_high;
							dst->m_alpha_max = old_dst->m_alpha_max;
							dst->m_alpha_min = old_dst->m_alpha_min;
							dst->m_rt_alpha_scale = old_dst->m_rt_alpha_scale;

							g_gs_device->CopyRect(old_dst->m_texture, dst->m_texture, copy_rect, 0, 0);
						}
					}
					GL_INS("TC: RT resize buffer for FBP 0x%x, %dx%d => %d,%d", old_dst->m_TEX0.TBP0, old_dst->m_valid.width(), old_dst->m_valid.height(), new_valid.width(), new_valid.height());
					old_dst->ResizeValidity(new_valid);
					return hw_clear.value_or(false);
				}

				// The new texture is behind it but engulfs the whole thing, shrink the new target so it grows in the HW Draw resize.
				if (dst->m_TEX0.TBP0 < old_dst->m_TEX0.TBP0 && dst_end_block > old_dst->m_TEX0.TBP0)
				{
					const u32 engulfed_old_start_block = static_cast<u32>(old_dst->m_TEX0.TBP0);
					const u32 engulfed_old_block_span = (old_dst->UnwrappedEndBlock() + 1u) - engulfed_old_start_block;
					const u32 old_pages = engulfed_old_block_span / GS_BLOCKS_PER_PAGE;
					const u32 overlapping_block_span = dst_end_block - engulfed_old_start_block;
					const u32 overlapping_pages = std::min(old_pages, overlapping_block_span / GS_BLOCKS_PER_PAGE);
					const u32 overlapping_page_rows = (overlapping_pages + (new_buffer_width - 1u)) / new_buffer_width;
					const int overlapping_pages_height = static_cast<int>(overlapping_page_rows * static_cast<u32>(GSLocalMemory::m_psm[old_dst->m_TEX0.PSM].pgs.y));

					if (overlapping_pages_height == 0 || (overlapping_pages % new_buffer_width))
					{
						// No overlap top copy or the widths don't match.
						i++;
						continue;
					}

					const int dst_offset_height = static_cast<int>((page_diff / new_buffer_width) * static_cast<u32>(GSLocalMemory::m_psm[old_dst->m_TEX0.PSM].pgs.y));
					const int texture_height = (dst->m_TEX0.TBW == old_dst->m_TEX0.TBW) ? (dst_offset_height + old_dst->m_valid.w) : (dst_offset_height + overlapping_pages_height);

					if (texture_height > dst->m_unscaled_size.y &&
						!dst->ResizeTexture({.unscaled_size = GSVector2i(dst->m_unscaled_size.x, texture_height)}))
					{
						// Resize failed, probably ran out of VRAM, better luck next time. Fall back to CPU.
						DevCon.Warning("Failed to resize target on preload? Draw %lld", GSState::s_n);
						i++;
						continue;
					}

					const int dst_offset_width = static_cast<int>((page_diff % new_buffer_width) * static_cast<u32>(GSLocalMemory::m_psm[old_dst->m_TEX0.PSM].pgs.x));
					const int dst_offset_scaled_width = static_cast<int>(static_cast<float>(dst_offset_width) * dst->m_scale);
					const int dst_offset_scaled_height = static_cast<int>(static_cast<float>(dst_offset_height) * dst->m_scale);
					const GSVector4i dst_rect_scale = GSVector4i(old_dst->m_valid.x, dst_offset_height, old_dst->m_valid.z, texture_height);

					if (((!hw_clear && (preserve_target || preload)) || dst_rect_scale.rintersect(draw_rect).rempty()) && dst->GetScale() == old_dst->GetScale())
					{
						int copy_width = ((old_dst->m_texture->GetWidth()) > (dst->m_texture->GetWidth()) ? (dst->m_texture->GetWidth()) : old_dst->m_texture->GetWidth()) - dst_offset_scaled_width;
						int copy_height = static_cast<int>(static_cast<float>(texture_height - dst_offset_height) * old_dst->m_scale);

						GL_INS("TC: RT double buffer copy from FBP 0x%x, %dx%d => %d,%d", old_dst->m_TEX0.TBP0, copy_width, copy_height, 0, dst_offset_scaled_height);

						// Clear the dirty first
						old_dst->Update();
						dst->Update();

						dst->m_valid_rgb |= old_dst->m_valid_rgb;
						dst->m_valid_alpha_low |= old_dst->m_valid_alpha_low;
						dst->m_valid_alpha_high |= old_dst->m_valid_alpha_high;

						// Clamp it if it gets too small, shouldn't happen but stranger things have happened.
						if (copy_width < 0)
						{
							copy_width = 0;
						}

						// Invalidate has been moved to after DrawPrims(), because we might kill the current sources' backing.
						if (!old_dst->m_valid_rgb || !(old_dst->m_valid_alpha_high || old_dst->m_valid_alpha_low) || old_dst->m_scale != dst->m_scale)
						{
							const GSVector4 src_rect = GSVector4(0, 0, copy_width, copy_height) / (GSVector4(old_dst->m_texture->GetSize()).xyxy());
							const GSVector4 dst_rect = GSVector4(dst_offset_scaled_width, dst_offset_scaled_height, dst_offset_scaled_width + copy_width, dst_offset_scaled_height + copy_height);
							g_gs_device->StretchRectAutoMask(old_dst->m_texture, src_rect, dst->m_texture, dst_rect, old_dst->m_valid_rgb, old_dst->m_valid_rgb, old_dst->m_valid_rgb, old_dst->m_valid_alpha_high || old_dst->m_valid_alpha_low);
						}
						else
						{
							const float destination_scaled_width = static_cast<float>(dst->m_unscaled_size.x) * dst->m_scale;
							const float destination_scaled_height = static_cast<float>(dst->m_unscaled_size.y) * dst->m_scale;
							const float copy_end_x = static_cast<float>(copy_width + dst_offset_scaled_width);
							const float copy_end_y = static_cast<float>(copy_height + dst_offset_scaled_height);
							if (copy_end_x > destination_scaled_width || copy_end_y > destination_scaled_height)
							{
								copy_width = std::min(copy_width, static_cast<int>(destination_scaled_width - static_cast<float>(dst_offset_scaled_width)));
								copy_height = std::min(copy_height, static_cast<int>(destination_scaled_height - static_cast<float>(dst_offset_scaled_height)));
							}

							g_gs_device->CopyRect(old_dst->m_texture, dst->m_texture, GSVector4i(0, 0, copy_width, copy_height), dst_offset_scaled_width, dst_offset_scaled_height);
						}
					}

					// src is using this target, so point it at the new copy.
					if (src && src->m_target && src->m_from_target == old_dst)
					{
						src->m_from_target = dst;
						src->m_texture = dst->m_texture;
						src->m_region.SetY(src->m_region.GetMinY() + dst_offset_height, src->m_region.GetMaxY() + dst_offset_height);
						src->m_region.SetX(src->m_region.GetMinX() + dst_offset_width, src->m_region.GetMaxX() + dst_offset_width);
					}

					InvalidateSourcesFromTarget(old_dst);
					i = list.erase(j);
					delete old_dst;
					continue;
				}

				// No cases matched.
				i++;
			}
		}
	}
	else
	{
		// Handle new target being a depth format.
		for (int type = 0; type < 2; type++)
		{
			FastList<Target*>& list = m_dst[type];
			for (FastListIterator<Target*> i = list.begin(); i != list.end();)
			{
				const FastListIterator<Target*> j = i;
				Target* old_dst = *j;
				if (old_dst != dst && old_dst->Overlaps(dst->m_TEX0.TBP0, dst->m_TEX0.TBW, dst->m_TEX0.PSM, dst_valid) && GSUtil::HasSharedBits(dst->m_TEX0.PSM, old_dst->m_TEX0.PSM))
				{
					const u32 old_buffer_width = std::max(static_cast<u32>(old_dst->m_TEX0.TBW), 1u);
					const bool target_starts_after_old = dst->m_TEX0.TBP0 > old_dst->m_TEX0.TBP0;
					const u32 forward_block_offset = target_starts_after_old ?
					                                     (static_cast<u32>(dst->m_TEX0.TBP0) - static_cast<u32>(old_dst->m_TEX0.TBP0)) :
					                                     0u;
					const u32 forward_page_offset = forward_block_offset / GS_BLOCKS_PER_PAGE;
					const u32 destination_page_width = static_cast<u32>(dst_valid.z / 64);
					const bool target_starts_before_old = dst->m_TEX0.TBP0 < old_dst->m_TEX0.TBP0;
					const u32 reverse_block_offset = target_starts_before_old ?
					                                     (static_cast<u32>(old_dst->m_TEX0.TBP0) - static_cast<u32>(dst->m_TEX0.TBP0)) :
					                                     0u;
					const u32 reverse_page_offset = reverse_block_offset / GS_BLOCKS_PER_PAGE;

					if (target_starts_after_old && dst->m_TEX0.TBW == old_dst->m_TEX0.TBW &&
						((forward_page_offset % old_buffer_width) + destination_page_width) <= static_cast<u32>(dst->m_TEX0.TBW))
					{
						// Probably a render target which was previously a Z.
						if (GSConfig.UserHacks_TextureInsideRt >= GSTextureInRtMode::InsideTargets && old_dst->Inside(dst->m_TEX0.TBP0, dst->m_TEX0.TBW, dst->m_TEX0.PSM, dst->m_valid) &&
							GSLocalMemory::m_psm[old_dst->m_TEX0.PSM].bpp == GSLocalMemory::m_psm[dst->m_TEX0.PSM].bpp)
						{
							dst->m_TEX0.TBP0 = old_dst->m_TEX0.TBP0;
							dst->m_valid = old_dst->m_valid;
							dst->m_drawn_since_read = old_dst->m_drawn_since_read;
							dst->m_end_block = old_dst->m_end_block;
							dst->m_valid_rgb = true;
							old_dst->m_valid_rgb = false;
							old_dst->m_was_dst_matched = true;

							dst->ResizeTexture({.unscaled_size = old_dst->m_unscaled_size});

							const u32 dst_bpp = GSLocalMemory::m_psm[dst->m_TEX0.PSM].trbpp;
							const u32 src_bpp = (dst_bpp == 16) ? 16 : 32;
							g_gs_device->StretchRectAuto(old_dst->m_texture, GSVector4(0, 0, 1, 1),
								dst->m_texture, GSVector4(old_dst->GetUnscaledRect()) * GSVector4(dst->GetScale()), Nearest, src_bpp, dst_bpp);

							break;
						}
						else
						{
							const u32 row_offset = forward_page_offset / old_buffer_width;
							const u32 height_adjust_pixels = row_offset * static_cast<u32>(GSLocalMemory::m_psm[old_dst->m_TEX0.PSM].pgs.y);
							const int height_adjust = static_cast<int>(height_adjust_pixels);

							old_dst->m_valid.w = std::min(height_adjust, old_dst->m_valid.w);
							old_dst->ResizeValidity(old_dst->m_valid);
						}
					}
					else if (target_starts_before_old && (reverse_page_offset % old_buffer_width) == 0u)
					{
						if (GSUtil::GetChannelMask(dst->m_TEX0.PSM) == 0x7 && (old_dst->m_valid_alpha_high || old_dst->m_valid_alpha_low))
						{
							if (GSLocalMemory::m_psm[dst->m_TEX0.PSM].depth == GSLocalMemory::m_psm[old_dst->m_TEX0.PSM].depth)
							{
								old_dst->m_valid_rgb = false;
							}

							i++;
							continue;
						}

						const u32 rounded_destination_end_block = dst_end_block + (GS_BLOCKS_PER_PAGE - 1u);
						const u32 covered_block_count = rounded_destination_end_block - static_cast<u32>(old_dst->m_TEX0.TBP0);
						const u32 covered_page_count = covered_block_count / GS_BLOCKS_PER_PAGE;
						const u32 covered_row_count = covered_page_count / old_buffer_width;
						const u32 height_adjust_pixels = covered_row_count * static_cast<u32>(GSLocalMemory::m_psm[old_dst->m_TEX0.PSM].pgs.y);
						const int height_adjust = static_cast<int>(height_adjust_pixels);

						// If it's only a partial overlap, we don't want to change the TBP, it needs to be on a page boundary, we can just lump it.
						const int destination_page_height = GSLocalMemory::m_psm[dst->m_TEX0.PSM].pgs.y;
						const int rounded_valid_bottom = Common::AlignDown(dst_valid.w, destination_page_height);
						const GSVector4i dst_valid_rounded = GSVector4i(dst_valid.x, dst_valid.y, dst_valid.z, rounded_valid_bottom);
						const u32 dst_end_block_rounded = GSLocalMemory::GetEndBlockAddress(dst->m_TEX0.TBP0, dst->m_TEX0.TBW, dst->m_TEX0.PSM, dst_valid_rounded) + 1;
						bool delete_target = (static_cast<int>(dst_end_block_rounded - old_dst->m_TEX0.TBP0) / 16) >= 1;

						if (height_adjust < old_dst->m_unscaled_size.y && delete_target)
						{
							old_dst->m_TEX0.TBP0 = GSLocalMemory::GetStartBlockAddress(old_dst->m_TEX0.TBP0, old_dst->m_TEX0.TBW, old_dst->m_TEX0.PSM, GSVector4i(0, height_adjust, old_dst->m_valid.z, old_dst->m_valid.w));
							old_dst->m_valid.w -= height_adjust;
							old_dst->ResizeValidity(old_dst->m_valid);

							if (!old_dst->m_valid.rempty())
							{
								delete_target = false;
								if (GSTexture* tex = g_gs_device->CreateCompatible(old_dst->m_texture, true))
								{
									const int scaled_height_adjust = static_cast<int>(static_cast<float>(height_adjust) * old_dst->m_scale);
									g_gs_device->CopyRect(old_dst->m_texture, tex, GSVector4i(0, scaled_height_adjust, old_dst->m_texture->GetWidth(), old_dst->m_texture->GetHeight()), 0, 0);
									if (src && src->m_target && src->m_from_target == old_dst)
									{
										src->m_from_target = old_dst;
										src->m_texture = old_dst->m_texture;
										src->m_target_direct = false;
										src->m_shared_texture = false;
									}
									else
									{
										g_gs_device->Recycle(old_dst->m_texture);
									}
									old_dst->m_texture = tex;
								}
							}
						}

						if (delete_target)
						{
							if (src && src->m_target && src->m_from_target == old_dst)
							{
								src->m_from_target = nullptr;
								src->m_texture = old_dst->m_texture;
								src->m_target_direct = false;
								src->m_shared_texture = false;

								old_dst->m_texture = nullptr;
								i = list.erase(j);
								delete old_dst;
							}
							else
							{
								InvalidateSourcesFromTarget(old_dst);
								i = list.erase(j);
								delete old_dst;
							}

							continue;
						}
					}
				}
				i++;
			}
		}
	}

	return hw_clear.value_or(false);
}

GSTextureCache::Target* GSTextureCache::LookupDisplayTarget(GIFRegTEX0 TEX0, const GSVector2i& size, float scale, bool is_feedback)
{
	const u32 bp = TEX0.TBP0;

	Target* dst = nullptr;
	FastList<Target*>* const list = &m_dst[RenderTarget];

	// Let's try to find a perfect frame that contains valid data
	for (FastListIterator<Target*> i = list->begin(); i != list->end(); ++i)
	{
		Target* t = *i;

		// Only checks that the texure starts at the requested bp, size isn't considered.
		if (bp == t->m_TEX0.TBP0 && t->m_end_block >= bp)
		{
			if (TEX0.TBW != t->m_TEX0.TBW && t->m_TEX0.TBW > 1 && t->m_age > 0)
			{
				// If frame is old and dirty, probably modified by the EE, so kill the wrong dimension version.
				if (!t->m_dirty.empty())
				{
					const GSVector4i dirty_rect = t->m_dirty.GetTotalRect(t->m_TEX0, t->m_unscaled_size);
					// It's dirty with the data we want at the right width, so just change it to that.
					// Prince of Persia - Sands of Time
					if (t->m_dirty.size() == 1 && t->m_dirty[0].bw == TEX0.TBW)
					{
						t->m_TEX0.TBW = TEX0.TBW;
						t->m_valid = dirty_rect;
						t->m_end_block = GSLocalMemory::GetEndBlockAddress(t->m_TEX0.TBP0, t->m_TEX0.TBW, t->m_TEX0.PSM, t->m_valid);
						t->m_drawn_since_read = GSVector4i::zero();
					}
					else
					{
						DevCon.Warning("Wanted %x psm %x bw %x, got %x psm %x bw %x, deleting", TEX0.TBP0, TEX0.PSM, TEX0.TBW, t->m_TEX0.TBP0, t->m_TEX0.PSM, t->m_TEX0.TBW);
						InvalidateSourcesFromTarget(t);
						i = list->erase(i);
						delete t;
						continue;
					}
				}
			}
			dst = t;
			GL_CACHE("TC: Lookup Frame %dx%d, perfect hit: (0x%x -> 0x%x %s)", size.x, size.y, bp, t->m_end_block, GSUtil::GetPSMName(TEX0.PSM));

			if (GSConfig.UserHacks_TargetPageRearranging && TEX0.TBW != t->m_TEX0.TBW)
			{
				t->RearrangeTarget(TEX0.TBW);
			}

			if (size.x > 0 || size.y > 0)
			{
				ScaleTargetForDisplay(dst, TEX0, size.x, size.y);
			}

			break;
		}
	}

	// 2nd try ! Try to find a frame at the requested bp -> bp + size is inside of (or equal to)
	if (!dst)
	{
		for (FastListIterator<Target*> i = list->begin(); i != list->end(); ++i)
		{
			Target* t = *i;
			const u32 end_block = GSLocalMemory::GetEndBlockAddress(bp, TEX0.TBW, TEX0.PSM, GSVector4i(0, size.y, size.x, size.y + 1));
			const u32 bp_adj = (end_block < t->m_TEX0.TBP0 && t->UnwrappedEndBlock() > GS_MAX_BLOCKS) ? (bp + GS_MAX_BLOCKS) : bp;
			const bool half_buffer_match = GSConfig.UserHacks_TextureInsideRt >= GSTextureInRtMode::InsideTargets && TEX0.TBW == t->m_TEX0.TBW && TEX0.PSM == t->m_TEX0.PSM &&
			                               bp == GSLocalMemory::GetStartBlockAddress(t->m_TEX0.TBP0, t->m_TEX0.TBW, t->m_TEX0.PSM, GSVector4i(0, size.y, size.x, size.y + 1));
			// Make sure the target is inside the texture
			if (t->m_TEX0.TBP0 <= bp_adj && bp_adj <= t->UnwrappedEndBlock() && (half_buffer_match || t->Inside(bp_adj, TEX0.TBW, TEX0.PSM, GSVector4i::loadh(size))))
			{
				if (dst && (GSState::s_n - dst->m_last_draw) < (GSState::s_n - t->m_last_draw))
				{
					continue;
				}

				if (TEX0.TBW != t->m_TEX0.TBW && t->m_TEX0.TBW > 1 && t->m_age > 0)
				{
					// If frame is old and dirty, probably modified by the EE, so kill the wrong dimension version.
					if (!t->m_dirty.empty())
					{
						DevCon.Warning("2 Wanted %x psm %x bw %x, got %x psm %x bw %x, deleting", TEX0.TBP0, TEX0.PSM, TEX0.TBW, t->m_TEX0.TBP0, t->m_TEX0.PSM, t->m_TEX0.TBW);
						InvalidateSourcesFromTarget(t);
						i = list->erase(i);
						delete t;
						continue;
					}
				}

				dst = t;
				GL_CACHE("TC: Lookup Frame %dx%d, inclusive hit: (0x%x, took 0x%x -> 0x%x %s)", size.x, size.y, bp, t->m_TEX0.TBP0, t->m_end_block, GSUtil::GetPSMName(TEX0.PSM));

				if (GSConfig.UserHacks_TargetPageRearranging && TEX0.TBW != t->m_TEX0.TBW)
				{
					t->RearrangeTarget(TEX0.TBW);
				}

				if (size.x > 0 || size.y > 0)
				{
					ScaleTargetForDisplay(dst, TEX0, size.x, size.y);
				}

				continue;
			}
		}
	}

	// 3rd try ! Try to find a frame that doesn't contain valid data (honestly I'm not sure we need to do it)
	if (!dst)
	{
		for (FastListIterator<Target*> i = list->begin(); i != list->end(); ++i)
		{
			Target* t = *i;
			if (bp == t->m_TEX0.TBP0 && TEX0.TBW == t->m_TEX0.TBW)
			{
				if (TEX0.TBW != t->m_TEX0.TBW && t->m_TEX0.TBW > 1 && t->m_age > 0)
				{
					// If frame is old and dirty, probably modified by the EE, so kill the wrong dimension version.
					if (!t->m_dirty.empty())
					{
						DevCon.Warning("3 Wanted %x psm %x bw %x, got %x psm %x bw %x, deleting", TEX0.TBP0, TEX0.PSM, TEX0.TBW, t->m_TEX0.TBP0, t->m_TEX0.PSM, t->m_TEX0.TBW);
						InvalidateSourcesFromTarget(t);
						i = list->erase(i);
						delete t;
						continue;
					}
				}

				if (GSConfig.UserHacks_TargetPageRearranging && TEX0.TBW != t->m_TEX0.TBW)
				{
					t->RearrangeTarget(TEX0.TBW);
				}

				dst = t;
				GL_CACHE("TC: Lookup Frame %dx%d, empty hit: (0x%x -> 0x%x %s)", size.x, size.y, bp, t->m_end_block, GSUtil::GetPSMName(TEX0.PSM));
				break;
			}
		}
	}

	if (dst)
	{
		RescaleHelper rescaler(size, scale);
		dst = ProcessTargetAfterLookup(rescaler, dst, TEX0, size, RenderTarget, true, 0, true, GSConfig.PreloadFrameWithGSData);
	}

	if (dst)
	{
		return dst;
	}

	// Didn't find a target, check if the frame was uploaded.

	bool can_create = is_feedback;
	bool exact_match = false;
	u32 exact_match_psm = 0;
	GSVector2i new_size = size;

	if (!is_feedback && !GSRendererHW::GetInstance()->m_draw_transfers.empty())
	{
		const GSVector4i newrect = GSVector4i::loadh(size);
		const u32 rect_end = GSLocalMemory::GetUnwrappedEndBlockAddress(TEX0.TBP0, TEX0.TBW, TEX0.PSM, newrect);

		std::vector<GSState::GSUploadQueue>::reverse_iterator iter;
		GSVector4i eerect = GSVector4i::zero();
		const u64 last_draw = GSRendererHW::GetInstance()->m_draw_transfers.back().draw;

		for (iter = GSRendererHW::GetInstance()->m_draw_transfers.rbegin(); iter != GSRendererHW::GetInstance()->m_draw_transfers.rend();)
		{
			// Would be nice to make this 100, but B-Boy seems to rely on data uploaded ~200 draws ago. Making it bigger for now to be safe.
			if (last_draw - iter->draw > 500)
			{
				break;
			}

			if (iter->was_hardware_only)
			{
				++iter;
				continue;
			}

			const u32 transfer_end = GSLocalMemory::GetUnwrappedEndBlockAddress(iter->blit.DBP, iter->blit.DBW, iter->blit.DPSM, iter->rect);

			// If the format, and location doesn't overlap
			if (transfer_end >= TEX0.TBP0 && iter->blit.DBP <= rect_end && GSUtil::HasCompatibleBits(iter->blit.DPSM, TEX0.PSM))
			{
				const GSVector4i targetr = iter->rect;

				if (eerect.rempty())
				{
					eerect = targetr;
				}
				else
				{
					eerect = eerect.runion(targetr);
				}

				bool latest_transfer_is_clear = false;
				switch (iter->transfer_type)
				{
					case GSState::EEGS_TransferType::EE_to_GS:
					case GSState::EEGS_TransferType::GS_to_GS:
					case GSState::EEGS_TransferType::GS_to_EE:
					{
						break;
					}
					case GSState::EEGS_TransferType::Clear:
					{
						latest_transfer_is_clear = iter->draw == last_draw;
						break;
					}
				}

				if (latest_transfer_is_clear)
				{
					can_create = false;
					break;
				}

				if (iter->blit.DBP == TEX0.TBP0 && transfer_end == rect_end)
				{
					exact_match = true;
					exact_match_psm = iter->blit.DPSM;
					iter = std::vector<GSState::GSUploadQueue>::reverse_iterator(GSRendererHW::GetInstance()->m_draw_transfers.erase(iter.base() - 1));
				}
				// Double buffers, usually FMV's, if checking for the upper buffer, creating another target could mess things up.
				else if (GSLocalMemory::GetStartBlockAddress(iter->blit.DBP, iter->blit.DBW, iter->blit.DPSM, iter->rect) <= TEX0.TBP0 && transfer_end >= rect_end && iter->rect.width() == size.x)
				{
					const ExactTargetLookupParams lookup_params{
						.base_block = iter->blit.DBP,
						.buffer_width = iter->blit.DBW,
						.target_type = GSTextureCache::RenderTarget,
						.range_end_block = iter->blit.DBP + 1u,
					};
					Target* const tgt = g_texture_cache->GetExactTarget(lookup_params);

					if (tgt) // Make this target bigger.
					{
						RGBAMask mask;
						mask._u32 = GSUtil::GetChannelMask(iter->blit.DPSM);
						tgt->UpdateValidity(iter->rect, true);
						new_size.y = iter->rect.w;
						tgt->ResizeTexture({.unscaled_size = new_size});
						AddDirtyRectTarget(tgt, iter->rect, iter->blit.DPSM, iter->blit.DBW, mask, false);
						tgt->Update();

						return tgt;
					}
				}

				// In theory it might not be a full rect, but it should be enough to display *something*.
				// It's also possible we haven't saved enough of the transfers to fill the rect if the game draws the picture in lots of small transfers.
				can_create = true;
				break;
			}
			else
			{
				++iter;
			}
		}
	}

	if (can_create)
	{
		Target* tgt = CreateTarget(TEX0, new_size, new_size, scale, RenderTarget, true, 0, true);
		if (tgt && exact_match)
		{
			// Exact match, so it's likely that the game uploaded the whole frame to memory.
			// Since we will be loading this from memory, flag the data as valid.
			// Needed in case the game draws on top of the frame (e.g. for a pause screen) to prevent
			// the loaded data from being nuked because it's assumed to be invalid.
			const u32 channel_mask = GSUtil::GetChannelMask(exact_match_psm);
			if ((channel_mask & 0x7u) != 0u)
			{
				tgt->m_valid_rgb = true;
			}
			if ((channel_mask & 0x8u) != 0u)
			{
				tgt->m_valid_alpha_low = true;
				tgt->m_valid_alpha_high = true;
			}
		}
		return tgt;
	}
	else
	{
		return nullptr;
	}

	if (dst)
	{
		dst->m_used = true;
		dst->readbacks_since_draw = 0;

		pxAssert(dst->m_texture && dst->m_scale == scale);
	}

	return dst;
}

void GSTextureCache::Target::ScaleRTAlpha()
{
	if (!m_rt_alpha_scale && m_type == RenderTarget)
	{
		if (m_alpha_max > 0)
		{
			const GSVector2i rtsize(m_texture->GetSize());
			const GSVector4i valid_rect = GSVector4i(GSVector4(m_valid) * GSVector4(m_scale));
			GL_PUSH("TC: ScaleRTAlpha(valid=(%dx%d %d,%d=>%d,%d))", m_valid.width(), m_valid.height(), m_valid.x, m_valid.y, m_valid.z, m_valid.w);

			if (GSTexture* temp_rt = g_gs_device->CreateCompatible(m_texture, rtsize, !GSVector4i::loadh(rtsize).eq(valid_rect)))
			{
				// Only copy up the valid area, since there's no point in "correcting" nothing.
				const GSVector4 dRect(m_texture->GetRect().rintersect(valid_rect));
				const GSVector4 sRect = dRect / GSVector4(rtsize.x, rtsize.y).xyxy();
				g_gs_device->StretchRect(m_texture, sRect, temp_rt, dRect, ShaderConvert::RTA_CORRECTION, Nearest);
				g_gs_device->Recycle(m_texture);
				m_texture = temp_rt;
			}
		}

		m_rt_alpha_scale = true;
	}
}

void GSTextureCache::Target::UnscaleRTAlpha()
{
	if (m_rt_alpha_scale && m_type == RenderTarget)
	{
		if (m_alpha_max > 0)
		{
			const GSVector2i rtsize(m_texture->GetSize());
			const GSVector4i valid_rect = GSVector4i(GSVector4(m_valid) * GSVector4(m_scale));
			GL_PUSH("TC: UnscaleRTAlpha(valid=(%dx%d %d,%d=>%d,%d))", valid_rect.width(), valid_rect.height(), valid_rect.x, valid_rect.y, valid_rect.z, valid_rect.w);

			if (GSTexture* temp_rt = g_gs_device->CreateCompatible(m_texture, rtsize, !GSVector4i::loadh(rtsize).eq(valid_rect)))
			{
				// Only copy up the valid area, since there's no point in "correcting" nothing.
				const GSVector4 dRect(m_texture->GetRect().rintersect(valid_rect));
				const GSVector4 sRect = dRect / GSVector4(rtsize.x, rtsize.y).xyxy();
				g_gs_device->StretchRect(m_texture, sRect, temp_rt, dRect, ShaderConvert::RTA_DECORRECTION, Nearest);
				g_gs_device->Recycle(m_texture);
				m_texture = temp_rt;
			}
		}

		m_rt_alpha_scale = false;
	}
}

void GSTextureCache::ScaleTargetForDisplay(Target* t, const GIFRegTEX0& dispfb, int real_w, int real_h)
{
	// This handles a case where you have two images stacked on top of one another (usually FMVs), and
	// the size of the top framebuffer is larger than the height of the image. Usually happens when
	// conservative FB is on, as off it'll create a 1280 high framebuffer.

	// The game alternates DISPFB between the top image, where the block pointer matches the target,
	// but when it switches to the other buffer, LookupTarget() will score a partial match on the target
	// because e.g. 448 < 512, but the target doesn't actually contain the full image. This usually leads
	// to flickering. Test case: Neo Contra intro FMVs.

	// So, for these cases, we simply expand the target to include both images, based on the read height.
	// It won't affect normal rendering, since that doesn't go through this path.

	// Compute offset into the target that we'll start reading from.
	int y_offset = 0;
	const bool display_starts_after_target = dispfb.TBP0 > t->m_TEX0.TBP0;
	if (display_starts_after_target && t->m_TEX0.TBW != 0)
	{
		const u32 block_offset = static_cast<u32>(dispfb.TBP0) - static_cast<u32>(t->m_TEX0.TBP0);
		const u32 page_offset = block_offset / GS_BLOCKS_PER_PAGE;
		const u32 row_offset = page_offset / static_cast<u32>(t->m_TEX0.TBW);
		const u32 y_offset_pixels = row_offset * static_cast<u32>(GSLocalMemory::m_psm[t->m_TEX0.PSM].pgs.y);
		y_offset = static_cast<int>(y_offset_pixels);
	}

	// Take that into consideration to find the extent of the target which will be sampled.
	GSTexture* old_texture = t->m_texture;
	const float scale = t->m_scale;
	const int old_width = t->m_unscaled_size.x;
	const int old_height = t->m_unscaled_size.y;
	const int needed_height = std::min(real_h + y_offset, GSRendererHW::MAX_FRAMEBUFFER_HEIGHT);
	const int needed_width = std::min(real_w, static_cast<int>(dispfb.TBW * 64));
	if (needed_height <= t->m_unscaled_size.y && needed_width <= t->m_unscaled_size.x)
	{
		return;
	}
	// We're expanding, so create a new texture.
	const int new_height = std::max(t->m_unscaled_size.y, needed_height);
	const int new_width = std::max(t->m_unscaled_size.x, needed_width);
	const int scaled_new_height = static_cast<int>(std::ceil(static_cast<float>(new_height) * scale));
	const int scaled_new_width = static_cast<int>(std::ceil(static_cast<float>(new_width) * scale));
	GSTexture* new_texture = g_gs_device->CreateCompatible(old_texture, scaled_new_width, scaled_new_height, false);
	if (!new_texture)
	{
		// Memory allocation failure, do our best to hobble along.
		return;
	}

	GL_CACHE("TC: Expanding target for display output, target height %d @ 0x%X, display %d @ 0x%X offset %d needed %d",
		t->m_unscaled_size.y, t->m_TEX0.TBP0, real_h, dispfb.TBP0, y_offset, needed_height);

	// Fill the new texture with the old data, and discard the old texture.
	g_gs_device->StretchRectAuto(old_texture, new_texture, GSVector4(old_texture->GetSize()).zwxy(), Nearest);
	m_target_memory_usage = (m_target_memory_usage - old_texture->GetMemUsage()) + new_texture->GetMemUsage();
	g_gs_device->Recycle(old_texture);
	t->m_texture = new_texture;
	t->m_unscaled_size = GSVector2i(new_width, new_height);

	RGBAMask rgba;
	rgba._u32 = GSUtil::GetChannelMask(t->m_TEX0.PSM);
	// We unconditionally preload the frame here, because otherwise we'll end up with blackness for one frame (when the expand happens).
	const int preload_width = t->m_TEX0.TBW * 64;
	if (old_width < preload_width && old_height < needed_height)
	{
		const GSVector4i right(old_width, 0, preload_width, needed_height);
		const GSVector4i bottom(0, old_height, old_width, needed_height);

		t->UpdateValidity(right.rintersect(bottom));

		AddDirtyRectTarget(t, right, t->m_TEX0.PSM, t->m_TEX0.TBW, rgba);
		AddDirtyRectTarget(t, bottom, t->m_TEX0.PSM, t->m_TEX0.TBW, rgba);
	}
	else
	{
		const GSVector4i newrect = GSVector4i((old_height < new_height) ? 0 : old_width,
			(old_width < preload_width) ? 0 : old_height,
			preload_width, needed_height);

		t->UpdateValidity(newrect);

		AddDirtyRectTarget(t, newrect, t->m_TEX0.PSM, t->m_TEX0.TBW, rgba);
	}

	// Inject the new size back into the cache.
	GetTargetSize(t->m_TEX0.TBP0, t->m_TEX0.TBW, t->m_TEX0.PSM, new_width, needed_height);
}

float GSTextureCache::ConvertColorToDepth(u32 c, u32 color_depth_source_bits_per_pixel, u32 dst_bpp)
{
	const float mult = std::exp2(-32.0f);
	switch (dst_bpp)
	{
		case 32u:
		default:
		{
			pxAssert(color_depth_source_bits_per_pixel == 32);
			return static_cast<float>(c) * mult;
		}

		case 24u:
		{
			pxAssert(color_depth_source_bits_per_pixel == 32);
			return static_cast<float>(c & 0x00FFFFFFu) * mult;
		}

		case 16u:
		{
			pxAssert(color_depth_source_bits_per_pixel == 16 || color_depth_source_bits_per_pixel == 32);
			if (color_depth_source_bits_per_pixel == 16)
			{
				const u32 r = (c >> 3u) & 0x001Fu;
				const u32 g = (c >> 6u) & 0x03E0u;
				const u32 b = (c >> 9u) & 0x7C00u;
				const u32 a = (c >> 16u) & 0x8000u;
				return static_cast<float>(r | g | b | a) * mult;
			}
			else
			{
				return static_cast<float>(c & 0x0000FFFFu) * mult;
			}
		}
	}
}

u32 GSTextureCache::ConvertDepthToColor(float d, u32 depth_color_destination_bits_per_pixel)
{
	pxAssert(depth_color_destination_bits_per_pixel == 32 || depth_color_destination_bits_per_pixel == 16);
	const u32 cc = static_cast<u32>(d * 0x1p32);
	switch (depth_color_destination_bits_per_pixel)
	{
		case 16u:
		{
			const u32 r = (cc << 3u) & 0x000000FFu;
			const u32 g = (cc << 6u) & 0x0000F800u;
			const u32 b = (cc << 9u) & 0x00F80000u;
			const u32 a = (cc << 16u) & 0x80000000u;
			return r | g | b | a;
		}

		case 32u:
		default:
		{
			return cc;
		}
	}
}

bool GSTextureCache::CopyRGBFromDepthToColor(Target* dst, Target* depth_src)
{
	GL_CACHE("TC: Copy RGB from %dx%d %s[%x, %s] to %dx%d %s[%x, %s]", depth_src->GetUnscaledWidth(),
		depth_src->GetUnscaledHeight(), to_string(depth_src->m_type), depth_src->m_TEX0.TBP0,
		GSUtil::GetPSMName(depth_src->m_TEX0.PSM), dst->GetUnscaledWidth(), dst->GetUnscaledHeight(), to_string(dst->m_type),
		dst->m_TEX0.TBP0, GSUtil::GetPSMName(dst->m_TEX0.PSM));

	// The depth target might be larger (Driv3r).
	const GSVector2i new_size = dst->GetUnscaledSize().max(GSVector2i(depth_src->m_valid.z, depth_src->m_valid.w));
	const GSVector2i new_scaled_size = ScaleRenderTargetSize(new_size, dst->GetScale());
	const bool needs_new_tex = (new_size != dst->m_unscaled_size);
	GSTexture* tex = dst->m_texture;
	if (needs_new_tex)
	{
		tex = g_gs_device->CreateCompatible(dst->m_texture, new_scaled_size,
			new_size != dst->m_unscaled_size || new_size != depth_src->m_unscaled_size);
		if (!tex)
		{
			return false;
		}

		m_target_memory_usage = (m_target_memory_usage - dst->m_texture->GetMemUsage()) + tex->GetMemUsage();

		// Inject new size into hash cache to avoid future resizes.
		GetTargetSize(dst->m_TEX0.TBP0, dst->m_TEX0.TBW, dst->m_TEX0.PSM, new_size.x, new_size.y);
	}

	// Remove any dirty rectangles contained by this update, we don't want to pull from local memory.
	const GSVector4i clear_dirty_rc = GSVector4i::loadh(depth_src->GetUnscaledSize());
	for (u32 dirty_index = 0; dirty_index < dst->m_dirty.size();)
	{
		GSDirtyRect& dirty_rect = dst->m_dirty[dirty_index];
		const GSVector4i dirty_bounds = dirty_rect.GetDirtyRect(dst->m_TEX0, false);
		if (!dirty_bounds.rintersect(clear_dirty_rc).rempty())
		{
			dirty_rect.rgba._u32 &= ~0x7u;
			if (dirty_rect.rgba._u32 == 0u)
			{
				GL_CACHE("TC: Remove dirty rect (%d,%d=>%d,%d) from %s[%x, %s] due to incoming depth.", dirty_bounds.left,
					dirty_bounds.top, dirty_bounds.right, dirty_bounds.bottom, to_string(dst->m_type), dst->m_TEX0.TBP0, GSUtil::GetPSMName(dst->m_TEX0.PSM));
				dst->m_dirty.erase(dst->m_dirty.begin() + dirty_index);
				continue;
			}
		}

		++dirty_index;
	}

	// Depth source should be up to date.
	depth_src->Update();

	const GSTexture::State depth_texture_state = depth_src->m_texture->GetState();
	switch (depth_texture_state)
	{
		case GSTexture::State::Cleared:
		{
			g_gs_device->ClearRenderTarget(tex, ConvertDepthToColor(depth_src->m_texture->GetClearDepth(), 32));
			break;
		}

		case GSTexture::State::Dirty:
		{
			const GSVector4 convert_rect = GSVector4(depth_src->GetUnscaledRect().rintersect(GSVector4i::loadh(new_size)));
			// Update RGB bits only.
			g_gs_device->StretchRectAuto(
				depth_src->m_texture, convert_rect / GSVector4(depth_src->GetUnscaledSize()).xyxy(),
				tex, convert_rect * GSVector4(dst->GetScale()), Nearest, 32, 24);
			break;
		}

		case GSTexture::State::Invalidated:
		{
			break;
		}
	}

	// Copy in alpha if we're a new texture.
	if (needs_new_tex)
	{
		if (dst->m_valid_alpha_low || dst->m_valid_alpha_high)
		{
			const GSVector4 copy_rect = GSVector4(tex->GetRect().rintersect(dst->m_texture->GetRect()));
			const GSVector4 dst_dims = GSVector4(GSVector4i(dst->m_texture->GetSize()).xyxy());
			g_gs_device->StretchRectAutoMask(dst->m_texture, copy_rect / dst_dims,
				tex, copy_rect, false, false, false, true);
		}

		g_gs_device->Recycle(dst->m_texture);
		dst->m_texture = tex;
	}

	dst->m_unscaled_size = new_size;
	dst->m_valid_rgb = true;
	dst->m_32_bits_fmt = true;
	return true;
}

bool GSTextureCache::PrepareDownloadTexture(u32 width, u32 height, GSTexture::Format format, std::unique_ptr<GSDownloadTexture>* tex)
{
	const GSDownloadTexture* ctex = tex->get();
	if (ctex && ctex->GetWidth() >= width && ctex->GetHeight() >= height)
	{
		return true;
	}

	// In the case of oddly sized texture reads, we'll keep the larger dimension.
	const u32 new_width = ctex ? std::max(ctex->GetWidth(), width) : width;
	const u32 new_height = ctex ? std::max(ctex->GetHeight(), height) : height;
	tex->reset();
	*tex = g_gs_device->CreateDownloadTexture(new_width, new_height, format);
	if (!*tex)
	{
		Console.WriteLn("TC: Failed to create %ux%u download texture", new_width, new_height);
		return false;
	}

#ifdef PCSX2_DEVBUILD
	(*tex)->SetDebugName(TinyString::from_format("Texture Cache {}x{} {} Readback",
		new_width, new_height, GSTexture::GetFormatName(format)));
#endif

	return true;
}

/*void GSTextureCache::InvalidateContainedTargets(u32 start_bp, u32 end_bp, u32 write_psm, u32 write_bw)
{
	const bool preserve_alpha = (GSLocalMemory::m_psm[write_psm].trbpp == 24);
	for (int type = 0; type < 2; type++)
	{
		auto& list = m_dst[type];
		for (auto i = list.begin(); i != list.end();)
		{
			Target* const t = *i;
			if ((start_bp > t->UnwrappedEndBlock() || end_bp < t->m_TEX0.TBP0) || (start_bp != t->m_TEX0.TBP0 && (t->m_TEX0.TBP0 < start_bp || t->UnwrappedEndBlock() > end_bp) && t->m_dirty.empty()))
			{
				++i;
				continue;
			}

			//const u32 total_pages = ((end_bp + 1) - t->m_TEX0.TBP0) >> 5;
			// Not covering the whole target, and a different format, so just dirty it.
			//if (start_bp >= t->m_TEX0.TBP0 && (t->UnwrappedEndBlock() > end_bp) && write_psm != t->m_TEX0.PSM && write_bw == t->m_TEX0.TBW)
			//{
			//	const GSLocalMemory::psm_t& target_psm = GSLocalMemory::m_psm[write_psm];
			//	const u32 page_offset = ((start_bp - t->m_TEX0.TBP0) >> 5);
			//	const u32 vertical_offset = (page_offset / t->m_TEX0.TBW) * target_psm.pgs.y;
			//	GSVector4i dirty_area = GSVector4i(page_offset % t->m_TEX0.TBW, vertical_offset, t->m_valid.z, vertical_offset + ((total_pages / t->m_TEX0.TBW) * target_psm.pgs.y));
			//	InvalidateVideoMem(g_gs_renderer->m_mem.GetOffset(t->m_TEX0.TBP0, t->m_TEX0.TBW, t->m_TEX0.PSM), dirty_area, true);
			//	++i;
			//	continue;
			//}

			InvalidateSourcesFromTarget(t);

			t->m_valid_alpha_low &= preserve_alpha;
			t->m_valid_alpha_high &= preserve_alpha;
			t->m_valid_rgb &= !(t->m_TEX0.TBP0 == start_bp);

			// Don't keep partial depth buffers around.
			if ((!t->m_valid_alpha_low && !t->m_valid_alpha_high && !t->m_valid_rgb) || type == DepthStencil)
			{
				auto& rev_list = m_dst[1 - type];
				for (auto j = rev_list.begin(); j != rev_list.end();)
				{
					Target* const rev_t = *j;
					if (rev_t->m_TEX0.TBP0 == t->m_TEX0.TBP0 && GSLocalMemory::m_psm[rev_t->m_TEX0.PSM].bpp == GSLocalMemory::m_psm[t->m_TEX0.PSM].bpp)
					{
						rev_t->m_was_dst_matched = false;
						break;
					}
					++j;
				}

				GL_CACHE("TC: InvalidateContainedTargets: Remove Target %s[%x, %s]", to_string(type), t->m_TEX0.TBP0, GSUtil::GetPSMName(t->m_TEX0.PSM));
				i = list.erase(i);
				delete t;
				continue;
			}

			GL_CACHE("TC: InvalidateContainedTargets: Clear RGB valid on %s[%x, %s]", to_string(type), t->m_TEX0.TBP0, GSUtil::GetPSMName(t->m_TEX0.PSM));
			++i;
		}
	}
}*/
void GSTextureCache::InvalidateContainedTargets(u32 start_bp, u32 contained_range_end_block, u32 write_psm, u32 write_bw, u32 write_framebuffer_mask, bool ignore_exact)
{
	const bool preserve_alpha = (GSLocalMemory::m_psm[write_psm].trbpp == 24) || (write_framebuffer_mask & 0xFF000000);
	for (int type = 0; type < (ignore_exact ? 1 : 2); type++)
	{
		FastList<Target*>& list = m_dst[type];
		for (FastListIterator<Target*> i = list.begin(); i != list.end();)
		{
			Target* const t = *i;

			if ((ignore_exact && start_bp == t->m_TEX0.TBP0) || (start_bp != t->m_TEX0.TBP0 && (t->m_TEX0.TBP0 > contained_range_end_block || t->UnwrappedEndBlock() < start_bp)))
			{
				++i;
				continue;
			}

			const bool compatible_fmt = GSUtil::HasCompatibleBits(t->m_TEX0.PSM, write_psm);
			const bool compatible_width = std::max(t->m_TEX0.TBW, 1U) == std::max(write_bw, 1U);

			// If not fully contained but they are aligned and or clean, just dirty the area.
			if ((type != DepthStencil || !compatible_fmt || !compatible_width) && start_bp != t->m_TEX0.TBP0 && (t->m_TEX0.TBP0 < start_bp || t->UnwrappedEndBlock() > contained_range_end_block))
			{
				const u32 target_start_block = static_cast<u32>(t->m_TEX0.TBP0);
				const u32 block_distance = (start_bp >= target_start_block) ? (start_bp - target_start_block) : (target_start_block - start_bp);
				const u32 page_distance = block_distance / GS_BLOCKS_PER_PAGE;
				const u32 target_buffer_width = std::max(1u, static_cast<u32>(t->m_TEX0.TBW));
				const u32 horizontal_page_offset = page_distance % target_buffer_width;
				const GSVector4i dirty_rect = t->m_dirty.GetTotalRect(t->m_TEX0, t->m_unscaled_size).rintersect(t->m_valid);
				const u32 end_page_offset = (contained_range_end_block - start_bp) / GS_BLOCKS_PER_PAGE;
				const u32 end_width = write_bw * 64u;
				const u32 write_page_height = static_cast<u32>(GSLocalMemory::m_psm[write_psm].pgs.y);
				const u32 end_height = ((end_page_offset / std::max(write_bw, 1u)) * write_page_height) + write_page_height;
				const int invalidation_width = static_cast<int>(end_width);
				const int invalidation_height = static_cast<int>(end_height);
				const GSVector4i r = GSVector4i(0, 0, invalidation_width, invalidation_height);
				const GSVector4i invalidate_r = TranslateAlignedRectByPage(t, start_bp, write_psm, write_bw, r, false).rintersect(t->m_valid); // it is invalidation but we need a real rect.

				if (horizontal_page_offset == 0u || dirty_rect.rempty() || !dirty_rect.rintersect(invalidate_r).rempty())
				{
					if (write_bw == t->m_TEX0.TBW && GSLocalMemory::m_psm[t->m_TEX0.PSM].bpp == GSLocalMemory::m_psm[write_psm].bpp)
					{

						RGBAMask mask;
						mask._u32 = GSUtil::GetChannelMask(write_psm, write_framebuffer_mask);
						AddDirtyRectTarget(t, invalidate_r, t->m_TEX0.PSM, t->m_TEX0.TBW, mask, false);
					}

					++i;
					continue;
				}
			}

			// This is an annoying edge case where developers don't know how to use SCISSOR correctly, so it's one pixel over size, making the end block too late.
			// In this case we *don't* want to nuke the depth, but just adjust the size so it's not 1 pixel over.
			// Prince of Persia - Sands of Time suffers from this.
			if (type == DepthStencil && t->m_TEX0.TBP0 < start_bp && t->m_end_block > start_bp)
			{
				constexpr int even_alignment = 2;
				const int right_remainder = t->m_valid.z % even_alignment;
				const int bottom_remainder = t->m_valid.w % even_alignment;
				const int aligned_valid_right = t->m_valid.z - ((right_remainder < 0) ? (right_remainder + even_alignment) : right_remainder);
				const int aligned_valid_bottom = t->m_valid.w - ((bottom_remainder < 0) ? (bottom_remainder + even_alignment) : bottom_remainder);
				const GSVector4i masked_valid = GSVector4i(t->m_valid.x, t->m_valid.y, aligned_valid_right, aligned_valid_bottom);
				const u32 reduced_endblock = GSLocalMemory::GetEndBlockAddress(t->m_TEX0.TBP0, t->m_TEX0.TBW, t->m_TEX0.PSM, masked_valid);

				if (reduced_endblock <= start_bp)
				{
					t->ResizeValidity(masked_valid);
					t->ResizeDrawn(masked_valid);
					++i;
					continue;
				}
			}

			InvalidateSourcesFromTarget(t);

			if (type == DepthStencil || start_bp == t->m_TEX0.TBP0 || (start_bp < t->m_TEX0.TBP0 && t->UnwrappedEndBlock() <= contained_range_end_block))
			{
				const bool compatible_channel_swizzle = GSLocalMemory::m_psm[t->m_TEX0.PSM].bpp == GSLocalMemory::m_psm[write_psm].bpp;
				t->m_valid_alpha_low &= preserve_alpha && compatible_channel_swizzle;
				t->m_valid_alpha_high &= preserve_alpha && compatible_channel_swizzle;
				t->m_valid_rgb &= (write_framebuffer_mask & 0x00FFFFFFu) != 0u && compatible_channel_swizzle;
				t->m_was_dst_matched = false;
			}

			// Don't keep partial depth buffers around.
			if ((!t->m_valid_alpha_low && !t->m_valid_alpha_high && !t->m_valid_rgb) || type == DepthStencil)
			{
				FastList<Target*>& rev_list = m_dst[1 - type];
				for (FastListIterator<Target*> j = rev_list.begin(); j != rev_list.end();)
				{
					Target* const rev_t = *j;
					if (rev_t->m_TEX0.TBP0 == t->m_TEX0.TBP0 && GSLocalMemory::m_psm[rev_t->m_TEX0.PSM].bpp == GSLocalMemory::m_psm[t->m_TEX0.PSM].bpp)
					{
						if (t->m_last_draw > rev_t->m_last_draw && GSUtil::GetChannelMask(t->m_TEX0.PSM) == GSUtil::GetChannelMask(rev_t->m_TEX0.PSM))
						{
							if (type == DepthStencil && GSUtil::GetChannelMask(t->m_TEX0.PSM) == 0x7)
							{
								rev_t->m_valid_rgb = false;
								rev_t->m_was_dst_matched = false;
							}
							else
							{
								GL_CACHE("TC: InvalidateContainedTargets: Remove Target %s[%x, %s]", to_string(1 - type), rev_t->m_TEX0.TBP0, GSUtil::GetPSMName(rev_t->m_TEX0.PSM));
								rev_list.erase(j);
								delete rev_t;
							}
						}
						else
						{
							rev_t->m_was_dst_matched = false;
						}
						break;
					}
					++j;
				}

				GL_CACHE("TC: InvalidateContainedTargets: Remove Target %s[%x, %s]", to_string(type), t->m_TEX0.TBP0, GSUtil::GetPSMName(t->m_TEX0.PSM));
				i = list.erase(i);
				delete t;
				continue;
			}
			else if (ignore_exact && GSUtil::HasCompatibleBits(t->m_TEX0.PSM, write_psm))
			{
				RGBAMask mask;
				mask._u32 = GSUtil::GetChannelMask(write_psm, write_framebuffer_mask);

				AddDirtyRectTarget(t, t->m_valid, t->m_TEX0.PSM, t->m_TEX0.TBW, mask, false);
				t->m_valid_rgb |= (mask._u32 & 0x7u) != 0u;
				t->m_valid_alpha_low |= mask.c.a;
				t->m_valid_alpha_high |= mask.c.a;
			}

			GL_CACHE("TC: InvalidateContainedTargets: Clear RGB valid on %s[%x, %s]", to_string(type), t->m_TEX0.TBP0, GSUtil::GetPSMName(t->m_TEX0.PSM));
			++i;
		}
	}
}

// Goal: Depth And Target at the same address is not possible. On GS it is
// the same memory but not on the Dx/GL. Therefore a write to the Depth/Target
// must invalidate the Target/Depth respectively
void GSTextureCache::InvalidateVideoMemType(int type, u32 invalidation_base_block, u32 write_pixel_storage_mode, u32 write_fbmsk, bool dirty_only)
{
	FastList<Target*>& list = m_dst[type];
	for (FastListIterator<Target*> i = list.begin(); i != list.end(); ++i)
	{
		Target* const t = *i;
		if (invalidation_base_block != t->m_TEX0.TBP0 || (dirty_only && t->m_dirty.empty()))
		{
			continue;
		}

		const GSLocalMemory::psm_t& psm_s = GSLocalMemory::m_psm[write_pixel_storage_mode];
		const bool new_valid_alpha_low = t->m_valid_alpha_low && (psm_s.trbpp == 24 || (psm_s.trbpp == 32 && (write_fbmsk & 0x0F000000u) == 0x0F000000u));
		const bool new_valid_alpha_high = t->m_valid_alpha_high && (psm_s.trbpp == 24 || (psm_s.trbpp == 32 && (write_fbmsk & 0xF0000000) == 0xF0000000));
		const bool new_valid_rgb = t->m_valid_rgb && (psm_s.trbpp >= 24 && (write_fbmsk & 0x00FFFFFFu) == 0x00FFFFFFu);

		// Don't bother trying to keep partial depth buffers around.
		if ((new_valid_alpha_low || new_valid_alpha_high || new_valid_rgb) &&
			(type != DepthStencil || (GSLocalMemory::m_psm[t->m_TEX0.PSM].trbpp == 24 && new_valid_rgb)))
		{
			if (t->m_valid_alpha_low != new_valid_alpha_low || t->m_valid_alpha_high != new_valid_alpha_high || t->m_valid_rgb != new_valid_rgb)
			{
				GL_CACHE("TC: InvalidateVideoMemType: Partial Remove Target(%s) (0x%x) RGB: %s->%s, Alow: %s->%s Ahigh: %s->%s",
					to_string(type), t->m_TEX0.TBP0, t->m_valid_rgb ? "valid" : "invalid", new_valid_rgb ? "valid" : "invalid",
					t->m_valid_alpha_low ? "valid" : "invalid", new_valid_alpha_low ? "valid" : "invalid",
					t->m_valid_alpha_high ? "valid" : "invalid", new_valid_alpha_high ? "valid" : "invalid");
			}

			t->m_valid_alpha_low = new_valid_alpha_low;
			t->m_valid_alpha_high = new_valid_alpha_high;
			t->m_valid_rgb = new_valid_rgb;
			break;
		}


		GL_CACHE("TC: InvalidateVideoMemType: Remove Target(%s) (0x%x)", to_string(type),
			t->m_TEX0.TBP0);

		// Need to also remove any sources which reference this target.
		InvalidateSourcesFromTarget(t);

		// If we dst_matched and copied, no need to keep it marked as a copy if the original no longer exists.
		const FastList<Target*>& rev_list = m_dst[1 - type];
		for (FastListIterator<Target*> j = rev_list.begin(); j != rev_list.end();)
		{
			Target* const rev_t = *j;
			if (rev_t->m_TEX0.TBP0 == t->m_TEX0.TBP0 && GSLocalMemory::m_psm[rev_t->m_TEX0.PSM].bpp == GSLocalMemory::m_psm[t->m_TEX0.PSM].bpp)
			{
				rev_t->m_was_dst_matched = false;
				break;
			}
			++j;
		}

		list.erase(i);
		delete t;
		break;
	}
}

// Goal: invalidate data sent to the GPU when the source (GS memory) is modified
// Called each time you want to write to the GS memory
void GSTextureCache::InvalidateVideoMem(const GSOffset& off, const GSVector4i& rect, bool target)
{
	if (!target && m_src.m_surfaces.empty())
	{
		return;
	}
	const u32 bp = off.bp();
	const u32 bw = off.bw();
	const u32 psm = off.psm();
	const u64 shared = GSUtil::SharedFormatMask(psm);

	// Get the bounds that we're invalidating in blocks, so we can remove any targets which are completely contained.
	// Unfortunately sometimes the draw rect is incorrect, and since the end block gets the rect -1, it'll underflow,
	// so we need to prevent that from happening. Just make it a single block in that case, and hope for the best.
	const u32 start_bp = off.firstBlock(rect);
	const u32 end_bp = rect.rempty() ? start_bp : off.unwrappedLastBlock(rect);

	if (!target)
	{
		// Each physical page has a single source list. Wrapping again can only revisit survivors.
		const u32 span = (end_bp + (GS_BLOCKS_PER_PAGE - 1u) - start_bp) / GS_BLOCKS_PER_PAGE;
		const u32 page_count = std::min<u32>(span, GS_MAX_PAGES);
		const u32 half_target_base_block = bp + (bw * 0x10u);
		// Preserve the original order: first page, half target, remaining pages.
		const auto invalidate = [&](u32 source_page_index) {
			const FastList<Source*>& list = m_src.m_map[source_page_index];
			for (FastListIterator<Source*> i = list.begin(); i != list.end();)
			{
				Source* const source = *i;
				++i;

				const bool overlaps = source->m_target ?
				                          bp == source->m_from_target_TEX0.TBP0 :
				                          end_bp > source->m_TEX0.TBP0 && start_bp < source->UnwrappedEndBlock();
				if (overlaps && (shared & (u64{1} << source->m_TEX0.PSM)))
				{
					m_src.RemoveAt(source);
				}
			}
		};
		if (page_count)
		{
			const u32 first = (bp / GS_BLOCKS_PER_PAGE) % GS_MAX_PAGES;
			if (m_src.m_map.Occupied(first))
			{
				invalidate(first);
			}
			if (bw >= 16u && half_target_base_block < GS_MAX_BLOCKS)
			{
				// Detect half of the render target (fix snow engine game)
				// Target Page (8KB) have always a width of 64 pixels
				// Half of the Target is TBW/2 pages * 8KB / (1 block * 256B) = 0x10
				const FastList<Source*>& list = m_src.m_map[half_target_base_block / GS_BLOCKS_PER_PAGE];
				for (FastListIterator<Source*> i = list.begin(); i != list.end();)
				{
					Source* const source = *i;
					++i;

					if (half_target_base_block == source->m_TEX0.TBP0 && (shared & (u64{1} << source->m_TEX0.PSM)))
					{
						m_src.RemoveAt(source);
					}
				}
			}
			m_src.m_map.VisitRange(first + 1, page_count - 1, invalidate);
		}
	}

	// Previously: rect.ralign<Align_Outside>((bp & 31) == 0 ? GSLocalMemory::m_psm[psm].pgs : GSLocalMemory::m_psm[psm].bs)
	// But this causes rects to be too big, especially in WRC games, I don't think there's any need to align them here.
	const GSVector4i r = rect;

	if (!m_src.m_surfaces.empty())
	{
		off.pageLooperForRect(rect).loopOccupiedPages(m_src.m_map, [this, &rect, bp, bw, psm, shared](u32 page) {
			const FastList<Source*>& list = m_src.m_map[page];
			for (FastListIterator<Source*> i = list.begin(); i != list.end();)
			{
				Source* const source = *i;
				++i;

				if (shared & (u64{1} << source->m_TEX0.PSM))
				{
					if (!source->m_target)
					{
						// No point keeping invalidated sources around when the hash cache is active,
						// we can just re-hash and create a new source from the cached texture.
						if (source->m_from_hash_cache || (GSConfig.UserHacks_DisablePartialInvalidation && source->m_repeating))
						{
							m_src.RemoveAt(source);
						}
						else
						{
							u32* RESTRICT valid = source->m_valid.get();

							if (valid && !source->CanPreload())
							{
								// Invalidate data of input texture
								if (source->m_repeating)
								{
									// Note: very hot path on snowbling engine game
									for (const GSVector2i& mapping : source->m_p2t[page])
									{
										valid[mapping.x] &= static_cast<u32>(mapping.y);
									}
								}
								else
								{
									valid[page] = 0u;
								}
							}

							source->m_complete_layers = 0;
						}
					}
					else
					{
						// render target used as input texture
						bool base_matches = bp == source->m_TEX0.TBP0 || bp == source->m_from_target_TEX0.TBP0;

						if (!base_matches)
						{
							base_matches = source->Overlaps(bp, bw, psm, rect);
						}

						if (base_matches)
						{
							m_src.RemoveAt(source);
						}
					}
				}
			}
		});
	}

	if (!target)
	{
		return;
	}


	RGBAMask rgba;
	rgba._u32 = GSUtil::GetChannelMask(psm);

	for (int type = 0; type < 2; type++)
	{
		FastList<Target*>& list = m_dst[type];
		for (FastListIterator<Target*> i = list.begin(); i != list.end();)
		{
			const FastListIterator<Target*> j = i;
			Target* const t = *j;

			// Don't bother checking any further if the target doesn't overlap with the write/invalidation.
			if ((bp < t->m_TEX0.TBP0 && end_bp < t->m_TEX0.TBP0) || bp > t->UnwrappedEndBlock())
			{
				++i;
				continue;
			}

			++i;

			if (shared & (u64{1} << t->m_TEX0.PSM))
			{
				if (bp == t->m_TEX0.TBP0)
				{
					if (GSUtil::HasCompatibleBits(psm, t->m_TEX0.PSM) && bw == std::max(t->m_TEX0.TBW, 1U))
					{
						GL_CACHE("TC: Dirty Target(%s) (0x%x) r(%d,%d,%d,%d)", to_string(type),
							t->m_TEX0.TBP0, r.x, r.y, r.z, r.w);

						if (t->m_type == DepthStencil && GetTemporaryZ() != nullptr)
						{
							if (GetTemporaryZInfo().ZBP == t->m_TEX0.TBP0)
							{
								InvalidateTemporaryZ();
							}
						}

						// If we're dealing with quadrant draws, we need to position them correctly (Final Fantasy X).
						if (GSLocalMemory::m_psm[psm].depth &&
							r.width() <= (GSLocalMemory::m_psm[psm].pgs.x / 2) && r.height() <= (GSLocalMemory::m_psm[psm].pgs.y / 2))
						{
							DirtyRectByPage(bp, psm, bw, t, r);
						}
						else
						{
							AddDirtyRectTarget(t, r, psm, bw, rgba);
						}

						if (FullRectDirty(t))
						{
							InvalidateSourcesFromTarget(t);
							i = list.erase(j);
							GL_CACHE("TC: Remove Target(%s) (0x%x)", to_string(type),
								t->m_TEX0.TBP0);
							delete t;
						}

						continue;
					}
				}

				if (t->Overlaps(bp, bw, psm, r))
				{
					// Try the hard way for partial invalidation.
					DirtyRectByPage(bp, psm, bw, t, r);

					if (FullRectDirty(t, rgba._u32))
					{
						InvalidateSourcesFromTarget(t);
						i = list.erase(j);
						GL_CACHE("TC: Remove Target(%s) (0x%x)", to_string(type),
							t->m_TEX0.TBP0);
						delete t;
					}
				}
			}
			// This is a situation where it is uploading in to the alpha channel but that is not part of the mask for the target format.
			// So we need to make sure the alpha is not marked as valid. (Juiced does a shuffle on the Z24 depth, making the alpha valid data).
			else if (GSUtil::GetChannelMask(psm) == 0x8 && GSUtil::GetChannelMask(t->m_TEX0.PSM) == 0x7 && t->Overlaps(bp, bw, psm, r))
			{
				t->m_valid_alpha_high &= !(psm == PSMT8H || psm == PSMT4HH);
				t->m_valid_alpha_low &= !(psm == PSMT8H || psm == PSMT4HL);
			}
		}
	}
}

// Block-aligned upload bounds can include gaps and untouched channels.
// Only the unaligned destination of a pending upload replaces GPU pixels.
static bool DirtyCoversRead(const GSTextureCache::Target& target, const GSVector4i& area, u32 channels)
{
	if (area.rempty())
	{
		return false;
	}

	for (const GSDirtyRect& dirty : target.m_dirty)
	{
		if (!(dirty.rgba._u32 & channels))
		{
			continue;
		}
		const GSVector4i rect = dirty.GetDirtyRect(target.m_TEX0, false);
		if (rect.rintersect(area).eq(area))
		{
			channels &= ~dirty.rgba._u32;
			if (!channels)
			{
				return true;
			}
		}
	}
	// Adjacent writes might cover the area together. Fall back to a
	// synchronized read unless coverage is proven for every channel.
	return false;
}

static bool DirtyOverlapsRead(const GSTextureCache::Target& target, const GSVector4i& area)
{
	for (const GSDirtyRect& dirty : target.m_dirty)
	{
		if (!dirty.GetDirtyRect(target.m_TEX0, false).rintersect(area).rempty())
		{
			return true;
		}
	}
	return false;
}

// Retrieve GPU data for GS memory reads.
// Called each time you want to read from the GS memory.
// full_flush is set when it's a Local->Local stransfer and both src and destination are the same.
void GSTextureCache::InvalidateLocalMem(const GSOffset& off, const GSVector4i& r, bool full_flush)
{
	const u32 bp = off.bp();
	const u32 psm = off.psm();
	[[maybe_unused]] const u32 bw = off.bw();
	const u32 read_start = GSLocalMemory::m_psm[psm].info.startBlockAt(r.x, r.y, bp, bw);
	const u32 read_end = GSLocalMemory::m_psm[psm].info.endBlockBefore(r.z, r.w, bp, bw);

	GL_CACHE("TC: InvalidateLocalMem off(0x%x, %u, %s) r(%d, %d => %d, %d)",
		bp,
		bw,
		GSUtil::GetPSMName(psm),
		r.x,
		r.y,
		r.z,
		r.w);

	// Could be reading Z24/32 back as CT32 (Gundam Battle Assault 3)
	if (GSLocalMemory::m_psm[psm].bpp >= 16)
	{
		if (GSConfig.HWDownloadMode > GSHardwareDownloadMode::EnabledForceFull)
		{
			DevCon.Error("TC: Skipping depth readback of %ux%u @ %u,%u", r.width(), r.height(), r.left, r.top);
			return;
		}

		bool z_found = false;

		if (!GSConfig.UserHacks_DisableDepthSupport)
		{
			const FastList<Target*>& dss = m_dst[DepthStencil];
			for (FastListReverseIterator<Target*> it = dss.rbegin(); it != dss.rend(); ++it) // Iterate targets from LRU to MRU.
			{
				Target* const t = *it;

				if (t->m_32_bits_fmt && t->m_TEX0.PSM > PSMZ24)
				{
					t->m_TEX0.PSM = PSMZ32;
				}

				// Check the offset of the read, if they're not pointing at or inside this texture, it's probably not what we want.
				//const bool expecting_this_tex = ((bp <= t->m_TEX0.TBP0 && read_start >= t->m_TEX0.TBP0) || bp >= t->m_TEX0.TBP0) && read_end <= t->m_end_block;
				const bool bpp_match = GSLocalMemory::m_psm[t->m_TEX0.PSM].bpp == GSLocalMemory::m_psm[psm].bpp &&
				                       ((GSUtil::GetChannelMask(psm) & GSUtil::GetChannelMask(t->m_TEX0.PSM)) != 0u);
				const u32 page_mask = GS_BLOCKS_PER_PAGE - 1u;
				const bool expecting_this_tex = bpp_match && (((read_start & ~page_mask) == t->m_TEX0.TBP0) || (bp >= t->m_TEX0.TBP0 && ((read_end + page_mask) & ~page_mask) <= ((t->m_end_block + page_mask) & ~page_mask)));
				if (!expecting_this_tex)
				{
					continue;
				}

				t->readbacks_since_draw++;

				const GSVector2i page_size = GSLocalMemory::m_psm[t->m_TEX0.PSM].pgs;
				const bool can_translate = CanTranslate(bp, bw, psm, r, t->m_TEX0.TBP0, t->m_TEX0.PSM, t->m_TEX0.TBW);
				const bool swizzle_match = GSLocalMemory::m_psm[psm].depth == GSLocalMemory::m_psm[t->m_TEX0.PSM].depth;
				// Calculate the rect offset if the BP doesn't match.
				GSVector4i targetr = {};
				const bool require_full_readback = full_flush || GSConfig.HWDownloadMode == GSHardwareDownloadMode::EnabledForceFull ||
				                                   t->readbacks_since_draw > 1 || !can_translate;
				if (require_full_readback)
				{
					targetr = t->m_drawn_since_read;
				}
				else
				{
					if (swizzle_match)
					{
						targetr = TranslateAlignedRectByPage(t, bp, psm, bw, r, true);
					}
					else
					{
						// If it's not page aligned, grab the whole pages it covers, to be safe.
						GSVector4i new_rect = r;

						if (GSLocalMemory::m_psm[psm].bpp != GSLocalMemory::m_psm[t->m_TEX0.PSM].bpp)
						{
							const GSVector2i dst_page_size = GSLocalMemory::m_psm[psm].pgs;
							new_rect = GSVector4i(new_rect.x / page_size.x, new_rect.y / page_size.y, (new_rect.z + (page_size.x - 1)) / page_size.x, (new_rect.w + (page_size.y - 1)) / page_size.y);
							new_rect = GSVector4i(new_rect.x * dst_page_size.x, new_rect.y * dst_page_size.y, new_rect.z * dst_page_size.x, new_rect.w * dst_page_size.y);
						}
						else
						{
							new_rect = new_rect.ralign<Align_Outside>(page_size);
						}
						if (new_rect.eq(GSVector4i::zero()))
						{

							SurfaceOffsetKey sok;
							sok.elems[0].bp = bp;
							sok.elems[0].bw = bw;
							sok.elems[0].psm = psm;
							sok.elems[0].rect = r;
							sok.elems[1].bp = t->m_TEX0.TBP0;
							sok.elems[1].bw = t->m_TEX0.TBW;
							sok.elems[1].psm = t->m_TEX0.PSM;
							sok.elems[1].rect = t->m_valid;

							new_rect = ComputeSurfaceOffset(sok).b2a_offset;
						}
						const u32 aligned_base_block = Common::AlignDown(bp, GS_BLOCKS_PER_PAGE);
						targetr = TranslateAlignedRectByPage(t, aligned_base_block, psm, bw, new_rect, true);
					}
				}

				const GSVector4i draw_rect = (t->readbacks_since_draw > 1) ? t->m_drawn_since_read : targetr.rintersect(t->m_drawn_since_read);
				const GSVector4i dirty_rect = t->m_dirty.GetTotalRect(t->m_TEX0, t->m_unscaled_size);

				// Getaway (J) stores a Z texture at 0x2800 which it uses and the next frame it stores the reflection map in
				// 0x2800, so this will misdetect. So if it's not expecting a Z, check for RT's too.
				z_found = read_start >= t->m_TEX0.TBP0 && read_end <= t->m_end_block && GSLocalMemory::m_psm[psm].depth == GSLocalMemory::m_psm[t->m_TEX0.PSM].depth;

				// Recently made this section dirty, no need to read it.
				if (z_found && draw_rect.rintersect(dirty_rect).eq(draw_rect) && DirtyCoversRead(*t, draw_rect, GSUtil::GetChannelMask(psm)))
				{
					return;
				}

				if (t->m_drawn_since_read.eq(GSVector4i::zero()))
				{
					if (z_found && draw_rect.rintersect(t->m_valid).eq(draw_rect))
					{
						return;
					}
					else
					{
						continue;
					}
				}

				if (!draw_rect.rempty())
				{
					// The draw rect and read rect overlap somewhat, we should update the target before downloading it.
					if (t->m_TEX0.TBP0 == bp && DirtyOverlapsRead(*t, draw_rect))
					{
						t->Update();
					}

					if (Read(t, draw_rect) && draw_rect.rintersect(t->m_drawn_since_read).eq(t->m_drawn_since_read))
					{
						t->m_drawn_since_read = GSVector4i::zero();
					}
				}
			}
		}
		if (z_found)
		{
			return;
		}
	}

	// Games of note that use this for various effects/transfers which may cause problems.
	// Silent Hill Shattered Memories
	// Chaos Legion
	// Busin 0: Wizardry Alternative
	// Kingdom Hearts 2
	// Final Fantasy X
	// Dark Cloud 2
	// Dog's Life
	// SOCOM 2
	// Fatal Frame series
	const FastList<Target*>& rts = m_dst[RenderTarget];

	for (int pass = 0; pass < 2; pass++)
	{
		for (FastListReverseIterator<Target*> it = rts.rbegin(); it != rts.rend(); ++it) // Iterate targets from LRU to MRU.
		{
			Target* const t = *it;

			const bool exact_bp = t->m_TEX0.TBP0 == bp;
			// pass 0 == Exact match, pass 1 == partial match
			if (pass == 0)
			{
				// Check exact match first
				const bool bpp_match = GSLocalMemory::m_psm[t->m_TEX0.PSM].bpp == GSLocalMemory::m_psm[psm].bpp &&
				                       ((GSUtil::GetChannelMask(psm) & GSUtil::GetChannelMask(t->m_TEX0.PSM)) != 0u);
				const u32 page_mask = GS_BLOCKS_PER_PAGE - 1u;
				const bool exact_mem_match = (read_start & ~page_mask) == (t->m_TEX0.TBP0 & ~page_mask) && ((read_end + (page_mask - 1)) & ~page_mask) <= t->m_end_block;
				const bool expecting_this_tex = exact_mem_match || (bpp_match && bw == t->m_TEX0.TBW && (((read_start & ~page_mask) == t->m_TEX0.TBP0) || (bp >= t->m_TEX0.TBP0 && ((read_end + page_mask) & ~page_mask) <= ((t->m_end_block + page_mask) & ~page_mask))));

				if (!expecting_this_tex)
				{
					continue;
				}
			}
			else
			{
				// Check loose matches if we still haven't got all the data.
				const bool expecting_this_tex = t->Overlaps(bp, bw, psm, r);

				if (!expecting_this_tex || !GSUtil::HasSharedBits(psm, t->m_TEX0.PSM))
				{
					continue;
				}
			}

			t->readbacks_since_draw++;

			const GSVector2i page_size = GSLocalMemory::m_psm[t->m_TEX0.PSM].pgs;
			const bool can_translate = CanTranslate(bp, bw, psm, r, t->m_TEX0.TBP0, t->m_TEX0.PSM, t->m_TEX0.TBW);
			const bool swizzle_match = GSLocalMemory::m_psm[psm].depth == GSLocalMemory::m_psm[t->m_TEX0.PSM].depth;
			// Calculate the rect offset if the BP doesn't match.
			GSVector4i targetr = {};
			const bool require_full_readback = full_flush || t->readbacks_since_draw > 1 || !can_translate;
			if (require_full_readback)
			{
				targetr = t->m_drawn_since_read;
			}
			else
			{
				if (swizzle_match)
				{
					if (exact_bp && GSUtil::HasSameSwizzleBits(psm, t->m_TEX0.PSM) && bw == t->m_TEX0.TBW)
					{
						targetr = r;
					}
					else
					{
						targetr = TranslateAlignedRectByPage(t, bp, psm, bw, r, true);
					}
				}
				else
				{
					// If it's not page aligned, grab the whole pages it covers, to be safe.
					GSVector4i new_rect = r;

					if (GSLocalMemory::m_psm[psm].bpp != GSLocalMemory::m_psm[t->m_TEX0.PSM].bpp)
					{
						const GSVector2i dst_page_size = GSLocalMemory::m_psm[psm].pgs;
						new_rect = GSVector4i(new_rect.x / page_size.x, new_rect.y / page_size.y, (new_rect.z + (page_size.x - 1)) / page_size.x, (new_rect.w + (page_size.y - 1)) / page_size.y);
						new_rect = GSVector4i(new_rect.x * dst_page_size.x, new_rect.y * dst_page_size.y, new_rect.z * dst_page_size.x, new_rect.w * dst_page_size.y);
					}
					else
					{
						new_rect = new_rect.ralign<Align_Outside>(page_size);
					}
					if (new_rect.eq(GSVector4i::zero()))
					{

						SurfaceOffsetKey sok;
						sok.elems[0].bp = bp;
						sok.elems[0].bw = bw;
						sok.elems[0].psm = psm;
						sok.elems[0].rect = r;
						sok.elems[1].bp = t->m_TEX0.TBP0;
						sok.elems[1].bw = t->m_TEX0.TBW;
						sok.elems[1].psm = t->m_TEX0.PSM;
						sok.elems[1].rect = t->m_valid;

						new_rect = ComputeSurfaceOffset(sok).b2a_offset;
					}
					const u32 aligned_base_block = Common::AlignDown(bp, GS_BLOCKS_PER_PAGE);
					targetr = TranslateAlignedRectByPage(t, aligned_base_block, psm, bw, new_rect, true);
				}
			}

			if (t->m_drawn_since_read.eq(GSVector4i::zero()))
			{
				if (targetr.rintersect(t->m_valid).eq(targetr) && exact_bp)
				{
					return;
				}
				else
				{
					continue;
				}
			}

			const GSVector4i dirty_rect = t->m_dirty.GetTotalRect(t->m_TEX0, t->m_unscaled_size);
			// Recently made this section dirty, no need to read it.
			if (targetr.rintersect(dirty_rect).eq(targetr) && DirtyCoversRead(*t, targetr, GSUtil::GetChannelMask(psm)))
			{
				if (exact_bp)
				{
					return;
				}
				else
				{
					continue;
				}
			}

			// Need to check the drawn area first.
			// Shadow Hearts From the New World tries to double buffer, then because we don't support rendering inside an RT, it makes a new one.
			// This makes sure any misdetection doesn't accidentally break the drawn area or skip download completely.
			targetr = targetr.rintersect(t->m_drawn_since_read);

			if (!targetr.rempty())
			{
				// Skip only when local writes cover every requested page.
				if (!t->m_dirty.empty())
				{
					bool only_in_dirty_area = true;
					off.pageLooperForRect(r).loopPagesWithBreak([t, &dirty_rect, &only_in_dirty_area, channels = GSUtil::GetChannelMask(psm)](u32 page) {
						const GSVector4i page_rect = GSLocalMemory::GetRectForPageOffset(t->m_TEX0.TBP0,
							page * GS_BLOCKS_PER_PAGE, t->m_TEX0.TBW, t->m_TEX0.PSM);
						if (!dirty_rect.rintersect(page_rect).eq(page_rect) || !DirtyCoversRead(*t, page_rect, channels))
						{
							only_in_dirty_area = false;
							return false;
						}
						return true;
					});

					if (only_in_dirty_area)
					{
						if (exact_bp)
						{
							return;
						}
						else
						{
							continue;
						}
					}
				}

				if (GSConfig.HWDownloadMode > GSHardwareDownloadMode::EnabledForceFull)
				{
					DevCon.Error("TC: Skipping depth readback of %ux%u @ %u,%u", targetr.width(), targetr.height(), targetr.left, targetr.top);
					continue;
				}

				// The draw rect and read rect overlap somewhat, we should update the target before downloading it.
				if (exact_bp && DirtyOverlapsRead(*t, targetr))
				{
					t->Update();
				}

				if (!Read(t, targetr))
				{
					// Keep the region pending. An exact match still owns these
					// pages, so an older overlapping target must not replace it.
					if (exact_bp && read_end <= t->m_end_block)
					{
						return;
					}
					continue;
				}

				// Try to cut down how much we read next, if we can.
				// Fatal Frame reads in vertical strips, SOCOM 2 does horizontal, so we can handle that below.
				if (t->m_drawn_since_read.rintersect(targetr).eq(t->m_drawn_since_read))
				{
					t->m_drawn_since_read = GSVector4i::zero();
				}
				else if (targetr.xzxz().eq(t->m_drawn_since_read.xzxz()) && targetr.w >= t->m_drawn_since_read.y)
				{
					if (targetr.y <= t->m_drawn_since_read.y)
					{
						t->m_drawn_since_read.y = targetr.w;
					}
					else if (targetr.w >= t->m_drawn_since_read.w)
					{
						t->m_drawn_since_read.w = targetr.y;
					}
				}
				else if (targetr.ywyw().eq(t->m_drawn_since_read.ywyw()) && targetr.z >= t->m_drawn_since_read.x)
				{
					if (targetr.x <= t->m_drawn_since_read.x)
					{
						t->m_drawn_since_read.x = targetr.z;
					}
					else if (targetr.z >= t->m_drawn_since_read.z)
					{
						t->m_drawn_since_read.z = targetr.x;
					}
				}

				if (exact_bp && read_end <= t->m_end_block)
				{
					return;
				}
			}
		}
	}
}

bool GSTextureCache::Move(u32 SBP, u32 SBW, u32 SPSM, int sx, int sy, u32 DBP, u32 DBW, u32 DPSM, int dx, int dy, int w, int h)
{
	if (SBP == DBP && SPSM == DPSM && !GSLocalMemory::m_psm[SPSM].depth && ShuffleMove(SBP, SBW, SPSM, sx, sy, dx, dy, w, h))
	{
		return true;
	}

	if (SPSM == DPSM && SBW == 1u && SBW == DBW)
	{
		const PageMoveParams page_move_params{
			.source_base_block = SBP,
			.destination_base_block = DBP,
			.buffer_width = SBW,
			.pixel_storage_mode = SPSM,
			.source_rect = GSVector4i(sx, sy, sx + w, sy + h),
			.destination_rect = GSVector4i(dx, dy, dx + w, dy + h),
		};
		if (PageMove(page_move_params))
		{
			return true;
		}
	}

	const bool alpha_only = SPSM == PSMT8H && SPSM == DPSM;

	// TODO: In theory we could do channel swapping on the GPU, but we haven't found anything which needs it so far.
	// Not even going to go down the rabbit hole of palette formats on the GPU.. We shouldn't have any targets with P4/P8 anyway.
	const GSLocalMemory::psm_t& spsm_s = GSLocalMemory::m_psm[SPSM];
	const GSLocalMemory::psm_t& dpsm_s = GSLocalMemory::m_psm[DPSM];
	if (GSLocalMemory::m_psm[SPSM].bpp != GSLocalMemory::m_psm[DPSM].bpp || ((spsm_s.pal + dpsm_s.pal) != 0 && !alpha_only))
	{
		GL_CACHE("TC: Skipping HW move from 0x%X to 0x%X with SPSM=%s DPSM=%s", SBP, DBP, GSUtil::GetPSMName(SPSM), GSUtil::GetPSMName(DPSM));
		return false;
	}

	bool req_resize = false;

	// Save for later in case of page copy.
	const u32 start_SBP = SBP;
	const u32 start_DBP = DBP;

	if (m_expected_src_bp == static_cast<int>(SBP) && m_expected_dst_bp == static_cast<int>(DBP))
	{
		// Get the new position so we can work out the offset.
		const int source_buffer_width = static_cast<int>(SBW) * 64;
		GSVector4i rect_offset = TranslateAlignedRectByPage(m_remembered_src_bp, m_remembered_src_bp + 1, SBW, SPSM, GSVector4i(0, 0, source_buffer_width, dy + h), SBP, SPSM, SBW, GSVector4i(sx, sy, sx + w, sy + h), false);
		rect_offset.x = rect_offset.x - sx;
		rect_offset.y = rect_offset.y - sy;
		sx += rect_offset.x;
		sy += rect_offset.y;
		dx += rect_offset.x;
		dy += rect_offset.y;
		req_resize = true;
		GL_INS("TC: Detected striped move, realigning from SBP %x->%x DBP %x->%x", SBP, m_remembered_src_bp, DBP, m_remembered_dst_bp);

		SBP = m_remembered_src_bp;
		DBP = m_remembered_dst_bp;
	}

	m_expected_src_bp = -1;
	m_remembered_src_bp = -1;
	m_expected_dst_bp = -1;
	m_remembered_dst_bp = -1;

	// Look for an exact match on the targets.
	const ExactTargetLookupParams source_lookup_params{
		.base_block = SBP,
		.buffer_width = SBW,
		.target_type = spsm_s.depth ? DepthStencil : RenderTarget,
		.range_end_block = SBP,
	};
	const ExactTargetLookupParams destination_lookup_params{
		.base_block = DBP,
		.buffer_width = DBW,
		.target_type = dpsm_s.depth ? DepthStencil : RenderTarget,
		.range_end_block = DBP,
	};
	Target* const src = GetExactTarget(source_lookup_params);
	Target* dst = GetExactTarget(destination_lookup_params);

	if (alpha_only && (!dst || GSLocalMemory::m_psm[dst->m_TEX0.PSM].bpp != 32))
	{
		return false;
	}

	// Beware of the case where a game might create a larger texture by moving a bunch of chunks around.
	if (dst && DBP == SBP && dy > dst->m_unscaled_size.y)
	{
		const u32 page_row = static_cast<u32>(dy / GSLocalMemory::m_psm[dst->m_TEX0.PSM].pgs.y);
		const u32 new_DBP = DBP + (page_row * DBW * GS_BLOCKS_PER_PAGE);

		dst = nullptr;

		DBP = new_DBP;
		dy = 0;

		const ExactTargetLookupParams resized_destination_lookup_params{
			.base_block = DBP,
			.buffer_width = DBW,
			.target_type = dpsm_s.depth ? DepthStencil : RenderTarget,
			.range_end_block = DBP,
		};
		dst = GetExactTarget(resized_destination_lookup_params);
	}

	// Beware of the case where a game might create a larger texture by moving a bunch of chunks around.
	// We use dx/dy == 0 and the TBW check as a safeguard to make sure these go through to local memory.
	// We can also recreate the target if it's previously been created in the height cache with a valid size.
	// Good test case for this is the Xenosaga I cutscene transitions, or Gradius V.
	const HeightCacheLookupParams height_cache_lookup_params{
		.base_block = DBP,
		.buffer_width = DBW,
		.pixel_storage_mode = DPSM,
		.maximum_age = 10u,
	};
	if (src && !dst && ((((dx == 0 && dy == 0) || (dx == sx && dy == sy && DBW == src->m_TEX0.TBW)) && ((static_cast<u32>(w) + 63) / 64) <= DBW) || HasTargetInHeightCache(height_cache_lookup_params)))
	{
		GIFRegTEX0 new_TEX0 = {};
		new_TEX0.TBP0 = DBP;
		new_TEX0.TBW = DBW;
		new_TEX0.PSM = DPSM;

		const GSVector2i target_size = (dx == 0 && dy == 0) ? GetTargetSize(DBP, DBW, DPSM, Common::AlignUpPow2(w, 64), h) : GSVector2i(src->m_valid.z, src->m_valid.w);
		dst = LookupDrawTarget(new_TEX0, target_size, src->m_scale, src->m_type);
		if (!dst)
		{
			const TargetCreateParams target_create_params{
				.texture_register = new_TEX0,
				.unscaled_size = target_size,
				.scale = src->m_scale,
				.target_type = GSLocalMemory::m_psm[DPSM].depth,
				.clear = true,
			};
			dst = Target::Create(target_create_params);
			if (!dst) [[unlikely]]
			{
				return false;
			}
		}
		else // Expand if necessary (Silent hill 4 takes an old target which is smaller).
		{
			req_resize = true;

			// If it was matched to an old target, make sure to clear the other type and update its information.
			// Also update information if the buffer width of the new data is larger than the existing target.
			if (dst->m_was_dst_matched || static_cast<u32>(Common::AlignUpPow2(w, 64) / GSLocalMemory::m_psm[new_TEX0.PSM].pgs.x) > dst->m_TEX0.TBW)
			{
				dst->m_TEX0 = new_TEX0;
			}
		}

		dst->UpdateValidity(GSVector4i(dx, dy, dx + w, dy + h));
		dst->OffsetHack_modxy = src->OffsetHack_modxy;
	}

	if (!src)
	{
		return false;
	}

	if (!dst)
	{
		return false;
	}

	if (src->m_scale != dst->m_scale)
	{
		return false;
	}

	if (GSConfig.UserHacks_TargetPageRearranging && DBW > 1u && dst->m_TEX0.TBW != DBW)
	{
		dst->RearrangeTarget(DBW);
	}

	// If we have an offset, adjust the base positions
	if (src->m_TEX0.TBP0 != SBP)
	{
		const GSVector4i offset = TranslateAlignedRectByPage(src, SBP, SPSM, SBW, GSVector4i(0, 1).xxyy(), false);

		sx += offset.x;
		sy += offset.y;
	}

	if (dst->m_TEX0.TBP0 != DBP)
	{
		const GSVector4i offset = TranslateAlignedRectByPage(dst, DBP, DPSM, DBW, GSVector4i(0, 1).xxyy(), false);

		dx += offset.x;
		dy += offset.y;
		req_resize = true;
	}

	// Scale coordinates.
	const float scale = src->m_scale;
	const int scaled_sx = static_cast<int>(static_cast<float>(sx) * scale);
	const int scaled_sy = static_cast<int>(static_cast<float>(sy) * scale);
	const int scaled_dx = static_cast<int>(static_cast<float>(dx) * scale);
	const int scaled_dy = static_cast<int>(static_cast<float>(dy) * scale);
	const int scaled_w = static_cast<int>(static_cast<float>(w) * scale);
	const int scaled_h = static_cast<int>(static_cast<float>(h) * scale);

	// The source isn't in our texture, otherwise it could falsely expand the texture causing a misdetection later, which then renders black.
	if ((scaled_sx + scaled_w) > src->m_texture->GetWidth() || (scaled_sy + scaled_h) > src->m_texture->GetHeight())
	{
		return false;
	}

	if (req_resize)
	{
		const GSVector2i target_size = GetTargetSize(DBP, DBW, DPSM, Common::AlignUpPow2(dx + w, 64), dy + h);
		const GSVector2i resized_target_size = GSVector2i(
			std::max(dst->m_unscaled_size.x, target_size.x), std::max(dst->m_unscaled_size.y, target_size.y));
		dst->ResizeTexture({.unscaled_size = resized_target_size});
	}
	// We don't want to copy "old" data that the game has overwritten with writes,
	// so flush any overlapping dirty area.
	src->UpdateIfDirtyIntersects(GSVector4i(sx, sy, sx + w, sy + h));

	// The main point of HW moves is so GPU data can get used as sources. If we don't flush all writes,
	// we're not going to be able to use it as a source.
	dst->Update();

	// Invalidate any opposite targets.
	g_texture_cache->InvalidateVideoMemType(GSTextureCache::DepthStencil - dst->m_type, dst->m_TEX0.TBP0);

	// Expand the target when we used a more conservative size.
	const int required_dh = scaled_dy + scaled_h;
	if ((scaled_dx + scaled_w) <= dst->m_texture->GetWidth() && required_dh > dst->m_texture->GetHeight())
	{
		int new_height = dy + h;
		if (new_height > GSRendererHW::MAX_FRAMEBUFFER_HEIGHT)
		{
			return false;
		}

		// Align height to page size, that way we don't do too many small resizes (Dark Cloud).
		new_height = Common::AlignUpPow2(new_height, static_cast<unsigned>(GSLocalMemory::m_psm[DPSM].bs.y));

		// We don't recycle the old texture here, because the height cache will track the new size,
		// so the old size won't get created again.
		GL_INS("TC: Resize %dx%d target to %dx%d for move", dst->m_unscaled_size.x, dst->m_unscaled_size.y, dst->m_unscaled_size.x, new_height);
		GetTargetSize(DBP, DBW, DPSM, 0, new_height);

		if (!dst->ResizeTexture({
				.unscaled_size = GSVector2i(dst->m_unscaled_size.x, new_height),
				.old_texture_disposition = TargetOldTextureDisposition::Delete,
			}))
		{
			// Resize failed, probably ran out of VRAM, better luck next time. Fall back to CPU.
			// We injected the new height into the cache, so hopefully won't happen again.
			return false;
		}
	}

	// Make sure the copy doesn't go out of bounds (it shouldn't).
	if ((scaled_dx + scaled_w) > dst->m_texture->GetWidth() || (scaled_dy + scaled_h) > dst->m_texture->GetHeight())
	{
		return false;
	}
	GL_CACHE("TC: HW Move after draw %lld 0x%x[BW:%u PSM:%s] to 0x%x[BW:%u PSM:%s] <%d,%d->%d,%d> -> <%d,%d->%d,%d>", GSState::s_n, SBP, SBW,
		GSUtil::GetPSMName(SPSM), DBP, DBW, GSUtil::GetPSMName(DPSM), sx, sy, sx + w, sy + h, dx, dy, dx + w, dy + h);

	const bool cover_whole_target = dst->m_type == RenderTarget && GSVector4i(dx, dy, dx + w, dy + h).rintersect(dst->m_valid).eq(dst->m_valid);
	if (!cover_whole_target)
	{
		src->UnscaleRTAlpha();
		dst->UnscaleRTAlpha();
	}

	// If the copies overlap, this is a validation error, so we need to copy to a temporary texture first.
	// Direct3D11 can't do partial depth copies so use a blit shader copy instead.
	// Direct3D12 can do partial depth copies but only with ProgrammableSamplePositions tier 1 so use blit shader copy instead.
	// Direct3D11/12 can't copy to the same texture it's reading from (except potentially with enhanced barriers with D3D12).
	// Performance is about the same between a gpu and shader copy so just always use shader copy to reduce complexity.
	const GSRendererType renderer = GSGetCurrentRenderer();
	const bool renderer_is_directx = IsDirectXRenderer(renderer);
	if (SBP == DBP && (!(GSVector4i(sx, sy, sx + w, sy + h).rintersect(GSVector4i(dx, dy, dx + w, dy + h))).rempty() || renderer_is_directx))
	{
		GSTexture* const tmp_texture = g_gs_device->CreateCompatible(src->m_texture, false);
		if (!tmp_texture)
		{
			Console.Error("(HW Move) Failed to allocate temporary %dx%d texture on HW move", w, h);
			return false;
		}

		if (tmp_texture->IsDepthLike())
		{
			const GSVector4 src_rect = GSVector4(scaled_sx, scaled_sy, scaled_sx + scaled_w, scaled_sy + scaled_h);
			const GSVector4 tmp_rect = src_rect / (GSVector4(tmp_texture->GetSize()).xyxy());
			const GSVector4 dst_rect = GSVector4(scaled_dx, scaled_dy, (scaled_dx + scaled_w), (scaled_dy + scaled_h));
			g_gs_device->StretchRectAuto(src->m_texture, tmp_rect, tmp_texture, src_rect, Nearest);
			g_gs_device->StretchRectAuto(tmp_texture, tmp_rect, dst->m_texture, dst_rect, Nearest);
		}
		else
		{
			if (SPSM == PSMT8H && SPSM == DPSM)
			{
				const GSVector4 src_rect = GSVector4(scaled_sx, scaled_sy, scaled_sx + scaled_w, scaled_sy + scaled_h);
				const GSVector4 tmp_rect = src_rect / (GSVector4(tmp_texture->GetSize()).xyxy());
				const GSVector4 dst_rect = GSVector4(scaled_dx, scaled_dy, (scaled_dx + scaled_w), (scaled_dy + scaled_h));
				g_gs_device->StretchRectAutoMask(src->m_texture, tmp_rect, tmp_texture, src_rect, false, false, false, true);
				g_gs_device->StretchRectAutoMask(tmp_texture, tmp_rect, dst->m_texture, dst_rect, false, false, false, true);
			}
			else
			{
				const GSVector4i src_rect = GSVector4i(scaled_sx, scaled_sy, scaled_sx + scaled_w, scaled_sy + scaled_h);
				// Fast memcpy()-like path for color targets.
				g_gs_device->CopyRect(src->m_texture, tmp_texture, src_rect, scaled_sx, scaled_sy);
				g_gs_device->CopyRect(tmp_texture, dst->m_texture, src_rect, scaled_dx, scaled_dy);
			}
		}

		g_gs_device->Recycle(tmp_texture);
	}
	else
	{
		const GSVector4 scaled_src_rect = GSVector4(scaled_sx, scaled_sy, scaled_sx + scaled_w, scaled_sy + scaled_h);
		const GSVector4 src_rect = scaled_src_rect / (GSVector4(src->m_texture->GetSize()).xyxy());
		if (SPSM == PSMT8H && SPSM == DPSM)
		{
			const GSVector4 dst_rect = GSVector4(scaled_dx, scaled_dy, (scaled_dx + scaled_w), (scaled_dy + scaled_h));
			g_gs_device->StretchRectAutoMask(src->m_texture, src_rect, dst->m_texture, dst_rect, false, false, false, true);
		}
		else if (src->m_type != dst->m_type)
		{
			g_gs_device->StretchRectAuto(src->m_texture, src_rect, dst->m_texture, scaled_src_rect,
				Nearest, dpsm_s.trbpp == 16 ? 16 : 32, dpsm_s.trbpp);
		}
		else if (src->m_texture->IsDepthLike())
		{
			const GSVector4 dst_rect = GSVector4(scaled_dx, scaled_dy, (scaled_dx + scaled_w), (scaled_dy + scaled_h));
			g_gs_device->StretchRectAuto(src->m_texture, src_rect, dst->m_texture, dst_rect, Nearest);
		}
		else
		{
			g_gs_device->CopyRect(src->m_texture, dst->m_texture, static_cast<GSVector4i>(scaled_src_rect), scaled_dx, scaled_dy);
		}
	}

	// You'd think we'd update to use the source valid bits, but it's not, because it might be copying some data which was uploaded and dirtied the target.
	// An example of this is Cross Channel - To All People where it renders a picture with 0x7f000000 FBMSK at 0x1180, which was all cleared to black on boot,
	// Then it moves it to 0x2e80, where some garbage has been loaded underneath, so we can't assume that's the only valid data.
	// We need to be cautious of the validity of the channels vs the format it's using, you don't want to set the alpha to true if it's only copying RGB.
	const u32 destination_channel_mask = GSUtil::GetChannelMask(DPSM);
	const bool copies_rgb = (destination_channel_mask & 0x7u) != 0u;
	const bool copies_alpha = (destination_channel_mask & 0x8u) != 0u;
	if (copies_rgb)
	{
		dst->m_valid_rgb |= src->m_valid_rgb;
	}

	if (copies_alpha)
	{
		if (DPSM != PSMT4HH)
		{
			dst->m_valid_alpha_low |= src->m_valid_alpha_low;
		}
		if (DPSM != PSMT4HL)
		{
			dst->m_valid_alpha_high |= src->m_valid_alpha_high;
		}
		dst->m_alpha_max = src->m_alpha_max;
		dst->m_alpha_min = src->m_alpha_min;
		dst->m_alpha_range |= src->m_alpha_range;
	}

	constexpr u32 low_page_pattern = 0x0f0fu;
	constexpr u32 high_page_pattern = 0xf0f0u;
	const u32 page_mask = GSLocalMemory::IsPageAlignedMasked(src->m_TEX0.PSM, GSVector4i(sx, sy, sx + w, sy + h));
	const bool matches_low_page_pattern = (page_mask & low_page_pattern) == low_page_pattern;
	const bool matches_high_page_pattern = (page_mask & high_page_pattern) == high_page_pattern;
	const GSVector2i page_size = GSLocalMemory::m_psm[src->m_TEX0.PSM].pgs;
	const bool matches_page_dimension = w == page_size.x || h == page_size.y;
	if ((matches_low_page_pattern || matches_high_page_pattern) && matches_page_dimension)
	{
		// Page copy
		if (w == page_size.x && h == page_size.y)
		{
			const u32 expected_source_block = start_SBP + GS_BLOCKS_PER_PAGE;
			const u32 expected_destination_block = start_DBP + GS_BLOCKS_PER_PAGE;
			m_expected_src_bp = static_cast<int>(expected_source_block);
			m_expected_dst_bp = static_cast<int>(expected_destination_block);
		}
		// Vertical Strips.
		else if (w == page_size.x)
		{
			const u32 expected_source_block = GSLocalMemory::GetStartBlockAddress(src->m_TEX0.TBP0, src->m_TEX0.TBW, src->m_TEX0.PSM, GSVector4i(sx + w, 0, sx + w + w, h));
			const u32 expected_destination_block = GSLocalMemory::GetStartBlockAddress(dst->m_TEX0.TBP0, dst->m_TEX0.TBW, dst->m_TEX0.PSM, GSVector4i(dx + w, 0, dx + w + w, h));
			m_expected_src_bp = static_cast<int>(expected_source_block);
			m_expected_dst_bp = static_cast<int>(expected_destination_block);
		}
		// Horizontal Strips.
		else
		{
			const u32 expected_source_block = GSLocalMemory::GetStartBlockAddress(src->m_TEX0.TBP0, src->m_TEX0.TBW, src->m_TEX0.PSM, GSVector4i(0, sy + h, w, sy + h + h));
			const u32 expected_destination_block = GSLocalMemory::GetStartBlockAddress(dst->m_TEX0.TBP0, dst->m_TEX0.TBW, dst->m_TEX0.PSM, GSVector4i(0, dy + h, w, dy + h + h));
			m_expected_src_bp = static_cast<int>(expected_source_block);
			m_expected_dst_bp = static_cast<int>(expected_destination_block);
		}

		// Only check the source, the destination might need expanding.
		if (static_cast<u32>(m_expected_src_bp) < src->UnwrappedEndBlock() && static_cast<u32>(m_expected_src_bp) >= src->m_TEX0.TBP0)
		{
			m_remembered_src_bp = src->m_TEX0.TBP0;
			m_remembered_dst_bp = dst->m_TEX0.TBP0;
		}
		else // If the expected BP is not inside the source, don't bother
		{
			m_expected_src_bp = -1;
			m_remembered_src_bp = -1;
			m_expected_dst_bp = -1;
			m_remembered_dst_bp = -1;
		}
	}
	dst->UpdateValidity(GSVector4i(dx, dy, dx + w, dy + h));
	dst->UpdateDrawn(GSVector4i(dx, dy, dx + w, dy + h));

	if (cover_whole_target)
	{
		dst->m_rt_alpha_scale = src->m_rt_alpha_scale;
	}

	// Invalidate any sources that overlap with the target (since they're now stale).
	InvalidateVideoMem(g_gs_renderer->m_mem.GetOffset(DBP, DBW, DPSM), GSVector4i(dx, dy, dx + w, dy + h), false);
	CombineAlignedInsideTargets(dst);
	return true;
}

bool GSTextureCache::ShuffleMove(u32 BP, u32 BW, u32 PSM, int sx, int sy, int dx, int dy, int w, int h)
{
	// What are we doing here? Final Fantasy XII uses moves to copy the contents of the RG channels to the BA channels,
	// by rendering in PSMCT32, and doing a PSMCT16 move with an 8x0 offset on the destination. This effectively reads
	// from the original red/green channels, and writes to the blue/alpha channels. Who knows why they did it this way,
	// when they could've used sprites, but it means that they had to offset the block pointer for each move. So, we
	// need to use tex-in-rt here to figure out what the offset into the original PSMCT32 texture was, and HLE the move.
	if (PSM != PSMCT16)
	{
		return false;
	}

	GL_CACHE("TC: Trying ShuffleMove: BP=%04X BW=%u PSM=%u SX=%d SY=%d DX=%d DY=%d W=%d H=%d", BP, BW, PSM, sx, sy, dx, dy, w, h);

	Target* tgt = nullptr;
	for (Target* const t : m_dst[RenderTarget])
	{
		if (t->m_TEX0.PSM == PSMCT32 && BP >= t->m_TEX0.TBP0 && BP <= t->m_end_block)
		{
			const SurfaceOffsetKeyElem source_key = {
				.psm = PSM,
				.bp = BP,
				.bw = BW,
				.rect = GSVector4i(sx, sy, sx + w, sy + h),
			};
			const SurfaceOffset so = ComputeSurfaceOffset(source_key, t);
			if (so.is_valid)
			{
				tgt = t;
				GL_CACHE("TC: ShuffleMove: Surface offset %d,%d from BP %04X - %04X", so.b2a_offset.x, so.b2a_offset.y, BP, t->m_TEX0.TBP0);
				sx += so.b2a_offset.x;
				sy += so.b2a_offset.y;
				dx += so.b2a_offset.x;
				dy += so.b2a_offset.y;
				break;
			}
		}
	}
	if (!tgt)
	{
		GL_CACHE("TC: ShuffleMove: No target found");
		return false;
	}

	// Since we're only concerned with 32->16 shuffles, the difference should be 8x8 for this to work.
	const s32 diff_x = (dx - sx);
	if (std::abs(diff_x) != 8 || sy != dy)
	{
		GL_CACHE("TC: ShuffleMove: Difference is not 8 pixels");
		return false;
	}

	const bool read_ba = (diff_x < 0);
	const bool write_rg = (diff_x < 0);

	const GSVector4i bbox = write_rg ? GSVector4i(dx, dy, dx + w + 8, dy + h) : GSVector4i(sx, sy, sx + w + 8, sy + h);

	tgt->Update();
	tgt->UnscaleRTAlpha();

	GSHWDrawConfig& config = GSRendererHW::GetInstance()->BeginHLEHardwareDraw(tgt->m_texture, nullptr, tgt->m_scale, tgt->m_texture, tgt->m_scale, bbox);
	constexpr u8 red_green_color_mask = 0x3u;
	constexpr u8 blue_alpha_color_mask = 0xcu;
	config.colormask.wrgba = write_rg ? red_green_color_mask : blue_alpha_color_mask;
	const u32 process_ba_read_mode = read_ba ? 1u : 0u;
	const u32 process_rg_read_mode = !read_ba ? 1u : 0u;
	const u32 process_ba_write_mode = !write_rg ? 2u : 0u;
	const u32 process_rg_write_mode = write_rg ? 2u : 0u;
	config.ps.process_ba = process_ba_read_mode | process_ba_write_mode;
	config.ps.process_rg = process_rg_read_mode | process_rg_write_mode;
	config.ps.shuffle_across = true;
	config.ps.write_rg = write_rg;
	config.ps.shuffle = true;
	GSVector4 ta(GSVector4(0.0f, 128.0f));
	ta /= 255.0f;
	config.cb_ps.TA_MaxDepth_Af.x = ta.x;
	config.cb_ps.TA_MaxDepth_Af.y = ta.y;
	GSRendererHW::GetInstance()->EndHLEHardwareDraw(false);

	if (!write_rg)
	{
		// Because we don't know the new alpha value which came from green, just go full paranoid.
		tgt->m_alpha_min = 0;
		tgt->m_alpha_max = 255;
		tgt->m_alpha_range = true;
	}

	return true;
}

bool GSTextureCache::PageMove(const PageMoveParams& params)
{
	// Only supports 1-wide at the moment.
	pxAssert(params.buffer_width == 1u);

	const GSVector4i& source_rect = params.source_rect;
	const GSVector4i& destination_rect = params.destination_rect;
	if (!GSLocalMemory::IsPageAligned(params.pixel_storage_mode, source_rect) || !GSLocalMemory::IsPageAligned(params.pixel_storage_mode, destination_rect))
	{
		return false;
	}

	// How many pages are we dealing with?
	const GSVector2i& page_size = GSLocalMemory::m_psm[params.pixel_storage_mode].pgs;
	const u32 num_pages = (source_rect.height() / page_size.y) * params.buffer_width;
	const u32 source_page_offset = ((source_rect.y / page_size.y) * params.buffer_width) + (source_rect.x / page_size.x);
	const u32 source_block_end = params.source_base_block + (((source_page_offset + num_pages) * GS_BLOCKS_PER_PAGE) - 1u);
	const u32 destination_page_offset = ((destination_rect.y / page_size.y) * params.buffer_width) + (destination_rect.x / page_size.x);
	const u32 destination_block_end = params.destination_base_block + (((destination_page_offset + num_pages) * GS_BLOCKS_PER_PAGE) - 1u);
	pxAssert(num_pages > 0);
	GL_PUSH("TC: GSTextureCache::PageMove(): %u pages, with offset of %u src %u dst", num_pages, source_page_offset,
		destination_page_offset);

	// Find our targets.
	Target* source_target = nullptr;
	Target* destination_target = nullptr;
	for (int type = 0; type < 2; type++)
	{
		for (Target* const target : m_dst[type])
		{
			// We _could_ do compatible bits here maybe?
			if (target->m_TEX0.PSM != params.pixel_storage_mode)
			{
				continue;
			}

			// Check that the end block is in range. If it's not, we can't do this, and have to fall back to local memory.
			const u32 target_end_block = target->UnwrappedEndBlock();
			if (target->m_TEX0.TBP0 <= params.source_base_block && source_block_end <= target_end_block)
			{
				source_target = target;
			}
			if (target->m_TEX0.TBP0 <= params.destination_base_block && destination_block_end <= target_end_block)
			{
				destination_target = target;
			}

			if (source_target && destination_target)
			{
				break;
			}
		}

		if (source_target && destination_target)
		{
			break;
		}
	}
	if (!source_target || !destination_target)
	{
		GL_INS("TC: Targets not found.");
		return false;
	}

	// Double-check that we're not copying to a non-page-aligned target.
	if (((params.source_base_block - source_target->m_TEX0.TBP0) % GS_BLOCKS_PER_PAGE) != 0u || ((params.destination_base_block - destination_target->m_TEX0.TBP0) % GS_BLOCKS_PER_PAGE) != 0u)
	{
		GL_INS("TC: Effective SBP of %x or DBP of %x is not page aligned.", params.source_base_block - source_target->m_TEX0.TBP0, params.destination_base_block - destination_target->m_TEX0.TBP0);
		return false;
	}

	// We don't want to copy "old" data that the game has overwritten with writes,
	// so flush any overlapping dirty area.
	// We pass that this is an invalidation to the translate function just to get a rough rect, we don't care if it's slightly for an overlap check.
	source_target->UpdateIfDirtyIntersects(TranslateAlignedRectByPage(source_target, params.source_base_block, params.pixel_storage_mode, params.buffer_width, source_rect, true));

	// The main point of HW moves is so GPU data can get used as sources. If we don't flush all writes,
	// we're not going to be able to use it as a source.
	destination_target->Update();

	// Need to offset based on the target's actual BP.
	const u32 real_source_offset = ((params.source_base_block - source_target->m_TEX0.TBP0) / GS_BLOCKS_PER_PAGE) + source_page_offset;
	const u32 real_destination_offset = ((params.destination_base_block - destination_target->m_TEX0.TBP0) / GS_BLOCKS_PER_PAGE) + destination_page_offset;
	const CopyPagesParams copy_pages_params{
		.source_target = source_target,
		.source_buffer_width = source_target->m_TEX0.TBW,
		.source_page_offset = real_source_offset,
		.destination_target = destination_target,
		.destination_buffer_width = destination_target->m_TEX0.TBW,
		.destination_page_offset = real_destination_offset,
		.page_count = num_pages,
	};
	CopyPages(copy_pages_params);
	return true;
}

namespace
{
	// Keep small transfers local. The guest controls how many pages a transfer spans.
	template <size_t LocalCount>
	class PageRectangles
	{
	public:
		explicit PageRectangles(size_t count)
		{
			if (count > m_local.size())
			{
				m_extra = std::make_unique_for_overwrite<GSDevice::MultiStretchRect[]>(count);
			}
		}

		GSDevice::MultiStretchRect* data() { return m_extra ? m_extra.get() : m_local.data(); }

	private:
		std::array<GSDevice::MultiStretchRect, LocalCount> m_local;
		std::unique_ptr<GSDevice::MultiStretchRect[]> m_extra;
	};

	// Divide once for the first page, then advance in pixel units.
	struct PageCursor
	{
		GSVector2i pos;
		const int row_width;

		PageCursor(u32 page, u32 width, const GSVector2i& size)
			: pos(static_cast<int>(page % width) * size.x, static_cast<int>(page / width) * size.y)
			, row_width(static_cast<int>(width) * size.x)
		{
		}

		void Advance(const GSVector2i& size)
		{
			pos.x += size.x;
			if (pos.x == row_width)
			{
				pos.x = 0;
				pos.y += size.y;
			}
		}
	};
} // namespace

void GSTextureCache::CopyPages(const CopyPagesParams& params)
{
	const Target* const source_target = params.source_target;
	const Target* const destination_target = params.destination_target;
	GL_PUSH("TC: GSTextureCache::CopyPages(): %u pages at %x[eff %x] BW %u to %x[eff %x] BW %u", params.page_count,
		source_target->m_TEX0.TBP0, source_target->m_TEX0.TBP0 + params.source_page_offset, params.source_buffer_width,
		destination_target->m_TEX0.TBP0, destination_target->m_TEX0.TBP0 + params.destination_page_offset, params.destination_buffer_width);

	// Create rectangles for the pages.
	const GSVector2i& page_size = GSLocalMemory::m_psm[destination_target->m_TEX0.PSM].pgs;
	const GSVector4i page_rect = GSVector4i::loadh(page_size);
	const GSVector4 source_size = GSVector4(source_target->GetUnscaledSize()).xyxy();
	const GSVector4 destination_scale = GSVector4(destination_target->GetScale());
	if (!params.page_count || !params.source_buffer_width || !params.destination_buffer_width)
	{
		return;
	}
	PageRectangles<64> storage(params.page_count);
	auto* const rectangles = storage.data();
	PageCursor source(params.source_page_offset, params.source_buffer_width, page_size);
	PageCursor destination(params.destination_page_offset, params.destination_buffer_width, page_size);
	for (u32 page_index = 0; page_index < params.page_count; page_index++)
	{
		const GSVector4i source_rect = page_rect + GSVector4i(source.pos).xyxy();
		const GSVector4i destination_rect = page_rect + GSVector4i(destination.pos).xyxy();
		source.Advance(page_size);
		destination.Advance(page_size);

		GL_INS("TC: Copy page %u @ <%d,%d=>%d,%d> to %u @ <%d,%d=>%d,%d>", params.source_page_offset + page_index, source_rect.x, source_rect.y, source_rect.z,
			source_rect.w, params.destination_page_offset + page_index, destination_rect.x, destination_rect.y, destination_rect.z, destination_rect.w);

		GSDevice::MultiStretchRect& rectangle = rectangles[page_index];
		rectangle.src = source_target->m_texture;
		rectangle.src_rect = GSVector4(source_rect) / source_size;
		rectangle.dst_rect = GSVector4(destination_rect) * destination_scale;
		rectangle.filter = Nearest;
		rectangle.wmask.wrgba = 0xfu;
	}

	// No need to sort here, it's all from the same texture.
	g_gs_device->DrawMultiStretchRects(rectangles, params.page_count, destination_target->m_texture, params.shader);
}

GSTextureCache::Target* GSTextureCache::GetExactTarget(const ExactTargetLookupParams& params)
{
	FastList<Target*>& targets = m_dst[params.target_type];
	for (FastListIterator<Target*> iterator = targets.begin(); iterator != targets.end(); ++iterator) // Iterate targets from MRU to LRU.
	{
		Target* const target = *iterator;
		const u32 target_buffer_width = std::max(target->m_TEX0.TBW, 1u);
		const bool exact_base_match = target->m_TEX0.TBP0 == params.base_block;
		constexpr u32 page_mask = GS_BLOCKS_PER_PAGE - 1u;
		const bool aligned_inside_match = GSConfig.UserHacks_TextureInsideRt >= GSTextureInRtMode::InsideTargets &&
		                                  target->m_TEX0.TBP0 < params.base_block &&
		                                  (params.base_block & page_mask) == 0u &&
		                                  (((params.base_block - target->m_TEX0.TBP0) / GS_BLOCKS_PER_PAGE) % target_buffer_width) == 0u;
		const bool base_matches = exact_base_match || aligned_inside_match;
		const bool width_matches = target_buffer_width == params.buffer_width;
		const bool range_is_covered = target->UnwrappedEndBlock() >= params.range_end_block;
		if (base_matches && width_matches && range_is_covered)
		{
			targets.MoveFront(iterator.Index());
			return target;
		}
	}

	return nullptr;
}

GSTextureCache::Target* GSTextureCache::GetTargetWithSharedBits(const SharedBitsTargetLookupParams& params) const
{
	const FastList<Target*>& targets = m_dst[GSLocalMemory::m_psm[params.pixel_storage_mode].depth ? DepthStencil : RenderTarget];
	for (FastListIterator<Target*> iterator = targets.begin(); iterator != targets.end(); ++iterator) // Iterate targets from MRU to LRU.
	{
		Target* const target = *iterator;
		constexpr u32 alpha_bit = 0x1u;
		const u32 target_psm = target->HasValidAlpha() ? (target->m_TEX0.PSM & ~alpha_bit) : target->m_TEX0.PSM;
		const bool shares_bits = GSUtil::HasSharedBits(params.pixel_storage_mode, target_psm);
		const bool exact_base_match = target->m_TEX0.TBP0 == params.base_block;
		const bool inside_target_match = GSConfig.UserHacks_TextureInsideRt >= GSTextureInRtMode::InsideTargets &&
		                                 target->m_TEX0.TBP0 < params.base_block && target->UnwrappedEndBlock() > params.base_block;
		if (shares_bits && (exact_base_match || inside_target_match))
		{
			return target;
		}
	}

	return nullptr;
}

GSTextureCache::Target* GSTextureCache::FindOverlappingTarget(GSTextureCache::Target* target) const
{
	for (int target_type = 0; target_type < 2; target_type++)
	{
		for (Target* const candidate : m_dst[target_type])
		{
			if (candidate == target)
			{
				continue;
			}

			if (CheckOverlap(candidate->m_TEX0.TBP0, candidate->m_end_block, target->m_TEX0.TBP0, target->m_end_block))
			{
				return candidate;
			}
		}
	}

	return nullptr;
}

GSTextureCache::Target* GSTextureCache::FindOverlappingTarget(u32 BP, u32 end_bp) const
{
	for (int target_type = 0; target_type < 2; target_type++)
	{
		for (Target* const candidate : m_dst[target_type])
		{
			if (CheckOverlap(candidate->m_TEX0.TBP0, candidate->m_end_block, BP, end_bp))
			{
				return candidate;
			}
		}
	}

	return nullptr;
}

GSTextureCache::Target* GSTextureCache::FindOverlappingTarget(u32 BP, u32 BW, u32 PSM, GSVector4i rc) const
{
	const u32 end_bp = GSLocalMemory::GetUnwrappedEndBlockAddress(BP, BW, PSM, rc);
	return FindOverlappingTarget(BP, end_bp);
}

GSVector2i GSTextureCache::GetTargetSize(u32 bp, u32 fbw, u32 psm, s32 min_width, s32 min_height, bool can_expand)
{
	TargetHeightElem search = {};
	search.bp = bp;
	search.fbw = fbw;
	search.psm = psm;
	search.width = min_width;
	search.height = min_height;

	for (FastListIterator<TargetHeightElem> iterator = m_target_heights.begin(); iterator != m_target_heights.end(); ++iterator)
	{
		TargetHeightElem& elem = m_target_heights.MutableData(iterator.Index());
		if (elem.bits == search.bits)
		{
			if (can_expand)
			{
				if (elem.width < min_width || elem.height < min_height)
				{
					DbgCon.WriteLn("TC: Expand size at %x %u %u from %ux%u to %ux%u", bp, fbw, psm, elem.width, elem.height,
						min_width, min_height);
				}

				elem.width = std::max(elem.width, min_width);
				elem.height = std::max(elem.height, min_height);
			}

			m_target_heights.MoveFront(iterator.Index());
			elem.age = 0;
			return GSVector2i(elem.width, elem.height);
		}
	}

	DbgCon.WriteLn("TC: New size at %x %u %u: %ux%u draw %lld", bp, fbw, psm, min_width, min_height, GSState::s_n);
	m_target_heights.push_front(search);
	return GSVector2i(min_width, min_height);
}

bool GSTextureCache::HasTargetInHeightCache(const HeightCacheLookupParams& params)
{
	TargetHeightElem search = {};
	search.bp = params.base_block;
	search.fbw = params.buffer_width;
	search.psm = params.pixel_storage_mode;

	for (FastListIterator<TargetHeightElem> iterator = m_target_heights.begin(); iterator != m_target_heights.end(); ++iterator)
	{
		const TargetHeightElem& elem = *iterator;
		if (elem.bits == search.bits)
		{
			if (elem.age > params.maximum_age)
			{
				return false;
			}

			if (params.move_to_front)
			{
				m_target_heights.MoveFront(iterator.Index());
			}

			return true;
		}
	}

	return false;
}

bool GSTextureCache::Has32BitTarget(u32 bp)
{
	// Look for 32-bit targets at the matching block, preferring render targets before depth targets.
	for (int target_type = RenderTarget; target_type <= DepthStencil; target_type++)
	{
		FastList<Target*>& targets = m_dst[target_type];
		for (FastListIterator<Target*> iterator = targets.begin(); iterator != targets.end(); ++iterator)
		{
			const Target* const target = *iterator;
			if (bp == target->m_TEX0.TBP0 && target->m_32_bits_fmt)
			{
				// May as well move it to the front, because we're going to be looking it up again.
				targets.MoveFront(iterator.Index());
				return true;
			}
		}
	}

	return false;
}

// Hack: remove Target that are strictly included in current rt. Typically uses for FMV
// For example, game is rendered at 0x800->0x1000, fmv will be uploaded to 0x0->0x2800
// FIXME In theory, we ought to report the data from the sub rt to the main rt. But let's
// postpone it for later.
void GSTextureCache::InvalidateVideoMemSubTarget(GSTextureCache::Target* rt)
{
	if (!rt)
	{
		return;
	}

	FastList<Target*>& targets = m_dst[RenderTarget];

	for (FastListIterator<Target*> iterator = targets.begin(); iterator != targets.end();)
	{
		const Target* const candidate = *iterator;

		const bool is_strictly_contained = candidate->m_TEX0.TBP0 > rt->m_TEX0.TBP0 &&
		                                   candidate->m_end_block < rt->m_end_block &&
		                                   candidate->m_TEX0.TBW == rt->m_TEX0.TBW &&
		                                   candidate->m_TEX0.TBP0 < candidate->m_end_block;
		if (is_strictly_contained)
		{
			GL_INS("TC: InvalidateVideoMemSubTarget: rt 0x%x -> 0x%x, sub rt 0x%x -> 0x%x",
				rt->m_TEX0.TBP0, rt->m_end_block, candidate->m_TEX0.TBP0, candidate->m_end_block);

			// Need to also remove any sources which reference this target.
			InvalidateSourcesFromTarget(candidate);

			iterator = targets.erase(iterator);
			delete candidate;
		}
		else
		{
			++iterator;
		}
	}
}

void GSTextureCache::InvalidateSourcesFromTarget(const Target* t)
{
	// RemoveAt fills the gap with an already visited source.
	for (size_t i = m_src.m_surfaces.size(); i > 0; --i)
	{
		Source* const source = m_src.m_surfaces[i - 1];
		if (source->m_from_target == t)
		{
			GL_CACHE("TC: Removing source at %x referencing target", source->m_TEX0.TBP0);
			m_src.RemoveAt(source);
		}
	}
}

void GSTextureCache::ReplaceSourceTexture(Source* s, GSTexture* new_texture, float new_scale,
	const GSVector2i& new_unscaled_size, HashCacheEntry* hc_entry, bool new_texture_is_shared)
{
	pxAssert(!hc_entry || !new_texture_is_shared);

	if (s->m_from_hash_cache)
	{
		m_src.ReleaseTexture(*s->m_from_hash_cache);
	}
	else if (!s->m_shared_texture)
	{
		m_source_memory_usage -= s->m_texture->GetMemUsage();
		g_gs_device->Recycle(s->m_texture);
	}

	s->m_texture = new_texture;
	s->m_shared_texture = new_texture_is_shared;
	s->m_from_hash_cache = hc_entry;
	s->m_unscaled_size = new_unscaled_size;
	s->m_scale = new_scale;

	if (s->m_from_hash_cache)
	{
		s->m_from_hash_cache->refcount++;
	}
	else if (!s->m_shared_texture)
	{
		m_source_memory_usage += s->m_texture->GetMemUsage();
	}
}

void GSTextureCache::IncAge()
{
	static constexpr int max_age = 3;
	static constexpr int max_preload_age = 30;

	// You can't use m_map[page] because Source* are duplicated on several pages.
	// RemoveAt fills the gap with an already visited source.
	for (size_t i = m_src.m_surfaces.size(); i > 0; --i)
	{
		Source* const source = m_src.m_surfaces[i - 1];
		if (++source->m_age > ((!source->m_from_hash_cache && source->CanPreload()) ? max_preload_age : max_age))
		{
			m_src.RemoveAt(source);
		}
	}

	AgeHashCache();

	// As of 04/15/2024 this is s et to 60 (just 1 second of targets), which should be fine now as it doesn't destroy targets which haven't been covered.
	//
	// For reference, here are some games sensitive to killing old targets:
	// Original maxage was 4 here, Xenosaga 2 needs at least 240, else it flickers on scene transitions.
	// ffx intro scene changes leave the old image untouched for a couple of frames and only then start using it
	// Disgaea 2 fmv when booting the game through the BIOS
	static constexpr int max_rt_age = 60;

	// Toss and recompute sizes after 2 seconds of not being used. Should be sufficient for most loading screens.
	static constexpr int max_size_age = 120;

	for (int type = 0; type < 2; type++)
	{
		FastList<Target*>& targets = m_dst[type];
		for (FastListIterator<Target*> iterator = targets.begin(); iterator != targets.end();)
		{
			Target* const target = *iterator;

			if (++target->m_age > max_rt_age)
			{
				const Target* const overlapping_target = FindOverlappingTarget(target);

				if (overlapping_target != nullptr || target->m_dirty.GetTotalRect(target->m_TEX0, GSVector2i(target->m_valid.width(), target->m_valid.height())).rintersect(target->m_valid).eq(target->m_valid))
				{
					iterator = targets.erase(iterator);
					GL_CACHE("TC: Remove Target(%s): (0x%x) due to age", to_string(type),
						target->m_TEX0.TBP0);

					delete target;
				}
				else
				{
					GL_CACHE("TC: Extending life of target for %x", target->m_TEX0.TBP0);
					target->m_age = 10;
					++iterator;
				}
			}
			else
			{
				++iterator;
			}
		}
	}

	for (FastListIterator<TargetHeightElem> iterator = m_target_heights.begin(); iterator != m_target_heights.end();)
	{
		TargetHeightElem& elem = m_target_heights.MutableData(iterator.Index());
		if (elem.age >= max_size_age)
		{
			iterator = m_target_heights.erase(iterator);
		}
		else
		{
			elem.age++;
			++iterator;
		}
	}
}

//Fixme: Several issues in here. Not handling depth stencil, pitch conversion doesnt work.
GSTextureCache::Source* GSTextureCache::CreateSource(const GIFRegTEX0& TEX0, const GIFRegTEXA& TEXA, const GIFRegCLAMP& CLAMP, Target* dst, int x_offset, int y_offset, const GSVector2i* lod, const GSVector4i* src_range, GSTexture* gpu_clut, SourceRegion region, bool force_temp)
{
	const GSLocalMemory::psm_t& psm = GSLocalMemory::m_psm[TEX0.PSM];
	Source* src = new Source(TEX0, TEXA);

	// For debugging, we have an option to force copies instead of sampling the target directly.
	static constexpr bool force_target_copy = false;

	// Normally we wouldn't use the region with targets, but for the case where we're drawing UVs and the
	// clamp rectangle exceeds the TW/TH (which is now unused), we do need to use it. Timesplitters 2 does
	// its frame blending effect using a smaller TW/TH, *and* triangles instead of sprites just to be extra
	// annoying.
	// Be careful with offset targets as we can end up sampling the wrong part/not enough, but TW/TH can be nonsense, so we take the biggest one if there is an RT(dst).
	// DBZ BT3 uses a region clamp offset when processing 2 player split screen and they set it 1 pixel too wide, meaning this code gets triggered.
	// TS2 has junk small TW and TH, but the region makes more sense for the draw.
	const int texture_width = static_cast<int>(1u << TEX0.TW);
	const int texture_height = static_cast<int>(1u << TEX0.TH);
	int tw = std::max(region.IsFixedTEX0W(texture_width) ? region.GetWidth() : texture_width, dst ? texture_width : 0);
	int th = std::max(region.IsFixedTEX0H(texture_height) ? region.GetHeight() : texture_height, dst ? texture_height : 0);

	int tlevels = 1;
	if (lod)
	{
		// lod won't contain the full range when using basic mipmapping, only that
		// which is hashed, so we just allocate the full thing.
		tlevels = GSConfig.HWMipmap ? std::min(lod->y - lod->x + 1, GSDevice::GetMipmapLevelsForSize(tw, th)) : -1;
		src->m_lod = *lod;
	}

	bool hack = false;
	bool channel_shuffle = dst && (TEX0.PSM == PSMT8) && (GSRendererHW::GetInstance()->TestChannelShuffle(dst));

	if (dst && (x_offset != 0 || y_offset != 0) && (TEX0.PSM != PSMT8 || channel_shuffle))
	{
		const float scale = dst->m_scale;

		const GSVector4i read_rect = GSVector4i(x_offset, y_offset, x_offset + tw, y_offset + th);
		// Do this first as we could be adding in alpha from an upgraded 24bit target. if the rect intersects a dirty area.
		if (!dst->m_dirty.empty() && !read_rect.rintersect(dst->m_dirty.GetTotalRect(dst->m_TEX0, dst->m_unscaled_size)).rempty())
		{
			dst->Update();
		}

		// If we have a source larger than the target (from tex-in-rt), texelFetch() for target region will return black.
		if constexpr (force_target_copy)
		{
			const int x = static_cast<int>(scale * static_cast<float>(x_offset));
			const int y = static_cast<int>(scale * static_cast<float>(y_offset));
			const int w = static_cast<int>(std::ceil(scale * static_cast<float>(tw)));
			const int h = static_cast<int>(std::ceil(scale * static_cast<float>(th)));

			// If we have a source larger than the target, we need to clear it, otherwise we'll read junk
			const bool outside_target = ((x + w) > dst->m_texture->GetWidth() || (y + h) > dst->m_texture->GetHeight());
			const GSTexture::Usage usage = outside_target ? dst->m_texture->GetUsage() : GSTexture::Texture;
			GSTexture* sTex = dst->m_texture;
			GSTexture* dTex = g_gs_device->FetchSurface(usage, w, h, outside_target ? 1 : tlevels, sTex->GetFormat(), true, PreferReusedLabelledTexture());
			if (!dTex) [[unlikely]]
			{
				Console.Error("Failed to allocate %dx%d texture for offset source", w, h);
				delete src;
				return nullptr;
			}

			m_target_memory_usage += dTex->GetMemUsage();

			// copy the rt in
			const GSVector4i area(GSVector4i(x, y, x + w, y + h).rintersect(GSVector4i(sTex->GetSize()).zwxy()));
			if (!area.rempty())
			{
				if (dst->m_rt_alpha_scale)
				{
					const GSVector4 sRectF = GSVector4(area) / GSVector4(1, 1, sTex->GetWidth(), sTex->GetHeight());
					g_gs_device->StretchRect(sTex, sRectF, dTex, GSVector4(area), ShaderConvert::RTA_DECORRECTION, Nearest);
				}
				else
				{
					g_gs_device->CopyRect(sTex, dTex, area, 0, 0);
				}
			}

			src->m_texture = dTex;
			src->m_unscaled_size = GSVector2i(tw, th);
		}
		else
		{
#ifdef ENABLE_OGL_DEBUG
			const int logged_width = static_cast<int>(std::ceil(scale * static_cast<float>(tw)));
			const int logged_height = static_cast<int>(std::ceil(scale * static_cast<float>(th)));
			GL_CACHE("TC: Sample offset (%d,%d) reduced region directly from target: %dx%d -> %dx%d @ %d,%d",
				dst->m_texture->GetWidth(), x_offset, y_offset, dst->m_texture->GetHeight(), logged_width, logged_height, x_offset, y_offset);
#endif

			if (!GSRendererHW::GetInstance()->IsTBPFrameOrZ(TEX0.TBP0) || !channel_shuffle)
			{
				if (x_offset < 0)
				{
					src->m_region.SetX(x_offset, region.GetMaxX() + x_offset);
				}
				else
				{
					src->m_region.SetX(x_offset, x_offset + tw);
				}
				if (y_offset < 0)
				{
					src->m_region.SetY(y_offset, region.GetMaxY() + y_offset);
				}
				else
				{
					src->m_region.SetY(y_offset, y_offset + th);
				}
			}

			src->m_target_direct = true;
			src->m_texture = dst->m_texture;
			src->m_unscaled_size = dst->m_unscaled_size;
			src->m_shared_texture = true;

			if (channel_shuffle)
			{
				m_temporary_source = src;
			}
		}

		// Invalidate immediately on recursive draws, because if we don't here, InvalidateVideoMem() will.
		if (GSRendererHW::GetInstance()->IsTBPFrameOrZ(dst->m_TEX0.TBP0))
		{
			m_temporary_source = src;
		}

		// Keep a trace of origin of the texture
		src->m_scale = scale;
		src->m_end_block = dst->m_end_block;
		src->m_target = true;
		src->m_from_target = dst;
		src->m_from_target_TEX0 = dst->m_TEX0;

		src->m_valid_alpha_minmax = true;
		if ((src->m_TEX0.PSM & 0xFu) == PSMCT24)
		{
			src->m_alpha_minmax.first = TEXA.AEM ? 0 : TEXA.TA0;
			src->m_alpha_minmax.second = TEXA.TA0;
		}
		else
		{
			src->m_alpha_minmax.first = dst->m_alpha_min;
			src->m_alpha_minmax.second = dst->m_alpha_max;

			if (!dst->m_32_bits_fmt)
			{
				const bool using_both = ((static_cast<u32>(src->m_alpha_minmax.first) ^ static_cast<u32>(src->m_alpha_minmax.second)) & 128u) != 0u;
				const bool using_ta1 = (static_cast<u32>(src->m_alpha_minmax.second) & 128u) != 0u;

				src->m_alpha_minmax.first = TEXA.AEM ? 0 : (using_both ? std::min(TEXA.TA1, TEXA.TA0) : (using_ta1 ? TEXA.TA1 : TEXA.TA0));
				src->m_alpha_minmax.second = (using_both ? std::max(TEXA.TA1, TEXA.TA0) : (using_ta1 ? TEXA.TA1 : TEXA.TA0));
			}
		}
		src->m_32_bits_fmt = dst->m_32_bits_fmt;

		if (psm.pal > 0)
		{
			// Attach palette for GPU texture conversion
			AttachPaletteToSource(src, psm.pal, true, true);
		}

#ifdef PCSX2_DEVBUILD
		if (GSConfig.UseDebugDevice)
		{
			if (psm.pal > 0)
			{
				src->m_texture->SetDebugName(TinyString::from_format("Offset {},{} from 0x{:X} {} CBP 0x{:X}", x_offset, y_offset,
					static_cast<u32>(TEX0.TBP0), GSUtil::GetPSMName(TEX0.PSM), static_cast<u32>(TEX0.CBP)));
			}
			else
			{
				src->m_texture->SetDebugName(TinyString::from_format("Offset {},{} from 0x{:X} {} ", x_offset, y_offset,
					static_cast<u32>(TEX0.TBP0), GSUtil::GetPSMName(TEX0.PSM), static_cast<u32>(TEX0.CBP)));
			}
		}
#endif
	}
	else if (dst)
	{
		// TODO: clean up this mess

		ShaderConvertSelector shader = GetConvertShader(dst->m_texture->GetFormat(), GSTexture::Format::Color);
		channel_shuffle = GSRendererHW::GetInstance()->TestChannelShuffle(dst);

		const bool is_8bits = TEX0.PSM == PSMT8 && !channel_shuffle;
		if (is_8bits)
		{
			GL_INS("TC: Reading RT as a packed-indexed 8 bits format");
			shader = GSLocalMemory::m_psm[dst->m_TEX0.PSM].bpp == 16 ? ShaderConvert::RGB5A1_TO_8I : ShaderConvert::RGBA_TO_8I;
		}

#ifdef ENABLE_OGL_DEBUG
		if (TEX0.PSM == PSMT4)
		{
			GL_INS("TC: ERROR: Reading RT as a packed-indexed 4 bits format is not supported");
		}
#endif

		if (GSLocalMemory::m_psm[TEX0.PSM].bpp > 8)
		{
			src->m_32_bits_fmt = dst->m_32_bits_fmt;
		}

		// Keep a trace of origin of the texture
		src->m_target = true;
		src->m_unscaled_size = GSVector2i(std::min(dst->m_unscaled_size.x, tw), std::min(dst->m_unscaled_size.y, th));
		src->m_from_target = dst;
		src->m_from_target_TEX0 = dst->m_TEX0;
		src->m_valid_rect = dst->m_valid;
		src->m_end_block = dst->m_end_block;

		// Do this first as we could be adding in alpha from an upgraded 24bit target. if the rect intersects a dirty area.
		if (!dst->m_dirty.empty() && !src_range->rintersect(dst->m_dirty.GetTotalRect(dst->m_TEX0, dst->m_unscaled_size)).rempty())
		{
			dst->Update();
		}

		src->m_valid_alpha_minmax = true;
		if ((src->m_TEX0.PSM & 0xFu) == PSMCT24)
		{
			src->m_alpha_minmax.first = TEXA.AEM ? 0 : TEXA.TA0;
			src->m_alpha_minmax.second = TEXA.TA0;
		}
		else
		{
			src->m_alpha_minmax.first = dst->m_alpha_min;
			src->m_alpha_minmax.second = dst->m_alpha_max;

			if (!dst->m_32_bits_fmt)
			{
				const bool using_both = ((static_cast<u32>(src->m_alpha_minmax.first) ^ static_cast<u32>(src->m_alpha_minmax.second)) & 128u) != 0u;
				const bool using_ta1 = (static_cast<u32>(src->m_alpha_minmax.second) & 128u) != 0u;

				src->m_alpha_minmax.first = TEXA.AEM ? 0 : (using_both ? std::min(TEXA.TA1, TEXA.TA0) : (using_ta1 ? TEXA.TA1 : TEXA.TA0));
				src->m_alpha_minmax.second = (using_both ? std::max(TEXA.TA1, TEXA.TA0) : (using_ta1 ? TEXA.TA1 : TEXA.TA0));
			}
		}
		src->m_32_bits_fmt = dst->m_32_bits_fmt;

		// Rounding up should never exceed the texture size (since it itself should be rounded up), but just in case.
		GSVector2i new_size(
			std::min(static_cast<int>(std::ceil(static_cast<float>(src->m_unscaled_size.x) * dst->m_scale)),
				dst->m_texture->GetWidth()),
			std::min(static_cast<int>(std::ceil(static_cast<float>(src->m_unscaled_size.y) * dst->m_scale)),
				dst->m_texture->GetHeight()));

		if (is_8bits)
		{
			if (dst->m_TEX0.TBP0 == TEX0.TBP0)
			{
				// Unscale 8 bits textures, quality won't be nice but format is really awful
				src->m_unscaled_size.x = tw;
				src->m_unscaled_size.y = th;
				new_size.x = tw;
				new_size.y = th;
			}
			else
			{
				// We're inside the target, so conversion needs to happen on the entire target so we can offset properly.
				src->m_unscaled_size.x = dst->m_unscaled_size.x * 2;
				if (GSLocalMemory::m_psm[dst->m_TEX0.PSM].bpp == 32)
				{
					src->m_unscaled_size.y = dst->m_unscaled_size.y * 2;
				}
				else
				{
					src->m_unscaled_size.y = dst->m_unscaled_size.y;
				}

				new_size.x = src->m_unscaled_size.x;
				new_size.y = src->m_unscaled_size.y;
			}
		}

		// pitch conversion

		if (dst->m_TEX0.TBW != TEX0.TBW) // && dst->m_TEX0.PSM == TEX0.PSM
		{
			// This is so broken :p
			////Better not do the code below, "fixes" like every game that ever gets here..
			////Edit: Ratchet and Clank needs this to show most of it's graphics at all.
			////Someone else fix this please, I can't :p
			////delete src; return NULL;

			//// sfex3 uses this trick (bw: 10 -> 5, wraps the right side below the left)

			//ASSERT(dst->m_TEX0.TBW > TEX0.TBW); // otherwise scale.x need to be reduced to make the larger texture fit (TODO)

			//src->m_texture = g_gs_device->CreateRenderTarget(dstsize.x, dstsize.y, false);

			//GSVector4 size = GSVector4(dstsize).xyxy();
			//GSVector4 scale = GSVector4(dst->m_texture->GetScale()).xyxy();

			//int blockWidth  = 64;
			//int blockHeight = TEX0.PSM == PSMCT32 || TEX0.PSM == PSMCT24 ? 32 : 64;

			//GSVector4i br(0, 0, blockWidth, blockHeight);

			//int sw = (int)dst->m_TEX0.TBW << 6;

			//int dw = (int)TEX0.TBW << 6;
			//int dh = 1 << TEX0.TH;

			//if (sw != 0)
			//for (int dy = 0; dy < dh; dy += blockHeight)
			//{
			//	for (int dx = 0; dx < dw; dx += blockWidth)
			//	{
			//		int off = dy * dw / blockHeight + dx;

			//		int sx = off % sw;
			//		int sy = off / sw;

			//		GSVector4 sRect = GSVector4(GSVector4i(sx, sy).xyxy() + br) * scale / size;
			//		GSVector4 dRect = GSVector4(GSVector4i(dx, dy).xyxy() + br) * scale;

			//		g_gs_device->StretchRect(dst->m_texture, sRect, src->m_texture, dRect);

			//		// TODO: this is quite a lot of StretchRect, do it with one Draw
			//	}
			//}
		}
		else if (tw < 1024)
		{
			// FIXME: timesplitters blurs the render target by blending itself over a couple of times
			hack = true;
			//if (tw == 256 && th == 128 && (TEX0.TBP0 == 0 || TEX0.TBP0 == 0x00e00))
			//{
			//	delete src;
			//	return NULL;
			//}
		}
		// width/height conversion

		const float scale = is_8bits ? 1.0f : dst->m_scale;
		src->m_scale = scale;

		const GSVector4i sRect = GSVector4i::loadh(new_size);
		const int destX = 0;
		const int destY = 0;

		// Create a cleared RT if we somehow end up with an empty source rect (because the RT isn't large enough).
		const bool source_rect_empty = sRect.rempty();
		const bool use_texture = (shader.Shader() == ShaderConvert::COPY && !source_rect_empty);
		const GSVector4i region_rect = GSVector4i(0, 0, tw, th);

		// Assuming everything matches up, instead of copying the target, we can just sample it directly.
		// It's the same as doing the copy first, except we save GPU time.
		// TODO: We still need to copy if the TBW is mismatched. Except when TBW <= 1 (Jak 2).
		const GSVector2i dst_texture_size = dst->m_texture->GetSize();
		if (use_texture && // not reinterpreting the RT
			!force_target_copy)
		{
			// sample the target directly
			src->m_texture = dst->m_texture;
			src->m_target_direct = true;
			src->m_scale = dst->m_scale;
			src->m_unscaled_size = dst->m_unscaled_size;
			src->m_shared_texture = true;
			src->m_32_bits_fmt = dst->m_32_bits_fmt;

			if (new_size != dst_texture_size)
			{
				// if the size doesn't match, we need to engage shader sampling.
				GL_CACHE("TC: Sample reduced region directly from target: %dx%d -> %dx%d", dst_texture_size.x,
					dst_texture_size.y, new_size.x, new_size.y);

				if (new_size.x != dst_texture_size.x)
				{
					src->m_region.SetX(region_rect.x, region_rect.z);
				}
				if (new_size.y != dst_texture_size.y)
				{
					src->m_region.SetY(region_rect.y, region_rect.w);
				}
			}

			// kill source immediately if it's the RT/DS, because that'll get invalidated immediately
			if (GSRendererHW::GetInstance()->IsTBPFrameOrZ(dst->m_TEX0.TBP0) || channel_shuffle)
			{
				GL_CACHE("TC: Source is RT or ZBUF, invalidating after draw.");
				m_temporary_source = src;
			}
		}
		else
		{
			// Don't be fooled by the name. 'dst' is the old target (hence the input)
			// 'src' is the new texture cache entry (hence the output)
			const GSTexture::Usage usage = use_texture ? GSTexture::Texture : dst->m_texture->GetUsage();
			GSTexture* sTex = dst->m_texture;
			GSTexture* dTex = g_gs_device->FetchSurface(usage, new_size, 1, sTex->GetFormat(), source_rect_empty || destX != 0 || destY != 0, PreferReusedLabelledTexture());
			if (!dTex) [[unlikely]]
			{
				Console.Error("Failed to allocate %dx%d texture for target copy to source", new_size.x, new_size.y);
				delete src;
				return nullptr;
			}

			src->m_shared_texture = false;
			src->m_target_direct = false;
			m_target_memory_usage += dTex->GetMemUsage();
			src->m_texture = dTex;

			if (use_texture)
			{
				if (dst->m_rt_alpha_scale)
				{
					const GSVector4 sRectF = GSVector4(sRect) / GSVector4(1, 1, sTex->GetWidth(), sTex->GetHeight());
					g_gs_device->StretchRect(
						sTex, sRectF, dTex, GSVector4(destX, destY, sRect.width(), sRect.height()), ShaderConvert::RTA_DECORRECTION, Nearest);
				}
				else
				{
					g_gs_device->CopyRect(sTex, dTex, sRect, destX, destY);
				}

#ifdef PCSX2_DEVBUILD
				if (GSConfig.UseDebugDevice)
				{
					src->m_texture->SetDebugName(TinyString::from_format("{}x{} copy of 0x{:X} {}", new_size.x, new_size.y,
						static_cast<u32>(TEX0.TBP0), GSUtil::GetPSMName(TEX0.PSM)));
				}
#endif
			}
			else if (!source_rect_empty)
			{
				if (is_8bits)
				{
					if (dst->m_rt_alpha_scale)
					{
						dst->UnscaleRTAlpha();
						sTex = dst->m_texture;
					}

					const u32 destination_tbw = (dst->m_TEX0.TBP0 == TEX0.TBP0) ? (std::max<u32>(TEX0.TBW, 1u) * 64) : std::max<u32>(dst->m_TEX0.TBW, 1u) * 128;
					if (!GSConfig.UserHacks_NativePaletteDraw && dst->GetScale() > 1.0f)
					{
						const GSTexture::Usage usage = use_texture ? GSTexture::Texture : dst->m_texture->GetUsage();
						GSTexture* tmpTex = g_gs_device->FetchSurface(usage, dst->m_unscaled_size, 1, dst->m_texture->GetFormat(), false, PreferReusedLabelledTexture());

						const GSVector4 dRect = GSVector4(GSVector4i::loadh(dst->m_unscaled_size));

						if (GSConfig.UserHacks_NativeScaling != GSNativeScaling::Off)
						{
							const u32 downsample_factor = static_cast<u32>(dst->GetScale());

							g_gs_device->FilteredDownsampleTexture(dst->m_texture, tmpTex, downsample_factor, GSVector2i(0, 0), dRect);
						}
						else
						{
							g_gs_device->StretchRectAuto(sTex, tmpTex, dRect, Nearest);
						}

						g_gs_device->ConvertToIndexedTexture(tmpTex, 1, x_offset, y_offset,
							std::max<u32>(dst->m_TEX0.TBW, 1u) * 64, dst->m_TEX0.PSM, dTex,
							destination_tbw, TEX0.PSM);

						g_gs_device->Recycle(tmpTex);
					}
					else
					{
						g_gs_device->ConvertToIndexedTexture(sTex, dst->GetScale(), x_offset, y_offset,
							std::max<u32>(dst->m_TEX0.TBW, 1u) * 64, dst->m_TEX0.PSM, dTex,
							destination_tbw, TEX0.PSM);
					}

					// Adjust to match a PSMT8 texture (coordinates are double C32, we shouldn't be converting from anything else).
					x_offset *= 2;
					if (GSLocalMemory::m_psm[dst->m_TEX0.PSM].bpp == 32)
					{
						y_offset *= 2;
					}

					src->m_region.SetX(x_offset, x_offset + tw);
					src->m_region.SetY(y_offset, y_offset + th);

					if (!GSConfig.UserHacks_NativePaletteDraw && tlevels > 1 && ((tw / 2) > dst->m_valid.z || (th / 2) > dst->m_valid.w))
					{
						m_temporary_source = src;
					}
				}
				else
				{
					if (dst->m_rt_alpha_scale && shader.Shader() == ShaderConvert::COPY)
					{
						shader = ShaderConvert::RTA_DECORRECTION;
					}

					const GSVector4 sRectF = GSVector4(sRect) / GSVector4(1, 1, sTex->GetWidth(), sTex->GetHeight());
					g_gs_device->StretchRect(sTex, sRectF, dTex, GSVector4(destX, destY, new_size.x, new_size.y), shader, Nearest);
				}

#ifdef PCSX2_DEVBUILD
				if (GSConfig.UseDebugDevice)
				{
					if (psm.pal > 0)
					{
						src->m_texture->SetDebugName(TinyString::from_format("Reinterpret 0x{:X} from {} to {} CBP 0x{:X}",
							static_cast<u32>(TEX0.TBP0), GSUtil::GetPSMName(dst->m_TEX0.PSM), GSUtil::GetPSMName(TEX0.PSM), static_cast<u32>(TEX0.CBP)));
					}
					else
					{
						src->m_texture->SetDebugName(TinyString::from_format("Reinterpret 0x{:X} from {} to {}",
							static_cast<u32>(TEX0.TBP0), GSUtil::GetPSMName(dst->m_TEX0.PSM), GSUtil::GetPSMName(TEX0.PSM)));
					}
				}
#endif
			}
		}

		// GH: by default (m_paltex == 0) GS converts texture to the 32 bit format
		// However it is different here. We want to reuse a Render Target as a texture.
		// Because the texture is already on the GPU, CPU can't convert it.
		if (psm.pal > 0)
		{
			AttachPaletteToSource(src, psm.pal, true, true);
		}

		// Offset hack. Can be enabled via GS options.
		// The offset will be used in Draw().
		dst->OffsetHack_modxy = hack ? g_gs_renderer->GetModXYOffset() : 0.0f;
	}
	else
	{
		if (GSUtil::GetChannelMask(TEX0.PSM) == 0xf && TEX0.TBP0 != GSRendererHW::GetInstance()->GetCachedCtx()->FRAME.Block() && TEX0.TBP0 != GSRendererHW::GetInstance()->GetCachedCtx()->ZBUF.Block() && !force_temp)
		{
			// Kill any possible targets we missed, they might be wrong now.
			g_texture_cache->InvalidateVideoMemType(GSTextureCache::RenderTarget, TEX0.TBP0, TEX0.PSM, GSRendererHW::GetInstance()->GetCachedCtx()->FRAME.FBMSK, true);
			g_texture_cache->InvalidateVideoMemType(GSTextureCache::DepthStencil, TEX0.TBP0, TEX0.PSM, GSRendererHW::GetInstance()->GetCachedCtx()->FRAME.FBMSK, true);
		}

		// kill source immediately after the draw if it's the RT, because that'll get invalidated immediately.
		if (force_temp || (GSRendererHW::GetInstance()->IsTBPFrameOrZ(TEX0.TBP0, true) && GSRendererHW::GetInstance()->ChannelsSharedTEX0FRAME()))
		{
			GL_CACHE("TC: Source == RT before RT creation, invalidating after draw.");
			m_temporary_source = src;
		}

		// We can check for a recent upload to see if we can find out out what the actual size is.
		if (!region.HasEither() && m_temporary_source == nullptr && CLAMP.WMS == CLAMP_CLAMP && CLAMP.WMT == CLAMP_CLAMP)
		{
			if (src_range->z < tw && src_range->w < th)
			{
				const std::vector<GSState::GSUploadQueue>& transfers = GSRendererHW::GetInstance()->m_draw_transfers;

				if (!transfers.empty())
				{
					const u64 last_draw = transfers.back().draw;

					for (std::vector<GSState::GSUploadQueue>::const_reverse_iterator iterator = transfers.rbegin(); iterator != transfers.rend(); ++iterator)
					{
						if (last_draw - iterator->draw > 10)
						{
							break;
						}

						// If the format, and location doesn't overlap
						if (iterator->blit.DBP == TEX0.TBP0 && iterator->blit.DBW == TEX0.TBW && iterator->blit.DPSM == TEX0.PSM)
						{
							const int new_max_x = std::min(tw, std::max(iterator->rect.z, Common::AlignUpPow2(src_range->z, psm.pgs.x)));
							const int new_max_y = std::min(th, std::max(iterator->rect.w, Common::AlignUpPow2(src_range->w, psm.pgs.y)));

							if (new_max_x != tw && new_max_y != th)
							{
								region.SetX(0, new_max_x);
								region.SetY(0, new_max_y);
							}

							break;
						}
					}
				}
			}
		}

		// maintain the clut even when paltex is on for the dump/replacement texture lookup
		bool paltex = (GSConfig.GPUPaletteConversion && psm.pal > 0) || gpu_clut;
		const u32* clut = (psm.pal > 0) ? static_cast<const u32*>(g_gs_renderer->m_mem.m_clut) : nullptr;

		// adjust texture size to fit
		tw = region.HasX() ? region.GetWidth() : tw;
		th = region.HasY() ? region.GetHeight() : th;
		src->m_region = region;
		src->m_unscaled_size = GSVector2i(tw, th);
		src->m_scale = 1.0f;

		// try the hash cache
		src->m_from_hash_cache = LookupHashCache(TEX0, TEXA, paltex, clut, lod, region);
		if (src->m_from_hash_cache != nullptr)
		{
			src->m_texture = src->m_from_hash_cache->texture;
			src->m_alpha_minmax = src->m_from_hash_cache->alpha_minmax;
			src->m_valid_alpha_minmax = src->m_from_hash_cache->valid_alpha_minmax;

			if (gpu_clut)
			{
				AttachPaletteToSource(src, gpu_clut);
			}
			else if (psm.pal > 0)
			{
				AttachPaletteToSource(src, psm.pal, paltex, false);
			}
		}
		else if (paltex)
		{
			src->m_texture = g_gs_device->CreateTexture(tw, th, tlevels, GSTexture::Format::UNorm8);
			if (!src->m_texture) [[unlikely]]
			{
				Console.Error("Failed to allocate %dx%d paltex texture", tw, th);
				delete src;
				return nullptr;
			}

			m_source_memory_usage += src->m_texture->GetMemUsage();
			if (gpu_clut)
			{
				AttachPaletteToSource(src, gpu_clut);
			}
			else
			{
				AttachPaletteToSource(src, psm.pal, true, true);
			}
		}
		else
		{
			src->m_texture = g_gs_device->CreateTexture(tw, th, tlevels, GSTexture::Format::Color);
			if (!src->m_texture) [[unlikely]]
			{
				Console.Error("Failed to allocate %dx%d source texture", tw, th);
				delete src;
				return nullptr;
			}

			m_source_memory_usage += src->m_texture->GetMemUsage();
			if (gpu_clut)
			{
				AttachPaletteToSource(src, gpu_clut);
			}
			else if (psm.pal > 0)
			{
				AttachPaletteToSource(src, psm.pal, false, true);
			}
		}

#ifdef PCSX2_DEVBUILD
		if (GSConfig.UseDebugDevice)
		{
			if (psm.pal > 0)
			{
				src->m_texture->SetDebugName(TinyString::from_format("{}x{} {} @ 0x{:X} TBW={} CBP=0x{:X}",
					tw, th, GSUtil::GetPSMName(TEX0.PSM), static_cast<u32>(TEX0.TBP0), static_cast<u32>(TEX0.TBW),
					static_cast<u32>(TEX0.CBP)));
			}
			else
			{
				src->m_texture->SetDebugName(TinyString::from_format("{}x{} {} @ 0x{:X} TBW={}",
					tw, th, GSUtil::GetPSMName(TEX0.PSM), static_cast<u32>(TEX0.TBP0), static_cast<u32>(TEX0.TBW)));
			}
		}
#endif
	}

	pxAssert(src->m_texture);
	pxAssert(src->m_target == (dst != nullptr));
	pxAssert(src->m_from_target == dst);
	pxAssert(src->m_scale == ((!dst || (TEX0.PSM == PSMT8 && !channel_shuffle)) ? 1.0f : dst->m_scale));

	if (src != m_temporary_source)
	{
		src->SetPages();
		m_src.Add(src);
	}

	return src;
}

GSTextureCache::Source* GSTextureCache::CreateMergedSource(GIFRegTEX0 TEX0, GIFRegTEXA TEXA, SourceRegion region, float scale)
{
	// We *should* be able to use the TBW here as an indicator of size... except Destroy All Humans 2 sets
	// TBW to 10, and samples from 64 through 703... which means it'd be grabbing the next row at the end.
	// Round the size up to the next block
	const GSLocalMemory::psm_t& psm_s = GSLocalMemory::m_psm[TEX0.PSM];
	const int unaligned_width = std::max(static_cast<int>(64u * TEX0.TBW), region.GetMaxX());
	const int unaligned_height = region.HasY() ? region.GetHeight() : static_cast<int>(1u << TEX0.TH);
	if (unaligned_width <= 0 || unaligned_height <= 0)
	{
		return nullptr;
	}
	const int tex_width = Common::AlignUp(unaligned_width, static_cast<unsigned int>(psm_s.bs.x));
	const int tex_height = Common::AlignUp(unaligned_height, static_cast<unsigned int>(psm_s.bs.y));
	const int scaled_width = static_cast<int>(static_cast<float>(tex_width) * scale);
	const int scaled_height = static_cast<int>(static_cast<float>(tex_height) * scale);

	// Compute new end block based on size.
	const u32 end_block = GSLocalMemory::m_psm[TEX0.PSM].info.endBlockBefore(tex_width, tex_height, TEX0.TBP0, TEX0.TBW);
	GL_PUSH("TC: Merging targets from %x through %x", TEX0.TBP0, end_block);

	const GSLocalMemory::psm_t& psm = GSLocalMemory::m_psm[TEX0.PSM];
	const int page_width = psm.pgs.x;
	const int page_height = psm.pgs.y;
	constexpr int page_blocks = 32;

	// Number of pages to increment by for each row. This may be smaller than tex_width.
	// TBW is measured in 64-pixel units. Indexed pages span two units.
	const int row_page_increment = static_cast<int>(TEX0.TBW * 64u) / page_width;
	const int page_block_increment = row_page_increment * page_blocks;
	const int width_in_pages = (tex_width + (page_width - 1)) / page_width;
	const int height_in_pages = (tex_height + (page_height - 1)) / page_height;
	const int num_pages = width_in_pages * height_in_pages;
	const GSVector4i page_rect(GSVector4i(psm.pgs).zwxy());

	// Temporary texture for preloading local memory.
	const GSOffset lm_off(psm.info, TEX0.TBP0, TEX0.TBW, TEX0.PSM);
	GSDevice::RecycledTexture lmtex;
	GSTexture::GSMap lmtex_map;
	bool lmtex_mapped = false;

	// Keep common merges local without scaling stack usage with guest dimensions.
	const bool preload = GSConfig.PreloadFrameWithGSData;
	const size_t bitmap_bytes = (static_cast<size_t>(num_pages) + 7) / 8;
	std::array<u8, GS_MAX_PAGES / 8> local_pages;
	std::unique_ptr<u8[]> extra_pages;
	if (bitmap_bytes > local_pages.size())
	{
		extra_pages = std::make_unique_for_overwrite<u8[]>(bitmap_bytes);
	}
	u8* const pages_done = extra_pages ? extra_pages.get() : local_pages.data();
	std::memset(pages_done, 0, bitmap_bytes);

	// A page needs at most one source and an optional local-memory preload.
	const size_t capacity = static_cast<size_t>(num_pages) * (preload ? 2u : 1u);
	PageRectangles<64> storage(capacity);
	auto* const copy_queue = storage.data();
	u32 copy_count = 0;

	// Page counters.
	u32 start_TBP0 = TEX0.TBP0;
	u32 current_TBP0 = start_TBP0;
	int page_x = 0;
	int page_y = 0;

	// Helper to preload a page.
	const auto preload_page = [&TEXA, scale, &psm, &lm_off, &lmtex, &lmtex_map, &lmtex_mapped,
								  page_width, page_height, tex_width, tex_height, copy_queue, &copy_count](int dst_x, int dst_y) {
		if (!lmtex)
		{
			lmtex.reset(g_gs_device->CreateTexture(tex_width, tex_height, 1, GSTexture::Format::Color, false));
			if (!lmtex) [[unlikely]]
			{
				Console.Error("Failed to allocate %dx%d texture for page preloading", tex_width, tex_height);
				return false;
			}

			lmtex_mapped = lmtex->Map(lmtex_map);
		}

		const GSVector4i rect(
			dst_x, dst_y, std::min(dst_x + page_width, tex_width), std::min(dst_y + page_height, tex_height));

		if (lmtex_mapped)
		{
			const size_t mapped_offset = static_cast<size_t>(dst_y) * static_cast<size_t>(lmtex_map.pitch) +
			                             static_cast<size_t>(dst_x) * sizeof(u32);
			psm.rtx(g_gs_renderer->m_mem, lm_off, rect, lmtex_map.bits + mapped_offset,
				lmtex_map.pitch, TEXA);
		}
		else
		{
			// Slow for DX11... page_width * 4 should still be 32 byte aligned for AVX.
			const int pitch = page_width * static_cast<int>(sizeof(u32));
			psm.rtx(g_gs_renderer->m_mem, lm_off, rect, s_unswizzle_buffer, pitch, TEXA);
			if (!lmtex->Update(rect, s_unswizzle_buffer, pitch)) [[unlikely]]
			{
				return false;
			}
		}

		// Upload texture -> render target.
		const bool linear = (scale != 1.0f);
		copy_queue[copy_count++] = {GSVector4(rect) / GSVector4(lmtex->GetSize()).xyxy(),
			GSVector4(rect) * GSVector4(scale).xyxy(), lmtex.get(), BilnIf(linear), 0xf};
		return true;
	};

	// The idea: loop through pages that this texture covers, find targets which overlap, and copy them in.
	// For pages which don't have any targets covering, if preloading is enabled, load that page from local memory.
	// Try to batch as much as possible, ideally this shouldn't be more than a handful of draw calls.
	for (int page_num = 0; page_num < num_pages; page_num++)
	{
		const u32 page_index = static_cast<u32>(page_num);
		const u32 page_byte_index = page_index / 8u;
		const u32 page_bit_mask = 1u << (page_index % 8u);
		const u32 this_start_block = current_TBP0;
		const u32 this_end_block = (current_TBP0 + page_blocks) - 1;
		bool found = false;

		if ((static_cast<u32>(pages_done[page_byte_index]) & page_bit_mask) != 0u)
		{
			goto next_page;
		}

		GL_INS("TC: Searching for block range %x - %x for (%u,%u)", this_start_block, this_end_block, page_x * page_width,
			page_y * page_height);

		for (FastListIterator<Target*> iterator = m_dst[RenderTarget].begin(); iterator != m_dst[RenderTarget].end(); ++iterator)
		{
			const Target* const target = *iterator;
			if (this_start_block >= target->m_TEX0.TBP0 && this_end_block <= target->m_end_block && GSUtil::HasCompatibleBits(target->m_TEX0.PSM, TEX0.PSM))
			{
				GL_INS("TC: Candidate at BP %x BW %d PSM %d", target->m_TEX0.TBP0, target->m_TEX0.TBW, target->m_TEX0.PSM);

				// Can't copy multiple pages when we're past the TBW.. only grab one page at a time then.
				GSVector4i src_rect(page_rect);
				const bool copy_multiple_pages = (target->m_TEX0.TBW == TEX0.TBW && page_x < row_page_increment);
				int available_pages_x = 1;
				int available_pages_y = 1;
				if (copy_multiple_pages)
				{
					// TBW matches, we can copy multiple pages.
					available_pages_x = std::min(width_in_pages, row_page_increment) - page_x;
					available_pages_y = (height_in_pages - page_y);
					src_rect.z = available_pages_x * page_width;
					src_rect.w = available_pages_y * page_height;
				}

				// Why do we do this? Things go really haywire when we try to get surface offsets when
				// the valid rect isn't starting at 0. In most cases, the target has been cleared anyway,
				// so we really should be setting this to 0, not the draw...
				//
				// Guitar Hero needs it, the player meshes don't necessarily touch the corner, and so
				// does Aqua Teen Hunger Force.
				//
				const GSVector4i t_rect(target->m_valid.insert64<0>(0));

				SurfaceOffset so;
				if (this_start_block > target->m_TEX0.TBP0)
				{
					SurfaceOffsetKey sok;
					sok.elems[0].bp = this_start_block;
					sok.elems[0].bw = TEX0.TBW;
					sok.elems[0].psm = TEX0.PSM;
					sok.elems[0].rect = src_rect;
					sok.elems[1].bp = target->m_TEX0.TBP0;
					sok.elems[1].bw = target->m_TEX0.TBW;
					sok.elems[1].psm = target->m_TEX0.PSM;
					sok.elems[1].rect = t_rect;
					so = ComputeSurfaceOffset(sok);
					if (!so.is_valid)
					{
						continue;
					}
				}
				else
				{
					so.is_valid = true;
					so.b2a_offset = src_rect.rintersect(t_rect);
				}

				if (so.b2a_offset.rempty())
					continue;

				// Adjust to what the target actually has.
				if (copy_multiple_pages)
				{
					// Min here because we don't want to go off the end of the target.
					available_pages_x = std::min(available_pages_x, (so.b2a_offset.width() + (psm.pgs.x - 1)) / psm.pgs.x);
					available_pages_y = std::min(available_pages_y, (so.b2a_offset.height() + (psm.pgs.y - 1)) / psm.pgs.y);
				}

				// We might not even have a full page valid..
				const bool linear = (scale != target->m_scale);
				const int src_x_end = so.b2a_offset.z;
				const int src_y_end = so.b2a_offset.w;
				int src_y = so.b2a_offset.y;
				int dst_y = page_y * page_height;
				int current_copy_page = page_num;

				for (int copy_page_y = 0; copy_page_y < available_pages_y; copy_page_y++)
				{
					if (src_y >= src_y_end)
					{
						break;
					}

					const int wanted_height = std::min(tex_height - dst_y, page_height);
					const int copy_height = std::min(src_y_end - src_y, wanted_height);
					int src_x = so.b2a_offset.x;
					int dst_x = page_x * page_width;
					int row_page = current_copy_page;
					pxAssert(dst_y < tex_height && copy_height > 0);

					for (int copy_page_x = 0; copy_page_x < available_pages_x; copy_page_x++)
					{
						if (src_x >= src_x_end)
						{
							break;
						}

						const u32 row_page_index = static_cast<u32>(row_page);
						const u32 row_page_byte_index = row_page_index / 8u;
						const u32 row_page_bit_mask = 1u << (row_page_index % 8u);
						if ((static_cast<u32>(pages_done[row_page_byte_index]) & row_page_bit_mask) == 0u)
						{
							pages_done[row_page_byte_index] = static_cast<u8>(static_cast<u32>(pages_done[row_page_byte_index]) | row_page_bit_mask);

							// In case a whole page isn't valid.
							const int wanted_width = std::min(tex_width - dst_x, page_width);
							const int copy_width = std::min(src_x_end - src_x, wanted_width);
							pxAssert(dst_x < tex_width && copy_width > 0);

							// Preload any missing parts. This will  happen when the valid rect isn't page aligned.
							if (preload && (copy_width < wanted_width || copy_height < wanted_height))
							{
								if (!preload_page(dst_x, dst_y)) [[unlikely]]
									return nullptr;
							}

							GL_INS("TC:  Copy from %d,%d -> %d,%d (%dx%d)", src_x, src_y, dst_x, dst_y, copy_width, copy_height);
							copy_queue[copy_count++] = {
								(GSVector4(src_x, src_y, src_x + copy_width, src_y + copy_height) *
									GSVector4(target->m_scale).xyxy()) /
									GSVector4(target->m_texture->GetSize()).xyxy(),
								GSVector4(dst_x, dst_y, dst_x + copy_width, dst_y + copy_height) *
									GSVector4(scale).xyxy(),
								target->m_texture, BilnIf(linear), 0xf};
						}

						row_page++;
						src_x += page_width;
						dst_x += page_width;
					}

					current_copy_page += width_in_pages;
					src_y += page_height;
					dst_y += page_height;
				}

				found = true;
				break;
			}
		}

		if (!found)
		{
			if (preload)
			{
				pages_done[page_byte_index] = static_cast<u8>(static_cast<u32>(pages_done[page_byte_index]) | page_bit_mask);

				GL_INS("TC:  *** NOT FOUND, preloading from local memory");
				const int dst_x = page_x * page_width;
				const int dst_y = page_y * page_height;
				if (!preload_page(dst_x, dst_y)) [[unlikely]]
				{
					return nullptr;
				}
			}
			else
			{
				GL_INS("TC:  *** NOT FOUND");
			}
		}

	next_page:
		current_TBP0 += page_blocks;
		page_x++;
		if (page_x == width_in_pages)
		{
			start_TBP0 += page_block_increment;
			current_TBP0 = start_TBP0;
			page_x = 0;
			page_y++;
		}
	}

	// If we didn't find anything, abort.
	if (copy_count == 0)
	{
		GL_INS("TC: No sources found.");
		return nullptr;
	}

	// Actually do the drawing.
	if (lmtex_mapped)
	{
		lmtex->Unmap();
	}

	// Allocate our render target for drawing everything to.
	GSTexture* dtex = g_gs_device->CreateFeedbackTarget(scaled_width, scaled_height, GSTexture::Format::Color, true);
	if (!dtex) [[unlikely]]
	{
		Console.Error("TC: Failed to allocate %dx%d merged dest texture", scaled_width, scaled_height);
		return nullptr;
	}
	DbgCon.Warning("TC: Merged %d", m_source_memory_usage);
	m_source_memory_usage += dtex->GetMemUsage();

	// A partial render-target page overlays its full local-memory preload.
	pxAssert(copy_count <= capacity);
	g_gs_device->SortMultiStretchRects(copy_queue, copy_count, lmtex.get());
	g_gs_device->DrawMultiStretchRects(copy_queue, copy_count, dtex);

	Source* src = new Source(TEX0, TEXA);
	src->m_texture = dtex;
	src->m_scale = scale;
	src->m_unscaled_size = GSVector2i(tex_width, tex_height);
	src->m_end_block = end_block;
	src->m_target = true;

	// Can't use the normal SetPages() here, it'll try to use TW/TH, which might be bad.
	const GSOffset offset = g_gs_renderer->m_mem.GetOffset(TEX0.TBP0, TEX0.TBW, TEX0.PSM);
	src->m_pages = offset.pageLooperForRect(GSVector4i(0, 0, tex_width, tex_height));
	m_src.Add(src);

	return src;
}

// This really needs a better home...
extern bool FMVstarted;

GSTextureCache::HashCacheEntry* GSTextureCache::LookupHashCache(const GIFRegTEX0& TEX0, const GIFRegTEXA& TEXA, bool& paltex, const u32* clut, const GSVector2i* lod, SourceRegion region)
{
	// don't bother hashing if we're not dumping or replacing.
	const bool dump = GSConfig.DumpReplaceableTextures && (!FMVstarted || GSConfig.DumpTexturesWithFMVActive) &&
	                  (clut ? GSConfig.DumpPaletteTextures : GSConfig.DumpDirectTextures);
	const bool replace = GSConfig.LoadTextureReplacements && GSTextureReplacements::HasAnyReplacementTextures();
	bool can_cache = (TEX0.PSM >= PSMT8H && TEX0.PSM <= PSMT4HH) ? CanPreloadTextureSize(TEX0.TW, TEX0.TH) : CanCacheTextureSize(TEX0.TW, TEX0.TH);
	if (!dump && !replace && !can_cache)
	{
		return nullptr;
	}

	// need the hash either for replacing, dumping or caching.
	// if dumping/replacing is on, we compute the clut hash regardless, since replacements aren't indexed
	HashCacheKey key{HashCacheKey::Create(TEX0, TEXA, (dump || replace || !paltex) ? clut : nullptr, lod, region)};

	// handle dumping first, this is mostly isolated.
	if (dump)
	{
		// dump base level
		GSTextureReplacements::DumpTexture(key, TEX0, TEXA, region, g_gs_renderer->m_mem, 0);

		// and the mips
		if (lod && GSConfig.DumpReplaceableMipmaps)
		{
			const int basemip = lod->x;
			const int nmips = lod->y - lod->x + 1;
			for (int mip = 1; mip < nmips; mip++)
			{
				const GIFRegTEX0 MIP_TEX0{g_gs_renderer->GetTex0Layer(basemip + mip)};
				GSTextureReplacements::DumpTexture(key, MIP_TEX0, TEXA, region, g_gs_renderer->m_mem, mip);
			}
		}
	}

	// check with the full key
	HashCacheMap::iterator iterator = m_hash_cache.find(key);

	// if this fails, and paltex is on, try indexed texture
	const bool needs_second_lookup = paltex && (dump || replace);
	if (needs_second_lookup && iterator == m_hash_cache.end())
	{
		iterator = m_hash_cache.find(key.WithRemovedCLUTHash());
	}

	// did we find either a replacement, cached/indexed texture?
	if (iterator != m_hash_cache.end())
	{
		// super easy, cache hit. remove paltex if it's a replacement texture.
		GL_CACHE("TC: HC Hit: %" PRIx64 " %" PRIx64 " R-%ux%u", key.TEX0Hash, key.CLUTHash, key.region_width, key.region_height);
		HashCacheEntry* const entry = &iterator->second;
		if (GSConfig.HWAdaptiveTextureCache && m_hash_cache_budget && !entry->is_replacement && entry->refcount == 0)
		{
			if (m_src.m_cache_frame - entry->idle_since > NORMAL_HASH_CACHE_AGE)
			{
				g_perfmon.Put(GSPerfMon::RetainedTextureHits, 1);
				++m_adaptive_stats.late_hits;
			}
			entry->reused = true;
		}
		paltex &= (entry->texture->GetFormat() == GSTexture::Format::UNorm8);
		entry->refcount++;
		return entry;
	}

	// cache miss.
	GL_CACHE("TC: HC Miss: %" PRIx64 " %" PRIx64 " R-%ux%u", key.TEX0Hash, key.CLUTHash, key.region_width, key.region_height);

	// check for a replacement texture with the full clut key
	if (replace)
	{
		bool replacement_texture_pending = false;
		std::pair<u8, u8> alpha_minmax;
		GSTexture* replacement_tex = GSTextureReplacements::LookupReplacementTexture(key, lod != nullptr,
			&replacement_texture_pending, &alpha_minmax);
		if (replacement_tex)
		{
			// found a replacement texture! insert it into the hash cache, and clear paltex (since it's not indexed)
			paltex = false;
			const HashCacheEntry entry{replacement_tex, 1u, 0u, alpha_minmax, true, true};
			m_hash_cache_replacement_memory_usage += entry.texture->GetMemUsage();
			return &m_hash_cache.emplace(key, entry).first->second;
		}
		else if (
			replacement_texture_pending ||

			// With preloading + paltex; when there's multiple textures with the same vram data, but different
			// palettes, if we don't replace all of them, the first one to get loaded in will prevent any of the
			// others from getting tested for replacement. So, disable paltex for the textures when any of the
			// palette variants have replacements.
			(paltex && GSTextureReplacements::HasReplacementTextureWithOtherPalette(key)))
		{
			// We didn't have a texture immediately, but there is a replacement available (and being loaded).
			// so clear paltex, since when it gets injected back, it's not going to be indexed.
			paltex = false;

			// If the hash cache is disabled, this will be false, and we need to force it to be cached,
			// so that when the replacement comes back, there's something for it to swap with.
			can_cache = true;
		}
	}

	// Using paltex without full preloading is a disaster case here. basically, unless *all* textures are
	// replaced, any texture can get populated without the hash cache, which means it'll get partial invalidated,
	// and unless it's 100% removed, this partial texture will always take precedence over future hash cache
	// lookups, making replacements impossible.
	if (paltex && !can_cache && TEX0.TW <= MAXIMUM_TEXTURE_HASH_CACHE_SIZE && TEX0.TH <= MAXIMUM_TEXTURE_HASH_CACHE_SIZE)
	{
		// We only need to remove paltex here if we're dumping, because we need all the palette permutations.
		paltex &= !dump;

		// We need to get it into the hash cache for dumping and replacing, because of the issue above.
		can_cache = true;
	}

	// if this texture isn't cacheable, bail out now since we don't want to waste time preloading it
	if (!can_cache)
	{
		return nullptr;
	}

	// expand/upload texture
	const int tw = region.HasX() ? region.GetWidth() : static_cast<int>(1u << TEX0.TW);
	const int th = region.HasY() ? region.GetHeight() : static_cast<int>(1u << TEX0.TH);
	const int tlevels = lod ? (GSConfig.HWMipmap ? std::min(lod->y - lod->x + 1, GSDevice::GetMipmapLevelsForSize(tw, th)) : -1) : 1;
	const GSTexture::Format format = paltex ? GSTexture::Format::UNorm8 : GSTexture::Format::Color;
	if (!dump && !replace && GSConfig.HWAdaptiveTextureCache && m_hash_cache_budget)
	{
		const u64 used = GetTotalHashCacheMemoryUsage();
		const u64 cap = *m_hash_cache_budget;
		const int levels = tlevels < 0 ? GSDevice::GetMipmapLevelsForSize(tw, th) : tlevels;
		if (used >= cap || GSTexture::EstimateMemoryUsage(format, tw, th, levels) > cap - used)
		{
			++m_adaptive_stats.rejected;
			return nullptr;
		}
	}
	GSTexture* tex = g_gs_device->CreateTexture(tw, th, tlevels, format);
	if (!tex)
	{
		// out of video memory if we hit here
		return nullptr;
	}

	// compute alpha minmax on all textures, unless paltex is on, because not all CLUT colors are used.
	const bool compute_alpha_minmax = !paltex;
	std::pair<u8, u8> alpha_minmax = {0u, 255u};

	// upload base level
	PreloadTexture(TEX0, TEXA, region, g_gs_renderer->m_mem, paltex, tex, 0, compute_alpha_minmax ? &alpha_minmax : nullptr);

	// upload mips if present
	if (lod)
	{
		const int basemip = lod->x;
		for (int mip = 1; mip < tlevels; mip++)
		{
			const GIFRegTEX0 MIP_TEX0{g_gs_renderer->GetTex0Layer(basemip + mip)};
			std::pair<u8, u8> mip_alpha_minmax;
			PreloadTexture(MIP_TEX0, TEXA, region.AdjustForMipmap(mip), g_gs_renderer->m_mem, paltex, tex, mip,
				compute_alpha_minmax ? &mip_alpha_minmax : nullptr);
			if (compute_alpha_minmax)
			{
				alpha_minmax.first = std::min(alpha_minmax.first, mip_alpha_minmax.first);
				alpha_minmax.second = std::max(alpha_minmax.second, mip_alpha_minmax.second);
			}
		}

		tex->ClearMipmapGenerationFlag();
	}

	// remove the palette hash when using paltex/indexed
	if (paltex)
	{
		key.RemoveCLUTHash();
	}

	// insert into the cache cache, and we're done
	const HashCacheEntry entry{tex, 1u, 0u, alpha_minmax, compute_alpha_minmax, false};
	m_hash_cache_memory_usage += tex->GetMemUsage();
	return &m_hash_cache.emplace(key, entry).first->second;
}

GSTextureCache::HashCacheMap::iterator GSTextureCache::RemoveFromHashCache(HashCacheMap::iterator iterator, bool release)
{
	const HashCacheEntry& entry = iterator->second;
	const u64 mem_usage = entry.texture->GetMemUsage();
	if (entry.is_replacement)
	{
		m_hash_cache_replacement_memory_usage -= mem_usage;
	}
	else
	{
		m_hash_cache_memory_usage -= mem_usage;
	}
	if (release)
	{
		++m_adaptive_stats.pressure_evictions;
		delete entry.texture;
	}
	else
		g_gs_device->Recycle(entry.texture);
	return m_hash_cache.erase(iterator);
}

void GSTextureCache::UpdateHashCacheBudget()
{
	if (!GSConfig.HWAdaptiveTextureCache)
	{
		m_hash_cache_budget.reset();
		m_budget_sample_countdown = 0;
		return;
	}
	if (m_budget_sample_countdown)
	{
		--m_budget_sample_countdown;
		return;
	}
	m_budget_sample_countdown = 29;
	const auto memory = g_gs_device->GetLocalMemoryBudget();
	if (!memory)
	{
		m_hash_cache_budget.reset();
		return;
	}
	// Leave one eighth of the driver budget free for other render resources.
	// Cap this cache at one quarter, even when the adapter has ample headroom.
	const u64 resident = GetTotalHashCacheMemoryUsage();
	const u64 target_usage = memory->budget - memory->budget / 8;
	const u64 cap = memory->budget / 4;
	if (memory->usage >= target_usage)
		m_hash_cache_budget = std::min(cap, resident - std::min(resident, memory->usage - target_usage));
	else
		m_hash_cache_budget = std::min(cap, resident + (target_usage - memory->usage));
	m_adaptive_stats.peak_cache_bytes = std::max(m_adaptive_stats.peak_cache_bytes, resident);
	if (!m_adaptive_stats.samples || *m_hash_cache_budget < m_adaptive_stats.min_cache_budget)
		m_adaptive_stats.min_cache_budget = *m_hash_cache_budget;
	++m_adaptive_stats.samples;
	if (resident > *m_hash_cache_budget)
		AgeHashCache(false);
}

void GSTextureCache::AgeHashCache(bool advance_age)
{
	// Where did this number come from?
	// A game called Corvette draws its background FMVs with a ton of 17x17 tiles, which ends up
	// being about 600 texture uploads per frame. We'll use 800 as an upper bound for a bit of
	// a buffer, hopefully nothing's going to end up with more textures than that.
	constexpr u32 MAX_HASH_CACHE_SIZE = 800;
	const auto over_budget = [this]() { return m_hash_cache_budget && GetTotalHashCacheMemoryUsage() > *m_hash_cache_budget; };
	// Allow a longer reuse interval only while the cache has ample room.
	// The normal admission and eviction limits still apply to every texture.
	u32 reuse_age = NORMAL_HASH_CACHE_AGE;
	if (m_hash_cache_budget)
	{
		const bool spare_capacity = GetTotalHashCacheMemoryUsage() < *m_hash_cache_budget / 4u;
		reuse_age *= spare_capacity ? 8u : 4u;
	}
	const bool collect_idle = m_hash_cache.size() > MAX_HASH_CACHE_SIZE || over_budget();
	if (advance_age)
	{
		++m_src.m_cache_frame;
		if (!collect_idle && m_cache_scan_delay && reuse_age == m_cache_reuse_age)
		{
			--m_cache_scan_delay;
			return;
		}
	}
	// A newly released texture cannot expire for at least the normal
	// lifetime. Pressure and policy changes always bypass the countdown.
	m_cache_reuse_age = reuse_age;
	m_cache_scan_delay = NORMAL_HASH_CACHE_AGE;
	if (collect_idle)
	{
		s_hash_cache_purge_list.clear();
	}

	for (auto it = m_hash_cache.begin(); it != m_hash_cache.end();)
	{
		HashCacheEntry& entry = it->second;
		if (entry.refcount == 0)
		{
			const u32 max_age = (entry.reused && !entry.is_replacement) ? reuse_age : NORMAL_HASH_CACHE_AGE;
			const u32 age = m_src.m_cache_frame - entry.idle_since;
			if (advance_age && age > max_age)
			{
				it = RemoveFromHashCache(it, over_budget());
				continue;
			}
			m_cache_scan_delay = std::min(m_cache_scan_delay, max_age - std::min(age, max_age));
			if (collect_idle)
			{
				s_hash_cache_purge_list.emplace_back(it, static_cast<s32>(age));
			}
		}
		++it;
	}
	if (m_hash_cache.size() <= MAX_HASH_CACHE_SIZE && !over_budget())
	{
		return;
	}

	// Drop the oldest idle entries first. Referenced sources stay valid.
	std::sort(s_hash_cache_purge_list.begin(), s_hash_cache_purge_list.end(),
		[](const auto& lhs, const auto& rhs) { return lhs.second > rhs.second; });
	for (const auto& candidate : s_hash_cache_purge_list)
	{
		const bool pressure = over_budget();
		if (!pressure && m_hash_cache.size() <= MAX_HASH_CACHE_SIZE)
			break;
		RemoveFromHashCache(candidate.first, pressure);
	}
}

GSTextureCache::Target* GSTextureCache::Target::Create(const TargetCreateParams& params)
{
	const int scaled_w = static_cast<int>(std::ceil(static_cast<float>(params.unscaled_size.x) * params.scale));
	const int scaled_h = static_cast<int>(std::ceil(static_cast<float>(params.unscaled_size.y) * params.scale));
	const TargetSurfaceDescriptor surface_descriptor = GetTargetSurfaceDescriptor(params.target_type);
	GSTexture* const texture = g_gs_device->FetchSurface(surface_descriptor.usage, scaled_w, scaled_h, 1, surface_descriptor.format, params.clear, PreferReusedLabelledTexture());
	if (!texture)
	{
		return nullptr;
	}

	Target* const target = new Target(params.texture_register, surface_descriptor.target_type, params.unscaled_size, params.scale, texture);

	g_texture_cache->m_target_memory_usage += target->m_texture->GetMemUsage();

	g_texture_cache->m_dst[surface_descriptor.target_type].push_front(target);

	target->UpdateTextureDebugName();

	return target;
}

GSTexture* GSTextureCache::LookupPaletteSource(u32 CBP, u32 CPSM, u32 CBW, GSVector2i& offset, float* scale, const GSVector2i& size)
{
	for (Target* const target : m_dst[RenderTarget])
	{
		if (!target->m_used)
		{
			continue;
		}

		GSVector2i this_offset;
		if (target->m_TEX0.TBP0 == CBP)
		{
			// Exact match, this one's likely fine, unless the format is different.
			if (target->m_TEX0.PSM != CPSM || (CBW != 0 && target->m_TEX0.TBW != CBW))
			{
				continue;
			}

			GL_INS("TC: Exact match on BP 0x%04x BW %u", target->m_TEX0.TBP0, target->m_TEX0.TBW);
			this_offset.x = 0;
			this_offset.y = 0;

			// If we're using native scaling we can take this opertunity to downscale the target, it should maintain this.
			if (GSConfig.UserHacks_NativeScaling != GSNativeScaling::Off && target->m_scale > 1.0f)
			{
				GSTexture* const replacement_texture = g_gs_device->CreateCompatible(target->m_texture, target->GetUnscaledSize(), false);
				if (!replacement_texture)
				{
					return nullptr;
				}

				g_gs_device->StretchRectAuto(target->m_texture, replacement_texture, Nearest);
				m_target_memory_usage = (m_target_memory_usage - target->m_texture->GetMemUsage()) + replacement_texture->GetMemUsage();
				g_gs_device->Recycle(target->m_texture);

				target->m_texture = replacement_texture;
				target->m_scale = 1.0f;
				target->m_downscaled = true;
			}
		}
		else if (GSConfig.UserHacks_GPUTargetCLUTMode == GSGPUTargetCLUTMode::InsideTarget &&
				 target->m_TEX0.TBP0 < CBP && target->m_end_block >= CBP)
		{
			// If it's more than one group of 4 blocks, it's probably going to fail, horribly.
			if ((size.x > GSLocalMemory::m_psm[CPSM].bs.x || size.y > GSLocalMemory::m_psm[CPSM].bs.y) && (CBP & 0x3u) != (target->m_TEX0.TBP0 & 0x3u))
			{
				continue;
			}
			// Somewhere within this target, can we find it?
			const GSVector4i rc(0, 0, size.x, size.y);
			const SurfaceOffsetKeyElem source_key = {
				.psm = CPSM,
				.bp = CBP,
				.bw = std::max<u32>(CBW, 0u),
				.rect = rc,
			};
			const SurfaceOffset surface_offset = ComputeSurfaceOffset(source_key, target);
			if (!surface_offset.is_valid)
			{
				continue;
			}

			GL_INS("TC: Match inside RT at BP 0x%04X-0x%04X BW %u", target->m_TEX0.TBP0, target->m_end_block, target->m_TEX0.TBW);
			this_offset.x = surface_offset.b2a_offset.left;
			this_offset.y = surface_offset.b2a_offset.top;
		}
		else
		{
			// Not inside this target or not aligned, skip.
			continue;
		}

		// Make sure the clut isn't in an area of the target where the EE has overwritten it.
		// Otherwise, we'll be using stale data on the CPU.
		if (!target->m_dirty.empty())
		{
			GL_INS("TC: Candidate is dirty, checking");

			const GSVector4i clut_rc(this_offset.x, this_offset.y, this_offset.x + size.x, this_offset.y + size.y);
			bool is_dirty = false;
			for (const GSDirtyRect& dirty : target->m_dirty)
			{
				if (!dirty.GetDirtyRect(target->m_TEX0, false).rintersect(clut_rc).rempty())
				{
					GL_INS("TC: Dirty rectangle overlaps CLUT rectangle, skipping");
					is_dirty = true;
					break;
				}
			}
			if (is_dirty)
			{
				continue;
			}
		}

		GSRendererHW::GetInstance()->m_mem.m_clut.SetGPUTextureDirty(target->m_last_draw, target->m_texture);

		offset = this_offset;
		*scale = target->m_scale;

		target->UnscaleRTAlpha();

		return target->m_texture;
	}

	return nullptr;
}

std::shared_ptr<GSTextureCache::Palette> GSTextureCache::LookupPaletteObject(const u32* clut, u16 pal, bool need_gs_texture)
{
	return m_palette_map.LookupPalette(clut, pal, need_gs_texture);
}

// A deferred clear is uniform even when a download starts inside a
// swizzled block. Fill complete blocks in bulk and mask just the edges.
static void StoreClear(GSLocalMemory& mem, const GSOffset& off, const GSVector4i& rect,
	u32 clear, u32 write_mask, bool packed)
{
	const u32 mask = packed ? 0xffffffffu : write_mask;
	const u32 color = packed ? GSLocalMemory::PackFrame16(clear) * 0x10001u : (clear & mask);
	const auto edge = [&](const GSVector4i& area) {
		if (area.rempty())
		{
			return;
		}
		for (int y = area.top; y < area.bottom; ++y)
		{
			const auto row = off.paMulti(area.left, y);
			for (int x = 0; x < area.width(); ++x)
			{
				const u32 address = row.value(x);
				if (packed)
				{
					mem.vm16()[address] = static_cast<u16>(color);
				}
				else
				{
					u32& pixel = mem.vm32()[address];
					pixel = (pixel & ~mask) | color;
				}
			}
		}
	};

	const GSVector4i inner = rect.ralign<Align_Inside>(GSVector2i(packed ? 16 : 8, 8));
	if (inner.rempty())
	{
		edge(rect);
		return;
	}

	off.loopBlocks(inner, [&](u32 block) {
		u32* const pixels = reinterpret_cast<u32*>(mem.BlockPtr(block));
		if (mask == 0xffffffffu)
		{
			std::fill_n(pixels, 64, color);
		}
		else
		{
			for (int i = 0; i < 64; ++i)
			{
				pixels[i] = (pixels[i] & ~mask) | color;
			}
		}
	});
	if (!inner.eq(rect))
	{
		edge(GSVector4i(rect.left, rect.top, rect.right, inner.top));
		edge(GSVector4i(rect.left, inner.top, inner.left, inner.bottom));
		edge(GSVector4i(inner.right, inner.top, rect.right, inner.bottom));
		edge(GSVector4i(rect.left, inner.bottom, rect.right, rect.bottom));
	}
}

bool GSTextureCache::Read(Target* t, const GSVector4i& r)
{
	if (r.rempty() || DirtyOverlapsRead(*t, r))
	{
		return false;
	}

	const GIFRegTEX0& TEX0 = t->m_TEX0;
	const bool is_depth = (t->m_type == DepthStencil);

	GSTexture::Format fmt;
	ShaderConvert ps_shader;
	std::unique_ptr<GSDownloadTexture>* dltex;
	switch (TEX0.PSM)
	{
		case PSMCT32:
		case PSMCT24:
		case PSMZ32:
		case PSMZ24:
		{
			// If we're downloading a depth buffer that's been reinterpreted as a color
			// format, convert it to integer. The format/swizzle is likely wrong, but it's
			// better than writing back FP values to local memory.
			if (is_depth)
			{
				fmt = GSTexture::Format::UInt32;
				ps_shader = ShaderConvert::DEPTH32_TO_32_BITS;
				dltex = &m_uint32_download_texture;
			}
			else
			{
				fmt = GSTexture::Format::Color;
				if (t->m_rt_alpha_scale)
				{
					ps_shader = ShaderConvert::RTA_DECORRECTION;
				}
				else
				{
					ps_shader = ShaderConvert::COPY;
				}

				dltex = &m_color_download_texture;
			}
			break;
		}

		case PSMCT16:
		case PSMCT16S:
		case PSMZ16:
		case PSMZ16S:
		{
			fmt = GSTexture::Format::UInt16;
			ps_shader = is_depth ? ShaderConvert::DEPTH32_TO_16_BITS : ShaderConvert::RGB5A1_TO_16_BITS;
			dltex = &m_uint16_download_texture;
			break;
		}

		default:
		{
			return false;
		}
	}

	// Don't overwrite bits which aren't used in the target's format.
	// Stops Burnout 3's sky from breaking when flushing targets to local memory.
	const u32 write_mask = (t->m_valid_rgb ? 0x00FFFFFFu : 0) | (t->m_valid_alpha_low ? 0x0F000000u : 0) | (t->m_valid_alpha_high ? 0xF0000000u : 0);
	if (write_mask == 0)
	{
		DbgCon.Warning("Not reading back target %x PSM %s due to no write mask", TEX0.TBP0, GSUtil::GetPSMName(TEX0.PSM));
		return false;
	}

	GL_PERF("TC: Read Back Target: (0x%x)[fmt: 0x%x]. Size %dx%d", TEX0.TBP0, TEX0.PSM, r.width(), r.height());

	const GSVector4 src(GSVector4(r) * GSVector4(t->m_scale) / GSVector4(t->m_texture->GetSize()).xyxy());
	const GSVector4i drc(0, 0, r.width(), r.height());
	const bool copy_color = t->m_type == RenderTarget && ps_shader == ShaderConvert::COPY;
	const bool direct_read = copy_color && t->m_scale == 1.0f;
	const GSOffset off = g_gs_renderer->m_mem.GetOffset(TEX0.TBP0, TEX0.TBW, TEX0.PSM);

	// A deferred clear is uniform at any scale. Keep it deferred and avoid
	// submitting a GPU download just to recover a color we already have.
	const bool pack_color = ps_shader == ShaderConvert::RGB5A1_TO_16_BITS;
	if ((copy_color || pack_color) && t->m_texture->GetState() == GSTexture::State::Cleared &&
		t->m_texture->GetFormat() == GSTexture::Format::Color)
	{
		StoreClear(g_gs_renderer->m_mem, off, r, t->m_texture->GetClearColor(), write_mask, pack_color);
		return true;
	}

	if (!PrepareDownloadTexture(drc.z, drc.w, fmt, dltex))
	{
		return false;
	}

	if (direct_read)
	{
		dltex->get()->CopyFromTexture(drc, t->m_texture, r, 0, true);
	}
	else
	{
		GSTexture* const temporary_texture = g_gs_device->CreateRenderTarget(drc.z, drc.w, fmt, false);
		if (temporary_texture)
		{
			g_gs_device->StretchRect(t->m_texture, src, temporary_texture, GSVector4(drc), ps_shader, Nearest);
			dltex->get()->CopyFromTexture(drc, temporary_texture, drc, 0, true);
			g_gs_device->Recycle(temporary_texture);
		}
		else
		{
			Console.Error("Failed to allocate temporary %dx%d target for read.", drc.z, drc.w);
			return false;
		}
	}

	dltex->get()->Flush();
	if (!dltex->get()->Map(drc))
	{
		return false;
	}

	// Why does WritePixelNN() not take a const pointer?
	u8* const bits = const_cast<u8*>(dltex->get()->GetMapPointer());
	const u32 pitch = dltex->get()->GetMapPitch();

	switch (TEX0.PSM)
	{
		case PSMCT32:
		case PSMZ32:
		case PSMCT24:
		case PSMZ24:
		{
			MULTI_ISA_SELECT(WriteDownloadBlocks)(g_gs_renderer->m_mem, off, r, bits, static_cast<int>(pitch), write_mask);
			break;
		}
		case PSMCT16:
		case PSMCT16S:
		case PSMZ16:
		case PSMZ16S:
		{
			MULTI_ISA_SELECT(WriteDownloadBlocks)(g_gs_renderer->m_mem, off, r, bits, static_cast<int>(pitch), 0xffffu);
			break;
		}

		default:
		{
			Console.Error("Unknown PSM %u on Read", TEX0.PSM);
			dltex->get()->Unmap();
			return false;
		}
	}

	dltex->get()->Unmap();
	return true;
}

void GSTextureCache::Read(Source* t, const GSVector4i& r)
{
	if (r.rempty())
	{
		return;
	}

	const GSVector4i drc(0, 0, r.width(), r.height());

	if (!PrepareDownloadTexture(drc.z, drc.w, GSTexture::Format::Color, &m_color_download_texture))
	{
		return;
	}

	m_color_download_texture->CopyFromTexture(drc, t->m_texture, r, 0, true);
	m_color_download_texture->Flush();

	if (!m_color_download_texture->Map(drc))
	{
		return;
	}

	const GSOffset off = g_gs_renderer->m_mem.GetOffset(t->m_TEX0.TBP0, t->m_TEX0.TBW, t->m_TEX0.PSM);
	const u8* const bits = m_color_download_texture->GetMapPointer();
	const u32 pitch = m_color_download_texture->GetMapPitch();
	if (t->m_TEX0.PSM == PSMCT32 || t->m_TEX0.PSM == PSMCT24)
	{
		MULTI_ISA_SELECT(WriteDownloadBlocks)(g_gs_renderer->m_mem, off, r, bits, static_cast<int>(pitch), 0xffffffffu);
	}
	else
	{
		g_gs_renderer->m_mem.WritePixel32(const_cast<u8*>(bits), pitch, off, r);
	}
	m_color_download_texture->Unmap();
}

// GSTextureCache::Surface

GSTextureCache::Surface::Surface() = default;

bool GSTextureCache::Surface::Inside(u32 bp, u32 bw, u32 psm, const GSVector4i& rect) const
{
	// Valid only for color formats.
	const GSOffset off(GSLocalMemory::m_psm[psm].info, bp, bw, psm);
	const u32 start_block = off.bnNoWrap(rect.x, rect.y);
	const u32 end_block = off.bnNoWrap(rect.z - 1, rect.w - 1);
	return start_block >= m_TEX0.TBP0 && end_block <= UnwrappedEndBlock();
}

bool GSTextureCache::Surface::OverlapsHelper(const SurfaceOverlapParams& params) const
{
	const GSOffset off(GSLocalMemory::m_psm[params.compared_pixel_storage_mode].info, params.compared_base_block,
		params.compared_buffer_width, params.compared_pixel_storage_mode);

	// Computing the end block from the bottom-right pixel will not be correct for Z formats,
	// as the block swizzle is not sequential.
	u32 end_block = off.bnNoWrap(params.compared_rect.z - 1, params.compared_rect.w - 1);
	u32 start_block = off.bnNoWrap(params.compared_rect.x, params.compared_rect.y);

	// So, if the rectangle we're checking is page-aligned, round the block number up to the end of the page.
	const GSVector2i page_size = GSLocalMemory::m_psm[params.compared_pixel_storage_mode].pgs;
	const u32 rect_right = static_cast<u32>(params.compared_rect.z);
	const u32 rect_bottom = static_cast<u32>(params.compared_rect.w);
	const u32 page_width_mask = static_cast<u32>(page_size.x - 1);
	const u32 page_height_mask = static_cast<u32>(page_size.y - 1);
	constexpr u32 page_block_count = 1u << 5u;
	constexpr u32 page_block_mask = page_block_count - 1u;
	if ((rect_right & page_width_mask) == 0u && (rect_bottom & page_height_mask) == 0u)
	{
		end_block = ((end_block + page_block_mask) & ~page_block_mask) - 1u;
	}
	// Due to block ordering, end can be below start in a page, so if it's within a page, swap them.
	else if (end_block < start_block && (start_block - end_block) < page_block_count)
	{
		std::swap(start_block, end_block);
	}

	return GSTextureCache::CheckOverlap(params.first_range_start, params.first_range_end, start_block, end_block);
}

bool GSTextureCache::Surface::Overlaps(u32 bp, u32 bw, u32 psm, const GSVector4i& rect) const
{
	const SurfaceOverlapParams params{
		.first_range_start = m_TEX0.TBP0,
		.first_range_end = UnwrappedEndBlock(),
		.compared_base_block = bp,
		.compared_buffer_width = bw,
		.compared_pixel_storage_mode = psm,
		.compared_rect = rect,
	};
	return OverlapsHelper(params);
}

// GSTextureCache::Source

GSTextureCache::Source::Source(const GIFRegTEX0& TEX0, const GIFRegTEXA& TEXA)
{
	m_TEX0 = TEX0;
	m_TEXA = TEXA;
}

GSTextureCache::Source::~Source()
{
	// Shared textures are pointers copy. Therefore no allocation
	// to recycle.
	if (!m_shared_texture && !m_from_hash_cache && m_texture)
	{
		if (m_from_target)
		{
			g_texture_cache->m_target_memory_usage -= m_texture->GetMemUsage();
		}
		else
		{
			g_texture_cache->m_source_memory_usage -= m_texture->GetMemUsage();
		}
		g_gs_device->Recycle(m_texture);
	}
}

bool GSTextureCache::Source::IsPaletteFormat() const
{
	return (GSLocalMemory::m_psm[m_TEX0.PSM].pal > 0);
}

void GSTextureCache::Source::SetPages()
{
	const int tw = static_cast<int>(1u << m_TEX0.TW);
	const int th = static_cast<int>(1u << m_TEX0.TH);

	m_repeating = !m_from_hash_cache && m_TEX0.IsRepeating() && !m_region.IsFixedTEX0(tw, th);

	if (m_repeating && !m_target && !CanPreload())
	{
		// TODO: wrong for lupin/invalid tex0
		m_p2t = g_gs_renderer->m_mem.GetPage2TileMap(m_TEX0);
	}

	// Target regions are inverted - we're pointing to an area from the target BP, which might be offset,
	// not an area from the source BP which is definitely offset. So use the target's BP instead, otherwise
	// if the target gets invalidated, and we're offset, and the area doesn't cover us, we won't get removed.
	const GSOffset offset =
		(m_target && m_region.HasEither()) ?
			g_gs_renderer->m_mem.GetOffset(m_from_target_TEX0.TBP0, m_from_target_TEX0.TBW, m_from_target_TEX0.PSM) :
			g_gs_renderer->m_mem.GetOffset(m_TEX0.TBP0, m_TEX0.TBW, m_TEX0.PSM);
	const GSVector4i rect = m_region.GetRect(tw, th);
	m_pages = offset.pageLooperForRect(rect);
}

u32 GSTextureCache::Source::CollectRepeating(SourceWriteBatch& batch, const GSVector4i& r, const GSVector2i& bs)
{
	u32 blocks = 0;
	// Repeating textures use logical block coordinates. Consume runs
	// directly from validity words without swizzling each block.
	const u32 row_blocks = static_cast<u32>(r.width()) >> batch.offset.blockShiftX();
	u32 row = (static_cast<u32>(r.top >> batch.offset.blockShiftY()) << 7) +
	          static_cast<u32>(r.left >> batch.offset.blockShiftX());
	for (int y = r.top; y < r.bottom; y += bs.y, row += 128u)
	{
		int run = r.left;
		u32 column = 0;
		while (column < row_blocks)
		{
			const u32 block = (row + column) % GS_MAX_BLOCKS;
			u32& valid = m_valid[block >> 5u];
			const u32 bit = block & 31u;
			const u32 remaining = std::min(32u - bit, row_blocks - column);
			const u32 flags = valid >> bit;
			if (!(flags & 1u))
			{
				const u32 length = std::min(remaining, static_cast<u32>(std::countr_zero(flags)));
				valid |= (~0u >> (32u - length)) << bit;
				blocks += length;
				column += length;
				continue;
			}
			const int x = r.left + static_cast<int>(column) * bs.x;
			if (run < x)
			{
				Write(batch, GSVector4i(run, y, x, y + bs.y));
			}
			column += std::min(remaining, static_cast<u32>(std::countr_one(flags)));
			run = r.left + static_cast<int>(column) * bs.x;
		}
		if (run < r.right)
		{
			Write(batch, GSVector4i(run, y, r.right, y + bs.y));
		}
	}
	return blocks;
}

u32 GSTextureCache::Source::CollectPhysical(SourceWriteBatch& batch, const GSVector4i& r, const GSVector2i& bs)
{
	u32 blocks = 0;
	GSOffset::BNHelper bn = batch.offset.bnMulti(r.left, r.top);
	for (int y = r.top; y < r.bottom; y += bs.y, bn.nextBlockY())
	{
		int run = r.left;
		int x = r.left;
		for (; x < r.right; x += bs.x, bn.nextBlockX())
		{
			const u32 block = bn.value();
			u32& valid = m_valid[block >> 5u];
			const u32 bit = 1u << (block & 31u);
			if (!(valid & bit))
			{
				valid |= bit;
				++blocks;
				continue;
			}
			if (run < x)
			{
				Write(batch, GSVector4i(run, y, x, y + bs.y));
			}
			run = x + bs.x;
		}
		if (run < x)
		{
			Write(batch, GSVector4i(run, y, x, y + bs.y));
		}
	}
	return blocks;
}

void GSTextureCache::Source::Update(const GSVector4i& rect, int level)
{
	if (level < 0 || level > 6)
	{
		return;
	}

	const u32 layer_index = static_cast<u32>(level);
	const u32 layer_mask = 1u << layer_index;
	m_age = 0;
	if (m_from_target)
	{
		m_from_target->m_age = 0;
	}

	if (m_target || m_from_hash_cache || (m_complete_layers & layer_mask) != 0u)
	{
		return;
	}

	if (CanPreload())
	{
		PreloadLevel(level);
		return;
	}

	const GSVector2i& bs = GSLocalMemory::m_psm[m_TEX0.PSM].bs;
	const int tw = static_cast<int>(1u << m_TEX0.TW);
	const int th = static_cast<int>(1u << m_TEX0.TH);

	GSVector4i r(rect);
	const SourceRegion region = level == 0 ? m_region : m_region.AdjustForMipmap(layer_index);
	const GSVector4i region_rect(region.GetRect(tw, th));

	// Clamp to the same level-relative region used by Flush.
	if (region.HasEither())
	{
		r = r.rintersect(region_rect);
	}

	if (r.rempty())
	{
		return;
	}
	r = r.ralign<Align_Outside>(bs);

	if (region_rect.eq(r.rintersect(region_rect)))
	{
		m_complete_layers |= layer_mask;
	}

	const GSOffset off = g_gs_renderer->m_mem.GetOffset(m_TEX0.TBP0, m_TEX0.TBW, m_TEX0.PSM);

	if (!m_valid)
	{
		m_valid = std::make_unique<u32[]>(GS_MAX_PAGES);
	}

	// Only adjacent dirty blocks share an upload. A valid block ends
	// the run, even when the next dirty block belongs to the same page.
	SourceWriteBatch batch{level, off, {}};
	const u32 blocks = m_repeating ? CollectRepeating(batch, r, bs) : CollectPhysical(batch, r, bs);
	if (blocks > 0)
	{
		const u32 texel_count = static_cast<u32>(bs.x) * static_cast<u32>(bs.y) * blocks;
		// Match Flush's output pitch. Indexed uploads use one byte per
		// texel, expanded color uses four.
		const u32 texel_shift = m_palette ? 0u : 2u;
		g_perfmon.Put(GSPerfMon::Unswizzle, texel_count << texel_shift);
		Flush(batch);
	}
}

void GSTextureCache::Source::UpdateLayer(const GIFRegTEX0& TEX0, const GSVector4i& rect, int layer)
{
	if (layer < 0 || layer > 6)
	{
		return;
	}

	if (m_target) // Yeah keep dreaming
	{
		return;
	}

	const u8 layer_bit = static_cast<u8>(1u << layer);
	if (TEX0 == m_layer_TEX0[layer])
	{
		// Identical registers do not imply complete or still-valid texels.
		if (m_complete_layers & layer_bit)
		{
			return;
		}
	}
	else
	{
		m_complete_layers &= ~layer_bit;
		m_valid_hashes &= ~layer_bit;
		if (m_valid && m_layer_TEX0[layer].U64 != 0)
		{
			std::fill_n(m_valid.get(), GS_MAX_PAGES, 0u);
		}
	}

	const GIFRegTEX0 old_TEX0 = m_TEX0;

	m_layer_TEX0[layer] = TEX0;
	m_TEX0 = TEX0;

	Update(rect, layer);

	m_TEX0 = old_TEX0;
}

void GSTextureCache::Source::Write(SourceWriteBatch& batch, const GSVector4i& r)
{
	// A gap in the previous row can leave several disjoint runs open.
	// Extend only exact horizontal matches touching this row, never gaps.
	for (u32 i = batch.count; i != 0; --i)
	{
		GSVector4i& previous = batch.rect[i - 1];
		if ((previous == r.xwzy()).mask() == 0xff0f)
		{
			previous.bottom = r.bottom;
			return;
		}
	}
	if (batch.count == std::size(batch.rect))
	{
		Flush(batch);
	}
	batch.rect[batch.count++] = r;
}

void GSTextureCache::Source::Flush(SourceWriteBatch& batch)
{
	// This function as written will not work for paletted formats copied from framebuffers
	// because they are 8 or 4 bit formats on the GS and the GS local memory module reads
	// these into an 8 bit format while the D3D surfaces are 32 bit.
	// However the function is never called for these cases.  This is just for information
	// should someone wish to use this function for these cases later.
	const GSLocalMemory::psm_t& psm = GSLocalMemory::m_psm[m_TEX0.PSM];
	const SourceRegion region((batch.layer == 0) ? m_region : m_region.AdjustForMipmap(batch.layer));

	// For the invalid tex0 case, the region might be larger than TEX0.TW/TH.
	// Clamp TW/TH to 11, as GS memory loops around 2048,
	// anything higher than 12 causes a crash when texture mapping isn't supported like in Direct3D11.
	const GSVector2i tex0_tw_th = GSVector2i(std::min(static_cast<int>(m_TEX0.TW), 11), std::min(static_cast<int>(m_TEX0.TH), 11));
	const int tw = std::max(region.GetWidth(), static_cast<int>(1u << static_cast<u32>(tex0_tw_th.x)));
	const int th = std::max(region.GetHeight(), static_cast<int>(1u << static_cast<u32>(tex0_tw_th.y)));
	const GSVector4i tex_r(region.GetRect(tw, th));

	GSLocalMemory& mem = g_gs_renderer->m_mem;
	const GSLocalMemory::readTexture rtx = m_palette ? psm.rtxP : psm.rtx;
	const u32 texel_shift = m_palette ? 0u : 2u;

	for (u32 index = 0; index < batch.count; index++)
	{
		const GSVector4i r(batch.rect[index]);

		// if update rect lies to the left/above of the region rectangle, or extends past the texture bounds, we can't use a direct map
		if ((static_cast<u32>((r > tex_r).mask()) & 0xff00u) == 0u && (static_cast<u32>((tex_r > r).mask()) & 0x00ffu) == 0u)
		{
			GSTexture::GSMap m;
			const GSVector4i map_r(r - tex_r.xyxy());
			if (m_texture->Map(m, &map_r, batch.layer))
			{
				rtx(mem, batch.offset, r, m.bits, m.pitch, m_TEXA);
				m_texture->Unmap();
				continue;
			}
		}

		// Scratch holds the expanded block rectangle, including both clipped
		// edges. Keep the pitch local to that rectangle and split tall uploads
		// at block rows so that fallback reads stay inside the buffer.
		const u32 pitch = VectorAlign(static_cast<u32>(r.width()) << texel_shift);
		const int rows = static_cast<int>(UNSWIZZLE_BUFFER_SIZE / pitch) & -psm.bs.y;
		pxAssertRel(rows > 0, "Texture row exceeds unswizzle buffer");
		for (int y = r.top; y < r.bottom; y += rows)
		{
			const GSVector4i strip(r.left, y, r.right, std::min(y + rows, r.bottom));
			const GSVector4i clipped = strip.rintersect(tex_r);
			if (clipped.rempty())
			{
				continue;
			}

			rtx(mem, batch.offset, strip, s_unswizzle_buffer, static_cast<int>(pitch), m_TEXA);
			const size_t row_offset = static_cast<size_t>(clipped.top - y) * pitch;
			const size_t column_offset = static_cast<size_t>(clipped.left - strip.left) << texel_shift;
			const u8* const source = s_unswizzle_buffer + row_offset + column_offset;
			m_texture->Update(clipped - tex_r.xyxy(), source, static_cast<int>(pitch), batch.layer);
		}
	}

	batch.count = 0;
}

bool GSTextureCache::Source::ClutMatch(const PaletteKey& palette_key)
{
	return PaletteKeyEqual()(palette_key, m_palette_obj->GetPaletteKey());
}

// GSTextureCache::Target

GSTextureCache::Target::Target(GIFRegTEX0 TEX0, int type, const GSVector2i& unscaled_size, float scale, GSTexture* texture)
	: m_type(type)
	, m_used(type == RenderTarget) // FIXME
	, m_valid(GSVector4i::zero())
{
	m_TEX0 = TEX0;
	m_end_block = m_TEX0.TBP0;
	m_unscaled_size = unscaled_size;
	m_scale = scale;
	m_texture = texture;
	m_downscaled = scale == 1.0f && g_gs_renderer->GetUpscaleMultiplier() > 1.0f;

	if ((m_TEX0.PSM & 0x0fu) == static_cast<u32>(PSMCT24))
	{
		m_alpha_min = 128;
		m_alpha_max = 128;
	}
	else
	{
		m_alpha_min = 0;
		m_alpha_max = 0;
	}
	m_32_bits_fmt |= (GSLocalMemory::m_psm[TEX0.PSM].trbpp != 16);
}

GSTextureCache::Target::~Target()
{
	// Targets should never be shared.
	pxAssert(!m_shared_texture);

	if (m_texture)
	{
		g_texture_cache->m_target_memory_usage -= m_texture->GetMemUsage();
		g_gs_device->Recycle(m_texture);
	}

#ifdef PCSX2_DEVBUILD
	// Make sure all sources referencing this target have been removed.
	for (GSTextureCache::Source* src : g_texture_cache->m_src.m_surfaces)
	{
		if (src->m_from_target == this)
		{
			pxFail(fmt::format("Source at TBP {:x} for target at TBP {:x} on target invalidation",
				static_cast<u32>(src->m_TEX0.TBP0), static_cast<u32>(m_TEX0.TBP0))
					.c_str());
			break;
		}
	}
#endif
}

bool GSTextureCache::Target::OverlapsValid(u32 bp, u32 bw, u32 psm, const GSVector4i& rect) const
{
	const u32 valid_start_block = GSLocalMemory::GetStartBlockAddress(m_TEX0.TBP0, m_TEX0.TBW, m_TEX0.PSM, m_valid);
	const SurfaceOverlapParams params{
		.first_range_start = valid_start_block,
		.first_range_end = UnwrappedEndBlock(),
		.compared_base_block = bp,
		.compared_buffer_width = bw,
		.compared_pixel_storage_mode = psm,
		.compared_rect = rect,
	};
	return OverlapsHelper(params);
}

void GSTextureCache::Target::RearrangeTarget(u32 new_bw, bool recycle)
{
	if (!GSConfig.UserHacks_TargetPageRearranging || new_bw == 0 || m_TEX0.TBW == 0 || new_bw == m_TEX0.TBW || m_valid.rempty())
	{
		return;
	}

	const GSLocalMemory::psm_t& t_psm = GSLocalMemory::m_psm[m_TEX0.PSM];
	const int aligned_valid_width = Common::AlignUpPow2(m_valid.z, static_cast<unsigned>(t_psm.pgs.x));
	const int aligned_valid_height = Common::AlignUpPow2(m_valid.w, static_cast<unsigned>(t_psm.pgs.y));
	const int x_size = std::min(aligned_valid_width, std::max(1, static_cast<int>(m_TEX0.TBW) * 64));
	const int y_size = aligned_valid_height;
	const size_t page_count_x = static_cast<size_t>(x_size / t_psm.pgs.x);
	const size_t page_count_y = static_cast<size_t>(y_size / t_psm.pgs.y);
	const size_t page_count = page_count_x * page_count_y;

	PageRectangles<64> storage(page_count);
	auto* const drects = storage.data();
	PageCursor source(0, m_TEX0.TBW, t_psm.pgs);
	PageCursor destination(0, new_bw, t_psm.pgs);
	const GSVector4i page_rect = GSVector4i::loadh(t_psm.pgs);
	u32 ndrects = 0;
	GSVector4i new_valid = GSVector4i::zero();
	GSVector4i new_drawn = GSVector4i::zero();

	Update(false);
	const GSVector4 f_unscaled_size = GSVector4(GSVector4i(m_unscaled_size).xyxy());

	for (size_t page = 0; page < page_count; page++)
	{
		const GSVector4i read_page = page_rect + GSVector4i(source.pos).xyxy();
		const GSVector4i write_page = page_rect + GSVector4i(destination.pos).xyxy();
		source.Advance(t_psm.pgs);
		destination.Advance(t_psm.pgs);
		GSDevice::MultiStretchRect& drect = drects[ndrects++];
		drect.src = m_texture;
		drect.src_rect = GSVector4(read_page) / f_unscaled_size;
		drect.dst_rect = GSVector4(write_page) * GSVector4(m_scale);
		drect.filter = Nearest;
		drect.wmask = 0xF;

		if (!m_valid.rintersect(read_page).rempty())
		{
			if (new_valid.rempty())
			{
				new_valid = write_page;
			}
			else
			{
				new_valid = new_valid.runion(write_page);
			}
		}
		if (!m_drawn_since_read.rintersect(read_page).rempty())
		{
			if (new_drawn.rempty())
			{
				new_drawn = write_page;
			}
			else
			{
				new_drawn = new_drawn.runion(write_page);
			}
		}
	}

	if (ndrects > 0 && !new_valid.rempty())
	{
		const int new_x_size = Common::AlignUpPow2(new_valid.z, static_cast<unsigned>(t_psm.pgs.x));
		const int new_y_size = Common::AlignUpPow2(new_valid.w, static_cast<unsigned>(t_psm.pgs.y));
		const GSVector2i new_scaled_size = {
			static_cast<int>(std::ceil(static_cast<float>(new_x_size) * m_scale)),
			static_cast<int>(std::ceil(static_cast<float>(new_y_size) * m_scale))};

		GSTexture* const texture = g_gs_device->CreateCompatible(m_texture, new_scaled_size, false);

		if (!texture)
		{
			DevCon.Warning("TC: Failed to create target for rearrangement of %x!");
			return;
		}

		const ShaderConvertSelector shader = GetConvertShader(m_texture->IsDepthStencil() ? GSTexture::Format::DepthStencil : GSTexture::Format::Color, m_texture->GetFormat(), t_psm.bpp, t_psm.bpp, 0xF, drects[0].filter);

		g_gs_device->DrawMultiStretchRects(drects, ndrects, texture, shader);

		if (recycle)
		{
			g_gs_device->Recycle(m_texture);
		}

		m_texture = texture;
		m_unscaled_size = GSVector2i(new_x_size, new_y_size);
		m_valid = new_valid;
		m_drawn_since_read = new_drawn;
		m_TEX0.TBW = new_bw;
	}
}

namespace
{
	struct DirtyUpload
	{
		GSTexture* texture;
		const GSTexture::GSMap* map;
		const GSOffset& offset;
		const GIFRegTEXA& texa;
		GSVector4i origin;
		std::pair<u8, u8>& alpha;

		u8* Pixels(const GSVector4i& dst) const
		{
			return map->bits + static_cast<size_t>(dst.y) * map->pitch + static_cast<size_t>(dst.x) * sizeof(u32);
		}

		bool Transfer(const GSVector4i& rect, bool scan_alpha) const
		{
			if (rect.rempty())
			{
				return true;
			}
			if (map && (!scan_alpha || (alpha.first == 0 && alpha.second == 255)))
			{
				g_gs_renderer->m_mem.ReadTexture(offset, rect, Pixels(rect - origin), map->pitch, texa);
				return true;
			}

			// Unswizzle once. Scan cached CPU memory before copying to a
			// potentially write-combined mapping. Keep each strip in bounds.
			const u32 bytes = static_cast<u32>(rect.width()) * sizeof(u32);
			const int pitch = VectorAlign(static_cast<int>(bytes));
			const int rows = static_cast<int>(UNSWIZZLE_BUFFER_SIZE / pitch) & -GSLocalMemory::m_psm[offset.psm()].bs.y;
			if (rows <= 0)
			{
				return false;
			}

			for (int y = rect.y; y < rect.w; y += rows)
			{
				const GSVector4i strip(rect.x, y, rect.z, std::min(y + rows, rect.w));
				const GSVector4i dst = strip - origin;
				g_gs_renderer->m_mem.ReadTexture(offset, strip, s_unswizzle_buffer, pitch, texa);
				if (scan_alpha && (alpha.first != 0 || alpha.second != 255))
				{
					const auto range = GSGetRGBA8AlphaMinMax(s_unswizzle_buffer, strip.width(), strip.height(), pitch);
					alpha.first = std::min(alpha.first, range.first);
					alpha.second = std::max(alpha.second, range.second);
				}
				if (map)
				{
					const StringUtil::StridedMemoryExtent extent{.row_bytes = bytes, .row_count = static_cast<size_t>(strip.height())};
					if (!StringUtil::StrideMemCpy(Pixels(dst), map->pitch, s_unswizzle_buffer, pitch, extent))
					{
						return false;
					}
				}
				else if (!texture->Update(dst, s_unswizzle_buffer, pitch))
				{
					return false;
				}
			}
			return true;
		}
	};
} // namespace

void GSTextureCache::Target::Update(bool cannot_scale)
{
	m_age = 0;

	// FIXME: the union of the rects may also update wrong parts of the render target (but a lot faster :)
	// GH: it must be doable
	// 1/ rescale the new t to the good size
	// 2/ copy each rectangle (rescale the rectangle) (use CopyRect or multiple vertex)
	// Alternate
	// 1/ uses multiple vertex rectangle

	if (m_dirty.empty())
	{
		return;
	}

	// No handling please
	if (m_type == DepthStencil && GSConfig.UserHacks_DisableDepthSupport)
	{
		// do the most likely thing a direct write would do, clear it
		GL_INS("TC: ERROR: Update DepthStencil dummy");
		m_dirty.clear();
		return;
	}

	const GSVector4i total_rect = m_dirty.GetTotalRect(m_TEX0, m_unscaled_size);
	if (total_rect.rempty())
	{
		GL_INS("TC: ERROR: Nothing to update?");
		m_dirty.clear();
		return;
	}

	const GSVector4i t_offset(total_rect.xyxy());
	const GSVector4i t_size(total_rect - t_offset);
	const GSVector4 t_sizef(t_size.zwzw());

	// This'll leave undefined data in pixels that we're not reading from... shouldn't hurt anything.
	GSTexture* const t = g_gs_device->CreateTexture(t_size.z, t_size.w, 1, GSTexture::Format::Color);
	if (!t) [[unlikely]]
	{
		Console.Error("Failed to allocate %dx%d for update source", t_size.z, t_size.w);
		return;
	}

	GSTexture::GSMap m;
	const bool mapped = t->Map(m);

	GIFRegTEXA TEXA = {};
	TEXA.AEM = 0;
	TEXA.TA0 = 0;
	TEXA.TA1 = 0x80;

	// Bilinear filtering this is probably not a good thing, at least in native, but upscaling Nearest can be gross and messy.
	// It's needed for depth, though.. filtering depth doesn't make much sense, but SMT3 needs it..
	const bool upscaled = (m_scale != 1.0f);
	const bool is_depth = m_type == DepthStencil;
	const bool override_linear = (upscaled && GSConfig.UserHacks_BilinearHack == GSBilinearDirtyMode::ForceBilinear);
	const bool linear = (upscaled && ((!is_depth && GSConfig.UserHacks_BilinearHack != GSBilinearDirtyMode::ForceNearest) || is_depth));

	PageRectangles<8> storage(m_dirty.size());
	auto* const drects = storage.data();
	u32 ndrects = 0;

	// There are cases where the alpha gets populated with font data, and the target has previously been PSMCT32 (or will be) so we need to make sure it gets filled in.
	const u32 psm = (m_TEX0.PSM == PSMCT24) ? PSMCT32 : m_TEX0.PSM;
	const GSOffset off(g_gs_renderer->m_mem.GetOffset(m_TEX0.TBP0, m_TEX0.TBW, psm));
	const u32 bpp = GSLocalMemory::m_psm[m_TEX0.PSM].bpp;

	std::pair<u8, u8> alpha_minmax = {255, 0};
	bool transferring_alpha = false;
	const DirtyUpload upload{t, mapped ? &m : nullptr, off, TEXA, t_offset, alpha_minmax};
	const bool track_alpha = ((m_TEX0.PSM & 0xfu) != PSMCT24 || m_valid_alpha_high || m_valid_alpha_low) && bpp >= 16;

	for (size_t dirty_index = 0; dirty_index < m_dirty.size(); dirty_index++)
	{
		// Don't align the area we write to the target to the block size. If the format matches, the writes don't need
		// to be block aligned. We still read the whole thing in, because that's the granularity that ReadTexture
		// operates at, but discard those pixels when updating the framebuffer. Onimusha 2 does this dance where it
		// uploads the left 4 pixels to the middle of the image, then moves it to the left, and because we process
		// the move in hardware, local memory never gets updated, and thus is stale.
		const GSVector4i update_r = m_dirty.GetDirtyRect(dirty_index, m_TEX0, total_rect, false);
		if (update_r.rempty())
		{
			continue;
		}

		transferring_alpha |= m_dirty[dirty_index].rgba.c.a;

		const GSVector4i read_r = m_dirty.GetDirtyRect(dirty_index, m_TEX0, total_rect, true);
		const bool scan_alpha = track_alpha && m_dirty[dirty_index].rgba.c.a;
		if (!upload.Transfer(read_r, scan_alpha))
		{
			if (mapped)
			{
				t->Unmap();
			}
			g_gs_device->Recycle(t);
			return;
		}

		GSDevice::MultiStretchRect& drect = drects[ndrects++];
		drect.src = t;
		drect.src_rect = GSVector4(update_r - t_offset) / t_sizef;
		drect.dst_rect = GSVector4(update_r) * GSVector4(m_scale);
		drect.filter = BilnIf(linear && (is_depth || m_dirty[dirty_index].req_linear || override_linear));

		// Copy the new GS memory content into the destination texture.
		if (m_type == RenderTarget)
		{
			GL_INS("TC: ERROR: Update RenderTarget 0x%x bw:%d (%d,%d => %d,%d)", m_TEX0.TBP0, m_TEX0.TBW,
				update_r.x, update_r.y, update_r.z, update_r.w);
			drect.wmask = static_cast<u8>(m_dirty[dirty_index].rgba._u32);
		}
		else if (m_type == DepthStencil)
		{
			GL_INS("TC: ERROR: Update DepthStencil 0x%x", m_TEX0.TBP0);
			drect.wmask = 0xF;
		}
	}

	if (mapped)
	{
		t->Unmap();
	}

	if (ndrects > 0)
	{
		if (m_type == RenderTarget && transferring_alpha && bpp >= 16)
		{
			if (alpha_minmax.second > 128 || (m_TEX0.PSM & 0xfu) == PSMCT24)
			{
				UnscaleRTAlpha();
			}
			else if (!cannot_scale && total_rect.rintersect(m_valid).eq(m_valid))
			{
				m_rt_alpha_scale = true;
			}
		}

		// No need to sort here, it's all the one texture.
		ShaderConvertSelector shader = GetConvertShader(GSTexture::Format::Color, m_texture->GetFormat(), bpp, bpp, 0xF, drects[0].filter);

		if (m_type == RenderTarget && m_rt_alpha_scale && shader.Shader() == ShaderConvert::COPY)
		{
			shader = shader.SetShader(ShaderConvert::RTA_CORRECTION);
		}

		g_gs_device->DrawMultiStretchRects(drects, ndrects, m_texture, shader);
	}

	if (transferring_alpha && track_alpha)
	{
		if (m_dirty.size() != 1 || !total_rect.eq(m_valid))
		{
			m_alpha_min = std::min(static_cast<int>(alpha_minmax.first), m_alpha_min);
			m_alpha_max = std::max(static_cast<int>(alpha_minmax.second), m_alpha_max);
		}
		else
		{
			m_alpha_min = alpha_minmax.first;
			m_alpha_max = alpha_minmax.second;
		}

		m_alpha_range |= alpha_minmax.first != alpha_minmax.second;
	}
	g_gs_device->Recycle(t);

	if (m_type == DepthStencil && g_texture_cache->GetTemporaryZ() != nullptr)
	{
		if (g_texture_cache->GetTemporaryZInfo().ZBP == m_TEX0.TBP0)
		{
			const GSTextureCache::TempZAddress z_address_info = g_texture_cache->GetTemporaryZInfo();
			if (m_TEX0.TBP0 == z_address_info.ZBP)
			{
				//GL_CACHE("TC: RT in RT Updating Z copy on draw %lld z_offset %d", s_n, z_address_info.offset);
				const float inverse_scale = 1.0f / m_scale;
				const GSVector4i destination_rect(
					static_cast<int>(static_cast<float>(total_rect.x) * m_scale),
					static_cast<int>(static_cast<float>(z_address_info.offset + total_rect.y) * m_scale),
					static_cast<int>((static_cast<float>(total_rect.z) + inverse_scale) * m_scale),
					static_cast<int>((static_cast<float>(z_address_info.offset + total_rect.w) + inverse_scale) * m_scale));
				const GSVector4 source_rect(
					static_cast<float>(total_rect.x) / static_cast<float>(m_unscaled_size.x),
					static_cast<float>(total_rect.y) / static_cast<float>(m_unscaled_size.y),
					(static_cast<float>(total_rect.z) + inverse_scale) / static_cast<float>(m_unscaled_size.x),
					(static_cast<float>(total_rect.w) + inverse_scale) / static_cast<float>(m_unscaled_size.y));
				g_gs_device->StretchRectAuto(m_texture, source_rect,
					g_texture_cache->GetTemporaryZ(), GSVector4(destination_rect), Nearest);
			}
		}
	}

	m_dirty.clear();
}

void GSTextureCache::Target::UpdateIfDirtyIntersects(const GSVector4i& rc)
{
	m_age = 0;

	for (const GSDirtyRect& dirty : m_dirty)
	{
		const GSVector4i dirty_rc(dirty.GetDirtyRect(m_TEX0, false));
		if (dirty_rc.rintersect(rc).rempty())
		{
			continue;
		}

		// strictly speaking, we only need to update the area outside of the move.
		// but, to keep things simple, just update the whole thing
		GL_CACHE("TC: Update dirty rectangle [%d,%d,%d,%d] due to intersection with [%d,%d,%d,%d]",
			dirty_rc.x, dirty_rc.y, dirty_rc.z, dirty_rc.w, rc.x, rc.y, rc.z, rc.w);
		Update();
		break;
	}
}

void GSTextureCache::Target::UpdateValidChannels(const TargetValidChannelParams& params)
{
	const GSLocalMemory::psm_t& psm_s = GSLocalMemory::m_psm[params.pixel_storage_mode];
	m_valid_alpha_low |= (psm_s.trbpp == 32 && (params.framebuffer_mask & 0x0F000000u) != 0x0F000000u) || (psm_s.trbpp == 16);
	m_valid_alpha_high |= (psm_s.trbpp == 32 && (params.framebuffer_mask & 0xF0000000u) != 0xF0000000u) || (psm_s.trbpp == 16);
	m_valid_rgb |= (psm_s.trbpp >= 24 && (params.framebuffer_mask & 0x00FFFFFFu) != 0x00FFFFFFu) || (psm_s.trbpp == 16);
}

bool GSTextureCache::Target::HasValidBitsForFormat(u32 psm, bool req_color, bool req_alpha, bool width_match)
{
	// Grab validities..
	bool alpha_valid = false;
	bool color_valid = false;

	switch (psm)
	{
		case PSMT4:
		{
			return (m_valid_rgb && m_valid_alpha_low && m_valid_alpha_high);
		}
		case PSMT8H:
		{
			return m_valid_alpha_low || m_valid_alpha_high;
		}
		case PSMT4HL:
		{
			return m_valid_alpha_low;
		}
		case PSMT4HH:
		{
			return m_valid_alpha_high;
		}
		case PSMT8: // Down here because of channel shuffles.
		default:
		{
			alpha_valid = m_valid_alpha_low || m_valid_alpha_high;
			color_valid = m_valid_rgb;

			if (req_alpha && !alpha_valid && color_valid && (m_TEX0.PSM & 0xFu) <= PSMCT24 && (psm & 0xFu) == PSMCT32)
			{
				RGBAMask mask;
				mask._u32 = 0x8;
				m_TEX0.PSM &= ~static_cast<u32>(PSMCT24);

				if ((static_cast<u32>(m_dirty.GetDirtyChannels()) & 0x8u) == 0u)
				{
					AddDirtyRectTarget(this, m_valid, m_TEX0.PSM, m_TEX0.TBW, mask, false);
				}

				alpha_valid = true; // This is going to get resolved going forward.
			}
			break;
		}
	}

	return (!req_color || color_valid) && (!req_alpha || alpha_valid);
}

void GSTextureCache::Target::ResizeDrawn(const GSVector4i& rect)
{
	m_drawn_since_read = m_drawn_since_read.rintersect(rect);
}


void GSTextureCache::Target::UpdateDrawn(const GSVector4i& rect, bool can_update_size)
{
	if (m_drawn_since_read.rempty())
	{
		m_drawn_since_read = rect.rintersect(m_valid);
		return;
	}

	if (!can_update_size)
	{
		return;
	}

	m_drawn_since_read = m_drawn_since_read.runion(rect);
}

void GSTextureCache::Target::ResizeValidity(const GSVector4i& rect)
{
	if (m_valid.eq(GSVector4i::zero()))
	{
		return;
	}

	m_valid = m_valid.rintersect(rect);
	m_drawn_since_read = m_drawn_since_read.rintersect(rect);
	m_end_block = GSLocalMemory::GetEndBlockAddress(m_TEX0.TBP0, m_TEX0.TBW, m_TEX0.PSM, m_valid);
}

void GSTextureCache::Target::UpdateValidity(const GSVector4i& rect, bool can_resize)
{
	const bool has_validity = !m_valid.eq(GSVector4i::zero());
	if (has_validity && !can_resize)
	{
		return;
	}

	m_valid = has_validity ? m_valid.runion(rect) : rect;
	m_end_block = GSLocalMemory::GetEndBlockAddress(m_TEX0.TBP0, m_TEX0.TBW, m_TEX0.PSM, m_valid);
}

bool GSTextureCache::Target::ResizeTexture(const TargetResizeParams& params)
{
	const GSVector2i size = m_texture->GetSize();
	const GSVector2i new_unscaled_size = params.unscaled_size;
	const GSVector2i new_size = ScaleRenderTargetSize(new_unscaled_size, m_scale);

	if (size.x == new_size.x && size.y == new_size.y && !params.require_new_rect)
	{
		return true;
	}

	const bool clear = (new_size.x > size.x || new_size.y > size.y);

	GSTexture* tex = g_gs_device->CreateCompatible(m_texture, new_size, clear, PreferReusedLabelledTexture());
	if (!tex)
	{
		Console.Error("(ResizeTexture) Failed to allocate %dx%d texture from %dx%d texture", size.x, size.y, new_size.x, new_size.y);
		return false;
	}

	switch (m_texture->GetState())
	{
		case GSTexture::State::Dirty:
		{
			const GSVector4i rc = params.require_new_rect ? params.new_rect : GSVector4i::loadh(size.min(new_size));
			if (tex->IsDepthLike())
			{
				// Can't do partial copies in DirectX for depth textures, and it's probably not ideal in other
				// APIs either. So use a fullscreen quad setting depth instead.
				// Use bilinear to avoid artifacts with upscaling during native scaling.
				const bool req_bilinear = m_downscaled && m_scale < g_gs_renderer->GetUpscaleMultiplier();
				g_gs_device->StretchRectAuto(m_texture, tex, GSVector4(rc), req_bilinear ? Biln : Nearest);
			}
			else
			{
				if (params.require_new_rect)
				{
					g_gs_device->StretchRectAuto(m_texture, tex, GSVector4(rc), Nearest);
				}
				else
				{
					// Fast memcpy()-like path for color targets.
					g_gs_device->CopyRect(m_texture, tex, rc, 0, 0);
				}
			}
			break;
		}
		case GSTexture::State::Cleared:
		{
			if (tex->IsDepthLike())
			{
				g_gs_device->ClearDepth(tex, m_texture->GetClearDepth());
			}
			else
			{
				g_gs_device->ClearRenderTarget(tex, m_texture->GetClearColor());
			}
			break;
		}
		case GSTexture::State::Invalidated:
		{
			g_gs_device->InvalidateRenderTarget(tex);
			break;
		}
	}

	switch (params.old_texture_disposition)
	{
		case TargetOldTextureDisposition::Recycle:
		{
			g_texture_cache->m_target_memory_usage =
				(g_texture_cache->m_target_memory_usage - m_texture->GetMemUsage()) + tex->GetMemUsage();
			g_gs_device->Recycle(m_texture);
			break;
		}
		case TargetOldTextureDisposition::Delete:
		{
			g_texture_cache->m_target_memory_usage =
				(g_texture_cache->m_target_memory_usage - m_texture->GetMemUsage()) + tex->GetMemUsage();
			delete m_texture;
			break;
		}
		case TargetOldTextureDisposition::Keep:
		{
			g_texture_cache->m_target_memory_usage += tex->GetMemUsage();
			break;
		}
	}

	m_texture = tex;
	m_unscaled_size = new_unscaled_size;

	UpdateTextureDebugName();

	return true;
}

void GSTextureCache::Target::UpdateTextureDebugName()
{
#ifdef PCSX2_DEVBUILD
	if (GSConfig.UseDebugDevice)
	{
		m_texture->SetDebugName(SmallString::from_format("{} 0x{:X} {} BW={} {}x{}",
			m_type ? "DS" : "RT", static_cast<u32>(m_TEX0.TBP0), GSUtil::GetPSMName(m_TEX0.PSM), static_cast<u32>(m_TEX0.TBW),
			m_unscaled_size.x, m_unscaled_size.y));
	}
#endif
}

// GSTextureCache::SourceMap

void GSTextureCache::SourceMap::Add(Source* s)
{
	pxAssert(s->m_surface_index == std::numeric_limits<u32>::max());
	s->m_surface_index = static_cast<u32>(m_surfaces.size());
	m_surfaces.push_back(s);

	// The source pointer will be stored/duplicated in all m_map[array of pages]
	s->m_page_links.Insert(s->m_pages, m_map, s);
}

void GSTextureCache::SourceMap::SwapTexture(const SourceTextureSwapParams& params)
{
	for (Source* const source : m_surfaces)
	{
		if (source->m_texture != params.previous_texture)
		{
			continue;
		}

		source->m_texture = params.replacement_texture;
	}
}

void GSTextureCache::SourceMap::RemoveAll()
{
	for (const Source* const source : m_surfaces)
	{
		if (source->m_from_hash_cache)
		{
			ReleaseTexture(*source->m_from_hash_cache);
		}

		delete source;
	}

	m_surfaces.clear();

	m_map.Clear();
}

void GSTextureCache::SourceMap::RemoveAt(Source* s)
{
	// The per-page lists own lookup order. The flat list only owns lifetime.
	const u32 index = s->m_surface_index;
	pxAssert(index < m_surfaces.size() && m_surfaces[index] == s);
	Source* const last = m_surfaces.back();
	m_surfaces[index] = last;
	last->m_surface_index = index;
	m_surfaces.pop_back();

	GL_CACHE("TC: Remove Src Texture: 0x%x TBW %u PSM %s",
		s->m_TEX0.TBP0, s->m_TEX0.TBW, GSUtil::GetPSMName(s->m_TEX0.PSM));

	s->m_page_links.Erase(s->m_pages, m_map);

	if (s->m_from_hash_cache)
	{
		ReleaseTexture(*s->m_from_hash_cache);
	}

	delete s;
}

void GSTextureCache::AttachPaletteToSource(Source* s, u16 pal, bool need_gs_texture, bool update_alpha_minmax)
{
	s->m_palette_obj = m_palette_map.LookupPalette(pal, need_gs_texture);
	s->m_palette = need_gs_texture ? s->m_palette_obj->GetPaletteGSTexture() : nullptr;
	if (update_alpha_minmax)
	{
		s->m_alpha_minmax = s->m_palette_obj->GetAlphaMinMax();
		s->m_valid_alpha_minmax = true;

		// Pretty unlikely, but if we know the RT's alpha, we can reduce the range of the palette to only the alpha's RT range.
		if (s->m_TEX0.PSM == PSMT8H && s->m_from_target && s->m_from_target->HasValidAlpha())
		{
			s->m_alpha_minmax = s->m_palette_obj->GetAlphaMinMax(static_cast<u8>(s->m_from_target->m_alpha_min), static_cast<u8>(s->m_from_target->m_alpha_max));
		}
	}
}

void GSTextureCache::AttachPaletteToSource(Source* s, GSTexture* gpu_clut)
{
	s->m_palette_obj = nullptr;
	s->m_palette = gpu_clut;

	// Unknown.
	s->m_valid_alpha_minmax = false;
	s->m_alpha_minmax.first = 0;
	s->m_alpha_minmax.second = 255;
}

GSTextureCache::SurfaceOffset GSTextureCache::ComputeSurfaceOffset(const GSOffset& off, const GSVector4i& rect, const Target* target)
{
	if (target == nullptr)
	{
		return {false};
	}

	const SurfaceOffsetKeyElem source = {
		.psm = off.psm(),
		.bp = off.bp(),
		.bw = off.bw(),
		.rect = rect,
	};
	return ComputeSurfaceOffset(source, target);
}

GSTextureCache::SurfaceOffset GSTextureCache::ComputeSurfaceOffset(const SurfaceOffsetKeyElem& source, const Target* target)
{
	if (target == nullptr)
	{
		return {false};
	}

	SurfaceOffsetKey surface_key = {};
	surface_key.elems[0] = source;
	surface_key.elems[1] = {
		.psm = target->m_TEX0.PSM,
		.bp = target->m_TEX0.TBP0,
		.bw = target->m_TEX0.TBW,
		.rect = target->m_valid,
	};
	const SurfaceOffset offset = ComputeSurfaceOffset(surface_key);
	if (!offset.is_valid)
	{
		return offset;
	}

	if (target->m_dirty.empty())
	{
		return offset;
	}

	const SurfaceOffsetKeyElem& target_key = surface_key.elems[1];
	const GSLocalMemory::psm_t& target_psm = GSLocalMemory::m_psm[target_key.psm];
	const u32 offset_start_block =
		target_psm.info.startBlockAt(offset.b2a_offset.x, offset.b2a_offset.y, target_key.bp, target_key.bw);
	const u32 offset_end_block =
		target_psm.info.endBlockBefore(offset.b2a_offset.z, offset.b2a_offset.w, target_key.bp, target_key.bw);
	for (const GSDirtyRect& dirty_rect : target->m_dirty)
	{
		const GSLocalMemory::psm_t& dirty_psm = GSLocalMemory::m_psm[dirty_rect.psm];
		const u32 dirty_start_block = dirty_psm.info.startBlockAt(dirty_rect.r.x, dirty_rect.r.y, target_key.bp, dirty_rect.bw);
		const u32 dirty_end_block =
			dirty_psm.info.endBlockBefore(dirty_rect.r.z, dirty_rect.r.w, target_key.bp, dirty_rect.bw);
		if (!GSTextureCache::CheckOverlap(dirty_start_block, dirty_end_block, offset_start_block, offset_end_block))
		{
			continue;
		}

		return {false};
	}

	return offset;
}

GSTextureCache::SurfaceOffset GSTextureCache::ComputeSurfaceOffset(const SurfaceOffsetKey& sok)
{
	const auto it = m_surface_offset_cache.find(sok);
	if (it != m_surface_offset_cache.end())
	{
		return it->second;
	}

	const SurfaceOffsetKeyElem& a_el = sok.elems[0];
	const SurfaceOffsetKeyElem& b_el = sok.elems[1];
	const GSLocalMemory::psm_t& a_psm_s = GSLocalMemory::m_psm[a_el.psm];
	const GSLocalMemory::psm_t& b_psm_s = GSLocalMemory::m_psm[b_el.psm];
	const GSVector4i a_rect = a_el.rect.ralign<Align_Outside>(a_psm_s.bs);
	const GSVector4i b_rect = b_el.rect.ralign<Align_Outside>(b_psm_s.bs);
	const bool a_rect_invalid = a_rect.width() <= 0 || a_rect.height() <= 0 || a_rect.x < 0 || a_rect.y < 0;
	if (a_rect_invalid)
	{
		return {false};
	}

	const bool b_rect_invalid = b_rect.width() <= 0 || b_rect.height() <= 0 || b_rect.x < 0 || b_rect.y < 0;
	if (b_rect_invalid)
	{
		return {false};
	}

	const u32 a_bp_end = a_psm_s.info.endBlockBefore(a_rect.z, a_rect.w, a_el.bp, a_el.bw);
	const u32 b_bp_end = b_psm_s.info.endBlockBefore(b_rect.z, b_rect.w, b_el.bp, b_el.bw);
	const bool overlap = GSTextureCache::CheckOverlap(a_el.bp, a_bp_end, b_el.bp, b_bp_end);
	if (!overlap)
	{
		return {false};
	}

	// Cache MISS.
	// Search for a valid <x,y> offset from B to A in B coordinates.
	SurfaceOffset so = {};
	const int dx = b_psm_s.bs.x;
	const int dy = b_psm_s.bs.y;
	// Keep one preceding row free for inclusive edges at the origin.
	const u32 stride = b_el.bw >> (b_psm_s.info.pageShiftX() - 6);
	const u32 rows = ((static_cast<u32>(b_rect.w) - 1u) >> b_psm_s.info.pageShiftY()) + 1u;
	const bool unique_layout = stride != 0 && static_cast<u32>(b_rect.z) <= (stride << b_psm_s.info.pageShiftX()) &&
	                           (rows + 1u) * stride < GS_MAX_PAGES;
	GSVector4i b2a_offset = GSVector4i::zero();
	if (a_el.bp >= b_el.bp)
	{
		// A starts after B, search <x,y> offset from B to A in B coords.
		const u32 b_bw = b_psm_s.trbpp > 8 ? std::max(1U, b_el.bw) : std::max(1U, b_el.bw / 2);
		const u32 page_delta = (a_el.bp - b_el.bp) / GS_BLOCKS_PER_PAGE;
		const u32 y_page_delta = (page_delta / b_bw) * static_cast<u32>(b_psm_s.pgs.y);
		const int y_page_offset = std::max(b_rect.y, static_cast<int>(y_page_delta));
		if (unique_layout)
		{
			const GSVector2i start = b_psm_s.info.blockOrigin(a_el.bp, b_el.bp, stride);
			if (start.x >= b_rect.x && start.x < b_rect.z && start.y >= y_page_offset && start.y < b_rect.w)
			{
				b2a_offset.x = start.x;
				b2a_offset.y = start.y;
				so.is_valid = true;
			}
		}
		if (!so.is_valid)
		{
			for (b2a_offset.y = y_page_offset; b2a_offset.y < b_rect.w; b2a_offset.y += dy)
			{
				for (b2a_offset.x = b_rect.x; b2a_offset.x < b_rect.z; b2a_offset.x += dx)
				{
					const u32 a_candidate_bp = b_psm_s.info.bn(b2a_offset.x, b2a_offset.y, b_el.bp, b_el.bw);
					if (a_el.bp == a_candidate_bp)
					{
						so.is_valid = true; // Sweep search HIT: <x,y> offset found.
						break;
					}
				}
				if (so.is_valid)
				{
					break;
				}
			}
		}
	}
	else
	{
		// B starts after A, suppose <x,y> offset is <x,y> of the B validity rectangle.
		so.is_valid = true;
		b2a_offset.x = b_rect.x;
		b2a_offset.y = b_rect.y;
	}

	pxAssert(!so.is_valid || b2a_offset.x >= b_rect.x);
	pxAssert(!so.is_valid || b2a_offset.x < b_rect.z);
	pxAssert(!so.is_valid || b2a_offset.y >= b_rect.y);
	pxAssert(!so.is_valid || b2a_offset.y < b_rect.w);

	if (so.is_valid)
	{
		// Search for a valid <z,w> offset from B to the end of A in B coordinates.
		if (a_bp_end >= b_bp_end)
		{
			// A ends after B, suppose <z,w> offset is <z,w> of the B validity rectangle.
			b2a_offset.z = b_rect.z;
			b2a_offset.w = b_rect.w;
		}
		else
		{
			// B ends after A, sweep search <z,w> offset in B coordinates.
			so.is_valid = false;
			if (unique_layout)
			{
				const GSVector2i end = b_psm_s.info.blockOrigin(a_bp_end, b_el.bp, stride);
				if (end.x >= b2a_offset.x && end.x < b_rect.z && end.y >= b2a_offset.y && end.y < b_rect.w)
				{
					b2a_offset.z = end.x + dx;
					b2a_offset.w = end.y + dy;
					so.is_valid = true;
				}
			}
			if (!so.is_valid)
			{
				for (b2a_offset.w = b2a_offset.y; b2a_offset.w <= b_rect.w; b2a_offset.w += dy)
				{
					for (b2a_offset.z = b2a_offset.x; b2a_offset.z <= b_rect.z; b2a_offset.z += dx)
					{
						const u32 a_candidate_bp_end = b_psm_s.info.endBlockBefore(b2a_offset.z, b2a_offset.w, b_el.bp, b_el.bw);
						if (a_bp_end == a_candidate_bp_end)
						{
							// Align b2a_offset outside.
							if (b2a_offset.z == b2a_offset.x)
							{
								++b2a_offset.z;
							}
							if (b2a_offset.w == b2a_offset.y)
							{
								++b2a_offset.w;
							}
							b2a_offset = b2a_offset.ralign<Align_Outside>(b_psm_s.bs);
							so.is_valid = true; // Sweep search HIT: <z,w> offset found.
							break;
						}
					}
					if (so.is_valid)
					{
						break;
					}
				}
			}
			if (!so.is_valid)
			{
				// Sweep search <z,w> MISS.
				GL_CACHE("TC: ComputeSurfaceOffset - Could not find <z,w> offset.");
				b2a_offset.z = b_rect.z;
				b2a_offset.w = b_rect.w;
			}
		}
	}

	pxAssert(!so.is_valid || b2a_offset.z > b2a_offset.x);
	pxAssert(!so.is_valid || b2a_offset.z <= b_rect.z);
	pxAssert(!so.is_valid || b2a_offset.w > b_rect.y);
	pxAssert(!so.is_valid || b2a_offset.w <= b_rect.w);

	so.b2a_offset = b2a_offset;

	const GSVector4i& r1 = so.b2a_offset;
	const GSVector4i& r2 = b_rect;
	[[maybe_unused]] const GSVector4i ri = r1.rintersect(r2);
	pxAssert(!so.is_valid || (r1.eq(ri) && r1.x >= 0 && r1.y >= 0 && r1.z > 0 && r1.w > 0));

	// Clear cache if size too big.
	if (m_surface_offset_cache.size() + 1 > S_SURFACE_OFFSET_CACHE_MAX_SIZE)
	{
		GL_PERF("TC: ComputeSurfaceOffset - Size of cache %d too big, clearing it.", m_surface_offset_cache.size());
		m_surface_offset_cache.clear();
	}
	m_surface_offset_cache.emplace(sok, so);
#ifdef ENABLE_OGL_DEBUG
	if (so.is_valid)
	{
		GL_CACHE("TC: ComputeSurfaceOffset - Cached HIT element (size %d), [B] BW %d, PSM %s, BP 0x%x (END 0x%x) + OFF <%d,%d => %d,%d> ---> [A] BP 0x%x (END: 0x%x).",
			m_surface_offset_cache.size(), b_el.bw, GSUtil::GetPSMName(b_el.psm), b_el.bp, b_bp_end,
			so.b2a_offset.x, so.b2a_offset.y, so.b2a_offset.z, so.b2a_offset.w,
			a_el.bp, a_bp_end);
	}
	else
	{
		GL_CACHE("TC: ComputeSurfaceOffset - Cached MISS element (size %d), [B] BW %d, PSM %s, BP 0x%x (END 0x%x) -/-> [A] BP 0x%x (END: 0x%x).",
			m_surface_offset_cache.size(), b_el.bw, GSUtil::GetPSMName(b_el.psm), b_el.bp, b_bp_end,
			a_el.bp, a_bp_end);
	}
#endif
	return so;
}

void GSTextureCache::InvalidateTemporarySource()
{
	if (!m_temporary_source)
	{
		return;
	}

	delete m_temporary_source;
	m_temporary_source = nullptr;
}

GSTextureCache::TempZAddress GSTextureCache::GetTemporaryZInfo()
{
	return m_temporary_z_info;
}

void GSTextureCache::SetTemporaryZInfo(const TempZAddress& address_info)
{
	m_temporary_z_info = address_info;
}

void GSTextureCache::SetTemporaryZ(GSTexture* temp_z)
{
	m_temporary_z = temp_z;
}

GSTexture* GSTextureCache::GetTemporaryZ()
{
	return m_temporary_z;
}


void GSTextureCache::InvalidateTemporaryZ()
{
	if (!m_temporary_z)
	{
		return;
	}

	g_gs_device->Recycle(m_temporary_z);
	m_temporary_z = nullptr;
}

void GSTextureCache::InjectHashCacheTexture(const HashCacheKey& key, GSTexture* tex, const std::pair<u8, u8>& alpha_minmax)
{
	// When we insert we update memory usage. Old texture gets removed below.
	m_hash_cache_replacement_memory_usage += tex->GetMemUsage();

	const HashCacheMap::iterator it = m_hash_cache.find(key);
	if (it == m_hash_cache.end())
	{
		// We must've got evicted before we finished loading. No matter, add it in there anyway;
		// if it's not used again, it'll get tossed out later.
		// The old source is gone. Only a future lookup can acquire a reference.
		const HashCacheEntry entry{tex, 0u, m_src.m_cache_frame, alpha_minmax, true, true};
		m_hash_cache.emplace(key, entry);
		return;
	}

	// Reset age so we don't get thrown out too early.
	it->second.idle_since = m_src.m_cache_frame;
	it->second.alpha_minmax = alpha_minmax;
	it->second.valid_alpha_minmax = true;

	// Update memory usage, swap the textures, and recycle the old one for reuse.
	if (!it->second.is_replacement)
	{
		m_hash_cache_memory_usage -= it->second.texture->GetMemUsage();
	}
	else
	{
		m_hash_cache_replacement_memory_usage -= it->second.texture->GetMemUsage();
	}

	it->second.is_replacement = true;
	m_src.SwapTexture({
		.previous_texture = it->second.texture,
		.replacement_texture = tex,
	});
	g_gs_device->Recycle(it->second.texture);
	it->second.texture = tex;
}

// GSTextureCache::Palette

GSTextureCache::Palette::Palette(const u32* clut, u16 pal, bool need_gs_texture)
	: m_tex_palette(nullptr)
	, m_pal(pal)
{
	const size_t palette_size = static_cast<size_t>(pal) * sizeof(u32);
	m_clut = (u32*)_aligned_malloc(palette_size, 64);
	memcpy(m_clut, clut, palette_size);
	if (need_gs_texture)
	{
		InitializeTexture();
	}

	m_alpha_minmax = GSGetRGBA8AlphaMinMax(m_clut, pal, 1, 0);
}

GSTextureCache::Palette::~Palette()
{
	if (m_tex_palette)
	{
		g_texture_cache->m_source_memory_usage -= m_tex_palette->GetMemUsage();
		g_gs_device->Recycle(m_tex_palette);
	}

	_aligned_free(m_clut);
}

std::pair<u8, u8> GSTextureCache::Palette::GetAlphaMinMax(u8 min_index, u8 max_index) const
{
	pxAssert(min_index <= max_index);
	return GSGetRGBA8AlphaMinMax(m_clut + min_index, max_index - min_index + 1, 1, 0);
}

GSTexture* GSTextureCache::Palette::GetPaletteGSTexture()
{
	return m_tex_palette;
}

GSTextureCache::PaletteKey GSTextureCache::Palette::GetPaletteKey()
{
	return {m_clut, m_pal};
}

void GSTextureCache::Palette::InitializeTexture()
{
	if (!m_tex_palette)
	{
		// A palette texture is always created with dimensions 256x1 (also in the case that m_pal is 16, thus a 16x1 texture
		// would be enough to store the CLUT data) because the coordinates that the shader uses for
		// sampling such texture are always normalized by 255.
		// This is because indexes are stored as normalized values of an RGBA texture (e.g. index 15 will be read as (15/255),
		// and therefore will read texel 15/255 * texture size).
		m_tex_palette = g_gs_device->CreateTexture(m_pal, 1, 1, GSTexture::Format::Color);
		if (!m_tex_palette) [[unlikely]]
		{
			Console.Error("Failed to allocate %ux1 texture for palette", m_pal);
			return;
		}

		const int palette_pitch = static_cast<int>(m_pal) * static_cast<int>(sizeof(m_clut[0]));
		m_tex_palette->Update(GSVector4i(0, 0, m_pal, 1), m_clut, palette_pitch);

		g_texture_cache->m_source_memory_usage += m_tex_palette->GetMemUsage();
	}
}

// GSTextureCache::PaletteKeyHash

u64 GSTextureCache::PaletteKeyHash::operator()(const PaletteKey& key) const
{
	pxAssert(key.pal == 16 || key.pal == 256);
	return key.pal == 16 ?
	           GSXXH3_64bits(key.clut, sizeof(key.clut[0]) * 16) :
	           GSXXH3_64bits(key.clut, sizeof(key.clut[0]) * 256);
};

// GSTextureCache::PaletteKeyEqual

bool GSTextureCache::PaletteKeyEqual::operator()(const PaletteKey& lhs, const PaletteKey& rhs) const
{
	if (lhs.pal != rhs.pal)
	{
		return false;
	}

	return GSVector4i::compare64(lhs.clut, rhs.clut, lhs.pal * sizeof(lhs.clut[0]));
};

// GSTextureCache::PaletteMap

GSTextureCache::PaletteMap::PaletteMap()
{
	for (auto& map : m_maps)
	{
		map.reserve(MAX_CACHED_PALETES);
	}
}

std::shared_ptr<GSTextureCache::Palette> GSTextureCache::PaletteMap::LookupPalette(u16 pal, bool need_gs_texture)
{
	return LookupPalette(g_gs_renderer->m_mem.m_clut, pal, need_gs_texture);
}

std::shared_ptr<GSTextureCache::Palette> GSTextureCache::PaletteMap::LookupPalette(const u32* clut, u16 pal, bool need_gs_texture)
{
	pxAssert(pal == 16 || pal == 256);

	const size_t index = pal == 16 ? 0 : 1;
	Map& map = m_maps[index];
	const PaletteKey key{clut, pal};
	const Map::value_type*& last = m_last[index];
	// The emulated CLUT can change in place. Always compare its contents.
	if (!last || !PaletteKeyEqual{}(last->first, key))
	{
		const Map::iterator found = map.find(key);
		if (found == map.end())
		{
			if (map.size() >= MAX_CACHED_PALETES)
			{
				RemoveUnused(index, pal);
			}
			std::shared_ptr<Palette> palette = std::make_shared<Palette>(clut, pal, need_gs_texture);
			last = &*map.emplace(palette->GetPaletteKey(), palette).first;
			GL_CACHE("TC: %u-color PaletteMap (Size %zu): Added new palette.", static_cast<u32>(pal), map.size());
			return palette;
		}
		last = &*found;
	}
	if (need_gs_texture && !last->second->GetPaletteGSTexture())
	{
		last->second->InitializeTexture();
	}
	return last->second;
}

void GSTextureCache::PaletteMap::RemoveUnused(size_t index, [[maybe_unused]] u16 pal)
{
	m_last[index] = nullptr;
	Map& map = m_maps[index];
	[[maybe_unused]] const size_t removed = std::erase_if(map, [](const Map::value_type& entry) {
		return entry.second.use_count() == 1;
	});
	GL_INS("TC: %u-color PaletteMap (Size %zu): Cleared %zu palettes.", static_cast<u32>(pal), map.size(), removed);
}

void GSTextureCache::PaletteMap::Clear()
{
	m_last.fill(nullptr);
	for (Map& map : m_maps)
	{
		map.clear();
		map.reserve(MAX_CACHED_PALETES);
	}
}

std::size_t GSTextureCache::SurfaceOffsetKeyHash::operator()(const GSTextureCache::SurfaceOffsetKey& key) const
{
	// Preserve field order. Equal coordinates on both surfaces used to cancel out.
	std::size_t seed = 0;
	for (const SurfaceOffsetKeyElem& elem : key.elems)
	{
		HashCombine(seed, elem.bp, elem.bw, elem.psm, elem.rect.x, elem.rect.y, elem.rect.z, elem.rect.w);
	}
	return seed;
}


bool GSTextureCache::SurfaceOffsetKeyEqual::operator()(const GSTextureCache::SurfaceOffsetKey& lhs, const GSTextureCache::SurfaceOffsetKey& rhs) const
{
	for (size_t i = 0; i < lhs.elems.size(); ++i)
	{
		const SurfaceOffsetKeyElem& lhs_elem = lhs.elems[i];
		const SurfaceOffsetKeyElem& rhs_elem = rhs.elems[i];
		if (lhs_elem.bp != rhs_elem.bp || lhs_elem.bw != rhs_elem.bw || lhs_elem.psm != rhs_elem.psm || !lhs_elem.rect.eq(rhs_elem.rect))
		{
			return false;
		}
	}
	return true;
}

bool GSTextureCache::SourceRegion::IsFixedTEX0(GIFRegTEX0 TEX0) const
{
	const int texture_width = static_cast<int>(1u << TEX0.TW);
	const int texture_height = static_cast<int>(1u << TEX0.TH);
	return IsFixedTEX0(texture_width, texture_height);
}

bool GSTextureCache::SourceRegion::IsFixedTEX0(int tw, int th) const
{
	return IsFixedTEX0W(tw) || IsFixedTEX0H(th);
}

bool GSTextureCache::SourceRegion::IsFixedTEX0W(int tw) const
{
	return (GetMaxX() > tw);
}

bool GSTextureCache::SourceRegion::IsFixedTEX0H(int th) const
{
	return (GetMaxY() > th);
}

GSVector2i GSTextureCache::SourceRegion::GetSize(int tw, int th) const
{
	return GSVector2i(HasX() ? GetWidth() : tw, HasY() ? GetHeight() : th);
}

GSVector4i GSTextureCache::SourceRegion::GetRect(int tw, int th) const
{
	return GSVector4i(HasX() ? GetMinX() : 0, HasY() ? GetMinY() : 0, HasX() ? GetMaxX() : tw, HasY() ? GetMaxY() : th);
}

GSVector4i GSTextureCache::SourceRegion::GetOffset(int tw, int th) const
{
	const int xoffs = (GetMaxX() > tw) ? GetMinX() : 0;
	const int yoffs = (GetMaxY() > th) ? GetMinY() : 0;
	return GSVector4i(xoffs, yoffs, xoffs, yoffs);
}

struct PowerOfTwoFloorDivisionParams
{
	s32 value;
	u32 shift;
};

static s32 DivideByPowerOfTwoFloor(const PowerOfTwoFloorDivisionParams& params)
{
	if (params.shift >= 32u)
	{
		return (params.value < 0) ? -1 : 0;
	}

	const s64 wide_value = static_cast<s64>(params.value);
	const s64 divisor = static_cast<s64>(u64{1} << params.shift);
	const s64 quotient = wide_value / divisor;
	const s64 remainder = wide_value % divisor;
	const s64 floor_adjustment = static_cast<s64>(remainder < 0);
	return static_cast<s32>(quotient - floor_adjustment);
}

GSTextureCache::SourceRegion GSTextureCache::SourceRegion::AdjustForMipmap(u32 level) const
{
	// Texture levels must be at least one pixel wide/high.
	SourceRegion ret = {};
	if (HasX())
	{
		const s32 new_minx = DivideByPowerOfTwoFloor({.value = GetMinX(), .shift = level});
		const s32 new_maxx = new_minx + std::max(DivideByPowerOfTwoFloor({.value = GetWidth(), .shift = level}), 1);
		ret.SetX(new_minx, new_maxx);
	}
	if (HasY())
	{
		const s32 new_miny = DivideByPowerOfTwoFloor({.value = GetMinY(), .shift = level});
		const s32 new_maxy = new_miny + std::max(DivideByPowerOfTwoFloor({.value = GetHeight(), .shift = level}), 1);
		ret.SetY(new_miny, new_maxy);
	}
	return ret;
}

void GSTextureCache::SourceRegion::AdjustTEX0(GIFRegTEX0* TEX0) const
{
	const GSOffset offset(GSLocalMemory::m_psm[TEX0->PSM].info, TEX0->TBP0, TEX0->TBW, TEX0->PSM);
	TEX0->TBP0 += offset.bn(GetMinX(), GetMinY());
}

GSTextureCache::SourceRegion GSTextureCache::SourceRegion::Create(GIFRegTEX0 TEX0, GIFRegCLAMP CLAMP)
{
	SourceRegion region = {};

	if (CLAMP.WMS == CLAMP_REGION_CLAMP && CLAMP.MAXU >= CLAMP.MINU)
	{
		// Another Lupin case here, it uses region clamp with UV (not ST), puts a clamp region further
		// into the texture, but a smaller TW/TH. Catch this by looking for a clamp range above TW.
		const u32 rw = CLAMP.MAXU - CLAMP.MINU + 1;
		if (rw < (1u << TEX0.TW) || CLAMP.MAXU >= (1u << TEX0.TW))
		{
			region.SetX(static_cast<s32>(CLAMP.MINU), static_cast<s32>(CLAMP.MAXU + 1u));
			GL_CACHE("TC: Region clamp optimization: %d width -> %d", 1 << TEX0.TW, region.GetWidth());
		}
	}
	else if (CLAMP.WMS == CLAMP_REGION_REPEAT && CLAMP.MINU != 0)
	{
		// Lupin the 3rd is really evil, it sets TW/TH to the texture size, but then uses region repeat
		// to offset the actual texture data to elsewhere. So, we'll just force any cases like this down
		// the region texture path.
		const u32 rw = ((CLAMP.MINU | CLAMP.MAXU) - CLAMP.MAXU) + 1;
		if (rw < (1u << TEX0.TW) || (CLAMP.MAXU != 0 && (rw <= (1u << TEX0.TW))))
		{
			region.SetX(static_cast<s32>(CLAMP.MAXU), static_cast<s32>((CLAMP.MINU | CLAMP.MAXU) + 1u));
			GL_CACHE("TC: Region repeat optimization: %d width -> %d", 1 << TEX0.TW, region.GetWidth());
		}
	}

	if (CLAMP.WMT == CLAMP_REGION_CLAMP && CLAMP.MAXV >= CLAMP.MINV)
	{
		const u32 rh = CLAMP.MAXV - CLAMP.MINV + 1;
		if (rh < (1u << TEX0.TH) || CLAMP.MAXV >= (1u << TEX0.TH))
		{
			region.SetY(static_cast<s32>(CLAMP.MINV), static_cast<s32>(CLAMP.MAXV + 1u));
			GL_CACHE("TC: Region clamp optimization: %d height -> %d", 1 << TEX0.TW, region.GetHeight());
		}
	}
	else if (CLAMP.WMT == CLAMP_REGION_REPEAT && CLAMP.MINV != 0)
	{
		const u32 rh = ((CLAMP.MINV | CLAMP.MAXV) - CLAMP.MAXV) + 1;
		if (rh < (1u << TEX0.TH) || (CLAMP.MAXV != 0 && (rh <= (1u << TEX0.TH))))
		{
			region.SetY(static_cast<s32>(CLAMP.MAXV), static_cast<s32>((CLAMP.MINV | CLAMP.MAXV) + 1u));
			GL_CACHE("TC: Region repeat optimization: %d height -> %d", 1 << TEX0.TW, region.GetHeight());
		}
	}

	return region;
}

using BlockHashState = XXH3_state_t;

PCSX2_FORCE_INLINE static void BlockHashReset(BlockHashState& st)
{
	XXH3_64bits_reset(&st);
}

PCSX2_FORCE_INLINE static void BlockHashAccumulate(BlockHashState& st, const u8* bp)
{
	GSXXH3_64bits_update(&st, bp, GS_BLOCK_SIZE);
}

PCSX2_FORCE_INLINE static void BlockHashAccumulate(BlockHashState& st, const u8* bp, size_t size)
{
	GSXXH3_64bits_update(&st, bp, size);
}

PCSX2_FORCE_INLINE static GSTextureCache::HashType FinishBlockHash(BlockHashState& st)
{
	return GSXXH3_64bits_digest(&st);
}

struct ExpandedLevel
{
	const u8* data = nullptr;
	int width;
	int height;
	u32 pitch;
	bool indexed;
};

static void HashTextureLevel(const GIFRegTEX0& TEX0, const GIFRegTEXA& TEXA, GSTextureCache::SourceRegion region, BlockHashState& hash_st, u8* temp, bool legacy_offset, ExpandedLevel* expanded = nullptr)
{
	const GSLocalMemory::psm_t& psm = GSLocalMemory::m_psm[TEX0.PSM];
	const GSVector2i& bs = psm.bs;
	const int tw = region.HasX() ? region.GetWidth() : static_cast<int>(1u << TEX0.TW);
	const int th = region.HasY() ? region.GetHeight() : static_cast<int>(1u << TEX0.TH);

	// From GSLocalMemory foreachBlock(), used for reading textures.
	// We want to hash the exact same blocks here.
	const GSVector4i rect(region.GetRect(tw, th));
	const GSVector4i block_rect(rect.ralign<Align_Outside>(bs));
	GSLocalMemory& mem = g_gs_renderer->m_mem;
	const GSOffset off = mem.GetOffset(TEX0.TBP0, TEX0.TBW, TEX0.PSM);

	// For textures which are smaller than the block size, we expand and then hash.
	// This is because otherwise we get the padding bytes, which can be random junk.
	// We also expand formats where the bits contributing to the texture do not cover
	// all the 32 bits, as otherwise we'll get differing hash values if game overlap
	// the texture data with other textures/framebuffers/etc (which is common).
	// Even though you might think this would be slower than just hashing for the hash
	// cache, it actually ends up faster (unswizzling is faster than hashing).
	if (tw < bs.x || th < bs.y || psm.fmsk != 0xFFFFFFFFu || region.GetMaxX() > 0 || region.GetMinY() > 0)
	{
		// Expand texture indices. Align to 32 bytes for AVX2.
		const bool palette = (psm.pal > 0);
		const u32 texel_shift = palette ? 0u : 2u;
		const u32 pitch = VectorAlign(static_cast<u32>(block_rect.width()) << texel_shift);
		const u32 row_size = static_cast<u32>(tw) << texel_shift;
		const GSLocalMemory::readTexture rtx = palette ? psm.rtxP : psm.rtx;

		// Use temp buffer for expanding, since we may not need to update.
		const int read_pitch = static_cast<int>(pitch);
		rtx(mem, off, block_rect, temp, read_pitch, TEXA);

		// Hash the expanded texture.
		const size_t row_offset = static_cast<size_t>(pitch) * static_cast<size_t>(rect.top - block_rect.top);
		// In-memory lookups must cover exactly the bytes PreloadTexture uploads.
		// Existing texture packs name unaligned RGBA regions using a byte offset.
		const size_t column_offset = static_cast<size_t>(rect.left - block_rect.left) << (legacy_offset ? 0u : texel_shift);
		const u8* ptr = temp + row_offset + column_offset;
		if (expanded)
			*expanded = {ptr, tw, th, pitch, palette};
		if (pitch == row_size)
		{
			const size_t hash_byte_count = static_cast<size_t>(pitch) * static_cast<size_t>(th);
			BlockHashAccumulate(hash_st, ptr, hash_byte_count);
		}
		else
		{
			for (int y = 0; y < th; y++, ptr += pitch)
			{
				BlockHashAccumulate(hash_st, ptr, row_size);
			}
		}
	}
	else
	{
		GSOffset::BNHelper bn = off.bnMulti(block_rect.left, block_rect.top);
		const u32 block_shift_x = static_cast<u32>(off.blockShiftX());
		const u32 block_shift_y = static_cast<u32>(off.blockShiftY());
		const int right = DivideByPowerOfTwoFloor({.value = block_rect.right, .shift = block_shift_x});
		const int bottom = DivideByPowerOfTwoFloor({.value = block_rect.bottom, .shift = block_shift_y});

		for (; bn.blkY() < bottom; bn.nextBlockY())
		{
			for (; bn.blkX() < right; bn.nextBlockX())
			{
				BlockHashAccumulate(hash_st, mem.BlockPtr(bn.value()));
			}
		}
	}
}

void GSTextureCache::Source::PreloadLevel(int level)
{
	if (level < 0 || level > 6)
	{
		return;
	}

	const u32 layer_index = static_cast<u32>(level);
	const SourceRegion region = level == 0 ? m_region : m_region.AdjustForMipmap(layer_index);
	ExpandedLevel expanded{};
	BlockHashState hash_st;
	BlockHashReset(hash_st);
	HashTextureLevel(m_TEX0, m_TEXA, region, hash_st, s_unswizzle_buffer, false, &expanded);
	const HashType hash = FinishBlockHash(hash_st);

	// Layer is complete again, regardless of whether the hash matches or not (and we reupload).
	const u8 layer_bit = static_cast<u8>(1u << layer_index);
	m_complete_layers |= layer_bit;

	// Check whether the hash matches. Black textures will be 0, so check the valid bit.
	if ((m_valid_hashes & layer_bit) != 0u && m_layer_hash[level] == hash)
	{
		return;
	}

	m_valid_hashes |= layer_bit;
	m_layer_hash[level] = hash;

	// Indexed textures get their alpha range from the palette, never the index bytes.
	const bool indexed = m_palette != nullptr;
	std::pair<u8, u8> alpha;
	std::pair<u8, u8>* const range = m_valid_alpha_minmax && !indexed ? &alpha : nullptr;
	if (expanded.data && expanded.indexed == indexed)
	{
		// Consume the scratch view before any other texture read can overwrite it.
		if (range)
		{
			alpha = GSGetRGBA8AlphaMinMax(expanded.data, static_cast<u32>(expanded.width), static_cast<u32>(expanded.height), expanded.pitch);
		}
		m_texture->Update(GSVector4i(0, 0, expanded.width, expanded.height), expanded.data, static_cast<int>(expanded.pitch), level);
	}
	else
	{
		PreloadTexture(m_TEX0, m_TEXA, region, g_gs_renderer->m_mem, indexed, m_texture, level, range);
	}

	if (range)
	{
		m_alpha_minmax.first = std::min(m_alpha_minmax.first, alpha.first);
		m_alpha_minmax.second = std::max(m_alpha_minmax.second, alpha.second);
	}
}

void GSTextureCache::PreloadTexture(const GIFRegTEX0& TEX0, const GIFRegTEXA& TEXA, SourceRegion region, GSLocalMemory& mem,
	bool paltex, GSTexture* tex, int level, std::pair<u8, u8>* alpha_minmax)
{
	// m_TEX0 is adjusted for mips (messy, should be changed).
	const GSLocalMemory::psm_t& psm = GSLocalMemory::m_psm[TEX0.PSM];
	const GSVector2i& bs = psm.bs;
	const int tw = region.HasX() ? region.GetWidth() : static_cast<int>(1u << TEX0.TW);
	const int th = region.HasY() ? region.GetHeight() : static_cast<int>(1u << TEX0.TH);

	// Expand texture/apply palette.
	const GSVector4i rect(region.GetRect(tw, th));
	const GSVector4i block_rect(rect.ralign<Align_Outside>(bs));
	const GSOffset off(mem.GetOffset(TEX0.TBP0, TEX0.TBW, TEX0.PSM));
	const int read_width = block_rect.width();
	const int bytes_per_texel = static_cast<int>(sizeof(u32));
	int pitch = read_width * bytes_per_texel;
	GSLocalMemory::readTexture rtx = psm.rtx;
	if (paltex)
	{
		pitch /= bytes_per_texel;
		rtx = psm.rtxP;
	}

	// If we can stream it directly to GPU memory, do so, otherwise go through a temp buffer.
	const GSVector4i unoffset_rect(0, 0, tw, th);
	GSTexture::GSMap map;
	if (rect.eq(block_rect) && !alpha_minmax && tex->Map(map, &unoffset_rect, level))
	{
		rtx(mem, off, block_rect, map.bits, map.pitch, TEXA);
		tex->Unmap();
	}
	else
	{
		pitch = VectorAlign(pitch);

		u8* buff = s_unswizzle_buffer;
		rtx(mem, off, block_rect, buff, pitch, TEXA);

		const u32 texel_shift = paltex ? 0u : 2u;
		const size_t row_offset = static_cast<size_t>(pitch) * static_cast<size_t>(rect.top - block_rect.top);
		const size_t column_offset = static_cast<size_t>(rect.left - block_rect.left) << texel_shift;
		const u8* const ptr = buff + row_offset + column_offset;

		if (alpha_minmax)
		{
			*alpha_minmax = GSGetRGBA8AlphaMinMax(ptr, unoffset_rect.width(), unoffset_rect.height(), static_cast<u32>(pitch));
		}

		tex->Update(unoffset_rect, ptr, pitch, level);
	}
}

GSTextureCache::HashCacheKey::HashCacheKey()
	: TEX0Hash(0)
	, CLUTHash(0)
	, region_width(0)
	, region_height(0)
{
	TEX0.U64 = 0;
	TEXA.U64 = 0;
}

GSTextureCache::HashCacheKey GSTextureCache::HashCacheKey::Create(const GIFRegTEX0& TEX0, const GIFRegTEXA& TEXA, const u32* clut, const GSVector2i* lod, SourceRegion region)
{
	const GSLocalMemory::psm_t& psm = GSLocalMemory::m_psm[TEX0.PSM];

	HashCacheKey ret;
	ret.TEX0.U64 = TEX0.U64 & 0x00000003FFF00000ULL; // PSM, TW, TH
	ret.TEXA.U64 = (psm.pal == 0 && psm.fmt > 0) ? (TEXA.U64 & 0x000000FF000080FFULL) : 0;
	ret.CLUTHash = clut ? GSTextureCache::PaletteKeyHash{}({clut, psm.pal}) : 0;
	ret.region_width = static_cast<u16>(region.GetWidth());
	ret.region_height = static_cast<u16>(region.GetHeight());

	BlockHashState hash_st;
	BlockHashReset(hash_st);

	const bool legacy_offset = GSConfig.LoadTextureReplacements || GSConfig.DumpReplaceableTextures;
	HashTextureLevel(TEX0, TEXA, region, hash_st, s_unswizzle_buffer, legacy_offset);

	if (lod)
	{
		// hash and combine full mipmaps when enabled
		const int basemip = lod->x;
		const int nmips = lod->y - lod->x + 1;
		for (int i = 1; i < nmips; i++)
		{
			const GIFRegTEX0 MIP_TEX0{g_gs_renderer->GetTex0Layer(basemip + i)};
			HashTextureLevel(MIP_TEX0, TEXA, region.AdjustForMipmap(i), hash_st, s_unswizzle_buffer, legacy_offset);
		}
	}

	ret.TEX0Hash = FinishBlockHash(hash_st);

	return ret;
}

GSTextureCache::HashCacheKey GSTextureCache::HashCacheKey::WithRemovedCLUTHash() const
{
	HashCacheKey ret{*this};
	ret.CLUTHash = 0;
	return ret;
}

void GSTextureCache::HashCacheKey::RemoveCLUTHash()
{
	CLUTHash = 0;
}

u64 GSTextureCache::HashCacheKeyHash::operator()(const HashCacheKey& key) const
{
	std::size_t h = 0;
	HashCombine(h, key.TEX0Hash, key.CLUTHash, key.TEX0.U64, key.TEXA.U64,
		static_cast<u64>(key.region_width) | (static_cast<u64>(key.region_height) << 16u));
	return h;
}
