#pragma once

#include <cstdint>
#include <span>

#include <d3d12.h>

#include "Resources/ResourcePool.hpp"

namespace Luma {
namespace Resources {
namespace Pool {
namespace D3D12 {

using ReleaseFn = ULONG(STDMETHODCALLTYPE*)(ID3D12Resource*);
using MapFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Resource*, UINT, const D3D12_RANGE*, void**);
using UnmapFn = void(STDMETHODCALLTYPE*)(ID3D12Resource*, UINT, const D3D12_RANGE*);

void SetOriginalFunctions(ReleaseFn release_fn, MapFn map_fn, UnmapFn unmap_fn);

// Returns true when an idle pooled resource satisfies the request and populates `*out_resource` with +1 ref for the caller.
bool TryAcquireCommitted(ID3D12Device* device, const D3D12_HEAP_PROPERTIES* heap, D3D12_HEAP_FLAGS heap_flags, const D3D12_RESOURCE_DESC& desc,
   D3D12_RESOURCE_STATES initial_state, const D3D12_CLEAR_VALUE* clear, REFIID riid, void** out_resource);

// On a pool miss, returns true if the buffer should be allocated at `out_bucket_width` for future reuse.
bool PrepareBucketDesc(const D3D12_HEAP_PROPERTIES* heap, D3D12_HEAP_FLAGS heap_flags, const D3D12_RESOURCE_DESC& desc,
   D3D12_RESOURCE_STATES initial_state, uint64_t& out_bucket_width);

// Tracks a newly created committed game resource (for pooling and/or time-budgeted deferred release).
void RegisterCommitted(ID3D12Device* device, ID3D12Resource* resource, const D3D12_HEAP_PROPERTIES* heap, D3D12_HEAP_FLAGS heap_flags,
   const D3D12_RESOURCE_DESC& requested_desc, uint64_t allocated_width, D3D12_RESOURCE_STATES initial_state, bool allow_pool);

// Intercepts ID3D12Resource::Release on tracked resources. Returns true if handled (caller returns `out_remaining`).
bool OnRelease(ID3D12Resource* resource, ReleaseFn orig_release, ULONG& out_remaining);
void OnMap(ID3D12Resource* resource, UINT subresource);
void OnUnmap(ID3D12Resource* resource, UINT subresource);
void OnGetGPUVirtualAddress(ID3D12Resource* resource);

// Spoofs bucket-rounded width back to what the game requested.
void SpoofDesc(ID3D12Resource* resource, D3D12_RESOURCE_DESC& desc);
void SpoofDesc(ID3D12Resource* resource, D3D12_RESOURCE_DESC1& desc);

// Copy-path, barrier state tracking, and submission GPU fence tracking.
std::span<const D3D12_RESOURCE_BARRIER> PreResourceBarrier(ID3D12GraphicsCommandList* command_list, std::span<const D3D12_RESOURCE_BARRIER> barriers);
void PrepareCopyResource(ID3D12GraphicsCommandList* command_list, ID3D12Resource* resource, UINT subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES);
void RecordCommandListUse(ID3D12GraphicsCommandList* command_list, ID3D12Resource* resource);
void ForgetCommandList(ID3D12GraphicsCommandList* command_list);
void OnExecuteCommandLists(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* command_lists);

// Present-frame maintenance: retires completed buffers, evicts long-idle pool entries, drains deferred releases on budget.
void OnPresent(ID3D12Device* device);
void FlushDevice(ID3D12Device* device);
void ReleaseDeviceObjects(ID3D12Device* device);
} // namespace D3D12
} // namespace Pool
} // namespace Resources
} // namespace Luma
