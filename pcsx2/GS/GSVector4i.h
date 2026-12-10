// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include <span>

class alignas(16) GSVector4i
{
	static const GSVector4i m_xff[17];
	static const GSVector4i m_x0f[17];

	struct cxpr_init_tag
	{
	};
	static constexpr cxpr_init_tag cxpr_init{};

	constexpr GSVector4i(cxpr_init_tag, int x, int y, int z, int w)
		: I32{x, y, z, w}
	{
	}

	constexpr GSVector4i(cxpr_init_tag, short s0, short s1, short s2, short s3, short s4, short s5, short s6, short s7)
		: I16{s0, s1, s2, s3, s4, s5, s6, s7}
	{
	}

	constexpr GSVector4i(cxpr_init_tag, char b0, char b1, char b2, char b3, char b4, char b5, char b6, char b7, char b8, char b9, char b10, char b11, char b12, char b13, char b14, char b15)
		: I8{b0, b1, b2, b3, b4, b5, b6, b7, b8, b9, b10, b11, b12, b13, b14, b15}
	{
	}

public:
	union
	{
		struct
		{
			int x, y, z, w;
		};
		struct
		{
			int r, g, b, a;
		};
		struct
		{
			int left, top, right, bottom;
		};
		int v[4];
		float F32[4];
		s8 I8[16];
		s16 I16[8];
		s32 I32[4];
		s64 I64[2];
		u8 U8[16];
		u16 U16[8];
		u32 U32[4];
		u64 U64[2];
		__m128i m;
	};

	GSVector4i() = default;

	constexpr static GSVector4i cxpr(int x, int y, int z, int w)
	{
		return GSVector4i(cxpr_init, x, y, z, w);
	}

	constexpr static GSVector4i cxpr(int x)
	{
		return GSVector4i(cxpr_init, x, x, x, x);
	}

	constexpr static GSVector4i cxpr16(short s0, short s1, short s2, short s3, short s4, short s5, short s6, short s7)
	{
		return GSVector4i(cxpr_init, s0, s1, s2, s3, s4, s5, s6, s7);
	}

	constexpr static GSVector4i cxpr8(char b0, char b1, char b2, char b3, char b4, char b5, char b6, char b7, char b8, char b9, char b10, char b11, char b12, char b13, char b14, char b15)
	{
		return GSVector4i(cxpr_init, b0, b1, b2, b3, b4, b5, b6, b7, b8, b9, b10, b11, b12, b13, b14, b15);
	}

	PCSX2_FORCE_INLINE GSVector4i(int x, int y, int z, int w)
	{
		m = _mm_set_epi32(w, z, y, x);
	}

	PCSX2_FORCE_INLINE GSVector4i(int x, int y)
	{
		*this = load(x).upl32(load(y));
	}

	PCSX2_FORCE_INLINE GSVector4i(short s0, short s1, short s2, short s3, short s4, short s5, short s6, short s7)
	{
		m = _mm_set_epi16(s7, s6, s5, s4, s3, s2, s1, s0);
	}

	constexpr GSVector4i(char b0, char b1, char b2, char b3, char b4, char b5, char b6, char b7, char b8, char b9, char b10, char b11, char b12, char b13, char b14, char b15)
		: I8{b0, b1, b2, b3, b4, b5, b6, b7, b8, b9, b10, b11, b12, b13, b14, b15}
	{
	}

	PCSX2_FORCE_INLINE explicit GSVector4i(const GSVector2i& v)
	{
		m = _mm_loadl_epi64((__m128i*)&v);
	}

	// MSVC has bad codegen for the constexpr version when applied to non-constexpr things (https://godbolt.org/z/h8qbn7), so leave the non-constexpr version default
	PCSX2_FORCE_INLINE explicit GSVector4i(int i)
	{
		*this = i;
	}

	PCSX2_FORCE_INLINE constexpr explicit GSVector4i(__m128i m)
		: m(m)
	{
	}

	PCSX2_FORCE_INLINE explicit GSVector4i(const GSVector4& v, bool truncate = true);

	PCSX2_FORCE_INLINE static GSVector4i cast(const GSVector4& v);

#if _M_SSE >= 0x500

	PCSX2_FORCE_INLINE static GSVector4i cast(const GSVector8& v);

#endif

#if _M_SSE >= 0x501

	PCSX2_FORCE_INLINE static GSVector4i cast(const GSVector8i& v);

#endif

	PCSX2_FORCE_INLINE void operator=(int i)
	{
#if _M_SSE >= 0x501

		m = _mm_broadcastd_epi32(_mm_cvtsi32_si128(i));

#else

		m = _mm_set1_epi32(i);

#endif
	}

	PCSX2_FORCE_INLINE void operator=(__m128i m)
	{
		this->m = m;
	}

	PCSX2_FORCE_INLINE operator __m128i() const
	{
		return m;
	}

	// rect

	PCSX2_FORCE_INLINE int width() const
	{
		return right - left;
	}

	PCSX2_FORCE_INLINE int height() const
	{
		return bottom - top;
	}

	PCSX2_FORCE_INLINE GSVector4i rsize() const
	{
		return *this - xyxy(); // same as GSVector4i(0, 0, width(), height());
	}

	PCSX2_FORCE_INLINE unsigned int rarea() const
	{
		return width() * height();
	}

	PCSX2_FORCE_INLINE bool rempty() const
	{
		return (*this < zwzw()).mask() != 0x00ff;
	}

	PCSX2_FORCE_INLINE GSVector4i runion(const GSVector4i& a) const
	{
		return min_i32(a).upl64(max_i32(a).srl<8>());
	}

	PCSX2_FORCE_INLINE GSVector4i rintersect(const GSVector4i& a) const
	{
		return sat_i32(a);
	}

	PCSX2_FORCE_INLINE bool rintersects(const GSVector4i& v) const
	{
		return !rintersect(v).rempty();
	}

	PCSX2_FORCE_INLINE bool rcontains(const GSVector4i& v) const
	{
		return rintersect(v).eq(v);
	}

	template <Align_Mode mode>
	GSVector4i _ralign_helper(const GSVector4i& mask) const
	{
		GSVector4i v;

		switch (mode)
		{
			case Align_Inside:
				v = *this + mask;
				break;
			case Align_Outside:
				v = *this + mask.zwxy();
				break;
			case Align_NegInf:
				v = *this;
				break;
			case Align_PosInf:
				v = *this + mask.xyxy();
				break;
			default:
				pxAssert(0);
				break;
		}

		return v.andnot(mask.xyxy());
	}

	/// Align the rect using mask values that already have one subtracted (1 << n - 1 aligns to 1 << n)
	template <Align_Mode mode>
	GSVector4i ralign_presub(const GSVector2i& a) const
	{
		return _ralign_helper<mode>(GSVector4i(a));
	}

	template <Align_Mode mode>
	GSVector4i ralign(const GSVector2i& a) const
	{
		// a must be 1 << n

		return _ralign_helper<mode>(GSVector4i(a) - GSVector4i(1, 1));
	}

	GSVector4i fit(int arx, int ary) const;

	GSVector4i fit(int preset) const;

	//

	PCSX2_FORCE_INLINE u32 rgba32() const
	{
		GSVector4i v = *this;

		v = v.ps32(v);
		v = v.pu16(v);

		return (u32)store(v);
	}

	PCSX2_FORCE_INLINE GSVector4i sat_i8(const GSVector4i& a, const GSVector4i& b) const
	{
		return max_i8(a).min_i8(b);
	}

	PCSX2_FORCE_INLINE GSVector4i sat_i8(const GSVector4i& a) const
	{
		return max_i8(a.xyxy()).min_i8(a.zwzw());
	}

	PCSX2_FORCE_INLINE GSVector4i sat_i16(const GSVector4i& a, const GSVector4i& b) const
	{
		return max_i16(a).min_i16(b);
	}

	PCSX2_FORCE_INLINE GSVector4i sat_i16(const GSVector4i& a) const
	{
		return max_i16(a.xyxy()).min_i16(a.zwzw());
	}

	PCSX2_FORCE_INLINE GSVector4i sat_i32(const GSVector4i& a, const GSVector4i& b) const
	{
		return max_i32(a).min_i32(b);
	}

	PCSX2_FORCE_INLINE GSVector4i sat_i32(const GSVector4i& a) const
	{
		return max_i32(a.xyxy()).min_i32(a.zwzw());
	}

	PCSX2_FORCE_INLINE GSVector4i sat_u8(const GSVector4i& a, const GSVector4i& b) const
	{
		return max_u8(a).min_u8(b);
	}

	PCSX2_FORCE_INLINE GSVector4i sat_u8(const GSVector4i& a) const
	{
		return max_u8(a.xyxy()).min_u8(a.zwzw());
	}

	PCSX2_FORCE_INLINE GSVector4i sat_u16(const GSVector4i& a, const GSVector4i& b) const
	{
		return max_u16(a).min_u16(b);
	}

	PCSX2_FORCE_INLINE GSVector4i sat_u16(const GSVector4i& a) const
	{
		return max_u16(a.xyxy()).min_u16(a.zwzw());
	}

	PCSX2_FORCE_INLINE GSVector4i sat_u32(const GSVector4i& a, const GSVector4i& b) const
	{
		return max_u32(a).min_u32(b);
	}

	PCSX2_FORCE_INLINE GSVector4i sat_u32(const GSVector4i& a) const
	{
		return max_u32(a.xyxy()).min_u32(a.zwzw());
	}

	PCSX2_FORCE_INLINE GSVector4i min_i8(const GSVector4i& a) const
	{
		return GSVector4i(_mm_min_epi8(m, a));
	}

	PCSX2_FORCE_INLINE GSVector4i max_i8(const GSVector4i& a) const
	{
		return GSVector4i(_mm_max_epi8(m, a));
	}

	PCSX2_FORCE_INLINE GSVector4i min_i16(const GSVector4i& a) const
	{
		return GSVector4i(_mm_min_epi16(m, a));
	}

	PCSX2_FORCE_INLINE GSVector4i max_i16(const GSVector4i& a) const
	{
		return GSVector4i(_mm_max_epi16(m, a));
	}

	PCSX2_FORCE_INLINE GSVector4i min_i32(const GSVector4i& a) const
	{
		return GSVector4i(_mm_min_epi32(m, a));
	}

	PCSX2_FORCE_INLINE GSVector4i max_i32(const GSVector4i& a) const
	{
		return GSVector4i(_mm_max_epi32(m, a));
	}

	PCSX2_FORCE_INLINE GSVector4i min_u8(const GSVector4i& a) const
	{
		return GSVector4i(_mm_min_epu8(m, a));
	}

	PCSX2_FORCE_INLINE GSVector4i max_u8(const GSVector4i& a) const
	{
		return GSVector4i(_mm_max_epu8(m, a));
	}

	PCSX2_FORCE_INLINE GSVector4i min_u16(const GSVector4i& a) const
	{
		return GSVector4i(_mm_min_epu16(m, a));
	}

	PCSX2_FORCE_INLINE GSVector4i max_u16(const GSVector4i& a) const
	{
		return GSVector4i(_mm_max_epu16(m, a));
	}

	PCSX2_FORCE_INLINE GSVector4i min_u32(const GSVector4i& a) const
	{
		return GSVector4i(_mm_min_epu32(m, a));
	}

	PCSX2_FORCE_INLINE GSVector4i max_u32(const GSVector4i& a) const
	{
		return GSVector4i(_mm_max_epu32(m, a));
	}

	PCSX2_FORCE_INLINE u32 minv_s32() const
	{
		const __m128i vmin = _mm_min_epi32(m, _mm_shuffle_epi32(m, _MM_SHUFFLE(3, 2, 3, 2)));
		return std::min<s32>(_mm_extract_epi32(vmin, 0), _mm_extract_epi32(vmin, 1));
	}

	PCSX2_FORCE_INLINE u32 minv_u32() const
	{
		const __m128i vmin = _mm_min_epu32(m, _mm_shuffle_epi32(m, _MM_SHUFFLE(3, 2, 3, 2)));
		return std::min<u32>(_mm_extract_epi32(vmin, 0), _mm_extract_epi32(vmin, 1));
	}

	PCSX2_FORCE_INLINE u32 maxv_s32() const
	{
		const __m128i vmax = _mm_max_epi32(m, _mm_shuffle_epi32(m, _MM_SHUFFLE(3, 2, 3, 2)));
		return std::max<s32>(_mm_extract_epi32(vmax, 0), _mm_extract_epi32(vmax, 1));
	}

