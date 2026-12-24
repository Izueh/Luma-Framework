// Shared HDR extrapolation after decoding the engine-specific LUT layout.
bool InvertedLUT = any(WhiteGammaColor <= BlackGammaColor);

	if (!InvertedLUT)
	{
      float3 GreyGammaColor = SampleLUT(ColorGradingLUT, ColorGradingLUTSampler, 0.5, (uint)InLUTSize, tetrahedralInterpolation).rgb;
#if LUMA_UE_VERSION == 300
      GreyGammaColor = SwizzleLUTColor(GreyGammaColor);
#endif
      // If mid grey falls between 0-0.25 or 0.75-1, consider the LUT as flattened and gradually restore less of our HDR ratio. This preserves fades to white/black without weird edges
      static float FlattenedLUTThreshold = 0.25;
      float3 FlattenedLUTAmount = saturate((abs(GreyGammaColor - 0.5) - FlattenedLUTThreshold) * (1.0 / FlattenedLUTThreshold));

	   float3 LUTOutColor = gamma_to_linear(EncodedLUTOutColor, GCT_MIRROR, GradingGamma);

      // Carry the LUT look over to the HDR color (in SDR, only the raised blacks change)
		float3 LUTTargetColor = LumaSettings.DisplayMode == 1 ? gamma_to_linear(InColor, GCT_MIRROR, GradingGamma) : LUTInColor;
		float3 LUTOutBlackColor = gamma_to_linear(BlackGammaColor, GCT_MIRROR, GradingGamma);
      float RaisedBlacksReduction = LumaSettings.GameSettings.RaisedBlacksReduction * (1 - max3(FlattenedLUTAmount));
		LUTOutColor = LumaHDR::F3(LUTTargetColor, LUTInColor, LUTOutColor, LUTOutBlackColor, RaisedBlacksReduction
#if LUMA_UE_VERSION == 300
         , BT709_2_BT2020, BT2020_2_BT709, Rec2020_Luminance
#endif
         );
		EncodedLUTOutColor = linear_to_gamma(LUTOutColor, GCT_MIRROR, GradingGamma);
	}
	
   return EncodedLUTOutColor;
