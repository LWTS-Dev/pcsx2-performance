// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

class alignas(16) GSVector4
{
	struct cxpr_init_tag
	{
	};
	static constexpr cxpr_init_tag cxpr_init{};

	constexpr GSVector4(cxpr_init_tag, float x, float y, float z, float w)
		: F32{x, y, z, w}
	{
	}

	constexpr GSVector4(cxpr_init_tag, int x, int y, int z, int w)
		: I32{x, y, z, w}
	{
	}

	constexpr GSVector4(cxpr_init_tag, u64 x, u64 y)
		: U64{x, y}
	{
	}

public:
	union
	{
		struct
		{
			float x, y, z, w;
		};
		struct
		{
			float r, g, b, a;
		};
		struct
		{
			float left, top, right, bottom;
		};
		float v[4];
		float F32[4];
		double F64[2];
		s8 I8[16];
		s16 I16[8];
		s32 I32[4];
		s64 I64[2];
		u8 U8[16];
		u16 U16[8];
		u32 U32[4];
		u64 U64[2];
		__m128 m;
	};

	static const GSVector4 m_ps0123;
	static const GSVector4 m_ps4567;
	static const GSVector4 m_half;
	static const GSVector4 m_one;
	static const GSVector4 m_two;
	static const GSVector4 m_four;
	static const GSVector4 m_x4b000000;
	static const GSVector4 m_x4f800000;
	static const GSVector4 m_xc1e00000000fffff;
	static const GSVector4 m_max;
	static const GSVector4 m_min;

	GSVector4() = default;

	constexpr static GSVector4 cxpr(float x, float y, float z, float w)
	{
		return GSVector4(cxpr_init, x, y, z, w);
	}

	constexpr static GSVector4 cxpr(float x)
	{
		return GSVector4(cxpr_init, x, x, x, x);
	}

	constexpr static GSVector4 cxpr64(u64 x, u64 y)
	{
		return GSVector4(cxpr_init, x, y);
	}

	constexpr static GSVector4 cxpr64(u64 x)
	{
		return GSVector4(cxpr_init, x, x);
	}

	PCSX2_FORCE_INLINE GSVector4(float x, float y, float z, float w)
	{
		m = _mm_set_ps(w, z, y, x);
	}

	PCSX2_FORCE_INLINE GSVector4(float x, float y)
	{
		m = _mm_unpacklo_ps(_mm_load_ss(&x), _mm_load_ss(&y));
	}

	PCSX2_FORCE_INLINE GSVector4(int x, int y, int z, int w)
	{
		const GSVector4i v(x, y, z, w);

		m = _mm_cvtepi32_ps(v.m);
	}

	PCSX2_FORCE_INLINE GSVector4(int x, int y)
	{
		m = _mm_cvtepi32_ps(_mm_unpacklo_epi32(_mm_cvtsi32_si128(x), _mm_cvtsi32_si128(y)));
	}

	PCSX2_FORCE_INLINE explicit GSVector4(const GSVector2& v)
	{
		m = _mm_castsi128_ps(_mm_loadl_epi64((__m128i*)&v));
	}

	PCSX2_FORCE_INLINE explicit GSVector4(const GSVector2i& v)
	{
		m = _mm_cvtepi32_ps(_mm_loadl_epi64((__m128i*)&v));
	}

	PCSX2_FORCE_INLINE constexpr explicit GSVector4(__m128 m)
		: m(m)
	{
	}

	PCSX2_FORCE_INLINE explicit GSVector4(__m128d m)
		: m(_mm_castpd_ps(m))
	{
	}

	PCSX2_FORCE_INLINE explicit GSVector4(float f)
	{
		*this = f;
	}

	PCSX2_FORCE_INLINE explicit GSVector4(int i)
	{
#if _M_SSE >= 0x501

		m = _mm_cvtepi32_ps(_mm_broadcastd_epi32(_mm_cvtsi32_si128(i)));

#else

		const GSVector4i v((int)i);

		*this = GSVector4(v);

#endif
	}

	PCSX2_FORCE_INLINE explicit GSVector4(u32 u)
	{
		const GSVector4i v((int)u);

		*this = GSVector4(v) + (m_x4f800000 & GSVector4::cast(v.sra32<31>()));
	}

	PCSX2_FORCE_INLINE explicit GSVector4(const GSVector4i& v);

