#include "Includes/Common.hlsl"

Texture2D<float4> SceneColorTex : register(t2);

#ifdef LUMA_TEXTURE_SPACE
Texture2D<float4> sr_output : register(t126, LUMA_TEXTURE_SPACE);
#else
Texture2D<float4> sr_output : register(t15);
#endif

int2 ToScenePixel(int2 px)
{
   return px + int2(LumaData.GameData.ViewportRect.xy);
}

// Inf would stay in SR's history: the scene is clamped to FP16's range (max() already drops NaN)
float3 LoadScene(int2 px, out float alpha)
{
   const float4 c = SceneColorTex.Load(int3(ToScenePixel(px), 0));
   alpha = c.a;
   return clamp(c.rgb, 0.0f, 65504.0f);
}

float LoadNeighborPeak(int2 px)
{
   const float3 rgb = clamp(SceneColorTex.Load(int3(ToScenePixel(px), 0)).rgb, 0.0f, 65504.0f);
   return max(rgb.r, max(rgb.g, rgb.b));
}

// Pre-SR NaN/Inf clamp, optional 3x3 hue-preserving spatial firefly clamp, and optional
// C1-continuous hue-preserving unbounded log rolloff.
// CustomData1: 1 when log rolloff compression is paired with post-SR main_decompress, 0 otherwise.
// CustomData2: render size (x | y << 16).
float4 main_cap(float4 sv_pos : SV_Position) : SV_Target0
{
   const int2 px = int2(sv_pos.xy);
   float alpha;
   float3 rgb = LoadScene(px, alpha);

   const int2 size = int2(LumaData.CustomData2 & 0xffffu, LumaData.CustomData2 >> 16);
   if (LumaSettings.GameSettings.sr_firefly_clamp != 0.0f && all(size > 0))
   {
      const int2 max_px = size - 1;
      float first_max = 0.0f;
      float second_max = 0.0f;

      [unroll] for (int y = -1; y <= 1; ++y)
      {
         [unroll] for (int x = -1; x <= 1; ++x)
         {
            if (x == 0 && y == 0)
               continue;
            const float m = LoadNeighborPeak(clamp(px + int2(x, y), int2(0, 0), max_px));
            if (m > first_max)
            {
               second_max = first_max;
               first_max = m;
            }
            else if (m > second_max)
            {
               second_max = m;
            }
         }
      }

      const float center_m = max(rgb.r, max(rgb.g, rgb.b));
      const float margin = max(LumaSettings.GameSettings.sr_firefly_margin, 1.0f);
      const float limit = max(1.0f, second_max * margin);
      if (center_m > limit)
         rgb *= (limit / center_m);
   }

   if (LumaData.CustomData1 != 0 && LumaSettings.GameSettings.sr_log_rolloff != 0.0f)
   {
      const float knee = max(LumaSettings.GameSettings.sr_log_knee, 0.0f);
      const float s = max(LumaSettings.GameSettings.sr_log_scale, 1e-4f);
      const float m = max(rgb.r, max(rgb.g, rgb.b));
      if (m > knee)
      {
         const float m_comp = knee + s * log(1.0f + (m - knee) / s);
         rgb *= (m_comp / m);
      }
   }

   return float4(rgb, alpha);
}

// Post-SR exact inverse of the C1-continuous hue-preserving log rolloff, clamped to avoid FP16 overflow.
float4 main_decompress(float4 sv_pos : SV_Position) : SV_Target0
{
   const float4 c = sr_output.Load(int3(int2(sv_pos.xy), 0));
   float3 rgb = max(c.rgb, 0.0f);
   const float m_comp = max(rgb.r, max(rgb.g, rgb.b));
   const float knee = max(LumaSettings.GameSettings.sr_log_knee, 0.0f);
   const float s = max(LumaSettings.GameSettings.sr_log_scale, 1e-4f);
   if (m_comp > knee)
   {
      const float t_max = log(max((65504.0f - knee) / s + 1.0f, 1.0f));
      const float t = min((m_comp - knee) / s, t_max);
      const float m = knee + s * (exp(t) - 1.0f);
      rgb *= (m / m_comp);
   }

   return float4(rgb, c.a);
}
