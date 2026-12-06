// Upscaling's motion blur: a port of the game's ("0x55409C98") to the output resolution, run on the full resolution image after the game's
// own ran at the render resolution. The game's filter follows Jimenez's from Call of Duty: Advanced Warfare (SIGGRAPH 2014): taps along each
// tile's dominant velocity, weighed by soft depth compares and velocity cones, with its mirror rule. The port runs with the game's constants
// and render resolution inputs: lengths in render pixels are scaled to output pixels, and every input is read at the output pixel's render
// position. The game's debug views (c0.z) are left out: it never sets them. With "MOTION_BLUR_FIXED_TILE_SIZE" it ports the game's
// variant with the tile size compiled in ("0xF2344562", 20 px: in the garage, and in game at 50%).

cbuffer MotionBlurConstants : register(b0)
{
   uint max_samples;        // c0.x, Post Process Quality's cap
   uint tile_size;          // c0.y, in render pixels
   uint debug_view;         // c0.z, 0
   float velocity_scale;    // c0.w
   float samples_per_pixel; // c1.x
   float uniform_threshold; // c1.y, for the tiles' velocity spread
   uint seed;               // c1.z, a random number per frame
   uint lengths_shift;      // c1.w, the velocity lengths' size below the render size, as a shift
   float4 render_tiles;     // c2: the render width and height, the tile columns and rows
   float4 render_scale;     // c3: 1, the horizontal scale, the render width and height
};

Texture2D<float> depth : register(t0);              // Linear, at the render resolution
Texture2D<float4> scene : register(t1);             // The full resolution image (the game's is the TAA's output)
Texture2D<float2> motion_vectors : register(t2);    // At the render resolution
Texture2D<float4> tiles : register(t3);             // xy: the dominant velocity (render pixels, half the motion), z: the velocity spread, w: xy's length
Texture2D<float2> velocity_lengths : register(t4);  // x: the velocity's length (render pixels), y: linear depth
RWTexture2D<float4> output : register(u0);

// The taps along a tile's velocity, in output pixels: half of them on each side of the center
struct Taps
{
   float2 start;
   float2 step;
   float step_length;
   uint half_count;
};

// The tiles' size in render pixels: the constant's, or the variant's compiled one
float GetTileSize()
{
#ifdef MOTION_BLUR_FIXED_TILE_SIZE
   return MOTION_BLUR_FIXED_TILE_SIZE;
#else
   return float(tile_size);
#endif
}

// The game's offset into the tile grid, up to 3/8 of a tile either way, from a hash of the pixel and the frame's seed
float2 TileOffset(uint2 pixel)
{
   const uint2 p = pixel + seed;
   uint2 hash = uint2(p.x * 0x0F4559D5u + p.y, p.x * 0x2E48EDDBu + p.y);
   hash *= 1025u;
   hash ^= hash >> 6;
   hash *= 9u;
   hash &= 127u;
   return -(float2(hash) * (1.0 / 127.0) - 0.5) * 0.75;
}

// The game's checkerboard of ±1/4 of a step, so neighboring pixels tap between each other's taps
float Dither(uint2 pixel)
{
   return (float((pixel.x + 1) & 1) * 0.5 - 0.25) * (float(pixel.y & 1) * 2.0 - 1.0);
}

// 1 on the image, else 0
float IsInside(float2 position, float2 size)
{
   return float(all(position >= 0.0) && all(position < size));
}

// A tap's velocity length (render pixels) and depth, read at its render position
float2 ReadVelocityLength(float2 tap, float2 to_render)
{
   const float2 render_position = tap * to_render;
   const int2 pixel = int2(render_position.x * render_scale.y, render_position.y);
   return velocity_lengths.Load(int3(pixel >> lengths_shift, 0));
}

// A tap's weight: a soft depth compare, one unit of depth wide, picks between the center's velocity cone (the tap is behind the center) and
// the tap's own (it's in front)
float TapWeight(float center_depth, float center_length, float2 tap, float length_scale, float distance)
{
   const float2 depth_compare = saturate(float2(tap.y - center_depth, center_depth - tap.y) + 0.5);
   const float2 cones = saturate(float2(center_length, tap.x * length_scale) - distance);
   return dot(depth_compare, cones);
}

// A tile moving as one: plain taps along its velocity
float3 UniformBlur(float3 center, Taps taps, float2 output_size)
{
   float3 sum = 0.0;
   float count = 0.0;
   [loop]
   for (uint i = 0; i < taps.half_count; i++)
   {
      const float2 a = taps.start + taps.step * float(taps.half_count - i - 1);
      const float2 b = taps.start + taps.step * float(taps.half_count + i);
      const float a_inside = IsInside(a, output_size);
      const float b_inside = IsInside(b, output_size);
      sum += scene.Load(int3(int2(a), 0)).rgb * a_inside + scene.Load(int3(int2(b), 0)).rgb * b_inside;
      count += a_inside + b_inside;
   }
   const float normalization = 1.0 / max(count, 0.00001);
   return center * (1.0 - count * normalization) + sum * normalization;
}

