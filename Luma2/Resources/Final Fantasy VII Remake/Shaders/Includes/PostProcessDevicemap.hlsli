// FINAL FANTASY VII REMAKE - FPostProcessDevicemapPS (MainPS), reconstructed from the shipped DXBC.
//
// Final output pass: scene colour -> grade+ACES LUT -> device mapping (SDR sRGB / HDR10 PQ) with
// UI and composite layers, film grain modulation and blue-noise dither.
//
// "main" is the original pass, with Luma's features.
// "main_scene" is "main" without the UI, drawn by Luma into "fg_hudless" (the image frame generation interpolates without UI) just
// before the game's call. That call then runs "main", which reads the scene back from "fg_hudless" and only adds the UI
// (LumaData.GameData.HudlessDrawn), so the scene is computed once.
//
// Permutation name = FPostProcessDevicemapPS{ENCODE_INDEX}{SCALE_INDEX}{CONFIG}, CONFIG = bitmask:
//   CONFIGURATION_LUT = 1, CONFIGURATION_COMPOSITE_NDR = 2, CONFIGURATION_COMPOSITE_SDR = 4,
//   CONFIGURATION_COMPOSITE_HDR = 8, CONFIGURATION_NOISE = 16
//
// ENCODE_INDEX: 1 = SDR sRGB, 2 = HDR10 PQ, 3 = SDR linear (sRGB render target), 4 = HDR linear nits
// SCALE_INDEX:  0 = single fetch, 1 = area-weighted box resample of the scene colour

#define ENCODE_SDR        (ENCODE_INDEX == 1 || ENCODE_INDEX == 3)
#define ENCODE_HDR        (ENCODE_INDEX == 2 || ENCODE_INDEX == 4)

// Resources for FPostProcessDevicemapPS.
//
// Layout recovered from the parameter map serialized with each shader in GlobalShaderCache-PCD3D_SM5.bin.
// Like the shipped shaders, each permutation assigns registers to the resources it uses, in this declaration order.
// The ones the split entry points don't all read are pinned to that same slot, otherwise they would shift.
#define TEXTURE_REGISTER_(slot) register(t##slot)
#define TEXTURE_REGISTER(slot) TEXTURE_REGISTER_(slot)
#define SAMPLER_REGISTER_(slot) register(s##slot)
#define SAMPLER_REGISTER(slot) SAMPLER_REGISTER_(slot)

cbuffer TonemapParameters : register(b0)
{
	float4 PostprocessInput0Size              : packoffset(c0);   // zw = 1 / size

	float4 CompositeNDRContext                : packoffset(c20);  // x = opacity
	float4 CompositeNDRCoordinateContext      : packoffset(c21);  // xy = UV scale
	float4 CompositeNDRCoordinateBoundary     : packoffset(c22);  // xy = min UV, zw = max UV
	float4 CompositeSDRContext                : packoffset(c23);  // x = opacity
	float4 CompositeHDRContext                : packoffset(c24);  // x = opacity, y = HDR content, z = gain
	float4 CompositeCorrectContext            : packoffset(c25);  // x = saturation, y = UI opacity
	float4 DeviceCorrectContext               : packoffset(c26);  // x = black offset, y = UI paper white, z = peak blend, w = gain
	float4 DeviceSDRContext                   : packoffset(c27);  // x = SDR gamma
	float4 DeviceHDRContext                   : packoffset(c28);
	float4 NoiseContext                       : packoffset(c29);  // x = intensity, y = time
	float4 ViewRectangle                      : packoffset(c30);  // xy = min
	float4 ViewRectangleContext               : packoffset(c31);  // xy = size
	float4 StaticScaledViewRectangle          : packoffset(c32);
	float4 StaticScaledViewRectangleContext   : packoffset(c33);
	float4 UnscaledViewRectangle              : packoffset(c34);  // xy = min, zw = max (output pixels)
	float4 UnscaledViewRectangleContext       : packoffset(c35);  // xy = size, zw = 1 / size
	float4 UnconstrainedViewRectangle         : packoffset(c36);
	float4 UnconstrainedViewRectangleContext  : packoffset(c37);
	float4 DevelopmentColorCorrection         : packoffset(c38);  // x > 0 = use the built-in fallback curve
};

cbuffer View : register(b1)
{
	uint View_StateFrameIndexMod8 : packoffset(c139.z);
};

