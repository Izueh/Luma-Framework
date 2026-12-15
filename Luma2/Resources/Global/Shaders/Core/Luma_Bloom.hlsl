// Luma: vs_5_0 Luma_Bloom_VS entry=bloom_main_vs
// Luma: ps_5_0 Luma_Bloom_Downsample_PS entry=bloom_downsample_ps
// Luma: ps_5_0 Luma_Bloom_Prefilter_PS entry=bloom_prefilter_ps
// Luma: ps_5_0 Luma_Bloom_Upsample_PS entry=upsample
// Luma: ps_5_0 Luma_Bloom_Combine_PS entry=combine

#include "Includes/Core/Common.hlsl"

#ifdef LUMA_TEXTURE_SPACE
Texture2D bloom_source : register(t112, LUMA_TEXTURE_SPACE);
Texture2D bloom_detail : register(t113, LUMA_TEXTURE_SPACE);
SamplerState smp : register(LUMA_LINEAR_CLAMP_SAMPLER_INDEX);
#else
Texture2D bloom_source : register(t0);
Texture2D bloom_detail : register(t1);
SamplerState smp : register(s0);
#endif

// Downsample flags select vertical filtering (bit 0) and Karis weighting (bit 1).
#define LUMA_CORE_BLOOM 1
#define LUMA_BLOOM_THRESHOLD LumaData.CustomData3
#define LUMA_BLOOM_SOFT_KNEE LumaData.CustomData4
#define sigma asfloat(LumaData.CustomData2)
#define tex bloom_source
#include "Includes/Effects/Bloom.hlsl"
#undef tex
#undef sigma

float4 upsample(float4 pos : SV_Position, float2 uv : TEXCOORD) : SV_Target
{
    float2 size;
    bloom_source.GetDimensions(size.x, size.y);
    float2 stepUV = LumaData.CustomData3 / size;
    // Separable 1:2:1 tent. Preserve constant brightness across any pyramid depth.
    float3 sum = 0;
    [unroll] for (int y = -1; y <= 1; ++y)
        [unroll] for (int x = -1; x <= 1; ++x)
            sum += bloom_source.SampleLevel(smp, uv + float2(x,y) * stepUV, 0).rgb * ((x ? 1 : 2) * (y ? 1 : 2));
    return float4(lerp(bloom_detail.SampleLevel(smp, uv, 0).rgb, sum / 16.0, LumaData.CustomData4), 1);
}

float4 combine(float4 pos : SV_Position, float2 uv : TEXCOORD) : SV_Target
{
    float4 scene = bloom_source.SampleLevel(smp, uv, 0);
    float3 bloom = bloom_detail.SampleLevel(smp, uv, 0).rgb;
    float intensity = LumaData.CustomData3;
    scene.rgb = LumaData.CustomData1 ? lerp(scene.rgb, bloom, saturate(intensity)) : scene.rgb + intensity * bloom;
    return scene;
}
