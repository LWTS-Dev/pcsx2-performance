// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#pragma once

#include "GS/Renderers/Common/GSRenderer.h"
#include "GS/Renderers/Common/GSFastList.h"
#include "GS/Renderers/Common/GSDirtyRect.h"

#include <unordered_map>
#include <vector>
#include <utility>
#include <limits>

class GSHwHack;

// Only for debugging. Reads back every target to local memory after drawing, effectively
// disabling caching between draws.
//#define DISABLE_HW_TEXTURE_CACHE

class GSTextureCache
{
public:
	friend GSHwHack;

	enum : u8
	{
		RenderTarget,
		DepthStencil
	};

	constexpr static u32 MAX_BP = 0x3fff;

	constexpr static GSVector4 FullSrcRect = GSVector4::cxpr(0.0f, 0.0f, 1.0f, 1.0f);

	constexpr static bool CheckOverlap(const u32 a_bp, const u32 first_block_range_end, const u32 second_block_range_start, const u32 b_bp_end) noexcept
	{
		u32 b_bp_start_synced = second_block_range_start;
		u32 b_bp_end_synced = b_bp_end;

		// Check for wrapping
		if (first_block_range_end > GS_MAX_BLOCKS && b_bp_end < a_bp)
		{
			b_bp_start_synced += GS_MAX_BLOCKS;
			b_bp_end_synced += GS_MAX_BLOCKS;
		}

		const bool valid = a_bp <= first_block_range_end && b_bp_start_synced <= b_bp_end_synced;
		const bool overlap = a_bp <= b_bp_end_synced && first_block_range_end >= b_bp_start_synced;
		return valid && overlap;
	}

	struct SourceRegion
	{
		u64 bits;

		bool HasX() const { return static_cast<u32>(bits) != 0; }
		bool HasY() const { return static_cast<u32>(bits >> 32u) != 0; }
		bool HasEither() const { return (bits != 0); }

		void ClearX() { bits &= ~0xFFFFFFFFULL; }
		void ClearY() { bits &= 0xFFFFFFFFULL; }

		void SetX(s32 min, s32 max) { bits |= (static_cast<u64>(static_cast<u16>(min)) | (static_cast<u64>(static_cast<u16>(max)) << 16u)); }
		void SetY(s32 min, s32 max) { bits |= ((static_cast<u64>(static_cast<u16>(min)) << 32u) | (static_cast<u64>(static_cast<u16>(max)) << 48u)); }

		s32 GetMinX() const { return static_cast<s16>(bits); }
		s32 GetMaxX() const { return static_cast<s16>((bits >> 16u) & 0xFFFFu); }
		s32 GetMinY() const { return static_cast<s16>((bits >> 32u) & 0xFFFFu); }
		s32 GetMaxY() const { return static_cast<s16>(bits >> 48u); }

		s32 GetWidth() const { return (GetMaxX() - GetMinX()); }
		s32 GetHeight() const { return (GetMaxY() - GetMinY()); }

		/// Returns true if the area of the region exceeds the TW/TH size (i.e. "fixed tex0").
		bool IsFixedTEX0(GIFRegTEX0 TEX0) const;
		bool IsFixedTEX0(int tw, int th) const;
		bool IsFixedTEX0W(int tw) const;
		bool IsFixedTEX0H(int th) const;

		/// Returns the size that the region occupies.
		GSVector2i GetSize(int tw, int th) const;

		/// Returns the rectangle relative to the texture base pointer that the region occupies.
		GSVector4i GetRect(int tw, int th) const;

		/// When TW/TH is less than the extents covered by the region ("fixed tex0"), returns the offset
		/// which should be applied to any coordinates to relocate them to the actual region.
		GSVector4i GetOffset(int tw, int th) const;

		/// Reduces the range of texels relative to the specified mipmap level.
		SourceRegion AdjustForMipmap(u32 level) const;

		/// Adjusts the texture base pointer and block width relative to the region.
		void AdjustTEX0(GIFRegTEX0* TEX0) const;

		/// Creates a new source region based on the CLAMP register.
		static SourceRegion Create(GIFRegTEX0 TEX0, GIFRegCLAMP CLAMP);
	};

	using HashType = u64;

	struct HashCacheKey
	{
		HashType TEX0Hash, CLUTHash;
		GIFRegTEX0 TEX0;
		GIFRegTEXA TEXA;
		u32 region_width;
		u32 region_height;