	PCSX2_FORCE_INLINE u32 maxv_u32() const
	{
		const __m128i vmax = _mm_max_epu32(m, _mm_shuffle_epi32(m, _MM_SHUFFLE(3, 2, 3, 2)));
		return std::max<u32>(_mm_extract_epi32(vmax, 0), _mm_extract_epi32(vmax, 1));
	}

	PCSX2_FORCE_INLINE static int min_i16(int a, int b)
	{
		return store(load(a).min_i16(load(b)));
	}

	PCSX2_FORCE_INLINE GSVector4i clamp8() const
	{
		return pu16().upl8();
	}

	PCSX2_FORCE_INLINE GSVector4i blend8(const GSVector4i& a, const GSVector4i& mask) const
	{
		return GSVector4i(_mm_blendv_epi8(m, a, mask));
	}

	template <int mask>
	PCSX2_FORCE_INLINE GSVector4i blend16(const GSVector4i& a) const
	{
		return GSVector4i(_mm_blend_epi16(m, a, mask));
	}

	template <int mask>
	PCSX2_FORCE_INLINE GSVector4i blend32(const GSVector4i& v) const
	{
#if _M_SSE >= 0x501
		return GSVector4i(_mm_blend_epi32(m, v.m, mask));
#else
		constexpr unsigned int bit3 = ((static_cast<unsigned int>(mask) & 8u) * 3u) << 3u;
		constexpr unsigned int bit2 = ((static_cast<unsigned int>(mask) & 4u) * 3u) << 2u;
		constexpr unsigned int bit1 = ((static_cast<unsigned int>(mask) & 2u) * 3u) << 1u;
		constexpr unsigned int bit0 = (static_cast<unsigned int>(mask) & 1u) * 3u;
		return blend16<bit3 | bit2 | bit1 | bit0>(v);
#endif
	}

	/// Equivalent to blend with the given mask broadcasted across the vector
	/// May be faster than blend in some cases
	template <u32 mask>
	PCSX2_FORCE_INLINE GSVector4i smartblend(const GSVector4i& a) const
	{
		if (mask == 0)
		{
			return *this;
		}
		if (mask == 0xffffffff)
		{
			return a;
		}

		if (mask == 0x0000ffff)
		{
			return blend16<0x55>(a);
		}
		if (mask == 0xffff0000)
		{
			return blend16<0xaa>(a);
		}

		for (unsigned int i = 0; i < 32; i += 8)
		{
			const u8 byte = (mask >> i) & 0xffu;
			if (byte != 0xff && byte != 0)
			{
				return blend(a, GSVector4i(mask));
			}
		}

		return blend8(a, GSVector4i(mask));
	}

	PCSX2_FORCE_INLINE GSVector4i blend(const GSVector4i& a, const GSVector4i& mask) const
	{
		return GSVector4i(_mm_or_si128(_mm_andnot_si128(mask, m), _mm_and_si128(mask, a)));
	}

	PCSX2_FORCE_INLINE GSVector4i mix16(const GSVector4i& a) const
	{
		return blend16<0xaa>(a);
	}

	PCSX2_FORCE_INLINE GSVector4i shuffle8(const GSVector4i& mask) const
	{
		return GSVector4i(_mm_shuffle_epi8(m, mask));
	}

	PCSX2_FORCE_INLINE GSVector4i ps16(const GSVector4i& a) const
	{
		return GSVector4i(_mm_packs_epi16(m, a));
	}

	PCSX2_FORCE_INLINE GSVector4i ps16() const
	{
		return GSVector4i(_mm_packs_epi16(m, m));
	}

	PCSX2_FORCE_INLINE GSVector4i pu16(const GSVector4i& a) const
	{
		return GSVector4i(_mm_packus_epi16(m, a));
	}

	PCSX2_FORCE_INLINE GSVector4i pu16() const
	{
		return GSVector4i(_mm_packus_epi16(m, m));
	}

	PCSX2_FORCE_INLINE GSVector4i ps32(const GSVector4i& a) const
	{
		return GSVector4i(_mm_packs_epi32(m, a));
	}

	PCSX2_FORCE_INLINE GSVector4i ps32() const
	{
		return GSVector4i(_mm_packs_epi32(m, m));
	}

	PCSX2_FORCE_INLINE GSVector4i pu32(const GSVector4i& a) const
	{
		return GSVector4i(_mm_packus_epi32(m, a));
	}

	PCSX2_FORCE_INLINE GSVector4i pu32() const
	{
		return GSVector4i(_mm_packus_epi32(m, m));
	}

	PCSX2_FORCE_INLINE GSVector4i pkl32(const GSVector4i& a) const
	{
		return GSVector4i(_mm_castps_si128(_mm_shuffle_ps(_mm_castsi128_ps(m), _mm_castsi128_ps(a.m), _MM_SHUFFLE(2, 0, 2, 0))));
	}

	PCSX2_FORCE_INLINE GSVector4i pku32(const GSVector4i& a) const
	{
		return GSVector4i(_mm_castps_si128(_mm_shuffle_ps(_mm_castsi128_ps(m), _mm_castsi128_ps(a.m), _MM_SHUFFLE(3, 1, 3, 1))));
	}

	PCSX2_FORCE_INLINE GSVector4i upl8(const GSVector4i& a) const
	{
		return GSVector4i(_mm_unpacklo_epi8(m, a));
	}

	PCSX2_FORCE_INLINE GSVector4i uph8(const GSVector4i& a) const
	{
		return GSVector4i(_mm_unpackhi_epi8(m, a));
	}

	PCSX2_FORCE_INLINE GSVector4i upl16(const GSVector4i& a) const
	{
		return GSVector4i(_mm_unpacklo_epi16(m, a));
	}

	PCSX2_FORCE_INLINE GSVector4i uph16(const GSVector4i& a) const
	{
		return GSVector4i(_mm_unpackhi_epi16(m, a));
	}

	PCSX2_FORCE_INLINE GSVector4i upl32(const GSVector4i& a) const
	{
		return GSVector4i(_mm_unpacklo_epi32(m, a));
	}

	PCSX2_FORCE_INLINE GSVector4i uph32(const GSVector4i& a) const
	{
		return GSVector4i(_mm_unpackhi_epi32(m, a));
	}

	PCSX2_FORCE_INLINE GSVector4i upl64(const GSVector4i& a) const
	{
		return GSVector4i(_mm_unpacklo_epi64(m, a));
	}

	PCSX2_FORCE_INLINE GSVector4i uph64(const GSVector4i& a) const
	{
		return GSVector4i(_mm_unpackhi_epi64(m, a));
	}

	PCSX2_FORCE_INLINE GSVector4i upl8() const
	{
#if 0 // _M_SSE >= 0x401 // TODO: compiler bug

		return GSVector4i(_mm_cvtepu8_epi16(m));

#else

		return GSVector4i(_mm_unpacklo_epi8(m, _mm_setzero_si128()));

#endif
	}

	PCSX2_FORCE_INLINE GSVector4i uph8() const
	{
		return GSVector4i(_mm_unpackhi_epi8(m, _mm_setzero_si128()));
	}

	PCSX2_FORCE_INLINE GSVector4i upl16() const
	{
#if 0 //_M_SSE >= 0x401 // TODO: compiler bug

		return GSVector4i(_mm_cvtepu16_epi32(m));

#else

		return GSVector4i(_mm_unpacklo_epi16(m, _mm_setzero_si128()));

#endif
	}

	PCSX2_FORCE_INLINE GSVector4i uph16() const
	{
		return GSVector4i(_mm_unpackhi_epi16(m, _mm_setzero_si128()));
	}

	PCSX2_FORCE_INLINE GSVector4i upl32() const
	{
#if 0 //_M_SSE >= 0x401 // TODO: compiler bug

		return GSVector4i(_mm_cvtepu32_epi64(m));

#else

		return GSVector4i(_mm_unpacklo_epi32(m, _mm_setzero_si128()));

#endif
	}

	PCSX2_FORCE_INLINE GSVector4i uph32() const
	{
		return GSVector4i(_mm_unpackhi_epi32(m, _mm_setzero_si128()));
	}

	PCSX2_FORCE_INLINE GSVector4i upl64() const
	{
		return GSVector4i(_mm_unpacklo_epi64(m, _mm_setzero_si128()));
	}

	PCSX2_FORCE_INLINE GSVector4i uph64() const
	{
		return GSVector4i(_mm_unpackhi_epi64(m, _mm_setzero_si128()));
	}

	// WARNING!!!
	//
	// MSVC (2008, 2010 ctp) believes that there is a "mem, reg" form of the pmovz/sx* instructions,
	// turning these intrinsics into a minefield, don't spill regs when using them...

	PCSX2_FORCE_INLINE GSVector4i i8to16() const
	{
		return GSVector4i(_mm_cvtepi8_epi16(m));
	}

	PCSX2_FORCE_INLINE GSVector4i u8to16() const
	{
		return GSVector4i(_mm_cvtepu8_epi16(m));
	}

	PCSX2_FORCE_INLINE GSVector4i i8to32() const
	{
		return GSVector4i(_mm_cvtepi8_epi32(m));
	}

	PCSX2_FORCE_INLINE GSVector4i u8to32() const
	{
		return GSVector4i(_mm_cvtepu8_epi32(m));
	}

	PCSX2_FORCE_INLINE GSVector4i i8to64() const
	{
		return GSVector4i(_mm_cvtepi8_epi64(m));
	}

	PCSX2_FORCE_INLINE GSVector4i u8to64() const
	{
		return GSVector4i(_mm_cvtepu16_epi64(m));
	}

	PCSX2_FORCE_INLINE GSVector4i i16to32() const
	{
		return GSVector4i(_mm_cvtepi16_epi32(m));
	}

	PCSX2_FORCE_INLINE GSVector4i u16to32() const
	{
		return GSVector4i(_mm_cvtepu16_epi32(m));
	}

	PCSX2_FORCE_INLINE GSVector4i i16to64() const
	{
		return GSVector4i(_mm_cvtepi16_epi64(m));
	}

	PCSX2_FORCE_INLINE GSVector4i u16to64() const
	{
		return GSVector4i(_mm_cvtepu16_epi64(m));
	}

	PCSX2_FORCE_INLINE GSVector4i i32to64() const
	{
		return GSVector4i(_mm_cvtepi32_epi64(m));
	}

	PCSX2_FORCE_INLINE GSVector4i u32to64() const
	{
		return GSVector4i(_mm_cvtepu32_epi64(m));
	}

	template <int i>
	PCSX2_FORCE_INLINE GSVector4i srl() const
	{
		return GSVector4i(_mm_srli_si128(m, i));
	}

	template <int i>
	PCSX2_FORCE_INLINE GSVector4i srl(const GSVector4i& v)
	{
		return GSVector4i(_mm_alignr_epi8(v.m, m, i));
	}

	template <int i>
	PCSX2_FORCE_INLINE GSVector4i sll() const
	{
		return GSVector4i(_mm_slli_si128(m, i));
	}

	template <s32 i>
	PCSX2_FORCE_INLINE GSVector4i sll16() const
	{
		return GSVector4i(_mm_slli_epi16(m, i));
	}

	PCSX2_FORCE_INLINE GSVector4i sll16(s32 i) const
	{
		return GSVector4i(_mm_sll_epi16(m, _mm_cvtsi32_si128(i)));
	}

#if _M_SSE >= 0x501
	PCSX2_FORCE_INLINE GSVector4i sllv16(const GSVector4i& v) const { return GSVector4i(_mm_sllv_epi16(m, v.m)); }
#endif

	template <s32 i>
	PCSX2_FORCE_INLINE GSVector4i srl16() const
	{
		return GSVector4i(_mm_srli_epi16(m, i));
	}

	PCSX2_FORCE_INLINE GSVector4i srl16(s32 i) const
	{
		return GSVector4i(_mm_srl_epi16(m, _mm_cvtsi32_si128(i)));
	}

#if _M_SSE >= 0x501
	PCSX2_FORCE_INLINE GSVector4i srlv16(const GSVector4i& v) const
	{
		return GSVector4i(_mm_srlv_epi16(m, v.m));
	}
#endif

	template <s32 i>
	PCSX2_FORCE_INLINE GSVector4i sra16() const
	{
		return GSVector4i(_mm_srai_epi16(m, i));
	}

