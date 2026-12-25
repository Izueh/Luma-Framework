#pragma once

#include <d3d11.h>

#include "Effects/Bloom/Bloom.hpp"

namespace Luma::Effects::Bloom::D3D11 {

// Pass distinct single-sample 2D views. GeneratePyramid returns an AddRef'd SRV.
// Enable Game::Options::bloom. The next invocation may overwrite the result.
bool GeneratePyramid(ID3D11DeviceContext* context, ID3D11ShaderResourceView* source, ID3D11ShaderResourceView** result, const Params& params = {});
bool Draw(ID3D11DeviceContext* context, ID3D11ShaderResourceView* source, ID3D11RenderTargetView* target, const Params& params = {});
void ReleaseDeviceObjects(ID3D11Device* device);
} // namespace Luma::Effects::Bloom::D3D11