		HashCacheKey();

		static HashCacheKey Create(const GIFRegTEX0& TEX0, const GIFRegTEXA& TEXA, const u32* clut, const GSVector2i* lod, SourceRegion region);

		HashCacheKey WithRemovedCLUTHash() const;
		void RemoveCLUTHash();

		PCSX2_FORCE_INLINE bool operator==(const HashCacheKey& e) const { return std::memcmp(this, &e, sizeof(*this)) == 0; }
		PCSX2_FORCE_INLINE bool operator!=(const HashCacheKey& e) const { return std::memcmp(this, &e, sizeof(*this)) != 0; }
		PCSX2_FORCE_INLINE bool operator<(const HashCacheKey& e) const { return std::memcmp(this, &e, sizeof(*this)) < 0; }
	};
	static_assert(sizeof(HashCacheKey) == 40, "HashCacheKey has no padding");

	struct HashCacheKeyHash
	{
		u64 operator()(const HashCacheKey& key) const;
	};

	struct HashCacheEntry
	{
		GSTexture* texture;
		u32 refcount;
		u32 idle_since;
		std::pair<u8, u8> alpha_minmax;
		bool valid_alpha_minmax;
		bool is_replacement;
		bool reused = false;
	};

	using HashCacheMap = std::unordered_map<HashCacheKey, HashCacheEntry, HashCacheKeyHash>;

	struct SurfaceOverlapParams
	{
		u32 first_range_start;
		u32 first_range_end;
		u32 compared_base_block;
		u32 compared_buffer_width;
		u32 compared_pixel_storage_mode;
		GSVector4i compared_rect;
	};

	class Surface : public GSAlignedClass<32>
	{
	protected:
		Surface();
		~Surface() = default;

		bool OverlapsHelper(const SurfaceOverlapParams& params) const;

	public:
		GSTexture* m_texture = nullptr;
		GIFRegTEX0 m_TEX0 = {};
		GIFRegTEXA m_TEXA = {};
		GSVector2i m_unscaled_size = {};
		float m_scale = 0.0f;
		int m_age = 0;
		u32 m_end_block = MAX_BP; // Hint of the surface area.
		bool m_32_bits_fmt = false; // Allow to detect the casting of 32 bits as 16 bits texture
		bool m_was_dst_matched = false;
		bool m_shared_texture = false;

		PCSX2_FORCE_INLINE GSTexture* GetTexture() const { return m_texture; }
		PCSX2_FORCE_INLINE int GetUnscaledWidth() const { return m_unscaled_size.x; }
		PCSX2_FORCE_INLINE int GetUnscaledHeight() const { return m_unscaled_size.y; }
		PCSX2_FORCE_INLINE const GSVector2i& GetUnscaledSize() const { return m_unscaled_size; }
		PCSX2_FORCE_INLINE GSVector4i GetUnscaledRect() const { return GSVector4i::loadh(m_unscaled_size); }
		PCSX2_FORCE_INLINE float GetScale() const { return m_scale; }

		/// Returns true if the target wraps around the end of GS memory.
		bool Wraps() const { return (m_end_block < m_TEX0.TBP0); }

		/// Returns the end block for the target, but doesn't wrap at 0x3FFF.
		/// Can be used for overlap tests.
		u32 UnwrappedEndBlock() const { return (m_end_block + (Wraps() ? GS_MAX_BLOCKS : 0)); }

		bool Inside(u32 bp, u32 bw, u32 psm, const GSVector4i& rect) const;
		bool Overlaps(u32 bp, u32 bw, u32 psm, const GSVector4i& rect) const;
	};

	struct PaletteKey
	{
		const u32* clut;
		u16 pal;
	};

	class Palette
	{
	private:
		u32* m_clut;
		GSTexture* m_tex_palette;
		u16 m_pal;
		std::pair<u8, u8> m_alpha_minmax;

	public:
		Palette(const u32* clut, u16 pal, bool need_gs_texture);
		~Palette();

		PCSX2_FORCE_INLINE std::pair<u8, u8> GetAlphaMinMax() const { return m_alpha_minmax; }
		std::pair<u8, u8> GetAlphaMinMax(u8 min_index, u8 max_index) const;

		// Disable copy constructor and copy operator
		Palette(const Palette&) = delete;
		Palette& operator=(const Palette&) = delete;

