#ifndef FF7R_SSR_SPATIAL_HLSL
#define FF7R_SSR_SPATIAL_HLSL

// Reflection Environment (0x4E0DA210) GBuffer bindings:
// t0 = GBufferA (world normal .xyz * 2 - 1), t1 = GBufferB (.x metallic, .y specular, .z roughness),
// t5 = SceneDepth (inverted Z), t11 = raw SSR (0x5BF506F3 output + hit confidence in .a).
Texture2D<float4> NormalTex : register(t0);
Texture2D<float4> GBufferBTex : register(t1);
Texture2D<float> DepthTex : register(t5);
Texture2D<float4> SsrTex : register(t11);

float3 DecodeWorldNormal(float3 encoded)
{
   float3 n = encoded * 2.0f - 1.0f;
   float len_sq = dot(n, n);
   return len_sq > 1e-6f ? n * rsqrt(len_sq) : float3(0.0f, 0.0f, 1.0f);
}

static const float3 LuminanceWeights = float3(0.2126f, 0.7152f, 0.0722f);

void FilterSsr(int2 pos, float2 view_size, float center_depth, float center_roughness, float3 center_normal, out float4 out_ssr)
{
   out_ssr = 0.0f;
   uint width = 0;
   uint height = 0;
   SsrTex.GetDimensions(width, height);
   if (width == 0 || height == 0)
      return;

   int2 max_coord = clamp(int2(view_size + 0.5f) - 1, int2(0, 0), int2(width, height) - 1);

   float4 center_ssr = SsrTex.Load(int3(pos, 0));
   out_ssr = center_ssr;
   if (center_depth <= 1e-6f || center_roughness <= 0.02f)
      return;

   float filter_blend = saturate((center_roughness - 0.02f) / 0.10f);
   float render_scale = min(view_size.x / width, view_size.y / height);
   int outer_radius = center_roughness > 0.25f ? clamp(int(round(4.0f * render_scale)), 2, 4) : 2;

   // The color is premultiplied by the hit confidence, so both average linearly. Compressing only the color
   // loses light, while the confidence still takes the fallback reflection away.
   float3 sum_rgb = 0.0f;
   float sum_alpha = 0.0f;
   float sum_w = 0.0f;

   [unroll]
   for (int dy = -2; dy <= 2; dy++)
   {
      [unroll]
      for (int dx = -2; dx <= 2; dx++)
      {
         // Keep the inner taps adjacent so the filter mixes neighboring pixels in a checkerboard pattern.
         // Scale the outer taps to keep roughly the same footprint when the viewport shrinks inside the texture.
         int2 offset = int2(abs(dx) == 2 ? (dx / 2) * outer_radius : dx, abs(dy) == 2 ? (dy / 2) * outer_radius : dy);
         int2 sample_pos = clamp(pos + offset, int2(0, 0), max_coord);
         float sample_depth = DepthTex.Load(int3(sample_pos, 0));
         if (sample_depth <= 1e-6f)
            continue;

         float w = 1.0f;
         if (dx != 0 || dy != 0)
         {
            float dist2 = float(dx * dx + dy * dy);
            float w_spatial = exp(-dist2 * 0.35f);

            float rel_depth = (sample_depth - center_depth) / max(center_depth, 1e-4f);
            float w_depth = exp(-(rel_depth * rel_depth) * 1500.0f);

            float3 sample_normal = DecodeWorldNormal(NormalTex.Load(int3(sample_pos, 0)).xyz);
            float n_dot = saturate(dot(center_normal, sample_normal));
            float w_normal = pow(n_dot, 24.0f);

            float sample_roughness = GBufferBTex.Load(int3(sample_pos, 0)).z;
            float d_rough = abs(sample_roughness - center_roughness);
            float w_rough = exp(-(d_rough * d_rough) * 100.0f);

            w = w_spatial * w_depth * w_normal * w_rough;
            if (w <= 1e-5f)
               continue;
         }

         float4 sample_ssr = SsrTex.Load(int3(sample_pos, 0));
         float3 tap_rgb = max(sample_ssr.rgb, 0.0f);

         sum_rgb += tap_rgb * w;
         sum_alpha += sample_ssr.a * w;
         sum_w += w;
      }
   }

   float4 filtered = center_ssr;
   if (sum_w > 1e-5f)
   {
      float inv_w = rcp(sum_w);
      filtered.rgb = sum_rgb * inv_w;
      filtered.a = sum_alpha * inv_w;
   }

   out_ssr = lerp(center_ssr, filtered, filter_blend);
}

#endif
