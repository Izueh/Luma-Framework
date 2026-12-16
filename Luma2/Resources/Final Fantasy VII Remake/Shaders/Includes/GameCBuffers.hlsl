#ifndef LUMA_GAME_CB_STRUCTS
#define LUMA_GAME_CB_STRUCTS

namespace CB
{
	static const int TONEMAP_TYPE_VANILLA = 0;
	static const int TONEMAP_TYPE_NEUTWO = 1;
	static const int TONEMAP_TYPE_CINFINITY = 2;

	struct LumaGameSettings
	{
		int tonemap_type;
		float custom_bloom;
		float custom_vignette;
		float custom_film_grain_strength;
		float custom_sharpness_strength;
		float custom_hdr_videos;
		float custom_random;
		float can_sharpen;
	};

    struct LumaGameData
    {
        float4 RenderResolution;
        float4 OutputResolution;
#ifdef LUMA_FF7R_LEGACY_GAME_DATA
		uint4 ViewportRect;
#endif
		float2 ResolutionScale; //Scale, InvScale
		uint HudlessDrawn; // "fg_hudless" holds the output pass's scene this frame: the pass only adds the UI (PostProcessDevicemap.hlsli)
#ifdef LUMA_FF7R_LEGACY_GAME_DATA
		uint DrewUpscaling;
#endif
		uint LightExcessDrawn; // The light energy above SR's input cap this frame (Luma_FF7R_LightExcess.hlsl), for bloom: 1 "ff7r_light_excess_a", 2 "_b", 0 none
	};
}

#endif // LUMA_GAME_CB_STRUCTS
