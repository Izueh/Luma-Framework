#include "Resources/D3D12/D3D12CBufferReadback.hpp"

#include <mutex>

#include "Hooks/HookScope.hpp"
#include "Hooks/ObjectLifetime.hpp"
#include "Utils/Debug.hpp"

namespace Luma {
namespace Resources {
namespace CBufferReadback {
namespace D3D12 {
namespace {

struct Upload
{
   std::mutex mutex;
   Detail::ShadowBuffer shadow;
   std::span<const std::byte> mapped;
   UINT depth = 0;
};

UINT64 BufferSize(ID3D12Resource* resource)
{
   if (!resource)
      return 0;
   const auto desc = resource->GetDesc();
   return desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ? desc.Width : 0;
}
} // namespace

void OnMap(ID3D12Resource* resource, void* data)
{
   const UINT64 size = BufferSize(resource);
   if (!size)
      return;
   Upload* upload = Hooks::Lifetime::GetOrCreateState<Upload>(resource, [] { return new Upload; });
   if (!upload)
      return;
   const std::scoped_lock lock(upload->mutex);
   ++upload->depth;
   if (data)
      upload->mapped = {static_cast<const std::byte*>(data), size_t(size)};
}

void OnUnmap(ID3D12Resource* resource, const D3D12_RANGE* written_range)
{
   Upload* upload = resource ? Hooks::Lifetime::GetState<Upload>(resource) : nullptr;
   if (!upload)
      return;
   const std::scoped_lock lock(upload->mutex);
   if (!upload->depth)
      return;
   const size_t begin = written_range ? written_range->Begin : 0;
   const size_t end = written_range ? written_range->End : upload->mapped.size();
   if (begin < end && end <= upload->mapped.size())
      upload->shadow.Write(begin, upload->mapped.subspan(begin, end - begin));
   if (--upload->depth == 0)
      upload->mapped = {};
}

bool ReadBytes(ID3D12Resource* resource, UINT64 byte_offset, std::span<std::byte> out)
{
   Upload* upload = resource ? Hooks::Lifetime::GetState<Upload>(resource) : nullptr;
   if (!upload || out.empty())
      return false;
   const std::scoped_lock lock(upload->mutex);
   if (!upload->depth)
      return upload->shadow.ReadBytes(byte_offset, out);
   if (byte_offset >= upload->mapped.size() || out.size() > upload->mapped.size() - byte_offset)
      return false;
   std::memcpy(out.data(), upload->mapped.data() + byte_offset, out.size());
   return true;
}

bool ReadBytes(ID3D12GraphicsCommandList*, ID3D12Resource*, UINT64, std::span<std::byte>)
{
   LUMA_UNIMPLEMENTED("Resources::CBufferReadback (D3D12 synchronous GPU readback)");
   return false;
}

bool RecordCopy(ID3D12GraphicsCommandList* command_list, ID3D12Resource* source, UINT64 byte_offset, ID3D12Resource* readback, UINT64 size)
{
   Hooks::Scope::Guard scope;
   const UINT64 width = BufferSize(source);
   if (!command_list || !size || source == readback || byte_offset >= width || size > width - byte_offset || size > BufferSize(readback))
      return false;
   command_list->CopyBufferRegion(readback, 0, source, byte_offset, size);
   return true;
}

bool TryReadCopy(ID3D12Resource* readback, ID3D12Fence* fence, UINT64 value, std::span<std::byte> out)
{
   Hooks::Scope::Guard scope;
   if (!fence || out.empty() || out.size() > BufferSize(readback))
      return false;
   const UINT64 completed = fence->GetCompletedValue();
   if (completed == UINT64_MAX || completed < value)
      return false;
   const D3D12_RANGE read = {0, out.size()};
   void* data = nullptr;
   if (FAILED(readback->Map(0, &read, &data)))
      return false;
   std::memcpy(out.data(), data, out.size());
   const D3D12_RANGE written = {};
   readback->Unmap(0, &written);
   return true;
}
} // namespace D3D12
} // namespace CBufferReadback
} // namespace Resources
} // namespace Luma
