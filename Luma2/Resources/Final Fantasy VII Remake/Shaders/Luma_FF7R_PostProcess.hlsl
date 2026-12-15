// The output pass without UI ("main_scene"), per permutation that can draw it: "FF7R_POSTPROCESS_SPLIT" in PostProcessPermutations.inl.
// Luma draws it into "fg_hudless" before the game's call, which then only adds the UI (PostProcessDevicemap.hlsli).
#include "PostProcess_Final_0x########.ps_5_0.hlsl"
