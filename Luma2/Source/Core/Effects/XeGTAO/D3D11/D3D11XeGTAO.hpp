#pragma once
#include <d3d11.h>
#include "Effects/XeGTAO/XeGTAO.hpp"

namespace Luma::Effects::XeGTAO::D3D11 {

// Enable Game::Options::xegtao. Full-size single-sample views, distinct scalar float/UNORM output.
// Inputs must be readable, output unbound. Optional normals are signed unit XYZ in view space.
bool Draw(ID3D11DeviceContext* context, ID3D11ShaderResourceView* depth, ID3D11UnorderedAccessView* output, const Params& params, ID3D11ShaderResourceView* normals = nullptr);
void ReleaseDeviceObjects(ID3D11Device* device);
} // namespace Luma::Effects::XeGTAO::D3D11
