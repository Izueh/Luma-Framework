#pragma once

#include <array>
#include <functional>
#include <tuple>
#include <utility>

#include "Effects/SuperResolution/SuperResolutionModule.hpp"

namespace Luma {
namespace Effects {
namespace SR {
namespace Providers {

// SDK initialization is the only operation whose arguments differ between SR backends.
template <Type Kind, typename State, auto Initialize>
struct Provider
{
   static constexpr Type type = Kind;
   static constexpr auto initialize = Initialize;
   State state;
};

// Every provider remains resident. Visiting a different type changes neither its object nor its history.
// Tuple order is initialization order, including D3D12's requirement that FSR 4 initializes before FSR 3.
template <typename... Providers>
struct Set
{
   static_assert(sizeof...(Providers) > 0);
   static_assert([] {
      constexpr std::array TYPES = {Providers::type...};
      for (size_t i = 0; i < TYPES.size(); i++)
      {
         if (TYPES[i] == Type::None || TYPES[i] == Type::Count)
            return false;
         for (size_t j = 0; j < i; j++)
            if (TYPES[i] == TYPES[j])
               return false;
      }
      return true;
   }(),
      "SR provider types must be unique and selectable");

   std::tuple<Providers...> providers;
};

template <typename ProviderT, typename Device>
bool Init(ProviderT& provider, Device* device)
{
   return std::invoke(ProviderT::initialize, provider.state, device);
}

template <typename... Providers, typename Fn>
void ForEach(Set<Providers...>& set, Fn&& fn)
{
   std::apply([&](auto&... provider) { (std::invoke(fn, provider), ...); }, set.providers);
}

template <typename... Providers, typename Fn>
bool Visit(Set<Providers...>& set, Type type, Fn&& fn)
{
   return std::apply([&](auto&... provider) { return ((type == Providers::type && std::invoke(fn, provider)) || ...); }, set.providers);
}
} // namespace Providers
} // namespace SR
} // namespace Effects
} // namespace Luma
