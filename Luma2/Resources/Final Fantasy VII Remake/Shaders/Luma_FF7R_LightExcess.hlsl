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

RWTexture2D<float4> output : register(u0);

// Weight of the current frame (SR's own history weights are 0.04-0.1)
#ifndef FF7R_LIGHT_EXCESS_ALPHA
#define FF7R_LIGHT_EXCESS_ALPHA 0.1
#endif
// The cap's reach in render pixels: covers jitter (half a pixel) and thin geometry breaking up into dashes
#ifndef FF7R_LIGHT_EXCESS_CLAMP_RADIUS
#define FF7R_LIGHT_EXCESS_CLAMP_RADIUS 2
#endif

#define TILE 8
#define RADIUS FF7R_LIGHT_EXCESS_CLAMP_RADIUS
#define APRON (TILE + 2 * RADIUS)

// The group's excess with the cap's reach around it, then its maximum over each row's reach
groupshared float3 excess_tile[APRON * APRON];
groupshared float3 row_max[APRON * TILE];
groupshared uint any_excess;

float3 LoadPrev(Texture2D<float4> history, int2 px, int2 size)
{
   return history.Load(int3(clamp(px, 0, size - 1), 0)).rgb;
}

void Resolve(uint2 group, uint2 thread, uint index, Texture2D<float4> history)
{
   // CustomData1: history valid (none after a camera cut). CustomData2: render size (x | y << 16).
   const int2 size = int2(LumaData.CustomData2 & 0xffffu, LumaData.CustomData2 >> 16);
   const int2 origin = int2(group * TILE) - RADIUS;
   if (index == 0)
      any_excess = 0;
   GroupMemoryBarrierWithGroupSync();
   for (uint i = index; i < APRON * APRON; i += TILE * TILE)
   {
      const float3 excess = ff7r_light_excess_raw.Load(int3(clamp(origin + int2(i % APRON, i / APRON), 0, size - 1), 0)).rgb;
      excess_tile[i] = excess;
      if (any(excess > 0.0f))
         InterlockedOr(any_excess, 1u);
   }
   GroupMemoryBarrierWithGroupSync();

   const int2 px = int2(group * TILE + thread);
   const bool inside = all(px < size);
   // Nothing bright around the group: no history to keep (most of the screen)
   if (any_excess == 0)
   {
      if (inside)
         output[px] = 0.0f;
      return;
   }

   for (uint j = index; j < APRON * TILE; j += TILE * TILE)
   {
      const uint row = j / TILE;
      float3 m = 0.0f;
      [unroll]
      for (uint k = 0; k <= 2 * RADIUS; k++)
         m = max(m, excess_tile[row * APRON + j % TILE + k]);
      row_max[j] = m;
   }
   GroupMemoryBarrierWithGroupSync();
   if (!inside)
      return;

   const float3 current = excess_tile[(thread.y + RADIUS) * APRON + thread.x + RADIUS];
   if (LumaData.CustomData1 == 0)
   {
      output[px] = float4(current, 0.0f);
      return;
   }
   float3 cap = 0.0f;
   [unroll]
   for (uint k = 0; k <= 2 * RADIUS; k++)
      cap = max(cap, row_max[(thread.y + k) * TILE + thread.x]);
   if (all(cap <= 0.0f))
   {
      output[px] = 0.0f;
      return;
   }

   // Previous position in render pixels (Luma_MotionVec_UE4_Decode: previous = current + vector)
   const float2 prev_pos = float2(px) + 0.5f + scene_motion_vectors.Load(int3(px, 0)).xy;
   if (any(prev_pos < 0.0f) || any(prev_pos >= float2(size)))
   {
      output[px] = float4(current, 0.0f);
      return;
   }
   const float2 p = prev_pos - 0.5f;
   const int2 i0 = int2(floor(p));
   const float2 f = p - float2(i0);
   const float3 prev = lerp(lerp(LoadPrev(history, i0, size), LoadPrev(history, i0 + int2(1, 0), size), f.x),
      lerp(LoadPrev(history, i0 + int2(0, 1), size), LoadPrev(history, i0 + int2(1, 1), size), f.x), f.y);
   output[px] = float4(lerp(min(prev, cap), current, FF7R_LIGHT_EXCESS_ALPHA), 0.0f);
}

[numthreads(TILE, TILE, 1)]
void resolve_a(uint2 group : SV_GroupID, uint2 thread : SV_GroupThreadID, uint index : SV_GroupIndex)
{
   Resolve(group, thread, index, ff7r_light_excess_b);
}

[numthreads(TILE, TILE, 1)]
void resolve_b(uint2 group : SV_GroupID, uint2 thread : SV_GroupThreadID, uint index : SV_GroupIndex)
{
   Resolve(group, thread, index, ff7r_light_excess_a);
}