	PCSX2_FORCE_INLINE GSVector4i sra16(s32 i) const
	{
		return GSVector4i(_mm_sra_epi16(m, _mm_cvtsi32_si128(i)));
	}

#if _M_SSE >= 0x501
	PCSX2_FORCE_INLINE GSVector4i srav16(const GSVector4i& v) const
	{
		return GSVector4i(_mm_srav_epi16(m, v.m));
	}
#endif

	template <s32 i>
	PCSX2_FORCE_INLINE GSVector4i sll32() const
	{
		return GSVector4i(_mm_slli_epi32(m, i));
	}

	PCSX2_FORCE_INLINE GSVector4i sll32(s32 i) const
	{
		return GSVector4i(_mm_sll_epi32(m, _mm_cvtsi32_si128(i)));
	}

#if _M_SSE >= 0x501
	PCSX2_FORCE_INLINE GSVector4i sllv32(const GSVector4i& v) const
	{
		return GSVector4i(_mm_sllv_epi32(m, v.m));
	}
#endif

	template <s32 i>
	PCSX2_FORCE_INLINE GSVector4i srl32() const
	{
		return GSVector4i(_mm_srli_epi32(m, i));
	}

	PCSX2_FORCE_INLINE GSVector4i srl32(s32 i) const
	{
		return GSVector4i(_mm_srl_epi32(m, _mm_cvtsi32_si128(i)));
	}

#if _M_SSE >= 0x501
	PCSX2_FORCE_INLINE GSVector4i srlv32(const GSVector4i& v) const
	{
		return GSVector4i(_mm_srlv_epi32(m, v.m));
	}
#endif

	template <s32 i>
	PCSX2_FORCE_INLINE GSVector4i sra32() const
	{
		return GSVector4i(_mm_srai_epi32(m, i));
	}

	PCSX2_FORCE_INLINE GSVector4i sra32(s32 i) const
	{
		return GSVector4i(_mm_sra_epi32(m, _mm_cvtsi32_si128(i)));
	}

#if _M_SSE >= 0x501
	PCSX2_FORCE_INLINE GSVector4i srav32(const GSVector4i& v) const
	{
		return GSVector4i(_mm_srav_epi32(m, v.m));
	}
#endif

	template <s64 i>
	PCSX2_FORCE_INLINE GSVector4i sll64() const
	{
		return GSVector4i(_mm_slli_epi64(m, i));
	}

	PCSX2_FORCE_INLINE GSVector4i sll64(s32 i) const
	{
		return GSVector4i(_mm_sll_epi64(m, _mm_cvtsi32_si128(i)));
	}

#if _M_SSE >= 0x501
	PCSX2_FORCE_INLINE GSVector4i sllv64(const GSVector4i& v) const
	{
		return GSVector4i(_mm_sllv_epi64(m, v.m));
	}
#endif

	template <s64 i>
	PCSX2_FORCE_INLINE GSVector4i srl64() const
	{
		return GSVector4i(_mm_srli_epi64(m, i));
	}

	PCSX2_FORCE_INLINE GSVector4i srl64(s32 i) const
	{
		return GSVector4i(_mm_srl_epi64(m, _mm_cvtsi32_si128(i)));
	}

#if _M_SSE >= 0x501
	PCSX2_FORCE_INLINE GSVector4i srlv64(const GSVector4i& v) const
	{
		return GSVector4i(_mm_srlv_epi64(m, v.m));
	}
#endif

	PCSX2_FORCE_INLINE GSVector4i sra64(s32 i) const
	{
		return GSVector4i(_mm_sra_epi64(m, _mm_cvtsi32_si128(i)));
	}

#if _M_SSE >= 0x501
	PCSX2_FORCE_INLINE GSVector4i srav64(const GSVector4i& v) const
	{
		return GSVector4i(_mm_srav_epi64(m, v.m));
	}
#endif

	template <int i>
	PCSX2_FORCE_INLINE GSVector4i srl64() const
	{
		return GSVector4i(_mm_srli_epi64(m, i));
	}

	PCSX2_FORCE_INLINE GSVector4i abs32() const
	{
		return GSVector4i(_mm_abs_epi32(m));
	}

	PCSX2_FORCE_INLINE GSVector4i add8(const GSVector4i& v) const
	{
		return GSVector4i(_mm_add_epi8(m, v.m));
	}

	PCSX2_FORCE_INLINE GSVector4i add16(const GSVector4i& v) const
	{
		return GSVector4i(_mm_add_epi16(m, v.m));
	}

	PCSX2_FORCE_INLINE GSVector4i add32(const GSVector4i& v) const
	{
		return GSVector4i(_mm_add_epi32(m, v.m));
	}

	PCSX2_FORCE_INLINE GSVector4i hadd32(const GSVector4i& v) const
	{
		return GSVector4i(_mm_hadd_epi32(m, v.m));
	}

	PCSX2_FORCE_INLINE GSVector4i adds8(const GSVector4i& v) const
	{
		return GSVector4i(_mm_adds_epi8(m, v.m));
	}

	PCSX2_FORCE_INLINE GSVector4i adds16(const GSVector4i& v) const
	{
		return GSVector4i(_mm_adds_epi16(m, v.m));
	}

	PCSX2_FORCE_INLINE GSVector4i hadds16(const GSVector4i& v) const
	{
		return GSVector4i(_mm_hadds_epi16(m, v.m));
	}

	PCSX2_FORCE_INLINE GSVector4i addus8(const GSVector4i& v) const
	{
		return GSVector4i(_mm_adds_epu8(m, v.m));
	}

	PCSX2_FORCE_INLINE GSVector4i addus16(const GSVector4i& v) const
	{
		return GSVector4i(_mm_adds_epu16(m, v.m));
	}

	PCSX2_FORCE_INLINE GSVector4i sub8(const GSVector4i& v) const
	{
		return GSVector4i(_mm_sub_epi8(m, v.m));
	}

	PCSX2_FORCE_INLINE GSVector4i sub16(const GSVector4i& v) const
	{
		return GSVector4i(_mm_sub_epi16(m, v.m));
	}

	PCSX2_FORCE_INLINE GSVector4i sub32(const GSVector4i& v) const
	{
		return GSVector4i(_mm_sub_epi32(m, v.m));
	}

	PCSX2_FORCE_INLINE GSVector4i hsub32(const GSVector4i& v) const
	{
		return GSVector4i(_mm_hsub_epi32(m, v.m));
	}

	PCSX2_FORCE_INLINE GSVector4i subs8(const GSVector4i& v) const
	{
		return GSVector4i(_mm_subs_epi8(m, v.m));
	}

	PCSX2_FORCE_INLINE GSVector4i subs16(const GSVector4i& v) const
	{
		return GSVector4i(_mm_subs_epi16(m, v.m));
	}

	PCSX2_FORCE_INLINE GSVector4i subus8(const GSVector4i& v) const
	{
		return GSVector4i(_mm_subs_epu8(m, v.m));
	}

	PCSX2_FORCE_INLINE GSVector4i subus16(const GSVector4i& v) const
	{
		return GSVector4i(_mm_subs_epu16(m, v.m));
	}

	PCSX2_FORCE_INLINE GSVector4i avg8(const GSVector4i& v) const
	{
		return GSVector4i(_mm_avg_epu8(m, v.m));
	}

	PCSX2_FORCE_INLINE GSVector4i avg16(const GSVector4i& v) const
	{
		return GSVector4i(_mm_avg_epu16(m, v.m));
	}

	PCSX2_FORCE_INLINE GSVector4i mul16hs(const GSVector4i& v) const
	{
		return GSVector4i(_mm_mulhi_epi16(m, v.m));
	}

	PCSX2_FORCE_INLINE GSVector4i mul16hu(const GSVector4i& v) const
	{
		return GSVector4i(_mm_mulhi_epu16(m, v.m));
	}

	PCSX2_FORCE_INLINE GSVector4i mul16l(const GSVector4i& v) const
	{
		return GSVector4i(_mm_mullo_epi16(m, v.m));
	}

	PCSX2_FORCE_INLINE GSVector4i mul16hrs(const GSVector4i& v) const
	{
		return GSVector4i(_mm_mulhrs_epi16(m, v.m));
	}

	GSVector4i madd(const GSVector4i& v) const
	{
		return GSVector4i(_mm_madd_epi16(m, v.m));
	}

	template <int shift>
	PCSX2_FORCE_INLINE GSVector4i lerp16(const GSVector4i& a, const GSVector4i& f) const
	{
		// (a - this) * f << shift + this

		return add16(a.sub16(*this).modulate16<shift>(f));
	}

	template <int shift>
	PCSX2_FORCE_INLINE static GSVector4i lerp16(const GSVector4i& a, const GSVector4i& b, const GSVector4i& c)
	{
		// (a - b) * c << shift

		return a.sub16(b).modulate16<shift>(c);
	}

	template <int shift>
	PCSX2_FORCE_INLINE static GSVector4i lerp16(const GSVector4i& a, const GSVector4i& b, const GSVector4i& c, const GSVector4i& d)
	{
		// (a - b) * c << shift + d

		return d.add16(a.sub16(b).modulate16<shift>(c));
	}

	PCSX2_FORCE_INLINE GSVector4i lerp16_4(const GSVector4i& a, const GSVector4i& f) const
	{
		// (a - this) * f >> 4 + this (a, this: 8-bit, f: 4-bit)

		return add16(a.sub16(*this).mul16l(f).sra16<4>());
	}

	template <int shift>
	PCSX2_FORCE_INLINE GSVector4i modulate16(const GSVector4i& f) const
	{
		// a * f << shift

		return sll16<shift + 1>().mul16hs(f);
	}

	PCSX2_FORCE_INLINE bool eq(const GSVector4i& v) const
	{
		// pxor, ptest, je

		const GSVector4i t = *this ^ v;

		return _mm_testz_si128(t, t) != 0;
	}

	PCSX2_FORCE_INLINE GSVector4i eq8(const GSVector4i& v) const
	{
		return GSVector4i(_mm_cmpeq_epi8(m, v.m));
	}

	PCSX2_FORCE_INLINE GSVector4i eq16(const GSVector4i& v) const
	{
		return GSVector4i(_mm_cmpeq_epi16(m, v.m));
	}

	PCSX2_FORCE_INLINE GSVector4i eq32(const GSVector4i& v) const
	{
		return GSVector4i(_mm_cmpeq_epi32(m, v.m));
	}

	PCSX2_FORCE_INLINE GSVector4i eq64(const GSVector4i& v) const
	{
		return GSVector4i(_mm_cmpeq_epi64(m, v.m));
	}

	PCSX2_FORCE_INLINE GSVector4i neq8(const GSVector4i& v) const
	{
		return ~eq8(v);
	}

	PCSX2_FORCE_INLINE GSVector4i neq16(const GSVector4i& v) const
	{
		return ~eq16(v);
	}

	PCSX2_FORCE_INLINE GSVector4i neq32(const GSVector4i& v) const
	{
		return ~eq32(v);
	}

	PCSX2_FORCE_INLINE GSVector4i gt8(const GSVector4i& v) const
	{
		return GSVector4i(_mm_cmpgt_epi8(m, v.m));
	}

	PCSX2_FORCE_INLINE GSVector4i gt16(const GSVector4i& v) const
	{
		return GSVector4i(_mm_cmpgt_epi16(m, v.m));
	}

	PCSX2_FORCE_INLINE GSVector4i gt32(const GSVector4i& v) const
	{
		return GSVector4i(_mm_cmpgt_epi32(m, v.m));
	}

	PCSX2_FORCE_INLINE GSVector4i ge8(const GSVector4i& v) const
	{
		return ~GSVector4i(_mm_cmplt_epi8(m, v.m));
	}

	PCSX2_FORCE_INLINE GSVector4i ge16(const GSVector4i& v) const
	{
		return ~GSVector4i(_mm_cmplt_epi16(m, v.m));
	}

	PCSX2_FORCE_INLINE GSVector4i ge32(const GSVector4i& v) const
	{
		return ~GSVector4i(_mm_cmplt_epi32(m, v.m));
	}

	PCSX2_FORCE_INLINE GSVector4i lt8(const GSVector4i& v) const
	{
		return GSVector4i(_mm_cmplt_epi8(m, v.m));
	}

	PCSX2_FORCE_INLINE GSVector4i lt16(const GSVector4i& v) const
	{
		return GSVector4i(_mm_cmplt_epi16(m, v.m));
	}

	PCSX2_FORCE_INLINE GSVector4i lt32(const GSVector4i& v) const
	{
		return GSVector4i(_mm_cmplt_epi32(m, v.m));
	}

