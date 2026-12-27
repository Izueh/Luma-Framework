#include "Includes/GameCBuffers.hlsl"
#include "Includes/Core/Common.hlsl"

#if _D3D12
#ifdef LUMA_TEXTURE_SPACE
Texture2D<float4> scene_depth : register(t112, LUMA_TEXTURE_SPACE);
Texture2D<float4> ue_velocity : register(t113, LUMA_TEXTURE_SPACE);
#else
Texture2D<float4> scene_depth : register(t0);
Texture2D<float4> ue_velocity : register(t1);
#endif
#define SceneDepthTex scene_depth
#define MotionVectorTex ue_velocity
#else
Texture2D<float4> SceneDepthTex : register(t0);
Texture2D<float4> MotionVectorTex : register(t1);
#endif

#if CS
RWTexture2D<float2> OutMotionVectorTex : register(u0);
#endif

#if _D3D12 && defined(LUMA_POINT_CLAMP_SAMPLER_INDEX)
SamplerState s0_s : register(LUMA_POINT_CLAMP_SAMPLER_INDEX);
#else
SamplerState s0_s : register(s0);
#endif

#define MOTIONDILATIONRADIUS 1

float2 EncodeMotionVector(float2 motionVec)
{
   return motionVec * (0.499f * 0.5f) + (32767.0f / 65535.0f);
}
float2 DecodeMotionVector(float2 motionSample)
{
   return (motionSample - (32767.0f / 65535.0f)) / (0.499f * 0.5f);
}

float2 ViewUVToNDC(float2 uv)
{
   return float2(2 * uv.x - 1, 1 - 2 * uv.y);
}

float4 SVToNDCPosition(float4 svPos)
{
   float2 viewMin = float2(LumaData.GameData.ViewportRect.xy);
   float4 viewSize = LumaData.GameData.RenderResolution; // Todo make it output to support not full res
   float2 pixelPos = svPos.xy - viewMin.xy;
   float3 NDCPos = float3((pixelPos * viewSize.zw - 0.5f) * float2(2, -2), svPos.z);

   return float4(NDCPos.xyz, 1) * svPos.w;
}

#if CS
[numthreads(8, 8, 1)]
void main(uint2 threadGroupId: SV_GroupID, uint2 globalThreadId: SV_DispatchThreadID, uint2 localThreadId: SV_GroupThreadID,
          uint localIndex: SV_GroupIndex)
#else
void main(float4 pos: SV_Position0, out float2 OutMotionVectorTex: SV_Target0)
#endif
{

    float4 renderRes = LumaData.GameData.RenderResolution;
    uint4 viewportRect = uint4((uint2)LumaData.GameData.ViewportRect.xy, (uint2)(LumaData.GameData.ViewportRect.xy +
                                                                                 renderRes.xy));
    uint depthWidth, depthHeight;
    SceneDepthTex.GetDimensions(depthWidth, depthHeight);
    float4 bufferRes = (depthWidth > 0 && depthHeight > 0)
       ? float4(depthWidth, depthHeight, 1.0 / depthWidth, 1.0 / depthHeight)
       : LumaData.GameData.BufferSizeAndInvSize;

    float2 jitter =
      LumaData.GameData.JitterOffset.xy * renderRes.xy * float2(0.5, -0.5);

#if !CS
   uint2 globalThreadId = (uint2)pos.xy;
#endif

   uint2 outCoords = (uint2)viewportRect.xy + globalThreadId;
   const bool inViewport = all(outCoords < viewportRect.zw);
   if (!inViewport)
#if CS
      return;
#else
      discard;
#endif

   float2 offset = float2(0.0, 0.0);

   float2 uv = (float2(globalThreadId) + 0.5f) * renderRes.zw;

   float2 centerPixel = uv * renderRes.xy + jitter;

   float2 nearestPixel = floor(centerPixel) + 0.5;
   float2 minUV = (float2(viewportRect.xy) + 0.5f) * bufferRes.zw;
   float2 maxUV = (float2(viewportRect.zw) - 0.5f) * bufferRes.zw;
   float2 nearestSampleUV = clamp(bufferRes.zw * (viewportRect.xy + nearestPixel), minUV, maxUV);

   float3 nearestPos; 
   nearestPos.xy = ViewUVToNDC(uv);
   nearestPos.z = SceneDepthTex.SampleLevel(s0_s, nearestSampleUV, 0).x;
   {
      float4 depth;
      depth.x = SceneDepthTex.SampleLevel(s0_s, nearestSampleUV, 0, int2(-MOTIONDILATIONRADIUS, -MOTIONDILATIONRADIUS)).x;
      depth.y = SceneDepthTex.SampleLevel(s0_s, nearestSampleUV, 0, int2(MOTIONDILATIONRADIUS, -MOTIONDILATIONRADIUS)).x;
      depth.z = SceneDepthTex.SampleLevel(s0_s, nearestSampleUV, 0, int2(-MOTIONDILATIONRADIUS, MOTIONDILATIONRADIUS)).x;
      depth.w = SceneDepthTex.SampleLevel(s0_s, nearestSampleUV, 0, int2(MOTIONDILATIONRADIUS, MOTIONDILATIONRADIUS)).x;

      float2 depthoffset = float2(MOTIONDILATIONRADIUS, MOTIONDILATIONRADIUS);
      float crossOffsetX = float(MOTIONDILATIONRADIUS);

      if (depth.x > depth.y)
      {
         crossOffsetX = -MOTIONDILATIONRADIUS;
      }
      if (depth.z > depth.w)
      {
         depthoffset.x = -MOTIONDILATIONRADIUS;
      }
      float maxCrossXY = max(depth.x, depth.y);
      float maxCrossZW = max(depth.z, depth.w);
      if (maxCrossXY > maxCrossZW)
      {
         depthoffset.y = -MOTIONDILATIONRADIUS;
         depthoffset.x = crossOffsetX;
      }
      float maxCrossDepth = max(maxCrossXY, maxCrossZW);
      if (maxCrossDepth > nearestPos.z)
      {
         offset = depthoffset * bufferRes.zw;
         nearestPos.z = maxCrossDepth;
      }
   }

   float4 currentClipPos = float4(nearestPos.xy, nearestPos.z, 1);

   float4 prevClipPos = mul(currentClipPos, LumaData.GameData.ClipToPrevClip);
   float2 prevScreenPos = abs(prevClipPos.w) > 1e-6 ? (prevClipPos.xy / prevClipPos.w) : nearestPos.xy;
   float2 motionDelta = nearestPos.xy - prevScreenPos;

   float2 velocitySampleUV = clamp(nearestSampleUV + offset, minUV, maxUV);
   float4 motionSample = MotionVectorTex.SampleLevel(s0_s, velocitySampleUV, 0);
   bool hasDynamicMotion = motionSample.x > 0.0;
   if (hasDynamicMotion)
   {
      motionDelta = DecodeMotionVector(motionSample.xy).xy;
   }
   float2 screenSpaceDelta = motionDelta * renderRes.xy;

   // Both paths write to R32G32_FLOAT, so we don't need ApplyFP16StoreRoundingCorrection here.
#if CS
   OutMotionVectorTex[globalThreadId].xy = -screenSpaceDelta * float2(0.5, -0.5);
#else
   OutMotionVectorTex.xy = -screenSpaceDelta * float2(0.5, -0.5);
#endif
}