Texture3D<float4> BlueNoiseVolume;
Texture2D<float4> PostprocessInput0 : register(t1); // scene colour
SamplerState PostprocessInput0Sampler : register(s0);
Texture2D<float4> PostprocessInput1;            // NDR composite layer
SamplerState PostprocessInput1Sampler;
SamplerState CommonLUTSampler;
Texture3D<float4> ColorCorrectionLUTHDR;        // grade + ACES (BT709 PQ -> BT2020 PQ)
Texture3D<float4> ACESBT2020PQToACESsRGBLUT;
Texture3D<float4> ACESBT2020PQ1000ToACESBT2020PQ250LUT;
Texture2D<float4> NoiseModulatorsRGB;
Texture2D<float4> NoiseModulatorBT2020PQ;
Texture2D<float4> LDRSurface : TEXTURE_REGISTER(LDR_SLOT); // UI
SamplerState LDRSurfaceSampler : SAMPLER_REGISTER(LDR_SAMPLER);
#if CONFIGURATION_COMPOSITE_SDR
Texture2D<float4> CompositeSDR : TEXTURE_REGISTER(COMPOSITE_SDR_SLOT);
SamplerState CompositeSDRSampler : SAMPLER_REGISTER(COMPOSITE_SDR_SAMPLER);
#endif
#if CONFIGURATION_COMPOSITE_HDR
Texture2D<float4> CompositeHDR : TEXTURE_REGISTER(COMPOSITE_HDR_SLOT);
SamplerState CompositeHDRSampler : SAMPLER_REGISTER(COMPOSITE_HDR_SAMPLER);
#endif
// Added by Luma, last so it doesn't shift anything
Texture2D<float2> dummyFloat2Texture;
// "main_scene"'s output, requested by its name (Core binds it): on D3D12 Luma's textures are in its table
#ifdef LUMA_TEXTURE_SPACE
Texture2D<float4> fg_hudless : register(t126, LUMA_TEXTURE_SPACE);
#else
Texture2D<float4> fg_hudless : register(t15);
#endif

// ---------------------------------------------------------------------------------------------
// Transfer functions

static const float PQ_M1 = 0.1593017578125f;
static const float PQ_M2 = 78.84375f;
static const float PQ_C1 = 0.8359375f;
static const float PQ_C2 = 18.8515625f;
static const float PQ_C3 = 18.6875f;

static const float3 LUMA_BT709 = float3(0.2126f, 0.7152f, 0.0722f);
static const float3 LUMA_BT2020 = float3(0.2627f, 0.6780f, 0.0593f);

// Linear (1.0 = 10000 nits) -> PQ. The rational part is evaluated per channel, as in the shipped shader.
float PQCurve(float Lp)
{
	float2 NumDen = (Lp * float2(PQ_C2, PQ_C3)) + float2(PQ_C1, 1.0f);
	return min(1.0f, exp2(log2(NumDen.x * rcp(NumDen.y)) * PQ_M2));
}

float2 PQCurve(float2 Lp)
{
	float4 NumDen = (Lp.xxyy * float4(PQ_C2, PQ_C3, PQ_C2, PQ_C3)) + float4(PQ_C1, 1.0f, PQ_C1, 1.0f);
	return min(1.0f, exp2(log2(NumDen.xz * rcp(NumDen.yw)) * PQ_M2));
}

float3 LinearToPQ(float3 L)
{
	float3 Lp = exp2(log2(max(0.0f, L)) * PQ_M1);
	return float3(PQCurve(Lp.xy), PQCurve(Lp.z));
}

float LinearToPQ(float L)
{
	return PQCurve(exp2(log2(max(0.0f, L)) * PQ_M1));
}

// PQ -> nits
float3 PQToNits(float3 N)
{
	float3 Np = exp2(log2(saturate(N)) * (1.0f / PQ_M2));
	return exp2(log2(max(0.0f, (Np - PQ_C1) * rcp(PQ_C2 - (Np * PQ_C3)))) * (1.0f / PQ_M1)) * HDR10_MaxWhiteNits;
}

float3 SRGBToLinear(float3 C)
{
	return ((C < 0.04045f) ? (C * (1.0f / 12.92f)) : (exp2(log2((C + 0.055f) * (1.0f / 1.055f)) * 2.4f)));
}

float3 LinearToSRGB(float3 L)
{
	return ((L < 0.0031308f) ? (L * 12.92f) : ((exp2(log2(L) * (1.0f / 2.4f)) * 1.055f) - 0.055f));
}

float LinearToSRGB(float L)
{
	return (L < 0.0031308f) ? L * 12.92f : (exp2(log2(L) * (1.0f / 2.4f)) * 1.055f) - 0.055f;
}

