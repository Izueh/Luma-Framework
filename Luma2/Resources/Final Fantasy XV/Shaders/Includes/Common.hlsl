// Always include this instead of the global "Common.hlsl" if you made any changes to the game shaders/cbuffers
#ifndef FINAL_FANTASY_XV_COMMON_HLSL
#define FINAL_FANTASY_XV_COMMON_HLSL
// Define the game custom cbuffer structs
#include "Includes/GameCBuffers.hlsl"
// Global common
#include "Includes/Core/Common.hlsl"

#define PEAK_NITS LumaSettings.PeakWhiteNits
#define GAME_NITS LumaSettings.GamePaperWhiteNits
#define UI_NITS LumaSettings.UIPaperWhiteNits
#define BLOOM_STRENGTH LumaSettings.GameSettings.BloomStrength
#define SHARPNESS LumaSettings.GameSettings.Sharpness

#endif // FINAL_FANTASY_XV_COMMON_HLSL
