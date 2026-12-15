#include "Includes/GameCBuffers.hlsl"
#include "Includes/Core/Common.hlsl"
#include "Includes/Settings.hlsl"
#include "Includes/Color/ColorGradingLUT.hlsl"

// The scene and the full-screen videos reach the swapchain scaled by GamePaperWhite / UIPaperWhite (UI_DRAW_TYPE 2), so the Scaleform
// UI blended on top of them lands at UIPaperWhite once the display composition rescales the whole buffer by it. The scale goes through
// the composition's own decode (gamma 2.2 within 0-1, sRGB beyond), so the scene keeps its level exactly.
float3 PreScaleForUIPaperWhite(float3 encoded)
{
   [branch] if (UI_DRAW_TYPE >= 2 && GamePaperWhiteNits != UIPaperWhiteNits)
   {
      const float3 composed = ColorGradingLUTTransferFunctionOutCorrected(encoded, LUT_EXTRAPOLATION_TRANSFER_FUNCTION_SRGB, LUT_EXTRAPOLATION_TRANSFER_FUNCTION_GAMMA_2_2);
      encoded = ColorGradingLUTTransferFunctionInCorrected(composed * (GamePaperWhiteNits / max(UIPaperWhiteNits, 1.0)), LUT_EXTRAPOLATION_TRANSFER_FUNCTION_GAMMA_2_2, LUT_EXTRAPOLATION_TRANSFER_FUNCTION_SRGB);
   }
   return encoded;
}