static const float3 BT709_TO_BT2020_R = float3(0.627403915f, 0.329282999f, 0.0433131009f);
static const float3 BT709_TO_BT2020_G = float3(0.0690973029f, 0.919540584f, 0.0113623003f);
static const float3 BT709_TO_BT2020_B = float3(0.0163914002f, 0.0880132988f, 0.895595312f);

// SDR (sRGB-encoded linear) content -> BT.2020 nits at the given paper white, via gamma 2.2.
float3 SDRToBT2020Nits(float3 LinearSDR, float PaperWhiteNits)
{
	float3 Gamma = exp2(log2(LinearToSRGB(LinearSDR)) * 2.2f);
	return float3(dot(BT709_TO_BT2020_R, Gamma), dot(BT709_TO_BT2020_G, Gamma), dot(BT709_TO_BT2020_B, Gamma)) * PaperWhiteNits;
}

// 32^3 LUT lookup; any other size samples the centre texel.
float3 SampleLUT(Texture3D<float4> LUT, float3 Coord)
{
	uint Width, Height, Depth, Levels;
	LUT.GetDimensions(0, Width, Height, Depth, Levels);
	bool bIs32 = Width == 32 && Height == 32 && Depth == 32;
	float Scale = bIs32 ? 31.0f : 0.0f;
	float2 Remap = bIs32 ? float2(1.0f / 32.0f, 1.0f / 64.0f) : float2(1.0f, 0.5f);
	return LUT.SampleLevel(CommonLUTSampler, (Coord * (Remap.x * Scale)) + Remap.y, 0.0f).rgb;
}

// Smooth tetrahedral interpolation for 32^3 PQ LUTs (avoids trilinear cross-diagonal hue/step artifacts).
float3 SampleLUT3DTetrahedral(Texture3D<float4> LUT, float3 Coord)
{
	uint Width, Height, Depth, Levels;
	LUT.GetDimensions(0, Width, Height, Depth, Levels);

	float3 p = saturate(Coord) * 31.0f;
	uint3 b = min(uint3(p), 30u);
	uint3 n = b + 1u;
	float3 f = p - float3(b);

	float3 c000 = LUT.Load(int4(b, 0)).rgb;
	float3 c111 = LUT.Load(int4(n, 0)).rgb;

	uint3 v1 = b;
	uint3 v2 = n;
	float4 w = 0.0f;
	[flatten]
	if (f.r >= f.g)
	{
		[flatten]
		if (f.g >= f.b)
		{
			v1 = uint3(n.x, b.y, b.z);
			v2 = uint3(n.x, n.y, b.z);
			w = float4(1.0f - f.r, f.r - f.g, f.g - f.b, f.b);
		}
		else if (f.r >= f.b)
		{
			v1 = uint3(n.x, b.y, b.z);
			v2 = uint3(n.x, b.y, n.z);
			w = float4(1.0f - f.r, f.r - f.b, f.b - f.g, f.g);
		}
		else
		{
			v1 = uint3(b.x, b.y, n.z);
			v2 = uint3(n.x, b.y, n.z);
			w = float4(1.0f - f.b, f.b - f.r, f.r - f.g, f.g);
		}
	}
	else
	{
		[flatten]
		if (f.b >= f.g)
		{
			v1 = uint3(b.x, b.y, n.z);
			v2 = uint3(b.x, n.y, n.z);
			w = float4(1.0f - f.b, f.b - f.g, f.g - f.r, f.r);
		}
		else if (f.b >= f.r)
		{
			v1 = uint3(b.x, n.y, b.z);
			v2 = uint3(b.x, n.y, n.z);
			w = float4(1.0f - f.g, f.g - f.b, f.b - f.r, f.r);
		}
		else
		{
			v1 = uint3(b.x, n.y, b.z);
			v2 = uint3(n.x, n.y, b.z);
			w = float4(1.0f - f.g, f.g - f.r, f.r - f.b, f.b);
		}
	}

	float3 c1 = LUT.Load(int4(v1, 0)).rgb;
	float3 c2 = LUT.Load(int4(v2, 0)).rgb;
	float3 tet = c000 * w.x + c1 * w.y + c2 * w.z + c111 * w.w;
	bool bIs32 = (Width == 32 && Height == 32 && Depth == 32);
	return bIs32 ? tet : SampleLUT(LUT, Coord);
}

// Built-in fallback grade used when DevelopmentColorCorrection.x > 0.
float3 DevelopmentCurve(float3 Color)
{
	float3 G = exp2(log2(saturate(Color)) * (1.0f / 2.2f));
	G = ((G < 0.5f) ? ((G * 1.15f) - 0.075f) : (G));
	G = ((G < 0.3f) ? ((G * 1.10f) - 0.06f) : (G));
	G = ((G < 0.2f) ? ((G * 0.90f) - 0.02f) : (G));
	G = ((G < 0.1f) ? (G * 0.70f) : (G));
	return G;
}

