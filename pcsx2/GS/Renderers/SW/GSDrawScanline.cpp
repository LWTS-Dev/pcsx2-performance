// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "GS/Renderers/SW/GSDrawScanline.h"
#include "GS/GSLocalMemory.h"
#include "GS/GSRegs.h"
#include "GS/Renderers/SW/GSScanlineEnvironment.h"
#include "GS/Renderers/SW/GSRasterizer.h"

#include "common/Console.h"
#include "common/FileSystem.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <cinttypes>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <map>
#include <mutex>
#include <string>

// Comment to disable all dynamic code generation.
#define ENABLE_JIT_RASTERIZER

#if MULTI_ISA_COMPILE_ONCE
// Lack of a better home
constexpr GSScanlineConstantData256B g_const_256b;
constexpr GSScanlineConstantData128B g_const_128b;
#endif

MULTI_ISA_UNSHARED_IMPL;

static PCSX2_FORCE_INLINE const GSScanlineGlobalData& GlobalFromLocal(const GSScanlineLocalData& local)
{
	return *local.gd;
}

namespace
{
	constexpr char setup_prim_function_name[] = "GSSetupPrim";
	constexpr char draw_scanline_function_name[] = "GSDrawScanline";
	constexpr u32 alpha_abd_zero = 2;
	constexpr std::size_t max_scanline_lanes = 8;
	constexpr u32 mipmap_round_mode = 1;
	constexpr u32 mipmap_trilinear_mode = 2;
	constexpr int lod_rounding_bias = 0x8000;
	constexpr int texture_half_texel = 0x8000;
	constexpr u32 pixel16_bit_mask = std::numeric_limits<u16>::max();
	constexpr u32 pixel32_bit_mask = std::numeric_limits<u32>::max();
	constexpr u32 pixel16_red_bits = 0x001fu;
	constexpr u32 pixel16_green_bits = 0x03e0u;
	constexpr u32 pixel16_blue_bits = 0x7c00u;
	constexpr u32 pixel16_alpha_bit = 0x8000u;
	constexpr u32 pixel32_red_high_bits = 0x000000f8u;
	constexpr u32 pixel32_green_high_bits = 0x0000f800u;
	constexpr u32 pixel32_blue_high_bits = 0x00f80000u;
	constexpr u32 pixel32_alpha_bit = 0x80000000u;

	struct GSScanlineWriteMaskLayout
	{
		const std::array<u32, max_scanline_lanes> framebuffer;
		const std::array<u32, max_scanline_lanes> depth;
	};

	constexpr GSScanlineWriteMaskLayout write_mask_layout{
		.framebuffer = {0x00000003u, 0x0000000cu, 0x00000030u, 0x000000c0u, 0x00030000u, 0x000c0000u, 0x00300000u, 0x00c00000u},
		.depth = {0x00000300u, 0x00000c00u, 0x00003000u, 0x0000c000u, 0x03000000u, 0x0c000000u, 0x30000000u, 0xc0000000u}};
} // namespace

GSDrawScanline::GSDrawScanline()
	: m_sp_map(setup_prim_function_name)
	, m_ds_map(draw_scanline_function_name)
{
	GSCodeReserve::ResetMemory();
}

GSDrawScanline::~GSDrawScanline()
{
	if (const size_t used = GSCodeReserve::GetMemoryUsed(); used > 0)
		DevCon.WriteLn("SW JIT generated %zu bytes of code", used);
}

namespace
{
	enum class ScanlineConfigReadResult : u8
	{
		Line,
		EndOfFile,
		ReadError
	};

	[[nodiscard]] ScanlineConfigReadResult ReadScanlineConfigLine(std::FILE& file, std::string& line)
	{
		line.clear();
		if (std::feof(&file))
			return ScanlineConfigReadResult::EndOfFile;

		for (int character = std::fgetc(&file); character != EOF; character = std::fgetc(&file))
		{
			if (character == '\n')
				return ScanlineConfigReadResult::Line;

			line.push_back(std::bit_cast<char>(static_cast<u8>(character)));
		}

		if (std::ferror(&file))
		{
			Console.Warning("Failed to read C draw scanline usage config; skipping config update");
			return ScanlineConfigReadResult::ReadError;
		}

		return line.empty() ? ScanlineConfigReadResult::EndOfFile : ScanlineConfigReadResult::Line;
	}
} // namespace

bool GSDrawScanline::ShouldUseCDrawScanline(const u64 key)
{
	constexpr char config_env[] = "USE_C_DRAW_SCANLINE";
	constexpr char read_mode[] = "r";
	constexpr char write_mode[] = "w";
	constexpr char choice_format[] = " %c";
	constexpr char row_format[] = "%016" PRIX64 " %c %s\n";
	constexpr char use_c_choice = 'Y';
	constexpr char use_c_choice_lower = 'y';
	constexpr char use_jit_choice = 'N';
	constexpr char use_jit_choice_lower = 'n';

	using ScanlineUsageMap = std::map<u64, bool>;
	static ScanlineUsageMap s_use_c_draw_scanline;
	static std::mutex s_use_c_draw_scanline_mutex;

	static const char* const fname = std::getenv(config_env);
	if (!fname)
		return false;

	if (*fname == '\0')
	{
		Console.Warning("C draw scanline usage config filename is empty; skipping config update");
		return false;
	}

	const std::lock_guard<std::mutex> lock(s_use_c_draw_scanline_mutex);

	if (s_use_c_draw_scanline.empty())
	{
		FileSystem::ManagedCFilePtr input(std::fopen(fname, read_mode));
		const int open_error = errno;
		if (!input && open_error != ENOENT)
		{
			Console.Warning("Failed to open C draw scanline usage config; skipping config update: %s", std::strerror(open_error));
			return false;
		}

		ScanlineUsageMap loaded_usage;
		ScanlineConfigReadResult read_result = ScanlineConfigReadResult::EndOfFile;
		for (std::string line; input && (read_result = ReadScanlineConfigLine(*input, line)) == ScanlineConfigReadResult::Line;)
		{
			char* key_end = nullptr;
			constexpr int key_base = 16;
			errno = 0;
			const unsigned long long parsed_value = std::strtoull(line.c_str(), &key_end, key_base);
			const int conversion_error = errno;
			if (key_end == line.c_str())
			{
				Console.Warning("Failed to process line %s", line.c_str());
				continue;
			}

			if (conversion_error != 0)
			{
				Console.Warning("Failed to parse key in %s: %s", line.c_str(), std::strerror(conversion_error));
				continue;
			}

			if constexpr (std::numeric_limits<unsigned long long>::digits > std::numeric_limits<u64>::digits)
			{
				if (parsed_value > std::numeric_limits<u64>::max())
				{
					Console.Warning("Failed to parse key in %s: Out of range", line.c_str());
					continue;
				}
			}

			const u64 parsed_key = static_cast<u64>(parsed_value);
			char choice = '\0';
			constexpr int choice_field_count = 1;
			if (std::sscanf(key_end, choice_format, &choice) != choice_field_count)
			{
				Console.Warning("Failed to process line %s", line.c_str());
				continue;
			}

			if (choice != use_c_choice && choice != use_jit_choice && choice != use_c_choice_lower && choice != use_jit_choice_lower)
			{
				Console.Warning("Failed to parse %s: Not y/n", line.c_str());
				continue;
			}

			loaded_usage[parsed_key] = choice == use_c_choice || choice == use_c_choice_lower;
		}

		if (read_result == ScanlineConfigReadResult::ReadError)
			return false;

		if (input && std::fclose(input.release()) != 0)
		{
			Console.Warning("Failed to close C draw scanline usage config input; skipping config update: %s", std::strerror(errno));
			return false;
		}

		s_use_c_draw_scanline.swap(loaded_usage);
	}

	const ScanlineUsageMap::const_iterator entry = s_use_c_draw_scanline.find(key);
	if (entry != s_use_c_draw_scanline.end())
		return entry->second;

	s_use_c_draw_scanline[key] = false;
	FileSystem::ManagedCFilePtr file(std::fopen(fname, write_mode));
	if (!file)
	{
		Console.Warning("Failed to write C draw scanline usage config: %s", std::strerror(errno));
		return false;
	}

	for (const ScanlineUsageMap::value_type& row : s_use_c_draw_scanline)
	{
		if (std::fprintf(file.get(), row_format, row.first, row.second ? use_c_choice : use_jit_choice, GSScanlineSelector(row.first).to_string().c_str()) < 0)
		{
			Console.Warning("Failed to write C draw scanline usage config: %s", std::strerror(errno));
			return false;
		}
	}

	if (std::fclose(file.release()) != 0)
	{
		Console.Warning("Failed to close C draw scanline usage config: %s", std::strerror(errno));
		return false;
	}

	return false;
}

void GSDrawScanline::BeginDraw(const GSRasterizerData& data, GSScanlineLocalData& local)
{
	const GSScanlineGlobalData& global = data.global;
	local.gd = &global;

	if (global.sel.mmin && global.sel.lcm)
	{
		GSVector4i v = global.t.minmax.srl16(global.lod.i.extract32<0>()); //.x);

		v = v.upl16(v);

		local.temp.uv_minmax[0] = v.upl32(v);
		local.temp.uv_minmax[1] = v.uph32(v);
	}
}

void GSDrawScanline::ResetCodeCache()
{
	Console.Warning("GS Software JIT cache overflow, resetting.");
	m_sp_map.Clear();
	m_ds_map.Clear();
	GSCodeReserve::ResetMemory();
}

