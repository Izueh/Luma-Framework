#pragma once

#include <d3d11.h>

#include "Effects/SuperResolution/SuperResolution.hpp"

namespace Luma {
namespace Effects {
namespace SR {
void CreateDeviceObjects(ID3D11Device* device);
void ReleaseDeviceObjects(ID3D11Device* device);
void UpdateAtPresent(ID3D11Device* device);

// Runs the active SR backend using inputs/output tagged in Resources::Database (Sr::*) and camera/resolutions in Frame.
// Saves/restores graphics+compute state, handles UAV temp output + copy-back automatically, and marks DeviceData::passes.sr.
bool Draw(ID3D11DeviceContext* context, const DrawOverrides& overrides = {});
Type GetActiveType(ID3D11Device* device);
int GetJitterPhases(ID3D11Device* device);

namespace D3D11 {
void UpgradeFeatureLevels(const D3D_FEATURE_LEVEL*& feature_levels, UINT& feature_level_count);
} // namespace D3D11
} // namespace SR
} // namespace Effects
} // namespace Luma
