// Luma: cs_5_0 Luma_MegaMix_ApplyAO
Texture2D<float4> scene : register(t0);
Texture2D<float> visibility : register(t1);
RWTexture2D<float4> result : register(u0);

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
   uint width, height;
   result.GetDimensions(width, height);
   if (id.x >= width || id.y >= height) return;
   float4 color = scene[id.xy];
   result[id.xy] = float4(color.rgb * saturate(visibility[id.xy]), color.a);
}
