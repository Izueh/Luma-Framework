#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>

#include <d3d12.h>

#include "Resources/ResourceBindings.hpp"
#include "Resources/ResourceDatabase.hpp"

namespace Luma {
namespace Resources {
namespace Database {
// Device lifecycle
void CreateDeviceObjects(ID3D12Device* device);
void ReleaseDeviceObjects(ID3D12Device* device);

// Runtime textures: zero-copy per-frame tags and persistent managed textures
void TagResource(ID3D12Device* device, uint64_t name_hash, ID3D12Resource* resource);
ID3D12Resource* TagBoundSRV(ID3D12GraphicsCommandList* command_list, ShaderStage stage, UINT slot, uint64_t name_hash);
ID3D12Resource* TagBoundRTV(ID3D12GraphicsCommandList* command_list, UINT slot, uint64_t name_hash);
ID3D12Resource* TagBoundDSV(ID3D12GraphicsCommandList* command_list, uint64_t name_hash);
ID3D12Resource* EnsureTexture(ID3D12Device* device, uint64_t name_hash, UINT width, UINT height, DXGI_FORMAT format, D3D12_RESOURCE_FLAGS flags,
   D3D12_RESOURCE_STATES initial_state = D3D12_RESOURCE_STATE_COMMON);
ID3D12Resource* GetResource(ID3D12Device* device, uint64_t name_hash);
D3D12_CPU_DESCRIPTOR_HANDLE GetRTV(ID3D12Device* device, uint64_t name_hash);
D3D12_CPU_DESCRIPTOR_HANDLE GetSRV(ID3D12Device* device, uint64_t name_hash);
D3D12_CPU_DESCRIPTOR_HANDLE GetUAV(ID3D12Device* device, uint64_t name_hash);
void ClearFrameTags(ID3D12Device* device);

namespace D3D12 {
// Table registration
using TextureEntriesBySlot = std::array<uint32_t, Bindings::D3D12_TEXTURE_REGISTERS>;
inline constexpr uint32_t NO_TABLE = UINT32_MAX;
// Any thread; returns NO_TABLE when no fixed tail slot remains
uint32_t RegisterTable(const TextureEntriesBySlot& entries);

// Command-list tracking and restore
void SetRootSignature(ID3D12GraphicsCommandList* command_list, bool compute, ID3D12RootSignature* root_signature);
void SetPipelineState(ID3D12GraphicsCommandList* command_list, ID3D12PipelineState* pipeline);
void SetRootTable(ID3D12GraphicsCommandList* command_list, bool compute, UINT index, D3D12_GPU_DESCRIPTOR_HANDLE table);
void SetRootDescriptor(ID3D12GraphicsCommandList* command_list, bool compute, UINT index, D3D12_GPU_VIRTUAL_ADDRESS address);
void SetRenderTargets(ID3D12GraphicsCommandList* command_list, UINT count, const D3D12_CPU_DESCRIPTOR_HANDLE* render_targets, BOOL single_range,
   const D3D12_CPU_DESCRIPTOR_HANDLE* depth_stencil);
void SetDescriptorHeaps(ID3D12GraphicsCommandList* command_list, UINT count, ID3D12DescriptorHeap* const* heaps);
void ForgetList(ID3D12GraphicsCommandList* command_list);
// Restores the game's tracked heaps, root signatures, root arguments, pipeline state, and render targets after an SR/custom pass
void RestoreListState(ID3D12GraphicsCommandList* command_list);
ID3D12DescriptorHeap* GetBoundHeap(ID3D12GraphicsCommandList* command_list);

// Bound-resource queries
// Reads the constant buffer bound at `slot` (space 0) of `stage` directly from its mapped upload heap.
bool ReadBoundCBuffer(ID3D12GraphicsCommandList* command_list, ShaderStage stage, UINT slot, std::span<std::byte> destination);

// Managed texture lifetime and state
ID3D12Resource* ReferenceResource(ID3D12GraphicsCommandList* command_list, uint64_t name_hash);
// Resolves the names under one store lock. The output span matches the names in size and order, with null for missing resources.
// Tagged resources take precedence. Managed textures are retained for the list.
void ReferenceResources(ID3D12GraphicsCommandList* command_list, ID3D12Device* device, std::span<const uint64_t> names, std::span<ID3D12Resource*> resources);
D3D12_RESOURCE_STATES GetManagedState(ID3D12Device* device, uint64_t name_hash);
std::optional<D3D12_RESOURCE_STATES> GetActiveManagedState(ID3D12Device* device, uint64_t name_hash);
void SetManagedState(ID3D12Device* device, uint64_t name_hash, D3D12_RESOURCE_STATES state);

// Luma bindings
// Returns false when the texture table can't be bound (caller falls back to game's shaders)
bool BindRequested(ID3D12GraphicsCommandList* command_list, bool compute, std::span<const uint32_t> entries, const CustomData& custom = {}, uint32_t table = NO_TABLE);
#if DEVELOPMENT
std::span<const std::byte> GetBoundCbuffer(ID3D12GraphicsCommandList* command_list, ShaderStage stage, uint32_t entry);
#endif
void BindForBundle(ID3D12GraphicsCommandList* command_list);
// Binds the source in slot 0 of Luma's graphics table. The caller keeps it alive until the list executes.
bool BindCopySource(ID3D12GraphicsCommandList* command_list, ID3D12Resource* source, const D3D12_SHADER_RESOURCE_VIEW_DESC* desc = nullptr);

// Stats
struct Stats
{
   uint64_t ring_bytes = 0;
   uint32_t chunks = 0;
   uint32_t textures = 0;
   uint32_t tables = 0;
   uint32_t view_tables = 0;
};

Stats GetStats();
} // namespace D3D12
} // namespace Database
} // namespace Resources
} // namespace Luma