	PCSX2_FORCE_INLINE GSVector4i le8(const GSVector4i& v) const
	{
		return ~GSVector4i(_mm_cmpgt_epi8(m, v.m));
	}
	PCSX2_FORCE_INLINE GSVector4i le16(const GSVector4i& v) const
	{
		return ~GSVector4i(_mm_cmpgt_epi16(m, v.m));
	}
	PCSX2_FORCE_INLINE GSVector4i le32(const GSVector4i& v) const
	{
		return ~GSVector4i(_mm_cmpgt_epi32(m, v.m));
	}

	PCSX2_FORCE_INLINE GSVector4i andnot(const GSVector4i& v) const
	{
		return GSVector4i(_mm_andnot_si128(v.m, m));
	}

	PCSX2_FORCE_INLINE int mask() const
	{
		return _mm_movemask_epi8(m);
	}

	PCSX2_FORCE_INLINE bool alltrue() const
	{
		return mask() == 0xffff;
	}

	PCSX2_FORCE_INLINE bool allfalse() const
	{
		return _mm_testz_si128(m, m) != 0;
	}

	template <int i>
	PCSX2_FORCE_INLINE GSVector4i insert8(int a) const
	{
		return GSVector4i(_mm_insert_epi8(m, a, i));
	}

	template <int i>
	PCSX2_FORCE_INLINE int extract8() const
	{
		return _mm_extract_epi8(m, i);
	}

	template <int i>
	PCSX2_FORCE_INLINE GSVector4i insert16(int a) const
	{
		return GSVector4i(_mm_insert_epi16(m, a, i));
	}

	template <int i>
	PCSX2_FORCE_INLINE int extract16() const
	{
		return _mm_extract_epi16(m, i);
	}

	template <int i>
	PCSX2_FORCE_INLINE GSVector4i insert32(int a) const
	{
		return GSVector4i(_mm_insert_epi32(m, a, i));
	}

	template <int i>
	PCSX2_FORCE_INLINE int extract32() const
	{
		if (i == 0)
		{
			return GSVector4i::store(*this);
		}

		return _mm_extract_epi32(m, i);
	}

	template <int i>
	PCSX2_FORCE_INLINE GSVector4i insert64(s64 a) const
	{
		return GSVector4i(_mm_insert_epi64(m, a, i));
	}

	template <int i>
	PCSX2_FORCE_INLINE s64 extract64() const
	{
		if (i == 0)
		{
			return GSVector4i::storeq(*this);
		}

		return _mm_extract_epi64(m, i);
	}

	template <int src, class T>
	PCSX2_FORCE_INLINE GSVector4i gather8_4(const T* ptr) const
	{
		GSVector4i v;

		v = load((int)ptr[extract8<src + 0>() & 0xf]);
		v = v.insert8<1>((int)ptr[extract8<src + 0>() >> 4]);
		v = v.insert8<2>((int)ptr[extract8<src + 1>() & 0xf]);
		v = v.insert8<3>((int)ptr[extract8<src + 1>() >> 4]);
		v = v.insert8<4>((int)ptr[extract8<src + 2>() & 0xf]);
		v = v.insert8<5>((int)ptr[extract8<src + 2>() >> 4]);
		v = v.insert8<6>((int)ptr[extract8<src + 3>() & 0xf]);
		v = v.insert8<7>((int)ptr[extract8<src + 3>() >> 4]);
		v = v.insert8<8>((int)ptr[extract8<src + 4>() & 0xf]);
		v = v.insert8<9>((int)ptr[extract8<src + 4>() >> 4]);
		v = v.insert8<10>((int)ptr[extract8<src + 5>() & 0xf]);
		v = v.insert8<11>((int)ptr[extract8<src + 5>() >> 4]);
		v = v.insert8<12>((int)ptr[extract8<src + 6>() & 0xf]);
		v = v.insert8<13>((int)ptr[extract8<src + 6>() >> 4]);
		v = v.insert8<14>((int)ptr[extract8<src + 7>() & 0xf]);
		v = v.insert8<15>((int)ptr[extract8<src + 7>() >> 4]);

		return v;
	}

	template <class T>
	PCSX2_FORCE_INLINE GSVector4i gather8_8(const T* ptr) const
	{
		GSVector4i v;

		v = load((int)ptr[extract8<0>()]);
		v = v.insert8<1>((int)ptr[extract8<1>()]);
		v = v.insert8<2>((int)ptr[extract8<2>()]);
		v = v.insert8<3>((int)ptr[extract8<3>()]);
		v = v.insert8<4>((int)ptr[extract8<4>()]);
		v = v.insert8<5>((int)ptr[extract8<5>()]);
		v = v.insert8<6>((int)ptr[extract8<6>()]);
		v = v.insert8<7>((int)ptr[extract8<7>()]);
		v = v.insert8<8>((int)ptr[extract8<8>()]);
		v = v.insert8<9>((int)ptr[extract8<9>()]);
		v = v.insert8<10>((int)ptr[extract8<10>()]);
		v = v.insert8<11>((int)ptr[extract8<11>()]);
		v = v.insert8<12>((int)ptr[extract8<12>()]);
		v = v.insert8<13>((int)ptr[extract8<13>()]);
		v = v.insert8<14>((int)ptr[extract8<14>()]);
		v = v.insert8<15>((int)ptr[extract8<15>()]);

		return v;
	}

	template <int dst, class T>
	PCSX2_FORCE_INLINE GSVector4i gather8_16(const T* ptr, const GSVector4i& a) const
	{
		GSVector4i v = a;

		v = v.insert8<dst + 0>((int)ptr[extract16<0>()]);
		v = v.insert8<dst + 1>((int)ptr[extract16<1>()]);
		v = v.insert8<dst + 2>((int)ptr[extract16<2>()]);
		v = v.insert8<dst + 3>((int)ptr[extract16<3>()]);
		v = v.insert8<dst + 4>((int)ptr[extract16<4>()]);
		v = v.insert8<dst + 5>((int)ptr[extract16<5>()]);
		v = v.insert8<dst + 6>((int)ptr[extract16<6>()]);
		v = v.insert8<dst + 7>((int)ptr[extract16<7>()]);

		return v;
	}

	template <int dst, class T>
	PCSX2_FORCE_INLINE GSVector4i gather8_32(const T* ptr, const GSVector4i& a) const
	{
		GSVector4i v = a;

		v = v.insert8<dst + 0>((int)ptr[extract32<0>()]);
		v = v.insert8<dst + 1>((int)ptr[extract32<1>()]);
		v = v.insert8<dst + 2>((int)ptr[extract32<2>()]);
		v = v.insert8<dst + 3>((int)ptr[extract32<3>()]);

		return v;
	}

	template <int src, class T>
	PCSX2_FORCE_INLINE GSVector4i gather16_4(const T* ptr) const
	{
		GSVector4i v;

		v = load((int)ptr[extract8<src + 0>() & 0xf]);
		v = v.insert16<1>((int)ptr[extract8<src + 0>() >> 4]);
		v = v.insert16<2>((int)ptr[extract8<src + 1>() & 0xf]);
		v = v.insert16<3>((int)ptr[extract8<src + 1>() >> 4]);
		v = v.insert16<4>((int)ptr[extract8<src + 2>() & 0xf]);
		v = v.insert16<5>((int)ptr[extract8<src + 2>() >> 4]);
		v = v.insert16<6>((int)ptr[extract8<src + 3>() & 0xf]);
		v = v.insert16<7>((int)ptr[extract8<src + 3>() >> 4]);

		return v;
	}

	template <int src, class T>
	PCSX2_FORCE_INLINE GSVector4i gather16_8(const T* ptr) const
	{
		GSVector4i v;

		v = load((int)ptr[extract8<src + 0>()]);
		v = v.insert16<1>((int)ptr[extract8<src + 1>()]);
		v = v.insert16<2>((int)ptr[extract8<src + 2>()]);
		v = v.insert16<3>((int)ptr[extract8<src + 3>()]);
		v = v.insert16<4>((int)ptr[extract8<src + 4>()]);
		v = v.insert16<5>((int)ptr[extract8<src + 5>()]);
		v = v.insert16<6>((int)ptr[extract8<src + 6>()]);
		v = v.insert16<7>((int)ptr[extract8<src + 7>()]);

		return v;
	}

	template <class T>
	PCSX2_FORCE_INLINE GSVector4i gather16_16(const T* ptr) const
	{
		GSVector4i v;

		v = load((int)ptr[extract16<0>()]);
		v = v.insert16<1>((int)ptr[extract16<1>()]);
		v = v.insert16<2>((int)ptr[extract16<2>()]);
		v = v.insert16<3>((int)ptr[extract16<3>()]);
		v = v.insert16<4>((int)ptr[extract16<4>()]);
		v = v.insert16<5>((int)ptr[extract16<5>()]);
		v = v.insert16<6>((int)ptr[extract16<6>()]);
		v = v.insert16<7>((int)ptr[extract16<7>()]);

		return v;
	}

	template <class T1, class T2>
	PCSX2_FORCE_INLINE GSVector4i gather16_16(const T1* ptr1, const T2* ptr2) const
	{
		GSVector4i v;

		v = load((int)ptr2[ptr1[extract16<0>()]]);
		v = v.insert16<1>((int)ptr2[ptr1[extract16<1>()]]);
		v = v.insert16<2>((int)ptr2[ptr1[extract16<2>()]]);
		v = v.insert16<3>((int)ptr2[ptr1[extract16<3>()]]);
		v = v.insert16<4>((int)ptr2[ptr1[extract16<4>()]]);
		v = v.insert16<5>((int)ptr2[ptr1[extract16<5>()]]);
		v = v.insert16<6>((int)ptr2[ptr1[extract16<6>()]]);
		v = v.insert16<7>((int)ptr2[ptr1[extract16<7>()]]);

		return v;
	}

	template <int dst, class T>
	PCSX2_FORCE_INLINE GSVector4i gather16_32(const T* ptr, const GSVector4i& a) const
	{
		GSVector4i v = a;

		v = v.insert16<dst + 0>((int)ptr[extract32<0>()]);
		v = v.insert16<dst + 1>((int)ptr[extract32<1>()]);
		v = v.insert16<dst + 2>((int)ptr[extract32<2>()]);
		v = v.insert16<dst + 3>((int)ptr[extract32<3>()]);

		return v;
	}

	template <int src, class T>
	PCSX2_FORCE_INLINE GSVector4i gather32_4(const T* ptr) const
	{
		GSVector4i v;

		v = load((int)ptr[extract8<src + 0>() & 0xf]);
		v = v.insert32<1>((int)ptr[extract8<src + 0>() >> 4]);
		v = v.insert32<2>((int)ptr[extract8<src + 1>() & 0xf]);
		v = v.insert32<3>((int)ptr[extract8<src + 1>() >> 4]);
		return v;
	}

	template <int src, class T>
	PCSX2_FORCE_INLINE GSVector4i gather32_8(const T* ptr) const
	{
		GSVector4i v;

		v = load((int)ptr[extract8<src + 0>()]);
		v = v.insert32<1>((int)ptr[extract8<src + 1>()]);
		v = v.insert32<2>((int)ptr[extract8<src + 2>()]);
		v = v.insert32<3>((int)ptr[extract8<src + 3>()]);

		return v;
	}

	template <int src, class T>
	PCSX2_FORCE_INLINE GSVector4i gather32_16(const T* ptr) const
	{
		GSVector4i v;

		v = load((int)ptr[extract16<src + 0>()]);
		v = v.insert32<1>((int)ptr[extract16<src + 1>()]);
		v = v.insert32<2>((int)ptr[extract16<src + 2>()]);
		v = v.insert32<3>((int)ptr[extract16<src + 3>()]);

		return v;
	}

	template <class T>
	PCSX2_FORCE_INLINE GSVector4i gather32_32(const T* ptr) const
	{
		GSVector4i v;

		v = load((int)ptr[extract32<0>()]);
		v = v.insert32<1>((int)ptr[extract32<1>()]);
		v = v.insert32<2>((int)ptr[extract32<2>()]);
		v = v.insert32<3>((int)ptr[extract32<3>()]);

		return v;
	}

	template <class T1, class T2>
	PCSX2_FORCE_INLINE GSVector4i gather32_32(const T1* ptr1, const T2* ptr2) const
	{
		GSVector4i v;

		v = load((int)ptr2[ptr1[extract32<0>()]]);
		v = v.insert32<1>((int)ptr2[ptr1[extract32<1>()]]);
		v = v.insert32<2>((int)ptr2[ptr1[extract32<2>()]]);
		v = v.insert32<3>((int)ptr2[ptr1[extract32<3>()]]);

		return v;
	}