	PCSX2_FORCE_INLINE static GSVector4 cast(const GSVector4i& v);

#if _M_SSE >= 0x500

	PCSX2_FORCE_INLINE static GSVector4 cast(const GSVector8& v);

#endif

#if _M_SSE >= 0x501

	PCSX2_FORCE_INLINE static GSVector4 cast(const GSVector8i& v);

#endif

	PCSX2_FORCE_INLINE static GSVector4 f64(double x, double y)
	{
		return GSVector4(_mm_castpd_ps(_mm_set_pd(y, x)));
	}

	PCSX2_FORCE_INLINE void operator=(float f)
	{
#if _M_SSE >= 0x501

		m = _mm_broadcastss_ps(_mm_load_ss(&f));

#else

		m = _mm_set1_ps(f);

#endif
	}

	PCSX2_FORCE_INLINE void operator=(__m128 m)
	{
		this->m = m;
	}

	PCSX2_FORCE_INLINE operator __m128() const
	{
		return m;
	}

	/// Makes Clang think that the whole vector is needed, preventing it from changing shuffles around because it thinks we don't need the whole vector
	/// Useful for e.g. preventing clang from optimizing shuffles that remove possibly-denormal garbage data from vectors before computing with them
	PCSX2_FORCE_INLINE GSVector4 noopt()
	{
		// Note: Clang is currently the only compiler that attempts to optimize vector intrinsics, if that changes in the future the implementation should be updated
#ifdef __clang__
		__asm__("" : "+x"(m)::);
#endif
		return *this;
	}

	PCSX2_FORCE_INLINE u32 rgba32() const
	{
		return GSVector4i(*this).rgba32();
	}

	PCSX2_FORCE_INLINE static GSVector4 rgba32(u32 rgba)
	{
		return GSVector4(GSVector4i::load((int)rgba).u8to32());
	}

	PCSX2_FORCE_INLINE static GSVector4 rgba32(u32 rgba, int shift)
	{
		return GSVector4(GSVector4i::load((int)rgba).u8to32() << shift);
	}

	PCSX2_FORCE_INLINE static GSVector4 unorm8(u32 rgba)
	{
		return rgba32(rgba) * GSVector4::cxpr(1.0f / 255.0f);
	}

	PCSX2_FORCE_INLINE GSVector4 abs() const
	{
		return *this & cast(GSVector4i::x7fffffff());
	}

	PCSX2_FORCE_INLINE GSVector4 neg() const
	{
		return *this ^ cast(GSVector4i::x80000000());
	}

	PCSX2_FORCE_INLINE GSVector4 rcp() const
	{
		return GSVector4(_mm_rcp_ps(m));
	}

	PCSX2_FORCE_INLINE GSVector4 rcpnr() const
	{
		const GSVector4 v = rcp();

		return (v + v) - (v * v) * *this;
	}

	template <int mode>
	PCSX2_FORCE_INLINE GSVector4 round() const
	{
		return GSVector4(_mm_round_ps(m, mode));
	}

	PCSX2_FORCE_INLINE GSVector4 floor() const
	{
		return round<Round_NegInf>();
	}

	PCSX2_FORCE_INLINE GSVector4 ceil() const
	{
		return round<Round_PosInf>();
	}

	// http://jrfonseca.blogspot.com/2008/09/fast-sse2-pow-tables-or-polynomials.html

#define LOG_POLY0(x, c0) GSVector4(c0)
#define LOG_POLY1(x, c0, c1) (LOG_POLY0(x, c1).madd(x, GSVector4(c0)))
#define LOG_POLY2(x, c0, c1, c2) (LOG_POLY1(x, c1, c2).madd(x, GSVector4(c0)))
#define LOG_POLY3(x, c0, c1, c2, c3) (LOG_POLY2(x, c1, c2, c3).madd(x, GSVector4(c0)))
#define LOG_POLY4(x, c0, c1, c2, c3, c4) (LOG_POLY3(x, c1, c2, c3, c4).madd(x, GSVector4(c0)))
#define LOG_POLY5(x, c0, c1, c2, c3, c4, c5) (LOG_POLY4(x, c1, c2, c3, c4, c5).madd(x, GSVector4(c0)))

