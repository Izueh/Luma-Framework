// The 1.0 build shares the game's cbuffer structs with 2.0: the file moved to Luma2/Resources, without the C++ types it needs here
#include "../../../Core/includes/shader_types.h"
#define LUMA_FF7R_LEGACY_GAME_DATA
#include "../../../../Luma2/Resources/Final Fantasy VII Remake/Shaders/Game/GameCBuffers.hlsl"
#undef LUMA_FF7R_LEGACY_GAME_DATA
