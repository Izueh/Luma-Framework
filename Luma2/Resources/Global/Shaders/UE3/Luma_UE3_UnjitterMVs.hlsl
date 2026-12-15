// Luma: cs_5_0
#include "Includes/Core/Common.hlsl"

Texture2D<float2> Velocity : register(t0);
RWTexture2D<float2> MotionPixels : register(u0);

// UE3 stores previous UV minus current UV. Core's providers use pixel displacement.
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
   uint2 size = uint2(LumaData.CustomData1, LumaData.CustomData2);
   if (any(id.xy >= size))
      return;
   float2 jitterDelta = float2(LumaData.CustomData3, LumaData.CustomData4);
   MotionPixels[id.xy] = Velocity.Load(int3(id.xy, 0)) * size - jitterDelta;
}
