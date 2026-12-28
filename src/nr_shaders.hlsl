// NGX input packing, output composition and inspection views.
#if defined(PACK_COLOR_SDR_UNORM) || defined(PACK_WORK_SDR_UNORM) || defined(PACK_FRAME_UNORM) || defined(PACK_FRAME_MASK_UNORM)
#define UNORM_SOURCE 1
#endif
#if defined(PACK_COLOR_SDR_UNORM)
#define PACK_COLOR_SDR 1
#elif defined(PACK_WORK_SDR_UNORM)
#define PACK_WORK_SDR 1
#elif defined(PACK_FRAME_UNORM)
#define PACK_FRAME 1
#elif defined(PACK_FRAME_MASK_UNORM)
#define PACK_FRAME_MASK 1
#endif
#if defined(PACK_COLOR_SDR)
#define PACK_COLOR 1
#elif defined(PACK_WORK_SDR)
#define PACK_WORK 1
#elif defined(PACK_FRAME) || defined(PACK_FRAME_MASK)
#define PACK_GUIDES 1
#define PACK_COLOR_SDR 1
#define FUSED_PACK 1
#if defined(PACK_FRAME_MASK)
#define PACK_GUIDES_MASK 1
#endif
#elif defined(PACK_GUIDES_MASK)
#define PACK_GUIDES 1
#endif
#if defined(RESOLVE_PLAIN_NATIVE) || defined(RESOLVE_PLAIN_SCALED) || defined(INPLACE_PLAIN_SCALED)
#define NO_EYES 1
#endif
#if defined(STABILIZE_SCALED) || defined(INPLACE_STABILIZE) || defined(INPLACE_STABILIZE_SCALED)
#define STABILIZE 1
#endif
#if defined(INPLACE_SCALED) || defined(INPLACE_PLAIN_SCALED) || defined(INPLACE_STABILIZE) || defined(INPLACE_STABILIZE_SCALED)
#define INPLACE 1
#endif
#if defined(RESOLVE_SDR_SCALED) || defined(RESOLVE_PLAIN_SCALED) || defined(STABILIZE_SCALED) || defined(INPLACE_SCALED) || defined(INPLACE_PLAIN_SCALED) || defined(INPLACE_STABILIZE_SCALED)
#define SCALED_GRID 1
#endif
#if defined(RESOLVE_SDR_NATIVE) || defined(RESOLVE_SDR_SCALED) || defined(NO_EYES) || defined(STABILIZE) || defined(INPLACE)
#define NORMAL_SDR 1
#define RESOLVE 1
#endif
cbuffer params : register(b0)
{
	uint4 g_rect;         // active view origin (pack source or resolve destination), width, height
	uint4 g_guides;       // depth base x, base y, motion base x, base y
	uint4 g_sizes;        // depth width, height, model width, height
	uint4 g_motion_size;  // motion width, height, motion present, depth present
	float4 g_encoding;   // HDR white, motion-to-UV x, y, previous edit valid
	float4 g_motion_map; // depth sample offset UV, motion jitter correction UV
	uint4 g_modes;        // 0 HDR or 1 stored SDR, debug view, apply, compare
	float4 g_compare;     // split, swap, motion sample offset UV
	float4 g_mask_env;    // environment structure, tone, show groups, show estimate
	float4 g_mask_near;   // near structure, tone, enabled, log2 end distance
	float4 g_mask_far;    // far structure, tone, enabled, log2 start distance
	float4 g_mask_depth;  // feather, inverted depth, original eye weight (0..1, 2 preview), eye code in red
	uint4 g_guide_max;    // inclusive local maxima: depth x,y and motion x,y
};

