// Our temporal filter for the screen space reflections, in place of the game's ("0xF1114E61") at Reflection Quality's tiers past Ultra,
// with the game's bindings, thread groups and outputs. The game's clamps its history softly to the box of a block's 4 pixels and lets up
// to 60% of it through unclamped, which smears the waves on water. This one clips the history to a box around each pixel's neighbourhood
// (5x5 pixels, 2 apart): its mean plus or minus twice its standard deviation in YCoCg (the variance clipping of Marco Salvi's "An Excursion
// in Temporal Supersampling", GDC 2016), moving the history toward the mean until it's inside (Brian Karis's "High Quality Temporal
// Supersampling", SIGGRAPH 2014). The box narrows where the game's filter would distrust its history. Then it takes 1 - w of the current
// frame, with w the history weight in row 53 z (set per tier by the mod).
// The game's constants it reads (b0 rows):
// 28, 29, 31: from this frame's clip space to last frame's (x, y and w)
// 45 x, y: the depth of a view distance d is y + x / d
// 47 z, w: one over the block grid's size
// 51 x: the highest colour; w: the Halton sequence's length
// 52 x, y: one over the render size (the reflections' textures)
// 53 x: how much a reflection moving unlike its surface counts against the history; z: the history weight; w: the exposure scale the
// game's filter applies to its output

Buffer<uint> tiles : register(t0);                 // The 64x64 pixel tiles with reflections: x in bits 1 to 15, y in bits 16 to 31
Texture2D<uint2> block_rays : register(t1);        // Per 2x2 block: its ray count and its first ray
Texture2D<float4> resolved_color : register(t2);   // The resolve's output
Texture2D<float4> resolved_confidence : register(t3);
Texture2D<float4> history_color : register(t4);    // Last frame's output
Texture2D<float4> history_confidence : register(t5);
Buffer<uint> ray_distances : register(t6);         // Per ray, the hit's virtual distance (float bits): from the camera, through the mirror
Texture2D<float4> scene_depth : register(t8);      // The depth buffer (reverse Z), at the render size
SamplerState history_sampler : register(s1);       // Bilinear, clamped

RWTexture2D<float4> filtered_color : register(u0);
RWTexture2D<float4> filtered_confidence : register(u1);
RWTexture2D<uint> halton_index : register(u2);     // Per block, where its next rays start in the Halton sequence

cbuffer SsrConstants : register(b0)
{
   float4 cb0[54];
}

// How far the history may stray from its neighbourhood's mean, in standard deviations, where it's trusted
static const float kClipWidth = 2.0;
// The neighbourhood: samples to each side of the pixel and their spacing. A 3x3 box clipped 42 to 44% of the pixels every frame, which
// jittered; this wider one is as steady as the game's filter.
static const int kNeighbourhoodRadius = 2;
static const int kNeighbourhoodStride = 2;
// The box's smallest half size on each channel, about one step of the 8 bit confidence history: a flat channel (no deviation) would
// otherwise pull the whole history onto the mean for a rounding difference
static const float kMinBoxExtent = 1.0 / 256.0;

static const float3 kLuminance = float3(0.2126, 0.7152, 0.0722);

// The game's filter space: the colour over 1 + its luminance
float3 Compress(float3 color)
{
   return color / (1.0 + dot(color, kLuminance));
}

// Back from the game's filter space. The clip keeps the luminance under 1; the floor only guards against a division by 0.
float3 Expand(float3 color)
{
   return color / max(1.0 - dot(color, kLuminance), 1.0 / 65504.0);
}

// Brightness and two colour differences: the clip box's space
float3 RgbToYCoCg(float3 color)
{
   return float3(dot(color, float3(0.25, 0.5, 0.25)), dot(color, float3(0.5, 0.0, -0.5)), dot(color, float3(-0.25, 0.5, -0.25)));
}

// Back from the clip box's space
float3 YCoCgToRgb(float3 color)
{
   return float3(color.x + color.y - color.z, color.x + color.z, color.x - color.y - color.z);
}

