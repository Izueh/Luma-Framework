#include "Effects/SuperResolution/D3D12/D3D12SuperResolution.hpp"

#include <array>
#include <format>
#include <mutex>

#include "Effects/SuperResolution/SuperResolutionProviders.hpp"
#include <utility>
#include <vector>

#include <wrl/client.h>

#include "Effects/SuperResolution/D3D12/D3D12Dlss.hpp"
#include "Effects/SuperResolution/D3D12/D3D12FfxFsr.hpp"
#include "Effects/SuperResolution/D3D12/D3D12XeSS.hpp"
#include "DeviceData/DeviceData.hpp"
#include "Hooks/D3D12/D3D12Lifetime.hpp"
#include "Hooks/HookScope.hpp"
#include "Hooks/ObjectLifetime.hpp"
#include "Log/Log.hpp"
#include "Resources/D3D12/D3D12ResourceAllocator.hpp"
#include "Resources/D3D12/D3D12ResourceDatabase.hpp"
#include "Resources/LumaCBuffers.hpp"
#include "Settings/SettingsRegistry.hpp"
#if DEVELOPMENT
#include "Trace/D3D12/D3D12Capture.hpp"
#include "Trace/DebugDraw.hpp"
#endif

using Microsoft::WRL::ComPtr;

namespace Luma {
namespace Effects {
namespace SR {
namespace {

using DlssProvider = Providers::Provider<Type::Dlss, D3D12::Dlss::State, &D3D12::Dlss::Init>;
using Fsr3Provider = Providers::Provider<Type::Fsr3, D3D12::FfxFsr::State, [](D3D12::FfxFsr::State& state, ID3D12Device* device) {
   return D3D12::FfxFsr::Init(state, device, false);
}>;
using Fsr4Provider = Providers::Provider<Type::Fsr4, D3D12::FfxFsr::State, [](D3D12::FfxFsr::State& state, ID3D12Device* device) {
   return D3D12::FfxFsr::Init(state, device, true);
}>;
using XeSSProvider = Providers::Provider<Type::XeSS, D3D12::XeSS::State, &D3D12::XeSS::Init>;
// FSR 4 must establish AMD spoofing before FSR 3's first query into the shared upscaler DLL.
using Backends = Providers::Set<DlssProvider, Fsr4Provider, Fsr3Provider, XeSSProvider>;

struct DeviceState
{
   std::mutex mutex;
   bool initialized = false;
   bool released = false;
   Backends backends;
   Record record;
};

void RefreshCapabilities(DeviceState& state)
{
   Providers::ForEach(state.backends, [&](const auto& provider) {
      state.record.capabilities[size_t(provider.type)] = provider.state.capabilities;
   });
}

void EnsureInitialized(DeviceState& state, ID3D12Device* device)
{
   if (state.initialized || state.released || !device)
      return;
   state.initialized = true;
   Providers::ForEach(state.backends, [&](auto& provider) { Providers::Init(provider, device); });
   RefreshCapabilities(state);
   ChooseActiveProvider(state.record);
}

constexpr uint64_t UAV_OUTPUT = "sr_output_uav"_h;

ID3D12Resource* EnsureUavOutput(ID3D12Device* device, ID3D12GraphicsCommandList* command_list, ID3D12Resource* output_resource,
   bool& needs_copy_back)
{
   needs_copy_back = false;
   const D3D12_RESOURCE_DESC desc = output_resource->GetDesc();
   if ((desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0)
      return output_resource;
   needs_copy_back = true;
   // The output's UAV stand-in, copied back after the draw. In UNORDERED_ACCESS between draws.
   const Resources::Allocator::TextureDesc uav_desc = {.name = "SR output UAV",
      .width = uint32_t(desc.Width),
      .height = desc.Height,
      .format = desc.Format,
      .usage = Resources::Allocator::Usage::ShaderRead | Resources::Allocator::Usage::UnorderedAccess};
   if (!Resources::Allocator::D3D12::Acquire(device, UAV_OUTPUT, uav_desc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS))
      return nullptr;
   return Resources::Allocator::D3D12::Reference(command_list, device, UAV_OUTPUT);
}

void TransitionIfNeeded(std::vector<D3D12_RESOURCE_BARRIER>& barriers, ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
   if (!resource || before == after)
      return;
   for (const D3D12_RESOURCE_BARRIER& existing : barriers)
   {
      if (existing.Transition.pResource == resource)
         return;
   }
   D3D12_RESOURCE_BARRIER barrier = {};
   barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
   barrier.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
   barriers.push_back(barrier);
}

void TransitionInputToCompute(std::vector<D3D12_RESOURCE_BARRIER>& barriers, ID3D12Device* device, uint64_t key, ID3D12Resource* resource)
{
   if (!resource)
      return;
   // The entry's state: as tagged, or Luma's texture's. Untagged state falls back to the TAA draw's pixel shader.
   const Resources::Database::D3D12::EntryResource found = Resources::Database::FindResource(device, key);
   const D3D12_RESOURCE_STATES state = found.resource ? found.state : D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
   if ((state & D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) == 0)
      TransitionIfNeeded(barriers, resource, state, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
}
} // namespace

void CreateDeviceObjects(ID3D12Device* device)
{
   if (!IsNeeded() || !device)
      return;
   Hooks::Lifetime::SetState<DeviceState>(device);
}

void ReleaseDeviceObjects(ID3D12Device* device)
{
   DeviceState* state = Hooks::Lifetime::GetState<DeviceState>(device);
   if (!state)
      return;
   std::scoped_lock lock(state->mutex);
   state->released = true;
   Providers::ForEach(state->backends, [](auto& provider) { Deinit(provider.state); });
}

void UpdateAtPresent(ID3D12Device* device)
{
   DeviceState* state = Hooks::Lifetime::GetState<DeviceState>(device);
   if (!state)
      return;
   std::scoped_lock lock(state->mutex);
   if (state->released)
      return;
   EnsureInitialized(*state, device);
   UpdateAtPresent(state->record, device);
}

bool Draw(ID3D12GraphicsCommandList* command_list, const DrawOverrides& overrides)
{
   if (!IsNeeded() || !Settings::IsEnabled() || !command_list)
      return false;
   ComPtr<ID3D12Device> device;
   if (FAILED(command_list->GetDevice(IID_PPV_ARGS(&device))) || !device)
      return false;
   DeviceState* state = Hooks::Lifetime::GetState<DeviceState>(device.Get());
   if (!state)
      return false;

   std::scoped_lock lock(state->mutex);
   if (state->released)
      return false;
   EnsureInitialized(*state, device.Get());
   Record& record = state->record;

   if (record.active_provider == Type::None)
      return false;
   DrawInputs<ID3D12Resource> inputs = GatherInputs<ID3D12Resource>([&](std::span<const uint64_t> keys, std::span<ID3D12Resource*> resources) {
      Resources::Database::D3D12::ReferenceResources(command_list, device.Get(), keys, resources);
   });
   if (!HasRequiredInputs(inputs))
      return false;
   const std::optional<Prepared> prepared = PrepareDraw(record, device.Get(), overrides);
   if (!prepared)
      return false;

   ID3D12Resource* const final_output = inputs.output_color;
   const Resources::Database::D3D12::EntryResource output_entry = Resources::Database::FindResource(device.Get(), Resources::Database::Sr::OUTPUT);
   const D3D12_RESOURCE_STATES output_state = output_entry.resource ? output_entry.state : D3D12_RESOURCE_STATE_RENDER_TARGET;
   bool needs_copy_back = false;
   inputs.output_color = EnsureUavOutput(device.Get(), command_list, final_output, needs_copy_back);
   if (!inputs.output_color)
      return false;

   // Transition from the database's tagged/managed states and restore them after SR.
   std::vector<D3D12_RESOURCE_BARRIER> pre_barriers;
   pre_barriers.reserve(7);
   TransitionInputToCompute(pre_barriers, device.Get(), Resources::Database::Sr::COLOR, inputs.source_color);
   TransitionInputToCompute(pre_barriers, device.Get(), Resources::Database::Scene::DEPTH, inputs.depth_buffer);
   TransitionInputToCompute(pre_barriers, device.Get(), Resources::Database::Scene::MOTION_VECTORS, inputs.motion_vectors);
   TransitionInputToCompute(pre_barriers, device.Get(), Resources::Database::Sr::EXPOSURE, inputs.exposure);
   TransitionInputToCompute(pre_barriers, device.Get(), Resources::Database::Sr::REACTIVE, inputs.bias_mask);
   TransitionInputToCompute(pre_barriers, device.Get(), Resources::Database::Sr::TRANSPARENCY, inputs.transparency_alpha);
   if (!needs_copy_back)
      TransitionIfNeeded(pre_barriers, final_output, output_state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

   Hooks::Scope::Guard scope;
   if (!pre_barriers.empty())
      command_list->ResourceBarrier(UINT(pre_barriers.size()), pre_barriers.data());

   const bool ok = Providers::Visit(state->backends, record.active_provider, [&](auto& provider) {
      if (!UpdateSettings(provider.state, command_list, prepared->settings))
         return false;
      record.last_jitter_phases = GetJitterPhases(provider.state);
      return Evaluate(provider.state, command_list, inputs, prepared->params);
   });

   if (ok && needs_copy_back)
   {
      std::vector<D3D12_RESOURCE_BARRIER> copy_pre;
      copy_pre.reserve(2);
      TransitionIfNeeded(copy_pre, inputs.output_color, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
      TransitionIfNeeded(copy_pre, final_output, output_state, D3D12_RESOURCE_STATE_COPY_DEST);
      command_list->ResourceBarrier(UINT(copy_pre.size()), copy_pre.data());
      command_list->CopyResource(final_output, inputs.output_color);
      for (auto& b : copy_pre)
         std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
      command_list->ResourceBarrier(UINT(copy_pre.size()), copy_pre.data());
   }

   for (auto& b : pre_barriers)
      std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
   if (!pre_barriers.empty())
      command_list->ResourceBarrier(UINT(pre_barriers.size()), pre_barriers.data());

   Resources::Database::D3D12::RestoreListState(command_list);
   // A backend that failed for good marked itself unsupported: the next present picks another
   if (!ok)
      RefreshCapabilities(*state);
   FinishDraw(record, device.Get(), *prepared, ok);
#if DEVELOPMENT
   if (Trace::DebugDraw::IsActive())
   {
      Trace::DebugDraw::CaptureSrPassD3D12(command_list, std::format("Super Resolution ({})", GetTypeName(record.active_provider)), inputs.source_color,
         inputs.depth_buffer, inputs.motion_vectors, inputs.exposure, inputs.bias_mask, inputs.transparency_alpha, final_output);
   }
   if (Trace::Capture::IsCapturing())
   {
      Trace::Capture::D3D12::AddSrPass(command_list, DescribeDraw(record, *prepared, ok, needs_copy_back), inputs.source_color, inputs.depth_buffer,
         inputs.motion_vectors, inputs.exposure, inputs.bias_mask, inputs.transparency_alpha, final_output);
   }
#endif
   return ok;
}

Type GetActiveType(ID3D12Device* device)
{
   DeviceState* state = Hooks::Lifetime::GetState<DeviceState>(device);
   if (!state)
      return Type::None;
   std::scoped_lock lock(state->mutex);
   return state->record.active_provider;
}

int GetJitterPhases(ID3D12Device* device)
{
   DeviceState* state = Hooks::Lifetime::GetState<DeviceState>(device);
   if (!state)
      return GetDefaultJitterPhases();
   std::scoped_lock lock(state->mutex);
   return state->record.last_jitter_phases;
}
} // namespace SR
} // namespace Effects
} // namespace Luma
