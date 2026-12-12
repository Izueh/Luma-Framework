#include "Effects/SuperResolution/D3D12/D3D12SuperResolution.hpp"

#include <array>
#include <format>
#include <mutex>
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
namespace Dlss = D3D12::Dlss;
namespace FfxFsr = D3D12::FfxFsr;
namespace XeSS = D3D12::XeSS;

struct Backends
{
   Dlss::State dlss;
   FfxFsr::State fsr3;
   FfxFsr::State fsr4;
   XeSS::State xess;
};

template <typename Fn>
bool VisitBackend(Backends& backends, Type type, Fn&& fn)
{
   switch (type)
   {
   case Type::Dlss: return fn(backends.dlss);
   case Type::Fsr3: return fn(backends.fsr3);
   case Type::Fsr4: return fn(backends.fsr4);
   case Type::XeSS: return fn(backends.xess);
   case Type::None:
   case Type::Count: return false;
   }
   return false;
}

struct DeviceState
{
   std::mutex mutex;
   bool initialized = false;
   bool released = false;
   Backends backends;
   Record record;
   Hooks::Lifetime::D3D12::RetainedObject uav_output_temp;
   D3D12_RESOURCE_DESC uav_output_desc = {};
};

void RefreshCapabilities(DeviceState& state)
{
   state.record.capabilities[size_t(Type::Dlss)] = state.backends.dlss.capabilities;
   state.record.capabilities[size_t(Type::Fsr3)] = state.backends.fsr3.capabilities;
   state.record.capabilities[size_t(Type::Fsr4)] = state.backends.fsr4.capabilities;
   state.record.capabilities[size_t(Type::XeSS)] = state.backends.xess.capabilities;
}

void EnsureInitialized(DeviceState& state, ID3D12Device* device)
{
   if (state.initialized || state.released || !device)
      return;
   state.initialized = true;
   Dlss::Init(state.backends.dlss, device);
   // Init FSR 4 before FSR 3 so AMD spoofing is active on the first ffxQuery into amd_fidelityfx_upscaler_dx12.dll
   FfxFsr::Init(state.backends.fsr4, device, true);
   FfxFsr::Init(state.backends.fsr3, device, false);
   XeSS::Init(state.backends.xess, device);
   RefreshCapabilities(state);
   ChooseActiveType(state.record);
}

