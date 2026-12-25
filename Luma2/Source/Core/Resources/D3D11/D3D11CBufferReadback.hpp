#pragma once

#include <d3d11.h>
#include <mutex>
#include <unordered_map>

#include "Common/ShaderStage.hpp"
#include "Resources/CBufferReadback.hpp"

namespace Luma {
namespace Resources {
namespace CBufferReadback {
namespace D3D11 {

// Immediate context only. Waits for the GPU. Reads the entire requested range or returns false.
// For a slot the offset is relative to the bound window, including on D3D11.1.
bool ReadBytes(ID3D11DeviceContext* context, ID3D11Buffer* buffer, UINT byte_offset, std::span<std::byte> out);
bool ReadBytes(ID3D11DeviceContext* context, ShaderStage stage, UINT slot, UINT byte_offset, std::span<std::byte> out);

template <typename T, typename... Args>
std::optional<T> Read(ID3D11DeviceContext* context, Args... args)
{
   return Detail::ReadValue<T>([&](std::span<std::byte> out) { return ReadBytes(context, args..., out); });
}

void ReleaseDeviceObjects(ID3D11Device* device);

// Keep one in GameDeviceData. Forward selected buffer writes from on_map, on_unmap (before native Unmap),
// on_update_subresource and every on_resource_destroyed. Tracks CPU write order, not GPU copies or command list execution.
class ShadowCache
{
public:
   void OnMap(ID3D11DeviceContext* context, ID3D11Resource* resource, D3D11_MAP type, const D3D11_MAPPED_SUBRESOURCE& mapped);
   void OnUnmap(ID3D11DeviceContext* context, ID3D11Resource* resource);
   void OnUpdateSubresource(ID3D11Resource* resource, const D3D11_BOX* box, const void* data, UINT copy_flags = 0);
   void OnResourceDestroyed(const ID3D11Resource* resource);
   bool ReadBytes(const ID3D11Resource* resource, UINT byte_offset, std::span<std::byte> out) const;

   template <typename T>
   std::optional<T> Read(const ID3D11Resource* resource, UINT byte_offset = 0) const
   {
      return Detail::ReadValue<T>([&](std::span<std::byte> out) { return ReadBytes(resource, byte_offset, out); });
   }

private:
   struct Entry
   {
      Detail::ShadowBuffer shadow;
      std::unordered_map<ID3D11DeviceContext*, std::span<const std::byte>> mappings;
   };

   mutable std::mutex mutex;
   std::unordered_map<const ID3D11Resource*, Entry> entries;
};
} // namespace D3D11
} // namespace CBufferReadback
} // namespace Resources
} // namespace Luma