bool GSDrawScanline::SetupDraw(GSRasterizerData& data)
{
	const GSScanlineGlobalData& global = data.global;

#ifdef ENABLE_JIT_RASTERIZER
	data.draw_scanline = m_ds_map[global.sel];
	if (!data.draw_scanline) [[unlikely]]
		return false;

	if (global.sel.aa1)
	{
		GSScanlineSelector sel;

		sel.key = global.sel.key;
		sel.zwrite = 0;
		sel.edge = 1;

		data.draw_edge = m_ds_map[sel];
		if (!data.draw_edge) [[unlikely]]
			return false;
	}
	else
	{
		data.draw_edge = nullptr;
	}

	// doesn't need all bits => less functions generated

	GSScanlineSelector sel;

	sel.key = 0;

	sel.iip = global.sel.iip;
	sel.tfx = global.sel.tfx;
	sel.tcc = global.sel.tcc;
	sel.fst = global.sel.fst;
	sel.fge = global.sel.fge;
	sel.prim = global.sel.prim;
	sel.fb = global.sel.fb;
	sel.zb = global.sel.zb;
	sel.zoverflow = global.sel.zoverflow;
	sel.zequal = global.sel.zequal;
	sel.notest = global.sel.notest;

	return (data.setup_prim = m_sp_map[sel]) != nullptr;
#else
	data.setup_prim = &GSDrawScanline::CSetupPrim;
	data.draw_scanline = &GSDrawScanline::CDrawScanline;
	data.draw_edge = global.sel.aa1 ? &GSDrawScanline::CDrawEdge : nullptr;
	return true;
#endif
}

void GSDrawScanline::UpdateDrawStats(GSScanlineSelector selector, const GSDrawStats& stats)
{
#ifdef ENABLE_JIT_RASTERIZER
	if (selector.aa1)
	{
		selector.zwrite = 0;
		selector.edge = 1;
	}
	m_ds_map.UpdateStats(selector.key, stats);
#endif
}

void GSDrawScanline::PrintStats()
{
	m_ds_map.PrintStats();
}

#if _M_SSE >= 0x501
typedef GSVector8i VectorI;
typedef GSVector8 VectorF;
#define LOCAL_STEP local.d8
#else
typedef GSVector4i VectorI;
typedef GSVector4 VectorF;
#define LOCAL_STEP local.d4
#endif

void GSDrawScanline::CSetupPrim(const GSVertexSW* vertex, const u16* index, const GSVertexSW& dscan, GSScanlineLocalData& local)
{
	const GSScanlineGlobalData& global = GlobalFromLocal(local);
	const GSScanlineSelector sel = global.sel;

	const bool has_framebuffer = sel.fwrite || sel.ftest;
	const bool has_z = sel.zwrite || sel.ztest;
	const bool has_f = has_framebuffer && sel.fge;
	const bool has_t = has_framebuffer && sel.tfx != TFX_NONE;
	const bool has_c = has_framebuffer && !(sel.tfx == TFX_DECAL && sel.tcc);

	constexpr int vlen = sizeof(VectorF) / sizeof(float);

#if _M_SSE >= 0x501
	const auto load_shift = [](int i) { return GSVector8::load<false>(&g_const_256b.m_shift[8 - i]); };
	const GSVector4 step_shift = GSVector4::broadcast32(&g_const_256b.m_shift[0]);
#else
	static const GSVector4* const shift = reinterpret_cast<const GSVector4*>(g_const_128b.m_shift);
	const auto load_shift = [](int i) { return shift[1 + i]; };
	const GSVector4 step_shift = shift[0];
#endif

	const GSVector4 tstep = dscan.t * step_shift;

	if (has_z || has_f)
	{
		if (sel.prim != GS_SPRITE_CLASS)
		{
			if (has_f)
			{
#if _M_SSE >= 0x501
				local.d8.p.f = GSVector4i(tstep).extract32<3>();

				const GSVector8 df = GSVector8::broadcast32(&dscan.t.w);
#else
				const GSVector4 df = dscan.t.wwww();

				local.d4.f = GSVector4i(tstep).zzzzh().wwww();
#endif

				for (int i = 0; i < vlen; i++)
				{
					local.d[i].f = VectorI(df * load_shift(i)).xxzzlh();
				}
			}

			if (has_z && !sel.zequal)
			{
				const VectorF dzf(static_cast<float>(dscan.p.F64[1]));
#if _M_SSE >= 0x501
				const double dz = dscan.p.F64[1] * g_const_256b.m_shift[0];
				memcpy(&local.d8.p.z, &dz, sizeof(dz));
#else
				const GSVector4 dz = GSVector4::broadcast64(&dscan.p.z);
				local.d4.z = dz.mul64(GSVector4::f32to64(shift));
#endif
				for (int i = 0; i < vlen; i++)
				{
					local.d[i].z = dzf * load_shift(i);
				}
			}
		}
		else
		{
			if (has_f)
			{
#if _M_SSE >= 0x501
				local.p.f = GSVector4i(vertex[index[1]].p).extract32<3>();
#else
				local.p.f = GSVector4i(vertex[index[1]].p).zzzzh().zzzz();
#endif
			}

			if (has_z)
			{
				// u32 z is bypassed in t.w
#if _M_SSE >= 0x501
				local.p.z = vertex[index[1]].t.U32[3];
#else
				local.p.z = std::bit_cast<int>(vertex[index[1]].t.U32[3]);
#endif
			}
		}
	}

	if (has_t)
	{
		if (sel.fst)
		{
			LOCAL_STEP.stq = GSVector4::cast(GSVector4i(tstep));
		}
		else
		{
			LOCAL_STEP.stq = tstep;
		}

		const VectorF dt(dscan.t);

		const int texture_component_count = sel.fst ? 2 : 3;
		for (int j = 0; j < texture_component_count; j++)
		{
			VectorF dstq;

			switch (j)
			{
				case 0:
					dstq = dt.xxxx();
					break;
				case 1:
					dstq = dt.yyyy();
					break;
				case 2:
					dstq = dt.zzzz();
					break;
				default:
					ASSUME(0);
			}

			for (int i = 0; i < vlen; i++)
			{
				const VectorF v = dstq * load_shift(i);

				if (sel.fst)
				{
					switch (j)
					{
						case 0:
							local.d[i].s = VectorF::cast(VectorI(v));
							break;
						case 1:
							local.d[i].t = VectorF::cast(VectorI(v));
							break;
						default:
							ASSUME(0);
					}
				}
				else
				{
					switch (j)
					{
						case 0:
							local.d[i].s = v;
							break;
						case 1:
							local.d[i].t = v;
							break;
						case 2:
							local.d[i].q = v;
							break;
						default:
							ASSUME(0);
					}
				}
			}
		}
	}

	if (has_c)
	{
		if (sel.iip)
		{
			constexpr VectorI mask16 = VectorI::cxpr(0xFFFF);
#if _M_SSE >= 0x501
			GSVector4i::storel(&local.d8.c, (GSVector4i(dscan.c * step_shift) & GSVector4i::cast(mask16)).xzyw().pu32());
#else
			local.d4.c = (GSVector4i(dscan.c * step_shift) & mask16).xzyw().pu32();
#endif
			const VectorF dc(dscan.c);

			const VectorF dr = dc.xxxx();
			const VectorF db = dc.zzzz();

			for (int i = 0; i < vlen; i++)
			{
				const VectorI r = (VectorI(dr * load_shift(i)) & mask16).pu32();
				const VectorI b = (VectorI(db * load_shift(i)) & mask16).pu32();

				local.d[i].rb = r.upl16(b);
			}

			const VectorF dg = dc.yyyy();
			const VectorF da = dc.wwww();

			for (int i = 0; i < vlen; i++)
			{
				const VectorI g = (VectorI(dg * load_shift(i)) & mask16).pu32();
				const VectorI a = (VectorI(da * load_shift(i)) & mask16).pu32();

				local.d[i].ga = g.upl16(a);
			}
		}
		else
		{
			int last = 0;

			switch (sel.prim)
			{
				case GS_POINT_CLASS:
					last = 0;
					break;
				case GS_LINE_CLASS:
					last = 1;
					break;
				case GS_TRIANGLE_CLASS:
					last = 2;
					break;
				case GS_SPRITE_CLASS:
					last = 1;
					break;
				default:
					ASSUME(0);
			}

			VectorI c = VectorI(VectorF(vertex[index[last]].c));

			c = c.upl16(c.zwxy());

			if (sel.tfx == TFX_NONE)
				c = c.srl16<7>();

			local.c.rb = c.xxxx();
			local.c.ga = c.zzzz();
		}
	}
}

namespace
{
	template <class T>
	struct GSScanlineWriteMasks
	{
		T& framebuffer;
		T& depth;
	};

	template <class T>
	struct GSScanlineFillValues
	{
		const T& color;
		const T& mask;
	};

	struct GSScanlinePixelTarget
	{
		const u32 halfword_address;
		const int lane;
		const u32 storage_format;
	};
} // namespace

template <class T>
PCSX2_RELEASE_INLINE static bool TestAlpha(T& test, const GSScanlineWriteMasks<T> write_masks, const T& ga, const GSScanlineGlobalData& global)
{
	const GSScanlineSelector sel = global.sel;
	T& fm = write_masks.framebuffer;
	T& zm = write_masks.depth;

	switch (sel.afail)
	{
		case AFAIL_FB_ONLY:
			if (!sel.zwrite)
				return true;
			break;

		case AFAIL_ZB_ONLY:
			if (!sel.fwrite)
				return true;
			break;

		case AFAIL_RGB_ONLY:
			if (!sel.zwrite && sel.fpsm == GSLocalMemory::PSM_FMT_24)
				return true;
			break;

		default:
			break;
	}

	T t;

	switch (sel.atst)
	{
		case ATST_NEVER:
			t = GSVector4i::xffffffff();
			break;

		case ATST_ALWAYS:
			return true;

		case ATST_LESS:
		case ATST_LEQUAL:
			t = (ga >> 16) > T(global.aref);
			break;

		case ATST_EQUAL:
			t = (ga >> 16) != T(global.aref);
			break;

		case ATST_GEQUAL:
		case ATST_GREATER:
			t = (ga >> 16) < T(global.aref);
			break;

		case ATST_NOTEQUAL:
			t = (ga >> 16) == T(global.aref);
			break;

		default:
			ASSUME(0);
	}

	switch (sel.afail)
	{
		case AFAIL_KEEP:
			test |= t;
			if (test.alltrue())
				return false;
			break;

		case AFAIL_FB_ONLY:
			zm |= t;
			break;

		case AFAIL_ZB_ONLY:
			fm |= t;
			break;

		case AFAIL_RGB_ONLY:
			zm |= t;
			fm |= t & T::xff000000(); // fpsm 16 bit => & 0xffff8000?
			break;

		default:
			ASSUME(0);
	}

	return true;
}

