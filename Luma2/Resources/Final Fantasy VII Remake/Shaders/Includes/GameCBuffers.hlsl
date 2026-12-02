#ifndef LUMA_GAME_CB_STRUCTS
#define LUMA_GAME_CB_STRUCTS

namespace CB
{
	struct LumaGameSettings
	{
		float tonemap_type;
		float custom_lut_strength;
		float custom_bloom;
		float custom_vignette;
		float custom_film_grain_strength;
		float custom_sharpness_strength;
		float custom_hdr_videos;
        float custom_random;
        float can_sharpen;

        // Color Grading
        float exposure;
        float highlights;
        float shadows;
        float contrast;
        float flare;
        float saturation;
        float highlight_saturation;
        float hue_correction_strength;
        float hue_correction_type; // 0 = input, 1 = output
        float blowout;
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
