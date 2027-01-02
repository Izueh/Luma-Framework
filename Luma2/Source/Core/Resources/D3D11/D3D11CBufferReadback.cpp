#include "Resources/D3D11/D3D11CBufferReadback.hpp"

#include <wrl/client.h>

#include "Common/DeviceTable.hpp"
#include "Hooks/D3D11/D3D11Stages.hpp"
#include "Hooks/DeviceProxy.hpp"
#include "Hooks/HookScope.hpp"

namespace Luma {
namespace Resources {
namespace CBufferReadback {
namespace D3D11 {
namespace {

using Microsoft::WRL::ComPtr;

struct Staging
{
   std::mutex mutex;
   ComPtr<ID3D11Buffer> buffer;
   UINT capacity = 0;
};

DeviceTable<Staging> staging;

UINT BufferSize(ID3D11Resource* resource)
{
   if (!resource)
      return 0;
   D3D11_RESOURCE_DIMENSION dimension;
   resource->GetType(&dimension);
   if (dimension != D3D11_RESOURCE_DIMENSION_BUFFER)
      return 0;
   D3D11_BUFFER_DESC desc;
   static_cast<ID3D11Buffer*>(resource)->GetDesc(&desc);
   return desc.BindFlags & D3D11_BIND_CONSTANT_BUFFER ? desc.ByteWidth : 0;
}
} // namespace

void ReleaseDeviceObjects(ID3D11Device* device)
{
   staging.Erase(Hooks::DeviceProxy::GetDeviceKey(device));
}

bool ReadBytes(ID3D11DeviceContext* context, ID3D11Buffer* buffer, UINT byte_offset, std::span<std::byte> out)
{
   Hooks::Scope::Guard scope;
   if (!context || context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE || !buffer || out.empty())
      return false;
   D3D11_BUFFER_DESC desc;
   buffer->GetDesc(&desc);
   if (byte_offset >= desc.ByteWidth || out.size() > desc.ByteWidth - byte_offset)
      return false;
   ComPtr<ID3D11Device> device, owner;
   context->GetDevice(&device);
   buffer->GetDevice(&owner);
   const void* key = Hooks::DeviceProxy::GetDeviceKey(device.Get());
   if (!key || key != Hooks::DeviceProxy::GetDeviceKey(owner.Get()))
      return false;

   // Copy complete constant registers and trim on the CPU. An ordinary buffer may end in a partial register.
   const UINT left = byte_offset & ~15u;
   const UINT right = UINT(std::min<size_t>(desc.ByteWidth, (byte_offset + out.size() + 15) & ~size_t(15)));
   const UINT size = right - left;
   Staging& cache = *staging.FindOrCreate(key);
   const std::scoped_lock lock(cache.mutex);
   if (cache.capacity < size)
   {
      D3D11_BUFFER_DESC staging_desc = {};
      staging_desc.ByteWidth = size;
      staging_desc.Usage = D3D11_USAGE_STAGING;
      staging_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
      ComPtr<ID3D11Buffer> replacement;
      if (FAILED(device->CreateBuffer(&staging_desc, nullptr, &replacement)))
         return false;
      cache.buffer = std::move(replacement);
      cache.capacity = size;
   }
   const D3D11_BOX box = {left, 0, 0, right, 1, 1};
   context->CopySubresourceRegion(cache.buffer.Get(), 0, 0, 0, 0, buffer, 0, &box);
   D3D11_MAPPED_SUBRESOURCE mapped;
   if (FAILED(context->Map(cache.buffer.Get(), 0, D3D11_MAP_READ, 0, &mapped)))
      return false;
   std::memcpy(out.data(), static_cast<const std::byte*>(mapped.pData) + (byte_offset - left), out.size());
   context->Unmap(cache.buffer.Get(), 0);
   return true;
}

bool ReadBytes(ID3D11DeviceContext* context, ShaderStage stage, UINT slot, UINT byte_offset, std::span<std::byte> out)
{
   if (!context || stage > ShaderStage::Compute || slot >= D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT || out.empty())
      return false;
   Hooks::Scope::Guard scope;
   ComPtr<ID3D11DeviceContext1> context1;
   context->QueryInterface(IID_PPV_ARGS(&context1));
   ComPtr<ID3D11Buffer> buffer;
   UINT first = 0, count = D3D11_REQ_CONSTANT_BUFFER_ELEMENT_COUNT;
   Hooks::D3D11::WithStage(stage, [&]<ShaderStage Stage>() {
      using Traits = Hooks::D3D11::StageTraits<Stage>;
      if (context1)
         (context1.Get()->*Traits::GetConstantBuffers1)(slot, 1, &buffer, &first, &count);
      else
         (context->*Traits::GetConstantBuffers)(slot, 1, &buffer);
   });
   const uint64_t offset = uint64_t(first) * 16 + byte_offset;
   const uint64_t window = uint64_t(count) * 16;
   return buffer && offset <= UINT_MAX && byte_offset < window && out.size() <= window - byte_offset && ReadBytes(context, buffer.Get(), UINT(offset), out);
}

void ShadowCache::OnMap(ID3D11DeviceContext* context, ID3D11Resource* resource, D3D11_MAP type, const D3D11_MAPPED_SUBRESOURCE& mapped)
{
   if (!mapped.pData || type == D3D11_MAP_READ)
      return;
   const UINT size = BufferSize(resource);
   if (!size)
      return;
   const std::scoped_lock lock(mutex);
   entries[resource].mappings[context] = {static_cast<const std::byte*>(mapped.pData), size};
}

void ShadowCache::OnUnmap(ID3D11DeviceContext* context, ID3D11Resource* resource)
{
   const std::scoped_lock lock(mutex);
   const auto entry = entries.find(resource);
   if (entry == entries.end())
      return;
   auto& mappings = entry->second.mappings;
   const auto mapped = mappings.find(context);
   if (mapped == mappings.end())
      return;
   entry->second.shadow.Write(0, mapped->second);
   mappings.erase(mapped);
}

void ShadowCache::OnUpdateSubresource(ID3D11Resource* resource, const D3D11_BOX* box, const void* data, UINT copy_flags)
{
   const UINT size = BufferSize(resource);
   const UINT begin = box ? box->left : 0;
   const UINT end = box ? box->right : size;
   if (!data || begin >= end || end > size)
      return;
   const std::scoped_lock lock(mutex);
   auto& shadow = entries[resource].shadow;
   if (copy_flags & D3D11_COPY_DISCARD)
      shadow = {};
   shadow.Write(begin, {static_cast<const std::byte*>(data), end - begin});
}

void ShadowCache::OnResourceDestroyed(const ID3D11Resource* resource)
{
   const std::scoped_lock lock(mutex);
   entries.erase(resource);
}

bool ShadowCache::ReadBytes(const ID3D11Resource* resource, UINT byte_offset, std::span<std::byte> out) const
{
   const std::scoped_lock lock(mutex);
   const auto entry = entries.find(resource);
   return !out.empty() && entry != entries.end() && entry->second.shadow.ReadBytes(byte_offset, out);
}
} // namespace D3D11
} // namespace CBufferReadback
} // namespace Resources
} // namespace Luma
