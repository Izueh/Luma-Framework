#include "Game/D3D11/D3D11DrawEvents.hpp"

#include <utility>

#include <wrl/client.h>

#include "Settings/SettingsRegistry.hpp"
#include "DeviceData/DeviceData.hpp"
#include "Game/GameRegistry.hpp"
#include "Hooks/ObjectLifetime.hpp"
#include "Shaders/D3D11/D3D11Variants.hpp"

using Microsoft::WRL::ComPtr;

namespace Luma {
namespace Game {
namespace DrawEvents {
namespace D3D11 {
namespace {

using Context = ID3D11DeviceContext;

struct Running
{
   Context* context = nullptr;
   Shaders::StageSet luma_stages;
};

thread_local Running* running = nullptr;

struct ContextDevice
{
   ID3D11Device* device = nullptr;
   DeviceData* device_data = nullptr;
};

ContextDevice GetContextDevice(Context* context)
{
   ContextDevice* cached = Hooks::Lifetime::GetOrCreateStateCached<ContextDevice>(context);
   if (cached && cached->device)
      return *cached;
   ComPtr<ID3D11Device> device;
   context->GetDevice(&device);
   const ContextDevice resolved = {device.Get(), device ? Devices::Find(device.Get()) : nullptr};
   if (cached && resolved.device)
      *cached = resolved;
   return resolved;
}

DrawResult RunEvents(Context* context, const Game::D3D11::DrawCall* draw, const Game::D3D11::DispatchCall* dispatch, Shaders::StageSet stages)
{
   const Shaders::Variants::D3D11::BoundShaders* bound = Shaders::Variants::D3D11::GetBoundShaders(context);
   const ContextDevice ctx_dev = GetContextDevice(context);
   Game::D3D11::Call call = {
      .device = ctx_dev.device,
      .context = context,
      .device_data = ctx_dev.device_data,
      .draw = draw,
      .dispatch = dispatch,
      .variant_stages = bound ? bound->variant_stages & stages : Shaders::StageSet(),
   };
   for (size_t stage = 0; bound && stage < bound->shaders.size(); stage++)
      call.hashes[stage] = bound->shaders[stage] ? bound->shaders[stage]->hash : 0;
   const Shaders::StageSet callback_stages = bound ? bound->callback_stages & stages : Shaders::StageSet();
   return Registry::DispatchDrawEvents<Api::D3D11>(call, callback_stages, [&] { return bound->variant_stages & stages; });
}

Result RunReporting(Context* context, const Game::D3D11::DrawCall* draw, const Game::D3D11::DispatchCall* dispatch, Shaders::StageSet stages)
{
   if (!Settings::IsEnabled())
      return {};
   Running current = {.context = context};
   Running* const previous = std::exchange(running, &current);
   const DrawResult result = RunEvents(context, draw, dispatch, stages);
   running = previous;
   return {result, current.luma_stages};
}
} // namespace

void RecordLumaStage(Context* context, ShaderStage stage)
{
   if (running && running->context == context)
      running->luma_stages.Set(stage);
}

Result Run(Context* context, const Game::D3D11::DrawCall& draw)
{
   return RunReporting(context, &draw, nullptr, Shaders::GRAPHICS_STAGES);
}

Result Run(Context* context, const Game::D3D11::DispatchCall& dispatch)
{
   return RunReporting(context, nullptr, &dispatch, Shaders::COMPUTE_STAGES);
}
} // namespace D3D11
} // namespace DrawEvents

} // namespace Game
} // namespace Luma