// Composite layers are faded towards "transparent black" (alpha 1 = keep scene).
float4 FadeLayer(float4 Layer, float Opacity)
{
	return (Opacity * (Layer - float4(0.0f, 0.0f, 0.0f, 1.0f))) + float4(0.0f, 0.0f, 0.0f, 1.0f);
}

// Scene is rolled off under partially transparent HDR overlays.
float3 RollOffUnderOverlay(float3 SceneNits, float InvPaperWhite, float Alpha)
{
	float3 Rolloff = rcp((SceneNits * InvPaperWhite) + 1.0f);
	return lerp(Rolloff, 1.0f, Alpha * Alpha) * SceneNits;
}

// ---------------------------------------------------------------------------------------------
// Scene colour fetch

#if SCALE_INDEX == 1
float2 MirrorToViewTexel(float2 Texel, float2 Size, float2 InvSize)
{
	float2 T = (frac((Texel * InvSize) * 0.5f) * 2.0f) - 1.0f;
	return ((((1.0f - abs(T)) * Size) + ViewRectangle.xy) + 0.5f) * PostprocessInput0Size.zw;
}

// Area-weighted downsample: each output pixel covers Footprint source texels (<= 4 per axis);
// coverage of up to four cells per axis is merged into two bilinear taps per axis.
float3 FetchSceneColor(float2 Pixel, float2 ViewSize)
{
	float2 Size = max(ViewSize - 1.0f, 1.0f);
	float2 InvSize = rcp(Size);
	float2 Footprint = ViewSize * UnscaledViewRectangleContext.zw;
	float InvArea = rcp(Footprint.y * Footprint.x);

	float2 Base = trunc(Pixel * Footprint);
	float2 Start = (Pixel * Footprint) - Base;
	float4 End = (ViewSize.xyxy * UnscaledViewRectangleContext.zwzw) + Start.xyxy;

	// Coverage of source cells 0..3 per axis.
	float4 End12 = min(End.zwzw, float4(1.0f, 1.0f, 2.0f, 2.0f));
	float2 W0 = max(End12.xy - max(Start, 0.0f), 0.0f);
	float2 W1 = max(End12.zw - 1.0f, 0.0f);
	float4 W32 = max(min(End, float4(4.0f, 4.0f, 3.0f, 3.0f)) - float4(3.0f, 3.0f, 2.0f, 2.0f), 0.0f);
	float2 W3 = W32.xy;
	float2 W2 = W32.zw;

	// Cells 0+1 and 2+3 are merged into one bilinear tap each, at their weighted centre.
	float2 WA = W1 + W0;
	float4 WB2 = W32 + W32.zwzw;   // xy = W3 + W2, zw = 2 * W2
	float2 WB = WB2.xy;
	float4 InvMixed = rcp(max(float4(WB.x, WA.y, WA.x, WB.y), 0.0001f));

	float2 TexelAA = (W1 * rcp(max(WA, 0.0001f))) + Base;
	float2 TexelBA = ((float2(W3.x, W1.y) * float2(3.0f, 1.0f)) + float2(W2.x * 2.0f, 0.0f)) * InvMixed.xy + Base;
	float2 TexelAB = ((float2(0.0f, W2.y) * float2(0.0f, 2.0f)) + float2(W1.x, W3.y * 3.0f)) * InvMixed.zw + Base;
	float2 TexelBB = ((W3 * 3.0f) + WB2.zw) * rcp(max(WB, 0.0001f)) + Base;

	float3 TapAA = PostprocessInput0.SampleLevel(PostprocessInput0Sampler, MirrorToViewTexel(TexelAA, Size, InvSize), 0.0f).rgb * WA.x * WA.y;
	float3 TapBA = PostprocessInput0.SampleLevel(PostprocessInput0Sampler, MirrorToViewTexel(TexelBA, Size, InvSize), 0.0f).rgb * WB.x;
	float3 Sum = (TapAA * InvArea) + ((WA.y * TapBA) * InvArea);
	float3 TapAB = PostprocessInput0.SampleLevel(PostprocessInput0Sampler, MirrorToViewTexel(TexelAB, Size, InvSize), 0.0f).rgb * WA.x * WB.y;
	Sum = (TapAB * InvArea) + Sum;
	float3 TapBB = PostprocessInput0.SampleLevel(PostprocessInput0Sampler, MirrorToViewTexel(TexelBB, Size, InvSize), 0.0f).rgb * WB.x * WB.y;
	Sum = (TapBB * InvArea) + Sum;
#if ENCODE_SDR
	if (LumaSettings.GameSettings.tonemap_type == 0.f)
	{
		Sum = saturate(Sum);
	}
#endif
	return Sum;
}
#else
float3 FetchSceneColor(float2 Pixel, float2 ViewSize)
{
	float2 SceneUV = ((((Pixel + 0.5f) * UnscaledViewRectangleContext.zw) * ViewSize) + ViewRectangle.xy) * PostprocessInput0Size.zw;
	return PostprocessInput0.SampleLevel(PostprocessInput0Sampler, SceneUV, 0.0f).rgb;
}
#endif

