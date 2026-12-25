#pragma once

#include <d3d12.h>

#include "Effects/SMAA/Smaa.hpp"

namespace Luma {
namespace Effects {
namespace SMAA {
namespace D3D12 {

// Enable Game::Options::smaa. From a graphics draw with Luma's extended root signature and texture table.
// Inputs are full-size single-sample textures already readable by the pixel shader, held by the caller through execution.
// Optional edge_source is perceptual color for a linear source, predication is depth. target is a distinct GetTexture
// render target entry, left shader-readable like DrawFullscreen.
bool Draw(ID3D12GraphicsCommandList* command_list, ID3D12Resource* source, uint64_t target, const Options& options = {},
   ID3D12Resource* edge_source = nullptr, ID3D12Resource* predication = nullptr);
} // namespace D3D12
} // namespace SMAA
} // namespace Effects
} // namespace Luma
