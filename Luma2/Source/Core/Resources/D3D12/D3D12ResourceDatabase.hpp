#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>

#include <d3d12.h>
#include <wrl/client.h>

#include "Resources/ResourceBindings.hpp"
#include "Resources/ResourceDatabase.hpp"

namespace Luma {
namespace Resources {
namespace Database {

// ---- Device lifecycle ----

void CreateDeviceObjects(ID3D12Device* device);
void ReleaseDeviceObjects(ID3D12Device* device);

void ClearFrameTags(ID3D12Device* device);

namespace D3D12 {
using TextureEntriesBySlot = std::array<uint32_t, Bindings::D3D12_TEXTURE_REGISTERS>;
inline constexpr uint32_t NO_TABLE = UINT32_MAX;

struct ResourceSnapshot
{
   EntryResource entry;
   // External tags stay alive through recording. The game still owns their GPU lifetime.
   Microsoft::WRL::ComPtr<ID3D12Resource> external;
};

struct Stats
{
   uint64_t ring_bytes = 0;
   uint32_t chunks = 0;
   uint32_t textures = 0;
   uint32_t tables = 0;
   uint32_t view_tables = 0;
};

// Any thread; returns NO_TABLE when the layout registry is full
uint32_t RegisterTable(const TextureEntriesBySlot& entries);

// ---- Command-list tracking and restore ----

void SetRootSignature(ID3D12GraphicsCommandList* command_list, bool compute, ID3D12RootSignature* root_signature);
void SetPipelineState(ID3D12GraphicsCommandList* command_list, ID3D12PipelineState* pipeline);
void SetRootTable(ID3D12GraphicsCommandList* command_list, bool compute, UINT index, D3D12_GPU_DESCRIPTOR_HANDLE table);
void SetComputeConstants(ID3D12GraphicsCommandList* command_list, UINT index, UINT count, const void* values, UINT offset);
void SetRootDescriptor(ID3D12GraphicsCommandList* command_list, bool compute, UINT index, D3D12_GPU_VIRTUAL_ADDRESS address);
void SetRenderTargets(ID3D12GraphicsCommandList* command_list, UINT count, const D3D12_CPU_DESCRIPTOR_HANDLE* render_targets, BOOL single_range,
   const D3D12_CPU_DESCRIPTOR_HANDLE* depth_stencil);
void SetDescriptorHeaps(ID3D12GraphicsCommandList* command_list, UINT count, ID3D12DescriptorHeap* const* heaps);
void ForgetList(ID3D12GraphicsCommandList* command_list);
// Restores the game's tracked heaps, root signatures, root arguments, pipeline state, and render targets after an SR/custom pass
void RestoreListState(ID3D12GraphicsCommandList* command_list);
// Luma bound its own extended `root_signature` for a pass: BindRequested binds into it, RestoreListState brings back the game's
void SetPassRootSignature(ID3D12GraphicsCommandList* command_list, bool compute, ID3D12RootSignature* root_signature);
void NamePipeline(ID3D12PipelineState* pipeline, uint64_t name_hash);
ID3D12DescriptorHeap* GetBoundHeap(ID3D12GraphicsCommandList* command_list);

// ---- Managed texture lifetime and state ----

ID3D12Resource* ReferenceResource(ID3D12GraphicsCommandList* command_list, uint64_t name_hash);

// Resolve the batch under the database lock. The list retains managed textures and copies through execution.
void ReferenceResources(ID3D12GraphicsCommandList* command_list, ID3D12Device* device, std::span<const uint64_t> names, std::span<ResourceSnapshot> resources);
// Luma's own texture for the entry (FindTexture), kept alive for the list. Null without one.
ID3D12Resource* ReferenceTexture(ID3D12GraphicsCommandList* command_list, uint64_t name_hash);

// ---- Luma bindings ----

// Returns false when the texture table can't be bound (caller falls back to game's shaders)
bool BindRequested(ID3D12GraphicsCommandList* command_list, bool compute, std::span<const uint32_t> entries, const CustomData& custom = {}, uint32_t table = NO_TABLE);
#if DEVELOPMENT
std::span<const std::byte> GetBoundCbuffer(ID3D12GraphicsCommandList* command_list, ShaderStage stage, uint32_t entry);
#endif
void BindForBundle(ID3D12GraphicsCommandList* command_list);
// Binds the source in slot 0 of Luma's graphics table. The caller keeps it alive until the list executes.
bool BindCopySource(ID3D12GraphicsCommandList* command_list, ID3D12Resource* source, const D3D12_SHADER_RESOURCE_VIEW_DESC* desc = nullptr);

// ---- Stats ----

Stats GetStats();
} // namespace D3D12
} // namespace Database
} // namespace Resources
} // namespace Luma
