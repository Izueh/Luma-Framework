#pragma once

#include <cstdint>
#include <optional>

#include <d3d12.h>

#include "Draw/Draw.hpp"

namespace Luma {
namespace Draw {
namespace D3D12 {

void RecordRootSignature(ID3D12GraphicsCommandList* command_list, ID3D12RootSignature* root_signature);
void RecordRenderTargets(ID3D12GraphicsCommandList* command_list, UINT count, const D3D12_CPU_DESCRIPTOR_HANDLE* render_targets, BOOL single_range,
   const D3D12_CPU_DESCRIPTOR_HANDLE* depth_stencil);
void RecordViewports(ID3D12GraphicsCommandList* command_list, UINT count, const D3D12_VIEWPORT* viewports);
void RecordScissorRects(ID3D12GraphicsCommandList* command_list, UINT count, const D3D12_RECT* rects);
void RecordTopology(ID3D12GraphicsCommandList* command_list, D3D12_PRIMITIVE_TOPOLOGY topology);
void ForgetList(ID3D12GraphicsCommandList* command_list);
std::optional<D3D12_VIEWPORT> GetViewport(ID3D12GraphicsCommandList* command_list, UINT index = 0);

// Inside a Luma scope: restores recorded render targets, viewports, scissors, topology and pipeline only.
void Restore(ID3D12GraphicsCommandList* command_list);
// The game released the device: drop cached graphics and compute objects.
void ReleaseComputeDeviceObjects(ID3D12Device* device);
void ReleaseDeviceObjects(ID3D12Device* device);
} // namespace D3D12
} // namespace Draw
} // namespace Luma