#if defined(PACK_COLOR)
Texture2D<float4> g_image : register(t0);
RWTexture2D<float4> o_proxy : register(u0);
#elif defined(PACK_PRESENT_MASK)
Texture2D<float> g_depth : register(t0);
RWTexture2D<float4> o_mask : register(u0);
RWTexture2D<float> o_groups : register(u1);
#elif defined(PACK_GUIDES) || defined(CAPTURE_PRESENT) || defined(SPILL_PRESENT)
Texture2D<float> g_depth : register(t0);
Texture2D<float2> g_motion : register(t1);
RWTexture2D<float> o_depth : register(u0);
RWTexture2D<float2> o_motion : register(u1);
#if defined(SPILL_PRESENT)
Texture2D<uint> g_signs : register(t2);
#elif defined(CAPTURE_PRESENT)
RWTexture2D<float2> o_snapshot : register(u2);
RWTexture2D<uint> o_signs : register(u3);
#elif defined(FUSED_PACK)
Texture2D<float4> g_image : register(t2);
RWTexture2D<float4> o_proxy : register(u2);
#if defined(PACK_GUIDES_MASK)
RWTexture2D<float4> o_mask : register(u3);
RWTexture2D<float> o_groups : register(u4);
#endif
#elif defined(PACK_GUIDES_MASK)
RWTexture2D<float4> o_mask : register(u2);
RWTexture2D<float> o_groups : register(u3);
#endif
#elif defined(PACK_WORK)
Texture2D<float4> g_keep : register(t0);
RWTexture2D<float4> o_proxy : register(u0);
#elif defined(STATS)
Texture2D<float4> g_a : register(t0);
Texture2D<float4> g_b : register(t1);
Texture2D<float> g_near_depth : register(t2); // packed depth at the model's working size, for the near band
RWTexture2D<float> o_stats : register(u0);
cbuffer stats_params : register(b1)
{
	uint4 g_stats_a;
	uint4 g_stats_b;
	uint4 g_stats_mode;   // row, sRGB luminance, motion, near band only
	float4 g_stats_scale; // motion scale x, y; near band: log2 end distance, inverted depth
};
#elif defined(RESOLVE) || defined(RESOLVE_RGB) || defined(RESOLVE_RGB_VIEW)
#if defined(INPLACE)
RWTexture2D<float4> g_stage : register(u0);
#if defined(STABILIZE)
RWTexture2D<float4> o_edit : register(u1);
RWTexture2D<float> o_z : register(u2);
#endif
#else
Texture2D<float4> g_keep : register(t0);
#endif
Texture2D<float4> g_model : register(t1);
Texture2D<float4> g_proxy : register(t2);
Texture2D<float> g_groups : register(t3);
Texture2D<float4> g_probe : register(t4);
Texture2D<float4> g_eye_material : register(t5);
#endif

static const float3 kLuma = float3(0.2126, 0.7152, 0.0722);
bool Finite(float v) { return abs(v) <= 3.402823e38; }
bool Finite3(float3 v) { return Finite(v.x) && Finite(v.y) && Finite(v.z); }
float3 FiniteColor(float3 v)
{
	return float3(Finite(v.x) ? v.x : 0.0, Finite(v.y) ? v.y : 0.0, Finite(v.z) ? v.z : 0.0);
}
float3 Usable(float3 v) { return max(FiniteColor(v), 0.0); }
float3 LinearToSrgb(float3 v)
{
	v = saturate(v);
	return lerp(v * 12.92, 1.055 * pow(max(v, 1e-8), 1.0 / 2.4) - 0.055, step(0.0031308, v));
}
float3 SrgbToLinear(float3 v)
{
	v = saturate(v);
	return lerp(v / 12.92, pow((v + 0.055) / 1.055, 2.4), step(0.04045, v));
}
float3 Encode(float3 v)
{
#if defined(PACK_COLOR_SDR) || defined(PACK_WORK_SDR)
	return v;
#else
	return g_modes.x != 0 ? v : LinearToSrgb(v / g_encoding.x);
#endif
}
float3 Decode(float3 v)
{
#if defined(NORMAL_SDR)
	return v;
#else
	return g_modes.x != 0 ? v : SrgbToLinear(v) * g_encoding.x;
#endif
}