// ---------------------------------------------------------------------------------------------
// Film grain (NoiseContext: x = intensity, y = time)

#if CONFIGURATION_NOISE
float ComputeGrainCoordinate(float4 SvPosition)
{
	float Resolution = min(1.0f, max(0.0f, UnscaledViewRectangle.z - UnscaledViewRectangle.x) * (1.0f / 3840.0f));
	float Intensity = saturate(NoiseContext.x);

	float2 Pixel = trunc(SvPosition.xy);
	float2 Golden = Pixel * 0.618034005f;
	float Hash = max(1e-7f, frac(tan(sqrt(dot(Golden, Golden))) * Pixel.x));
	float Frame = floor(frac(NoiseContext.y) * 24.0f);
	float Noise0 = (frac((Frame * 63.1312447f) + Hash) * 2.0f) - 1.0f;
	float Noise1 = (frac(((Frame + 1.0f) * 63.1312447f) + Hash) * 2.0f) - 1.0f;
	float Noise = (abs(Noise1) < abs(Noise0)) ? Noise0 : Noise1;

	float Grain = (1.0f - exp2(log2(1.0f - abs(Noise)) * (Resolution * Resolution))) * (Intensity * 0.5f);
	return saturate(((Grain * sign(Noise)) + 1.0f) * 0.5f);
}
#endif

// ---------------------------------------------------------------------------------------------
// Blue-noise dither

float ComputeDither(int2 Pixel)
{
	int3 Coord = int3(Pixel, (int)(View_StateFrameIndexMod8 << 3)) & 63;
	float BlueNoise = (BlueNoiseVolume.Load(int4(Coord, 0)).x * 2.0f) - 1.0f;
	return sign(BlueNoise) * (1.0f - sqrt(1.0f - abs(BlueNoise)));
}

float2 ApplyDither(float2 Color, float Dither, float Quantization)
{
	bool2 Interior = (abs((Color * 2.0f) - 1.0f) - (1.0f - (2.0f / Quantization))) < 0.0f;
	return saturate(Interior ? ((Dither * (1.0f / Quantization)) + Color) : Color);
}

float ApplyDither(float Color, float Dither, float Quantization)
{
	bool Interior = (abs((Color * 2.0f) - 1.0f) - (1.0f - (2.0f / Quantization))) < 0.0f;
	return saturate(Interior ? ((Dither * (1.0f / Quantization)) + Color) : Color);
}

float3 ApplyDither(float3 Color, float Dither, float Quantization)
{
	bool3 Interior = (abs((Color * 2.0f) - 1.0f) - (1.0f - (2.0f / Quantization))) < 0.0f;
	return saturate(((Interior) ? ((Dither * (1.0f / Quantization)) + Color) : (Color)));
}

// ---------------------------------------------------------------------------------------------

// UI layers are authored for 16:9 and letterboxed into the output.
float2 ComputeLayerUV(float2 Pixel)
{
	float2 Aspect = min(1.0f, (UnscaledViewRectangleContext.xy * UnscaledViewRectangleContext.wz) * float2(0.5625f, 1.77777779f));
	return ((((Pixel + 0.5f) * UnscaledViewRectangleContext.zw) - 0.5f) * Aspect) + 0.5f;
}

float2 GetOutputPixel(float4 SvPosition)
{
	return float2(int2(SvPosition.xy) - int2(UnscaledViewRectangle.xy));
}

// Upgrades SDR videos to HDR. The result is still in SDR linear space.
float3 ApplyAutoHDRToVideo(float3 Color, float2 GrainPosition)
{
	float TargetMaxLuminance = min(LumaSettings.PeakWhiteNits, pow(10.f, ((log10(LumaSettings.GamePaperWhiteNits) - 0.03460730900256) / 0.757737096673107)));
	TargetMaxLuminance = lerp(1.f, TargetMaxLuminance, .5f);
	Color = PumboAutoHDR(Color, TargetMaxLuminance, LumaSettings.GamePaperWhiteNits);
	if (LumaSettings.GameSettings.custom_film_grain_strength != 0.f)
	{
		Color = renodx::effects::ApplyFilmGrain(Color, GrainPosition, LumaSettings.GameSettings.custom_random, LumaSettings.GameSettings.custom_film_grain_strength * 0.03f, 1.f);
	}
	return Color;
}