static constexpr int s_offsets[max_scanline_lanes] = {0, 2, 8, 10, 16, 18, 24, 26}; // columnTable16[0]

template <class T>
PCSX2_RELEASE_INLINE static void WritePixel(const T& src, const GSScanlinePixelTarget target, const GSScanlineGlobalData& global)
{
	constexpr std::ptrdiff_t halfword_bytes = sizeof(u16);
	const int i = target.lane;
	const std::ptrdiff_t byte_offset = (static_cast<std::ptrdiff_t>(target.halfword_address) + s_offsets[i]) * halfword_bytes;
	u8* const dst = static_cast<u8*>(global.vm) + byte_offset;

	switch (target.storage_format)
	{
		case GSLocalMemory::PSM_FMT_32:
			*reinterpret_cast<u32*>(dst) = src.U32[i];
			break;
		case GSLocalMemory::PSM_FMT_24:
		{
			constexpr u32 rgb_mask = 0x00ffffffu;
			constexpr u32 alpha_mask = 0xff000000u;
			*reinterpret_cast<u32*>(dst) = (src.U32[i] & rgb_mask) | (*reinterpret_cast<u32*>(dst) & alpha_mask);
			break;
		}
		case GSLocalMemory::PSM_FMT_16:
			*reinterpret_cast<u16*>(dst) = src.U16[i * 2];
			break;
		default:
			break;
	}
}

void GSDrawScanline::CDrawScanline(int pixels, int left, int top, const GSVertexSW& scan, GSScanlineLocalData& local)
{
	CDrawScanline(ScanlineSpan{.pixels = pixels, .left = left, .top = top}, scan, local, GlobalFromLocal(local).sel);
}