	PCSX2_FORCE_INLINE GSVector4 log2(int precision = 5) const
	{
		// NOTE: sign bit ignored, safe to pass negative numbers

		// The idea behind this algorithm is to split the float into two parts, log2(m * 2^e) => log2(m) + log2(2^e) => log2(m) + e,
		// and then approximate the logarithm of the mantissa (it's 1.x when normalized, a nice short range).

		const GSVector4 one = m_one;

		const GSVector4i i = GSVector4i::cast(*this);

		const GSVector4 e = GSVector4(((i << 1) >> 24) - GSVector4i::x0000007f());
		const GSVector4 m = GSVector4::cast((i << 9) >> 9) | one;

		GSVector4 p;

		// Minimax polynomial fit of log2(x)/(x - 1), for x in range [1, 2[

		switch (precision)
		{
			case 3:
				p = LOG_POLY2(m, 2.28330284476918490682f, -1.04913055217340124191f, 0.204446009836232697516f);
				break;
			case 4:
				p = LOG_POLY3(m, 2.61761038894603480148f, -1.75647175389045657003f, 0.688243882994381274313f, -0.107254423828329604454f);
				break;
			default:
			case 5:
				p = LOG_POLY4(m, 2.8882704548164776201f, -2.52074962577807006663f, 1.48116647521213171641f, -0.465725644288844778798f, 0.0596515482674574969533f);
				break;
			case 6:
				p = LOG_POLY5(m, 3.1157899f, -3.3241990f, 2.5988452f, -1.2315303f, 3.1821337e-1f, -3.4436006e-2f);
				break;
		}

		// This effectively increases the polynomial degree by one, but ensures that log2(1) == 0

		p = p * (m - one);

		return p + e;
	}

	PCSX2_FORCE_INLINE GSVector4 madd(const GSVector4& a, const GSVector4& b) const
	{
#if 0 //_M_SSE >= 0x501

		return GSVector4(_mm_fmadd_ps(m, a, b));

#else

		return *this * a + b;

#endif
	}

	PCSX2_FORCE_INLINE GSVector4 msub(const GSVector4& a, const GSVector4& b) const
	{
#if 0 //_M_SSE >= 0x501

		return GSVector4(_mm_fmsub_ps(m, a, b));

#else

		return *this * a - b;

#endif
	}

	PCSX2_FORCE_INLINE GSVector4 nmadd(const GSVector4& a, const GSVector4& b) const
	{
#if 0 //_M_SSE >= 0x501

		return GSVector4(_mm_fnmadd_ps(m, a, b));

#else

		return b - *this * a;

#endif
	}

	PCSX2_FORCE_INLINE GSVector4 nmsub(const GSVector4& a, const GSVector4& b) const
	{
#if 0 //_M_SSE >= 0x501

		return GSVector4(_mm_fnmsub_ps(m, a, b));

#else

		return -b - *this * a;

#endif
	}

	PCSX2_FORCE_INLINE GSVector4 addm(const GSVector4& a, const GSVector4& b) const
	{
		return a.madd(b, *this); // *this + a * b
	}

	PCSX2_FORCE_INLINE GSVector4 subm(const GSVector4& a, const GSVector4& b) const
	{
		return a.nmadd(b, *this); // *this - a * b
	}

	PCSX2_FORCE_INLINE GSVector4 hadd() const
	{
		return GSVector4(_mm_hadd_ps(m, m));
	}

	PCSX2_FORCE_INLINE GSVector4 hadd(const GSVector4& v) const
	{
		return GSVector4(_mm_hadd_ps(m, v.m));
	}

	PCSX2_FORCE_INLINE GSVector4 hsub() const
	{
		return GSVector4(_mm_hsub_ps(m, m));
	}

	PCSX2_FORCE_INLINE GSVector4 hsub(const GSVector4& v) const
	{
		return GSVector4(_mm_hsub_ps(m, v.m));
	}

	template <int i>
	PCSX2_FORCE_INLINE GSVector4 dp(const GSVector4& v) const
	{
		return GSVector4(_mm_dp_ps(m, v.m, i));
	}

	PCSX2_FORCE_INLINE GSVector4 sat(const GSVector4& a, const GSVector4& b) const
	{
		return GSVector4(_mm_min_ps(_mm_max_ps(m, a), b));
	}