		// Disable move constructor and move operator
		Palette(const Palette&&) = delete;
		Palette& operator=(const Palette&&) = delete;

		GSTexture* GetPaletteGSTexture();

		PaletteKey GetPaletteKey();

		void InitializeTexture();
	};

	struct PaletteKeyHash
	{
		// Calculate hash
		u64 operator()(const PaletteKey& key) const;
	};

	struct PaletteKeyEqual
	{
		// Compare pal value and clut contents
		bool operator()(const PaletteKey& lhs, const PaletteKey& rhs) const;
	};

	struct TempZAddress
	{
		u32 ZBP;
		int offset;
		int rt_offset;
		GSVector4i rect_since;
	};

	struct TargetCreateParams
	{
		GIFRegTEX0 texture_register;
		GSVector2i unscaled_size;
		float scale;
		int target_type;
		bool clear;
	};

	struct TargetValidChannelParams
	{
		u32 pixel_storage_mode;
		u32 framebuffer_mask;
	};

	enum class TargetOldTextureDisposition : u8
	{
		Recycle,
		Delete,
		Keep
	};

	struct TargetResizeParams
	{
		GSVector2i unscaled_size;
		bool require_new_rect = false;
		GSVector4i new_rect = GSVector4i::zero();
		TargetOldTextureDisposition old_texture_disposition = TargetOldTextureDisposition::Recycle;
	};

	class Target : public Surface
	{
	public:
		const int m_type = 0;
		int m_alpha_max = 0;
		int m_alpha_min = 0;
		bool m_alpha_range = false;

		// Valid alpha means "we have rendered to the alpha channel of this target".
		// A false value means that the alpha in local memory is still valid/up-to-date.
		bool m_valid_alpha_low = false;
		bool m_valid_alpha_high = false;
		bool m_valid_rgb = false;
		bool m_rt_alpha_scale = false;
		bool m_downscaled = false;
		u64 m_last_draw = 0;

		bool m_is_frame = false;
		bool m_used = false;
		float OffsetHack_modxy = 0.0f;
		GSDirtyRectList m_dirty;
		GSVector4i m_valid{};
		GSVector4i m_drawn_since_read{};
		int readbacks_since_draw = 0;

	public:
		Target(GIFRegTEX0 TEX0, int type, const GSVector2i& unscaled_size, float scale, GSTexture* texture);
		~Target();

		static Target* Create(const TargetCreateParams& params);

		bool OverlapsValid(u32 bp, u32 bw, u32 psm, const GSVector4i& rect) const;

		PCSX2_FORCE_INLINE bool HasValidAlpha() const { return (m_valid_alpha_low || m_valid_alpha_high); }
		bool HasValidBitsForFormat(u32 psm, bool req_color, bool req_alpha, bool width_match);

		void ResizeDrawn(const GSVector4i& rect);
		void UpdateDrawn(const GSVector4i& rect, bool can_resize = true);
		void ResizeValidity(const GSVector4i& rect);
		void UpdateValidity(const GSVector4i& rect, bool can_resize = true);

		void ScaleRTAlpha();
		void UnscaleRTAlpha();
		void RearrangeTarget(u32 new_bw, bool recycle = true);

		void Update(bool cannot_scale = false);

		/// Updates the target, if the dirty area intersects with the specified rectangle.
		void UpdateIfDirtyIntersects(const GSVector4i& rc);

		/// Updates the valid alpha flag, based on PSM and fbmsk.
		void UpdateValidChannels(const TargetValidChannelParams& params);

		/// Resizes target texture, DOES NOT RESCALE.
		bool ResizeTexture(const TargetResizeParams& params);

	private:
		void UpdateTextureDebugName();
	};

	class Source : public Surface
	{
		struct SourceWriteBatch
		{
			int layer;
			const GSOffset& offset;
			GSVector4i rect[8];
			u32 count = 0;
		};

		void PreloadLevel(int level);
		u32 CollectRepeating(SourceWriteBatch& batch, const GSVector4i& r, const GSVector2i& bs);
		u32 CollectPhysical(SourceWriteBatch& batch, const GSVector4i& r, const GSVector2i& bs);
		void Write(SourceWriteBatch& batch, const GSVector4i& r);
		void Flush(SourceWriteBatch& batch);