// A tile with several motions: each pair of taps, one on each side, weighed by depth and velocity, then the mirror rule: the first tap
// takes the second's weight when the second is in front and faster; the second keeps its own when it's in front or faster, else takes
// the first's
float3 ReconstructionBlur(float3 center, uint2 pixel, Taps taps, float2 to_render, float length_scale, float2 output_size)
{
   const float2 render_position = (float2(pixel) + 0.5) * to_render;
   const int2 render_pixel = int2(render_position.x * render_scale.y, render_position.y);
   const float center_depth = depth.Load(int3(render_pixel, 0));
   const float2 center_velocity = motion_vectors.Load(int3(render_pixel, 0)) * velocity_scale * output_size * float2(0.25, -0.25);
   const float center_length = min(GetTileSize() * 2.0 * length_scale, length(center_velocity));

   float3 sum = 0.0;
   float weight_sum = 0.0;
   float count = 0.0;
   [loop]
   for (uint i = 0; i < taps.half_count; i++)
   {
      const float2 a = taps.start + taps.step * float(taps.half_count - i - 1);
      const float2 b = taps.start + taps.step * float(taps.half_count + i);
      const float2 a_tap = ReadVelocityLength(a, to_render);
      const float2 b_tap = ReadVelocityLength(b, to_render);
      // Both are i + 1/2 steps from the center, here in output pixels less one
      const float distance = max((float(i) + 0.5) * taps.step_length - 1.0, 0.0);
      const float a_weight = TapWeight(center_depth, center_length, a_tap, length_scale, distance);
      const float b_weight = TapWeight(center_depth, center_length, b_tap, length_scale, distance);

      const bool b_in_front = b_tap.y < a_tap.y;
      const bool b_faster = a_tap.x < b_tap.x;
      float a_mirrored = a_weight;
      if (b_in_front && b_faster)
         a_mirrored = b_weight;
      float b_mirrored = a_weight;
      if (b_in_front || b_faster)
         b_mirrored = b_weight;

      const float a_inside = IsInside(a, output_size);
      const float b_inside = IsInside(b, output_size);
      count += a_inside + b_inside;
      weight_sum += a_mirrored * a_inside + b_mirrored * b_inside;
      sum += scene.Load(int3(int2(a), 0)).rgb * (a_mirrored * a_inside) + scene.Load(int3(int2(b), 0)).rgb * (b_mirrored * b_inside);
   }
   const float normalization = 1.0 / max(count, 0.00001);
   return center * (1.0 - weight_sum * normalization) + sum * normalization;
}

[numthreads(8, 8, 1)]
void main(uint2 dtid : SV_DispatchThreadID)
{
   uint width, height;
   output.GetDimensions(width, height);
   if (dtid.x >= width || dtid.y >= height)
      return;
   const float2 output_size = float2(width, height);
   const float2 to_render = render_scale.zw / output_size;
   const float2 to_output = output_size / render_scale.zw;
   const float length_scale = (to_output.x + to_output.y) * 0.5; // The two differ by the render size's rounding

   float2 tile_position = (float2(dtid) + 0.5) * to_render / GetTileSize() + TileOffset(dtid);
   tile_position.x *= render_scale.y;
   tile_position = min(max(tile_position, 0.0), render_tiles.zw - 1.0);
   const float4 tile = tiles.Load(int3(int2(tile_position), 0));

   const float3 center = scene.Load(int3(dtid, 0)).rgb;
   const float tile_length = tile.w * length_scale;
   if (tile_length <= 1.0)
   {
      output[dtid] = float4(center, 1.0);
      return;
   }

   const uint sample_count = min(max(uint(tile_length * samples_per_pixel) << 1, 2u), max_samples);
   const float step_fraction = 1.0 / float(sample_count + 1);
   const float2 tile_velocity = tile.xy * to_output;
   Taps taps;
   taps.start = tile_velocity * ((Dither(dtid) * step_fraction + step_fraction) * 2.0 - 1.0) + (float2(dtid) + 0.5);
   taps.step = tile_velocity * step_fraction * 2.0;
   taps.step_length = tile_length * step_fraction * 2.0;
   taps.half_count = sample_count >> 1;

   // The game's test (c1.y * 0.0025, VERIFIED in its disassembly), on the tile's values unscaled, so each tile takes the game's path
   float3 color;
   if (tile.z < uniform_threshold * 0.0025)
      color = UniformBlur(center, taps, output_size);
   else
      color = ReconstructionBlur(center, dtid, taps, to_render, length_scale, output_size);
   output[dtid] = float4(color, 1.0);
}
