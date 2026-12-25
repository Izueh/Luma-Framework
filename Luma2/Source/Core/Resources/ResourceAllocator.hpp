#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <string_view>

#include <dxgiformat.h>

#include "Resources/ResourceTypes.hpp"

namespace Luma {
namespace Resources {
namespace Allocator {

enum class Usage : uint8_t
{
   None = 0,
   ShaderRead = 1 << 0,
   RenderTarget = 1 << 1,
   UnorderedAccess = 1 << 2,
   DepthStencil = 1 << 3,
};

constexpr Usage operator|(Usage a, Usage b)
{
   return Usage(uint8_t(a) | uint8_t(b));
}

constexpr Usage operator&(Usage a, Usage b)
{
   return Usage(uint8_t(a) & uint8_t(b));
}

constexpr bool HasUsage(Usage value, Usage flag)
{
   return (uint8_t(value) & uint8_t(flag)) != 0;
}

enum class Sharing : uint8_t
{
   None,
   // D3D11 only: the texture is also opened on a D3D12 device (the interop's), see D3D11::SharedWith
   D3D12,
};

struct TextureDesc
{
   std::string_view name; // For the stats and the debug layer
   uint32_t width = 0;
   uint32_t height = 0;
   uint16_t depth = 1; // > 1 creates a TEXTURE3D resource
   DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
   Usage usage = Usage::ShaderRead;
   Sharing sharing = Sharing::None;
   Database::Invalidation invalidation = Database::Invalidation::None;
};

// A texture of the same size, format and sharing, with at least the usage asked for, is kept. Any other change recreates it: shaders
// may read a texture's size.
constexpr bool Fits(const TextureDesc& existing, const TextureDesc& requested)
{
   return existing.width == requested.width && existing.height == requested.height && existing.depth == requested.depth &&
      existing.format == requested.format && existing.sharing == requested.sharing && (existing.usage & requested.usage) == requested.usage;
}

struct Stats
{
   uint32_t textures = 0;
   uint64_t bytes = 0;
   uint32_t transient_textures = 0;
   uint64_t transient_bytes = 0;
   uint64_t created = 0; // Persistent textures created, recreations included
   uint64_t transient_hits = 0;
   uint64_t transient_misses = 0;
};

// Any thread: across devices and APIs
Stats GetStats();

namespace Internal {

struct Counters
{
   std::atomic<int64_t> textures = 0;
   std::atomic<int64_t> bytes = 0;
   std::atomic<int64_t> transient_textures = 0;
   std::atomic<int64_t> transient_bytes = 0;
   std::atomic<uint64_t> created = 0;
   std::atomic<uint64_t> transient_hits = 0;
   std::atomic<uint64_t> transient_misses = 0;
};

extern Counters counters;
} // namespace Internal
} // namespace Allocator
} // namespace Resources
} // namespace Luma