	PCSX2_FORCE_INLINE GSVector4 sat(const GSVector4& a) const
	{
		return GSVector4(_mm_min_ps(_mm_max_ps(m, a.xyxy()), a.zwzw()));
	}

	PCSX2_FORCE_INLINE GSVector4 sat(const float scale = 255) const
	{
		return sat(zero(), GSVector4(scale));
	}

	PCSX2_FORCE_INLINE GSVector4 clamp(const float scale = 255) const
	{
		return min(GSVector4(scale));
	}

	PCSX2_FORCE_INLINE GSVector4 min(const GSVector4& a) const
	{
		return GSVector4(_mm_min_ps(m, a));
	}

	PCSX2_FORCE_INLINE GSVector4 max(const GSVector4& a) const
	{
		return GSVector4(_mm_max_ps(m, a));
	}

	template <int mask>
	PCSX2_FORCE_INLINE GSVector4 blend32(const GSVector4& a) const
	{
		return GSVector4(_mm_blend_ps(m, a, mask));
	}

	PCSX2_FORCE_INLINE GSVector4 blend32(const GSVector4& a, const GSVector4& mask) const
	{
		return GSVector4(_mm_blendv_ps(m, a, mask));
	}

	PCSX2_FORCE_INLINE GSVector4 upl(const GSVector4& a) const
	{
		return GSVector4(_mm_unpacklo_ps(m, a));
	}

	PCSX2_FORCE_INLINE GSVector4 uph(const GSVector4& a) const
	{
		return GSVector4(_mm_unpackhi_ps(m, a));
	}

	PCSX2_FORCE_INLINE GSVector4 upld(const GSVector4& a) const
	{
		return GSVector4(_mm_castpd_ps(_mm_unpacklo_pd(_mm_castps_pd(m), _mm_castps_pd(a.m))));
	}

	PCSX2_FORCE_INLINE GSVector4 uphd(const GSVector4& a) const
	{
		return GSVector4(_mm_castpd_ps(_mm_unpackhi_pd(_mm_castps_pd(m), _mm_castps_pd(a.m))));
	}

	PCSX2_FORCE_INLINE GSVector4 l2h(const GSVector4& a) const
	{
		return GSVector4(_mm_movelh_ps(m, a));
	}

	PCSX2_FORCE_INLINE GSVector4 h2l(const GSVector4& a) const
	{
		return GSVector4(_mm_movehl_ps(m, a));
	}

	PCSX2_FORCE_INLINE GSVector4 andnot(const GSVector4& v) const
	{
		return GSVector4(_mm_andnot_ps(v.m, m));
	}

	PCSX2_FORCE_INLINE int mask() const
	{
		return _mm_movemask_ps(m);
	}

	PCSX2_FORCE_INLINE bool alltrue() const
	{
		return mask() == 0xf;
	}

	PCSX2_FORCE_INLINE bool allfalse() const
	{
#if _M_SSE >= 0x500

		return _mm_testz_ps(m, m) != 0;

#else

		const __m128i a = _mm_castps_si128(m);

		return _mm_testz_si128(a, a) != 0;

#endif
	}

	PCSX2_FORCE_INLINE GSVector4 replace_nan(const GSVector4& v) const
	{
		return v.blend32(*this, *this == *this);
	}

	template <int src, int dst>
	PCSX2_FORCE_INLINE GSVector4 insert32(const GSVector4& v) const
	{
		if constexpr (src == dst)
		{
			return GSVector4(_mm_blend_ps(m, v.m, 1u << static_cast<unsigned int>(src)));
		}
		else
		{
			return GSVector4(_mm_insert_ps(m, v.m, _MM_MK_INSERTPS_NDX(src, dst, 0)));
		}
	}

	template <int i>
	PCSX2_FORCE_INLINE int extract32() const
	{
		return _mm_extract_ps(m, i);
	}

	PCSX2_FORCE_INLINE static GSVector4 zero()
	{
		return GSVector4(_mm_setzero_ps());
	}

	PCSX2_FORCE_INLINE static GSVector4 xffffffff()
	{
		return zero() == zero();
	}

	PCSX2_FORCE_INLINE static GSVector4 ps0123()
	{
		return GSVector4(m_ps0123);
	}

	PCSX2_FORCE_INLINE static GSVector4 ps4567()
	{
		return GSVector4(m_ps4567);
	}

