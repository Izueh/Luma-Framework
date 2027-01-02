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
		float sr_firefly_clamp;
		float sr_firefly_margin;
		float sr_log_rolloff;
		float sr_log_knee;
		float sr_log_scale;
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
	};
}

#endif // LUMA_GAME_CB_STRUCTS
