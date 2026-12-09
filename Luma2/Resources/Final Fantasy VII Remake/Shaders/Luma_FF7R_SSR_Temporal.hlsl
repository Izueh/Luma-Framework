// Luma: ps_5_0 Luma_FF7R_SSR_Fused_A entry=resolve_a
// Luma: ps_5_0 Luma_FF7R_SSR_Fused_B entry=resolve_b

#include "Includes/Common.hlsl"

#include "Includes/SSRSpatial.hlsl"

#ifdef LUMA_TEXTURE_SPACE
Texture2D<float2> ff7r_ssr_velocity : register(t121, LUMA_TEXTURE_SPACE);
Texture2D<float4> ff7r_ssr_history_a : register(t122, LUMA_TEXTURE_SPACE);
Texture2D<float4> ff7r_ssr_surface_a : register(t123, LUMA_TEXTURE_SPACE);
Texture2D<float4> ff7r_ssr_history_b : register(t124, LUMA_TEXTURE_SPACE);
Texture2D<float4> ff7r_ssr_surface_b : register(t125, LUMA_TEXTURE_SPACE);
#else
Texture2D<float2> ff7r_ssr_velocity : register(t13);
Texture2D<float4> ff7r_ssr_history_a : register(t14);
Texture2D<float4> ff7r_ssr_surface_a : register(t15);
Texture2D<float4> ff7r_ssr_history_b : register(t16);
Texture2D<float4> ff7r_ssr_surface_b : register(t17);
#endif

cbuffer ReflectionView : register(b0)
{
   row_major float4x4 ClipToPrevClip : packoffset(c114);
   float4 Jitter : packoffset(c118);
   float2 ViewOrigin : packoffset(c121);
   float2 ViewSize : packoffset(c122);
   float PreExposure : packoffset(c128.x);
   float CameraCut : packoffset(c140.y);
}

// History tuning for the deterministic tracer (SSR_PS_0x5BF506F3): its hits are stable from frame to frame, so the
// history only has to smooth TAA jitter and can follow the current frame closely.
#ifndef FF7R_SSR_RETENTION
#define FF7R_SSR_RETENTION 0.88
#endif
// Width of the clip box around the 3x3 neighbourhood mean, in standard deviations.
#ifndef FF7R_SSR_CLIP_SIGMA
#define FF7R_SSR_CLIP_SIGMA 1.25
#endif

float2 OctWrap(float2 n)
{
   return (1.0f - abs(n.yx)) * (step(0.0f, n) * 2.0f - 1.0f);
}

// Two five-bit octahedral coordinates fit exactly into one FP16 channel.
float PackNormal(float3 n)
{
   n /= max(dot(abs(n), 1.0f), 1e-4f);
   float2 oct = n.z >= 0.0f ? n.xy : OctWrap(n.xy);
   float2 bits = round(saturate(oct * 0.5f + 0.5f) * 31.0f);
   return bits.x * 32.0f + bits.y;
}

float3 UnpackNormal(float encoded)
{
   float2 oct = float2(floor(encoded / 32.0f), fmod(encoded, 32.0f)) * (2.0f / 31.0f) - 1.0f;
   float3 n = float3(oct, 1.0f - dot(abs(oct), 1.0f));
   if (n.z < 0.0f)
      n.xy = OctWrap(n.xy);
   return normalize(n);
}

// Clip box of the raw reflection: mean +- FF7R_SSR_CLIP_SIGMA standard deviations over the 3x3 neighbourhood
// (variance clipping), widened to contain the current result.
void ReflectionRange(int2 pos, int2 view_size, float4 current, out float4 lower, out float4 upper)
{
   float4 m1 = 0.0f;
   float4 m2 = 0.0f;
   [unroll]
   for (int y = -1; y <= 1; ++y)
   {
      [unroll]
      for (int x = -1; x <= 1; ++x)
      {
         const float4 tap = SsrTex.Load(int3(clamp(pos + int2(x, y), 0, view_size - 1), 0));
         m1 += tap;
         m2 += tap * tap;
      }
   }
   m1 /= 9.0f;
   const float4 sigma = sqrt(max(m2 / 9.0f - m1 * m1, 0.0f));
   lower = min(m1 - FF7R_SSR_CLIP_SIGMA * sigma, current);
   upper = max(m1 + FF7R_SSR_CLIP_SIGMA * sigma, current);
}

