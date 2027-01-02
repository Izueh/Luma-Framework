#include "Effects/Bloom/D3D12/D3D12Bloom.hpp"
#include "Effects/Bloom/BloomModule.hpp"
#include "Draw/D3D12/D3D12Draw.hpp"
#include "Hooks/HookScope.hpp"
#include "Hooks/ObjectLifetime.hpp"
#include "Resources/ResourceBindings.hpp"
#include "Settings/SettingsRegistry.hpp"
#include <mutex>

namespace Luma::Effects::Bloom::D3D12 {
namespace {

namespace DB = Resources::Database;

struct DeviceState
{
   std::mutex mutex;
};

bool Run(ID3D12GraphicsCommandList* list, ID3D12Resource* source, uint64_t target, ID3D12Resource** result, const Params& p)
{
   if (!IsEnabled() || !Settings::IsEnabled() || !list || !source || !Resources::Bindings::GetOptions().d3d12_space || list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) return false;
   Hooks::Scope::Guard scope;
   const auto desc = source->GetDesc();
   if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.SampleDesc.Count != 1 || desc.DepthOrArraySize != 1 || (desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE)) return false;
   Microsoft::WRL::ComPtr<ID3D12Device> device;
   if (FAILED(list->GetDevice(IID_PPV_ARGS(&device)))) return false;
   auto* state = Hooks::Lifetime::GetOrCreateStateCached<DeviceState>(device.Get());
   if (!state) return false;
   // Tags and scratch entries belong to the device. Serialize their use across recording threads.
   std::scoped_lock lock(state->mutex);
   Math::uint2 size = {};
   DXGI_FORMAT format = FORMAT;
   if (target)
   {
      const auto output = DB::FindTexture(device.Get(), target);
      if (!output || !output->rtv.ptr || output->resource.Get() == source || target == "bloom_source"_h || target == "bloom_detail"_h) return false;
      for (unsigned i = 0; i < SOURCE; ++i)
         if (target == Entry(i)) return false;
      const auto view = output->resource->GetDesc();
      size = {UINT(view.Width), view.Height};
      format = view.Format;
   }
   const auto plan = Plan(p, {UINT(desc.Width), desc.Height}, size);
   if (!plan.count) return false;
   const auto generation = DB::GetGeneration(device.Get());
   constexpr auto READ = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
   std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, SOURCE + 1> inputs = {};
   inputs[SOURCE] = source;
   for (unsigned i = 0; i < plan.count; ++i)
   {
      const auto& pass = plan.passes[i];
      uint64_t key = target;
      if (pass.output != TARGET)
      {
         key = Entry(pass.output);
         const auto texture = DB::GetTexture(device.Get(), key, pass.size.x, pass.size.y, FORMAT, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, READ);
         if (!texture || texture->resource.Get() == source) return false;
         inputs[pass.output] = texture->resource;
      }
      DB::TagResource(list, "bloom_source"_h, inputs[pass.first].Get(), pass.first == SOURCE ? D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE : READ);
      if (pass.second != SOURCE) DB::TagResource(list, "bloom_detail"_h, inputs[pass.second].Get(), READ);
      // Each scratch texture is retained as a target before it is sampled. DrawFullscreen returns it
      // to shader read, restores the game's bindings and retains the PSO on the command list.
      if (!Luma::Draw::D3D12::DrawFullscreen(list, {.shaders = {.vertex_shader = "Bloom_VS"_h, .pixel_shader = pass.shader, .custom = pass.custom}, .target = {key, pass.output == TARGET ? format : FORMAT}, .viewport_size = pass.size, .expected_generation = generation})) return false;
   }
   if (result)
      inputs[plan.result].CopyTo(result);
   return true;
}
} // namespace

bool Draw(ID3D12GraphicsCommandList* list, ID3D12Resource* source, uint64_t target, const Params& params)
{
   return target && Run(list, source, target, nullptr, params);
}

bool GeneratePyramid(ID3D12GraphicsCommandList* list, ID3D12Resource* source, ID3D12Resource** result, const Params& params)
{
   if (!result) return false;
   *result = nullptr;
   return Run(list, source, 0, result, params);
}

void ReleaseDeviceObjects(ID3D12Device* device)
{
   if (IsEnabled()) Hooks::Lifetime::RemoveState<DeviceState>(device);
}
} // namespace Luma::Effects::Bloom::D3D12