	public:
		HashCacheEntry* m_from_hash_cache = nullptr;
		std::shared_ptr<Palette> m_palette_obj;
		std::unique_ptr<u32[]> m_valid; // each u32 bits map to the 32 blocks of that page
		GSTexture* m_palette = nullptr;
		GSVector4i m_valid_rect = {};
		GSVector2i m_lod = {};
		SourceRegion m_region = {};
		u8 m_valid_hashes = 0;
		u8 m_complete_layers = 0;
		bool m_target = false;
		bool m_target_direct = false;
		bool m_repeating = false;
		bool m_valid_alpha_minmax = false;
		std::pair<u8, u8> m_alpha_minmax = {0u, 255u};
		std::vector<GSVector2i>* m_p2t = nullptr;
		// Keep a trace of the target origin. There is no guarantee that pointer will
		// still be valid on future. However it ought to be good when the source is created
		// so it can be used to access un-converted data for the current draw call.
		Target* m_from_target = nullptr;
		GIFRegTEX0 m_from_target_TEX0 = {}; // TEX0 of the target texture, if any, else equal to texture TEX0
		GIFRegTEX0 m_layer_TEX0[7] = {}; // Detect already loaded value
		HashType m_layer_hash[7] = {};
		u32 m_surface_index = std::numeric_limits<u32>::max();
		FastListPageLinks m_page_links;
		GSOffset::PageLooper m_pages;

	public:
		Source(const GIFRegTEX0& TEX0, const GIFRegTEXA& TEXA);
		virtual ~Source();

		PCSX2_FORCE_INLINE bool CanPreload() const { return CanPreloadTextureSize(m_TEX0.TW, m_TEX0.TH); }
		PCSX2_FORCE_INLINE bool IsFromTarget() const { return m_target; }
		bool IsPaletteFormat() const;

		PCSX2_FORCE_INLINE const SourceRegion& GetRegion() const { return m_region; }
		PCSX2_FORCE_INLINE GSVector2i GetRegionSize() const { return m_region.GetSize(m_unscaled_size.x, m_unscaled_size.y); }
		PCSX2_FORCE_INLINE GSVector4i GetRegionRect() const { return m_region.GetRect(m_unscaled_size.x, m_unscaled_size.y); }
		PCSX2_FORCE_INLINE const std::pair<u8, u8> GetAlphaMinMax() const { return m_alpha_minmax; }

		void SetPages();

		void Update(const GSVector4i& rect, int layer = 0);
		void UpdateLayer(const GIFRegTEX0& TEX0, const GSVector4i& rect, int layer = 0);

		bool ClutMatch(const PaletteKey& palette_key);
	};

	class PaletteMap
	{
	private:
		static const u16 MAX_CACHED_PALETES = 4096; // Max size of each map.

		// Array of 2 maps, the first for 64B palettes and the second for 1024B palettes.
		// Each map stores the key PaletteKey (clut copy, pal value) pointing to the relevant shared pointer to Palette object.
		// There is one PaletteKey per Palette, and the hashing and comparison of PaletteKey is done with custom operators PaletteKeyHash and PaletteKeyEqual.
		using Map = std::unordered_map<PaletteKey, std::shared_ptr<Palette>, PaletteKeyHash, PaletteKeyEqual>;
		std::array<Map, 2> m_maps;
		// Node addresses survive rehash. Reset before any erasure, without
		// adding a shared owner that would prevent an unused palette expiring.
		std::array<const Map::value_type*, 2> m_last{};
		void RemoveUnused(size_t index, u16 pal);

	public:
		PaletteMap();
		PaletteMap(const PaletteMap&) = delete;
		PaletteMap& operator=(const PaletteMap&) = delete;

		// Retrieves a shared pointer to a valid Palette from m_maps or creates a new one adding it to the data structure
		std::shared_ptr<Palette> LookupPalette(u16 pal, bool need_gs_texture);
		std::shared_ptr<Palette> LookupPalette(const u32* clut, u16 pal, bool need_gs_texture);

		void Clear(); // Clears m_maps, thus deletes Palette objects
	};

	struct SourceTextureSwapParams
	{
		GSTexture* previous_texture;
		GSTexture* replacement_texture;
	};

	class SourceMap
	{
	public:
		std::vector<Source*> m_surfaces;
		FastListPageMap<Source*, GS_MAX_PAGES> m_map;
		u32 m_cache_frame = 0;