	template <int src, class T>
	PCSX2_FORCE_INLINE GSVector4i gather64_4(const T* ptr) const
	{
		GSVector4i v;

		v = loadq((s64)ptr[extract8<src + 0>() & 0xf]);
		v = v.insert64<1>((s64)ptr[extract8<src + 0>() >> 4]);

		return v;
	}

	template <int src, class T>
	PCSX2_FORCE_INLINE GSVector4i gather64_8(const T* ptr) const
	{
		GSVector4i v;

		v = loadq((s64)ptr[extract8<src + 0>()]);
		v = v.insert64<1>((s64)ptr[extract8<src + 1>()]);

		return v;
	}

	template <int src, class T>
	PCSX2_FORCE_INLINE GSVector4i gather64_16(const T* ptr) const
	{
		GSVector4i v;

		v = loadq((s64)ptr[extract16<src + 0>()]);
		v = v.insert64<1>((s64)ptr[extract16<src + 1>()]);

		return v;
	}

	template <int src, class T>
	PCSX2_FORCE_INLINE GSVector4i gather64_32(const T* ptr) const
	{
		GSVector4i v;

		v = loadq((s64)ptr[extract32<src + 0>()]);
		v = v.insert64<1>((s64)ptr[extract32<src + 1>()]);

		return v;
	}

	template <class T>
	PCSX2_FORCE_INLINE GSVector4i gather64_64(const T* ptr) const
	{
		GSVector4i v;

		v = loadq((s64)ptr[extract64<0>()]);
		v = v.insert64<1>((s64)ptr[extract64<1>()]);

		return v;
	}

	template <class T>
	PCSX2_FORCE_INLINE void gather8_4(const T* RESTRICT ptr, GSVector4i* RESTRICT dst) const
	{
		dst[0] = gather8_4<0>(ptr);
		dst[1] = gather8_4<8>(ptr);
	}

	PCSX2_FORCE_INLINE void gather8_8(const u8* RESTRICT ptr, GSVector4i* RESTRICT dst) const
	{
		dst[0] = gather8_8<>(ptr);
	}

	template <class T>
	PCSX2_FORCE_INLINE void gather16_4(const T* RESTRICT ptr, GSVector4i* RESTRICT dst) const
	{
		dst[0] = gather16_4<0>(ptr);
		dst[1] = gather16_4<4>(ptr);
		dst[2] = gather16_4<8>(ptr);
		dst[3] = gather16_4<12>(ptr);
	}

	template <class T>
	PCSX2_FORCE_INLINE void gather16_8(const T* RESTRICT ptr, GSVector4i* RESTRICT dst) const
	{
		dst[0] = gather16_8<0>(ptr);
		dst[1] = gather16_8<8>(ptr);
	}

	template <class T>
	PCSX2_FORCE_INLINE void gather16_16(const T* RESTRICT ptr, GSVector4i* RESTRICT dst) const
	{
		dst[0] = gather16_16<>(ptr);
	}

	template <class T>
	PCSX2_FORCE_INLINE void gather32_4(const T* RESTRICT ptr, GSVector4i* RESTRICT dst) const
	{
		dst[0] = gather32_4<0>(ptr);
		dst[1] = gather32_4<2>(ptr);
		dst[2] = gather32_4<4>(ptr);
		dst[3] = gather32_4<6>(ptr);
		dst[4] = gather32_4<8>(ptr);
		dst[5] = gather32_4<10>(ptr);
		dst[6] = gather32_4<12>(ptr);
		dst[7] = gather32_4<14>(ptr);
	}

	template <class T>
	PCSX2_FORCE_INLINE void gather32_8(const T* RESTRICT ptr, GSVector4i* RESTRICT dst) const
	{
		dst[0] = gather32_8<0>(ptr);
		dst[1] = gather32_8<4>(ptr);
		dst[2] = gather32_8<8>(ptr);
		dst[3] = gather32_8<12>(ptr);
	}

	template <class T>
	PCSX2_FORCE_INLINE void gather32_16(const T* RESTRICT ptr, GSVector4i* RESTRICT dst) const
	{
		dst[0] = gather32_16<0>(ptr);
		dst[1] = gather32_16<4>(ptr);
	}

	template <class T>
	PCSX2_FORCE_INLINE void gather32_32(const T* RESTRICT ptr, GSVector4i* RESTRICT dst) const
	{
		dst[0] = gather32_32<>(ptr);
	}

	template <class T>
	PCSX2_FORCE_INLINE void gather64_4(const T* RESTRICT ptr, GSVector4i* RESTRICT dst) const
	{
		dst[0] = gather64_4<0>(ptr);
		dst[1] = gather64_4<1>(ptr);
		dst[2] = gather64_4<2>(ptr);
		dst[3] = gather64_4<3>(ptr);
		dst[4] = gather64_4<4>(ptr);
		dst[5] = gather64_4<5>(ptr);
		dst[6] = gather64_4<6>(ptr);
		dst[7] = gather64_4<7>(ptr);
		dst[8] = gather64_4<8>(ptr);
		dst[9] = gather64_4<9>(ptr);
		dst[10] = gather64_4<10>(ptr);
		dst[11] = gather64_4<11>(ptr);
		dst[12] = gather64_4<12>(ptr);
		dst[13] = gather64_4<13>(ptr);
		dst[14] = gather64_4<14>(ptr);
		dst[15] = gather64_4<15>(ptr);
	}

	template <class T>
	PCSX2_FORCE_INLINE void gather64_8(const T* RESTRICT ptr, GSVector4i* RESTRICT dst) const
	{
		dst[0] = gather64_8<0>(ptr);
		dst[1] = gather64_8<2>(ptr);
		dst[2] = gather64_8<4>(ptr);
		dst[3] = gather64_8<6>(ptr);
		dst[4] = gather64_8<8>(ptr);
		dst[5] = gather64_8<10>(ptr);
		dst[6] = gather64_8<12>(ptr);
		dst[7] = gather64_8<14>(ptr);
	}

	template <class T>
	PCSX2_FORCE_INLINE void gather64_16(const T* RESTRICT ptr, GSVector4i* RESTRICT dst) const
	{
		dst[0] = gather64_16<0>(ptr);
		dst[1] = gather64_16<2>(ptr);
		dst[2] = gather64_16<4>(ptr);
		dst[3] = gather64_16<8>(ptr);
	}

	template <class T>
	PCSX2_FORCE_INLINE void gather64_32(const T* RESTRICT ptr, GSVector4i* RESTRICT dst) const
	{
		dst[0] = gather64_32<0>(ptr);
		dst[1] = gather64_32<2>(ptr);
	}

	template <class T>
	PCSX2_FORCE_INLINE void gather64_64(const T* RESTRICT ptr, GSVector4i* RESTRICT dst) const
	{
		dst[0] = gather64_64<>(ptr);
	}

	PCSX2_FORCE_INLINE static GSVector4i loadnt(const void* p)
	{
		return GSVector4i(_mm_stream_load_si128((__m128i*)p));
	}

	PCSX2_FORCE_INLINE static GSVector4i loadl(const void* p)
	{
		return GSVector4i(_mm_loadl_epi64((__m128i*)p));
	}

	PCSX2_FORCE_INLINE static GSVector4i loadh(const void* p)
	{
		return GSVector4i(_mm_castps_si128(_mm_loadh_pi(_mm_setzero_ps(), (__m64*)p)));
	}

	PCSX2_FORCE_INLINE static GSVector4i loadh(const void* p, const GSVector4i& v)
	{
		return GSVector4i(_mm_castps_si128(_mm_loadh_pi(_mm_castsi128_ps(v.m), (__m64*)p)));
	}

	PCSX2_FORCE_INLINE static GSVector4i loadh(const GSVector2i& v)
	{
		return loadh(&v);
	}

	PCSX2_FORCE_INLINE static GSVector4i loadl(const GSVector2i& v)
	{
		return loadl(&v);
	}

	PCSX2_FORCE_INLINE static GSVector4i load(const void* pl, const void* ph)
	{
		return loadh(ph, loadl(pl));
	}
	/*
	PCSX2_FORCE_INLINE static GSVector4i load(const void* pl, const void* ph)
	{
		__m128i lo = _mm_loadl_epi64((__m128i*)pl);
		__m128i hi = _mm_loadl_epi64((__m128i*)ph);

		return GSVector4i(_mm_unpacklo_epi64(lo, hi));
	}
*/
	template <bool aligned>
	PCSX2_FORCE_INLINE static GSVector4i load(const void* p)
	{
		return GSVector4i(aligned ? _mm_load_si128((__m128i*)p) : _mm_loadu_si128((__m128i*)p));
	}

	PCSX2_FORCE_INLINE static GSVector4i load(int i)
	{
		return GSVector4i(_mm_cvtsi32_si128(i));
	}

	PCSX2_FORCE_INLINE static GSVector4i loadq(s64 i)
	{
		return GSVector4i(_mm_cvtsi64_si128(i));
	}

	PCSX2_FORCE_INLINE static void storent(void* p, const GSVector4i& v)
	{
		_mm_stream_si128((__m128i*)p, v.m);
	}

	PCSX2_FORCE_INLINE static void storel(void* p, const GSVector4i& v)
	{
		_mm_storel_epi64((__m128i*)p, v.m);
	}

	PCSX2_FORCE_INLINE static void storeh(void* p, const GSVector4i& v)
	{
		_mm_storeh_pi((__m64*)p, _mm_castsi128_ps(v.m));
	}

	PCSX2_FORCE_INLINE static void store(void* pl, void* ph, const GSVector4i& v)
	{
		GSVector4i::storel(pl, v);
		GSVector4i::storeh(ph, v);
	}

	template <bool aligned>
	PCSX2_FORCE_INLINE static void store(void* p, const GSVector4i& v)
	{
		if (aligned)
		{
			_mm_store_si128((__m128i*)p, v.m);
		}
		else
		{
			_mm_storeu_si128((__m128i*)p, v.m);
		}
	}

	PCSX2_FORCE_INLINE static int store(const GSVector4i& v)
	{
		return _mm_cvtsi128_si32(v.m);
	}

	PCSX2_FORCE_INLINE static s64 storeq(const GSVector4i& v)
	{
		return _mm_cvtsi128_si64(v.m);
	}

	PCSX2_FORCE_INLINE static void storent(void* RESTRICT dst, std::span<const u8> source)
	{
		size_t size = source.size();
		const GSVector4i* s = reinterpret_cast<const GSVector4i*>(source.data());
		GSVector4i* d = static_cast<GSVector4i*>(dst);

		if (size == 0)
		{
			return;
		}

		size_t i = 0;
		const size_t j = size >> 6u;

		for (; i < j; i++, s += 4, d += 4)
		{
			storent(&d[0], s[0]);
			storent(&d[1], s[1]);
			storent(&d[2], s[2]);
			storent(&d[3], s[3]);
		}

		size &= 63u;

		if (size == 0)
		{
			return;
		}

		memcpy(d, s, size);
	}

	PCSX2_FORCE_INLINE static void transpose(GSVector4i& a, GSVector4i& b, GSVector4i& c, GSVector4i& d)
	{
		const __m128 tmp0 = _mm_shuffle_ps(_mm_castsi128_ps(a.m), _mm_castsi128_ps(b.m), 0x44);
		const __m128 tmp2 = _mm_shuffle_ps(_mm_castsi128_ps(a.m), _mm_castsi128_ps(b.m), 0xEE);
		const __m128 tmp1 = _mm_shuffle_ps(_mm_castsi128_ps(c.m), _mm_castsi128_ps(d.m), 0x44);
		const __m128 tmp3 = _mm_shuffle_ps(_mm_castsi128_ps(c.m), _mm_castsi128_ps(d.m), 0xEE);
		a = _mm_castps_si128(_mm_shuffle_ps(tmp0, tmp1, 0x88));
		b = _mm_castps_si128(_mm_shuffle_ps(tmp0, tmp1, 0xDD));
		c = _mm_castps_si128(_mm_shuffle_ps(tmp2, tmp3, 0x88));
		d = _mm_castps_si128(_mm_shuffle_ps(tmp2, tmp3, 0xDD));
	}

