// Luma: cs_5_0
#include "Includes/Core/Common.hlsl"

Texture2D<float4> Scene : register(t0);
RWTexture2D<float4> Output : register(u0);

// The player rect was already reduced when the temporal provider failed.
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
   uint2 size;
   Output.GetDimensions(size.x, size.y);
   if (any(id.xy >= size))
      return;
   uint2 render = uint2(LumaData.CustomData1, LumaData.CustomData2);
   float2 uv = max(0.0, (id.xy + 0.5) * render / size - 0.5);
   uint2 a = uint2(uv);
   uint2 b = min(a + 1, render - 1);
   float2 f = frac(uv);
   Output[id.xy] = lerp(lerp(Scene[uint2(a.x, a.y)], Scene[uint2(b.x, a.y)], f.x),
                        lerp(Scene[uint2(a.x, b.y)], Scene[uint2(b.x, b.y)], f.x), f.y);
}