		void ReleaseTexture(HashCacheEntry& entry) const
		{
			pxAssert(entry.refcount > 0);
			if (--entry.refcount == 0)
				entry.idle_since = m_cache_frame;
		}

		void Add(Source* s);
		void SwapTexture(const SourceTextureSwapParams& params);
		void RemoveAll();
		void RemoveAt(Source* s);
	};

	struct TargetHeightElem
	{
		union
		{
			u32 bits;

			struct
			{
				u32 bp : 14;
				u32 fbw : 6;
				u32 psm : 6;
				u32 pad : 6;
			};
		};

		s32 width;
		s32 height;
		u32 age;
	};

	struct SurfaceOffsetKeyElem
	{
		u32 psm;
		u32 bp;
		u32 bw;
		GSVector4i rect;
	};

	struct SurfaceOffsetKey
	{
		std::array<SurfaceOffsetKeyElem, 2> elems; // A and B elems.
	};

	struct SurfaceOffset
	{
		bool is_valid;
		GSVector4i b2a_offset; // B to A offset in B coords.
	};

	struct SurfaceOffsetKeyHash
	{
		std::size_t operator()(const SurfaceOffsetKey& key) const;
	};

	struct SurfaceOffsetKeyEqual
	{
		bool operator()(const SurfaceOffsetKey& lhs, const SurfaceOffsetKey& rhs) const;
	};

protected:
	PaletteMap m_palette_map;
	SourceMap m_src;
	u64 m_source_memory_usage = 0;
	HashCacheMap m_hash_cache;
	u64 m_hash_cache_memory_usage = 0;
	u64 m_hash_cache_replacement_memory_usage = 0;
	std::optional<u64> m_hash_cache_budget;
	u32 m_cache_scan_delay = 0;
	u32 m_cache_reuse_age = 0;
	u32 m_budget_sample_countdown = 0;
	struct
	{
		u64 samples = 0;
		u64 peak_cache_bytes = 0;
		u64 min_cache_budget = 0;
		u64 late_hits = 0;
		u64 rejected = 0;
		u64 pressure_evictions = 0;
	} m_adaptive_stats;

	FastList<Target*> m_dst[2];
	FastList<TargetHeightElem> m_target_heights;
	u64 m_target_memory_usage = 0;

	int m_expected_src_bp = -1;
	int m_remembered_src_bp = -1;
	int m_expected_dst_bp = -1;
	int m_remembered_dst_bp = -1;

	constexpr static size_t S_SURFACE_OFFSET_CACHE_MAX_SIZE = std::numeric_limits<u16>::max();
	std::unordered_map<SurfaceOffsetKey, SurfaceOffset, SurfaceOffsetKeyHash, SurfaceOffsetKeyEqual> m_surface_offset_cache;

	struct PrivateColorImage
	{
		std::shared_ptr<Palette> palette;
		std::unique_ptr<GSTexture> texture;
	};
	std::array<PrivateColorImage, 2> m_private_color_images;
	std::unique_ptr<GSTexture> m_private_index_image;
	u64 m_private_index_generation = 0;
	std::unique_ptr<GSTexture> m_bank_image;
	u64 m_bank_generation = 0;
	u64 m_bank_tex0 = 0;
	u64 m_bank_texa = 0;
	Source* m_temporary_source = nullptr; // invalidated after the draw
	GSTexture* m_temporary_z = nullptr; // invalidated after the draw
	TempZAddress m_temporary_z_info;

	std::unique_ptr<GSDownloadTexture> m_color_download_texture;
	std::unique_ptr<GSDownloadTexture> m_uint16_download_texture;
	std::unique_ptr<GSDownloadTexture> m_uint32_download_texture;

	Source* CreateSource(const GIFRegTEX0& TEX0, const GIFRegTEXA& TEXA, const GIFRegCLAMP& CLAMP, Target* t, int x_offset, int y_offset, const GSVector2i* lod, const GSVector4i* src_range, GSTexture* gpu_clut, SourceRegion region, bool force_temporary = false);

	bool PreloadTarget(GIFRegTEX0 TEX0, const GSVector2i& size, const GSVector2i& valid_size, bool is_frame,
		bool preload, bool preserve_target, const GSVector4i draw_rect, Target* dst, GSTextureCache::Source* src = nullptr);

