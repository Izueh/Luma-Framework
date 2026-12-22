#include "Includes/renodx/effects.hlsl"
#include "Includes/renodx/neutwo.hlsl"
#include "Includes/Color/Color.hlsl"
#include "Includes/Tonemap/CInfinityRolloff.hlsl"

static const float FF7R_PQ_M1 = 2610.0f / 16384.0f;
static const float FF7R_PQ_M2 = 2523.0f / 32.0f;
static const float FF7R_PQ_C1 = 3424.0f / 4096.0f;
static const float FF7R_PQ_C2 = 2413.0f / 128.0f;
static const float FF7R_PQ_C3 = 2392.0f / 128.0f;

// C1 unit log-slope join point on Stage 2 (AP1PQToACESAP1PQ).
static const float FF7R_STAGE2_TANGENT_IN_NITS = 39.14f;
static const float FF7R_STAGE2_TANGENT_OUT_NITS = 155.6434f;
// Stage 2 maps scene midgray 0.18 (18 nits) to 65.4692 nits (~0.261877 of 250-nit paper white).
static const float FF7R_CINF_ANCHOR = 65.4692f / 250.0f;

float FF7R_PQEncodeNits(float nits) {
  float y = pow(max(nits, 0.0f) * 0.0001f, FF7R_PQ_M1);
  return min(1.0f, pow((FF7R_PQ_C1 + FF7R_PQ_C2 * y) / (1.0f + FF7R_PQ_C3 * y), FF7R_PQ_M2));
}

float FF7R_PQDecodeNits(float pq) {
  float p = pow(saturate(pq), 1.0f / FF7R_PQ_M2);
  return 10000.0f * pow(max(p - FF7R_PQ_C1, 0.0f) / max(FF7R_PQ_C2 - FF7R_PQ_C3 * p, 1e-7f), 1.0f / FF7R_PQ_M1);
}

float3 FF7R_LinearToSRGB(float3 x) {
  return (x <= 0.0031308f) ? (x * 12.92f) : (1.055f * pow(max(x, 0.0f), 1.0f / 2.4f) - 0.055f);
}

float FF7R_SRGBToLinear(float c) {
  return (c <= 0.04045f) ? (c * (1.0f / 12.92f)) : pow(max((c + 0.055f) * (1.0f / 1.055f), 0.0f), 2.4f);
}

float3 FF7R_SRGBToLinear(float3 c) {
  return float3(FF7R_SRGBToLinear(c.r), FF7R_SRGBToLinear(c.g), FF7R_SRGBToLinear(c.b));
}

// Bradford D60 -> D65 AP1 -> BT.2020
static const float3x3 FF7R_AP1_TO_BT2020 = float3x3(
     1.02582475f, -0.02005319f, -0.00577156f,
    -0.00223437f,  1.00458650f, -0.00235213f,
    -0.00501335f, -0.02529007f,  1.03030342f);

// Inverse of PostProcessDevicemap BT709_TO_BT2020
static const float3x3 FF7R_BT2020_TO_BT709 = float3x3(
     1.66049100f, -0.58764114f, -0.07284986f,
    -0.12455047f,  1.13289990f, -0.00834942f,
    -0.01815076f, -0.10057890f,  1.11872966f);

// Inverse of Bradford AP1 -> BT.709 (D65 -> D60)
static const float3x3 FF7R_BT709_TO_AP1 = float3x3(
    0.61309740f, 0.33952315f, 0.04737945f,
    0.07019372f, 0.91635388f, 0.01345240f,
    0.02061559f, 0.10956977f, 0.86981464f);

// De-biased (+0.5 fp16 ULP) Stage 2 PQ knots (AP1PQToACESAP1PQ)
static const float FF7R_STAGE2_PQ[32] = {
    0.000473f, 0.030128f, 0.055588f, 0.083160f, 0.119110f, 0.162170f, 0.212585f, 0.269409f,
    0.328247f, 0.380493f, 0.429565f, 0.475708f, 0.517822f, 0.555420f, 0.589111f, 0.618896f,
    0.644775f, 0.665771f, 0.682861f, 0.696533f, 0.707764f, 0.717529f, 0.725830f, 0.732666f,
    0.738525f, 0.742920f, 0.746826f, 0.749268f, 0.751221f, 0.752197f, 0.753174f, 0.754150f
};