	PCSX2_FORCE_INLINE static void mix4(GSVector4i& a, GSVector4i& b)
	{
		const GSVector4i mask(_mm_set1_epi32(0x0f0f0f0f));

		const GSVector4i c = (b << 4).blend(a, mask);
		const GSVector4i d = b.blend(a >> 4, mask);
		a = c;
		b = d;
	}

	PCSX2_FORCE_INLINE static void sw4(GSVector4i& a, GSVector4i& b, GSVector4i& c, GSVector4i& d)
	{
		mix4(a, b);
		mix4(c, d);
		sw8(a, b, c, d);
	}

	PCSX2_FORCE_INLINE static void sw8(GSVector4i& row0, GSVector4i& row1, GSVector4i& row2, GSVector4i& row3)
	{
		const GSVector4i e = row0;
		const GSVector4i f = row2;

		row0 = e.upl8(row1);
		row2 = e.uph8(row1);
		row1 = f.upl8(row3);
		row3 = f.uph8(row3);
	}

	PCSX2_FORCE_INLINE static void sw16(GSVector4i& row0, GSVector4i& row1, GSVector4i& row2, GSVector4i& row3)
	{
		const GSVector4i e = row0;
		const GSVector4i f = row2;

		row0 = e.upl16(row1);
		row2 = e.uph16(row1);
		row1 = f.upl16(row3);
		row3 = f.uph16(row3);
	}

	PCSX2_FORCE_INLINE static void sw16rl(GSVector4i& row0, GSVector4i& row1, GSVector4i& row2, GSVector4i& row3)
	{
		const GSVector4i e = row0;
		const GSVector4i f = row2;

		row0 = row1.upl16(e);
		row2 = e.uph16(row1);
		row1 = row3.upl16(f);
		row3 = f.uph16(row3);
	}

	PCSX2_FORCE_INLINE static void sw16rh(GSVector4i& row0, GSVector4i& row1, GSVector4i& row2, GSVector4i& row3)
	{
		const GSVector4i e = row0;
		const GSVector4i f = row2;

		row0 = e.upl16(row1);
		row2 = row1.uph16(e);
		row1 = f.upl16(row3);
		row3 = row3.uph16(f);
	}

	PCSX2_FORCE_INLINE static void sw32(GSVector4i& row0, GSVector4i& row1, GSVector4i& row2, GSVector4i& row3)
	{
		const GSVector4i e = row0;
		const GSVector4i f = row2;

		row0 = e.upl32(row1);
		row2 = e.uph32(row1);
		row1 = f.upl32(row3);
		row3 = f.uph32(row3);
	}

	PCSX2_FORCE_INLINE static void sw32_inv(GSVector4i& a, GSVector4i& b, GSVector4i& c, GSVector4i& d);

	PCSX2_FORCE_INLINE static void sw64(GSVector4i& row0, GSVector4i& row1, GSVector4i& row2, GSVector4i& row3)
	{
		const GSVector4i e = row0;
		const GSVector4i f = row2;

		row0 = e.upl64(row1);
		row2 = e.uph64(row1);
		row1 = f.upl64(row3);
		row3 = f.uph64(row3);
	}

	PCSX2_FORCE_INLINE static bool compare16(const void* lhs, const void* rhs, size_t size)
	{
		pxAssert((size & 15) == 0);

		size >>= 4u;

		const GSVector4i* s = static_cast<const GSVector4i*>(rhs);
		const GSVector4i* d = static_cast<const GSVector4i*>(lhs);

		for (size_t i = 0; i < size; i++)
		{
			if (!d[i].eq(s[i]))
			{
				return false;
			}
		}

		return true;
	}

	PCSX2_FORCE_INLINE static bool compare64(const void* lhs, const void* rhs, size_t size)
	{
		pxAssert((size & 63) == 0);

		size >>= 6u;

		const GSVector4i* s = static_cast<const GSVector4i*>(rhs);
		const GSVector4i* d = static_cast<const GSVector4i*>(lhs);

		for (size_t i = 0; i < size; ++i)
		{
			GSVector4i v0 = (d[i * 4 + 0] == s[i * 4 + 0]);
			const GSVector4i v1 = (d[i * 4 + 1] == s[i * 4 + 1]);
			GSVector4i v2 = (d[i * 4 + 2] == s[i * 4 + 2]);
			const GSVector4i v3 = (d[i * 4 + 3] == s[i * 4 + 3]);

			v0 = v0 & v1;
			v2 = v2 & v3;

			if (!(v0 & v2).alltrue())
			{
				return false;
			}
		}

		return true;
	}

	PCSX2_FORCE_INLINE static bool update(void* dst, std::span<const u8> source)
	{
		size_t size = source.size();
		pxAssert((size & 15) == 0);

		size >>= 4u;

		const GSVector4i* s = reinterpret_cast<const GSVector4i*>(source.data());
		GSVector4i* d = static_cast<GSVector4i*>(dst);

		GSVector4i v = GSVector4i::xffffffff();

		for (size_t i = 0; i < size; i++)
		{
			v &= d[i] == s[i];

			d[i] = s[i];
		}

		return v.alltrue();
	}

	PCSX2_FORCE_INLINE void operator+=(const GSVector4i& v)
	{
		m = _mm_add_epi32(m, v);
	}

	PCSX2_FORCE_INLINE void operator-=(const GSVector4i& v)
	{
		m = _mm_sub_epi32(m, v);
	}

	PCSX2_FORCE_INLINE void operator+=(int i)
	{
		*this += GSVector4i(i);
	}

	PCSX2_FORCE_INLINE void operator-=(int i)
	{
		*this -= GSVector4i(i);
	}

	PCSX2_FORCE_INLINE void operator<<=(const int i)
	{
		m = _mm_slli_epi32(m, i);
	}

	PCSX2_FORCE_INLINE void operator>>=(const int i)
	{
		m = _mm_srli_epi32(m, i);
	}

	PCSX2_FORCE_INLINE void operator&=(const GSVector4i& v)
	{
		m = _mm_and_si128(m, v);
	}

	PCSX2_FORCE_INLINE void operator|=(const GSVector4i& v)
	{
		m = _mm_or_si128(m, v);
	}

	PCSX2_FORCE_INLINE void operator^=(const GSVector4i& v)
	{
		m = _mm_xor_si128(m, v);
	}

	PCSX2_FORCE_INLINE friend GSVector4i operator+(const GSVector4i& v1, const GSVector4i& v2)
	{
		return GSVector4i(_mm_add_epi32(v1, v2));
	}

	PCSX2_FORCE_INLINE friend GSVector4i operator-(const GSVector4i& v1, const GSVector4i& v2)
	{
		return GSVector4i(_mm_sub_epi32(v1, v2));
	}

	PCSX2_FORCE_INLINE friend GSVector4i operator+(const GSVector4i& v, int i)
	{
		return v + GSVector4i(i);
	}

	PCSX2_FORCE_INLINE friend GSVector4i operator-(const GSVector4i& v, int i)
	{
		return v - GSVector4i(i);
	}

	PCSX2_FORCE_INLINE friend GSVector4i operator<<(const GSVector4i& v, const int i)
	{
		return GSVector4i(_mm_slli_epi32(v, i));
	}

	PCSX2_FORCE_INLINE friend GSVector4i operator>>(const GSVector4i& v, const int i)
	{
		return GSVector4i(_mm_srli_epi32(v, i));
	}

	PCSX2_FORCE_INLINE friend GSVector4i operator&(const GSVector4i& v1, const GSVector4i& v2)
	{
		return GSVector4i(_mm_and_si128(v1, v2));
	}

	PCSX2_FORCE_INLINE friend GSVector4i operator|(const GSVector4i& v1, const GSVector4i& v2)
	{
		return GSVector4i(_mm_or_si128(v1, v2));
	}

	PCSX2_FORCE_INLINE friend GSVector4i operator^(const GSVector4i& v1, const GSVector4i& v2)
	{
		return GSVector4i(_mm_xor_si128(v1, v2));
	}

	PCSX2_FORCE_INLINE friend GSVector4i operator&(const GSVector4i& v, int i)
	{
		return v & GSVector4i(i);
	}

	PCSX2_FORCE_INLINE friend GSVector4i operator|(const GSVector4i& v, int i)
	{
		return v | GSVector4i(i);
	}

	PCSX2_FORCE_INLINE friend GSVector4i operator^(const GSVector4i& v, int i)
	{
		return v ^ GSVector4i(i);
	}

	PCSX2_FORCE_INLINE friend GSVector4i operator-(const GSVector4i& v)
	{
		return GSVector4i(_mm_sub_epi32(_mm_setzero_si128(), v));
	}

	PCSX2_FORCE_INLINE friend GSVector4i operator~(const GSVector4i& v)
	{
		return v ^ (v == v);
	}

	PCSX2_FORCE_INLINE friend GSVector4i operator==(const GSVector4i& v1, const GSVector4i& v2)
	{
		return GSVector4i(_mm_cmpeq_epi32(v1, v2));
	}

	PCSX2_FORCE_INLINE friend GSVector4i operator!=(const GSVector4i& v1, const GSVector4i& v2)
	{
		return ~(v1 == v2);
	}

	PCSX2_FORCE_INLINE friend GSVector4i operator>(const GSVector4i& v1, const GSVector4i& v2)
	{
		return GSVector4i(_mm_cmpgt_epi32(v1, v2));
	}

	PCSX2_FORCE_INLINE friend GSVector4i operator<(const GSVector4i& v1, const GSVector4i& v2)
	{
		return GSVector4i(_mm_cmplt_epi32(v1, v2));
	}

	PCSX2_FORCE_INLINE friend GSVector4i operator>=(const GSVector4i& v1, const GSVector4i& v2)
	{
		return (v1 > v2) | (v1 == v2);
	}

	PCSX2_FORCE_INLINE friend GSVector4i operator<=(const GSVector4i& v1, const GSVector4i& v2)
	{
		return (v1 < v2) | (v1 == v2);
	}

	// clang-format off

	#define VECTOR4i_SHUFFLE_4(xs, xn, ys, yn, zs, zn, ws, wn) \
		PCSX2_FORCE_INLINE GSVector4i xs##ys##zs##ws() const {return GSVector4i(_mm_shuffle_epi32(m, _MM_SHUFFLE(wn, zn, yn, xn)));} \
		PCSX2_FORCE_INLINE GSVector4i xs##ys##zs##ws##l() const {return GSVector4i(_mm_shufflelo_epi16(m, _MM_SHUFFLE(wn, zn, yn, xn)));} \
		PCSX2_FORCE_INLINE GSVector4i xs##ys##zs##ws##h() const {return GSVector4i(_mm_shufflehi_epi16(m, _MM_SHUFFLE(wn, zn, yn, xn)));} \
		PCSX2_FORCE_INLINE GSVector4i xs##ys##zs##ws##lh() const {return GSVector4i(_mm_shufflehi_epi16(_mm_shufflelo_epi16(m, _MM_SHUFFLE(wn, zn, yn, xn)), _MM_SHUFFLE(wn, zn, yn, xn)));} \

	#define VECTOR4i_SHUFFLE_3(xs, xn, ys, yn, zs, zn) \
		VECTOR4i_SHUFFLE_4(xs, xn, ys, yn, zs, zn, x, 0) \
		VECTOR4i_SHUFFLE_4(xs, xn, ys, yn, zs, zn, y, 1) \
		VECTOR4i_SHUFFLE_4(xs, xn, ys, yn, zs, zn, z, 2) \
		VECTOR4i_SHUFFLE_4(xs, xn, ys, yn, zs, zn, w, 3) \

	#define VECTOR4i_SHUFFLE_2(xs, xn, ys, yn) \
		VECTOR4i_SHUFFLE_3(xs, xn, ys, yn, x, 0) \
		VECTOR4i_SHUFFLE_3(xs, xn, ys, yn, y, 1) \
		VECTOR4i_SHUFFLE_3(xs, xn, ys, yn, z, 2) \
		VECTOR4i_SHUFFLE_3(xs, xn, ys, yn, w, 3) \

	#define VECTOR4i_SHUFFLE_1(xs, xn) \
		VECTOR4i_SHUFFLE_2(xs, xn, x, 0) \
		VECTOR4i_SHUFFLE_2(xs, xn, y, 1) \
		VECTOR4i_SHUFFLE_2(xs, xn, z, 2) \
		VECTOR4i_SHUFFLE_2(xs, xn, w, 3) \

	VECTOR4i_SHUFFLE_1(x, 0)
	VECTOR4i_SHUFFLE_1(y, 1)
	VECTOR4i_SHUFFLE_1(z, 2)
	VECTOR4i_SHUFFLE_1(w, 3)

