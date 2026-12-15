// Luma: ps_5_0 Luma_RainComposite

#include "Includes/Common.hlsl"

Texture2D<float4> rainLayer : register(t0);
SamplerState rainSampler : register(s0);

float4 main(float4 position : SV_POSITION) : SV_TARGET0
{
   // Reconstruct premultiplied RGB and coverage together. A stable output texel
   // addresses the original jittered rain grid using the captured TAA jitter.
   float2 outputTexelSize = rcp(float2(LumaData.CustomData1, LumaData.CustomData2));
   float2 jitterUV = float2(LumaData.CustomData3, LumaData.CustomData4);
   return rainLayer.SampleLevel(rainSampler, position.xy * outputTexelSize + jitterUV, 0);
}
