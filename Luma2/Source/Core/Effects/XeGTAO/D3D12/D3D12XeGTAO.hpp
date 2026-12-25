#pragma once
#include <d3d12.h>
#include "Effects/XeGTAO/XeGTAO.hpp"

namespace Luma::Effects::XeGTAO::D3D12 {

// Enable Game::Options::xegtao. Use a tracked direct or compute list on one ordered queue.
// Caller keeps full-size textures alive and in NON_PIXEL_SHADER_RESOURCE (depth, optional signed
// view-space unit normals) and UNORDERED_ACCESS (distinct scalar float/UNORM output) through Draw.
// Specify a typed depth SRV format for typeless inputs. The resource states are preserved.
bool Draw(ID3D12GraphicsCommandList* command_list, ID3D12Resource* depth, ID3D12Resource* output, const Params& params, ID3D12Resource* normals = nullptr, DXGI_FORMAT depth_format = DXGI_FORMAT_UNKNOWN);
void ReleaseDeviceObjects(ID3D12Device* device);
} // namespace Luma::Effects::XeGTAO::D3D12
