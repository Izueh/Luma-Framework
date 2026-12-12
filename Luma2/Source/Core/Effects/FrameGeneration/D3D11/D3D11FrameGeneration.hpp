#pragma once

#include <d3d11.h>

#include "Effects/FrameGeneration/FrameGeneration.hpp"

namespace Luma {
namespace Effects {
namespace FG {
void CreateDeviceObjects(ID3D11Device* device);
void ReleaseDeviceObjects(ID3D11Device* device);

// At the game's TAA draw: copies the tagged Scene::DEPTH and Scene::MOTION_VECTORS into the textures shared with the D3D12 swapchain
// proxy, where FG runs at the present
void CaptureInputs(ID3D11DeviceContext* context, bool dynamic_resolution);
void CaptureHudless(ID3D11DeviceContext* context, ID3D11Resource* hudless, ID3D11Resource* ui = nullptr);
// Before the proxy presents: the frame's constants, and the HUD-less and UI textures a mod tagged in the resource database
void UpdateAtPresent(ID3D11Device* device, ID3D11DeviceContext* context);
} // namespace FG
} // namespace Effects
} // namespace Luma
