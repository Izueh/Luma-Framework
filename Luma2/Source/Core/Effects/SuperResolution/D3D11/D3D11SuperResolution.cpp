#include "Effects/SuperResolution/D3D11/D3D11SuperResolution.hpp"

#include <algorithm>
#include <array>
#include <format>
#include <mutex>

#include "Effects/SuperResolution/SuperResolutionProviders.hpp"
#include <vector>

#include <wrl/client.h>

#include "Display/D3D11/D3D12Interop.hpp"
#include "Draw/D3D11/D3D11Draw.hpp"
#include "Effects/SuperResolution/D3D11/D3D11Dlss.hpp"
#include "Effects/SuperResolution/D3D11/D3D11Fsr3.hpp"
#include "Effects/SuperResolution/D3D11/D3D11Fsr4.hpp"
#include "Effects/SuperResolution/D3D11/D3D11XeSS.hpp"
#include "DeviceData/DeviceData.hpp"
#include "Hooks/HookScope.hpp"
#include "Hooks/ObjectLifetime.hpp"
#include "Log/Log.hpp"
#include "Resources/D3D11/D3D11ResourceAllocator.hpp"
#include "Resources/D3D11/D3D11ResourceDatabase.hpp"
#include "Resources/LumaCBuffers.hpp"
#include "Settings/SettingsRegistry.hpp"
#if DEVELOPMENT
#include "Trace/D3D11/D3D11Capture.hpp"
#include "Trace/DebugDraw.hpp"
#endif

using Microsoft::WRL::ComPtr;