#if defined(PACK_COLOR) || defined(FUSED_PACK)
void PackColor(uint2 pixel)
{
	float4 c = g_image.Load(int3(g_rect.xy + pixel, 0));
#if !defined(UNORM_SOURCE)
	c.rgb = FiniteColor(c.rgb);
#endif
	o_proxy[pixel] = float4(Encode(c.rgb), c.a);
}
#endif
#if defined(PACK_COLOR)
[numthreads(8, 8, 1)]
void pack_color(uint3 id : SV_DispatchThreadID)
{
	if (any(id.xy >= g_rect.zw)) return;
	PackColor(id.xy);
}
#endif

#if defined(PACK_GUIDES_MASK)
void WriteMask(uint2 pixel, float d);
#endif

float2 PackMotion(float2 raw)
{
	float2 mv = raw * g_encoding.yz + g_motion_map.zw;
	return Finite(mv.x) && Finite(mv.y) ? mv : float2(0.0, 0.0);
}

#if defined(CAPTURE_PRESENT)
// Preserve just the D24 depth value. The scene stencil has no consumer here.
// On a one-to-one grid the shared depth target doubles as the snapshot.
// A late reset can change the motion correction, even the sign of a zero.
[numthreads(8, 8, 1)]
void capture_present(uint3 id : SV_DispatchThreadID)
{
	if (any(id.xy >= g_sizes.xy)) return;
	uint2 at = g_guides.xy + id.xy;
	o_depth[at] = g_depth.Load(int3(at, 0));
	if (g_motion_size.z != 0)
	{
		float2 raw = g_motion.Load(int3(id.xy, 0));
		if (g_motion_size.w != 0)
		{
			// With unit scale and no baked jitter, the only lost finite bits
			// are the signs of negative zeros. Invalid pairs always pack to +0.
			uint2 signs = asuint(raw) >> 31;
			o_signs[id.xy] = all(isfinite(raw)) ? signs.x | (signs.y << 1) : 0;
		}
		else o_snapshot[id.xy] = raw;
		o_motion[id.xy] = PackMotion(raw);
	}
}
#endif

#if defined(SPILL_PRESENT)
// Recover a source for the ordinary packer if another evaluation needs the
// model images first. A sanitized invalid pair remains (+0,+0) on repack.
[numthreads(8, 8, 1)]
void spill_present(uint3 id : SV_DispatchThreadID)
{
	if (any(id.xy >= g_sizes.xy)) return;
	int3 at = int3(id.xy, 0);
	uint signs = g_signs.Load(at);
	o_depth[id.xy] = g_depth.Load(at);
	o_motion[id.xy] = asfloat(asuint(g_motion.Load(at)) | uint2(signs << 31, (signs & 2) << 30));
}
#endif

#if defined(PACK_GUIDES)
// Lookup positions follow each guide's logical grid. A cropped texture can
// shorten the readable rectangle without changing the UV-to-texel scale.
[numthreads(8, 8, 1)]
void pack_guides(uint3 id : SV_DispatchThreadID)
{
	if (any(id.xy >= g_sizes.zw)) return;
#if defined(FUSED_PACK)
	PackColor(id.xy);
#endif
	float2 uv = (float2(id.xy) + 0.5) / float2(g_sizes.zw);
	float depth = 0.0;
	if (g_motion_size.w != 0)
	{
		int2 limit = int2(g_guide_max.xy);
		int2 at = clamp(int2(floor((uv + g_motion_map.xy) * float2(g_sizes.xy))), int2(0, 0), limit);
		// Invalid samples belong at the far plane, including on reversed-Z grids.
		float z = g_depth.Load(int3(int2(g_guides.xy) + at, 0));
		depth = isfinite(z) ? z : (g_mask_depth.y != 0.0 ? 0.0 : 1.0);
		o_depth[id.xy] = depth;
	}
	if (g_motion_size.z != 0)
	{
		int2 limit = int2(g_guide_max.zw);
		int2 at = clamp(int2(floor((uv + g_compare.zw) * float2(g_motion_size.xy))), int2(0, 0), limit);
		o_motion[id.xy] = PackMotion(g_motion.Load(int3(int2(g_guides.zw) + at, 0)));
	}
#if defined(PACK_GUIDES_MASK)
	WriteMask(id.xy, depth);
#endif
}
#endif

