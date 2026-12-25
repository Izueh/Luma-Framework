#pragma once
#include <cstdint>

namespace Luma {
namespace Effects {
namespace SMAA {

enum class AreaTexture : uint8_t
{
   Standard,
   // U-shape smoothing off (AreaTex.py patterns 3 and 12 keep their triangle areas).
   // Sharper on text and grills with less blur of fine texture, for slightly softer sub-pixel moire.
   SharpU,
};
enum class EdgeDetection : uint8_t
{
   Color,
   Luma,
};

struct Options
{
   AreaTexture area_texture = AreaTexture::Standard;
   EdgeDetection edge_detection = EdgeDetection::Color;
   // Decode gamma 2.2 before filtering and re-encode afterwards. Leave off for linear or hardware sRGB views.
   bool gamma_encoded = false;
};
} // namespace SMAA
} // namespace Effects
} // namespace Luma