// The 5 even bits of "bits", packed: one axis of a Morton index
uint CompactEvenBits(uint bits)
{
   bits &= 0x155;
   bits = (bits ^ (bits >> 1)) & 0x133;
   bits = (bits ^ (bits >> 2)) & 0x10F;
   return (bits ^ (bits >> 4)) & 0x1F;
}

// The first pixel of this thread's tile (1024 threads per tile, one per block)
uint2 GetTileOrigin(uint thread)
{
   const uint tile = tiles.Load(thread >> 10);
   return uint2((tile >> 1) & 0x7FFF, tile >> 16) * 64;
}

// This thread's 2x2 block, in Morton order inside its tile
uint2 GetBlock(uint2 tile_origin, uint thread)
{
   return tile_origin / 2 + uint2(CompactEvenBits(thread), CompactEvenBits(thread >> 1));
}

// How far a point at the block's centre, at "depth", moved on screen since last frame, in UV. False if it was behind last frame's camera.
bool GetBlockMotion(uint2 block, float depth, out float2 motion)
{
   const float2 uv = (block + 0.5) * cb0[47].zw;
   const float4 position = float4((uv * 2.0 - 1.0) * float2(1.0, -1.0), depth, 1.0);
   const float3 last = float3(dot(position, cb0[28]), dot(position, cb0[29]), dot(position, cb0[31]));
   motion = 0.0;
   if (!(last.z > 0.0))
      return false;
   motion = last.xy / last.z * float2(0.5, -0.5) + 0.5 - uv;
   return true;
}

// How far the block's reflection moved since last frame: its centre at its rays' mean virtual distance, since a mirror image moves with
// the reflected scene, not with the surface (as the game's filter does it). False if its rays have no distance or that was behind the
// camera.
bool GetReflectionMotion(uint2 block, uint2 rays, out float2 motion)
{
   float distance_sum = 0.0;
   for (uint i = 0; i < rays.x; i++)
      distance_sum += asfloat(ray_distances.Load(rays.y + i));
   motion = 0.0;
   if (!(distance_sum > 0.0))
      return false;
   return GetBlockMotion(block, cb0[45].y + cb0[45].x / (distance_sum / rays.x), motion);
}

// How far apart the reflection's motion and its surface's are, in UV, as the game's filter measures it (the surface at the block's first
// pixel). Far if the surface was behind last frame's camera.
float GetSurfaceMismatch(uint2 block, float2 reflection_motion)
{
   float2 surface_motion;
   if (!GetBlockMotion(block, scene_depth.Load(int3(block * 2, 0)).x, surface_motion))
      return 65504.0;
   return length(reflection_motion - surface_motion);
}

// How much a pixel's history is distrusted, 0 to 1, from the game's filter's own rating: it rises where the reflection moves unlike its
// surface (scaled by row 53 x) and where the resolve is unsure of the pixel. The game's rating of a sure pixel on a still surface (0.25)
// is 0 here.
float GetRejection(float mismatch, float confidence)
{
   const float doubt = (1.0 - confidence) * (1.0 - confidence);
   const float game_rating = min(1.0, 0.5 * doubt * doubt + saturate(100.0 * cb0[53].x * mismatch + 0.25));
   return saturate((game_rating - 0.25) / 0.75);
}

// The resolve's colour (compressed, in YCoCg) and confidence at a pixel, in the game's range
float4 LoadResolved(int2 pixel)
{
   const float3 color = clamp(resolved_color.Load(int3(pixel, 0)).rgb, 0.0, 65504.0);
   const float confidence = saturate(resolved_confidence.Load(int3(pixel, 0)).x);
   return float4(RgbToYCoCg(Compress(color)), confidence);
}