// Precomputed Fritsch-Carlson PCHIP slopes on FF7R_STAGE2_PQ (uniform grid h = 1/31)
static const float FF7R_STAGE2_PCHIP_M[32] = {
    0.919305f, 0.849333f, 0.820692f, 0.967464f, 1.214738f, 1.439892f, 1.656268f, 1.792217f,
    1.715739f, 1.568888f, 1.474436f, 1.365133f, 1.231570f, 1.101661f, 0.980152f, 0.858544f,
    0.718678f, 0.584124f, 0.470924f, 0.382288f, 0.323851f, 0.278184f, 0.232426f, 0.195607f,
    0.155697f, 0.128219f, 0.093161f, 0.067279f, 0.040348f, 0.030271f, 0.030271f, 0.030256f
};

float3 FF7R_Stage3_AP1NitsToBT709Normalized(float3 ap1_nits) {
  float3 bt2020 = max(0.0f, mul(FF7R_AP1_TO_BT2020, ap1_nits));
  float3 bt709 = max(0.0f, mul(FF7R_BT2020_TO_BT709, bt2020));
  bt709 = (bt709 < 250.0f)
      ? (250.0f * pow(max(0.0f, FF7R_LinearToSRGB(bt709 / 250.0f)), 2.2f))
      : bt709;
  return bt709 * (1.0f / 250.0f);
}

float FF7R_InvStage2PQ(float out_pq) {
  const float h = 1.0f / 31.0f;
  float y = clamp(out_pq, FF7R_STAGE2_PQ[0], FF7R_STAGE2_PQ[31]);
  uint lo = 0u;
  uint hi = 31u;
  [unroll]
  for (int step = 0; step < 5; ++step) {
    uint mid = (lo + hi) >> 1u;
    if (FF7R_STAGE2_PQ[mid] <= y) lo = mid;
    else hi = mid;
  }
  uint idx = min(lo, 30u);
  float y0 = FF7R_STAGE2_PQ[idx];
  float y1 = FF7R_STAGE2_PQ[idx + 1u];
  float m0 = FF7R_STAGE2_PCHIP_M[idx] * h;
  float m1 = FF7R_STAGE2_PCHIP_M[idx + 1u] * h;
  float t = saturate((y - y0) / max(y1 - y0, 1e-7f));
  [unroll]
  for (int iter = 0; iter < 2; ++iter) {
    float t2 = t * t;
    float t3 = t2 * t;
    float f = (2.0f * t3 - 3.0f * t2 + 1.0f) * y0
            + (t3 - 2.0f * t2 + t) * m0
            + (-2.0f * t3 + 3.0f * t2) * y1
            + (t3 - t2) * m1 - y;
    float df = (6.0f * t2 - 6.0f * t) * y0
             + (3.0f * t2 - 4.0f * t + 1.0f) * m0
             + (-6.0f * t2 + 6.0f * t) * y1
             + (3.0f * t2 - 2.0f * t) * m1;
    t = saturate(t - f / max(df, 1e-7f));
  }
  return ((float)idx + t) * h;
}

// Identity below the C1 unit log-slope point (s2_out = 155.6434 nits, scene = 39.14 nits);
// above it, inverts Stage 2 PCHIP and continues linearly at the C1 tangent slope.
float FF7R_UncompressStage2Nits(float s2_out_nits) {
  float nits = s2_out_nits;
  [branch]
  if (s2_out_nits > FF7R_STAGE2_TANGENT_OUT_NITS) {
    float u_in = FF7R_InvStage2PQ(FF7R_PQEncodeNits(s2_out_nits));
    nits = FF7R_PQDecodeNits(u_in) * (FF7R_STAGE2_TANGENT_OUT_NITS / FF7R_STAGE2_TANGENT_IN_NITS);
  }
  return nits;
}