#if defined(PACK_WORK)
// Area sampling preserves the average of each input footprint.
[numthreads(8, 8, 1)]
void pack_work(uint3 id : SV_DispatchThreadID)
{
	if (any(id.xy >= g_sizes.zw)) return;
	float2 lo = float2(id.xy) * float2(g_rect.zw) / float2(g_sizes.zw);
	float2 hi = float2(id.xy + 1) * float2(g_rect.zw) / float2(g_sizes.zw);
	float3 acc = 0.0;
	// Keep the tap weights paired. Splitting them changes FP16 rounding on
	// NVIDIA through DXVK even with the same DXBC mul/mad accumulation.
	for (int y = (int)floor(lo.y); y < (int)ceil(hi.y); ++y)
	{
		int cy = int(g_rect.y) + clamp(y, 0, int(g_rect.w) - 1);
		for (int x = (int)floor(lo.x); x < (int)ceil(hi.x); ++x)
		{
			float2 weight = max(min(hi, float2(x + 1, y + 1)) - max(lo, float2(x, y)), 0.0);
			int cx = int(g_rect.x) + clamp(x, 0, int(g_rect.z) - 1);
			float3 color = g_keep.Load(int3(cx, cy, 0)).rgb;
#if !defined(UNORM_SOURCE)
			color = FiniteColor(color);
#endif
			acc += color * weight.x * weight.y;
		}
	}
	o_proxy[id.xy] = float4(Encode(acc / ((hi.x - lo.x) * (hi.y - lo.y))), 1.0);
}
#endif

#if defined(PACK_GUIDES_MASK) || defined(PACK_PRESENT_MASK)
// Use the very same R32 value sent to NGX, including the far-plane fallback.
void WriteMask(uint2 pixel, float d)
{
	float nearWeight = 0.0, farWeight = 0.0;
	[branch] if (g_motion_size.w != 0 && (g_mask_near.z != 0.0 || g_mask_far.z != 0.0))
	{
		d = Finite(d) ? d : 0.0;
		float dist = 1.0 / max(g_mask_depth.y != 0.0 ? d : 1.0 - d, 1e-6);
		float ld = log2(max(dist, 1.0));
		float feather = max(g_mask_depth.x, 1e-3);
		nearWeight = g_mask_near.z != 0.0 ? 1.0 - smoothstep(g_mask_near.w - feather, g_mask_near.w + feather, ld) : 0.0;
		farWeight = g_mask_far.z != 0.0 ? smoothstep(g_mask_far.w - feather, g_mask_far.w + feather, ld) : 0.0;
	}
	float2 v = lerp(lerp(g_mask_env.xy, g_mask_far.xy, farWeight), g_mask_near.xy, nearWeight);
	float group = 0.0, best = 1.0 - max(nearWeight, farWeight);
	if (farWeight > best) { best = farWeight; group = 2.0; }
	if (nearWeight > best) group = 1.0;
	o_mask[pixel] = float4(1.0, saturate(v.y), saturate(v.x), 1.0);
	if (g_mask_env.z != 0.0) o_groups[pixel] = group * 0.25;
}
#endif

#if defined(PACK_PRESENT_MASK)
// The guides are ready. Paint using the controls selected at presentation.
[numthreads(8, 8, 1)]
void pack_present_mask(uint3 id : SV_DispatchThreadID)
{
	if (any(id.xy >= g_sizes.zw)) return;
	WriteMask(id.xy, g_depth.Load(int3(id.xy, 0)));
}
#endif

#if defined(OUTPUT_VS)
float4 output_vs(uint id : SV_VertexID) : SV_Position
{
	float2 uv = float2((id << 1) & 2, id & 2);
	return float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
}
#endif

#if defined(RESOLVE_RGB)
// Native SDR, RGB write mask. A rejected pixel keeps all four stage channels.
float4 resolve_rgb(float4 position : SV_Position) : SV_Target
{
	float3 model = g_model.Load(int3(int2(position.xy) - int2(g_rect.xy), 0)).rgb;
	if (!Finite3(model)) discard;
	return float4(model, 0.0);
}
#endif