PCSX2_RELEASE_INLINE void GSDrawScanline::CDrawScanline(const ScanlineSpan span, const GSVertexSW& scan, GSScanlineLocalData& local, const GSScanlineSelector sel)
{
	const int pixels = span.pixels;
	int left = span.left;
	const int top = span.top;
	const GSScanlineGlobalData& global = GlobalFromLocal(local);
	const bool has_framebuffer = sel.fwrite || sel.ftest;
	const bool has_depth_buffer = sel.zwrite || sel.ztest;

	constexpr int vlen = sizeof(VectorF) / sizeof(float);
	constexpr std::ptrdiff_t halfword_bytes = sizeof(u16);

#if _M_SSE < 0x501
	const GSVector4i* const const_test = reinterpret_cast<const GSVector4i*>(g_const_128b.m_test);
#endif
	VectorI test;
	VectorF z0, z1;
	VectorI f;
	VectorF s, t, q;
	VectorI uf, vf;
	VectorI rbf, gaf;
	VectorI cov;

	// Init

	int skip, steps;

	if (!sel.notest)
	{
		skip = static_cast<int>(static_cast<u32>(left) & static_cast<u32>(vlen - 1));
		steps = pixels + skip - vlen;
		left -= skip;
#if _M_SSE >= 0x501
		test = GSVector8i::i8to32(&g_const_256b.m_test[16 - skip]) | GSVector8i::i8to32(&g_const_256b.m_test[0 - std::min(steps, 0)]);
#else
		test = const_test[skip] | const_test[7 + std::min(steps, 0)];
#endif
	}
	else
	{
		skip = 0;
		steps = pixels - vlen;
	}

	pxAssert((static_cast<u32>(left) & static_cast<u32>(vlen - 1)) == 0);

	const GSVector2i* const fza_base = &global.fzbr[top];
	const GSVector2i* fza_offset = &global.fzbc[left / 4];

	if (sel.prim != GS_SPRITE_CLASS)
	{
		if (sel.fwrite && sel.fge)
		{
#if _M_SSE >= 0x501
			f = GSVector8i::broadcast16(GSVector4i(scan.t).srl<12>()).add16(local.d[skip].f);
#else
			f = GSVector4i(scan.t).zzzzh().zzzz().add16(local.d[skip].f);
#endif
		}

		if (has_depth_buffer)
		{
			if (sel.zequal)
			{
				const u32 z = static_cast<u32>(scan.p.F64[1]);
				z0 = VectorF::cast(VectorI(std::bit_cast<int>(z)));
			}
			else
			{
				const VectorF zbase = VectorF::broadcast64(&scan.p.z);
				z0 = zbase.add64(VectorF::f32to64(&local.d[skip].z.F32[0]));
				z1 = zbase.add64(VectorF::f32to64(&local.d[skip].z.F32[vlen / 2]));
			}
		}
	}

	if (has_framebuffer)
	{
		if (sel.edge)
		{
#if _M_SSE >= 0x501
			cov = GSVector8i::broadcast16(GSVector4i::cast(scan.p)).srl16<9>();
#else
			cov = GSVector4i::cast(scan.p).xxxxl().xxxx().srl16<9>();
#endif
		}

		if (sel.tfx != TFX_NONE)
		{
			if (sel.fst)
			{
				const VectorI vt = VectorI::broadcast128(GSVector4i(scan.t));

				const VectorI u = vt.xxxx() + VectorI::cast(local.d[skip].s);
				VectorI v = vt.yyyy();

				if (sel.prim != GS_SPRITE_CLASS || sel.mmin)
				{
					v += VectorI::cast(local.d[skip].t);
				}
				else if (sel.ltf)
				{
					vf = v.xxzzlh().srl16<12>();
				}

				s = VectorF::cast(u);
				t = VectorF::cast(v);
			}
			else
			{
#if _M_SSE >= 0x501
				s = GSVector8::broadcast32(&scan.t.x) + local.d[skip].s;
				t = GSVector8::broadcast32(&scan.t.y) + local.d[skip].t;
				q = GSVector8::broadcast32(&scan.t.z) + local.d[skip].q;
#else
				s = scan.t.xxxx() + local.d[skip].s;
				t = scan.t.yyyy() + local.d[skip].t;
				q = scan.t.zzzz() + local.d[skip].q;
#endif
			}
		}

		if (!(sel.tfx == TFX_DECAL && sel.tcc))
		{
			if (sel.iip)
			{
				GSVector4i c(scan.c);

				c = c.upl16(c.zwxy());

#if _M_SSE >= 0x501
				rbf = GSVector8i::broadcast32(&c.x).add16(local.d[skip].rb);
				gaf = GSVector8i::broadcast32(&c.z).add16(local.d[skip].ga);
#else
				rbf = c.xxxx().add16(local.d[skip].rb);
				gaf = c.zzzz().add16(local.d[skip].ga);
#endif
			}
			else
			{
				rbf = local.c.rb;
				gaf = local.c.ga;
			}
		}
	}

	while (1)
	{
		do
		{
			u32 fa = 0, za = 0;
			VectorI fd, zs, zd;
			VectorI fm, zm;
			VectorI rb, ga;

			// TestZ

			if (has_depth_buffer)
			{
				za = (fza_base->y + fza_offset->y) % HALF_VM_SIZE;

				if (sel.prim != GS_SPRITE_CLASS)
				{
					if (sel.zequal)
					{
						zs = VectorI::cast(z0);
					}
					else if (sel.zoverflow)
					{
						// SSE only has double to int32 conversion, no double to uint32
						// Work around this by subtracting 0x80000000 before converting, then adding it back after
						// Since we've subtracted 0x80000000, truncating now rounds up for numbers less than 0x80000000
						// So approximate the truncation by subtracting an extra (0.5 - ulp) and rounding instead
						const GSVector4i zl = z0.add64(VectorF::m_xc1e00000000fffff).f64toi32(false);
						const GSVector4i zh = z1.add64(VectorF::m_xc1e00000000fffff).f64toi32(false);
#if _M_SSE >= 0x501
						zs = GSVector8i(zl, zh);
#else
						zs = zl.upl64(zh);
#endif
						zs += VectorI::x80000000();
					}
					else
					{
#if _M_SSE >= 0x501
						zs = GSVector8i(z0.f64toi32(), z1.f64toi32());
#else
						zs = z0.f64toi32().upl64(z1.f64toi32());
#endif
					}

					if (sel.zclamp)
						zs = zs.min_u32(VectorI(std::bit_cast<int>(pixel32_bit_mask >> (static_cast<u32>(sel.zpsm) * 8u))));
				}
				else
				{
#if _M_SSE >= 0x501
					zs = std::bit_cast<int>(local.p.z);
#else
					zs = local.p.z;
#endif
				}

				if (sel.ztest)
				{
#if _M_SSE >= 0x501
					zd = GSVector8i::load(
						static_cast<u8*>(global.vm) + static_cast<std::ptrdiff_t>(za) * halfword_bytes, static_cast<u8*>(global.vm) + static_cast<std::ptrdiff_t>(za) * halfword_bytes + 16,
						static_cast<u8*>(global.vm) + static_cast<std::ptrdiff_t>(za) * halfword_bytes + 32, static_cast<u8*>(global.vm) + static_cast<std::ptrdiff_t>(za) * halfword_bytes + 48);
#else
					zd = GSVector4i::load(static_cast<u8*>(global.vm) + static_cast<std::ptrdiff_t>(za) * halfword_bytes, static_cast<u8*>(global.vm) + static_cast<std::ptrdiff_t>(za) * halfword_bytes + 16);
#endif

					VectorI zso = zs;
					VectorI zdo = zd;

					switch (sel.zpsm)
					{
						case GSLocalMemory::PSM_FMT_24:
							zdo = zdo.sll32<8>().srl32<8>();
							break;
						case GSLocalMemory::PSM_FMT_16:
							zdo = zdo.sll32<16>().srl32<16>();
							break;
						default:
							break;
					}

					if (sel.zpsm == GSLocalMemory::PSM_FMT_32)
					{
						zso -= VectorI::x80000000();
						zdo -= VectorI::x80000000();
					}

					switch (sel.ztst)
					{
						case ZTST_GEQUAL:
							test |= zso < zdo;
							break;
						case ZTST_GREATER:
							test |= zso <= zdo;
							break;
						default:
							break;
					}

					if (test.alltrue())
						break;
				}
			}

			// SampleTexture

			if (has_framebuffer && sel.tfx != TFX_NONE)
			{
				VectorI u, v, uv[2];
				VectorI lodi, lodf;
				VectorI minuv, maxuv;
				VectorI addr00, addr01, addr10, addr11;
				VectorI c00, c01, c10, c11;

				if (sel.mmin)
				{
					if (!sel.fst)
					{
						u = VectorI(s / q);
						v = VectorI(t / q);
					}
					else
					{
						u = VectorI::cast(s);
						v = VectorI::cast(t);
					}

					if (!sel.lcm)
					{
						const VectorF tmp = q.log2(3) * global.l + global.k; // (-log2(Q) * (1 << L) + K) * 0x10000

						VectorI lod = VectorI(tmp.sat(VectorF::zero(), global.mxl), false);

						if (sel.mmin == mipmap_round_mode) // round-off mode
						{
							lod += lod_rounding_bias;
						}

						lodi = lod.srl32<16>();

						if (sel.mmin == mipmap_trilinear_mode) // trilinear mode
						{
							lodf = lod.xxzzlh();
						}

						// shift u/v by (int)lod

#if _M_SSE >= 0x501
						u = u.srav32(lodi);
						v = v.srav32(lodi);

						uv[0] = u;
						uv[1] = v;

						const GSVector8i tmin = GSVector8i::broadcast128(global.t.min);
						const GSVector8i tminu = tmin.upl16().srlv32(lodi);
						const GSVector8i tminv = tmin.uph16().srlv32(lodi);

						const GSVector8i tmax = GSVector8i::broadcast128(global.t.max);
						const GSVector8i tmaxu = tmax.upl16().srlv32(lodi);
						const GSVector8i tmaxv = tmax.uph16().srlv32(lodi);

						minuv = tminu.pu32(tminv);
						maxuv = tmaxu.pu32(tmaxv);
#else
						const GSVector4i aabb = u.upl32(v);
						const GSVector4i ccdd = u.uph32(v);

						const GSVector4i aaxx = aabb.sra32(lodi.x);
						const GSVector4i xxbb = aabb.sra32(lodi.y);
						const GSVector4i ccxx = ccdd.sra32(lodi.z);
						const GSVector4i xxdd = ccdd.sra32(lodi.w);

						const GSVector4i acac = aaxx.upl32(ccxx);
						const GSVector4i bdbd = xxbb.uph32(xxdd);

						u = acac.upl32(bdbd);
						v = acac.uph32(bdbd);

						uv[0] = u;
						uv[1] = v;

						const GSVector4i minmax = global.t.minmax;

						GSVector4i v0 = minmax.srl16(lodi.x);
						const GSVector4i v1 = minmax.srl16(lodi.y);
						GSVector4i v2 = minmax.srl16(lodi.z);
						const GSVector4i v3 = minmax.srl16(lodi.w);

						v0 = v0.upl16(v1);
						v2 = v2.upl16(v3);

						minuv = v0.upl32(v2);
						maxuv = v0.uph32(v2);
#endif
					}
					else
					{
						lodi = global.lod.i;

#if _M_SSE >= 0x501
						u = u.srav32(lodi);
						v = v.srav32(lodi);
#else
						u = u.sra32(lodi.x);
						v = v.sra32(lodi.x);
#endif

						uv[0] = u;
						uv[1] = v;

						minuv = local.temp.uv_minmax[0];
						maxuv = local.temp.uv_minmax[1];
					}

					if (sel.ltf)
					{
						u -= texture_half_texel;
						v -= texture_half_texel;

						uf = u.xxzzlh().srl16<12>();
						vf = v.xxzzlh().srl16<12>();
					}

					VectorI uv0 = u.sra32<16>().ps32(v.sra32<16>());
					VectorI uv1 = uv0;

					{
						const VectorI repeat = (uv0 & minuv) | maxuv;
						const VectorI clamp = uv0.sat_i16(minuv, maxuv);

						uv0 = clamp.blend8(repeat, VectorI::broadcast128(global.t.mask));
					}

					if (sel.ltf)
					{
						uv1 = uv1.add16(VectorI::x0001());

						const VectorI repeat = (uv1 & minuv) | maxuv;
						const VectorI clamp = uv1.sat_i16(minuv, maxuv);

						uv1 = clamp.blend8(repeat, VectorI::broadcast128(global.t.mask));
					}

					const VectorI y0 = uv0.uph16() << (sel.tw + 3);
					const VectorI x0 = uv0.upl16();

					if (sel.ltf)
					{
						const VectorI y1 = uv1.uph16() << (sel.tw + 3);
						const VectorI x1 = uv1.upl16();

						addr00 = y0 + x0;
						addr01 = y0 + x1;
						addr10 = y1 + x0;
						addr11 = y1 + x1;

						if (sel.tlu)
						{
							for (int i = 0; i < vlen; i++)
							{
								const u8* tex = static_cast<const u8*>(global.tex[lodi.U32[i]]);

								c00.U32[i] = global.clut[tex[addr00.U32[i]]];
								c01.U32[i] = global.clut[tex[addr01.U32[i]]];
								c10.U32[i] = global.clut[tex[addr10.U32[i]]];
								c11.U32[i] = global.clut[tex[addr11.U32[i]]];
							}
						}
						else
						{
							for (int i = 0; i < vlen; i++)
							{
								const u32* tex = static_cast<const u32*>(global.tex[lodi.U32[i]]);

								c00.U32[i] = tex[addr00.U32[i]];
								c01.U32[i] = tex[addr01.U32[i]];
								c10.U32[i] = tex[addr10.U32[i]];
								c11.U32[i] = tex[addr11.U32[i]];
							}
						}

						VectorI rb00 = c00.sll16<8>().srl16<8>();
						VectorI ga00 = c00.srl16<8>();
						const VectorI rb01 = c01.sll16<8>().srl16<8>();
						const VectorI ga01 = c01.srl16<8>();

						rb00 = rb00.lerp16_4(rb01, uf);
						ga00 = ga00.lerp16_4(ga01, uf);

						VectorI rb10 = c10.sll16<8>().srl16<8>();
						VectorI ga10 = c10.srl16<8>();
						const VectorI rb11 = c11.sll16<8>().srl16<8>();
						const VectorI ga11 = c11.srl16<8>();

						rb10 = rb10.lerp16_4(rb11, uf);
						ga10 = ga10.lerp16_4(ga11, uf);

						rb = rb00.lerp16_4(rb10, vf);
						ga = ga00.lerp16_4(ga10, vf);
					}
					else
					{
						addr00 = y0 + x0;

						if (sel.tlu)
						{
							for (int i = 0; i < vlen; i++)
							{
								c00.U32[i] = global.clut[(static_cast<const u8*>(global.tex[lodi.U32[i]]))[addr00.U32[i]]];
							}
						}
						else
						{
							for (int i = 0; i < vlen; i++)
							{
								c00.U32[i] = (static_cast<const u32*>(global.tex[lodi.U32[i]]))[addr00.U32[i]];
							}
						}

						rb = c00.sll16<8>().srl16<8>();
						ga = c00.srl16<8>();
					}

					if (sel.mmin != mipmap_round_mode) // !round-off mode
					{
						VectorI rb2, ga2;

						lodi += VectorI::x00000001();

						u = uv[0].sra32<1>();
						v = uv[1].sra32<1>();

						minuv = minuv.srl16<1>();
						maxuv = maxuv.srl16<1>();

						if (sel.ltf)
						{
							u -= texture_half_texel;
							v -= texture_half_texel;

							uf = u.xxzzlh().srl16<12>();
							vf = v.xxzzlh().srl16<12>();
						}

						VectorI uv0 = u.sra32<16>().ps32(v.sra32<16>());
						VectorI uv1 = uv0;

						{
							const VectorI repeat = (uv0 & minuv) | maxuv;
							const VectorI clamp = uv0.sat_i16(minuv, maxuv);

							uv0 = clamp.blend8(repeat, VectorI::broadcast128(global.t.mask));
						}

						if (sel.ltf)
						{
							uv1 = uv1.add16(VectorI::x0001());

							const VectorI repeat = (uv1 & minuv) | maxuv;
							const VectorI clamp = uv1.sat_i16(minuv, maxuv);

							uv1 = clamp.blend8(repeat, VectorI::broadcast128(global.t.mask));
						}

						const VectorI y0 = uv0.uph16() << (sel.tw + 3);
						const VectorI x0 = uv0.upl16();

						if (sel.ltf)
						{
							const VectorI y1 = uv1.uph16() << (sel.tw + 3);
							const VectorI x1 = uv1.upl16();

							addr00 = y0 + x0;
							addr01 = y0 + x1;
							addr10 = y1 + x0;
							addr11 = y1 + x1;

							if (sel.tlu)
							{
								for (int i = 0; i < vlen; i++)
								{
									const u8* tex = static_cast<const u8*>(global.tex[lodi.U32[i]]);

									c00.U32[i] = global.clut[tex[addr00.U32[i]]];
									c01.U32[i] = global.clut[tex[addr01.U32[i]]];
									c10.U32[i] = global.clut[tex[addr10.U32[i]]];
									c11.U32[i] = global.clut[tex[addr11.U32[i]]];
								}
							}
							else
							{
								for (int i = 0; i < vlen; i++)
								{
									const u32* tex = static_cast<const u32*>(global.tex[lodi.U32[i]]);

									c00.U32[i] = tex[addr00.U32[i]];
									c01.U32[i] = tex[addr01.U32[i]];
									c10.U32[i] = tex[addr10.U32[i]];
									c11.U32[i] = tex[addr11.U32[i]];
								}
							}

							VectorI rb00 = c00.sll16<8>().srl16<8>();
							VectorI ga00 = c00.srl16<8>();
							const VectorI rb01 = c01.sll16<8>().srl16<8>();
							const VectorI ga01 = c01.srl16<8>();

							rb00 = rb00.lerp16_4(rb01, uf);
							ga00 = ga00.lerp16_4(ga01, uf);

							VectorI rb10 = c10.sll16<8>().srl16<8>();
							VectorI ga10 = c10.srl16<8>();
							const VectorI rb11 = c11.sll16<8>().srl16<8>();
							const VectorI ga11 = c11.srl16<8>();

							rb10 = rb10.lerp16_4(rb11, uf);
							ga10 = ga10.lerp16_4(ga11, uf);

							rb2 = rb00.lerp16_4(rb10, vf);
							ga2 = ga00.lerp16_4(ga10, vf);
						}
						else
						{
							addr00 = y0 + x0;

							if (sel.tlu)
							{
								for (int i = 0; i < vlen; i++)
								{
									c00.U32[i] = global.clut[(static_cast<const u8*>(global.tex[lodi.U32[i]]))[addr00.U32[i]]];
								}
							}
							else
							{
								for (int i = 0; i < vlen; i++)
								{
									c00.U32[i] = (static_cast<const u32*>(global.tex[lodi.U32[i]]))[addr00.U32[i]];
								}
							}

							rb2 = c00.sll16<8>().srl16<8>();
							ga2 = c00.srl16<8>();
						}

						if (sel.lcm)
							lodf = global.lod.f;

						lodf = lodf.srl16<1>();

						rb = rb.lerp16<0>(rb2, lodf);
						ga = ga.lerp16<0>(ga2, lodf);
					}
				}
				else
				{
					if (!sel.fst)
					{
						u = VectorI(s / q);
						v = VectorI(t / q);

						if (sel.ltf)
						{
							u -= texture_half_texel;
							v -= texture_half_texel;
						}
					}
					else
					{
						u = VectorI::cast(s);
						v = VectorI::cast(t);
					}

					if (sel.ltf)
					{
						uf = u.xxzzlh().srl16<12>();

						if (sel.prim != GS_SPRITE_CLASS)
						{
							vf = v.xxzzlh().srl16<12>();
						}
					}

					VectorI uv0 = u.sra32<16>().ps32(v.sra32<16>());
					VectorI uv1 = uv0;

					const VectorI tmin = VectorI::broadcast128(global.t.min);
					const VectorI tmax = VectorI::broadcast128(global.t.max);

					{
						const VectorI repeat = (uv0 & tmin) | tmax;
						const VectorI clamp = uv0.sat_i16(tmin, tmax);

						uv0 = clamp.blend8(repeat, VectorI::broadcast128(global.t.mask));
					}

					if (sel.ltf)
					{
						uv1 = uv1.add16(VectorI::x0001());

						const VectorI repeat = (uv1 & tmin) | tmax;
						const VectorI clamp = uv1.sat_i16(tmin, tmax);

						uv1 = clamp.blend8(repeat, VectorI::broadcast128(global.t.mask));
					}

					const VectorI y0 = uv0.uph16() << (sel.tw + 3);
					const VectorI x0 = uv0.upl16();

					if (sel.ltf)
					{
						const VectorI y1 = uv1.uph16() << (sel.tw + 3);
						const VectorI x1 = uv1.upl16();

						addr00 = y0 + x0;
						addr01 = y0 + x1;
						addr10 = y1 + x0;
						addr11 = y1 + x1;

						if (sel.tlu)
						{
							const u8* tex = static_cast<const u8*>(global.tex[0]);

							c00 = addr00.gather32_32(tex, global.clut);
							c01 = addr01.gather32_32(tex, global.clut);
							c10 = addr10.gather32_32(tex, global.clut);
							c11 = addr11.gather32_32(tex, global.clut);
						}
						else
						{
							const u32* tex = static_cast<const u32*>(global.tex[0]);

							c00 = addr00.gather32_32(tex);
							c01 = addr01.gather32_32(tex);
							c10 = addr10.gather32_32(tex);
							c11 = addr11.gather32_32(tex);
						}

						VectorI rb00 = c00.sll16<8>().srl16<8>();
						VectorI ga00 = c00.srl16<8>();
						const VectorI rb01 = c01.sll16<8>().srl16<8>();
						const VectorI ga01 = c01.srl16<8>();

						rb00 = rb00.lerp16_4(rb01, uf);
						ga00 = ga00.lerp16_4(ga01, uf);

						VectorI rb10 = c10.sll16<8>().srl16<8>();
						VectorI ga10 = c10.srl16<8>();
						const VectorI rb11 = c11.sll16<8>().srl16<8>();
						const VectorI ga11 = c11.srl16<8>();

						rb10 = rb10.lerp16_4(rb11, uf);
						ga10 = ga10.lerp16_4(ga11, uf);

						rb = rb00.lerp16_4(rb10, vf);
						ga = ga00.lerp16_4(ga10, vf);
					}
					else
					{
						addr00 = y0 + x0;

						if (sel.tlu)
						{
							c00 = addr00.gather32_32(static_cast<const u8*>(global.tex[0]), global.clut);
						}
						else
						{
							c00 = addr00.gather32_32(static_cast<const u32*>(global.tex[0]));
						}

						rb = c00.sll16<8>().srl16<8>();
						ga = c00.srl16<8>();
					}
				}
			}

			// AlphaTFX

			if (has_framebuffer)
			{
				switch (sel.tfx)
				{
					case TFX_MODULATE:
						ga = ga.modulate16<1>(gaf).clamp8();
						if (!sel.tcc)
							ga = ga.mix16(gaf.srl16<7>());
						break;
					case TFX_DECAL:
						if (!sel.tcc)
							ga = ga.mix16(gaf.srl16<7>());
						break;
					case TFX_HIGHLIGHT:
						ga = ga.mix16(!sel.tcc ? gaf.srl16<7>() : ga.addus8(gaf.srl16<7>()));
						break;
					case TFX_HIGHLIGHT2:
						if (!sel.tcc)
							ga = ga.mix16(gaf.srl16<7>());
						break;
					case TFX_NONE:
						ga = sel.iip ? gaf.srl16<7>() : gaf;
						break;
					default:
						break;
				}

				if (sel.aa1)
				{
					const VectorI x00800080(0x00800080);

					const VectorI a = sel.edge ? cov : x00800080;

					if (!sel.abe)
					{
						ga = ga.mix16(a);
					}
					else
					{
						ga = ga.blend8(a, ga.eq16(x00800080).srl32<16>().sll32<16>());
					}
				}
			}

			// ReadMask

			if (sel.fwrite)
			{
#if _M_SSE >= 0x501
				fm = std::bit_cast<int>(global.fm);
#else
				fm = global.fm;
#endif
			}

			if (sel.zwrite)
			{
#if _M_SSE >= 0x501
				zm = std::bit_cast<int>(global.zm);
#else
				zm = global.zm;
#endif
			}

			// TestAlpha

			if (!TestAlpha(test, GSScanlineWriteMasks<VectorI>{.framebuffer = fm, .depth = zm}, ga, global))
				break;

			// ColorTFX

			if (sel.fwrite)
			{
				VectorI af;

				switch (sel.tfx)
				{
					case TFX_MODULATE:
						rb = rb.modulate16<1>(rbf).clamp8();
						break;
					case TFX_DECAL:
						break;
					case TFX_HIGHLIGHT:
					case TFX_HIGHLIGHT2:
						af = gaf.yywwlh().srl16<7>();
						rb = rb.modulate16<1>(rbf).add16(af).clamp8();
						ga = ga.modulate16<1>(gaf).add16(af).clamp8().mix16(ga);
						break;
					case TFX_NONE:
						rb = sel.iip ? rbf.srl16<7>() : rbf;
						break;
					default:
						break;
				}
			}

			// Fog

			if (sel.fwrite && sel.fge)
			{
#if _M_SSE >= 0x501
				const GSVector8i fog = sel.prim != GS_SPRITE_CLASS ? f : GSVector8i::broadcast16(&local.p.f);

				const GSVector8i frb(static_cast<int>(global.frb));
				const GSVector8i fga(static_cast<int>(global.fga));
#else
				const GSVector4i fog = sel.prim != GS_SPRITE_CLASS ? f : local.p.f;

				const GSVector4i frb = global.frb;
				const GSVector4i fga = global.fga;
#endif

				rb = frb.lerp16<0>(rb, fog);
				ga = fga.lerp16<0>(ga, fog).mix16(ga);
			}

			// ReadFrame

			if (has_framebuffer)
			{
				fa = (fza_base->x + fza_offset->x) % HALF_VM_SIZE;

				if (sel.rfb)
				{
#if _M_SSE >= 0x501
					fd = GSVector8i::load(
						static_cast<u8*>(global.vm) + static_cast<std::ptrdiff_t>(fa) * halfword_bytes, static_cast<u8*>(global.vm) + static_cast<std::ptrdiff_t>(fa) * halfword_bytes + 16,
						static_cast<u8*>(global.vm) + static_cast<std::ptrdiff_t>(fa) * halfword_bytes + 32, static_cast<u8*>(global.vm) + static_cast<std::ptrdiff_t>(fa) * halfword_bytes + 48);
#else
					fd = GSVector4i::load(static_cast<u8*>(global.vm) + static_cast<std::ptrdiff_t>(fa) * halfword_bytes, static_cast<u8*>(global.vm) + static_cast<std::ptrdiff_t>(fa) * halfword_bytes + 16);
#endif
				}
			}

			// TestDestAlpha

			if (sel.date && (sel.fpsm == GSLocalMemory::PSM_FMT_32 || sel.fpsm == GSLocalMemory::PSM_FMT_16))
			{
				if (sel.datm)
				{
					if (sel.fpsm == GSLocalMemory::PSM_FMT_16)
					{
						// test |= fd.srl32(15) == VectorI::zero();
						test |= fd.sll32<16>().sra32<31>() == VectorI::zero();
					}
					else
					{
						test |= (~fd).sra32<31>();
					}
				}
				else
				{
					if (sel.fpsm == GSLocalMemory::PSM_FMT_16)
					{
						test |= fd.sll32<16>().sra32<31>(); // == VectorI::xffffffff();
					}
					else
					{
						test |= fd.sra32<31>();
					}
				}

				if (test.alltrue())
					break;
			}

			// WriteMask

			u32 fzm = 0;

			if (!sel.notest)
			{
				if (sel.fwrite)
				{
					fm |= test;
				}

				if (sel.zwrite)
				{
					zm |= test;
				}

				if (sel.fwrite && sel.zwrite)
				{
					fzm = ~static_cast<u32>((fm == VectorI::xffffffff()).ps32(zm == VectorI::xffffffff()).mask());
				}
				else if (sel.fwrite)
				{
					fzm = ~static_cast<u32>((fm == VectorI::xffffffff()).ps32().mask());
				}
				else if (sel.zwrite)
				{
					fzm = ~static_cast<u32>((zm == VectorI::xffffffff()).ps32().mask());
				}
			}

			// WriteZBuf

			if (sel.zwrite)
			{
				if (sel.ztest && sel.zpsm < GSLocalMemory::PSM_FMT_16)
				{
					zs = zs.blend8(zd, zm);
				}

				const bool fast = sel.ztest ? sel.zpsm < GSLocalMemory::PSM_FMT_16 : sel.zpsm == GSLocalMemory::PSM_FMT_32 && sel.notest;

				if (sel.notest)
				{
					if (fast)
					{
#if _M_SSE >= 0x501
						GSVector4i::storel(static_cast<u8*>(global.vm) + static_cast<std::ptrdiff_t>(za) * halfword_bytes, zs.extract<0>());
						GSVector4i::storeh(static_cast<u8*>(global.vm) + static_cast<std::ptrdiff_t>(za) * halfword_bytes + 16, zs.extract<0>());
						GSVector4i::storel(static_cast<u8*>(global.vm) + static_cast<std::ptrdiff_t>(za) * halfword_bytes + 32, zs.extract<1>());
						GSVector4i::storeh(static_cast<u8*>(global.vm) + static_cast<std::ptrdiff_t>(za) * halfword_bytes + 48, zs.extract<1>());
#else
						GSVector4i::storel(static_cast<u8*>(global.vm) + static_cast<std::ptrdiff_t>(za) * halfword_bytes, zs);
						GSVector4i::storeh(static_cast<u8*>(global.vm) + static_cast<std::ptrdiff_t>(za) * halfword_bytes + 16, zs);
#endif
					}
					else
					{
						WritePixel(zs, GSScanlinePixelTarget{.halfword_address = za, .lane = 0, .storage_format = sel.zpsm}, global);
						WritePixel(zs, GSScanlinePixelTarget{.halfword_address = za, .lane = 1, .storage_format = sel.zpsm}, global);
						WritePixel(zs, GSScanlinePixelTarget{.halfword_address = za, .lane = 2, .storage_format = sel.zpsm}, global);
						WritePixel(zs, GSScanlinePixelTarget{.halfword_address = za, .lane = 3, .storage_format = sel.zpsm}, global);
#if _M_SSE >= 0x501
						WritePixel(zs, GSScanlinePixelTarget{.halfword_address = za, .lane = 4, .storage_format = sel.zpsm}, global);
						WritePixel(zs, GSScanlinePixelTarget{.halfword_address = za, .lane = 5, .storage_format = sel.zpsm}, global);
						WritePixel(zs, GSScanlinePixelTarget{.halfword_address = za, .lane = 6, .storage_format = sel.zpsm}, global);
						WritePixel(zs, GSScanlinePixelTarget{.halfword_address = za, .lane = 7, .storage_format = sel.zpsm}, global);
#endif
					}
				}
				else
				{
					if (fast)
					{
#if _M_SSE >= 0x501
						if (fzm & (write_mask_layout.depth[0] | write_mask_layout.depth[1]))
							GSVector4i::storel(static_cast<u8*>(global.vm) + static_cast<std::ptrdiff_t>(za) * halfword_bytes, zs.extract<0>());
						if (fzm & (write_mask_layout.depth[2] | write_mask_layout.depth[3]))
							GSVector4i::storeh(static_cast<u8*>(global.vm) + static_cast<std::ptrdiff_t>(za) * halfword_bytes + 16, zs.extract<0>());
						if (fzm & (write_mask_layout.depth[4] | write_mask_layout.depth[5]))
							GSVector4i::storel(static_cast<u8*>(global.vm) + static_cast<std::ptrdiff_t>(za) * halfword_bytes + 32, zs.extract<1>());
						if (fzm & (write_mask_layout.depth[6] | write_mask_layout.depth[7]))
							GSVector4i::storeh(static_cast<u8*>(global.vm) + static_cast<std::ptrdiff_t>(za) * halfword_bytes + 48, zs.extract<1>());
#else
						if (fzm & (write_mask_layout.depth[0] | write_mask_layout.depth[1]))
							GSVector4i::storel(static_cast<u8*>(global.vm) + static_cast<std::ptrdiff_t>(za) * halfword_bytes, zs);
						if (fzm & (write_mask_layout.depth[2] | write_mask_layout.depth[3]))
							GSVector4i::storeh(static_cast<u8*>(global.vm) + static_cast<std::ptrdiff_t>(za) * halfword_bytes + 16, zs);
#endif
					}
					else
					{
						if (fzm & write_mask_layout.depth[0])
							WritePixel(zs, GSScanlinePixelTarget{.halfword_address = za, .lane = 0, .storage_format = sel.zpsm}, global);
						if (fzm & write_mask_layout.depth[1])
							WritePixel(zs, GSScanlinePixelTarget{.halfword_address = za, .lane = 1, .storage_format = sel.zpsm}, global);
						if (fzm & write_mask_layout.depth[2])
							WritePixel(zs, GSScanlinePixelTarget{.halfword_address = za, .lane = 2, .storage_format = sel.zpsm}, global);
						if (fzm & write_mask_layout.depth[3])
							WritePixel(zs, GSScanlinePixelTarget{.halfword_address = za, .lane = 3, .storage_format = sel.zpsm}, global);
#if _M_SSE >= 0x501
						if (fzm & write_mask_layout.depth[4])
							WritePixel(zs, GSScanlinePixelTarget{.halfword_address = za, .lane = 4, .storage_format = sel.zpsm}, global);
						if (fzm & write_mask_layout.depth[5])
							WritePixel(zs, GSScanlinePixelTarget{.halfword_address = za, .lane = 5, .storage_format = sel.zpsm}, global);
						if (fzm & write_mask_layout.depth[6])
							WritePixel(zs, GSScanlinePixelTarget{.halfword_address = za, .lane = 6, .storage_format = sel.zpsm}, global);
						if (fzm & write_mask_layout.depth[7])
							WritePixel(zs, GSScanlinePixelTarget{.halfword_address = za, .lane = 7, .storage_format = sel.zpsm}, global);
#endif
					}
				}
			}

			// AlphaBlend

			if (sel.fwrite && (sel.abe || sel.aa1))
			{
				const VectorI rbs = rb, gas = ga;
				VectorI rbd, gad, a, mask;

				if ((sel.aba != sel.abb && (sel.aba == ALPHA_ABD_CD || sel.abb == ALPHA_ABD_CD || sel.abc == ALPHA_C_AD)) || sel.abd == ALPHA_ABD_CD)
				{
					switch (sel.fpsm)
					{
						case GSLocalMemory::PSM_FMT_32:
						case GSLocalMemory::PSM_FMT_24:
							rbd = fd.sll16<8>().srl16<8>();
							gad = fd.srl16<8>();
							break;
						case GSLocalMemory::PSM_FMT_16:
							rbd = ((fd & std::bit_cast<int>(pixel16_blue_bits)) << 9) | ((fd & std::bit_cast<int>(pixel16_red_bits)) << 3);
							gad = ((fd & std::bit_cast<int>(pixel16_alpha_bit)) << 8) | ((fd & std::bit_cast<int>(pixel16_green_bits)) >> 2);
							break;
						default:
							break;
					}
				}

				if (sel.aba != sel.abb)
				{
					switch (sel.aba)
					{
						case ALPHA_ABD_CS:
							break;
						case ALPHA_ABD_CD:
							rb = rbd;
							break;
						case alpha_abd_zero:
							rb = VectorI::zero();
							break;
						default:
							break;
					}

					switch (sel.abb)
					{
						case ALPHA_ABD_CS:
							rb = rb.sub16(rbs);
							break;
						case ALPHA_ABD_CD:
							rb = rb.sub16(rbd);
							break;
						case alpha_abd_zero:
						default:
							break;
					}

					if (!(sel.fpsm == GSLocalMemory::PSM_FMT_24 && sel.abc == ALPHA_C_AD))
					{
						switch (sel.abc)
						{
							case ALPHA_C_AS:
								a = gas.yywwlh().sll16<7>();
								break;
							case ALPHA_C_AD:
								a = gad.yywwlh().sll16<7>();
								break;
							case ALPHA_C_FIX:
								a = global.afix;
								break;
							default:
								break;
						}

						rb = rb.modulate16<1>(a);
					}

					switch (sel.abd)
					{
						case ALPHA_ABD_CS:
							rb = rb.add16(rbs);
							break;
						case ALPHA_ABD_CD:
							rb = rb.add16(rbd);
							break;
						case alpha_abd_zero:
						default:
							break;
					}
				}
				else
				{
					switch (sel.abd)
					{
						case ALPHA_ABD_CS:
							break;
						case ALPHA_ABD_CD:
							rb = rbd;
							break;
						case alpha_abd_zero:
							rb = VectorI::zero();
							break;
						default:
							break;
					}
				}

				if (sel.pabe)
				{
					mask = (gas << 8).sra32<31>();

					rb = rbs.blend8(rb, mask);
				}

				if (sel.aba != sel.abb)
				{
					switch (sel.aba)
					{
						case ALPHA_ABD_CS:
							break;
						case ALPHA_ABD_CD:
							ga = gad;
							break;
						case alpha_abd_zero:
							ga = VectorI::zero();
							break;
						default:
							break;
					}

					switch (sel.abb)
					{
						case ALPHA_ABD_CS:
							ga = ga.sub16(gas);
							break;
						case ALPHA_ABD_CD:
							ga = ga.sub16(gad);
							break;
						case alpha_abd_zero:
						default:
							break;
					}

					if (!(sel.fpsm == GSLocalMemory::PSM_FMT_24 && sel.abc == ALPHA_C_AD))
					{
						ga = ga.modulate16<1>(a);
					}

					switch (sel.abd)
					{
						case ALPHA_ABD_CS:
							ga = ga.add16(gas);
							break;
						case ALPHA_ABD_CD:
							ga = ga.add16(gad);
							break;
						case alpha_abd_zero:
						default:
							break;
					}
				}
				else
				{
					switch (sel.abd)
					{
						case ALPHA_ABD_CS:
							break;
						case ALPHA_ABD_CD:
							ga = gad;
							break;
						case alpha_abd_zero:
							ga = VectorI::zero();
							break;
						default:
							break;
					}
				}

				if (sel.pabe)
				{
					ga = gas.blend8(ga, mask >> 16);
				}
				else
				{
					if (sel.fpsm != GSLocalMemory::PSM_FMT_24)
					{
						ga = ga.mix16(gas);
					}
				}
			}

			// WriteFrame

			if (sel.fwrite)
			{
				if (sel.fpsm == GSLocalMemory::PSM_FMT_16 && sel.dthe)
				{
					const u32 y = (static_cast<u32>(top) & 3u) << 1u;

					rb = rb.add16(VectorI::broadcast128(global.dimx[0 + y]));
					ga = ga.add16(VectorI::broadcast128(global.dimx[1 + y]));
				}

				if (sel.colclamp == 0)
				{
					rb &= VectorI::x00ff();
					ga &= VectorI::x00ff();
				}

				VectorI fs = rb.upl16(ga).pu16(rb.uph16(ga));

				if (sel.fba && sel.fpsm != GSLocalMemory::PSM_FMT_24)
				{
					fs |= VectorI::x80000000();
				}

				if (sel.fpsm == GSLocalMemory::PSM_FMT_16)
				{
					const VectorI rb = fs & std::bit_cast<int>(pixel32_red_high_bits | pixel32_blue_high_bits);
					const VectorI ga = fs & std::bit_cast<int>(pixel32_green_high_bits | pixel32_alpha_bit);

					fs = (ga >> 16) | (rb >> 9) | (ga >> 6) | (rb >> 3);
				}

				if (sel.rfb)
				{
					fs = fs.blend(fd, fm);
				}

				const bool fast = sel.rfb ? sel.fpsm < GSLocalMemory::PSM_FMT_16 : sel.fpsm == GSLocalMemory::PSM_FMT_32 && sel.notest;

				if (sel.notest)
				{
					if (fast)
					{
#if _M_SSE >= 0x501
						GSVector4i::storel(static_cast<u8*>(global.vm) + static_cast<std::ptrdiff_t>(fa) * halfword_bytes, fs.extract<0>());
						GSVector4i::storeh(static_cast<u8*>(global.vm) + static_cast<std::ptrdiff_t>(fa) * halfword_bytes + 16, fs.extract<0>());
						GSVector4i::storel(static_cast<u8*>(global.vm) + static_cast<std::ptrdiff_t>(fa) * halfword_bytes + 32, fs.extract<1>());
						GSVector4i::storeh(static_cast<u8*>(global.vm) + static_cast<std::ptrdiff_t>(fa) * halfword_bytes + 48, fs.extract<1>());
#else
						GSVector4i::storel(static_cast<u8*>(global.vm) + static_cast<std::ptrdiff_t>(fa) * halfword_bytes, fs);
						GSVector4i::storeh(static_cast<u8*>(global.vm) + static_cast<std::ptrdiff_t>(fa) * halfword_bytes + 16, fs);
#endif
					}
					else
					{
						WritePixel(fs, GSScanlinePixelTarget{.halfword_address = fa, .lane = 0, .storage_format = sel.fpsm}, global);
						WritePixel(fs, GSScanlinePixelTarget{.halfword_address = fa, .lane = 1, .storage_format = sel.fpsm}, global);
						WritePixel(fs, GSScanlinePixelTarget{.halfword_address = fa, .lane = 2, .storage_format = sel.fpsm}, global);
						WritePixel(fs, GSScanlinePixelTarget{.halfword_address = fa, .lane = 3, .storage_format = sel.fpsm}, global);
#if _M_SSE >= 0x501
						WritePixel(fs, GSScanlinePixelTarget{.halfword_address = fa, .lane = 4, .storage_format = sel.fpsm}, global);
						WritePixel(fs, GSScanlinePixelTarget{.halfword_address = fa, .lane = 5, .storage_format = sel.fpsm}, global);
						WritePixel(fs, GSScanlinePixelTarget{.halfword_address = fa, .lane = 6, .storage_format = sel.fpsm}, global);
						WritePixel(fs, GSScanlinePixelTarget{.halfword_address = fa, .lane = 7, .storage_format = sel.fpsm}, global);
#endif
					}
				}
				else
				{
					if (fast)
					{
#if _M_SSE >= 0x501
						if (fzm & (write_mask_layout.framebuffer[0] | write_mask_layout.framebuffer[1]))
							GSVector4i::storel(static_cast<u8*>(global.vm) + static_cast<std::ptrdiff_t>(fa) * halfword_bytes, fs.extract<0>());
						if (fzm & (write_mask_layout.framebuffer[2] | write_mask_layout.framebuffer[3]))
							GSVector4i::storeh(static_cast<u8*>(global.vm) + static_cast<std::ptrdiff_t>(fa) * halfword_bytes + 16, fs.extract<0>());
						if (fzm & (write_mask_layout.framebuffer[4] | write_mask_layout.framebuffer[5]))
							GSVector4i::storel(static_cast<u8*>(global.vm) + static_cast<std::ptrdiff_t>(fa) * halfword_bytes + 32, fs.extract<1>());
						if (fzm & (write_mask_layout.framebuffer[6] | write_mask_layout.framebuffer[7]))
							GSVector4i::storeh(static_cast<u8*>(global.vm) + static_cast<std::ptrdiff_t>(fa) * halfword_bytes + 48, fs.extract<1>());
#else
						if (fzm & (write_mask_layout.framebuffer[0] | write_mask_layout.framebuffer[1]))
							GSVector4i::storel(static_cast<u8*>(global.vm) + static_cast<std::ptrdiff_t>(fa) * halfword_bytes, fs);
						if (fzm & (write_mask_layout.framebuffer[2] | write_mask_layout.framebuffer[3]))
							GSVector4i::storeh(static_cast<u8*>(global.vm) + static_cast<std::ptrdiff_t>(fa) * halfword_bytes + 16, fs);
#endif
					}
					else
					{
						if (fzm & write_mask_layout.framebuffer[0])
							WritePixel(fs, GSScanlinePixelTarget{.halfword_address = fa, .lane = 0, .storage_format = sel.fpsm}, global);
						if (fzm & write_mask_layout.framebuffer[1])
							WritePixel(fs, GSScanlinePixelTarget{.halfword_address = fa, .lane = 1, .storage_format = sel.fpsm}, global);
						if (fzm & write_mask_layout.framebuffer[2])
							WritePixel(fs, GSScanlinePixelTarget{.halfword_address = fa, .lane = 2, .storage_format = sel.fpsm}, global);
						if (fzm & write_mask_layout.framebuffer[3])
							WritePixel(fs, GSScanlinePixelTarget{.halfword_address = fa, .lane = 3, .storage_format = sel.fpsm}, global);
#if _M_SSE >= 0x501
						if (fzm & write_mask_layout.framebuffer[4])
							WritePixel(fs, GSScanlinePixelTarget{.halfword_address = fa, .lane = 4, .storage_format = sel.fpsm}, global);
						if (fzm & write_mask_layout.framebuffer[5])
							WritePixel(fs, GSScanlinePixelTarget{.halfword_address = fa, .lane = 5, .storage_format = sel.fpsm}, global);
						if (fzm & write_mask_layout.framebuffer[6])
							WritePixel(fs, GSScanlinePixelTarget{.halfword_address = fa, .lane = 6, .storage_format = sel.fpsm}, global);
						if (fzm & write_mask_layout.framebuffer[7])
							WritePixel(fs, GSScanlinePixelTarget{.halfword_address = fa, .lane = 7, .storage_format = sel.fpsm}, global);
#endif
					}
				}
			}
		} while (0);

		if (sel.edge)
			break;

		if (steps <= 0)
			break;

		// Step

		steps -= vlen;

		fza_offset += vlen / 4;

		if (sel.prim != GS_SPRITE_CLASS)
		{
			if (has_depth_buffer && !sel.zequal)
			{
#if _M_SSE >= 0x501
				const GSVector8 add = GSVector8::broadcast64(&local.d8.p.z);
#else
				const GSVector4 add = local.d4.z;
#endif
				z0 = z0.add64(add);
				z1 = z1.add64(add);
			}

			if (sel.fwrite && sel.fge)
			{
#if _M_SSE >= 0x501
				f = f.add16(GSVector8i::broadcast16(&local.d8.p.f));
#else
				f = f.add16(local.d4.f);
#endif
			}
		}

		if (has_framebuffer)
		{
			if (sel.tfx != TFX_NONE)
			{
				if (sel.fst)
				{
					const VectorI stq = VectorI::cast(VectorF(LOCAL_STEP.stq));

					s = VectorF::cast(VectorI::cast(s) + stq.xxxx());

					if (sel.prim != GS_SPRITE_CLASS || sel.mmin)
					{
						t = VectorF::cast(VectorI::cast(t) + stq.yyyy());
					}
				}
				else
				{
					const VectorF stq(LOCAL_STEP.stq);

					s += stq.xxxx();
					t += stq.yyyy();
					q += stq.zzzz();
				}
			}
		}

		if (!(sel.tfx == TFX_DECAL && sel.tcc))
		{
			if (sel.iip)
			{
#if _M_SSE >= 0x501
				const GSVector8i c = GSVector8i::broadcast64(&local.d8.c);
#else
				const GSVector4i c = local.d4.c;
#endif
				rbf = rbf.add16(c.xxxx()).max_i16(VectorI::zero());
				gaf = gaf.add16(c.yyyy()).max_i16(VectorI::zero());
			}
		}

		if (!sel.notest)
		{
#if _M_SSE >= 0x501
			test = GSVector8i::i8to32(&g_const_256b.m_test[0 - std::min(steps, 0)]);
#else
			test = const_test[7 + std::min(steps, 0)];
#endif
		}
	}
}

