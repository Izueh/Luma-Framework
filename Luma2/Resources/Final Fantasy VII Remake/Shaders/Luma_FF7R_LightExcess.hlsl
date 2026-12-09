// Luma: ps_5_0 Luma_FF7R_LightExcess_Resolve_A entry=resolve_a
// Luma: ps_5_0 Luma_FF7R_LightExcess_Resolve_B entry=resolve_b

// Accumulates the light energy Luma_FF7R_SR_Cap took out of SR's input ("ff7r_light_excess_raw") into
// "ff7r_light_excess_a" / "_b" by frame parity, each reading the other as history. The raw excess is the aliased coverage of
// thin lights (17% per pixel between frames), which SR no longer smooths. The history is reprojected and capped by the current
// excess around the pixel, so a light that moved or got occluded leaves no trail.

#include "Includes/Common.hlsl"

#ifdef LUMA_TEXTURE_SPACE
Texture2D<float4> ff7r_light_excess_raw : register(t116, LUMA_TEXTURE_SPACE);
Texture2D<float4> ff7r_light_excess_a : register(t114, LUMA_TEXTURE_SPACE);
Texture2D<float4> ff7r_light_excess_b : register(t115, LUMA_TEXTURE_SPACE);
Texture2D<float2> scene_motion_vectors : register(t118, LUMA_TEXTURE_SPACE);
#else
Texture2D<float4> ff7r_light_excess_raw : register(t12);
Texture2D<float4> ff7r_light_excess_a : register(t13);
Texture2D<float4> ff7r_light_excess_b : register(t15);
Texture2D<float2> scene_motion_vectors : register(t14);
#endif

cbuffer ViewGlobals : register(b1)
{
   float CameraCut : packoffset(c140.y);
}

// Weight of the current frame (SR's own history weights are 0.04-0.1)
#ifndef FF7R_LIGHT_EXCESS_ALPHA
#define FF7R_LIGHT_EXCESS_ALPHA 0.1
#endif
// The cap's reach in render pixels: covers jitter (half a pixel) and thin geometry breaking up into dashes
#ifndef FF7R_LIGHT_EXCESS_CLAMP_RADIUS
#define FF7R_LIGHT_EXCESS_CLAMP_RADIUS 2
#endif

float3 LoadPrev(Texture2D<float4> history, int2 px, int2 size)
{
   return history.Load(int3(clamp(px, 0, size - 1), 0)).rgb;
}

float4 Resolve(float4 sv_pos, Texture2D<float4> history)
{
   // CustomData1: history valid. CustomData2: render size (x | y << 16).
   const int2 size = int2(LumaData.CustomData2 & 0xffffu, LumaData.CustomData2 >> 16);
   const int2 px = int2(sv_pos.xy);
   const float3 current = ff7r_light_excess_raw.Load(int3(px, 0)).rgb;
   if (LumaData.CustomData1 == 0 || CameraCut != 0)
      return float4(current, 0.0f);

   float3 cap = 0.0f;
   [unroll]
   for (int y = -FF7R_LIGHT_EXCESS_CLAMP_RADIUS; y <= FF7R_LIGHT_EXCESS_CLAMP_RADIUS; y++)
   {
      [unroll]
      for (int x = -FF7R_LIGHT_EXCESS_CLAMP_RADIUS; x <= FF7R_LIGHT_EXCESS_CLAMP_RADIUS; x++)
         cap = max(cap, ff7r_light_excess_raw.Load(int3(clamp(px + int2(x, y), 0, size - 1), 0)).rgb);
   }
   // Nothing bright around: no history to keep (most of the screen)
   if (all(cap <= 0.0f))
      return 0.0f;

   // Previous position in render pixels (Luma_MotionVec_UE4_Decode: previous = current + vector)
   const float2 prev_pos = sv_pos.xy + scene_motion_vectors.Load(int3(px, 0)).xy;
   if (any(prev_pos < 0.0f) || any(prev_pos >= float2(size)))
      return float4(current, 0.0f);
   const float2 p = prev_pos - 0.5f;
   const int2 i = int2(floor(p));
   const float2 f = p - float2(i);
   const float3 prev = lerp(lerp(LoadPrev(history, i, size), LoadPrev(history, i + int2(1, 0), size), f.x),
      lerp(LoadPrev(history, i + int2(0, 1), size), LoadPrev(history, i + int2(1, 1), size), f.x), f.y);

   return float4(lerp(min(prev, cap), current, FF7R_LIGHT_EXCESS_ALPHA), 0.0f);
}

float4 resolve_a(float4 sv_pos : SV_Position) : SV_Target0
{
   return Resolve(sv_pos, ff7r_light_excess_b);
}

float4 resolve_b(float4 sv_pos : SV_Position) : SV_Target0
{
   return Resolve(sv_pos, ff7r_light_excess_a);
}
