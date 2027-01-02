#pragma once

#include <array>
#include <utility>

#include "Common/Api.hpp"
#include "Game/Game.hpp"
#include "Hooks/HookFunctions.hpp"

namespace Luma {
namespace Game {
namespace Registry {

// Written only while Init runs, so read without a lock
const Info& GetInfo();
const Events& GetEvents();
const Events& GetEngineEvents();
const D3D11::Events& GetD3D11Events();
const D3D11::Events& GetEngineD3D11Events();
const D3D12::Events& GetD3D12Events();
const D3D12::Events& GetEngineD3D12Events();
void SetEngineEvents(const Events& events);
void SetEngineEvents(const D3D11::Events& events);
void SetEngineEvents(const D3D12::Events& events);
ApiSet GetSupportedApis();
// True if the active device's API (or any declared supported API before a device exists) is in `apis`
bool HasSupportedApi(ApiSet apis);
// Null if the game set none for the hash (on_shader_draw)
D3D11::DrawCallback FindDrawCallback(uint32_t hash);
D3D11::DrawCallback FindEngineDrawCallback(uint32_t hash);
bool HasDrawCallbacks();
D3D12::DrawCallback FindD3D12DrawCallback(uint32_t hash);
D3D12::DrawCallback FindEngineD3D12DrawCallback(uint32_t hash);
bool HasD3D12DrawCallbacks();
Hooks::D3D12::Functions GetRequestedD3D12Functions();

Hooks::DXGI::Functions GetRequestedDXGIFunctions();
Hooks::D3D11::Functions GetRequestedFunctions();
Hooks::Vulkan::Functions GetRequestedVulkanFunctions();
void LogDeclarations();
// Forgets the info, events and options (tests)
void Reset();

// With each device the game creates, before its callbacks
void CreateDeviceData(Device device);
void DestroyDeviceData(Device device);

// Runs `callback` if set. Handlers are already inside a Luma scope.
template <typename Callback, typename... Arguments>
auto Call(Callback callback, Arguments&&... arguments)
{
   using Result = decltype(callback(std::forward<Arguments>(arguments)...));
   if (!callback)
      return Result();
   return callback(std::forward<Arguments>(arguments)...);
}

// Engine first, then game. Bool results short-circuit.
template <typename Callback, typename... Arguments>
auto CallBoth(Callback engine, Callback game, Arguments&&... arguments)
{
   using Result = decltype(engine(std::forward<Arguments>(arguments)...));
   if constexpr (std::is_same_v<Result, bool>)
   {
      if (engine && engine(arguments...))
         return true;
      return game ? game(std::forward<Arguments>(arguments)...) : false;
   }
   else
   {
      if (engine)
         engine(arguments...);
      if (game)
         game(std::forward<Arguments>(arguments)...);
   }
}

template <Api api>
const auto& GetEvents()
{
   if constexpr (api == Api::D3D11)
      return GetD3D11Events();
   else
   {
      static_assert(api == Api::D3D12);
      return GetD3D12Events();
   }
}

template <Api api>
const auto& GetEngineEvents()
{
   if constexpr (api == Api::D3D11)
      return GetEngineD3D11Events();
   else
   {
      static_assert(api == Api::D3D12);
      return GetEngineD3D12Events();
   }
}

template <Api api>
auto FindDrawCallback(uint32_t hash)
{
   if constexpr (api == Api::D3D11)
      return FindDrawCallback(hash);
   else
   {
      static_assert(api == Api::D3D12);
      return FindD3D12DrawCallback(hash);
   }
}

template <Api api>
auto FindEngineDrawCallback(uint32_t hash)
{
   if constexpr (api == Api::D3D11)
      return FindEngineDrawCallback(hash);
   else
   {
      static_assert(api == Api::D3D12);
      return FindEngineD3D12DrawCallback(hash);
   }
}

template <Api api>
bool HasDrawCallbacks()
{
   if constexpr (api == Api::D3D11)
      return HasDrawCallbacks();
   else
   {
      static_assert(api == Api::D3D12);
      return HasD3D12DrawCallbacks();
   }
}

template <Api api, typename Call, typename RefreshVariantStagesFn>
DrawResult DispatchDrawEvents(Call& call, Shaders::StageSet callback_stages, RefreshVariantStagesFn&& refresh_variant_stages)
{
   constexpr auto GET_ORDER = [] {
      if constexpr (api == Api::D3D12)
         return std::array{ShaderStage::Pixel, ShaderStage::Vertex, ShaderStage::Mesh, ShaderStage::Amplification, ShaderStage::Geometry, ShaderStage::Hull,
            ShaderStage::Domain, ShaderStage::Compute};
      else
         return std::array{ShaderStage::Pixel, ShaderStage::Vertex, ShaderStage::Geometry, ShaderStage::Hull, ShaderStage::Domain, ShaderStage::Compute};
   };
   constexpr auto ORDER = GET_ORDER();
   const auto dispatch_set = [&](const auto& events, auto find_callback) -> DrawResult {
      const auto variant_callback = call.variant_stages.Any() ? events.on_variant_draw : nullptr;
      decltype(events.on_draw_or_dispatch) callback = nullptr;
      for (const ShaderStage stage : ORDER)
      {
         const uint32_t hash = call.hashes[size_t(stage)];
         if (!callback_stages.Has(stage) || !hash)
            continue;
         if ((callback = find_callback(hash)))
            break;
      }
      if (!callback)
         callback = events.on_draw_or_dispatch;
      if (!variant_callback && !callback)
         return DrawResult::None;
      if (variant_callback)
      {
         if (const DrawResult result = variant_callback(call); result != DrawResult::None)
            return result;
         call.variant_stages = refresh_variant_stages();
      }
      return callback ? callback(call) : DrawResult::None;
   };
   // Game first; engine only if the game returned None.
   if (const DrawResult result = dispatch_set(GetEvents<api>(), [](uint32_t hash) { return FindDrawCallback<api>(hash); }); result != DrawResult::None)
      return result;
   return dispatch_set(GetEngineEvents<api>(), [](uint32_t hash) { return FindEngineDrawCallback<api>(hash); });
}
} // namespace Registry
} // namespace Game
} // namespace Luma
