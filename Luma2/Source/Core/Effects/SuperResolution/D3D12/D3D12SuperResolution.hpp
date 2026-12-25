#pragma once

#include <d3d12.h>

#include "Effects/SuperResolution/SuperResolutionModule.hpp"

namespace Luma {
namespace Effects {
namespace SR {

void CreateDeviceObjects(ID3D12Device* device);
void ReleaseDeviceObjects(ID3D12Device* device);
void UpdateAtPresent(ID3D12Device* device);

Type GetActiveType(ID3D12Device* device);
int GetJitterPhases(ID3D12Device* device);
} // namespace SR
} // namespace Effects
} // namespace Luma
