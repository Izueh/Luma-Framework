#include "Game/D3D12/D3D12DrawEvents.hpp"

#include <wrl/client.h>

#include "DeviceData/DeviceData.hpp"
#include "Settings/SettingsRegistry.hpp"
#include "Game/GameRegistry.hpp"
#include "Hooks/ObjectLifetime.hpp"
#include "Shaders/D3D12/D3D12Variants.hpp"

namespace Luma {
namespace Game {
namespace DrawEvents {
namespace D3D12 {
namespace {

using List = ID3D12GraphicsCommandList;
using Shaders::Variants::D3D12::BoundPipeline;

Shaders::StageSet GetVariantStages(List* command_list, Shaders::StageSet stages)
{
   const BoundPipeline bound = Shaders::Variants::D3D12::GetBoundPipeline(command_list);
   return bound.built ? bound.built->variant_stages & stages : Shaders::StageSet();
}

struct ListDevice
{
   ID3D12Device* device = nullptr;
   DeviceData* device_data = nullptr;
};

ListDevice GetListDevice(List* command_list)
{
   ListDevice* cached = Hooks::Lifetime::GetOrCreateStateCached<ListDevice>(command_list);
   if (cached && cached->device)
      return *cached;
   Microsoft::WRL::ComPtr<ID3D12Device> device;
   if (FAILED(command_list->GetDevice(IID_PPV_ARGS(&device))))
      return {};
   const ListDevice resolved = {device.Get(), device ? Devices::Find(device.Get()) : nullptr};
   if (cached && resolved.device)
      *cached = resolved;
   return resolved;
}

DrawResult RunEvents(List* command_list, const Game::D3D12::DrawCall* draw, const Game::D3D12::DispatchCall* dispatch, Shaders::StageSet stages)
{
   if (!Settings::IsEnabled())
      return DrawResult::None;
   const BoundPipeline bound = Shaders::Variants::D3D12::GetBoundPipeline(command_list);
   const ListDevice list_dev = GetListDevice(command_list);
   Game::D3D12::Call call = {
      .device = list_dev.device,
      .command_list = command_list,
      .device_data = list_dev.device_data,
      .draw = draw,
      .dispatch = dispatch,
      .pipeline = bound.game,
      .variant_stages = bound.built ? bound.built->variant_stages & stages : Shaders::StageSet(),
   };
   for (size_t stage = 0; bound.tracked && stage < call.hashes.size(); stage++)
   {
      if (stages.Has(ShaderStage(stage)) && bound.tracked->shaders[stage])
         call.hashes[stage] = bound.tracked->shaders[stage]->hash;
   }
   return Registry::DispatchDrawEvents<Api::D3D12>(call, stages, [&] { return GetVariantStages(command_list, stages); });
}
} // namespace

DrawResult Run(List* command_list, const Game::D3D12::DrawCall& draw)
{
   return RunEvents(command_list, &draw, nullptr, Shaders::GRAPHICS_STAGES);
}

DrawResult Run(List* command_list, const Game::D3D12::DispatchCall& dispatch)
{
   return RunEvents(command_list, nullptr, &dispatch, Shaders::COMPUTE_STAGES);
}
} // namespace D3D12
} // namespace DrawEvents

} // namespace Game
} // namespace Luma
