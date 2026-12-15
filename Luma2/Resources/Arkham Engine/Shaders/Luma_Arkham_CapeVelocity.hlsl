// Luma: ps_5_0
// Interpolate clip coordinates before dividing, including the previous W.
void main(float4 current : TEXCOORD0, float4 previous : TEXCOORD1,
          out float2 delta : SV_Target0, out float screen : SV_Target1)
{
   clip(min(current.w, previous.w) - 1e-6);
   delta = current.xy / current.w - previous.xy / previous.w;
   clip(2.0 - abs(delta));
   screen = 1.0;
}
