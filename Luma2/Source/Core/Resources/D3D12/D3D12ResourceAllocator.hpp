#pragma once

#include <cstdint>
#include <optional>

#include <d3d12.h>

#include "Resources/ResourceAllocator.hpp"

namespace Luma {
namespace Resources {
namespace Allocator {
namespace D3D12 {

struct Texture
{
   // Held by the allocator: valid until the key is acquired with what doesn't fit it, invalidated, released or the device is. A
   // command list that uses it references it (Reference) to keep it alive until it has executed.
   ID3D12Resource* resource = nullptr;
   // Non-shader-visible descriptors, kept by the key when its texture is recreated. Zero for a usage the texture doesn't have.
   D3D12_CPU_DESCRIPTOR_HANDLE rtv = {};
   D3D12_CPU_DESCRIPTOR_HANDLE srv = {};
   D3D12_CPU_DESCRIPTOR_HANDLE uav = {};
   D3D12_CPU_DESCRIPTOR_HANDLE dsv = {};
   TextureDesc desc;
   D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
   bool created = false; // By this Acquire: its contents are undefined
};

struct ReferencedTexture
{
   ID3D12Resource* resource = nullptr;
   D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
};

// A texture from the device's pool for work recorded on `command_list`, which keeps it until it has executed: it goes back to the
// pool then. It's in `state` when returned. A caller that changes its state records it with SetState (or Transition) so the next user
// gets it in the state it asks for. A handle: nothing to release.
struct Transient
{
   explicit operator bool() const { return resource != nullptr; }

   ID3D12Resource* Get() const { return resource; }

   // Records a barrier on `command_list` from the state the texture is in
   void Transition(ID3D12GraphicsCommandList* command_list, D3D12_RESOURCE_STATES state);
   void SetState(D3D12_RESOURCE_STATES state);

   ID3D12Resource* resource = nullptr;
   void* entry = nullptr; // The pool's, opaque
};

// When the game creates the device, and when it releases it: every texture goes (no list of it runs any more)
void CreateDeviceObjects(ID3D12Device* device);
void ReleaseDeviceObjects(ID3D12Device* device);

// Any thread: the texture `key` names on `device`, created in `initial_state` when it has none or what it has doesn't fit `desc`.
// Its state is the caller's to keep (Find, SetState) and starts at `initial_state` with each new texture.
std::optional<Texture> Acquire(ID3D12Device* device, uint64_t key, const TextureDesc& desc, D3D12_RESOURCE_STATES initial_state);
std::optional<Texture> Find(ID3D12Device* device, uint64_t key);

// Empty if the key has no texture matching expected (null accepts any). A match with failed list retention has a null resource.
std::optional<ReferencedTexture> ReferenceWithState(ID3D12GraphicsCommandList* command_list, ID3D12Device* device, uint64_t key, ID3D12Resource* expected = nullptr);
// The key's texture, kept alive by `command_list` until it has executed. Null if it has none.
ID3D12Resource* Reference(ID3D12GraphicsCommandList* command_list, ID3D12Device* device, uint64_t key);
// Pass the recorded resource to avoid updating a replacement under the same key.
void SetState(ID3D12Device* device, uint64_t key, D3D12_RESOURCE_STATES state, ID3D12Resource* expected = nullptr);
// The key's texture goes (lists that referenced it keep it until they've executed). Its descriptors stay with the key.
void Release(ID3D12Device* device, uint64_t key);
// Drops the textures whose description opted into `reason`
void Invalidate(ID3D12Device* device, Database::Invalidation reason);

Transient AcquireTransient(ID3D12GraphicsCommandList* command_list, const D3D12_RESOURCE_DESC& desc, D3D12_RESOURCE_STATES state);
} // namespace D3D12
} // namespace Allocator
} // namespace Resources
} // namespace Luma
