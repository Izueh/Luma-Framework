// Luma: cs_5_0 Luma_XeGTAO_Prefilter entry=prefilter_depths16x16_cs
// Luma: cs_5_0 Luma_XeGTAO_Main entry=main_pass_cs
// Luma: cs_5_0 Luma_XeGTAO_Normals entry=main_pass_cs INPUT_NORMALS=1
// Luma: cs_5_0 Luma_GTVBAO_Main entry=gtvbao_main_pass_cs
// Luma: cs_5_0 Luma_GTVBAO_Normals entry=gtvbao_main_pass_cs INPUT_NORMALS=1
// Luma: cs_5_0 Luma_XeGTAO_Denoise entry=denoise_pass_cs
// Luma: cs_5_0 Luma_XeGTAO_Final entry=denoise_pass_cs XE_GTAO_FINAL_APPLY=1
// Luma: cs_5_0 Luma_XeGTAO_Resolve entry=resolve_cs

// Matches Effects::XeGTAO::Constants. The projection operates on pixel-center UVs.
cbuffer LumaXeGTAO : register(b0)
{
   float2 PixelSize;
   float2 ViewMul;
   float2 ViewAdd;
   float2 ClipPlanes;
   float Radius;
   float RadiusScale;
   float Falloff;
   float FinalValuePowerRT;
   float BlurBeta;
   float Distribution;
   float ThinCompensation;
   uint NoiseIndexRT;
   uint LinearDepth;
   uint ReversedDepth;
   float QualityLevel;
   float Padding;
}

Texture2D<float4> ViewNormals : register(t1);
Texture2D<uint> Hilbert : register(t2);

float3 XeGTAO_LoadViewspaceNormal(uint2 pixel)
{
   return ViewNormals.Load(int3(pixel, 0)).xyz;
}

float XeGTAO_ScreenSpaceToViewSpaceDepth(float z)
{
   // Interpolate reciprocal depth from the far end to preserve precision with reversed Z.
   return LinearDepth ? max(z, 1e-6) : rcp(lerp(rcp(ClipPlanes.y), rcp(ClipPlanes.x), ReversedDepth ? z : 1.0 - z));
}

#define VIEWPORT_PIXEL_SIZE PixelSize
#define NDC_TO_VIEW_MUL ViewMul
#define NDC_TO_VIEW_ADD ViewAdd
#define EFFECT_RADIUS Radius
#define RADIUS_MULTIPLIER RadiusScale
#define EFFECT_FALLOFF_RANGE Falloff
#define DENOISE_BLUR_BETA BlurBeta
#define SAMPLE_DISTRIBUTION_POWER Distribution
#define THIN_OCCLUDER_COMPENSATION ThinCompensation
#define RadiusOverrideRT 0.0
#define DebugViewRT 0.0
#define SLICE_COUNT (4.0 + 3.0 * QualityLevel)
#define GTVBAO_SLICE_COUNT (1.0 + QualityLevel)
#define XE_GTAO_GENERATE_NORMALS (!INPUT_NORMALS)
#define XE_GTAO_HILBERT_LUT Hilbert
#define XE_GTAO_FINAL_OUTPUT_TYPE float
#define XE_GTAO_ENCODE_FINAL(v) (v)
// Clamp the last partial tile before reducing the 2x2 blocks into the next mip.
#define XE_GTAO_DEPTH_LOAD_COORD(p) min((p), uint2(round(rcp(PixelSize))) - 1u)
#include "Includes/Effects/GTVBAO.hlsl"

// Zero denoise passes still need to undo the working texture's visibility scale.
RWTexture2D<float> Resolved : register(u0);
[numthreads(8, 8, 1)]
void resolve_cs(uint2 pixel : SV_DispatchThreadID)
{
   Resolved[pixel] = saturate(tex0.Load(int3(pixel, 0)).x * XE_GTAO_OCCLUSION_TERM_SCALE);
}