// Everything that's not UI, in SDR linear space or HDR nits. It stops before the scene is scaled by the UI opacity.
float3 ComputeSceneColor(float4 SvPosition)
{
	float2 Pixel = GetOutputPixel(SvPosition);
	float2 LayerUV = ComputeLayerUV(Pixel);
	float2 GrainPosition = SvPosition.xy / UnscaledViewRectangle.zw;

	float2 ViewSize = LumaData.DrewSR ? LumaData.GameData.OutputResolution.xy : ViewRectangleContext.xy;
	float3 Scene = FetchSceneColor(Pixel, ViewSize);
	if (LumaData.DrewSR && LumaSettings.GameSettings.can_sharpen != 0.f)
	{
		Scene = RCAS(int2(SvPosition.xy), 0, 0x7FFFFFFF, LumaSettings.GameSettings.custom_sharpness_strength, PostprocessInput0, dummyFloat2Texture, 1.f, true, float4(Scene, 1.0f)).rgb;
	}

	// Grade + ACES (LUT) or the development fallback curve.
#if CONFIGURATION_LUT
	const bool bLumaTonemap = (LumaSettings.GameSettings.tonemap_type != 0.f);
	float3 LutCoord = LinearToPQ(Scene * (100.0f / HDR10_MaxWhiteNits));
	float3 Graded = bLumaTonemap
		? SampleLUT3DTetrahedral(ColorCorrectionLUTHDR, LutCoord)
		: SampleLUT(ColorCorrectionLUTHDR, LutCoord);
#if ENCODE_SDR
	if (!bLumaTonemap)
	{
		Graded = SampleLUT(ACESBT2020PQToACESsRGBLUT, Graded);
	}
#endif
#else
	float3 Graded = 0.0f;
#endif
	float3 Color = (0.0f < DevelopmentColorCorrection.x) ? DevelopmentCurve(Scene) : Graded;

#if ENCODE_SDR
#if CONFIGURATION_LUT
	if (bLumaTonemap && DevelopmentColorCorrection.x <= 0.0f)
	{
		Color = FF7R_ApplyTonemapSDR(Scene, PQToNits(Color), GrainPosition);
		if (DeviceSDRContext.x != 1.0f)
		{
			Color = (Color > 0.0f) ? exp2(log2(Color) * DeviceSDRContext.x) : 0.0f;
		}
	}
	else
#endif
	{
		if (LumaSettings.GameSettings.custom_film_grain_strength != 0.f)
		{
			Color = renodx::effects::ApplyFilmGrain(Color, GrainPosition, LumaSettings.GameSettings.custom_random, LumaSettings.GameSettings.custom_film_grain_strength * 0.03f, 1.f);
		}

		// SDR: linearise and apply the device gamma.
		Color = exp2(log2(abs(SRGBToLinear(Color))) * DeviceSDRContext.x);
	}
#else
	// HDR: only apply 1000->250 LUT & DeviceCorrectContext.z blend in Vanilla mode;
	// custom tonemappers require pure ColorCorrectionLUTHDR (Stage 1->3) output.
	if (LumaSettings.GameSettings.tonemap_type == 0.f)
	{
		float3 Nits250 = PQToNits(SampleLUT(ACESBT2020PQ1000ToACESBT2020PQ250LUT, Color));
		Color = lerp(Nits250, PQToNits(Color), DeviceCorrectContext.z);
	}
	else
	{
		Color = PQToNits(Color);
	}
#if CONFIGURATION_LUT
	Color = FF7R_ApplyTonemapHDR(Scene, Color, GrainPosition);
#endif
#endif

#if CONFIGURATION_COMPOSITE_HDR
	// CompositeHDRContext: x = opacity, y = layer is HDR scene-linear, z = layer gain.
	{
		float3 Layer = CompositeHDR.SampleLevel(CompositeHDRSampler, LayerUV, 0.0f).rgb * saturate(CompositeHDRContext.z);
		if (CompositeHDRContext.y != 0.0f)
		{
#if ENCODE_SDR
			Layer = exp2(log2(saturate(SRGBToLinear(SampleLUT(ACESBT2020PQToACESsRGBLUT, LinearToPQ(Layer * (100.0f / HDR10_MaxWhiteNits)))))) * DeviceSDRContext.x);
#else
			float3 Layer250 = PQToNits(SampleLUT(ACESBT2020PQ1000ToACESBT2020PQ250LUT, LinearToPQ(Layer * (100.0f / HDR10_MaxWhiteNits))));
			Layer = lerp(Layer250, Layer * 100.0f, DeviceCorrectContext.z);
#endif
		}
#if ENCODE_HDR
		else
		{
			if (LumaSettings.GameSettings.custom_hdr_videos != 0.f)
			{
				Layer = ApplyAutoHDRToVideo(Layer, GrainPosition);
			}
			Layer = SDRToBT2020Nits(Layer, LumaSettings.GamePaperWhiteNits);
		}
#else
		if (LumaSettings.GameSettings.custom_film_grain_strength != 0.f)
		{
			Layer = renodx::effects::ApplyFilmGrain(Layer, GrainPosition, LumaSettings.GameSettings.custom_random, LumaSettings.GameSettings.custom_film_grain_strength * 0.03f, 1.f);
		}
#endif
		Color = lerp(Color, Layer, saturate(CompositeHDRContext.x));
	}
#endif

#if CONFIGURATION_COMPOSITE_SDR
	{
		float4 Layer = FadeLayer(CompositeSDR.SampleLevel(CompositeSDRSampler, LayerUV, 0.0f), saturate(CompositeSDRContext.x));
#if ENCODE_SDR
		Color = saturate((Color * Layer.a) + Layer.rgb);
#else
		Color = (RollOffUnderOverlay(Color, 0.004f, Layer.a) * Layer.a) + SDRToBT2020Nits(Layer.rgb, 250.0f);
#endif
	}
#endif

#if CONFIGURATION_NOISE
	{
		float GrainU = ComputeGrainCoordinate(SvPosition);
#if ENCODE_SDR
		float GrainV = LinearToSRGB(dot(Color, LUMA_BT709));
		float Modulation = NoiseModulatorsRGB.SampleLevel(CommonLUTSampler, (float2(GrainU, GrainV) * 0.96875f) + 0.015625f, 0.0f).x;
#else
		float GrainV = LinearToPQ(dot(Color, LUMA_BT2020) / HDR10_MaxWhiteNits);
		float Modulation = NoiseModulatorBT2020PQ.SampleLevel(CommonLUTSampler, (float2(GrainU, GrainV) * 0.96875f) + 0.015625f, 0.0f).x;
#endif
		Color *= Modulation;
	}
#endif

#if CONFIGURATION_COMPOSITE_NDR
	{
		float2 NDRUV = min(CompositeNDRCoordinateBoundary.zw, max(CompositeNDRCoordinateBoundary.xy, LayerUV * CompositeNDRCoordinateContext.xy));
		float4 Layer = FadeLayer(PostprocessInput1.SampleLevel(PostprocessInput1Sampler, NDRUV, 0.0f), saturate(CompositeNDRContext.x));
#if ENCODE_SDR
		// Layer colour is weighted by the scene luminance it covers.
		Layer.rgb *= (1.0f - Layer.a) * dot(Color, LUMA_BT709);
		Color = saturate((Color * Layer.a) + Layer.rgb);
#else
		float3 SceneSDR = SRGBToLinear(SampleLUT(ACESBT2020PQToACESsRGBLUT, LinearToPQ(Color / HDR10_MaxWhiteNits)));
		Layer.rgb *= (1.0f - Layer.a) * dot(SceneSDR, LUMA_BT709);
		Color = (RollOffUnderOverlay(Color, rcp(LumaSettings.UIPaperWhiteNits), Layer.a) * Layer.a) + SDRToBT2020Nits(Layer.rgb, LumaSettings.UIPaperWhiteNits);
#endif
	}
#endif

	// CompositeCorrectContext: x = saturation, y = UI opacity.
#if ENCODE_SDR
	float Luma = dot(Color, LUMA_BT709);
#else
	float Luma = dot(Color, LUMA_BT2020);
#endif
	return (CompositeCorrectContext.x * (Color - Luma)) + Luma;
}

