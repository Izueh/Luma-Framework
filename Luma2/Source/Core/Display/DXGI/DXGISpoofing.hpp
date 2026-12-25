#pragma once

#include <dxgi1_6.h>

namespace Luma {
namespace Display {
namespace Spoofing {
namespace DXGI {

// Its setting, before the game's Init (which sets its default with Settings::SetDefault)
void Register();
// While SDR spoofing is enabled: report SDR color/luminance and no HDR support.
void SpoofOutputDesc(DXGI_OUTPUT_DESC1& desc);
void SpoofColorSpaceSupport(DXGI_COLOR_SPACE_TYPE color_space, UINT& support);
} // namespace DXGI
} // namespace Spoofing
} // namespace Display
} // namespace Luma
