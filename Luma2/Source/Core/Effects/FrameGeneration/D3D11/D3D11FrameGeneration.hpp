#pragma once

#include <d3d11.h>

namespace Luma {
namespace Effects {
namespace FG {

void CreateDeviceObjects(ID3D11Device* device);
void ReleaseDeviceObjects(ID3D11Device* device);
} // namespace FG
} // namespace Effects
} // namespace Luma
