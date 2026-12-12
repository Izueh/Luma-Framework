#include "Game/GameRegistry.hpp"

#include <algorithm>
#include <format>
#include <initializer_list>
#include <string>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include "Compatibility/Middleware.hpp"
#include "DeviceData/DeviceData.hpp"
#include "Display/DisplayMode.hpp"
#include "Effects/FrameGeneration/FrameGeneration.hpp"
#include "Effects/SuperResolution/SuperResolution.hpp"
#include "Hooks/DeviceProxy.hpp"
#include "Notifications/Notifications.hpp"
#include "Resources/ResourceBindings.hpp"
#include "Resources/ResourceChains.hpp"
#include "Resources/LumaCBuffers.hpp"
#include "Resources/ResourcePool.hpp"
#include "Resources/ResourceScaling.hpp"
#include "Resources/SamplerMirrors.hpp"
#include "Resources/TextureLoader.hpp"
#include "Resources/ResourceUpgrades.hpp"
#include "Shaders/ShaderPatching.hpp"
#include "Shaders/ShaderDatabase.hpp"
#include "Shaders/ShaderFiles.hpp"
#include "Shaders/ShaderStore.hpp"
#include "Shaders/Shaders.hpp"
#include "Utils/Debug.hpp"
#include "Log/Log.hpp"