ID3D12Resource* EnsureUavOutput(DeviceState& state, ID3D12Device* device, ID3D12GraphicsCommandList* command_list, ID3D12Resource* output_resource,
   bool& needs_copy_back)
{
   needs_copy_back = false;
   const D3D12_RESOURCE_DESC desc = output_resource->GetDesc();
   if ((desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0)
      return output_resource;
   needs_copy_back = true;
   if (!state.uav_output_temp.object || state.uav_output_desc.Width != desc.Width || state.uav_output_desc.Height != desc.Height ||
      state.uav_output_desc.Format != desc.Format)
   {
      D3D12_RESOURCE_DESC uav_desc = desc;
      uav_desc.Flags = (uav_desc.Flags | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) & ~D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE;
      const D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_DEFAULT};
      ComPtr<ID3D12Resource> created;
      Hooks::Scope::Guard scope;
      if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &uav_desc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
             IID_PPV_ARGS(&created))))
         return nullptr;
      state.uav_output_desc = uav_desc;
      Hooks::Lifetime::D3D12::Replace(state.uav_output_temp, std::move(created));
   }
   return static_cast<ID3D12Resource*>(Hooks::Lifetime::D3D12::Reference(command_list, state.uav_output_temp));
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
   if (const std::optional<D3D12_RESOURCE_STATES> managed_state = Resources::Database::D3D12::GetActiveManagedState(device, key))
   {
      if ((*managed_state & D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) == 0)
         TransitionIfNeeded(barriers, resource, *managed_state, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      return;
   }
   TransitionIfNeeded(barriers, resource, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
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
   Hooks::Lifetime::D3D12::Replace(state->uav_output_temp, nullptr);
   Dlss::Deinit(state->backends.dlss);
   FfxFsr::Deinit(state->backends.fsr3);
   FfxFsr::Deinit(state->backends.fsr4);
   XeSS::Deinit(state->backends.xess);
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

   if (record.active_type == Type::None)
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
   bool needs_copy_back = false;
   inputs.output_color = EnsureUavOutput(*state, device.Get(), command_list, final_output, needs_copy_back);
   if (!inputs.output_color)
      return false;

   // In TAA's graphics draw, game SRVs are in PIXEL_SHADER_RESOURCE and RTV0 is in RENDER_TARGET.
   // Compute SR backends require NON_PIXEL_SHADER_RESOURCE for inputs and UNORDERED_ACCESS for output.
   std::vector<D3D12_RESOURCE_BARRIER> pre_barriers;
   pre_barriers.reserve(7);
   TransitionInputToCompute(pre_barriers, device.Get(), Resources::Database::Sr::COLOR, inputs.source_color);
   TransitionInputToCompute(pre_barriers, device.Get(), Resources::Database::Scene::DEPTH, inputs.depth_buffer);
   TransitionInputToCompute(pre_barriers, device.Get(), Resources::Database::Scene::MOTION_VECTORS, inputs.motion_vectors);
   TransitionInputToCompute(pre_barriers, device.Get(), Resources::Database::Sr::EXPOSURE, inputs.exposure);
   TransitionInputToCompute(pre_barriers, device.Get(), Resources::Database::Sr::REACTIVE, inputs.bias_mask);
   TransitionInputToCompute(pre_barriers, device.Get(), Resources::Database::Sr::TRANSPARENCY, inputs.transparency_alpha);
   if (!needs_copy_back)
      TransitionIfNeeded(pre_barriers, final_output, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

   Hooks::Scope::Guard scope;
   if (!pre_barriers.empty())
      command_list->ResourceBarrier(UINT(pre_barriers.size()), pre_barriers.data());

   const bool ok = VisitBackend(state->backends, record.active_type, [&](auto& backend) {
      if (!UpdateSettings(backend, command_list, prepared->settings))
         return false;
      record.last_jitter_phases = GetJitterPhases(backend);
      return Evaluate(backend, command_list, inputs, prepared->params);
   });

   if (ok && needs_copy_back)
   {
      D3D12_RESOURCE_BARRIER copy_pre[2] = {};
      copy_pre[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
      copy_pre[0].Transition = {inputs.output_color, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
      copy_pre[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
      copy_pre[1].Transition = {final_output, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_DEST};
      command_list->ResourceBarrier(2, copy_pre);
      command_list->CopyResource(final_output, inputs.output_color);
      for (auto& b : copy_pre)
         std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
      command_list->ResourceBarrier(2, copy_pre);
   }

   for (auto& b : pre_barriers)
      std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
   if (!pre_barriers.empty())
      command_list->ResourceBarrier(UINT(pre_barriers.size()), pre_barriers.data());

   Resources::Database::D3D12::RestoreListState(command_list);

   FinishDraw(record, device.Get(), *prepared, ok);
#if DEVELOPMENT
   if (Trace::DebugDraw::IsActive())
   {
      Trace::DebugDraw::CaptureSrPassD3D12(command_list, std::format("Super Resolution ({})", GetTypeName(record.active_type)), inputs.source_color,
         inputs.depth_buffer, inputs.motion_vectors, inputs.exposure, inputs.bias_mask, inputs.transparency_alpha, final_output);
   }
   if (Trace::Capture::IsCapturing())
   {
      Trace::Capture::D3D12::AddSrPass(command_list, DescribeDraw(record, *prepared, {.succeeded = ok, .copy_back = needs_copy_back}), inputs.source_color, inputs.depth_buffer,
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
   return state->record.active_type;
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
