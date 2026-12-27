#ifndef LUMA_GAME_CB_STRUCTS
#define LUMA_GAME_CB_STRUCTS

namespace CB
{
    struct LumaGameSettings
    {
        float HDRHighlightsHuePreservation;
        float HDRHighlightsChrominancePreservation;
        float HDRChrominance;
        float HDRHighlightsSoftening;
        float RaisedBlacksReduction;
        float Padding0, Padding1, Padding2;
    };

    struct LumaGameData
    {
#ifdef __cplusplus
        float4 ClipToPrevClip[4];
#else
        row_major float4x4 ClipToPrevClip;
#endif
        float4 RenderResolution;
        float4 ViewportRect;
        float4 BufferSizeAndInvSize;
        float2 JitterOffset;
        int ClipToPrevClipIndex;
        int Padding;
    };
}

#endif // LUMA_GAME_CB_STRUCTS
