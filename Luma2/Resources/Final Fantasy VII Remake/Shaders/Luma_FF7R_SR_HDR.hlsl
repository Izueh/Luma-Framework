// Luma: ps_5_0 Luma_FF7R_SR_Compress entry=main_compress
// Luma: ps_5_0 Luma_FF7R_SR_Decompress entry=main_decompress
// Luma: ps_5_0 Luma_FF7R_SR_Cap entry=main_cap

#include "Includes/Common.hlsl"

// D3D11, which has no light excess path: reversible C1 log super-white compression around SR (knee = 1.0 = 100 nits diffuse white).
// Leaves pixels <= 1.0 bit-identical while compressing extreme emissive spikes before DLSS/FSR
// and restoring full HDR emissive dynamic range cleanly afterward.
// Keep the curve unbounded: a bounded one (1 + W(m-1)/(m-1+W)) loses light energy where SR averages
// partial coverage (W = 8: top tube 73 -> 40), and SR overshoot near its bound decompresses to
// 20x too bright pixels (W <= 4). See Research/ShaderFacts.md.
// D3D12 caps the light instead (main_cap) and SR gets it linear: on top of the cap, the log curve changed nothing measurable.
Texture2D<float4> SceneColorTex : register(t2);

#ifdef LUMA_TEXTURE_SPACE
Texture2D<float4> sr_output : register(t126, LUMA_TEXTURE_SPACE);
#else
Texture2D<float4> sr_output : register(t15);
#endif

// Inf would stay in SR's history: the scene is clamped to FP16's range (max() already drops NaN)
float3 LoadScene(float2 sv_pos, out float alpha)
{
   const float4 c = SceneColorTex.Load(int3(sv_pos, 0));
   alpha = c.a;
   return clamp(c.rgb, 0.0f, 65504.0f);
}

float4 main_compress(float4 sv_pos : SV_Position) : SV_Target0
{
   float alpha;
   float3 rgb = LoadScene(sv_pos.xy, alpha);
   const float m = max(rgb.r, max(rgb.g, rgb.b));
   if (m > 1.0f)
      rgb *= (1.0f + log(m)) / m;
   return float4(rgb, alpha);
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

float4 main_decompress(float4 sv_pos : SV_Position) : SV_Target0
{
   float4 c = sr_output.Load(int3(sv_pos.xy, 0));
   float3 rgb = max(c.rgb, 0.0f);
   float m_comp = max(rgb.r, max(rgb.g, rgb.b));
   if (m_comp > 1.0f)
   {
      // exp(10.8) = 49020 <= FP16 max 65504
      float m = exp(min(m_comp - 1.0f, 10.8f));
      rgb *= (m / m_comp);
   }
   return float4(rgb, c.a);
}
