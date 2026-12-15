// Luma: vs_5_0 Luma_SMAA_Edge_VS entry=smaa_edge_detection_vs
// Luma: ps_5_0 Luma_SMAA_Edge_PS entry=smaa_edge_detection_ps
// Luma: vs_5_0 Luma_SMAA_Weights_VS entry=smaa_blending_weight_calculation_vs
// Luma: ps_5_0 Luma_SMAA_Weights_PS entry=smaa_blending_weight_calculation_ps WEIGHTS=1
// Luma: ps_5_0 Luma_SMAA_SharpU_PS entry=smaa_blending_weight_calculation_ps WEIGHTS=1 SHARP_U=1
// Luma: vs_5_0 Luma_SMAA_Blend_VS entry=smaa_neighborhood_blending_vs
// Luma: ps_5_0 Luma_SMAA_Blend_PS entry=smaa_neighborhood_blending_ps BLEND_PASS=1

#include "Includes/Core/Common.hlsl"

// The render resolution can be independent of the window. Use the actual target size on all three passes.
#define SMAA_SIZE float2(LumaData.CustomData1, LumaData.CustomData2)
#define SMAA_RT_METRICS float4(rcp(SMAA_SIZE), SMAA_SIZE)
#define SMAA_PRESET_ULTRA
#define SMAA_FULLSCREEN_STRIP 1
// No stencil or clear required when the edge pass overwrites the whole target.
#define SMAA_WRITE_EMPTY_EDGES 1
#define SMAA_PREDICATION 1
#define SMAA_PREDICATION_SCALE LumaData.CustomData3
#define SMAA_PREDICATION_STRENGTH (LumaData.CustomData3 == 1.0 ? 0.0 : 0.5)
#define SMAA_USE_LUMA ((uint(LumaData.CustomData4) & 1) != 0)
#define SMAA_GAMMA ((uint(LumaData.CustomData4) & 2) != 0)
// Keep negative and above-white HDR values through the gamma round trip.
#define SMAA_NEIGHBORHOOD_OUTPUT(color, position) if (SMAA_GAMMA) color.rgb = sign(color.rgb) * pow(abs(color.rgb), 1.0 / 2.2);

#ifdef LUMA_TEXTURE_SPACE
#define LUMA_SMAA_TABLE
#if WEIGHTS
#define tex0 smaa_edges
#if SHARP_U
#define tex1 smaa_area_tex_sharp_u
#else
#define tex1 smaa_area_tex
#endif
#define tex2 smaa_search_tex
#elif BLEND_PASS
#define tex0 smaa_source
#define tex1 smaa_weights
#else
#define tex0 smaa_edge_source
#define tex1 smaa_predication
#endif
#endif
#include "Includes/Effects/SMAA_Passes.hlsl"