	// Returns scaled texture size.
	static GSVector2i ScaleRenderTargetSize(const GSVector2i& sz, float scale);

	/// Expands a target when the block pointer for a display framebuffer is within another target, but the read offset
	/// plus the height is larger than the current size of the target.
	void ScaleTargetForDisplay(Target* t, const GIFRegTEX0& dispfb, int real_w, int real_h);

	/// Resizes the download texture if needed.
	bool PrepareDownloadTexture(u32 width, u32 height, GSTexture::Format format, std::unique_ptr<GSDownloadTexture>* tex);

	HashCacheEntry* LookupHashCache(const GIFRegTEX0& TEX0, const GIFRegTEXA& TEXA, bool& paltex, const u32* clut, const GSVector2i* lod, SourceRegion region);
	HashCacheMap::iterator RemoveFromHashCache(HashCacheMap::iterator it, bool release);
	void AgeHashCache(bool advance_age = true);

	static void PreloadTexture(const GIFRegTEX0& TEX0, const GIFRegTEXA& TEXA, SourceRegion region, GSLocalMemory& mem, bool paltex, GSTexture* tex, int level, std::pair<u8, u8>* alpha_minmax);

	// TODO: virtual void Write(Source* s, const GSVector4i& r) = 0;
	// TODO: virtual void Write(Target* t, const GSVector4i& r) = 0;

	Source* CreateMergedSource(GIFRegTEX0 TEX0, GIFRegTEXA TEXA, SourceRegion region, float scale);

	// Used in target lookup functions to determine new sizes of targets.
	struct RescaleHelper
	{
		RescaleHelper(const GSVector2i& size, float scale);
		void CalcRescale(const Target* tgt);
		void SetNewSize(const GSVector2i& new_size, float scale);

		const GSVector2i m_size;
		float m_scale;
		GSVector2i m_new_size{};
		GSVector2i m_new_scaled_size{};
		GSVector4 m_dRect{};
		bool m_clear = true;
	};

public:
	GSTextureCache();
	~GSTextureCache();

	PCSX2_FORCE_INLINE u64 GetHashCacheMemoryUsage() const { return m_hash_cache_memory_usage; }
	PCSX2_FORCE_INLINE u64 GetHashCacheReplacementMemoryUsage() const { return m_hash_cache_replacement_memory_usage; }
	void UpdateHashCacheBudget();
	const std::optional<u64>& GetHashCacheBudget() const { return m_hash_cache_budget; }
	PCSX2_FORCE_INLINE u64 GetTotalHashCacheMemoryUsage() const { return (m_hash_cache_memory_usage + m_hash_cache_replacement_memory_usage); }
	PCSX2_FORCE_INLINE u64 GetSourceMemoryUsage() const { return m_source_memory_usage; }
	PCSX2_FORCE_INLINE u64 GetTargetMemoryUsage() const { return m_target_memory_usage; }

	// Only retire pending draw regions after a successful transfer.
	bool Read(Target* t, const GSVector4i& r);
	void Read(Source* t, const GSVector4i& r);
	void RemoveAll(bool sources, bool targets, bool hash_cache);
	void ReadbackAll();
	void CopySnapshotVRAM(u8* destination);
	static void AddDirtyRectTarget(Target* target, GSVector4i rect, u32 psm, u32 bw, RGBAMask rgba, bool req_linear = false);
	void ResizeTarget(Target* t, GSVector4i rect, u32 tbp, u32 psm, u32 tbw);
	static bool FullRectDirty(Target* target, u32 rgba_mask);
	static bool FullRectDirty(Target* target);
	bool CanTranslate(u32 bp, u32 bw, u32 can_translate_source_pixel_storage_mode, GSVector4i r, u32 dbp,
		u32 can_translate_destination_pixel_storage_mode, u32 dbw);
	GSVector4i TranslateAlignedRectByPage(u32 tbp, u32 tebp, u32 aligned_translation_target_buffer_width, u32 tpsm,
		GSVector4i t_r, u32 sbp, u32 aligned_translation_source_pixel_storage_mode, u32 sbw, GSVector4i src_r,
		bool is_invalidation = false);
	GSVector4i TranslateAlignedRectByPage(Target* t, u32 sbp, u32 spsm, u32 sbw, GSVector4i src_r, bool is_invalidation = false);
	void DirtyRectByPage(u32 sbp, u32 spsm, u32 sbw, Target* t, GSVector4i src_r);
	void DirtyRectByPageOld(u32 sbp, u32 spsm, u32 sbw, Target* t, GSVector4i src_r);
	Source* LookupBankSource(GSLocalMemory& memory, u64 generation, const GIFRegTEX0& tex0, const GIFRegTEXA& texa);
	Source* LookupPrivateSource(const GSState::PrivateIndexedTexture& atlas, u64 generation, const GIFRegTEX0& tex0, const GIFRegTEXA& texa);
	GSTexture* LookupPaletteSource(u32 CBP, u32 CPSM, u32 CBW, GSVector2i& offset, float* scale, const GSVector2i& size);
	std::shared_ptr<Palette> LookupPaletteObject(const u32* clut, u16 pal, bool need_gs_texture);