void GSDrawScanline::CDrawEdge(int pixels, int left, int top, const GSVertexSW& scan, GSScanlineLocalData& local)
{
	GSScanlineSelector sel = local.gd->sel;
	sel.zwrite = 0;
	sel.edge = 1;
	CDrawScanline(ScanlineSpan{.pixels = pixels, .left = left, .top = top}, scan, local, sel);
}

template <class T, bool masked>
PCSX2_RELEASE_INLINE static void FillRect(const GSOffset& off, const GSVector4i& r, u32 c, u32 m, GSScanlineLocalData& local)
{
	if (r.x >= r.z)
		return;

	T* const vm = static_cast<T*>(GlobalFromLocal(local).vm);

	for (int y = r.y; y < r.w; y++)
	{
		const GSOffset::PAHelper pa = off.paMulti(0, y);

		for (int x = r.x; x < r.z; x++)
		{
			T& d = vm[pa.value(x)];
			d = static_cast<T>(!masked ? c : (c | (d & m)));
		}
	}
}

#if _M_SSE >= 0x501

template <class T, bool masked>
PCSX2_RELEASE_INLINE static void FillBlock(const GSOffset& off, const GSVector4i& r, const GSScanlineFillValues<GSVector8i> fill, GSScanlineLocalData& local)
{
	constexpr int block_width = 32 / static_cast<int>(sizeof(T));
	const GSVector8i& c = fill.color;
	const GSVector8i& m = fill.mask;
	if (r.x >= r.z)
		return;

	T* const vm = static_cast<T*>(GlobalFromLocal(local).vm);

	for (int y = r.y; y < r.w; y += 8)
	{
		for (int x = r.x; x < r.z; x += block_width)
		{
			GSVector8i* const RESTRICT p = reinterpret_cast<GSVector8i*>(&vm[off.pa(x, y)]);

			p[0] = !masked ? c : (c | (p[0] & m));
			p[1] = !masked ? c : (c | (p[1] & m));
			p[2] = !masked ? c : (c | (p[2] & m));
			p[3] = !masked ? c : (c | (p[3] & m));
			p[4] = !masked ? c : (c | (p[4] & m));
			p[5] = !masked ? c : (c | (p[5] & m));
			p[6] = !masked ? c : (c | (p[6] & m));
			p[7] = !masked ? c : (c | (p[7] & m));
		}
	}
}

