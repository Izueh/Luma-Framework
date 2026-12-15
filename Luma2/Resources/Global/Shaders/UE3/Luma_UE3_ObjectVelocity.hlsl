// Luma: ps_5_0
// Luma: ps_5_0 Luma_UE3_ScreenVelocity SCREEN=1
// Luma: ps_5_0 Luma_UE3_MaskedScreenVelocity SCREEN=1 MASKED=1
// Luma: ps_5_0 Luma_UE3_DgVoodooScreenVelocity SCREEN=1 DGVOODOO=1

#if SCREEN && DGVOODOO
// dgVoodoo2 translates D3D9 shaders with a fixed semantic-to-register map
// placing TEXCOORD6 in v11.
float2 main(
   float4 pos : SV_POSITION,
   float4 tc8 : TEXCOORD8,
   float4 c0 : COLOR0,
   float4 c1 : COLOR1,
   float4 tc9 : TEXCOORD9,
   float4 tc0 : TEXCOORD0,
   float4 tc1 : TEXCOORD1,
   float4 tc2 : TEXCOORD2,
   float4 tc3 : TEXCOORD3,
   float4 tc4 : TEXCOORD4,
   float4 tc5 : TEXCOORD5,
   float2 delta : TEXCOORD6) : SV_Target
{
   return delta;
}
#elif SCREEN
// Older UE3 passes current minus previous NDC directly.
float2 main(
#if MASKED
   float4 uv : TEXCOORD0,
#endif
   float2 delta : TEXCOORD6) : SV_Target
{
   return delta;
}
#else
// XY is object displacement with the current camera. ZW is the native
// camera contribution. Avoid the PS blur weights, saturation and UNORM bias.
float2 main(float4 delta : TEXCOORD6, float clipW : TEXCOORD7) : SV_Target
{
   return abs(clipW) > 1e-6 ? delta.xy / clipW : float2(8, 8);
}
#endif