	Source* LookupSource(const bool is_color, const GIFRegTEX0& TEX0, const GIFRegTEXA& TEXA, const GIFRegCLAMP& CLAMP, const GSVector4i& r, const GSVector2i* lod, const bool possible_shuffle, const bool linear, const GIFRegFRAME& frame, bool req_color = true, bool req_alpha = true);
	Source* LookupDepthSource(const bool is_depth, const GIFRegTEX0& TEX0, const GIFRegTEXA& TEXA, const GIFRegCLAMP& CLAMP, const GSVector4i& r, const bool possible_shuffle, const bool linear, const GIFRegFRAME& frame, bool req_color = true, bool req_alpha = true, bool palette = false);

	Target* FindTargetOverlap(Target* target, int type, int overlap_pixel_storage_mode);
	void CombineAlignedInsideTargets(Target* target, GSTextureCache::Source* src = nullptr);

private:
	Target* ProcessTargetAfterLookup(RescaleHelper& rescaler, Target* dst, GIFRegTEX0 TEX0, const GSVector2i& size, int type,
		bool used, u32 fbmask, bool is_frame, bool preload, bool preserve_rgb = true, bool preserve_alpha = true,
		const GSVector4i draw_rc = GSVector4i::zero(), bool is_shuffle = false, bool possible_clear = false,
		bool preserve_scale = false, GSTextureCache::Source* src = nullptr, GSTextureCache::Target* ds = nullptr, int offset = -1);

public:
	Target* CreateTarget(GIFRegTEX0 TEX0, const GSVector2i& size, const GSVector2i& valid_size, float scale, int type, bool used = true,
		u32 fbmask = 0, bool is_frame = false, bool preload = GSConfig.PreloadFrameWithGSData, bool preserve_target = true,
		const GSVector4i draw_rc = GSVector4i::zero(), GSTextureCache::Source* src = nullptr);

	Target* LookupDisplayTarget(GIFRegTEX0 TEX0, const GSVector2i& size, float scale, bool is_feedback);

	Target* LookupDrawTarget(GIFRegTEX0 TEX0, const GSVector2i& size, float scale, int draw_target_type, bool used = true, u32 fbmask = 0,
		bool preload = GSConfig.PreloadFrameWithGSData, bool preserve_rgb = true, bool preserve_alpha = true,
		const GSVector4i draw_rc = GSVector4i::zero(), bool is_shuffle = false, bool possible_clear = false, bool preserve_scale = false, GSTextureCache::Source* src = nullptr, GSTextureCache::Target* ds = nullptr, int offset = -1);

	struct ExactTargetLookupParams
	{
		u32 base_block;
		u32 buffer_width;
		int target_type;
		u32 range_end_block;
	};

	struct SharedBitsTargetLookupParams
	{
		u32 base_block;
		u32 pixel_storage_mode;
	};

	/// Looks up a target in the cache, and only returns it if the BP/BW match exactly.
	Target* GetExactTarget(const ExactTargetLookupParams& params);
	Target* GetTargetWithSharedBits(const SharedBitsTargetLookupParams& params) const;
	Target* FindOverlappingTarget(GSTextureCache::Target* target) const;
	Target* FindOverlappingTarget(u32 BP, u32 end_bp) const;
	Target* FindOverlappingTarget(u32 BP, u32 BW, u32 PSM, GSVector4i rc) const;

	struct HeightCacheLookupParams
	{
		u32 base_block;
		u32 buffer_width;
		u32 pixel_storage_mode;
		u32 maximum_age = std::numeric_limits<u32>::max();
		bool move_to_front = true;
	};