#else

template <class T, bool masked>
PCSX2_RELEASE_INLINE static void FillBlock(const GSOffset& off, const GSVector4i& r, const GSScanlineFillValues<GSVector4i> fill, GSScanlineLocalData& local)
{
	constexpr int block_width = 32 / static_cast<int>(sizeof(T));
	const GSVector4i& c = fill.color;
	const GSVector4i& m = fill.mask;
	if (r.x >= r.z)
		return;

	T* const vm = static_cast<T*>(GlobalFromLocal(local).vm);

	for (int y = r.y; y < r.w; y += 8)
	{
		const GSOffset::PAHelper pa = off.paMulti(0, y);

		for (int x = r.x; x < r.z; x += block_width)
		{
			GSVector4i* const RESTRICT p = reinterpret_cast<GSVector4i*>(&vm[pa.value(x)]);

			for (int i = 0; i < 16; i += 4)
			{
				p[i + 0] = !masked ? c : (c | (p[i + 0] & m));
				p[i + 1] = !masked ? c : (c | (p[i + 1] & m));
				p[i + 2] = !masked ? c : (c | (p[i + 2] & m));
				p[i + 3] = !masked ? c : (c | (p[i + 3] & m));
			}
		}
	}
}

#endif

template <class T, bool masked>
PCSX2_RELEASE_INLINE static void DrawRectT(const GSOffset& off, const GSVector4i& r, u32 c, u32 m, GSScanlineLocalData& local)
{
	constexpr int block_width = 32 / static_cast<int>(sizeof(T));
	if (m == pixel32_bit_mask)
		return;

#if _M_SSE >= 0x501

	GSVector8i color(std::bit_cast<int>(c));
	GSVector8i mask(std::bit_cast<int>(m));

#else

	GSVector4i color(std::bit_cast<int>(c));
	GSVector4i mask(std::bit_cast<int>(m));

#endif

	if (sizeof(T) == sizeof(u16))
	{
		color = color.xxzzlh();
		mask = mask.xxzzlh();
		c = (c & pixel16_bit_mask) | (c << 16u);
		m = (m & pixel16_bit_mask) | (m << 16u);
	}

	color = color.andnot(mask);
	c = c & (~m);

	if (masked)
		pxAssert(mask.U32[0] != 0);

	const GSVector4i br = r.ralign<Align_Inside>(GSVector2i(block_width, 8));

	if (!br.rempty())
	{
		FillRect<T, masked>(off, GSVector4i(r.x, r.y, r.z, br.y), c, m, local);
		FillRect<T, masked>(off, GSVector4i(r.x, br.w, r.z, r.w), c, m, local);

		if (r.x < br.x || br.z < r.z)
		{
			FillRect<T, masked>(off, GSVector4i(r.x, br.y, br.x, br.w), c, m, local);
			FillRect<T, masked>(off, GSVector4i(br.z, br.y, r.z, br.w), c, m, local);
		}

		FillBlock<T, masked>(off, br, GSScanlineFillValues<VectorI>{.color = color, .mask = mask}, local);
	}
	else
	{
		FillRect<T, masked>(off, r, c, m, local);
	}
}

