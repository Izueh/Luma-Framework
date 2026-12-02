// FINAL FANTASY VII REMAKE - FPostProcessDevicemapPS, the final output pass (every permutation but Copy).
// Compiled once per hash the game lists for "PostProcess_Final", with _<CRC32> defined (PostProcessPermutations.hlsli).

#include "Game/Common.hlsl"
#include "Game/Tonemap.hlsl"
#include "Game/renodx/effects.hlsl"
#include "Includes/Effects/RCAS.hlsl"
#include "Includes/Color/Color.hlsl"

#include "Game/PostProcessPermutations.hlsli"
#include "Game/PostProcessDevicemap.hlsli"
