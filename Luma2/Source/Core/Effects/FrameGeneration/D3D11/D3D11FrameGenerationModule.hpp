#pragma once

#include "Effects/FrameGeneration/D3D11/D3D11FrameGeneration.hpp"
#include "Effects/FrameGeneration/FrameGenerationModule.hpp"

namespace Luma {
namespace Effects {
namespace FG {

// Core's present and display composition integration. Games supply database tags.
void UpdateAtPresent(ID3D11Device* device, ID3D11DeviceContext* context, bool attached, bool mirror);
// Null suppresses the raw HUD-less tag when required display composition failed.
void SetComposedHudless(ID3D11DeviceContext* context, ID3D11Resource* hudless);
} // namespace FG
} // namespace Effects
} // namespace Luma
