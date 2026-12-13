// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

// fg-exp: frame generation inputs (motion vectors / depth) and their debug views.
// Vertex layout is the utility one (GSVertexPT1): p = NDC xy + depth, t = motion in pixels,
// c.a = coverage: 1 matched draw, 0.75 camera-estimated draw, 0.625 HUD, 0.5 unmatched draw (zero motion),
// 0.25 camera-estimated background, 0 nothing (see GSMotionVectors::COVERAGE_*).

#if defined(VERTEX_SHADER)

struct VS_INPUT
{
	float4 p : POSITION;
	float2 t : TEXCOORD0;
	float4 c : COLOR;
};

struct VS_OUTPUT
{
	float4 p : SV_Position;
	float2 t : TEXCOORD0;
	float4 c : COLOR;
};

VS_OUTPUT vs_main(VS_INPUT input)
{
	VS_OUTPUT output;
	output.p = input.p;
	output.t = input.t;
	output.c = input.c;
	return output;
}

// Motion vector pass: vertices in GS framebuffer pixels (this frame and the previous one), mapped here.
struct VS_MOTION_INPUT
{
	float2 cur : POSITION;
	float2 prev : TEXCOORD0;
	float depth : TEXCOORD1;
	float4 c : COLOR;
};

cbuffer cb0 : register(b0)
{
	float4 MapNdc; // ndc = cur * xy + zw
	float4 MapPx;  // window pixels per GS pixel (xy)
};

VS_OUTPUT vs_motion(VS_MOTION_INPUT input)
{
	VS_OUTPUT output;
	output.p = float4(input.cur * MapNdc.xy + MapNdc.zw, input.depth, 1.0f);
	output.t = (input.prev - input.cur) * MapPx.xy;
	output.c = input.c;
	return output;
}

#endif // VERTEX_SHADER

#if defined(PIXEL_SHADER)

struct PS_INPUT
{
	float4 p : SV_Position;
	float2 t : TEXCOORD0;
	float4 c : COLOR;
};

cbuffer cb0 : register(b0)
{
	float4 Params; // x = motion vector debug scale (1 / pixels for full saturation)
	// ps_camera: camera model rows (h0 h1 h2 | tau) in GS framebuffer pixels, and window = gs * xy + zw.
	float4 CamRow0;
	float4 CamRow1;
	float4 CamRow2;
	float4 CamMap;
};

Texture2D Texture : register(t0);
SamplerState TextureSampler : register(s0);

// Motion vector pass: RG = motion (current -> previous) in window pixels, B = coverage, A = motion known
// (0 = unmatched geometry, like the cleared background: the hole filling below gives it a motion).
float4 ps_motion(PS_INPUT input) : SV_Target0
{
	// Per-pixel camera (red = 1, coverage below 1): t.x is the inverse depth rho, interpolated linearly on screen,
	// which is exact (1/w is affine in screen space). ps_camera turns it into a motion; z + 2 marks it.
	if (input.c.r > 0.99f && input.c.a < 0.99f)
		return float4(input.t.x, 0.0f, input.c.a + 2.0f, 1.0f);
	const float known = (input.c.a > 0.4375f && input.c.a < 0.5625f) ? 0.0f : 1.0f;
	return float4(input.t, input.c.a, known);
}

// ---- Hole filling (push-pull) ----
// Pixels without a motion (no geometry, or geometry not matched with the previous frame) would reach XeFG as
// static: in a racing game the road then stands still in the generated frames and jumps in the real ones (a
// double or triple image). A pyramid of the known motion is built down to 1x1, then pulled back up: each level
// keeps its known pixels and takes the coarser level where it has none. The blend state (src * (1 - dst.a) +
// dst) only touches holes. Needs proper testing: thin objects next to big unmatched surfaces.

// First level: 2x2 average of the known motion, premultiplied by its weight (A).
float4 ps_fill_down0(PS_INPUT input) : SV_Target0
{
	uint w, h;
	Texture.GetDimensions(w, h);
	const int2 base = int2(input.p.xy) * 2;
	float4 acc = float4(0.0f, 0.0f, 0.0f, 0.0f);
	[unroll] for (int j = 0; j < 2; j++)
	{
		[unroll] for (int i = 0; i < 2; i++)
		{
			const float4 m = Texture.Load(int3(min(base + int2(i, j), int2(w - 1, h - 1)), 0));
			const float k = (m.z >= 0.5625f && m.z < 0.6875f) ? 0.0f : m.w; // HUD: zero motion, not the scene's
			acc += float4(m.xy * k, 0.0f, k);
		}
	}
	return acc * 0.25f;
}

// Further levels: the bilinear sample at the center of a 2x2 block is its average.
float4 ps_fill_down(PS_INPUT input) : SV_Target0
{
	return Texture.Sample(TextureSampler, input.t);
}

