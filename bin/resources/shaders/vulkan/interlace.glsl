// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#ifdef VERTEX_SHADER

layout(location = 0) in vec4 a_pos;
layout(location = 1) in vec2 a_tex;

layout(location = 0) out vec2 v_tex;

void main()
{
	gl_Position = vec4(a_pos.x, -a_pos.y, a_pos.z, a_pos.w);
	v_tex = a_tex;
}

#endif

#ifdef FRAGMENT_SHADER

layout(location = 0) in vec2 v_tex;
layout(location = 0) out vec4 o_col0;

#ifdef ps_main5
layout(push_constant) uniform DirectField
{
	int rowBias;
	int displayHeight;
	uint background;
};
#else
layout(push_constant) uniform cb0
{
	vec4 ZrH;
};
#endif

layout(set = 0, binding = 0) uniform sampler2D samp0;


// Weave shader
#ifdef ps_main0
void ps_main0()
{
	const int idx   = int(ZrH.x);          // buffer index passed from CPU
	const int field = idx & 1;             // current field
	const int vpos  = int(gl_FragCoord.y * (ZrH.z * ZrH.y)); // native scanline at the pixel center

	if ((vpos & 1) == field)
		o_col0 = textureLod(samp0, v_tex, 0);
	else
		discard;
}
#endif


// Bob shader
#ifdef ps_main1
void ps_main1()
{
	o_col0 = textureLod(samp0, v_tex, 0);
}
#endif


// Blend shader
#ifdef ps_main2
void ps_main2()
{
	vec2 vstep = vec2(0.0f, ZrH.y);
	vec4 c0 = textureLod(samp0, v_tex - vstep, 0);
	vec4 c1 = textureLod(samp0, v_tex, 0);
	vec4 c2 = textureLod(samp0, v_tex + vstep, 0);

	o_col0 = (c0 + c1 * 2.0f + c2) / 4.0f;
}
#endif


// MAD shader - buffering
#ifdef ps_main3
void ps_main3()
{
	// The destination rectangle contains only the rows of this field.
	o_col0 = textureLod(samp0, v_tex, 0);
}
#endif


// Write the selected rows of a single display circuit into packed field history.
#ifdef ps_main5
void ps_main5()
{
	int row = 2 * int(gl_FragCoord.y) + rowBias;
	if (row < 0 || row >= displayHeight)
		o_col0 = unpackUnorm4x8(background);
	else
		o_col0 = texelFetch(samp0, ivec2(int(gl_FragCoord.x), row >> 1), 0);
}
#endif

// MAD shader - reconstruction
#ifdef ps_main4
int packedRow(int row, int height)
{
	return (row >> 1) + (row & 1) * ((height + 1) >> 1);
}

ivec3 historyRows(int bank, int outputRow, int height)
{
	// The device can clamp the double-height history texture at its size limit.
	if (height == 2 * int(ZrH.z))
	{
		return clamp(ivec3(outputRow + bank * int(ZrH.z)) + ivec3(-1, 0, 1), 0, height - 1);
	}
	float center = v_tex.y * 0.5f + float(bank) * 0.5f;
	float stepY = ZrH.y * 0.5f;
	return clamp(ivec3(floor(vec3(center - stepY, center, center + stepY) * float(height))), 0, height - 1);
}

void ps_main4()
{
	int idx = int(ZrH.x);
	int field = idx & 1;
	int bank = idx >> 1;
	int previousBank = ((idx + 3) & 3) >> 1;
	int row = int(gl_FragCoord.y);
	ivec2 size = textureSize(samp0, 0);
	int x = clamp(int(floor(v_tex.x * size.x)), 0, size.x - 1);
	ivec3 current = historyRows(bank, row, size.y);
	if ((row & 1) == field)
	{
		o_col0 = texelFetch(samp0, ivec2(x, packedRow(current.y, size.y)), 0);
		return;
	}
	if (ZrH.w < 0.0f)
	{
		int above = (row == 0) ? current.z : current.x;
		int below = (row == int(ZrH.z) - 1) ? current.x : current.z;
		o_col0 = 0.5f * (texelFetch(samp0, ivec2(x, packedRow(above, size.y)), 0) +
			texelFetch(samp0, ivec2(x, packedRow(below, size.y)), 0));
		return;
	}
	ivec3 previous = historyRows(previousBank, row, size.y);
	vec4 cn = texelFetch(samp0, ivec2(x, packedRow(previous.y, size.y)), 0);
	if (row == 0 || row == int(ZrH.z) - 1)
	{
		o_col0 = cn;
		return;
	}

	ivec3 older = historyRows(1 - bank, row, size.y);
	ivec3 oldest = historyRows(1 - previousBank, row, size.y);
	vec4 hn = texelFetch(samp0, ivec2(x, packedRow(current.x, size.y)), 0);
	vec4 ln = texelFetch(samp0, ivec2(x, packedRow(current.z, size.y)), 0);
	vec4 ho = texelFetch(samp0, ivec2(x, packedRow(older.x, size.y)), 0);
	vec4 lo = texelFetch(samp0, ivec2(x, packedRow(older.z, size.y)), 0);
	vec4 co = texelFetch(samp0, ivec2(x, packedRow(oldest.y, size.y)), 0);
	vec3 motion_thr = vec3(ZrH.w);
	vec3 mh = hn.rgb - ho.rgb; // high pixel motion
	vec3 mc = cn.rgb - co.rgb; // center pixel motion
	vec3 ml = ln.rgb - lo.rgb; // low pixel motion

	mh = max(mh, -mh) - motion_thr;
	mc = max(mc, -mc) - motion_thr;
	ml = max(ml, -ml) - motion_thr;

	#if 1 // use this code to evaluate each color motion separately
		float mh_max = max(max(mh.x, mh.y), mh.z);
		float mc_max = max(max(mc.x, mc.y), mc.z);
		float ml_max = max(max(ml.x, ml.y), ml.z);
	#else // use this code to evaluate average color motion
		float mh_max = mh.x + mh.y + mh.z;
		float mc_max = mc.x + mc.y + mc.z;
		float ml_max = ml.x + ml.y + ml.z;
	#endif

	{
		// missing line needs to be reconstructed
		if(((mh_max > 0.0f) || (ml_max > 0.0f)) || (mc_max > 0.0f))
			// high motion -> interpolate pixels above and below
			o_col0 = (hn + ln) / 2.0f;
		else
		{
			// Check if it's completely static first, we don't need to mess with any of that.
			if((mh_max != -motion_thr.x) || (ml_max != -motion_thr.x) || (mc_max != -motion_thr.x))
			{
				// Check the diff with the above and below lines, if the difference is smaller between the new high and low lines
				// compared to the new centre line and the high line (with some threshold of about 25 color steps), then reconstruct.
				vec3 mhln = hn.rgb - ln.rgb;
				vec3 mchn = hn.rgb - cn.rgb;

				mhln = max(mhln, -mhln) - motion_thr;
				mchn = max(mchn, -mchn) - motion_thr;

				float mhln_max = max(max(mhln.x, mhln.y), mhln.z);
				float mchn_max = max(max(mchn.x, mchn.y), mchn.z);

				// The new centre line is a fair chunk different from those surrounding it, so quite likely incorrect.
				if (mhln_max < 0.0f && mchn_max >= (mhln_max * 0.90f))
					o_col0 = (hn + ln) / 2.0f;
				else
					// low motion -> weave
					o_col0 = cn;
			}
			else
				// low motion -> weave
				o_col0 = cn;
		}
	}
}
#endif

#endif