// The mean and standard deviation of a pixel's neighbourhood, kept on screen. Next to a tile without reflections, some of its pixels
// weren't written by the resolve this frame; the game's filter reads such pixels too.
void GetStatistics(int2 pixel, out float4 mean, out float4 deviation)
{
   uint width, height;
   resolved_color.GetDimensions(width, height);
   const int2 last = int2(width, height) - 1;
   float4 sum = 0.0;
   float4 sum_of_squares = 0.0;
   [unroll]
   for (int y = -kNeighbourhoodRadius; y <= kNeighbourhoodRadius; y++)
   {
      [unroll]
      for (int x = -kNeighbourhoodRadius; x <= kNeighbourhoodRadius; x++)
      {
         const float4 value = LoadResolved(clamp(pixel + int2(x, y) * kNeighbourhoodStride, 0, last));
         sum += value;
         sum_of_squares += value * value;
      }
   }
   const float count = (2 * kNeighbourhoodRadius + 1) * (2 * kNeighbourhoodRadius + 1);
   mean = sum / count;
   deviation = sqrt(max(sum_of_squares / count - mean * mean, 0.0));
}

// Last frame's output where a pixel was, "motion" ago (compressed, in YCoCg). False if that was off screen.
bool SampleHistory(uint2 pixel, float2 motion, out float4 history)
{
   const float2 uv = (pixel + 0.5) * cb0[52].xy + motion;
   history = 0.0;
   if (any(uv < 0.0) || any(uv > 1.0))
      return false;
   const float3 color = clamp(history_color.SampleLevel(history_sampler, uv, 0).rgb, 0.0, 65504.0);
   const float confidence = saturate(history_confidence.SampleLevel(history_sampler, uv, 0).x);
   history = float4(RgbToYCoCg(Compress(color)), confidence);
   return true;
}

// The history moved toward the box's centre until it's inside the box (the centre plus or minus "extent" on each channel). The result is
// a mix of the history and the centre, so its hue is theirs and it's never brighter than both.
float4 ClipToBox(float4 history, float4 centre, float4 extent)
{
   const float4 offset = history - centre;
   const float4 reach = abs(offset) / max(extent, kMinBoxExtent);
   const float furthest = max(max(reach.x, reach.y), max(reach.z, reach.w));
   if (furthest <= 1.0)
      return history;
   return centre + offset / furthest;
}

// One pixel: its history clipped to its neighbourhood's box (narrower the more the history is distrusted), then 1 - w of the current frame
float4 FilterPixel(float4 current, float4 mean, float4 deviation, float4 history, float rejection)
{
   const float4 clipped = ClipToBox(history, mean, kClipWidth * (1.0 - rejection) * deviation);
   return lerp(current, clipped, cb0[53].z);
}

// Back to the game's colours, with the exposure scale and the cap its filter applies
void Store(uint2 pixel, float4 filtered)
{
   const float3 color = min(max(Expand(YCoCgToRgb(filtered.rgb) * cb0[53].w), 0.0), cb0[51].x);
   filtered_color[pixel] = float4(color, color.r);
   filtered_confidence[pixel] = saturate(filtered.a);
}

// One thread per 2x2 block of a tile with reflections. A block without rays is zeroed, as the game's filter does it.
[numthreads(64, 1, 1)]
void main(uint3 dispatch_thread : SV_DispatchThreadID)
{
   const uint thread = dispatch_thread.x;
   const uint2 block = GetBlock(GetTileOrigin(thread), thread);
   const uint2 rays = block_rays.Load(int3(block, 0));
   halton_index[block] = (halton_index[block] + rays.x) % asuint(cb0[51].w);

   if (rays.x == 0)
   {
      for (uint i = 0; i < 4; i++)
      {
         const uint2 pixel = block * 2 + uint2(i & 1, i >> 1);
         filtered_color[pixel] = 0.0;
         filtered_confidence[pixel] = 0.0;
      }
      return;
   }

   float2 motion;
   const bool has_motion = GetReflectionMotion(block, rays, motion);
   const float mismatch = GetSurfaceMismatch(block, motion);
   [unroll]
   for (uint i = 0; i < 4; i++)
   {
      const uint2 pixel = block * 2 + uint2(i & 1, i >> 1);
      const float4 current = LoadResolved(int2(pixel));
      float4 filtered = current;
      float4 history;
      if (has_motion && SampleHistory(pixel, motion, history))
      {
         float4 mean;
         float4 deviation;
         GetStatistics(int2(pixel), mean, deviation);
         filtered = FilterPixel(current, mean, deviation, history, GetRejection(mismatch, current.a));
      }
      Store(pixel, filtered);
   }
}