		// clang-format on

		/// Noop, here so broadcast128 can be used generically over all vectors
		PCSX2_FORCE_INLINE static GSVector4i broadcast128(const GSVector4i& v)
	{
		return v;
	}

	PCSX2_FORCE_INLINE static GSVector4i broadcast16(u16 value)
	{
		return GSVector4i(_mm_set1_epi16(static_cast<short>(value <= 0x7fffu ? value : static_cast<int>(value) - 0x10000)));
	}

	PCSX2_FORCE_INLINE static GSVector4i zero() { return GSVector4i(_mm_setzero_si128()); }

	PCSX2_FORCE_INLINE static GSVector4i xffffffff() { return zero() == zero(); }

	PCSX2_FORCE_INLINE static GSVector4i x00000001() { return xffffffff().srl32<31>(); }
	PCSX2_FORCE_INLINE static GSVector4i x00000003() { return xffffffff().srl32<30>(); }
	PCSX2_FORCE_INLINE static GSVector4i x00000007() { return xffffffff().srl32<29>(); }
	PCSX2_FORCE_INLINE static GSVector4i x0000000f() { return xffffffff().srl32<28>(); }
	PCSX2_FORCE_INLINE static GSVector4i x0000001f() { return xffffffff().srl32<27>(); }
	PCSX2_FORCE_INLINE static GSVector4i x0000003f() { return xffffffff().srl32<26>(); }
	PCSX2_FORCE_INLINE static GSVector4i x0000007f() { return xffffffff().srl32<25>(); }
	PCSX2_FORCE_INLINE static GSVector4i x000000ff() { return xffffffff().srl32<24>(); }
	PCSX2_FORCE_INLINE static GSVector4i x000001ff() { return xffffffff().srl32<23>(); }
	PCSX2_FORCE_INLINE static GSVector4i x000003ff() { return xffffffff().srl32<22>(); }
	PCSX2_FORCE_INLINE static GSVector4i x000007ff() { return xffffffff().srl32<21>(); }
	PCSX2_FORCE_INLINE static GSVector4i x00000fff() { return xffffffff().srl32<20>(); }
	PCSX2_FORCE_INLINE static GSVector4i x00001fff() { return xffffffff().srl32<19>(); }
	PCSX2_FORCE_INLINE static GSVector4i x00003fff() { return xffffffff().srl32<18>(); }
	PCSX2_FORCE_INLINE static GSVector4i x00007fff() { return xffffffff().srl32<17>(); }
	PCSX2_FORCE_INLINE static GSVector4i x0000ffff() { return xffffffff().srl32<16>(); }
	PCSX2_FORCE_INLINE static GSVector4i x0001ffff() { return xffffffff().srl32<15>(); }
	PCSX2_FORCE_INLINE static GSVector4i x0003ffff() { return xffffffff().srl32<14>(); }
	PCSX2_FORCE_INLINE static GSVector4i x0007ffff() { return xffffffff().srl32<13>(); }
	PCSX2_FORCE_INLINE static GSVector4i x000fffff() { return xffffffff().srl32<12>(); }
	PCSX2_FORCE_INLINE static GSVector4i x001fffff() { return xffffffff().srl32<11>(); }
	PCSX2_FORCE_INLINE static GSVector4i x003fffff() { return xffffffff().srl32<10>(); }
	PCSX2_FORCE_INLINE static GSVector4i x007fffff() { return xffffffff().srl32<9>(); }
	PCSX2_FORCE_INLINE static GSVector4i x00ffffff() { return xffffffff().srl32<8>(); }
	PCSX2_FORCE_INLINE static GSVector4i x01ffffff() { return xffffffff().srl32<7>(); }
	PCSX2_FORCE_INLINE static GSVector4i x03ffffff() { return xffffffff().srl32<6>(); }
	PCSX2_FORCE_INLINE static GSVector4i x07ffffff() { return xffffffff().srl32<5>(); }
	PCSX2_FORCE_INLINE static GSVector4i x0fffffff() { return xffffffff().srl32<4>(); }
	PCSX2_FORCE_INLINE static GSVector4i x1fffffff() { return xffffffff().srl32<3>(); }
	PCSX2_FORCE_INLINE static GSVector4i x3fffffff() { return xffffffff().srl32<2>(); }
	PCSX2_FORCE_INLINE static GSVector4i x7fffffff() { return xffffffff().srl32<1>(); }

	PCSX2_FORCE_INLINE static GSVector4i x80000000() { return xffffffff().sll32<31>(); }
	PCSX2_FORCE_INLINE static GSVector4i xc0000000() { return xffffffff().sll32<30>(); }
	PCSX2_FORCE_INLINE static GSVector4i xe0000000() { return xffffffff().sll32<29>(); }
	PCSX2_FORCE_INLINE static GSVector4i xf0000000() { return xffffffff().sll32<28>(); }
	PCSX2_FORCE_INLINE static GSVector4i xf8000000() { return xffffffff().sll32<27>(); }
	PCSX2_FORCE_INLINE static GSVector4i xfc000000() { return xffffffff().sll32<26>(); }
	PCSX2_FORCE_INLINE static GSVector4i xfe000000() { return xffffffff().sll32<25>(); }
	PCSX2_FORCE_INLINE static GSVector4i xff000000() { return xffffffff().sll32<24>(); }
	PCSX2_FORCE_INLINE static GSVector4i xff800000() { return xffffffff().sll32<23>(); }
	PCSX2_FORCE_INLINE static GSVector4i xffc00000() { return xffffffff().sll32<22>(); }
	PCSX2_FORCE_INLINE static GSVector4i xffe00000() { return xffffffff().sll32<21>(); }
	PCSX2_FORCE_INLINE static GSVector4i xfff00000() { return xffffffff().sll32<20>(); }
	PCSX2_FORCE_INLINE static GSVector4i xfff80000() { return xffffffff().sll32<19>(); }
	PCSX2_FORCE_INLINE static GSVector4i xfffc0000() { return xffffffff().sll32<18>(); }
	PCSX2_FORCE_INLINE static GSVector4i xfffe0000() { return xffffffff().sll32<17>(); }
	PCSX2_FORCE_INLINE static GSVector4i xffff0000() { return xffffffff().sll32<16>(); }
	PCSX2_FORCE_INLINE static GSVector4i xffff8000() { return xffffffff().sll32<15>(); }
	PCSX2_FORCE_INLINE static GSVector4i xffffc000() { return xffffffff().sll32<14>(); }
	PCSX2_FORCE_INLINE static GSVector4i xffffe000() { return xffffffff().sll32<13>(); }
	PCSX2_FORCE_INLINE static GSVector4i xfffff000() { return xffffffff().sll32<12>(); }
	PCSX2_FORCE_INLINE static GSVector4i xfffff800() { return xffffffff().sll32<11>(); }
	PCSX2_FORCE_INLINE static GSVector4i xfffffc00() { return xffffffff().sll32<10>(); }
	PCSX2_FORCE_INLINE static GSVector4i xfffffe00() { return xffffffff().sll32<9>(); }
	PCSX2_FORCE_INLINE static GSVector4i xffffff00() { return xffffffff().sll32<8>(); }
	PCSX2_FORCE_INLINE static GSVector4i xffffff80() { return xffffffff().sll32<7>(); }
	PCSX2_FORCE_INLINE static GSVector4i xffffffc0() { return xffffffff().sll32<6>(); }
	PCSX2_FORCE_INLINE static GSVector4i xffffffe0() { return xffffffff().sll32<5>(); }
	PCSX2_FORCE_INLINE static GSVector4i xfffffff0() { return xffffffff().sll32<4>(); }
	PCSX2_FORCE_INLINE static GSVector4i xfffffff8() { return xffffffff().sll32<3>(); }
	PCSX2_FORCE_INLINE static GSVector4i xfffffffc() { return xffffffff().sll32<2>(); }
	PCSX2_FORCE_INLINE static GSVector4i xfffffffe() { return xffffffff().sll32<1>(); }

	PCSX2_FORCE_INLINE static GSVector4i x0001() { return xffffffff().srl16<15>(); }
	PCSX2_FORCE_INLINE static GSVector4i x0003() { return xffffffff().srl16<14>(); }
	PCSX2_FORCE_INLINE static GSVector4i x0007() { return xffffffff().srl16<13>(); }
	PCSX2_FORCE_INLINE static GSVector4i x000f() { return xffffffff().srl16<12>(); }
	PCSX2_FORCE_INLINE static GSVector4i x001f() { return xffffffff().srl16<11>(); }
	PCSX2_FORCE_INLINE static GSVector4i x003f() { return xffffffff().srl16<10>(); }
	PCSX2_FORCE_INLINE static GSVector4i x007f() { return xffffffff().srl16<9>(); }
	PCSX2_FORCE_INLINE static GSVector4i x00ff() { return xffffffff().srl16<8>(); }
	PCSX2_FORCE_INLINE static GSVector4i x01ff() { return xffffffff().srl16<7>(); }
	PCSX2_FORCE_INLINE static GSVector4i x03ff() { return xffffffff().srl16<6>(); }
	PCSX2_FORCE_INLINE static GSVector4i x07ff() { return xffffffff().srl16<5>(); }
	PCSX2_FORCE_INLINE static GSVector4i x0fff() { return xffffffff().srl16<4>(); }
	PCSX2_FORCE_INLINE static GSVector4i x1fff() { return xffffffff().srl16<3>(); }
	PCSX2_FORCE_INLINE static GSVector4i x3fff() { return xffffffff().srl16<2>(); }
	PCSX2_FORCE_INLINE static GSVector4i x7fff() { return xffffffff().srl16<1>(); }

	PCSX2_FORCE_INLINE static GSVector4i x8000() { return xffffffff().sll16<15>(); }
	PCSX2_FORCE_INLINE static GSVector4i xc000() { return xffffffff().sll16<14>(); }
	PCSX2_FORCE_INLINE static GSVector4i xe000() { return xffffffff().sll16<13>(); }
	PCSX2_FORCE_INLINE static GSVector4i xf000() { return xffffffff().sll16<12>(); }
	PCSX2_FORCE_INLINE static GSVector4i xf800() { return xffffffff().sll16<11>(); }
	PCSX2_FORCE_INLINE static GSVector4i xfc00() { return xffffffff().sll16<10>(); }
	PCSX2_FORCE_INLINE static GSVector4i xfe00() { return xffffffff().sll16<9>(); }
	PCSX2_FORCE_INLINE static GSVector4i xff00() { return xffffffff().sll16<8>(); }
	PCSX2_FORCE_INLINE static GSVector4i xff80() { return xffffffff().sll16<7>(); }
	PCSX2_FORCE_INLINE static GSVector4i xffc0() { return xffffffff().sll16<6>(); }
	PCSX2_FORCE_INLINE static GSVector4i xffe0() { return xffffffff().sll16<5>(); }
	PCSX2_FORCE_INLINE static GSVector4i xfff0() { return xffffffff().sll16<4>(); }
	PCSX2_FORCE_INLINE static GSVector4i xfff8() { return xffffffff().sll16<3>(); }
	PCSX2_FORCE_INLINE static GSVector4i xfffc() { return xffffffff().sll16<2>(); }
	PCSX2_FORCE_INLINE static GSVector4i xfffe() { return xffffffff().sll16<1>(); }

	PCSX2_FORCE_INLINE static GSVector4i xffffffff(const GSVector4i& v) { return v == v; }

