#include "Game/GameRegistry.hpp"

#include <algorithm>
#include <format>
#include <initializer_list>
#include <string>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include "Effects/Bloom/BloomModule.hpp"
#include "Effects/SMAA/SmaaModule.hpp"
#include "Effects/XeGTAO/XeGTAOModule.hpp"
#include "Compatibility/CompatibilityModule.hpp"
#include "DeviceData/DeviceData.hpp"
#include "Display/DisplayComposition.hpp"
#include "Display/DisplayMode.hpp"
#include "Display/Swapchain.hpp"
#include "Draw/DrawModule.hpp"
#include "Effects/FrameGeneration/FrameGenerationModule.hpp"
#include "Effects/SuperResolution/SuperResolutionModule.hpp"
#include "Hooks/DeviceProxy.hpp"
#include "Notifications/NotificationsModule.hpp"
#include "Resources/ResourceBindings.hpp"
#include "Resources/ResourceChains.hpp"
#include "Resources/LumaCBuffers.hpp"
#include "Resources/ResourcePool.hpp"
#include "Resources/ResourceScaling.hpp"
#include "Resources/SamplerMirrors.hpp"
#include "Resources/TextureLoader.hpp"
#include "Resources/ResourceUpgrades.hpp"
#include "Shaders/ShaderPatching.hpp"
#include "Shaders/ShaderStore.hpp"
#include "Shaders/ShadersModule.hpp"
#include "Utils/Debug.hpp"
#include "Log/Log.hpp"