float4 SampleUI(float4 SvPosition)
{
	return LDRSurface.SampleLevel(LDRSurfaceSampler, ComputeLayerUV(GetOutputPixel(SvPosition)), 0.0f);
}

// Adds the UI on top of the scene, and encodes for the render target.
float3 ComposeUIAndEncode(float3 Color, float3 UIColor, float UIAlpha)
{
#if ENCODE_SDR
	return LinearToSRGB(saturate((Color * UIAlpha) + UIColor));
#else
	float3 Nits = (RollOffUnderOverlay(Color, rcp(LumaSettings.UIPaperWhiteNits), UIAlpha) * UIAlpha) + SDRToBT2020Nits(UIColor, LumaSettings.UIPaperWhiteNits);
	return LinearToPQ(Nits / HDR10_MaxWhiteNits);
#endif
}

float3 DitherEncodedColor(float3 Encoded, float4 SvPosition)
{
	float Dither = ComputeDither(int2(SvPosition.xy));
#if ENCODE_SDR
	return ApplyDither(Encoded, Dither, 255.0f);
#else
	return (LumaSettings.GameSettings.custom_film_grain_strength == 0.f) ? ApplyDither(Encoded, Dither, 1023.0f) : Encoded;
#endif
}


// The render target is linear (scRGB): Luma's display composition encodes for the output mode
float3 DisplayEncode(float3 Color)
{
	if (EARLY_DISPLAY_ENCODING != 0)
	{
#if ENCODE_SDR
		Color = gamma_to_linear(Color, GCT_MIRROR, 2.2f);
#else
		Color = PQ_to_Linear(Color);
		Color *= HDR10_MaxWhiteNits / sRGB_WhiteLevelNits;
		Color = BT2020_To_BT709(Color);
#endif
	}
	return Color;
}

