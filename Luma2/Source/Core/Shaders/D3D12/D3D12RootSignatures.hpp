#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "Shaders/D3D12/D3D12Database.hpp"

struct ID3D12Device;

namespace Luma {
namespace Shaders {
namespace RootSignatures {
namespace D3D12 {

// Luma's root parameters after the game's, in this order: LumaSettings and LumaData as root CBVs, every stage
inline constexpr uint32_t LUMA_PARAMETER_COUNT = 2;
// Then, when the signature has room and Luma has a space of its own, a table of Luma's textures (Resources::Bindings'
// D3D12_TEXTURE_REGISTERS SRVs from D3D12_FIRST_TEXTURE_REGISTER, in its space), pointing into the bound heap's tail
inline constexpr uint32_t LUMA_TABLE_PARAMETER = LUMA_PARAMETER_COUNT; // After the first of Luma's
inline constexpr uint32_t LUMA_DWORDS = LUMA_PARAMETER_COUNT * 2 + 1;

struct Extended
{
   std::vector<uint8_t> blob;
   uint32_t luma_parameter = 0;
   bool table = false;
   bool static_samplers = false;
};

// Any thread: a pipeline desc whose root signature comes with it rewritten to name the extended one: no root signature with one
// embedded in a shader (an RTS0 chunk), or a serialized root signature subobject. `desc` is of `kind`; the result is the new
// desc (the struct, or the stream) and the memory it points into. Empty when nothing changes.
struct RewrittenDesc
{
   std::vector<std::byte> bytes;
   std::vector<std::byte> stream; // A stream desc's stream, which `bytes` points to
};

// Any thread: appends parameters without changing existing indices or the signature version.
// Empty, asserted once and logged, for >64 DWORDs, occupied Luma registers or an unreadable blob.
Extended Extend(std::span<const uint8_t> blob);

std::optional<RewrittenDesc> RewritePipelineDesc(ID3D12Device* device, Database::D3D12::PipelineKind kind, const void* desc);

void ReleaseDeviceObjects(ID3D12Device* device);
std::vector<D3D12_STATIC_SAMPLER_DESC> GetStaticSamplers();
uint32_t GetAnisotropicStaticSamplerSignatures();
} // namespace D3D12
} // namespace RootSignatures
} // namespace Shaders
} // namespace Luma