	PCSX2_FORCE_INLINE static GSVector4 loadl(const void* p)
	{
		return GSVector4(_mm_castpd_ps(_mm_load_sd((double*)p)));
	}

	PCSX2_FORCE_INLINE static GSVector4 load(float f)
	{
		return GSVector4(_mm_load_ss(&f));
	}

	PCSX2_FORCE_INLINE static GSVector4 load(u32 u)
	{
		const GSVector4i v = GSVector4i::load((int)u);

		return GSVector4(v) + (m_x4f800000 & GSVector4::cast(v.sra32<31>()));
	}

	template <bool aligned>
	PCSX2_FORCE_INLINE static GSVector4 load(const void* p)
	{
		return GSVector4(aligned ? _mm_load_ps((const float*)p) : _mm_loadu_ps((const float*)p));
	}

	PCSX2_FORCE_INLINE static void storent(void* p, const GSVector4& v)
	{
		_mm_stream_ps((float*)p, v.m);
	}

	PCSX2_FORCE_INLINE static void storel(void* p, const GSVector4& v)
	{
		_mm_store_sd((double*)p, _mm_castps_pd(v.m));
	}

	PCSX2_FORCE_INLINE static void storeh(void* p, const GSVector4& v)
	{
		_mm_storeh_pd((double*)p, _mm_castps_pd(v.m));
	}

	template <bool aligned>
	PCSX2_FORCE_INLINE static void store(void* p, const GSVector4& v)
	{
		if (aligned)
		{
			_mm_store_ps((float*)p, v.m);
		}
		else
		{
			_mm_storeu_ps((float*)p, v.m);
		}
	}

	PCSX2_FORCE_INLINE static void store(float* p, const GSVector4& v)
	{
		_mm_store_ss(p, v.m);
	}

	PCSX2_FORCE_INLINE static void expand(const GSVector4i& v, GSVector4& byte0, GSVector4& byte1, GSVector4& byte2, GSVector4& byte3)
	{
		const GSVector4i mask = GSVector4i::x000000ff();

		byte0 = GSVector4(v & mask);
		byte1 = GSVector4((v >> 8) & mask);
		byte2 = GSVector4((v >> 16) & mask);
		byte3 = GSVector4((v >> 24));
	}

	PCSX2_FORCE_INLINE static void transpose(GSVector4& row0, GSVector4& row1, GSVector4& row2, GSVector4& row3)
	{
		const GSVector4 v0 = row0.xyxy(row1);
		const GSVector4 v1 = row2.xyxy(row3);

		const GSVector4 e = v0.xzxz(v1);
		const GSVector4 f = v0.ywyw(v1);

		const GSVector4 v2 = row0.zwzw(row1);
		const GSVector4 v3 = row2.zwzw(row3);

		const GSVector4 g = v2.xzxz(v3);
		const GSVector4 h = v2.ywyw(v3);

		row0 = e;
		row1 = f;
		row2 = g;
		row3 = h;
		/*
		GSVector4 v0 = a.xyxy(b);
		GSVector4 v1 = c.xyxy(d);
		GSVector4 v2 = a.zwzw(b);
		GSVector4 v3 = c.zwzw(d);

		a = v0.xzxz(v1);
		b = v0.ywyw(v1);
		c = v2.xzxz(v3);
		d = v2.ywyw(v3);
*/
		/*
		GSVector4 v0 = a.upl(b);
		GSVector4 v1 = a.uph(b);
		GSVector4 v2 = c.upl(d);
		GSVector4 v3 = c.uph(d);

		a = v0.l2h(v2);
		b = v2.h2l(v0);
		c = v1.l2h(v3);
		d = v3.h2l(v1);
*/
	}

	PCSX2_FORCE_INLINE GSVector4 operator-() const
	{
		return neg();
	}

	PCSX2_FORCE_INLINE void operator+=(const GSVector4& v)
	{
		m = _mm_add_ps(m, v);
	}

	PCSX2_FORCE_INLINE void operator-=(const GSVector4& v)
	{
		m = _mm_sub_ps(m, v);
	}

	PCSX2_FORCE_INLINE void operator*=(const GSVector4& v)
	{
		m = _mm_mul_ps(m, v);
	}

	PCSX2_FORCE_INLINE void operator/=(const GSVector4& v)
	{
		m = _mm_div_ps(m, v);
	}

