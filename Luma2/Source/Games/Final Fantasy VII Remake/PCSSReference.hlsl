// PCSS for the shadow visibility block in 0x1045E530. The inputs below stand in
// for the original shader's captured operands when compiling this reference.
Texture2DArray<float4> ShadowAtlas : register(t10);
SamplerState ShadowSampler : register(s3);
RWStructuredBuffer<float2> ShadowResult : register(u0);

cbuffer ShadowInputs : register(b0)
{
   float4 Projected;       // Affine Z, perspective W and atlas XY before dividing by W.
   float4 ShadowMatrixX;
   float4 ShadowMatrixY;
   float4 ShadowMatrixZ;
   float4 ShadowMatrixOrigin;
   float4 ScreenToWorldX;
   float4 ScreenToWorldY;
   float4 ScreenToWorldZ;
   float4 AtlasSize;       // Size.xy and reciprocal size.zw.
   float4 Light;           // Atlas slice, comparison scale, native jitter factor, emitter size.
}

float2 TapOffset(uint tap)
{
   return float2((tap & 1u) * 2u, tap & 2u) - 1.0f;
}

void SamplePcss(out float2 result)
{
   // x uses the native block's visibility-minus-one convention. y indicates
   // whether the projection is supported. Keep the original block as a fallback.
   result = 0.0f;
   if (Light.w <= 0.0f || Light.y <= 0.0f || Projected.w <= 0.01f)
      return;

   // The captured perspective maps store affine depth. Recover the depth at W=0
   // and reject matrices whose depth direction does not agree with W.
   const float3 w = float3(ShadowMatrixX.w, ShadowMatrixY.w, ShadowMatrixZ.w);
   const float3 z = float3(ShadowMatrixX.z, ShadowMatrixY.z, ShadowMatrixZ.z);
   const float wn = dot(w, w);
   if (wn < 1e-6f)
      return;
   const float slope = dot(z, w) / wn;
   const float3 error = z - w * slope;
   if (slope <= 0.0f || dot(error, error) > dot(z, z) * 1e-4f)
      return;
   const float depth_at_light = ShadowMatrixOrigin.z - slope * ShadowMatrixOrigin.w;

   // Convert the orthogonal screen basis to world units. Removing the W component
   // from each atlas axis removes its atlas offset, leaving its focal scale.
   const float3 basis_sq = float3(dot(ScreenToWorldX.xyz, ScreenToWorldX.xyz),
      dot(ScreenToWorldY.xyz, ScreenToWorldY.xyz), dot(ScreenToWorldZ.xyz, ScreenToWorldZ.xyz));
   if (any(basis_sq < 1e-6f))
      return;
   const float3 inv_basis = rsqrt(basis_sq);
   const float3 world_w = w * inv_basis;
   const float3 world_u = float3(ShadowMatrixX.x, ShadowMatrixY.x, ShadowMatrixZ.x) * inv_basis;
   const float3 world_v = float3(ShadowMatrixX.y, ShadowMatrixY.y, ShadowMatrixZ.y) * inv_basis;
   const float world_w_sq = dot(world_w, world_w);
   const float3 u = world_u - world_w * (dot(world_u, world_w) / world_w_sq);
   const float3 v = world_v - world_w * (dot(world_v, world_w) / world_w_sq);
   const float2 focal = sqrt(float2(dot(u, u), dot(v, v)));

   const float2 center = (Projected.xy / Projected.w) * AtlasSize.xy;
   const float2 projected_emitter = (Light.w / Projected.w) * focal * AtlasSize.xy;
   // With diagonal taps this bound keeps every lookup in the game's existing
   // gather-plus-jitter footprint, including when a slice holds multiple lights.
   const float max_radius = 1.0f + 3.0f * saturate(Light.z);
   const float2 search = min(max(projected_emitter, 1.0f), max_radius) * 0.707106781f;
   const float cutoff = Projected.z - max(1.0f / 65535.0f, 0.25f / Light.y);
   float blocker_sum = 0.0f;
   float blocker_count = 0.0f;
   [loop]
   for (uint i = 0; i < 4; ++i)
   {
      const float2 texel = floor(center + TapOffset(i) * search - 0.5f) + 1.0f;
      const float4 d = ShadowAtlas.GatherRed(ShadowSampler, float3(texel * AtlasSize.zw, Light.x));
      const bool4 blocked = (d < cutoff) & (d < 0.99f);
      const float4 blockers = blocked ? 1.0f : 0.0f;
      blocker_sum += dot(d, blockers);
      blocker_count += dot(blockers, 1.0f);
   }
   const float average = blocker_sum / max(blocker_count, 1.0f);
   const float relative_gap = max(Projected.z - average, 0.0f) / max(average - depth_at_light, 1e-5f);
   const float2 radius = blocker_count > 0.0f ? min(projected_emitter * relative_gap, max_radius) * 0.707106781f : 0.0f;

   // Four bilinear PCF taps. They collapse to one footprint at contact. Keep
   // the native soft depth comparison and treat cleared texels as unoccluded.
   float visibility = 0.0f;
   const uint taps = any(radius > 1e-4f) ? 4u : 1u;
   [loop]
   for (uint j = 0; j < taps; ++j)
   {
      const float2 texel = center + TapOffset(j) * radius - 0.5f;
      const float2 base = floor(texel);
      const float2 fraction = texel - base;
      const float4 d = ShadowAtlas.GatherRed(ShadowSampler, float3((base + 1.0f) * AtlasSize.zw, Light.x));
      const float4 lit = d >= 0.99f ? 1.0f : saturate(1.0f + (d - Projected.z) * Light.y);
      visibility += lerp(lerp(lit.w, lit.z, fraction.x), lerp(lit.x, lit.y, fraction.x), fraction.y);
   }
   result = float2(visibility / float(taps) - 1.0f, 1.0f);
}

[numthreads(1, 1, 1)]
void main(uint3 tid : SV_DispatchThreadID)
{
   float2 result;
   SamplePcss(result);
   ShadowResult[tid.x] = result;
}