void GSDrawScanline::DrawRect(const GSVector4i& r, const GSVertexSW& v, GSScanlineLocalData& local)
{
	const GSScanlineGlobalData& global = GlobalFromLocal(local);
	pxAssert(r.y >= 0);
	pxAssert(r.w >= 0);

	// FIXME: sometimes the frame and z buffer may overlap, the outcome is undefined

	u32 m;

#if _M_SSE >= 0x501
	m = global.zm;
#else
	m = global.zm.U32[0];
#endif

	if (m != pixel32_bit_mask)
	{
		const u32 z = v.t.U32[3]; // (u32)v.p.z;

		if (global.sel.zpsm != GSLocalMemory::PSM_FMT_16)
		{
			if (m == 0)
			{
				DrawRectT<u32, false>(global.zbo, r, z, m, local);
			}
			else
			{
				DrawRectT<u32, true>(global.zbo, r, z, m, local);
			}
		}
		else
		{
			if ((m & pixel16_bit_mask) == 0)
			{
				DrawRectT<u16, false>(global.zbo, r, z, m, local);
			}
			else
			{
				DrawRectT<u16, true>(global.zbo, r, z, m, local);
			}
		}
	}

#if _M_SSE >= 0x501
	m = global.fm;
#else
	m = global.fm.U32[0];
#endif

	if (m != pixel32_bit_mask)
	{
		u32 c = (GSVector4i(v.c) >> 7).rgba32();

		if (global.sel.fba)
		{
			c |= pixel32_alpha_bit;
		}

		if (global.sel.fpsm != GSLocalMemory::PSM_FMT_16)
		{
			if (m == 0)
			{
				DrawRectT<u32, false>(global.fbo, r, c, m, local);
			}
			else
			{
				DrawRectT<u32, true>(global.fbo, r, c, m, local);
			}
		}
		else
		{
			c = ((c & pixel32_red_high_bits) >> 3u) | ((c & pixel32_green_high_bits) >> 6u) | ((c & pixel32_blue_high_bits) >> 9u) | ((c & pixel32_alpha_bit) >> 16u);

			if ((m & pixel16_bit_mask) == 0)
			{
				DrawRectT<u16, false>(global.fbo, r, c, m, local);
			}
			else
			{
				DrawRectT<u16, true>(global.fbo, r, c, m, local);
			}
		}
	}
}