namespace Luma {
namespace Game {
namespace {
struct Declarations
{
   Info info;
   D3D11::Events d3d11_events;
   D3D12::Events d3d12_events;
   Vulkan::Events vulkan_events;
   Panels panels;
   GameDeviceDataType device_data;
   ApiSet supported_apis = {Api::D3D11, Api::D3D12};
   bool options_set = false;
   std::unordered_map<uint32_t, D3D11::DrawCallback> draw_callbacks;
   std::unordered_map<uint32_t, D3D12::DrawCallback> d3d12_draw_callbacks;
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

template <typename Callbacks>
size_t CountCallbacks(const Callbacks& callbacks)
{
   // Every field is a function pointer
   const auto* fields = reinterpret_cast<void* const*>(&callbacks);
   size_t count = 0;
   for (size_t i = 0; i < sizeof(Callbacks) / sizeof(void*); i++)
      count += fields[i] != nullptr;
   return count;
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

void SetEvents(const D3D11::Events& events)
{
   declarations.d3d11_events = events;
}

void SetEvents(const D3D12::Events& events)
{
   declarations.d3d12_events = events;
}

void SetEvents(const Vulkan::Events& events)
{
   declarations.vulkan_events = events;
}

void OnShaderDraw(std::span<const uint32_t> hashes, D3D11::DrawCallback callback)
{
   for (const uint32_t hash : hashes)
   {
      const auto [it, added] = declarations.draw_callbacks.insert_or_assign(hash, callback);
      if (!added)
         Log::Warning("Game: a second draw callback for 0x{:08X} replaces the first", hash);
   }
}

void OnShaderDraw(std::span<const uint32_t> hashes, D3D12::DrawCallback callback)
{
   for (const uint32_t hash : hashes)
   {
      const auto [it, added] = declarations.d3d12_draw_callbacks.insert_or_assign(hash, callback);
      if (!added)
         Log::Warning("Game: a second D3D12 draw callback for 0x{:08X} replaces the first", hash);
   }
}

void Shaders::SetDebugName(std::string_view name, std::span<const uint32_t> hashes)
{
   Luma::Shaders::Database::Name(name, hashes);
}

void Shaders::RedirectHashes(std::string_view file_name, std::span<const uint32_t> hashes)
{
   Luma::Shaders::Files::AddRedirect(file_name, hashes);
}

void Shaders::AddDefine(const Luma::Shaders::Defines::Definition& definition)
{
   Luma::Shaders::Defines::Add(definition);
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
   Luma::Resources::LumaCBuffers::SetOptions(options.cbuffers);
   Luma::Resources::Bindings::SetOptions(options.bindings);
   Luma::Resources::Textures::SetOptions(options.textures);
   Luma::Shaders::Patching::SetOptions(options.patching);
   Luma::Resources::Samplers::SetOptions(options.samplers);
   Luma::Resources::Chains::SetOptions(options.chains);
   Luma::Resources::Scaling::SetOptions(options.scaling);
   Luma::Resources::Pool::SetOptions(options.resource_pool);
   Draw::SetOptions(options.draw);
   Luma::Display::Swapchain::SetOptions(options.swapchain);
   // Before the saved settings load, so asserts in the rest of Init follow the game's choice
   Luma::Notifications::SetSilentAsserts(options.notifications.silent_asserts);
   Luma::Settings::SetDefault(Luma::Settings::Core::SILENT_ASSERTS, options.notifications.silent_asserts);
   Luma::Display::Composition::SetOptions(options.composition);
   Luma::Effects::SR::SetOptions(options.sr);
   Luma::Effects::FG::SetOptions(options.fg);
   Luma::Compat::Middleware::SetOptions(options.middleware);
   declarations.device_data = options.device_data;
   declarations.supported_apis = options.supported_apis;
}

void Display::SetHdr(bool hdr)
{
   Luma::Display::DisplayMode::SetGameHdr(hdr);
}

void Resources::SetUpgrades(const Luma::Resources::Upgrade::Rules& rules)
{
   Luma::Resources::Upgrade::SetRules(rules);
}

void MarkLumaSettingsDirty()
{
   Luma::Resources::LumaCBuffers::MarkSettingsDirty();
}

void SetPanels(const Panels& panels)
{
   declarations.panels = panels;
}

DeviceData* GetDeviceData(Device device)
{
   return Devices::Find(device);
}

GameDeviceData* GetGameDeviceData(Device device)
{
   DeviceData* data = GetDeviceData(device);
   return data ? data->game : nullptr;
}

bool Effects::SR::IsActive()
{
   return Luma::Effects::SR::IsActive();
}

Math::uint2 Effects::SR::FindClosestIntegerResolutionForAspectRatio(double target_width, double target_height, double aspect_ratio)
{
   return Luma::Effects::SR::FindClosestIntegerResolutionForAspectRatio(target_width, target_height, aspect_ratio);
}

namespace Registry {
const Info& GetInfo()
{
   return declarations.info;
}

const D3D11::Events& GetD3D11Events()
{
   return declarations.d3d11_events;
}

const D3D12::Events& GetD3D12Events()
{
   return declarations.d3d12_events;
}

const Vulkan::Events& GetVulkanEvents()
{
   return declarations.vulkan_events;
}

ApiSet GetSupportedApis()
{
   return declarations.supported_apis;
}

bool HasSupportedApi(ApiSet apis)
{
   if (const std::shared_ptr<Luma::Shaders::Store> shown = Luma::Shaders::GetShownStore())
      return apis.Has(shown->api);
   return declarations.supported_apis.Intersects(apis);
}

const Panels& GetPanels()
{
   return declarations.panels;
}

D3D11::DrawCallback FindDrawCallback(uint32_t hash)
{
   const auto it = declarations.draw_callbacks.find(hash);
   return it != declarations.draw_callbacks.end() ? it->second : nullptr;
}

bool HasDrawCallbacks()
{
   const D3D11::Events& events = declarations.d3d11_events;
   return !declarations.draw_callbacks.empty() || events.on_draw_or_dispatch || events.on_variant_draw;
}

D3D12::DrawCallback FindD3D12DrawCallback(uint32_t hash)
{
   const auto it = declarations.d3d12_draw_callbacks.find(hash);
   return it != declarations.d3d12_draw_callbacks.end() ? it->second : nullptr;
}

bool HasD3D12DrawCallbacks()
{
   const D3D12::Events& events = declarations.d3d12_events;
   return !declarations.d3d12_draw_callbacks.empty() || events.on_draw_or_dispatch || events.on_variant_draw;
}

Hooks::D3D12::Functions GetRequestedD3D12Functions()
{
   using enum Hooks::D3D12::Function;
   Hooks::D3D12::Functions functions;
   if (HasD3D12DrawCallbacks())
   {
      // The calls, and the binds that tell which pipeline they run
      for (const Hooks::D3D12::Function function : {Reset, ClearState, SetPipelineState, Draw, Dispatch, ExecuteIndirect, ExecuteBundle})
         functions.set(size_t(function));
   }
   return functions;
}

Hooks::DXGI::Functions GetRequestedDXGIFunctions()
{
   using enum Hooks::DXGI::Function;
   const D3D11::Events& d3d11 = declarations.d3d11_events;
   const D3D12::Events& d3d12 = declarations.d3d12_events;
   // Swapchain creation and destruction are always hooked
   Hooks::DXGI::Functions functions;
   Request(functions, d3d11.on_create_swapchain, {ResizeBuffers});
   Request(functions, d3d12.on_create_swapchain, {ResizeBuffers});
   Request(functions, d3d11.on_init_swapchain, {ResizeBuffers});
   Request(functions, d3d12.on_init_swapchain, {ResizeBuffers});
   Request(functions, d3d11.on_present, {Present});
   Request(functions, d3d12.on_present, {Present});
   return functions;
}

Hooks::D3D11::Functions GetRequestedFunctions()
{
   using enum Hooks::D3D11::Function;
   const D3D11::Events& d3d11 = declarations.d3d11_events;
   // Device creation and destruction are always hooked
   Hooks::D3D11::Functions functions;
   Request(functions, d3d11.on_create_shader,
      {CreateVertexShader, CreateHullShader, CreateDomainShader, CreateGeometryShader, CreateGeometryShaderWithStreamOutput, CreatePixelShader, CreateComputeShader});
   Request(functions, d3d11.on_create_buffer, {CreateBuffer});
   Request(functions, d3d11.on_init_buffer, {CreateBuffer});
   Request(functions, d3d11.on_create_texture_2d, {CreateTexture2D});
   Request(functions, d3d11.on_init_texture_2d, {CreateTexture2D});
   Request(functions, d3d11.on_resource_destroyed, {CreateBuffer, CreateTexture1D, CreateTexture2D, CreateTexture3D, OpenSharedResource});
   Request(functions, d3d11.on_init_shader_resource_view, {CreateShaderResourceView});
   Request(functions, d3d11.on_init_render_target_view, {CreateRenderTargetView});
   Request(functions, d3d11.on_init_unordered_access_view, {CreateUnorderedAccessView});
   Request(functions, d3d11.on_init_depth_stencil_view, {CreateDepthStencilView});
   Request(functions, d3d11.on_view_destroyed, {CreateShaderResourceView, CreateRenderTargetView, CreateUnorderedAccessView, CreateDepthStencilView});
   Request(functions, d3d11.on_create_sampler_state, {CreateSamplerState});
   Request(functions, d3d11.on_create_blend_state, {CreateBlendState});
   Request(functions, d3d11.on_bind_render_targets, {OMSetRenderTargets});
   Request(functions, d3d11.on_bind_render_targets_and_unordered_access_views, {OMSetRenderTargetsAndUnorderedAccessViews});
   Request(functions, d3d11.on_bind_constant_buffers,
      {VSSetConstantBuffers, HSSetConstantBuffers, DSSetConstantBuffers, GSSetConstantBuffers, PSSetConstantBuffers, CSSetConstantBuffers});
   Request(functions, d3d11.on_bind_viewports, {RSSetViewports});
   Request(functions, d3d11.on_bind_scissor_rects, {RSSetScissorRects});
   Request(functions, d3d11.on_bind_blend_state, {OMSetBlendState});
   Request(functions, d3d11.on_bind_depth_stencil_state, {OMSetDepthStencilState});
   Request(functions, d3d11.on_bind_vertex_buffers, {IASetVertexBuffers});
   Request(functions, d3d11.on_bind_index_buffer, {IASetIndexBuffer});
   Request(functions, d3d11.on_clear_state, {ClearState});
   Request(functions, d3d11.on_map, {Map});
   Request(functions, d3d11.on_unmap, {Unmap});
   Request(functions, d3d11.on_unmapped, {Unmap});
   Request(functions, d3d11.on_update_subresource, {UpdateSubresource});
   Request(functions, d3d11.on_copy_resource, {CopyResource});
   Request(functions, d3d11.on_copy_subresource_region, {CopySubresourceRegion});
   Request(functions, d3d11.on_copy_structure_count, {CopyStructureCount});
   Request(functions, d3d11.on_resolve_subresource, {ResolveSubresource});
   Request(functions, d3d11.on_clear_render_target_view, {ClearRenderTargetView});
   Request(functions, d3d11.on_clear_view, {ClearView});
   Request(functions, d3d11.on_init_deferred_context, {CreateDeferredContext});
   Request(functions, d3d11.on_deferred_context_destroyed, {CreateDeferredContext});
   Request(functions, d3d11.on_finish_command_list, {FinishCommandList});
   Request(functions, d3d11.on_execute_command_list, {ExecuteCommandList});
   // The draw events, and the callbacks of OnShaderDraw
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
   for (const Api api : {Api::D3D11, Api::D3D12, Api::Vulkan})
   {
      if (apis.Has(api))
         used += std::format("{}{}", used.empty() ? "" : ", ", GetName(api));
   }
   Log::Info("Game: {} {} set {} D3D11, {} D3D12 and {} Vulkan events, uses {}", info.name.empty() ? "(unnamed game)" : info.name,
      info.version, CountCallbacks(declarations.d3d11_events), CountCallbacks(declarations.d3d12_events),
      CountCallbacks(declarations.vulkan_events), used.empty() ? "no API" : used);
}

void Reset()
{
   declarations = {};
   Luma::Resources::LumaCBuffers::SetOptions({});
   Luma::Resources::Bindings::SetOptions({});
   Luma::Resources::Textures::SetOptions({});
   Luma::Shaders::Patching::SetOptions({});
   Luma::Resources::Samplers::SetOptions({});
   Luma::Resources::Chains::SetOptions({});
   Luma::Resources::Scaling::SetOptions({});
   Luma::Resources::Upgrade::SetRules({});
   Luma::Display::Swapchain::SetOptions({});
   Luma::Display::Composition::SetOptions({});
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