void Resolve(float2 pixel_center, Texture2D<float4> history, Texture2D<float4> history_surface, out float4 resolved, out float4 surface_guide)
{
   int2 pos = int2(pixel_center);
   const float depth = DepthTex.Load(int3(pos, 0));
   const float roughness = GBufferBTex.Load(int3(pos, 0)).z;
   const float3 normal = DecodeWorldNormal(NormalTex.Load(int3(pos, 0)).xyz);
   float4 current;
   FilterSsr(pos, ViewSize, depth, roughness, normal, current);
   float exposure = max(PreExposure, 1e-4f);
   resolved = current;
   surface_guide = float4(PackNormal(normal), depth, roughness, exposure);

   if (LumaData.CustomData1 == 0 || CameraCut != 0 || any(ViewOrigin != 0) || depth <= 1e-6f || roughness < 0.08f)
      return;

   int2 view_size = int2(LumaData.CustomData2 & 0xffffu, LumaData.CustomData2 >> 16);
   if (any(abs(float2(view_size) - ViewSize) > 0.5f))
      return;

   // UE4's velocity encodes current minus previous unjittered NDC. Empty texels use camera motion from depth.
   float2 ndc = (pixel_center / float2(view_size)) * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f) - Jitter.xy;
   float4 previous_clip = mul(float4(ndc, depth, 1.0f), ClipToPrevClip);
   if (previous_clip.w <= 1e-4f || !all(isfinite(previous_clip)))
      return;
   float3 previous = previous_clip.xyz / previous_clip.w;
   float2 velocity = ff7r_ssr_velocity.Load(int3(pos, 0));
   if (any(velocity != 0.0f))
      previous.xy = ndc - (velocity - 32767.0f / 65535.0f) / (0.499f * 0.5f);
   float2 previous_pos = ((previous.xy + Jitter.zw) * float2(0.5f, -0.5f) + 0.5f) * float2(view_size) - 0.5f;
   if (previous.z <= 0.0f || previous.z > 1.0f || any(previous_pos < 0.0f) || any(previous_pos > view_size - 1))
      return;

   int2 base = int2(floor(previous_pos));
   float2 fraction = frac(previous_pos);
   float4 history_sum = 0.0f;
   float history_weight = 0.0f;
   [unroll]
   for (int y = 0; y < 2; ++y)
   {
      [unroll]
      for (int x = 0; x < 2; ++x)
      {
         int2 tap = min(base + int2(x, y), view_size - 1);
         float4 surface = history_surface.Load(int3(tap, 0));
         float relative_depth_error = abs(surface.y - previous.z) / max(previous.z, 1e-4f);
         if (surface.y <= 0.0f || relative_depth_error > 0.025f || abs(surface.z - roughness) > 0.12f ||
             dot(normal, UnpackNormal(surface.x)) < 0.92f)
            continue;
         float exposure_ratio = exposure / max(surface.w, 1e-4f);
         if (exposure_ratio < 0.5f || exposure_ratio > 2.0f)
            continue;
         float weight = (x ? fraction.x : 1.0f - fraction.x) * (y ? fraction.y : 1.0f - fraction.y);
         float4 sample = history.Load(int3(tap, 0));
         if (!all(isfinite(sample)))
            continue;
         sample.rgb *= exposure_ratio;
         history_sum += float4(max(sample.rgb, 0.0f), saturate(sample.a)) * weight;
         history_weight += weight;
      }
   }
   if (history_weight < 0.25f)
      return;

   float4 prior = history_sum / history_weight;
   float4 lower, upper;
   ReflectionRange(pos, view_size, current, lower, upper);
   // Hits are stable now, so a reflection that moved or went away is clipped out of the history at once (no trail).
   prior = clamp(prior, lower, upper);
   const float retention = FF7R_SSR_RETENTION * history_weight * smoothstep(0.08f, 0.22f, roughness);
   resolved = lerp(current, prior, retention);
}

void resolve_a(float4 sv_pos : SV_Position, out float4 resolved : SV_Target0, out float4 surface_guide : SV_Target1)
{
   Resolve(sv_pos.xy, ff7r_ssr_history_b, ff7r_ssr_surface_b, resolved, surface_guide);
}

void resolve_b(float4 sv_pos : SV_Position, out float4 resolved : SV_Target0, out float4 surface_guide : SV_Target1)
{
   Resolve(sv_pos.xy, ff7r_ssr_history_a, ff7r_ssr_surface_a, resolved, surface_guide);
}
