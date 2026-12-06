// Upscaling: SR writes the output resolution, the game's post chain keeps running at the render resolution on a downscaled copy, and
// the full resolution image goes through a port of the game's motion blur ("Luma_NFSHeat_MotionBlur.hlsl"), the game's local exposure
// and tonemap again, with what the game drew between them added as layers, then this final pass.

// "Clamp": SR's output kept in the range the game's TAA writes, [0, 65504] (as "Luma_NFSHeat_TaaOutput.hlsl"), in place
// Each entry point has its own registers, so none overlap in this file
RWTexture2D<float4> image : register(u2);

[numthreads(8, 8, 1)]
void Clamp(uint2 dtid : SV_DispatchThreadID)
{
   uint width, height;
   image.GetDimensions(width, height);
   if (dtid.x >= width || dtid.y >= height)
      return;
   image[dtid] = clamp(image[dtid], 0.0, 65504.0);
}

// "Downscale": SR's output, clamped first, filtered down to the TAA's output (u2) for the game's post chain at the render resolution
Texture2D<float4> sr_output : register(t3);
SamplerState linear_clamp : register(s0);
RWTexture2D<float4> resolve_output : register(u1);

[numthreads(8, 8, 1)]
void Downscale(uint2 dtid : SV_DispatchThreadID)
{
   uint width, height;
   resolve_output.GetDimensions(width, height);
   if (dtid.x >= width || dtid.y >= height)
      return;
   const float2 uv = (float2(dtid) + 0.5) / float2(width, height);
   resolve_output[dtid] = sr_output.SampleLevel(linear_clamp, uv, 0.0);
}

// "AddLayer": what the game drew on its render resolution image between two passes redrawn at the output resolution, composited over
// the full resolution image in place, upscaled bilinearly:
// - after the local exposure, smoke, lit particles and rain blend premultiplied over (ONE, INV_SRC_ALPHA, alpha too) or add (ONE, ONE)
//   on an image whose alpha is 0 (VERIFIED in a burnout): the alpha then holds their coverage, so each render pixel gives their layer
//   exactly, as its premultiplied color and what it lets through of the scene;
// - after the motion blur, whose alpha is 1 everywhere, the wheel blur ("0x6010A022") and the depth of field composite ("0x49999546")
//   redraw pixels opaque (VERIFIED): there the alpha says nothing, and a changed pixel was drawn over.
Texture2D<float4> layer_after : register(t4);
Texture2D<float4> layer_before : register(t5);
RWTexture2D<float4> scene : register(u3);

// The layer at a render pixel: rgb its premultiplied color, a the scene's transmittance. Nothing for an untouched pixel.
float4 ReadLayer(int2 pixel)
{
   const float4 after = layer_after.Load(int3(pixel, 0));
   const float4 before = layer_before.Load(int3(pixel, 0));
   if (all(after == before))
      return float4(0.0, 0.0, 0.0, 1.0);
   if (before.a >= 1.0)
      return float4(after.rgb, 0.0);
   const float transmittance = saturate((1.0 - after.a) / max(1.0 - before.a, 0.0001));
   return float4(after.rgb - before.rgb * transmittance, transmittance);
}

[numthreads(8, 8, 1)]
void AddLayer(uint2 dtid : SV_DispatchThreadID)
{
   uint width, height;
   scene.GetDimensions(width, height);
   if (dtid.x >= width || dtid.y >= height)
      return;
   uint render_width, render_height;
   layer_before.GetDimensions(render_width, render_height);
   const float2 position = (float2(dtid) + 0.5) * float2(render_width, render_height) / float2(width, height) - 0.5;
   const int2 base = int2(floor(position));
   const float2 weight = position - float2(base);
   const int2 last = int2(render_width, render_height) - 1;
   const float4 top = lerp(ReadLayer(clamp(base, 0, last)), ReadLayer(clamp(base + int2(1, 0), 0, last)), weight.x);
   const float4 bottom = lerp(ReadLayer(clamp(base + int2(0, 1), 0, last)), ReadLayer(clamp(base + int2(1, 1), 0, last)), weight.x);
   const float4 layer = lerp(top, bottom, weight.y);
   float4 color = scene[dtid];
   color.rgb = clamp(layer.rgb + color.rgb * layer.a, 0.0, 65504.0);
   scene[dtid] = color;
}

