#pragma once

#include <d3d12.h>

namespace Luma::Resources::Utilities::D3D12 {
bool Copy(ID3D12GraphicsCommandList* list, ID3D12Resource* source, ID3D12Resource* target, D3D12_RESOURCE_STATES source_state = D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATES target_state = D3D12_RESOURCE_STATE_COPY_DEST);
// Compute helpers require Game::Options::bindings.track_compute, a tracked list and typed resources.
// Keep inputs in NON_PIXEL_SHADER_RESOURCE and outputs in UNORDERED_ACCESS through the call.
// In-place operations need typed UAV loads. Copy uses the supplied states and restores them.
void ReleaseDeviceObjects(ID3D12Device* device);
// Single-sample, non-array textures. Mips reads and writes UAVs, starting from level zero.
bool SanitizeRGBA(ID3D12GraphicsCommandList* list, ID3D12Resource* texture);
bool SanitizeAlpha(ID3D12GraphicsCommandList* list, ID3D12Resource* texture);
bool GenerateSanitizedMips(ID3D12GraphicsCommandList* list, ID3D12Resource* texture);
bool KarisAverage(ID3D12GraphicsCommandList* list, ID3D12Resource* source, ID3D12Resource* target);
bool NormalizeLUT3D(ID3D12GraphicsCommandList* list, ID3D12Resource* source, ID3D12Resource* target);
} // namespace Luma::Resources::Utilities::D3D12
