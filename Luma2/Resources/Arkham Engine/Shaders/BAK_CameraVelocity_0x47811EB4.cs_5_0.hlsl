// Batman: Arkham Knight - FCameraVelocityComputeShader (CRC32 0x47811EB4), replaced.
//
// Writes camera-only motion for every pixel into the R16G16_FLOAT velocity
// target before the base pass; moving objects later overwrite their pixels
// with (curNDC - prevNDC) * (-0.5, 0.5), computed by the material shaders
// with the jittered current and previous translated view projections.
// The original shader reprojected through an approximated, projection divided matrix,
// which gave velocities in different units than the objects, with a different jitter
// and a wrong camera translation.
// Here the jittered pixel NDC and depth go through a single matrix built on the CPU in double precision
// (inverse current translated view projection, camera translation since last frame, previous translated view projection),
// in homogeneous coordinates so that infinitely far pixels (sky, depth 1) work too.
// The pixel NDC comes from the view rect we provide: the pass's own constants have the full buffer size,
// which is wrong when upscaling (the view rect is smaller).
// Bindings and thread layout are identical to the original.

#include "Includes/Common.hlsl"

#define UE3_VIEW_RECT LumaData.GameData.CameraVelocityViewRect
#define UE3_REPROJECTION LumaData.GameData.ReprojectionMatrix
#include "UE3/Luma_UE3_CameraVelocity.cs_5_0.hlsl"
