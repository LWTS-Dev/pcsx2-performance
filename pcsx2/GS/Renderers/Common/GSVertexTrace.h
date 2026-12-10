// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#pragma once

#include "GS/GSAlignedClass.h"
#include "GS/GSRegs.h"
#include "GS/GSVector.h"
#include "GS/MultiISA.h"
#include "GSVertex.h"

#include <span>

class GSState;
class GSVertexTrace;

MULTI_ISA_DEF(class GSVertexTraceFMM;)
MULTI_ISA_DEF(void GSVertexTracePopulateFunctions(GSVertexTrace& vt);)

class alignas(32) GSVertexTrace final : public GSAlignedClass<32>
{
	MULTI_ISA_FRIEND(GSVertexTraceFMM)

public:
	struct Input
	{
		const std::span<const GSVertex> vertices;
		const std::span<const u16> indices;
		const GS_PRIM_CLASS primclass;
	};

	struct Vertex
	{
		GSVector4i c;
		GSVector4 p, t;
	};
	struct VertexAlpha
	{
		int min, max;

		// Separate inference for depth if using AA1 coverage alpha, since edges don't write depth.
		int depth_min, depth_max;

		bool valid;
	};
	bool m_accurate_stq = false;

protected:
	const GSState& m_state;

	using FindMinMaxPtr = void (*)(GSVertexTrace& vt, const Input& input);

	FindMinMaxPtr m_fmm[2][2][2][2][4];

public:
	GS_PRIM_CLASS m_primclass = GS_INVALID_CLASS;

	Vertex m_min = {};
	Vertex m_max = {};
	VertexAlpha m_alpha = {}; // source alpha range after tfx, GSRenderer::GetAlphaMinMax() updates it

	union
	{
		u32 value;
		struct
		{
			u32 r : 4, g : 4, b : 4, a : 4, x : 1, y : 1, z : 1, f : 1, s : 1, t : 1, q : 1, _pad : 1;
		};
		struct
		{
			u32 rgba : 16, xyzf : 4, stq : 4;
		};
	} m_eq = {};

	union
	{
		struct
		{
			u32 s : 1;
			u32 t : 1;
			u32 _pad : 1;
			u32 q : 1;
			u32 _pad2 : 28;
		};
		u32 value;
	} nan = {};

	union
	{
		struct
		{
			u32 mmag : 1, mmin : 1, linear : 1, opt_linear : 1;
		};
	} m_filter = {};

	GSVector2 m_lod = {}; // x = min, y = max

public:
	explicit GSVertexTrace(const GSState& state);

	void Update(const Input& input);

	bool IsLinear() const { return m_filter.opt_linear; }
	bool IsRealLinear() const { return m_filter.linear; }

	void CorrectDepthTrace(const std::span<const GSVertex>& vertices);
};