	GSVector2i GetTargetSize(u32 bp, u32 fbw, u32 psm, s32 min_width, s32 min_height, bool can_expand = true);
	bool HasTargetInHeightCache(const HeightCacheLookupParams& params);
	bool Has32BitTarget(u32 bp);

	void InvalidateContainedTargets(u32 start_bp, u32 contained_range_end_block, u32 write_psm = PSMCT32, u32 write_bw = 1, u32 write_framebuffer_mask = 0x00000000, bool ignore_exact = false);
	void InvalidateVideoMemType(int type, u32 invalidation_base_block, u32 write_pixel_storage_mode = PSMCT32, u32 write_fbmsk = 0, bool dirty_only = false);
	void InvalidateVideoMemSubTarget(GSTextureCache::Target* rt);
	void InvalidateVideoMem(const GSOffset& off, const GSVector4i& r, bool target = true);
	void InvalidateLocalMem(const GSOffset& off, const GSVector4i& r, bool full_flush = false);

	/// Removes any sources which point to the specified target.
	void InvalidateSourcesFromTarget(const Target* t);

	/// Removes any sources which point to the same address as a new target.
	void ReplaceSourceTexture(Source* s, GSTexture* new_texture, float new_scale, const GSVector2i& new_unscaled_size,
		HashCacheEntry* hc_entry, bool new_texture_is_shared);

	/// Converts single color value to depth using the specified shader expression.
	static float ConvertColorToDepth(u32 c, u32 color_depth_source_bits_per_pixel, u32 dst_bpp);

	/// Converts single depth value to colour using the specified shader expression.
	static u32 ConvertDepthToColor(float d, u32 depth_color_destination_bits_per_pixel);

	/// Copies RGB channels from depth target to a color target.
	bool CopyRGBFromDepthToColor(Target* dst, Target* depth_src);

	struct PageMoveParams
	{
		u32 source_base_block;
		u32 destination_base_block;
		u32 buffer_width;
		u32 pixel_storage_mode;
		GSVector4i source_rect;
		GSVector4i destination_rect;
	};

	struct CopyPagesParams
	{
		const Target* source_target;
		u32 source_buffer_width;
		u32 source_page_offset;
		const Target* destination_target;
		u32 destination_buffer_width;
		u32 destination_page_offset;
		u32 page_count;
		ShaderConvert shader = ShaderConvert::COPY;
	};

	bool Move(u32 SBP, u32 SBW, u32 SPSM, int sx, int sy, u32 DBP, u32 DBW, u32 DPSM, int dx, int dy, int w, int h);
	bool ShuffleMove(u32 BP, u32 BW, u32 PSM, int sx, int sy, int dx, int dy, int w, int h);
	bool PageMove(const PageMoveParams& params);
	void CopyPages(const CopyPagesParams& params);

	void IncAge();

	static const char* to_string(int type)
	{
		return (type == DepthStencil) ? "Depth" : "Color";
	}

	void AttachPaletteToSource(Source* s, u16 pal, bool need_gs_texture, bool update_alpha_minmax);
	void AttachPaletteToSource(Source* s, GSTexture* gpu_clut);
	SurfaceOffset ComputeSurfaceOffset(const GSOffset& off, const GSVector4i& r, const Target* t);
	SurfaceOffset ComputeSurfaceOffset(const SurfaceOffsetKeyElem& source, const Target* target);
	SurfaceOffset ComputeSurfaceOffset(const SurfaceOffsetKey& sok);

	/// Invalidates a temporary source, a partial copy only created from the current RT/DS for the current draw.
	void InvalidateTemporarySource();
	void SetTemporaryZ(GSTexture* temp_z);
	GSTexture* GetTemporaryZ();
	TempZAddress GetTemporaryZInfo();
	void SetTemporaryZInfo(const TempZAddress& address_info);
	/// Invalidates a temporary Z, a partial copy only created from the current DS for the current draw when Z is not offset but RT is.
	void InvalidateTemporaryZ();

	/// Injects a texture into the hash cache, by using GSTexture::Swap(), transitively applying to all sources. Ownership of tex is transferred.
	void InjectHashCacheTexture(const HashCacheKey& key, GSTexture* tex, const std::pair<u8, u8>& alpha_minmax);
};

extern std::unique_ptr<GSTextureCache> g_texture_cache;
