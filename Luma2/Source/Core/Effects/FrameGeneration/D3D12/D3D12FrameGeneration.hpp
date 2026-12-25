#pragma once

#include <d3d12.h>

namespace Luma {
namespace Effects {
namespace FG {

void CreateDeviceObjects(ID3D12Device* device);
void ReleaseDeviceObjects(ID3D12Device* device);
} // namespace FG
} // namespace Effects
} // namespace Luma