#if defined(RESOLVE) || defined(RESOLVE_RGB_VIEW)
// The normal SDR variants are selected after the working dimensions settle.
bool NativeGrid()
{
#if defined(SCALED_GRID)
	return false;
#elif defined(NORMAL_SDR)
	return true;
#else
	return all(g_rect.zw == g_sizes.zw);
#endif
}

float4 ReadScaled(Texture2D<float4> image, int2 pixel)
{
	if (NativeGrid())
	{
		return image.Load(int3(pixel, 0));
	}
	else
	{
		float2 p = (float2(pixel) + 0.5) * float2(g_sizes.zw) / float2(g_rect.zw) - 0.5;
		int2 lo = int2(floor(p)), top = int2(g_sizes.zw) - 1;
		float2 f = frac(p);
		float4 a = image.Load(int3(clamp(lo, int2(0, 0), top), 0));
		float4 b = image.Load(int3(clamp(lo + int2(1, 0), int2(0, 0), top), 0));
		float4 c = image.Load(int3(clamp(lo + int2(0, 1), int2(0, 0), top), 0));
		float4 d = image.Load(int3(clamp(lo + 1, int2(0, 0), top), 0));
		return lerp(lerp(a, b, f.x), lerp(c, d, f.x), f.y);
	}
}

#endif

#if defined(RESOLVE_RGB_VIEW)
// The write mask retains alpha. Rejected pixels and the original side of a
// wipe keep the stage RGB. The divider overrides both, even for invalid data.
float4 resolve_rgb_view(float4 position : SV_Position) : SV_Target
{
	float2 local = position.xy - float2(g_rect.xy);
	if (g_modes.w == 2)
	{
		float u = local.x / float(g_rect.z);
		if (abs(u - g_compare.x) < 1.0 / g_rect.z) return float4(1, 1, 1, 0);
		if ((u < g_compare.x) != (g_compare.y != 0.0)) discard;
	}
	int2 pixel = int2(local);
	if (g_modes.y == 1) return float4(ReadScaled(g_proxy, pixel).rgb, 0);
	float3 model = ReadScaled(g_model, pixel).rgb;
	if (g_modes.y == 3) return float4(saturate(0.5 + (model - ReadScaled(g_proxy, pixel).rgb) * 20.0), 0);
	if (!Finite3(model)) discard;
	return float4(model, 0);
}
#endif

#if defined(RESOLVE)
// The active iris shader selects either target 0 alpha or target 1 red.
// Decode each material before filtering. Blending codes can invent eyes.
float EyeCode(int2 texel)
{
	float4 material = g_eye_material.Load(int3(texel, 0));
	return g_mask_depth.w != 0.0 ? material.r : material.a;
}
float EyeCoverage(int2 pixel)
{
	float2 uv = (float2(pixel) + 0.5) / float2(g_rect.zw) + g_motion_map.xy;
	float2 pos = uv * float2(g_sizes.xy) - 0.5;
	int2 lo = int2(floor(pos));
	float2 f = frac(pos);
	// Clamp each axis once per endpoint, including at a cropped grid's edges.
	int2 top = int2(g_sizes.xy) - 1;
	int2 a = int2(g_guides.xy) + clamp(lo, 0, top);
	int2 b = int2(g_guides.xy) + clamp(lo + 1, 0, top);
	float4 codes = float4(EyeCode(a), EyeCode(int2(b.x, a.y)), EyeCode(int2(a.x, b.y)), EyeCode(b));
	float4 mask = round(codes * 255.0) == 47.0 ? 1.0 : 0.0;
	return lerp(lerp(mask.x, mask.y, f.x), lerp(mask.z, mask.w, f.x), f.y);
}

#if defined(STABILIZE)
// Only the SDR post-SR draw binds these. Read the original guide grids: the
// packed guides are at model resolution and no longer distinguish invalid data.
Texture2D<float> g_scene_depth : register(t6);
Texture2D<float2> g_scene_motion : register(t7);
Texture2D<float4> g_last_edit : register(t8);
Texture2D<float> g_last_depth : register(t9);
SamplerState g_linear : register(s0);

