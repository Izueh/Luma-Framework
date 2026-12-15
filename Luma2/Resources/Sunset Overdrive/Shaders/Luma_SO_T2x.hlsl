// Luma: ps_5_0 Luma_SO_Weights entry=smaa_blending_weight_calculation_ps
// Luma: ps_5_0 Luma_SO_Blend entry=smaa_neighborhood_blending_ps
// Luma: ps_5_0 Luma_SO_Resolve entry=resolve

#include "Includes/Common.hlsl"

// The scene jitters by a quarter pixel diagonally in two phases. Select the corresponding
// area texture subsamples (0 when the frame didn't jitter). Keep the blend in linear light
// with velocity length in alpha until the resolve.
#define SMAA_RT_METRICS float4(rcp(float2(LumaData.CustomData1, LumaData.CustomData2)), float2(LumaData.CustomData1, LumaData.CustomData2))
#define SMAA_SUBSAMPLE_INDICES float4(LumaData.CustomData4.xxx, 0.0)
#define SMAA_PRESET_ULTRA
#define SMAA_FULLSCREEN_STRIP 1
#define SMAA_GAMMA true
#define SMAA_REPROJECTION 1
#define SMAA_DECODE_VELOCITY(sample) (-(sample).rg * SMAA_RT_METRICS.xy)
#include "Includes/Effects/SMAA_Passes.hlsl"

float4 resolve(float4 position : SV_Position) : SV_Target
{
   const int3 pixel = int3(position.xy, 0);
   const float4 current = tex0.Load(pixel);
   // Our motion vectors point from current to previous, in render pixels. Bilinear
   // reprojection avoids a half-pixel error in slow motion. Bicubic measured worse.
   const float2 uv = (position.xy + tex2.Load(pixel).xy) * SMAA_RT_METRICS.xy;
   const float4 previous = tex1.SampleLevel(LinearSampler, uv, 0);
   const float delta = abs(current.a * current.a - previous.a * previous.a) / 5.0;
   const float weight = 0.5 * saturate(1.0 - sqrt(delta) * SMAA_REPROJECTION_WEIGHT_SCALE);
   return float4(linear_to_gamma(lerp(current.rgb, previous.rgb, weight), GCT_MIRROR), 1.0);
}