	PCSX2_FORCE_INLINE void operator+=(float f)
	{
		*this += GSVector4(f);
	}

	PCSX2_FORCE_INLINE void operator-=(float f)
	{
		*this -= GSVector4(f);
	}

	PCSX2_FORCE_INLINE void operator*=(float f)
	{
		*this *= GSVector4(f);
	}

	PCSX2_FORCE_INLINE void operator/=(float f)
	{
		*this /= GSVector4(f);
	}

	PCSX2_FORCE_INLINE void operator&=(const GSVector4& v)
	{
		m = _mm_and_ps(m, v);
	}

	PCSX2_FORCE_INLINE void operator|=(const GSVector4& v)
	{
		m = _mm_or_ps(m, v);
	}

	PCSX2_FORCE_INLINE void operator^=(const GSVector4& v)
	{
		m = _mm_xor_ps(m, v);
	}

	PCSX2_FORCE_INLINE friend GSVector4 operator+(const GSVector4& v1, const GSVector4& v2)
	{
		return GSVector4(_mm_add_ps(v1, v2));
	}

	PCSX2_FORCE_INLINE friend GSVector4 operator-(const GSVector4& v1, const GSVector4& v2)
	{
		return GSVector4(_mm_sub_ps(v1, v2));
	}

	PCSX2_FORCE_INLINE friend GSVector4 operator*(const GSVector4& v1, const GSVector4& v2)
	{
		return GSVector4(_mm_mul_ps(v1, v2));
	}

	PCSX2_FORCE_INLINE friend GSVector4 operator/(const GSVector4& v1, const GSVector4& v2)
	{
		return GSVector4(_mm_div_ps(v1, v2));
	}

	PCSX2_FORCE_INLINE friend GSVector4 operator+(const GSVector4& v, float f)
	{
		return v + GSVector4(f);
	}

	PCSX2_FORCE_INLINE friend GSVector4 operator-(const GSVector4& v, float f)
	{
		return v - GSVector4(f);
	}

	PCSX2_FORCE_INLINE friend GSVector4 operator*(const GSVector4& v, float f)
	{
		return v * GSVector4(f);
	}

	PCSX2_FORCE_INLINE friend GSVector4 operator/(const GSVector4& v, float f)
	{
		return v / GSVector4(f);
	}

	PCSX2_FORCE_INLINE friend GSVector4 operator&(const GSVector4& v1, const GSVector4& v2)
	{
		return GSVector4(_mm_and_ps(v1, v2));
	}

	PCSX2_FORCE_INLINE friend GSVector4 operator|(const GSVector4& v1, const GSVector4& v2)
	{
		return GSVector4(_mm_or_ps(v1, v2));
	}

	PCSX2_FORCE_INLINE friend GSVector4 operator^(const GSVector4& v1, const GSVector4& v2)
	{
		return GSVector4(_mm_xor_ps(v1, v2));
	}

	PCSX2_FORCE_INLINE friend GSVector4 operator==(const GSVector4& v1, const GSVector4& v2)
	{
		return GSVector4(_mm_cmpeq_ps(v1, v2));
	}

	PCSX2_FORCE_INLINE friend GSVector4 operator!=(const GSVector4& v1, const GSVector4& v2)
	{
		return GSVector4(_mm_cmpneq_ps(v1, v2));
	}

	PCSX2_FORCE_INLINE friend GSVector4 operator>(const GSVector4& v1, const GSVector4& v2)
	{
		return GSVector4(_mm_cmpgt_ps(v1, v2));
	}

	PCSX2_FORCE_INLINE friend GSVector4 operator<(const GSVector4& v1, const GSVector4& v2)
	{
		return GSVector4(_mm_cmplt_ps(v1, v2));
	}

	PCSX2_FORCE_INLINE friend GSVector4 operator>=(const GSVector4& v1, const GSVector4& v2)
	{
		return GSVector4(_mm_cmpge_ps(v1, v2));
	}

	PCSX2_FORCE_INLINE friend GSVector4 operator<=(const GSVector4& v1, const GSVector4& v2)
	{
		return GSVector4(_mm_cmple_ps(v1, v2));
	}