	PCSX2_FORCE_INLINE static GSVector4i x00000001(const GSVector4i& v) { return xffffffff(v).srl32<31>(); }
	PCSX2_FORCE_INLINE static GSVector4i x00000003(const GSVector4i& v) { return xffffffff(v).srl32<30>(); }
	PCSX2_FORCE_INLINE static GSVector4i x00000007(const GSVector4i& v) { return xffffffff(v).srl32<29>(); }
	PCSX2_FORCE_INLINE static GSVector4i x0000000f(const GSVector4i& v) { return xffffffff(v).srl32<28>(); }
	PCSX2_FORCE_INLINE static GSVector4i x0000001f(const GSVector4i& v) { return xffffffff(v).srl32<27>(); }
	PCSX2_FORCE_INLINE static GSVector4i x0000003f(const GSVector4i& v) { return xffffffff(v).srl32<26>(); }
	PCSX2_FORCE_INLINE static GSVector4i x0000007f(const GSVector4i& v) { return xffffffff(v).srl32<25>(); }
	PCSX2_FORCE_INLINE static GSVector4i x000000ff(const GSVector4i& v) { return xffffffff(v).srl32<24>(); }
	PCSX2_FORCE_INLINE static GSVector4i x000001ff(const GSVector4i& v) { return xffffffff(v).srl32<23>(); }
	PCSX2_FORCE_INLINE static GSVector4i x000003ff(const GSVector4i& v) { return xffffffff(v).srl32<22>(); }
	PCSX2_FORCE_INLINE static GSVector4i x000007ff(const GSVector4i& v) { return xffffffff(v).srl32<21>(); }
	PCSX2_FORCE_INLINE static GSVector4i x00000fff(const GSVector4i& v) { return xffffffff(v).srl32<20>(); }
	PCSX2_FORCE_INLINE static GSVector4i x00001fff(const GSVector4i& v) { return xffffffff(v).srl32<19>(); }
	PCSX2_FORCE_INLINE static GSVector4i x00003fff(const GSVector4i& v) { return xffffffff(v).srl32<18>(); }
	PCSX2_FORCE_INLINE static GSVector4i x00007fff(const GSVector4i& v) { return xffffffff(v).srl32<17>(); }
	PCSX2_FORCE_INLINE static GSVector4i x0000ffff(const GSVector4i& v) { return xffffffff(v).srl32<16>(); }
	PCSX2_FORCE_INLINE static GSVector4i x0001ffff(const GSVector4i& v) { return xffffffff(v).srl32<15>(); }
	PCSX2_FORCE_INLINE static GSVector4i x0003ffff(const GSVector4i& v) { return xffffffff(v).srl32<14>(); }
	PCSX2_FORCE_INLINE static GSVector4i x0007ffff(const GSVector4i& v) { return xffffffff(v).srl32<13>(); }
	PCSX2_FORCE_INLINE static GSVector4i x000fffff(const GSVector4i& v) { return xffffffff(v).srl32<12>(); }
	PCSX2_FORCE_INLINE static GSVector4i x001fffff(const GSVector4i& v) { return xffffffff(v).srl32<11>(); }
	PCSX2_FORCE_INLINE static GSVector4i x003fffff(const GSVector4i& v) { return xffffffff(v).srl32<10>(); }
	PCSX2_FORCE_INLINE static GSVector4i x007fffff(const GSVector4i& v) { return xffffffff(v).srl32<9>(); }
	PCSX2_FORCE_INLINE static GSVector4i x00ffffff(const GSVector4i& v) { return xffffffff(v).srl32<8>(); }
	PCSX2_FORCE_INLINE static GSVector4i x01ffffff(const GSVector4i& v) { return xffffffff(v).srl32<7>(); }
	PCSX2_FORCE_INLINE static GSVector4i x03ffffff(const GSVector4i& v) { return xffffffff(v).srl32<6>(); }
	PCSX2_FORCE_INLINE static GSVector4i x07ffffff(const GSVector4i& v) { return xffffffff(v).srl32<5>(); }
	PCSX2_FORCE_INLINE static GSVector4i x0fffffff(const GSVector4i& v) { return xffffffff(v).srl32<4>(); }
	PCSX2_FORCE_INLINE static GSVector4i x1fffffff(const GSVector4i& v) { return xffffffff(v).srl32<3>(); }
	PCSX2_FORCE_INLINE static GSVector4i x3fffffff(const GSVector4i& v) { return xffffffff(v).srl32<2>(); }
	PCSX2_FORCE_INLINE static GSVector4i x7fffffff(const GSVector4i& v) { return xffffffff(v).srl32<1>(); }

	PCSX2_FORCE_INLINE static GSVector4i x80000000(const GSVector4i& v) { return xffffffff(v).sll32<31>(); }
	PCSX2_FORCE_INLINE static GSVector4i xc0000000(const GSVector4i& v) { return xffffffff(v).sll32<30>(); }
	PCSX2_FORCE_INLINE static GSVector4i xe0000000(const GSVector4i& v) { return xffffffff(v).sll32<29>(); }
	PCSX2_FORCE_INLINE static GSVector4i xf0000000(const GSVector4i& v) { return xffffffff(v).sll32<28>(); }
	PCSX2_FORCE_INLINE static GSVector4i xf8000000(const GSVector4i& v) { return xffffffff(v).sll32<27>(); }
	PCSX2_FORCE_INLINE static GSVector4i xfc000000(const GSVector4i& v) { return xffffffff(v).sll32<26>(); }
	PCSX2_FORCE_INLINE static GSVector4i xfe000000(const GSVector4i& v) { return xffffffff(v).sll32<25>(); }
	PCSX2_FORCE_INLINE static GSVector4i xff000000(const GSVector4i& v) { return xffffffff(v).sll32<24>(); }
	PCSX2_FORCE_INLINE static GSVector4i xff800000(const GSVector4i& v) { return xffffffff(v).sll32<23>(); }
	PCSX2_FORCE_INLINE static GSVector4i xffc00000(const GSVector4i& v) { return xffffffff(v).sll32<22>(); }
	PCSX2_FORCE_INLINE static GSVector4i xffe00000(const GSVector4i& v) { return xffffffff(v).sll32<21>(); }
	PCSX2_FORCE_INLINE static GSVector4i xfff00000(const GSVector4i& v) { return xffffffff(v).sll32<20>(); }
	PCSX2_FORCE_INLINE static GSVector4i xfff80000(const GSVector4i& v) { return xffffffff(v).sll32<19>(); }
	PCSX2_FORCE_INLINE static GSVector4i xfffc0000(const GSVector4i& v) { return xffffffff(v).sll32<18>(); }
	PCSX2_FORCE_INLINE static GSVector4i xfffe0000(const GSVector4i& v) { return xffffffff(v).sll32<17>(); }
	PCSX2_FORCE_INLINE static GSVector4i xffff0000(const GSVector4i& v) { return xffffffff(v).sll32<16>(); }
	PCSX2_FORCE_INLINE static GSVector4i xffff8000(const GSVector4i& v) { return xffffffff(v).sll32<15>(); }
	PCSX2_FORCE_INLINE static GSVector4i xffffc000(const GSVector4i& v) { return xffffffff(v).sll32<14>(); }
	PCSX2_FORCE_INLINE static GSVector4i xffffe000(const GSVector4i& v) { return xffffffff(v).sll32<13>(); }
	PCSX2_FORCE_INLINE static GSVector4i xfffff000(const GSVector4i& v) { return xffffffff(v).sll32<12>(); }
	PCSX2_FORCE_INLINE static GSVector4i xfffff800(const GSVector4i& v) { return xffffffff(v).sll32<11>(); }
	PCSX2_FORCE_INLINE static GSVector4i xfffffc00(const GSVector4i& v) { return xffffffff(v).sll32<10>(); }
	PCSX2_FORCE_INLINE static GSVector4i xfffffe00(const GSVector4i& v) { return xffffffff(v).sll32<9>(); }
	PCSX2_FORCE_INLINE static GSVector4i xffffff00(const GSVector4i& v) { return xffffffff(v).sll32<8>(); }
	PCSX2_FORCE_INLINE static GSVector4i xffffff80(const GSVector4i& v) { return xffffffff(v).sll32<7>(); }
	PCSX2_FORCE_INLINE static GSVector4i xffffffc0(const GSVector4i& v) { return xffffffff(v).sll32<6>(); }
	PCSX2_FORCE_INLINE static GSVector4i xffffffe0(const GSVector4i& v) { return xffffffff(v).sll32<5>(); }
	PCSX2_FORCE_INLINE static GSVector4i xfffffff0(const GSVector4i& v) { return xffffffff(v).sll32<4>(); }
	PCSX2_FORCE_INLINE static GSVector4i xfffffff8(const GSVector4i& v) { return xffffffff(v).sll32<3>(); }
	PCSX2_FORCE_INLINE static GSVector4i xfffffffc(const GSVector4i& v) { return xffffffff(v).sll32<2>(); }
	PCSX2_FORCE_INLINE static GSVector4i xfffffffe(const GSVector4i& v) { return xffffffff(v).sll32<1>(); }

	PCSX2_FORCE_INLINE static GSVector4i x0001(const GSVector4i& v) { return xffffffff(v).srl16<15>(); }
	PCSX2_FORCE_INLINE static GSVector4i x0003(const GSVector4i& v) { return xffffffff(v).srl16<14>(); }
	PCSX2_FORCE_INLINE static GSVector4i x0007(const GSVector4i& v) { return xffffffff(v).srl16<13>(); }
	PCSX2_FORCE_INLINE static GSVector4i x000f(const GSVector4i& v) { return xffffffff(v).srl16<12>(); }
	PCSX2_FORCE_INLINE static GSVector4i x001f(const GSVector4i& v) { return xffffffff(v).srl16<11>(); }
	PCSX2_FORCE_INLINE static GSVector4i x003f(const GSVector4i& v) { return xffffffff(v).srl16<10>(); }
	PCSX2_FORCE_INLINE static GSVector4i x007f(const GSVector4i& v) { return xffffffff(v).srl16<9>(); }
	PCSX2_FORCE_INLINE static GSVector4i x00ff(const GSVector4i& v) { return xffffffff(v).srl16<8>(); }
	PCSX2_FORCE_INLINE static GSVector4i x01ff(const GSVector4i& v) { return xffffffff(v).srl16<7>(); }
	PCSX2_FORCE_INLINE static GSVector4i x03ff(const GSVector4i& v) { return xffffffff(v).srl16<6>(); }
	PCSX2_FORCE_INLINE static GSVector4i x07ff(const GSVector4i& v) { return xffffffff(v).srl16<5>(); }
	PCSX2_FORCE_INLINE static GSVector4i x0fff(const GSVector4i& v) { return xffffffff(v).srl16<4>(); }
	PCSX2_FORCE_INLINE static GSVector4i x1fff(const GSVector4i& v) { return xffffffff(v).srl16<3>(); }
	PCSX2_FORCE_INLINE static GSVector4i x3fff(const GSVector4i& v) { return xffffffff(v).srl16<2>(); }
	PCSX2_FORCE_INLINE static GSVector4i x7fff(const GSVector4i& v) { return xffffffff(v).srl16<1>(); }

	PCSX2_FORCE_INLINE static GSVector4i x8000(const GSVector4i& v) { return xffffffff(v).sll16<15>(); }
	PCSX2_FORCE_INLINE static GSVector4i xc000(const GSVector4i& v) { return xffffffff(v).sll16<14>(); }
	PCSX2_FORCE_INLINE static GSVector4i xe000(const GSVector4i& v) { return xffffffff(v).sll16<13>(); }
	PCSX2_FORCE_INLINE static GSVector4i xf000(const GSVector4i& v) { return xffffffff(v).sll16<12>(); }
	PCSX2_FORCE_INLINE static GSVector4i xf800(const GSVector4i& v) { return xffffffff(v).sll16<11>(); }
	PCSX2_FORCE_INLINE static GSVector4i xfc00(const GSVector4i& v) { return xffffffff(v).sll16<10>(); }
	PCSX2_FORCE_INLINE static GSVector4i xfe00(const GSVector4i& v) { return xffffffff(v).sll16<9>(); }
	PCSX2_FORCE_INLINE static GSVector4i xff00(const GSVector4i& v) { return xffffffff(v).sll16<8>(); }
	PCSX2_FORCE_INLINE static GSVector4i xff80(const GSVector4i& v) { return xffffffff(v).sll16<7>(); }
	PCSX2_FORCE_INLINE static GSVector4i xffc0(const GSVector4i& v) { return xffffffff(v).sll16<6>(); }
	PCSX2_FORCE_INLINE static GSVector4i xffe0(const GSVector4i& v) { return xffffffff(v).sll16<5>(); }
	PCSX2_FORCE_INLINE static GSVector4i xfff0(const GSVector4i& v) { return xffffffff(v).sll16<4>(); }
	PCSX2_FORCE_INLINE static GSVector4i xfff8(const GSVector4i& v) { return xffffffff(v).sll16<3>(); }
	PCSX2_FORCE_INLINE static GSVector4i xfffc(const GSVector4i& v) { return xffffffff(v).sll16<2>(); }
	PCSX2_FORCE_INLINE static GSVector4i xfffe(const GSVector4i& v) { return xffffffff(v).sll16<1>(); }

	PCSX2_FORCE_INLINE static GSVector4i xff(int n) { return m_xff[n]; }
	PCSX2_FORCE_INLINE static GSVector4i x0f(int n) { return m_x0f[n]; }
};
