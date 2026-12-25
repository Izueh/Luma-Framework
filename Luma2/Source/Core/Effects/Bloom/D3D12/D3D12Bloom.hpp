#pragma once

#include <d3d12.h>

#include "Effects/Bloom/Bloom.hpp"

namespace Luma::Effects::Bloom::D3D12 {

// From a graphics draw with an extended root signature and nonzero binding space.
// Source must be pixel-readable and live through execution. Draw leaves the distinct managed
// target entry shader-readable. GeneratePyramid returns an AddRef'd shader-readable resource.
// Enable Game::Options::bloom. The next invocation may overwrite the result.
bool GeneratePyramid(ID3D12GraphicsCommandList* list, ID3D12Resource* source, ID3D12Resource** result, const Params& params = {});
bool Draw(ID3D12GraphicsCommandList* list, ID3D12Resource* source, uint64_t target, const Params& params = {});
void ReleaseDeviceObjects(ID3D12Device* device);
} // namespace Luma::Effects::Bloom::D3D12