	PCSX2_FORCE_INLINE GSVector4 mul64(const GSVector4& v) const
	{
		return GSVector4(_mm_mul_pd(_mm_castps_pd(m), _mm_castps_pd(v.m)));
	}

	PCSX2_FORCE_INLINE GSVector4 add64(const GSVector4& v) const
	{
		return GSVector4(_mm_add_pd(_mm_castps_pd(m), _mm_castps_pd(v.m)));
	}

	PCSX2_FORCE_INLINE GSVector4 sub64(const GSVector4& v) const
	{
		return GSVector4(_mm_sub_pd(_mm_castps_pd(m), _mm_castps_pd(v.m)));
	}

	PCSX2_FORCE_INLINE static GSVector4 f32to64(const GSVector4& v)
	{
		return GSVector4(_mm_cvtps_pd(v.m));
	}

	PCSX2_FORCE_INLINE static GSVector4 f32to64(const void* p)
	{
		return GSVector4(_mm_cvtps_pd(_mm_castpd_ps(_mm_load_sd(static_cast<const double*>(p)))));
	}

	PCSX2_FORCE_INLINE GSVector4i f64toi32(bool truncate = true) const
	{
		return GSVector4i(truncate ? _mm_cvttpd_epi32(_mm_castps_pd(m)) : _mm_cvtpd_epi32(_mm_castps_pd(m)));
	}

	// clang-format off

	#define VECTOR4_SHUFFLE_4(xs, xn, ys, yn, zs, zn, ws, wn) \
		PCSX2_FORCE_INLINE GSVector4 xs##ys##zs##ws() const { return GSVector4(_mm_shuffle_ps(m, m, _MM_SHUFFLE(wn, zn, yn, xn))); } \
		PCSX2_FORCE_INLINE GSVector4 xs##ys##zs##ws(const GSVector4& v) const { return GSVector4(_mm_shuffle_ps(m, v.m, _MM_SHUFFLE(wn, zn, yn, xn))); } \

	#define VECTOR4_SHUFFLE_3(xs, xn, ys, yn, zs, zn) \
		VECTOR4_SHUFFLE_4(xs, xn, ys, yn, zs, zn, x, 0) \
		VECTOR4_SHUFFLE_4(xs, xn, ys, yn, zs, zn, y, 1) \
		VECTOR4_SHUFFLE_4(xs, xn, ys, yn, zs, zn, z, 2) \
		VECTOR4_SHUFFLE_4(xs, xn, ys, yn, zs, zn, w, 3) \

	#define VECTOR4_SHUFFLE_2(xs, xn, ys, yn) \
		VECTOR4_SHUFFLE_3(xs, xn, ys, yn, x, 0) \
		VECTOR4_SHUFFLE_3(xs, xn, ys, yn, y, 1) \
		VECTOR4_SHUFFLE_3(xs, xn, ys, yn, z, 2) \
		VECTOR4_SHUFFLE_3(xs, xn, ys, yn, w, 3) \

	#define VECTOR4_SHUFFLE_1(xs, xn) \
		VECTOR4_SHUFFLE_2(xs, xn, x, 0) \
		VECTOR4_SHUFFLE_2(xs, xn, y, 1) \
		VECTOR4_SHUFFLE_2(xs, xn, z, 2) \
		VECTOR4_SHUFFLE_2(xs, xn, w, 3) \

	VECTOR4_SHUFFLE_1(x, 0)
	VECTOR4_SHUFFLE_1(y, 1)
	VECTOR4_SHUFFLE_1(z, 2)
	VECTOR4_SHUFFLE_1(w, 3)

	// clang-format on

#if _M_SSE >= 0x501

	PCSX2_FORCE_INLINE GSVector4 broadcast32() const
	{
		return GSVector4(_mm_broadcastss_ps(m));
	}

	PCSX2_FORCE_INLINE static GSVector4 broadcast32(const GSVector4& v)
	{
		return GSVector4(_mm_broadcastss_ps(v.m));
	}

	PCSX2_FORCE_INLINE static GSVector4 broadcast32(const void* f)
	{
		return GSVector4(_mm_broadcastss_ps(_mm_load_ss((const float*)f)));
	}

#endif

	PCSX2_FORCE_INLINE static GSVector4 broadcast64(const void* d)
	{
		return GSVector4(_mm_loaddup_pd(static_cast<const double*>(d)));
	}
};
