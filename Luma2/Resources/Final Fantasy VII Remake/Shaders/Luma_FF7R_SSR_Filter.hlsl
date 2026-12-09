// Luma: ps_5_0 Luma_FF7R_SSR_Filter

#include "Includes/Common.hlsl"
#include "Includes/SSRSpatial.hlsl"

cbuffer ReflectionView : register(b0)
{
   float2 ViewSize : packoffset(c122);
}

void main(float4 sv_pos : SV_Position, out float4 out_ssr : SV_Target0)
{
   const int2 pos = int2(sv_pos.xy);
   FilterSsr(pos, ViewSize, DepthTex.Load(int3(pos, 0)), GBufferBTex.Load(int3(pos, 0)).z,
      DecodeWorldNormal(NormalTex.Load(int3(pos, 0)).xyz), out_ssr);
}