float SceneDepth(int2 at, int2 limit)
{
	float z = g_scene_depth.Load(int3(int2(g_guides.xy) + clamp(at, 0, limit), 0));
	return g_mask_depth.y != 0.0 ? z : 1.0 - z;
}

float3 Stabilize(int2 pixel, float3 base, float3 shown, out float4 nextEdit, out float nextDepth)
{
	float2 uv = (float2(pixel) + 0.5) / float2(g_rect.zw);
	int2 dmax = int2(g_guide_max.xy);
	int2 mmax = int2(g_guide_max.zw);
	int2 d = int2(floor((uv + g_motion_map.xy) * float2(g_sizes.xy)));
	int2 m = int2(floor((uv + g_compare.zw) * float2(g_motion_size.xy)));
	float z = SceneDepth(d, dmax);
	float2 mv = g_scene_motion.Load(int3(int2(g_guides.zw) + clamp(m, 0, mmax), 0)) * g_encoding.yz + g_motion_map.zw;
	float2 prev = uv + mv;
	float3 edit = shown - base;
	float light = dot(base, kLuma);
	// Signed RGB in RGBA8, with code 128 exactly zero. A large correction
	// bypasses history without imposing the storage range on the image.
	bool valid = all(d >= 0) && all(d <= dmax) && all(m >= 0) && all(m <= mmax) &&
		isfinite(z) && z >= 0 && z <= 1 && all(isfinite(mv)) && light >= 0 && light <= 1 &&
		any(edit != 0) && all(abs(edit) <= 127.0 / 512.0);
	bool jumped = false;
	[branch] if (g_encoding.w != 0 && valid && all(prev > 0) && all(prev < 1))
	{
		float4 old = g_last_edit.SampleLevel(g_linear, prev, 0);
		jumped = abs(old.a - light) >= 0.025;
		float4 around = float4(SceneDepth(d + int2(-1, 0), dmax), SceneDepth(d + int2(1, 0), dmax),
			SceneDepth(d + int2(0, -1), dmax), SceneDepth(d + int2(0, 1), dmax));
		// Check each contributing depth. Filtering the depths first could turn
		// two different surfaces (or the invalid sentinel) into a false match.
		float4 prior = g_last_depth.GatherRed(g_linear, prev);
		float tolerance = max(z * 0.04, 1e-6);
		if (!jumped && all(abs(around - z) < tolerance) && all(abs(prior - z) < tolerance))
		{
			float3 diff = (old.rgb * 255.0 - 128.0) / 512.0 - edit;
			float3 error = abs(diff);
			float trust = 1.0 - smoothstep(0.01, 0.04, max(error.r, max(error.g, error.b)));
			float weight = lerp(0.35, 0.15, saturate(length(mv * float2(g_rect.zw)) / 6.0));
			shown += weight * trust * diff;
		}
	}
	nextEdit = float4(((shown - base) * 512.0 + 128.0) / 255.0, light);
	// Keep the first frame after a flash out of the following frame too.
	nextDepth = valid && !jumped ? z : -1.0;
	return shown;
}

#endif

