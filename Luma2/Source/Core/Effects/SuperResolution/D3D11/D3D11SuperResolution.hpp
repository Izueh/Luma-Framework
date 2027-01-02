#pragma once

#include <d3d11.h>

#include "Effects/SuperResolution/SuperResolutionModule.hpp"

namespace Luma {
namespace Effects {
namespace SR {

void CreateDeviceObjects(ID3D11Device* device);
void ReleaseDeviceObjects(ID3D11Device* device);
void UpdateAtPresent(ID3D11Device* device);

Type GetActiveType(ID3D11Device* device);
int GetJitterPhases(ID3D11Device* device);

namespace D3D11 {

void UpgradeFeatureLevels(const D3D_FEATURE_LEVEL*& feature_levels, UINT& feature_level_count);
} // namespace D3D11
} // namespace SR
} // namespace Effects
} // namespace Luma