namespace Luma {
namespace Game {
namespace {

struct Declarations
{
   Info info;
   Events events;
   Events engine_events;
   D3D11::Events d3d11_events;
   D3D11::Events engine_d3d11_events;
   D3D12::Events d3d12_events;
   D3D12::Events engine_d3d12_events;
   GameDeviceDataType device_data;
   ApiSet supported_apis = {Api::D3D11, Api::D3D12};
   bool options_set = false;
   std::unordered_map<uint32_t, D3D11::DrawCallback> draw_callbacks;
   std::unordered_map<uint32_t, D3D11::DrawCallback> engine_draw_callbacks;
   std::unordered_map<uint32_t, D3D12::DrawCallback> d3d12_draw_callbacks;
   std::unordered_map<uint32_t, D3D12::DrawCallback> engine_d3d12_draw_callbacks;
};

Declarations declarations;

template <typename Functions, typename Callback, typename Function>
void Request(Functions& functions, Callback callback, std::initializer_list<Function> required)
{
   if (!callback)
      return;
   for (const Function function : required)
      functions.set(size_t(function));
}

template <typename ShaderDraw, typename Callback>
void IndexShaderDraws(const std::vector<ShaderDraw>& shader_draws, std::unordered_map<uint32_t, Callback>& callbacks, Api api)
{
   callbacks.clear();
   for (const ShaderDraw& shader_draw : shader_draws)
   {
      for (const uint32_t hash : shader_draw.hashes)
      {
         if (!callbacks.insert_or_assign(hash, shader_draw.callback).second)
            Log::Warning("Game: a second {} draw callback for 0x{:08X} replaces the first", GetName(api), hash);
      }
   }
}
} // namespace

void SetInfo(const Info& info)
{
   declarations.info = info;
#ifdef LUMA_PROJECT_NAME
   if (declarations.info.name.empty())
      declarations.info.name = LUMA_PROJECT_NAME;
#endif
}

void SetEvents(const Events& events)
{
   declarations.events = events;
}

void SetEvents(const D3D11::Events& events)
{
   declarations.d3d11_events = events;
   IndexShaderDraws(events.on_shader_draw, declarations.draw_callbacks, Api::D3D11);
}

void SetEvents(const D3D12::Events& events)
{
   declarations.d3d12_events = events;
   IndexShaderDraws(events.on_shader_draw, declarations.d3d12_draw_callbacks, Api::D3D12);
}

void SetOptions(const Options& options)
{
   if (declarations.options_set)
   {
      ASSERT_ONCE_MSG(false, "Game::SetOptions is called once, in Init");
      Log::Error("Game: a second SetOptions is ignored, the first one's options stay");
      return;
   }
   declarations.options_set = true;
   Resources::LumaCBuffers::SetOptions(options.cbuffers);
   Effects::Bloom::SetEnabled(options.bloom);
   Effects::SMAA::SetEnabled(options.smaa);
   Effects::XeGTAO::SetEnabled(options.xegtao);
   auto bindings = options.bindings;
   bindings.static_samplers |= options.smaa || options.bloom;
   bindings.track_compute |= options.xegtao;
   Resources::Bindings::SetOptions(bindings);
   Resources::Textures::SetOptions(options.textures);
   Shaders::Patching::SetOptions(options.patching);
   Resources::Samplers::SetOptions(options.samplers);
   Resources::Chains::SetOptions(options.chains);
   Resources::Scaling::SetOptions(options.scaling);
   Resources::Pool::SetOptions(options.resource_pool);
   Draw::SetOptions(options.draw);
   Display::Swapchain::SetOptions(options.swapchain);
   // Before the saved settings load, so asserts in the rest of Init follow the game's choice
   Notifications::SetSilentAsserts(options.notifications.silent_asserts);
   Luma::Settings::SetDefault(Luma::Settings::Core::SILENT_ASSERTS, options.notifications.silent_asserts);
   Display::Composition::SetOptions(options.composition);
   Effects::SR::SetOptions(options.sr);
   Effects::FG::SetOptions(options.fg);
   Compatibility::SetOptions(options.compatibility);
   declarations.device_data = options.device_data;
   declarations.supported_apis = options.supported_apis;
}

namespace Registry {

const Info& GetInfo()
{
   return declarations.info;
}

const Events& GetEvents()
{
   return declarations.events;
}

const Events& GetEngineEvents()
{
   return declarations.engine_events;
}

const D3D11::Events& GetD3D11Events()
{
   return declarations.d3d11_events;
}

const D3D11::Events& GetEngineD3D11Events()
{
   return declarations.engine_d3d11_events;
}

const D3D12::Events& GetD3D12Events()
{
   return declarations.d3d12_events;
}

const D3D12::Events& GetEngineD3D12Events()
{
   return declarations.engine_d3d12_events;
}

void SetEngineEvents(const Events& events)
{
   declarations.engine_events = events;
}

void SetEngineEvents(const D3D11::Events& events)
{
   declarations.engine_d3d11_events = events;
   IndexShaderDraws(events.on_shader_draw, declarations.engine_draw_callbacks, Api::D3D11);
}

void SetEngineEvents(const D3D12::Events& events)
{
   declarations.engine_d3d12_events = events;
   IndexShaderDraws(events.on_shader_draw, declarations.engine_d3d12_draw_callbacks, Api::D3D12);
}

ApiSet GetSupportedApis()
{
   return declarations.supported_apis;
}

bool HasSupportedApi(ApiSet apis)
{
   if (const std::shared_ptr<Shaders::Store> shown = Shaders::GetShownStore())
      return apis.Has(shown->api);
   return declarations.supported_apis.Intersects(apis);
}

D3D11::DrawCallback FindDrawCallback(uint32_t hash)
{
   const auto it = declarations.draw_callbacks.find(hash);
   return it != declarations.draw_callbacks.end() ? it->second : nullptr;
}

D3D11::DrawCallback FindEngineDrawCallback(uint32_t hash)
{
   const auto it = declarations.engine_draw_callbacks.find(hash);
   return it != declarations.engine_draw_callbacks.end() ? it->second : nullptr;
}

bool HasDrawCallbacks()
{
   const D3D11::Events& events = declarations.d3d11_events;
   const D3D11::Events& engine = declarations.engine_d3d11_events;
   return !declarations.draw_callbacks.empty() || events.on_draw_or_dispatch || events.on_variant_draw ||
      !declarations.engine_draw_callbacks.empty() || engine.on_draw_or_dispatch || engine.on_variant_draw;
}

D3D12::DrawCallback FindD3D12DrawCallback(uint32_t hash)
{
   const auto it = declarations.d3d12_draw_callbacks.find(hash);
   return it != declarations.d3d12_draw_callbacks.end() ? it->second : nullptr;
}

D3D12::DrawCallback FindEngineD3D12DrawCallback(uint32_t hash)
{
   const auto it = declarations.engine_d3d12_draw_callbacks.find(hash);
   return it != declarations.engine_d3d12_draw_callbacks.end() ? it->second : nullptr;
}

bool HasD3D12DrawCallbacks()
{
   const D3D12::Events& events = declarations.d3d12_events;
   const D3D12::Events& engine = declarations.engine_d3d12_events;
   return !declarations.d3d12_draw_callbacks.empty() || events.on_draw_or_dispatch || events.on_variant_draw ||
      !declarations.engine_d3d12_draw_callbacks.empty() || engine.on_draw_or_dispatch || engine.on_variant_draw;
}

Hooks::D3D12::Functions GetRequestedD3D12Functions()
{
   using enum Hooks::D3D12::Function;
   Hooks::D3D12::Functions functions;
   if (Resources::Bindings::GetOptions().track_compute)
      functions.set(size_t(SetRootArguments));
   if (HasD3D12DrawCallbacks())
   {
      // The calls, and the binds that tell which pipeline they run
      for (const Hooks::D3D12::Function function : {Reset, ClearState, SetPipelineState, Draw, Dispatch, ExecuteIndirect, ExecuteBundle})
         functions.set(size_t(function));
   }
   for (const D3D12::Events* events : {&declarations.d3d12_events, &declarations.engine_d3d12_events})
   {
      Request(functions, events->on_create_shader, {CreatePipelineState});
      Request(functions, events->on_map, {ResourcePool});
      Request(functions, events->on_unmap, {ResourcePool});
      Request(functions, events->on_copy, {Copy});
      Request(functions, events->on_resource_barrier, {ResourceBarrier});
      Request(functions, events->on_set_root_cbv, {SetRootArguments});
      Request(functions, events->on_set_root_srv, {SetRootArguments});
      Request(functions, events->on_set_root_uav, {SetRootArguments});
      Request(functions, events->on_set_root_constants, {SetRootArguments});
      Request(functions, events->on_set_root_descriptor_table, {SetRootArguments});
   }
   return functions;
}

Hooks::DXGI::Functions GetRequestedDXGIFunctions()
{
   using enum Hooks::DXGI::Function;
   // Core hooks every DXGI function at startup, so these requests only record what the events need.
   Hooks::DXGI::Functions functions;
   for (const Events* events : {&declarations.events, &declarations.engine_events})
   {
      Request(functions, events->on_create_swapchain, {ResizeBuffers});
      Request(functions, events->on_init_swapchain, {ResizeBuffers});
      Request(functions, events->on_present, {Present});
      Request(functions, events->on_post_present, {Present});
   }
   Request(functions, declarations.d3d12_events.on_present || declarations.engine_d3d12_events.on_present, {Present});
   return functions;
}

Hooks::D3D11::Functions GetRequestedFunctions()
{
   using enum Hooks::D3D11::Function;
   Hooks::D3D11::Functions functions;
   for (const D3D11::Events* d3d11 : {&declarations.d3d11_events, &declarations.engine_d3d11_events})
   {
      Request(functions, d3d11->on_create_shader,
         {CreateVertexShader, CreateHullShader, CreateDomainShader, CreateGeometryShader, CreateGeometryShaderWithStreamOutput, CreatePixelShader, CreateComputeShader});
      Request(functions, d3d11->on_create_buffer, {CreateBuffer});
      Request(functions, d3d11->on_init_buffer, {CreateBuffer});
      Request(functions, d3d11->on_create_texture_2d, {CreateTexture2D});
      Request(functions, d3d11->on_init_texture_2d, {CreateTexture2D});
      Request(functions, d3d11->on_resource_destroyed, {CreateBuffer, CreateTexture1D, CreateTexture2D, CreateTexture3D, OpenSharedResource});
      Request(functions, d3d11->on_init_shader_resource_view, {CreateShaderResourceView});
      Request(functions, d3d11->on_init_render_target_view, {CreateRenderTargetView});
      Request(functions, d3d11->on_init_unordered_access_view, {CreateUnorderedAccessView});
      Request(functions, d3d11->on_init_depth_stencil_view, {CreateDepthStencilView});
      Request(functions, d3d11->on_view_destroyed, {CreateShaderResourceView, CreateRenderTargetView, CreateUnorderedAccessView, CreateDepthStencilView});
      Request(functions, d3d11->on_create_sampler_state, {CreateSamplerState});
      Request(functions, d3d11->on_create_blend_state, {CreateBlendState});
      Request(functions, d3d11->on_bind_render_targets, {OMSetRenderTargets});
      Request(functions, d3d11->on_bind_render_targets_and_unordered_access_views, {OMSetRenderTargetsAndUnorderedAccessViews});
      Request(functions, d3d11->on_bind_constant_buffers,
         {VSSetConstantBuffers, HSSetConstantBuffers, DSSetConstantBuffers, GSSetConstantBuffers, PSSetConstantBuffers, CSSetConstantBuffers});
      Request(functions, d3d11->on_bind_viewports, {RSSetViewports});
      Request(functions, d3d11->on_bind_scissor_rects, {RSSetScissorRects});
      Request(functions, d3d11->on_bind_blend_state, {OMSetBlendState});
      Request(functions, d3d11->on_bind_depth_stencil_state, {OMSetDepthStencilState});
      Request(functions, d3d11->on_bind_vertex_buffers, {IASetVertexBuffers});
      Request(functions, d3d11->on_bind_index_buffer, {IASetIndexBuffer});
      Request(functions, d3d11->on_clear_state, {ClearState});
      Request(functions, d3d11->on_map, {Map});
      Request(functions, d3d11->on_unmap, {Unmap});
      Request(functions, d3d11->on_unmapped, {Unmap});
      Request(functions, d3d11->on_update_subresource, {UpdateSubresource});
      Request(functions, d3d11->on_copy_resource, {CopyResource});
      Request(functions, d3d11->on_copy_subresource_region, {CopySubresourceRegion});
      Request(functions, d3d11->on_copy_structure_count, {CopyStructureCount});
      Request(functions, d3d11->on_resolve_subresource, {ResolveSubresource});
      Request(functions, d3d11->on_clear_render_target_view, {ClearRenderTargetView});
      Request(functions, d3d11->on_clear_view, {ClearView});
      Request(functions, d3d11->on_init_deferred_context, {CreateDeferredContext});
      Request(functions, d3d11->on_deferred_context_destroyed, {CreateDeferredContext});
      Request(functions, d3d11->on_finish_command_list, {FinishCommandList});
      Request(functions, d3d11->on_execute_command_list, {ExecuteCommandList});
   }
   Request(functions, HasDrawCallbacks(),
      {Draw, DrawInstanced, DrawIndexed, DrawIndexedInstanced, DrawAuto, DrawInstancedIndirect, DrawIndexedInstancedIndirect, Dispatch, DispatchIndirect});
   return functions;
}

Hooks::Vulkan::Functions GetRequestedVulkanFunctions()
{
   return {};
}

void LogDeclarations()
{
   const Info& info = declarations.info;
   const ApiSet apis = declarations.supported_apis;
   std::string used;
   for (const Api api : ALL_APIS)
   {
      if (apis.Has(api))
         used += std::format("{}{}", used.empty() ? "" : ", ", GetName(api));
   }
   Log::Info("Game: {} {} uses {}. Its events need {} DXGI, {} D3D11 and {} D3D12 functions, with draw callbacks for {} D3D11 and {} D3D12 shaders",
      info.name.empty() ? "(unnamed game)" : info.name, info.version, used.empty() ? "no API" : used, GetRequestedDXGIFunctions().count(),
      GetRequestedFunctions().count(), GetRequestedD3D12Functions().count(), declarations.draw_callbacks.size(), declarations.d3d12_draw_callbacks.size());
}

void Reset()
{
   declarations = {};
   Resources::LumaCBuffers::SetOptions({});
   Effects::Bloom::SetEnabled(false);
   Effects::SMAA::SetEnabled(false);
   Effects::XeGTAO::SetEnabled(false);
   Resources::Bindings::SetOptions({});
   Resources::Textures::SetOptions({});
   Shaders::Patching::SetOptions({});
   Shaders::Patching::SetEnginePatcher(nullptr);
   Resources::Samplers::SetOptions({});
   Resources::Chains::SetOptions({});
   Resources::Scaling::SetOptions({});
   Resources::Upgrade::SetRules({});
   Display::Swapchain::SetOptions({});
   Display::Composition::SetOptions({});
   Draw::SetOptions({});
}

void CreateDeviceData(Device device)
{
   if (!declarations.device_data.create)
      return;
   if (DeviceData* data = Devices::Find(device))
      data->game = declarations.device_data.create();
}

void DestroyDeviceData(Device device)
{
   if (DeviceData* data = Devices::Find(device); data && data->game)
   {
      if (declarations.device_data.destroy)
         declarations.device_data.destroy(data->game);
      data->game = nullptr;
   }
}
} // namespace Registry
} // namespace Game
} // namespace Luma