namespace Luma {
namespace Effects {
namespace SR {
namespace {

using DlssProvider = Providers::Provider<Type::Dlss, D3D11::Dlss::State, &D3D11::Dlss::Init>;
using Fsr3Provider = Providers::Provider<Type::Fsr3, D3D11::Fsr3::State, &D3D11::Fsr3::Init>;
using Fsr4Provider = Providers::Provider<Type::Fsr4, D3D11::Fsr4::State, [](D3D11::Fsr4::State& state, ID3D11Device* device) {
   return D3D11::Fsr4::Init(state, device, Display::D3D11::D3D12Interop::GetOrCreate(device));
}>;
using XeSSProvider = Providers::Provider<Type::XeSS, D3D11::XeSS::State, [](D3D11::XeSS::State& state, ID3D11Device* device) {
   return D3D11::XeSS::Init(state, device, Display::D3D11::D3D12Interop::GetOrCreate(device));
}>;
using Backends = Providers::Set<DlssProvider, Fsr3Provider, Fsr4Provider, XeSSProvider>;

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

void EnsureInitialized(DeviceState& state, ID3D11Device* device)
{
   if (state.initialized || state.released || !device)
      return;
   state.initialized = true;
   Providers::ForEach(state.backends, [&](auto& provider) { Providers::Init(provider, device); });
   RefreshCapabilities(state);
   ChooseActiveProvider(state.record);
}

ID3D11Resource* EnsureUavOutput(ID3D11Device* device, ID3D11Resource* output_resource, bool& needs_copy_back)
{
   needs_copy_back = false;
   ComPtr<ID3D11Texture2D> tex;
   if (FAILED(output_resource->QueryInterface(IID_PPV_ARGS(&tex))))
      return nullptr;
   D3D11_TEXTURE2D_DESC desc = {};
   tex->GetDesc(&desc);
   if ((desc.BindFlags & D3D11_BIND_UNORDERED_ACCESS) != 0)
      return output_resource;
   needs_copy_back = true;
   // The output's UAV stand-in, copied back after the draw
   using Resources::Allocator::Usage;
   const Resources::Allocator::TextureDesc uav_desc = {.name = "SR output UAV",
      .width = desc.Width,
      .height = desc.Height,
      .format = desc.Format,
      .usage = Usage::ShaderRead | Usage::UnorderedAccess | ((desc.BindFlags & D3D11_BIND_RENDER_TARGET) ? Usage::RenderTarget : Usage::None)};
   const std::optional<Resources::Allocator::D3D11::Texture> temp = Resources::Allocator::D3D11::Acquire(device, "sr_output_uav"_h, uav_desc);
   return temp ? temp->resource : nullptr;
}
} // namespace

void D3D11::UpgradeFeatureLevels([[maybe_unused]] const D3D_FEATURE_LEVEL*& feature_levels, [[maybe_unused]] UINT& feature_level_count)
{
#if defined(LUMA_USE_FSR) && LUMA_USE_FSR
   // Required by FSR 3 on DX11. Only adds 11.1 at the front, never removes the game's levels;
   // D3D11Hooks hides the raised level from the game via GetFeatureLevel.
   // A null list doesn't include 11.1.
   static constexpr D3D_FEATURE_LEVEL default_levels_11_1[] = {
      D3D_FEATURE_LEVEL_11_1,
      D3D_FEATURE_LEVEL_11_0,
      D3D_FEATURE_LEVEL_10_1,
      D3D_FEATURE_LEVEL_10_0,
      D3D_FEATURE_LEVEL_9_3,
      D3D_FEATURE_LEVEL_9_2,
      D3D_FEATURE_LEVEL_9_1,
   };
   if (!feature_levels || feature_level_count == 0)
   {
      feature_levels = default_levels_11_1;
      feature_level_count = UINT(std::size(default_levels_11_1));
      return;
   }
   if (feature_levels[0] == D3D_FEATURE_LEVEL_11_0)
   {
      thread_local std::vector<D3D_FEATURE_LEVEL> levels;
      levels.assign(feature_levels, feature_levels + feature_level_count);
      levels.insert(levels.begin(), D3D_FEATURE_LEVEL_11_1);
      feature_levels = levels.data();
      feature_level_count = UINT(levels.size());
   }
#endif
}

void CreateDeviceObjects(ID3D11Device* device)
{
   if (!IsNeeded() || !device)
      return;
   Hooks::Lifetime::SetState<DeviceState>(device);
}

void ReleaseDeviceObjects(ID3D11Device* device)
{
   DeviceState* state = Hooks::Lifetime::GetState<DeviceState>(device);
   if (!state)
      return;
   std::scoped_lock lock(state->mutex);
   state->released = true;
   Providers::ForEach(state->backends, [](auto& provider) { Deinit(provider.state); });
}

void UpdateAtPresent(ID3D11Device* device)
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

bool Draw(ID3D11DeviceContext* context, const DrawOverrides& overrides)
{
   if (!IsNeeded() || !Settings::IsEnabled() || !context)
      return false;
   ComPtr<ID3D11Device> device;
   context->GetDevice(&device);
   DeviceState* state = device ? Hooks::Lifetime::GetState<DeviceState>(device.Get()) : nullptr;
   if (!state)
      return false;

   std::scoped_lock lock(state->mutex);
   if (state->released)
      return false;
   EnsureInitialized(*state, device.Get());
   Record& record = state->record;

   if (record.active_provider == Type::None)
      return false;
   DrawInputs<ID3D11Resource> inputs = GatherInputs<ID3D11Resource>([&](std::span<const uint64_t> keys, std::span<ID3D11Resource*> resources) {
      std::ranges::transform(keys, resources.begin(), [&](uint64_t key) { return Resources::Database::FindResource(device.Get(), key).resource; });
   });
   if (!HasRequiredInputs(inputs))
      return false;
   const std::optional<Prepared> prepared = PrepareDraw(record, device.Get(), overrides);
   if (!prepared)
      return false;

   ID3D11Resource* const final_output = inputs.output_color;
   bool needs_copy_back = false;
   inputs.output_color = EnsureUavOutput(device.Get(), final_output, needs_copy_back);
   if (!inputs.output_color)
      return false;

   Luma::Draw::D3D11::StateStack gfx_stack{.mask = Luma::Draw::FULL_GRAPHICS};
   Luma::Draw::D3D11::StateStack cs_stack{.mask = Luma::Draw::COMPUTE};
   Hooks::Scope::Guard scope;
   Luma::Draw::D3D11::Save(context, gfx_stack);
   Luma::Draw::D3D11::Save(context, cs_stack);

   const bool ok = Providers::Visit(state->backends, record.active_provider, [&](auto& provider) {
      if (!UpdateSettings(provider.state, context, prepared->settings))
         return false;
      record.last_jitter_phases = GetJitterPhases(provider.state);
      return Evaluate(provider.state, context, inputs, prepared->params);
   });

   Luma::Draw::D3D11::Restore(context, gfx_stack);
   Luma::Draw::D3D11::Restore(context, cs_stack);

   if (ok && needs_copy_back)
      context->CopyResource(final_output, inputs.output_color);
   // A backend that failed for good marked itself unsupported: the next present picks another
   if (!ok)
      RefreshCapabilities(*state);
   FinishDraw(record, device.Get(), *prepared, ok);
#if DEVELOPMENT
   if (Trace::DebugDraw::IsActive())
   {
      Trace::DebugDraw::CaptureSrPassD3D11(context, std::format("Super Resolution ({})", GetTypeName(record.active_provider)), inputs.source_color,
         inputs.depth_buffer, inputs.motion_vectors, inputs.exposure, inputs.bias_mask, inputs.transparency_alpha, final_output);
   }
   if (Trace::Capture::IsCapturing())
   {
      Trace::Capture::D3D11::AddSrPass(context, DescribeDraw(record, *prepared, ok, needs_copy_back), inputs.source_color, inputs.depth_buffer,
         inputs.motion_vectors, inputs.exposure, inputs.bias_mask, inputs.transparency_alpha, final_output);
   }
#endif
   return ok;
}

Type GetActiveType(ID3D11Device* device)
{
   DeviceState* state = Hooks::Lifetime::GetState<DeviceState>(device);
   if (!state)
      return Type::None;
   std::scoped_lock lock(state->mutex);
   return state->record.active_provider;
}

int GetJitterPhases(ID3D11Device* device)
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
