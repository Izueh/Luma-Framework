// Luma: cs_5_0 Luma_MegaMix_Edges
// Mega Mix uses reversed depth. Discount the local slope so a tilted plane does not trigger SMAA predication.
Texture2D<float> depth : register(t0);
RWTexture2D<float> edges : register(u0);

float ViewDepth(int2 p)
{
   return rcp(depth[p] * 19.9998 + 0.000166667);
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
   uint width, height;
   edges.GetDimensions(width, height);
   if (id.x >= width || id.y >= height) return;
   int2 p = id.xy;
   float z = ViewDepth(p);
   float2 before = float2(ViewDepth(p - int2(1, 0)), ViewDepth(p - int2(0, 1))) - z;
   float2 after = float2(ViewDepth(p + int2(1, 0)), ViewDepth(p + int2(0, 1))) - z;
   float2 deviation = min(abs(before), abs(before + after) * 0.5);
   edges[p] = saturate(max(p.x ? deviation.x : 0, p.y ? deviation.y : 0) / (0.02 * z));
}