// "Final": the game's final pass ("0xB5BACFB3") at the output resolution, without its rescale: the full resolution tonemapped image
// through its 1D lookup, its UI composite and its colorblind filter, then sRGB. Its constant buffer and other bindings are the game's.
cbuffer FinalConstants : register(b0)
{
   float4 final_rows[7];
};
Texture2D<float4> tonemapped : register(t0);
Texture2D<float4> ui : register(t1);
Texture1D<float> output_lookup : register(t2);
SamplerState lookup_sampler : register(s1);
RWTexture2D<unorm float4> back_buffer : register(u0);

float3 LinearToSrgb(float3 color)
{
   const float3 low = color * 12.92;
   const float3 high = pow(abs(color), 1.0 / 2.4) * 1.055 - 0.055;
   return (color <= 0.003131) ? low : high;
}

float3 SrgbToLinear(float3 color)
{
   const float3 low = color * 0.077399;
   const float3 high = pow(abs(color + 0.055) * 0.947867, 2.4); // Only picked above 0.04045, so never for negative values
   return (color <= 0.04045) ? low : high;
}

// The game's colorblind filter (its constants in rows 5 and 6), as its disassembly does it
float3 ColorblindFilter(float3 color)
{
   float3 encoded = LinearToSrgb(color) - 0.5;
   encoded = encoded * (final_rows[5].w * 0.112 + 1.0) + 0.5;
   encoded -= final_rows[5].w * 0.075;
   const float l = dot(encoded, float3(17.882401, 43.516102, 4.119350));
   const float m = dot(encoded, float3(3.455650, 27.155399, 3.867140));
   const float s = dot(encoded, float3(0.029957, 0.184309, 1.467090));
   const float4 keep = 1.0 - final_rows[5];
   const float protan = (m * 2.023440 - s * 2.528100) * final_rows[5].x + l * keep.x;
   const float deutan = (l * 0.494207 + s * 1.248270) * final_rows[5].y + m * keep.y;
   const float tritan = (l * -0.395913 + m * 0.801109) * final_rows[5].z + s * keep.z;
   float3 simulated = deutan * float3(-0.130504, 0.054019, -0.004122);
   simulated += protan * float3(0.080944, -0.010249, -0.000365);
   simulated += tritan * float3(0.116721, -0.113615, 0.693511);
   float3 error = encoded - simulated;
   error.yz += error.x * 0.7;
   error.x = 0.0;
   const float3 corrected = saturate(encoded + error);
   encoded = encoded * keep.w + corrected * final_rows[5].w;
   encoded = (encoded - 0.5) * (final_rows[6].y + 1.0) + 0.5;
   encoded += final_rows[5].w * 0.08 + final_rows[6].x;
   return SrgbToLinear(encoded);
}

[numthreads(8, 8, 1)]
void Final(uint2 dtid : SV_DispatchThreadID)
{
   uint width, height;
   back_buffer.GetDimensions(width, height);
   if (dtid.x >= width || dtid.y >= height)
      return;
   const float3 scaled = tonemapped.Load(int3(dtid, 0)).rgb * final_rows[3].x;
   float3 color;
   color.r = output_lookup.SampleLevel(lookup_sampler, scaled.r, 0.0);
   color.g = output_lookup.SampleLevel(lookup_sampler, scaled.g, 0.0);
   color.b = output_lookup.SampleLevel(lookup_sampler, scaled.b, 0.0);
   const uint flags = asuint(final_rows[4].y);
   if (flags & 8)
   {
      const float4 overlay = ui.Load(int3(dtid, 0));
      color = color * (1.0 - overlay.a * final_rows[3].z) + overlay.rgb * final_rows[3].y;
   }
   if (flags & 1)
      color = ColorblindFilter(color);
   back_buffer[dtid] = float4(LinearToSrgb(saturate(color)), 1.0);
}