// The inverse of DisplayEncode: back to the encoding "ComposeUIAndEncode" outputs
float3 DisplayDecode(float3 Color)
{
	if (EARLY_DISPLAY_ENCODING != 0)
	{
#if ENCODE_SDR
		Color = linear_to_gamma(Color, GCT_MIRROR, 2.2f);
#else
		Color = BT709_To_BT2020(Color);
		Color *= sRGB_WhiteLevelNits / HDR10_MaxWhiteNits;
		Color = Linear_to_PQ(Color);
#endif
	}
	return Color;
}

// From the encoding of the render target ("main"'s output)
float3 EncodeForTarget(float3 Encoded)
{
#if ENCODE_INDEX == 3
	return SRGBToLinear(Encoded);
#elif ENCODE_INDEX == 4
	return PQToNits(Encoded);
#else
	return DisplayEncode(Encoded);
#endif
}

// Pixels outside the output view rectangle are cleared to black.
bool IsInsideOutputView(float4 SvPosition)
{
	return all(UnscaledViewRectangle.xy < SvPosition.xy && SvPosition.xy < UnscaledViewRectangle.zw);
}

// Only the SDR sRGB and HDR10 PQ permutations can split: the linear ones (3 and 4) write values "main_scene"'s encoding doesn't hold
#define CAN_SPLIT (ENCODE_INDEX == 1 || ENCODE_INDEX == 2)

float4 main(float4 SvPosition : SV_POSITION) : SV_Target0
{
	[branch]
	if (!IsInsideOutputView(SvPosition))
	{
		return 0.0f;
	}

	float4 UI = SampleUI(SvPosition);
#if CAN_SPLIT
	// "main_scene" already drew the scene (scaled by the UI opacity, dithered and encoded): only the UI is added on top of it
	[branch]
	if (LumaData.GameData.HudlessDrawn != 0)
	{
		float3 Encoded = DisplayDecode(fg_hudless.Load(int3(SvPosition.xy, 0)).rgb);
#if ENCODE_SDR
		float3 Scene = SRGBToLinear(Encoded);
#else
		float3 Scene = PQToNits(Encoded);
#endif
		return float4(DisplayEncode(ComposeUIAndEncode(Scene, UI.rgb, UI.a)), 1.0f);
	}
#endif

	float3 Color = ComputeSceneColor(SvPosition);
	float3 Output = DitherEncodedColor(ComposeUIAndEncode(Color, UI.rgb, CompositeCorrectContext.y * UI.a), SvPosition);
	return float4(EncodeForTarget(Output), 1.0f);
}

// What "main" outputs when there is no UI, in the same encoding: the hudless image. Luma draws it into "fg_hudless" (a fullscreen quad
// with the game's bindings), and display composition encodes it like the game's image before frame generation reads it.
float4 main_scene(float4 SvPosition : SV_POSITION) : SV_Target0
{
	[branch]
	if (!IsInsideOutputView(SvPosition))
	{
		return 0.0f;
	}

	float3 Color = ComputeSceneColor(SvPosition) * CompositeCorrectContext.y;
	return float4(DisplayEncode(DitherEncodedColor(ComposeUIAndEncode(Color, 0.0f, 1.0f), SvPosition)), 1.0f);
}
