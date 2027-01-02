#include "Includes/GameCBuffers.hlsl"
#include "Includes/Core/Common.hlsl"

#ifndef TSR
#define TSR 0
#endif

#ifndef REACTIVE
#define REACTIVE 0
#endif

#if _D3D12
#ifdef LUMA_TEXTURE_SPACE
#if !TSR
Texture2D<float4> scene_depth : register(t112, LUMA_TEXTURE_SPACE);
#endif
Texture2D<float4> ue_velocity : register(t113, LUMA_TEXTURE_SPACE);
#if REACTIVE
Texture2D<uint4> ue_stencil : register(t114, LUMA_TEXTURE_SPACE);
#endif
#else
#if !TSR
Texture2D<float4> scene_depth : register(t0);
#endif
Texture2D<float4> ue_velocity : register(t1);
#if REACTIVE
Texture2D<uint4> ue_stencil : register(t2);
#endif
#endif
#if !TSR
#define SceneDepthTex scene_depth
#endif
#define MotionVectorTex ue_velocity
#if REACTIVE
#define StencilTex ue_stencil
#endif
#else
#if !TSR
Texture2D<float4> SceneDepthTex : register(t0);
#endif
Texture2D<float4> MotionVectorTex : register(t1);
#if REACTIVE
Texture2D<uint4> StencilTex : register(t2);
#endif
#endif

#if CS
RWTexture2D<float2> OutMotionVectorTex : register(u0);
#if REACTIVE
RWTexture2D<unorm float> OutReactiveTex : register(u1);
#endif
#endif

#if _D3D12 && defined(LUMA_POINT_CLAMP_SAMPLER_INDEX)
SamplerState s0_s : register(LUMA_POINT_CLAMP_SAMPLER_INDEX);
#else
SamplerState s0_s : register(s0);
#endif

#define MOTIONDILATIONRADIUS 1
// UE SceneCommon.ush: STENCIL_TEMPORAL_RESPONSIVE_AA_MASK
#define STENCIL_TEMPORAL_RESPONSIVE_AA_MASK 8u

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
   float2 viewMin = float2(LumaData.UE.ViewportRect.xy);
   float4 viewSize = LumaData.UE.RenderResolution; // Todo make it output to support not full res
   float2 pixelPos = svPos.xy - viewMin.xy;
   float3 NDCPos = float3((pixelPos * viewSize.zw - 0.5f) * float2(2, -2), svPos.z);

   return float4(NDCPos.xyz, 1) * svPos.w;
}

#if REACTIVE
float ReadResponsiveAA(uint2 outCoords)
{
   uint stencilValue = StencilTex.Load(int3(outCoords, 0)).y;
   return (stencilValue & STENCIL_TEMPORAL_RESPONSIVE_AA_MASK) != 0u ? 1.0f : 0.0f;
}
#endif

#if CS
[numthreads(8, 8, 1)]
void main(uint2 threadGroupId: SV_GroupID, uint2 globalThreadId: SV_DispatchThreadID, uint2 localThreadId: SV_GroupThreadID,
          uint localIndex: SV_GroupIndex)
#else
void main(float4 pos: SV_Position0, out float2 OutMotionVectorTex: SV_Target0
#if REACTIVE
   , out float OutReactiveTex: SV_Target1
#endif
)
#endif
{
   float4 renderRes = LumaData.UE.RenderResolution;
   uint4 viewportRect = uint4((uint2)LumaData.UE.ViewportRect.xy, (uint2)(LumaData.UE.ViewportRect.xy + renderRes.xy));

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

#if TSR
   // TSRUpdateHistory receives DilatedVelocityTexture which already contains dilated static + dynamic motion.
   float2 motionSample = MotionVectorTex.Load(int3(outCoords, 0)).xy;
   float2 motionDelta = DecodeMotionVector(motionSample);
   float2 screenSpaceDelta = motionDelta * renderRes.xy;

#if CS
   OutMotionVectorTex[globalThreadId].xy = -screenSpaceDelta * float2(0.5, -0.5);
#if REACTIVE
   OutReactiveTex[globalThreadId] = ReadResponsiveAA(outCoords);
#endif
#else
   OutMotionVectorTex.xy = -screenSpaceDelta * float2(0.5, -0.5);
#if REACTIVE
   OutReactiveTex = ReadResponsiveAA(outCoords);
#endif
#endif
#else
   uint depthWidth, depthHeight;
   SceneDepthTex.GetDimensions(depthWidth, depthHeight);
   float4 bufferRes = (depthWidth > 0 && depthHeight > 0)
      ? float4(depthWidth, depthHeight, 1.0 / depthWidth, 1.0 / depthHeight)
      : LumaData.UE.BufferSizeAndInvSize;

   float2 jitter =
      LumaData.UE.JitterOffset.xy * renderRes.xy * float2(0.5, -0.5);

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

   float4 prevClipPos = mul(currentClipPos, LumaData.UE.ClipToPrevClip);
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
#if REACTIVE
   OutReactiveTex[globalThreadId] = ReadResponsiveAA(outCoords);
#endif
#else
   OutMotionVectorTex.xy = -screenSpaceDelta * float2(0.5, -0.5);
#if REACTIVE
   OutReactiveTex = ReadResponsiveAA(outCoords);
#endif
#endif
#endif
}
