#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include <d3d12.h>
#include <wrl/client.h>

#include "Shaders/D3D12/D3D12Database.hpp"

namespace Luma {
namespace Shaders {
namespace PipelineLibrary {
namespace D3D12 {

struct Stats
{
   uint32_t hits = 0;
   uint32_t misses = 0;
   uint32_t stored = 0;
   uint32_t format_sets = 0;
};

// Any thread: the pipeline stored under `name`, created from `desc` (of `kind`), or null
Microsoft::WRL::ComPtr<ID3D12PipelineState> Load(ID3D12Device* device, const std::wstring& name, Database::D3D12::PipelineKind kind, const void* desc);
// Any thread
void Store(ID3D12Device* device, const std::wstring& name, ID3D12PipelineState* pipeline);
// Any thread
void RecordFormats(uint64_t pipeline, const Database::D3D12::TargetFormats& formats);
// Any thread
std::vector<Database::D3D12::TargetFormats> GetFormats(ID3D12Device* device, uint64_t pipeline);
// Presenting thread: saves to Luma/Cache/Pipelines on a job a few seconds after the last store.
void Save();
void ReleaseDeviceObjects(ID3D12Device* device);

Stats GetStats();
} // namespace D3D12
} // namespace PipelineLibrary
} // namespace Shaders
} // namespace Luma
