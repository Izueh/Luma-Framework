#pragma once

#include <d3d11.h>

#include "Effects/SMAA/Smaa.hpp"

namespace Luma {
namespace Effects {
namespace SMAA {
namespace D3D11 {
// Enable Game::Options::smaa. Full-size, single-sample views, source distinct from target.
// Edge detection wants perceptual color. For linear/HDR blending supply a gamma copy as edge_source.
// Predication optionally raises the threshold away from depth discontinuities.
bool Draw(ID3D11DeviceContext* context, ID3D11ShaderResourceView* source, ID3D11RenderTargetView* target, const Options& options = {},
   ID3D11ShaderResourceView* edge_source = nullptr, ID3D11ShaderResourceView* predication = nullptr);
void ReleaseDeviceObjects(ID3D11Device* device);
} // namespace D3D11
} // namespace SMAA
} // namespace Effects
} // namespace Luma
