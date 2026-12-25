#pragma once

#include <cstdint>
#include <optional>

#include <d3d11.h>
#include <d3d12.h>

#include "Resources/ResourceAllocator.hpp"

namespace Luma {
namespace Resources {
namespace Allocator {
namespace D3D11 {

struct Texture
{
   // Held by the allocator: valid until the key is acquired with what doesn't fit it, invalidated, released or the device is. D3D11
   // keeps what the GPU still uses alive itself.
   ID3D11Texture2D* resource = nullptr;
   ID3D11ShaderResourceView* srv = nullptr;
   ID3D11RenderTargetView* rtv = nullptr;
   ID3D11UnorderedAccessView* uav = nullptr;
   ID3D11DepthStencilView* dsv = nullptr;
   // Sharing::D3D12: the texture opened on the D3D12 device it's shared with
   ID3D12Resource* shared = nullptr;
   TextureDesc desc;
   bool created = false; // By this Acquire: its contents are undefined
};

// For Sharing::D3D12: the D3D12 device that opens the texture, and the fence its queue signals. A replaced texture's D3D12 side is
// released once `fence` reaches `fence_value` (the last value signaled after work that may use it).
struct SharedWith
{
   ID3D12Device* device = nullptr;
   ID3D12Fence* fence = nullptr;
   uint64_t fence_value = 0;
};

// A texture from the device's pool for the length of a call: it goes back when this is destroyed. D3D11 orders the GPU work that
// uses it, so it can be handed out again right away.
class Transient
{
public:
   Transient() = default;
   Transient(Transient&& other) noexcept;
   Transient& operator=(Transient&& other) noexcept;
   ~Transient();

   explicit operator bool() const { return resource != nullptr; }

   ID3D11Texture2D* Get() const { return resource; }

private:
   friend Transient AcquireTransient(ID3D11Device* device, const D3D11_TEXTURE2D_DESC& desc);
   ID3D11Texture2D* resource = nullptr;
   void* entry = nullptr;
   void* state = nullptr;
};

void CreateDeviceObjects(ID3D11Device* device);
// When the game releases the device: every texture goes
void ReleaseDeviceObjects(ID3D11Device* device);

// Any thread: the texture `key` names on `device`, created when it has none or what it has doesn't fit `desc`
std::optional<Texture> Acquire(ID3D11Device* device, uint64_t key, const TextureDesc& desc, const SharedWith& shared = {});
std::optional<Texture> Find(ID3D11Device* device, uint64_t key);
void Release(ID3D11Device* device, uint64_t key, const SharedWith& shared = {});
// Drops the textures whose description opted into `reason`
void Invalidate(ID3D11Device* device, Database::Invalidation reason);
// Releases the D3D12 sides of replaced shared textures whose fence has passed
void ReleaseRetired(ID3D11Device* device);

Transient AcquireTransient(ID3D11Device* device, const D3D11_TEXTURE2D_DESC& desc);
} // namespace D3D11
} // namespace Allocator
} // namespace Resources
} // namespace Luma