float4 ResolvePixel(float2 position, out float4 nextEdit, out float nextDepth)
{
	nextEdit = 0;
	nextDepth = -1;
	int2 pixel = int2(position);
#if !defined(NORMAL_SDR)
	float2 uv = position / float2(g_rect.zw);
	bool originalSide = false, divider = false, outside = false;
	if (g_modes.w == 1)
	{
		originalSide = (uv.x < 0.5) != (g_compare.y != 0.0);
		float2 p = float2(frac(uv.x * 2.0), (uv.y - 0.5) * 2.0 + 0.5);
		outside = any(p < 0.0) || any(p > 1.0);
		pixel = clamp(int2(p * float2(g_rect.zw)), int2(0, 0), int2(g_rect.zw) - 1);
		divider = abs(uv.x - 0.5) < 1.0 / g_rect.z;
	}
	else if (g_modes.w == 2)
	{
		originalSide = (uv.x < g_compare.x) != (g_compare.y != 0.0);
		divider = abs(uv.x - g_compare.x) < 1.0 / g_rect.z;
	}
#endif
#if defined(INPLACE)
	// Only pointwise composition is eligible. No thread reads another stage pixel.
	float4 original = g_stage[g_rect.xy + uint2(pixel)];
#else
	float4 original = g_keep.Load(int3(pixel, 0));
#endif
	float3 model = ReadScaled(g_model, pixel).rgb;
	float3 shown = Finite3(model) ? Decode(model) : original.rgb;
#if defined(NORMAL_SDR)
	[branch] if (!NativeGrid() && any(g_sizes.zw < g_rect.zw))
#else
	[branch] if (g_modes.x != 0 && g_modes.y == 0 && any(g_sizes.zw < g_rect.zw))
#endif
	{
		// Preserve full-size detail. The initial proxy and final pass share a grid,
		// so their filtered difference carries the entire chain's edit once.
		float3 edit = model - ReadScaled(g_proxy, pixel).rgb;
		shown = Finite3(edit) ? original.rgb + edit : original.rgb;
	}
#if defined(STABILIZE)
	// History holds the final chain edit before eye protection and the wipe.
	shown = Stabilize(pixel, original.rgb, shown, nextEdit, nextDepth);
#endif
#if !defined(NORMAL_SDR)
	if (g_modes.y == 1) shown = Decode(ReadScaled(g_proxy, pixel).rgb);
	if (g_modes.y == 3) shown = saturate(0.5 + (model - ReadScaled(g_proxy, pixel).rgb) * 20.0);
	if (g_mask_env.z != 0.0)
	{
		int2 at = min(int2((float2(pixel) + 0.5) * float2(g_sizes.zw) / float2(g_rect.zw)), int2(g_sizes.zw) - 1);
		float group = g_groups.Load(int3(at, 0)) * 4.0;
		if (group > 0.5) shown = lerp(shown, group > 1.5 ? float3(0.65, 0.25, 1.0) : float3(0.2, 0.55, 1.0), 0.45);
	}
	if (g_mask_env.w != 0.0)
	{
		float weight = saturate(dot(abs(ReadScaled(g_probe, pixel).rgb - model), kLuma) * 12.0);
		shown = lerp(shown, float3(1.0, 0.1, 0.1), weight * 0.7);
	}
#endif
#if !defined(NO_EYES)
	[branch] if (g_mask_depth.z != 0.0)
	{
		float coverage = EyeCoverage(pixel);
#if !defined(NORMAL_SDR)
		if (g_mask_depth.z == 2.0) shown = lerp(original.rgb * 0.25, float3(1.0, 0.05, 0.55), coverage);
		else
#endif
			shown = lerp(shown, original.rgb, coverage * g_mask_depth.z);
	}
#endif
#if !defined(NORMAL_SDR)
	if (originalSide) shown = original.rgb;
	if (outside) shown = 0.0;
	if (divider) shown = 1.0;
#elif defined(STABILIZE) || defined(INPLACE)
	if (g_modes.w == 2)
	{
		float u = position.x / float(g_rect.z);
		if ((u < g_compare.x) != (g_compare.y != 0.0)) shown = original.rgb;
		if (abs(u - g_compare.x) < 1.0 / g_rect.z) shown = 1.0;
	}
#endif
	return float4(shown, original.a);
}

#if defined(INPLACE)
[numthreads(8, 8, 1)]
void resolve_inplace(uint3 id : SV_DispatchThreadID)
{
	if (any(id.xy >= g_rect.zw)) return;
	float4 edit;
	float z;
	float4 result;
#if !defined(STABILIZE) && !defined(SCALED_GRID)
	// Apply off on FP16: finite halves and infinities round-trip exactly.
	// Keep the typed store for pixels with NaNs so the device handles them.
	[branch] if (!g_modes.z)
	{
		result = g_stage[g_rect.xy + id.xy];
		if (!any(isnan(result))) return;
	}
	else
#endif
		result = ResolvePixel(float2(id.xy) + 0.5, edit, z);
	g_stage[g_rect.xy + id.xy] = result;
#if defined(STABILIZE)
	// Match the RTV's NaN-to-zero UNORM conversion on storage images too.
	o_edit[id.xy] = isnan(edit) ? 0.0 : edit;
	o_z[id.xy] = z;
#endif
}
#elif defined(STABILIZE)
float4 resolve(float4 position : SV_Position, out float4 nextEdit : SV_Target1, out float nextDepth : SV_Target2) : SV_Target0
{
	return ResolvePixel(position.xy - float2(g_rect.xy), nextEdit, nextDepth);
}
#else
float4 resolve(float4 position : SV_Position) : SV_Target
{
	float4 edit;
	float z;
	float2 local = position.xy - float2(g_rect.xy);
#if !defined(NORMAL_SDR)
	if (g_modes.z == 0) return g_keep.Load(int3(int2(local), 0));
#endif
	return ResolvePixel(local, edit, z);
}
#endif
#endif

