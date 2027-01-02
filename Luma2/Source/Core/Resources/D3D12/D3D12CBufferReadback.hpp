#pragma once

#include <d3d12.h>

#include "Resources/CBufferReadback.hpp"

namespace Luma {
namespace Resources {
namespace CBufferReadback {
namespace D3D12 {

// Forward on_map and on_unmap for selected upload buffers. Resource private data owns the shadow.
// While mapped, readers must coordinate with the game's CPU writes. After Unmap only captured ranges are available.
// For a bound CBV by stage and slot see Database::ReadBoundCBuffer and Bindings::Options::track_cbuffers.
void OnMap(ID3D12Resource* resource, void* data);
void OnUnmap(ID3D12Resource* resource, const D3D12_RANGE* written_range);
bool ReadBytes(ID3D12Resource* resource, UINT64 byte_offset, std::span<std::byte> out);

// A recording list cannot supply synchronous GPU results.
bool ReadBytes(ID3D12GraphicsCommandList* command_list, ID3D12Resource* resource, UINT64 byte_offset, std::span<std::byte> out);

template <typename T, typename... Args>
std::optional<T> Read(Args... args)
{
   return Detail::ReadValue<T>([&](std::span<std::byte> out) { return ReadBytes(args..., out); });
}

// Deferred GPU readback. The caller transitions source to COPY_SOURCE, keeps both resources alive and signals
// a fence after submitting the list. Use a dedicated READBACK buffer per outstanding copy, with data starting at zero.
bool RecordCopy(ID3D12GraphicsCommandList* command_list, ID3D12Resource* source, UINT64 byte_offset, ID3D12Resource* readback, UINT64 size);
bool TryReadCopy(ID3D12Resource* readback, ID3D12Fence* fence, UINT64 value, std::span<std::byte> out);
} // namespace D3D12
} // namespace CBufferReadback
} // namespace Resources
} // namespace Luma