// Pull: the coarser level, normalized (already pulled levels have A = 1), blended under the finer one.
float4 ps_fill_pull(PS_INPUT input) : SV_Target0
{
	const float4 c = Texture.Sample(TextureSampler, input.t);
	return float4(c.xy / max(c.w, 1e-4f), 0.0f, 1.0f);
}

// Last pull, into the motion texture: holes get the filled motion, coverage +0.25 (nothing -> "estimated
// background", unmatched -> "estimated geometry" in the debug views).
float4 ps_fill_apply(PS_INPUT input) : SV_Target0
{
	// Outside the game image (Params = its window rect, e.g. black side bars): zero motion and "nothing", so XeFG
	// doesn't drag the bars into the image or the image into the bars.
	if (any(input.p.xy < Params.xy) || any(input.p.xy >= Params.zw))
		return float4(0.0f, 0.0f, 0.0f, 1.0f);
	const float4 c = Texture.Sample(TextureSampler, input.t);
	return float4(c.xy / max(c.w, 1e-4f), 0.25f, 1.0f);
}

// Per-pixel camera motion: the plane + parallax model x_prev ~ H x + rho * tau (GSMotionVectors::CameraModel) on
// every pixel that carries a rho, instead of interpolating per-vertex motion across big near triangles (the road)
// or across a coarse background grid. Other pixels pass through. Needs proper testing with other games' Q.
float4 ps_camera(PS_INPUT input) : SV_Target0
{
	const float4 m = Texture.Load(int3(int2(input.p.xy), 0));
	if (m.z < 1.5f)
		return m;
	const float rho = m.x;
	const float3 fb = float3((input.p.xy - CamMap.zw) / CamMap.xy, 1.0f);
	const float w = dot(CamRow2.xyz, fb) + rho * CamRow2.w;
	if (abs(w) < 1e-6f)
		return float4(0.0f, 0.0f, m.z - 2.0f, 1.0f);
	const float2 prev = float2(dot(CamRow0.xyz, fb) + rho * CamRow0.w, dot(CamRow1.xyz, fb) + rho * CamRow1.w) / w;
	return float4(prev * CamMap.xy + CamMap.zw - input.p.xy, m.z - 2.0f, 1.0f);
}

// Copies the D32 depth buffer of the motion vector pass to an R32F color texture for XeFG.
float ps_depth_copy(PS_INPUT input) : SV_Target0
{
	return Texture.Sample(TextureSampler, input.t).r;
}

// Debug: the motion XeFG receives. Grey = static, red/green = motion along x/y (camera-estimated
// pixels included), magenta = geometry with no motion estimate, cyan = HUD, black = nothing drawn.
float4 ps_debug_motion(PS_INPUT input) : SV_Target0
{
	const float4 m = Texture.Sample(TextureSampler, input.t);
	if (m.z < 0.125f)
		return float4(0.0f, 0.0f, 0.0f, 1.0f);
	if (m.z > 0.4375f && m.z < 0.5625f)
		return float4(0.8f, 0.0f, 0.8f, 1.0f);
	if (m.z >= 0.5625f && m.z < 0.6875f)
		return float4(0.0f, 0.8f, 0.8f, 1.0f);
	const float2 v = clamp(m.xy * Params.x, -1.0f, 1.0f);
	return float4(0.5f + 0.5f * v.x, 0.5f + 0.5f * v.y, 0.5f, 1.0f);
}

// Debug: where each pixel's motion comes from, shaded by motion magnitude.
// Green = matched draw, yellow = camera-estimated draw, blue = camera-estimated background,
// magenta = unmatched (zero motion), cyan = HUD (zero motion), black = nothing.
float4 ps_debug_source(PS_INPUT input) : SV_Target0
{
	const float4 m = Texture.Sample(TextureSampler, input.t);
	float3 c;
	if (m.z < 0.125f)
		return float4(0.0f, 0.0f, 0.0f, 1.0f);
	else if (m.z < 0.375f)
		c = float3(0.15f, 0.35f, 1.0f);
	else if (m.z < 0.5625f)
		return float4(0.8f, 0.0f, 0.8f, 1.0f);
	else if (m.z < 0.6875f)
		return float4(0.0f, 0.8f, 0.8f, 1.0f);
	else if (m.z < 0.875f)
		c = float3(1.0f, 0.85f, 0.1f);
	else
		c = float3(0.1f, 0.9f, 0.2f);
	const float k = 0.35f + 0.65f * saturate(length(m.xy) * Params.x);
	return float4(c * k, 1.0f);
}

// Debug: normalized PS2 depth (bigger = closer), contrast-stretched.
float4 ps_debug_depth(PS_INPUT input) : SV_Target0
{
	const float d = Texture.Sample(TextureSampler, input.t).r;
	const float g = saturate(pow(saturate(d), 0.25f));
	return float4(g, g, g, 1.0f);
}

#endif // PIXEL_SHADER