#if defined(STATS)
groupshared float4 s_acc[64];
groupshared float s_top[64];
[numthreads(64, 1, 1)]
void stats(uint3 tid : SV_GroupThreadID)
{
	uint t = tid.x;
	float4 acc = 0.0;
	float top = 0.0;
	for (uint i = t; i < 2304; i += 64)
	{
		float2 uv = (float2((float)(i & 63), (float)(i >> 6)) + 0.5) / float2(64.0, 36.0);
		int2 pa = int2(g_stats_a.xy) + min(int2(uv * float2(g_stats_a.zw)), int2(g_stats_a.zw) - 1);
		float4 a = g_a.Load(int3(pa, 0));
		if (g_stats_mode.z != 0)
		{
			float2 mv = float2(Finite(a.x) ? a.x : 0.0, Finite(a.y) ? a.y : 0.0) * g_stats_scale.xy;
			float len = length(mv);
			acc.x += len;
			top = max(top, len);
		}
		else
		{
			bool use = true;
			if (g_stats_mode.w != 0)
			{
				// Near band: pixels closer than the developer mask's near distance, the character in third person and gpose
				uint dw, dh;
				g_near_depth.GetDimensions(dw, dh);
				use = dw != 0 && dh != 0;
				if (use)
				{
					float z = g_near_depth.Load(int3(min(int2(uv * float2(dw, dh)), int2(dw, dh) - 1), 0));
					z = Finite(z) ? z : 0.0;
					float dist = g_stats_scale.w != 0.0 ? 1.0 / max(z, 1e-6) : 1.0 / max(1.0 - z, 1e-6);
					use = log2(max(dist, 1.0)) < g_stats_scale.z;
				}
			}
			if (use)
			{
				int2 pb = int2(g_stats_b.xy) + min(int2(uv * float2(g_stats_b.zw)), int2(g_stats_b.zw) - 1);
				float3 ca = Usable(a.rgb), cb = Usable(g_b.Load(int3(pb, 0)).rgb);
				if (g_stats_mode.y != 0) { ca = SrgbToLinear(ca); cb = SrgbToLinear(cb); }
				float ya = dot(ca, kLuma), yb = dot(cb, kLuma);
				float d = log2((yb + 1e-4) / (ya + 1e-4));
				acc += float4(ya, yb, d, abs(d));
				top += 1.0; // sample count in this mode
			}
		}
	}
	s_acc[t] = acc;
	s_top[t] = top;
	GroupMemoryBarrierWithGroupSync();
	if (t != 0) return;
	float4 total = 0.0;
	float peak = 0.0, count = 0.0;
	for (uint k = 0; k < 64; ++k) { total += s_acc[k]; peak = max(peak, s_top[k]); count += s_top[k]; }
	const bool motion = g_stats_mode.z != 0;
	float4 mean = total / (motion ? 2304.0 : max(count, 1.0));
	uint row = g_stats_mode.x;
	o_stats[uint2(0, row)] = mean.x;
	o_stats[uint2(1, row)] = mean.y;
	o_stats[uint2(2, row)] = mean.z;
	o_stats[uint2(3, row)] = mean.w;
	o_stats[uint2(4, row)] = motion ? peak : 0.0;
	o_stats[uint2(5, row)] = motion ? 1.0 : count / 2304.0; // share of the sampled pixels
}
#endif
