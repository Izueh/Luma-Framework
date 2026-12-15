// Example custom Luma shader, bound as "Example_PS" via Resources::Database::BindShader.
// Rename this file to Luma_Example_PS.ps_5_0.hlsl to enable compilation.
#include "Includes/Common.hlsl"

Texture2D<float4> source : register(t0);

float4 main(float4 pos : SV_Position) : SV_Target0
{
   float4 color = source.Load(int3(pos.xy, 0));
   color.rgb *= LumaSettings.GameSettings.dummy;
   return color;
}