float3 FF7R_DirectInvertAndRolloffAP1(float3 lutOutputColor_bt2020, float peak_ratio, bool use_cinf) {
  float3 lut_bt709 = max(0.0f, mul(FF7R_BT2020_TO_BT709, lutOutputColor_bt2020));
  float3 linear_bt709 = (lut_bt709 < 250.0f)
      ? (250.0f * FF7R_SRGBToLinear(pow(max(lut_bt709 * (1.0f / 250.0f), 0.0f), 1.0f / 2.2f)))
      : lut_bt709;
  float3 ap1_s2_nits = max(0.0f, mul(FF7R_BT709_TO_AP1, linear_bt709));
  float3 ap1_uncomp = float3(
      FF7R_UncompressStage2Nits(ap1_s2_nits.r),
      FF7R_UncompressStage2Nits(ap1_s2_nits.g),
      FF7R_UncompressStage2Nits(ap1_s2_nits.b)) * (1.0f / 250.0f);

  if (use_cinf) {
    return Tonemap::CInfinityRollOff::Apply(ap1_uncomp, (float3)peak_ratio, (float3)FF7R_CINF_ANCHOR, 1.5f);
  }
  return renodx::tonemap::neutwo::PerChannel(ap1_uncomp, (float3)peak_ratio);
}

float3 FF7R_ApplyTonemapHDR(float3 lutOutputColor_bt2020, float2 position) {
  const int tm_type = LumaSettings.GameSettings.tonemap_type;
  if (tm_type == CB::TONEMAP_TYPE_VANILLA) {
    return lutOutputColor_bt2020 * (LumaSettings.GamePaperWhiteNits / 250.f);
  }

  float peak_ratio = max(1.0f, LumaSettings.PeakWhiteNits / LumaSettings.GamePaperWhiteNits);
  float3 ap1_mapped = FF7R_DirectInvertAndRolloffAP1(lutOutputColor_bt2020, peak_ratio, tm_type == CB::TONEMAP_TYPE_CINFINITY);

  float3 out_bt709 = FF7R_Stage3_AP1NitsToBT709Normalized(ap1_mapped * 250.0f);
  if (LumaSettings.GameSettings.custom_film_grain_strength != 0.f) {
    out_bt709 = renodx::effects::ApplyFilmGrain(
        out_bt709,
        position,
        LumaSettings.GameSettings.custom_random,
        LumaSettings.GameSettings.custom_film_grain_strength * 0.03f,
        1.f);
  }

  float3 out_bt2020 = max(0.0f, BT709_To_BT2020(out_bt709));
  float max_ch = max3(out_bt2020.r, out_bt2020.g, out_bt2020.b);
  if (max_ch > peak_ratio) {
    out_bt2020 *= peak_ratio / max_ch;
  }
  return out_bt2020 * LumaSettings.GamePaperWhiteNits;
}

float3 FF7R_ApplyTonemapSDR(float3 lutOutputColor_bt2020, float2 position) {
  const int tm_type = LumaSettings.GameSettings.tonemap_type;
  float3 ap1_mapped = FF7R_DirectInvertAndRolloffAP1(lutOutputColor_bt2020, 1.0f, tm_type == CB::TONEMAP_TYPE_CINFINITY);

  // Convert directly to linear BT.709 [0, 1] without Stage 3's 250-nit sRGB->2.2 correction:
  // ComposeUIAndEncode encodes LinearToSRGB, and SDR display / DisplayEncode applies gamma 2.2.
  float3 out_bt2020 = max(0.0f, mul(FF7R_AP1_TO_BT2020, ap1_mapped));
  float3 out_bt709 = max(0.0f, mul(FF7R_BT2020_TO_BT709, out_bt2020));
  float max_ch = max3(out_bt709.r, out_bt709.g, out_bt709.b);
  if (max_ch > 1.0f) {
    out_bt709 *= rcp(max_ch);
  }

  if (LumaSettings.GameSettings.custom_film_grain_strength != 0.f) {
    out_bt709 = renodx::effects::ApplyFilmGrain(
        out_bt709,
        position,
        LumaSettings.GameSettings.custom_random,
        LumaSettings.GameSettings.custom_film_grain_strength * 0.03f,
        1.f);
  }
  return saturate(out_bt709);
}
