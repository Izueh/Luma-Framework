#include "Effects/SMAA/D3D12/D3D12Smaa.hpp"

#include "Effects/SMAA/SmaaModule.hpp"
#include "Draw/D3D12/D3D12Draw.hpp"
#include "Hooks/HookScope.hpp"
#include "Hooks/ObjectLifetime.hpp"
#include <mutex>
#include "Resources/ResourceBindings.hpp"
#include "Settings/SettingsRegistry.hpp"
#include "Utils/Hash.hpp"

namespace Luma {
namespace Effects {
namespace SMAA {
namespace D3D12 {
namespace {
struct DeviceState
{
   std::mutex mutex;
};
} // namespace

bool Draw(ID3D12GraphicsCommandList* command_list, ID3D12Resource* source, uint64_t target, const Options& options,
   ID3D12Resource* edge_source, ID3D12Resource* predication)
{
   if (!IsEnabled() || !Settings::IsEnabled() || !command_list || !source || !Resources::Bindings::GetOptions().d3d12_space)
      return false;
   Microsoft::WRL::ComPtr<ID3D12Device> device;
   if (FAILED(command_list->GetDevice(IID_PPV_ARGS(&device))))
      return false;
   namespace DB = Resources::Database;
   Hooks::Scope::Guard scope;
   // The input tags and intermediate textures belong to the device. Keep another recording thread
   // from replacing them between passes.
   auto* state = Hooks::Lifetime::GetOrCreateStateCached<DeviceState>(device.Get());
   if (!state)
      return false;
   std::scoped_lock lock(state->mutex);
   const auto output = DB::FindTexture(device.Get(), target);
   if (!output || !output->rtv.ptr || target == "smaa_edges"_h || target == "smaa_weights"_h)
      return false;
   const auto desc = output->resource->GetDesc();
   const Math::uint2 size = {UINT(desc.Width), desc.Height};
   for (auto* input : {source, edge_source, predication})
   {
      if (!input)
         continue;
      const auto view = input->GetDesc();
      if (input == output->resource || view.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || view.Width != size.x || view.Height != size.y ||
         view.DepthOrArraySize != 1 || view.SampleDesc.Count != 1 || (view.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE)) return false;
   }
   constexpr auto SHADER_READ = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
   constexpr auto FLAGS = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
   const auto edges = DB::GetTexture(device.Get(), "smaa_edges"_h, size.x, size.y, DXGI_FORMAT_R8G8_UNORM, FLAGS, SHADER_READ);
   const auto weights = DB::GetTexture(device.Get(), "smaa_weights"_h, size.x, size.y, DXGI_FORMAT_R8G8B8A8_UNORM, FLAGS, SHADER_READ);
   if (!edges || !weights)
      return false;
   const auto generation = DB::GetGeneration(device.Get());
   const auto custom = Parameters(size.x, size.y, options, predication != nullptr);
   constexpr auto READ = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
   DB::TagResource(command_list, "smaa_source"_h, source, READ);
   DB::TagResource(command_list, "smaa_edge_source"_h, edge_source ? edge_source : source, READ);
   DB::TagResource(command_list, "smaa_predication"_h, predication ? predication : source, READ);

   // DrawFullscreen retains managed textures and PSOs on the list, transitions the targets to RTV and back to shader read,
   // and restores the game's graphics state. D3D12Handlers releases its pipeline cache with the device.
   const auto pass = [&](uint64_t vs, uint64_t ps, uint64_t entry, DXGI_FORMAT format) {
      return Luma::Draw::D3D12::DrawFullscreen(command_list, {
                                                                .shaders = {.vertex_shader = vs, .pixel_shader = ps, .custom = custom},
                                                                .target = {entry, format},
                                                                .viewport_size = size,
                                                                .expected_generation = generation,
                                                             });
   };
   const uint64_t weights_ps = options.area_texture == AreaTexture::SharpU ? "Luma_SMAA_SharpU_PS"_h : "Luma_SMAA_Weights_PS"_h;
   return pass("Luma_SMAA_Edge_VS"_h, "Luma_SMAA_Edge_PS"_h, "smaa_edges"_h, DXGI_FORMAT_R8G8_UNORM) &&
      pass("Luma_SMAA_Weights_VS"_h, weights_ps, "smaa_weights"_h, DXGI_FORMAT_R8G8B8A8_UNORM) &&
      pass("Luma_SMAA_Blend_VS"_h, "Luma_SMAA_Blend_PS"_h, target, desc.Format);
}
} // namespace D3D12
} // namespace SMAA
} // namespace Effects
} // namespace Luma
