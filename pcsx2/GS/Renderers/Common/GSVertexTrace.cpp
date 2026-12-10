// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "GSVertexTrace.h"
#include "GS/GSState.h"

#include "common/Console.h"

#include <cstddef>

namespace
{
	constexpr u32 PositionEqualityShift = 16;
	constexpr u32 TextureEqualityShift = 20;
	constexpr int AntialiasCoverageAlpha = 128;
	constexpr double AccurateTextureCoordinateThreshold = 1e30;
	constexpr float TextureLodDivisor = 16.0f;
	constexpr int TextureLodLogarithmPrecision = 3;
} // namespace

GSVertexTrace::GSVertexTrace(const GSState& state)
	: m_state(state)
{
	MULTI_ISA_SELECT(GSVertexTracePopulateFunctions)(*this);
}

void GSVertexTrace::Update(const Input& input)
{
	if (input.indices.empty())
		return;

	m_primclass = input.primclass;

	const u32 iip = m_state.PRIM->IIP;
	const u32 tme = m_state.PRIM->TME;
	const u32 fst = m_state.PRIM->FST;
	const u32 color = !(m_state.PRIM->TME && m_state.m_context->TEX0.TFX == TFX_DECAL && m_state.m_context->TEX0.TCC);

	m_fmm[color][fst][tme][iip][input.primclass](*this, input);

	// Potential float overflow detected. Better uses the slower division instead
	// Note: If Q is too big, 1/Q will end up as 0. 1e30 is a random number
	// that feel big enough.
	if (!fst && !m_accurate_stq && m_min.t.z > AccurateTextureCoordinateThreshold)
	{
		Console.Warning("Vertex Trace: float overflow detected ! min %e max %e", m_min.t.z, m_max.t.z);
		m_accurate_stq = true;
	}

	// AA1: Set alpha min max to coverage 128 when there is no alpha blending.
	if (!m_state.PRIM->ABE && m_state.PRIM->AA1 && (m_primclass == GS_LINE_CLASS || m_primclass == GS_TRIANGLE_CLASS))
	{
		m_min.c.a = AntialiasCoverageAlpha;
		m_max.c.a = AntialiasCoverageAlpha;
	}

	m_eq.value = static_cast<u32>((m_min.c == m_max.c).mask()) | (static_cast<u32>((m_min.p == m_max.p).mask()) << PositionEqualityShift) | (static_cast<u32>((m_min.t == m_max.t).mask()) << TextureEqualityShift);

	m_alpha.valid = false;

	// I'm not sure of the cost. In doubt let's do it only when depth is enabled
	if (m_state.m_context->TEST.ZTE == 1 && m_state.m_context->TEST.ZTST > ZTST_ALWAYS)
	{
		CorrectDepthTrace(input.vertices);
	}

	if (tme)
	{
		const GIFRegTEX1& TEX1 = m_state.m_context->TEX1;

		m_filter.mmag = TEX1.IsMagLinear();
		m_filter.mmin = TEX1.IsMinLinear();

		if (TEX1.MXL == 0) // MXL == 0 => MMIN ignored, tested it on ps2
		{
			m_filter.linear = m_filter.mmag;
		}
		else
		{
			const float K = static_cast<float>(TEX1.K) / TextureLodDivisor;

			if (TEX1.LCM == 0 && m_state.PRIM->FST == 0) // FST == 1 => Q is not interpolated
			{
				// LOD = log2(1/|Q|) * (1 << L) + K

				GSVector4::storel(&m_lod, m_max.t.uph(m_min.t).log2(TextureLodLogarithmPrecision).neg() * static_cast<float>(1u << TEX1.L) + K);

				if (m_lod.x > m_lod.y)
				{
					const float tmp = m_lod.x;
					m_lod.x = m_lod.y;
					m_lod.y = tmp;
				}
			}
			else
			{
				m_lod.x = K;
				m_lod.y = K;
			}

			if (m_lod.y <= 0)
			{
				m_filter.linear = m_filter.mmag;
			}
			else if (m_lod.x > 0)
			{
				m_filter.linear = m_filter.mmin;
			}
			else
			{
				m_filter.linear = m_filter.mmag | m_filter.mmin;
			}
		}

		switch (GSConfig.TextureFiltering)
		{
			case BiFiltering::Nearest:
				m_filter.opt_linear = 0;
				break;

			case BiFiltering::Forced_But_Sprite:
				// Special case to reduce the number of glitch when upscaling is enabled
				m_filter.opt_linear = (m_primclass == GS_SPRITE_CLASS) ? m_filter.linear : 1;
				break;

			case BiFiltering::Forced:
				m_filter.opt_linear = 1;
				break;

			case BiFiltering::PS2:
			default:
				m_filter.opt_linear = m_filter.linear;
				break;
		}
	}
}

void GSVertexTrace::CorrectDepthTrace(const std::span<const GSVertex>& vertices)
{
	if (m_eq.z == 0)
		return;

	// FindMinMax isn't accurate for the depth value. Lsb bit is always 0.
	// The code below will check that depth value is really constant
	// and will update m_min/m_max/m_eq accordingly
	//
	// Really impact Xenosaga3
	//
	// Hopefully function is barely called so AVX/SSE will be useless here


	const GSVertex* RESTRICT const v = vertices.data();

	const std::size_t sprite_step = (m_primclass == GS_SPRITE_CLASS) ? 1u : 0u;

	u32 z = v[sprite_step].XYZ.Z;

	if ((z & 1u) != 0)
	{
		// Check that first bit is always 1
		for (std::size_t i = sprite_step; i < vertices.size(); i += (sprite_step + 1u))
		{
			z &= v[i].XYZ.Z;
		}
	}
	else
	{
		// Check that first bit is always 0
		for (std::size_t i = sprite_step; i < vertices.size(); i += (sprite_step + 1u))
		{
			z |= v[i].XYZ.Z;
		}
	}

	if (z == v[sprite_step].XYZ.Z)
	{
		m_eq.z = 1;
	}
	else
	{
		m_eq.z = 0;
	}
}
