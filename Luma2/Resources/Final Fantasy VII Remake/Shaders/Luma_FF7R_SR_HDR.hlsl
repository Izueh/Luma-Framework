#include "Includes/Common.hlsl"

Texture2D<float4> SceneColorTex : register(t2);

// Inf would stay in SR's history: the scene is clamped to FP16's range (max() already drops NaN)
float3 LoadScene(float2 sv_pos, out float alpha)
{
   const float4 c = SceneColorTex.Load(int3(sv_pos, 0));
   alpha = c.a;
   return clamp(c.rgb, 0.0f, 65504.0f);
}

// The light materials emit up to ~1000x paper white (emissive intensity 30000-40000 times pre-exposure) on geometry thinner
// than a render pixel: coverage changes of 1% swing a pixel by ~10x paper white, which SR can't settle (the game's TAA
// hid it with 1/(1+luma) weights). Above the cap, the energy only feeds bloom (the display shows it as peak white), so it
// is taken out of SR's input (SV_Target1, "ff7r_light_excess_raw") and the bloom downscale adds it back, blurred. The cap stays
// well above the display's peak, so light cores look the same.
float LightExcessCap()
{
   return max(16.0f, 4.0f * LumaSettings.PeakWhiteNits / max(LumaSettings.GamePaperWhiteNits, 1.0f));
}

void main_cap(float4 sv_pos : SV_Position, out float4 o0 : SV_Target0, out float4 o1 : SV_Target1)
{
   float alpha;
   float3 rgb = LoadScene(sv_pos.xy, alpha);
   const float m = max(rgb.r, max(rgb.g, rgb.b));
   const float cap = LightExcessCap();
   float3 excess = 0.0f;
   if (m > cap)
   {
      const float3 capped = rgb * (cap / m);
      excess = rgb - capped;
      rgb = capped;
   }
   o0 = float4(rgb, alpha);
   o1 = float4(excess, 0.0f);
}
