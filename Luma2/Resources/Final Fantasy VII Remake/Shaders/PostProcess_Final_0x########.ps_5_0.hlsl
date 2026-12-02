// FINAL FANTASY VII REMAKE - FPostProcessDevicemapPS, the final output pass (every permutation but Copy).
// Compiled once per hash the game lists for "PostProcess_Final", with _<CRC32> defined (PostProcessPermutations.hlsli).

#include "Includes/Common.hlsl"
#include "Includes/Tonemap.hlsl"
#include "Includes/renodx/effects.hlsl"
#include "Includes/Effects/RCAS.hlsl"
#include "Includes/Color/Color.hlsl"

#include "Includes/PostProcessPermutations.hlsli"
#include "Includes/PostProcessDevicemap.hlsli"
