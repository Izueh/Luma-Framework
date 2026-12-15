// Luma: cs_5_0 Luma_SRTTR_Normals
RWTexture2D<float4> Output : register(u0);
Texture2D<float2> normals : register(t0); // the ambient's t1

// The game's Lambert azimuthal decode (the ambient's): e = t*2-1, f = |e|^2, n = (e * 2*sqrt(1-f), 2f-1), in the same view space as
// the positions.
float3 XeGTAO_LoadViewspaceNormal(uint2 pixCoord)
{
   const float2 e = normals.Load(int3(pixCoord, 0)) * 2.0 - 1.0;
   const float f = min(dot(e, e), 1.0);
   return float3(e * (2.0 * sqrt(1.0 - f)), 2.0 * f - 1.0);
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
   Output[id.xy] = float4(XeGTAO_LoadViewspaceNormal(id.xy), 1.0);
}
