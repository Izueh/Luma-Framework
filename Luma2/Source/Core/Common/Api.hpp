#pragma once

#include <array>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <string_view>

namespace Luma {

enum class Api : uint8_t
{
   D3D11 = 0,
   D3D12 = 1,
   Vulkan = 2,
   Count,
};

inline constexpr auto ALL_APIS = std::array{Api::D3D11, Api::D3D12, Api::Vulkan};
inline constexpr size_t API_COUNT = ALL_APIS.size();

constexpr std::string_view GetName(Api api)
{
   switch (api)
   {
   case Api::D3D11: return "D3D11";
   case Api::D3D12: return "D3D12";
   case Api::Vulkan: return "Vulkan";
   case Api::Count: break;
   }
   return "unknown";
}

// Ordinals index ApiSet; check coverage, order, and names.
static_assert(API_COUNT == size_t(Api::Count));
static_assert([] {
   for (size_t i = 0; i < API_COUNT; ++i)
      if (size_t(ALL_APIS[i]) != i || GetName(ALL_APIS[i]) == "unknown")
         return false;
   return true;
}());

struct ApiSet
{
   std::bitset<API_COUNT> bits;

   constexpr ApiSet() = default;

   constexpr ApiSet(std::initializer_list<Api> apis)
   {
      for (const Api api : apis)
         bits.set(size_t(api));
   }

   constexpr bool Has(Api api) const { return bits.test(size_t(api)); }

   constexpr bool Intersects(ApiSet other) const { return (bits & other.bits).any(); }
};
} // namespace Luma
