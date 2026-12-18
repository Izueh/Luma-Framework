#ifndef _WIN64
#include "Luma.hpp"
#include "Display/Display.hpp"
#include "Engine/UE3/Resolution.hpp"
#include "ArkhamAdapter.hpp"
#include "Engine/UE3/SceneMotion.hpp"
#include "Adapters/ArkhamApexCape.hpp"
#include "Engine/UE3/ObjectVelocity.hpp"
#include "Hooks/HookScope.hpp"
#include <cmath>
#include <utility>
#include <wrl/client.h>

struct Luma::Game::GameDeviceData
{
   Engine::UE3::SceneMotion motion;
   Engine::UE3::SceneMotion::Resource scene, resolved, depth;
   Engine::UE3::ObjectVelocity velocity;
   Arkham::ApexCape::History cape;
   DXGI_FORMAT scene_format{}, depth_format{};
   bool evaluated = false;
   bool depth_tagged = false;
   bool hooks = false;
};

namespace Luma::Game {
namespace {
using Microsoft::WRL::ComPtr;
namespace Db = Resources::Database;
namespace SR = Effects::SR;

const Arkham::Adapter* adapter = nullptr;
namespace Format = Utils::Format::DXGI;
using Engine::UE3::Phase;
thread_local ID3D11Device* scene_device = nullptr;
// Only reuse a scene probe on the same immediate context and thread.
thread_local ID3D11DeviceContext* inspected_context = nullptr;

bool Describe(ID3D11Resource* resource, D3D11_TEXTURE2D_DESC& desc)
{
   ComPtr<ID3D11Texture2D> texture;
   if (!resource || FAILED(resource->QueryInterface(IID_PPV_ARGS(&texture))))
      return false;
   texture->GetDesc(&desc);
   return desc.ArraySize == 1 && desc.SampleDesc.Count == 1;
}

bool OnTargets(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView**, ID3D11DepthStencilView*&)
{
   inspected_context = nullptr;
   return false;
}

bool OnTargetsAndUavs(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView**, ID3D11DepthStencilView*&,
   UINT, UINT, ID3D11UnorderedAccessView**, const UINT*)
{
   inspected_context = nullptr;
   return false;
}

// dgVoodoo shader hashes vary with the wrapper version. Inspect the actual
// translated inputs on every velocity draw, including consecutive meshes on one RTV.
DrawResult ObserveDraw(const D3D11::Call& call)
{
   const auto phase = Engine::UE3::UE3RendererHooks::CurrentPhase();
   if (!call.device_data || !call.draw || (phase != Phase::Scene && phase != Phase::Velocity && phase != Phase::Resolve))
      return DrawResult::None;
   auto& state = *call.device_data->game;
   if (call.context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE)
      return DrawResult::None;
   if (phase == Phase::Resolve)
   {
      inspected_context = nullptr;
      if (!state.scene)
         return DrawResult::None;
      ComPtr<ID3D11RenderTargetView> rtv;
      call.context->OMGetRenderTargets(1, &rtv, nullptr);
      ComPtr<ID3D11ShaderResourceView> srv;
      call.context->PSGetShaderResources(0, 1, &srv);
      ComPtr<ID3D11Resource> color, source;
      if (rtv)
         rtv->GetResource(&color);
      if (srv)
         srv->GetResource(&source);
      D3D11_TEXTURE2D_DESC desc{};
      if (source == state.scene && color && color != state.scene && Describe(color.Get(), desc))
      {
         D3D11_RENDER_TARGET_VIEW_DESC target{};
         rtv->GetDesc(&target);
         const auto output = call.device_data->GetResolutions().output;
         if (desc.Width == output.x && desc.Height == output.y && Format::GetTypeless(target.Format) == Format::GetTypeless(state.scene_format))
            state.resolved = color;
      }
      return DrawResult::None;
   }
   if (phase == Phase::Scene && inspected_context == call.context)
   {
      Engine::UE3::UE3RendererHooks::SceneDraw(call);
      return DrawResult::None;
   }
   inspected_context = phase == Phase::Scene ? call.context : nullptr;
   ComPtr<ID3D11RenderTargetView> rtv;
   ComPtr<ID3D11DepthStencilView> dsv;
   call.context->OMGetRenderTargets(1, &rtv, &dsv);
   if (!rtv)
      return DrawResult::None;
   ComPtr<ID3D11Resource> color;
   rtv->GetResource(&color);
   D3D11_TEXTURE2D_DESC desc{};
   if (!Describe(color.Get(), desc))
      return DrawResult::None;
   D3D11_RENDER_TARGET_VIEW_DESC target{};
   rtv->GetDesc(&target);
   const auto output = call.device_data->GetResolutions().output;
   if (phase == Phase::Velocity)
   {
      const bool full = adapter == &Arkham::asylum;
      const UINT divisor = full ? 1 : 4;
      if (desc.Width == output.x / divisor && desc.Height == output.y / divisor &&
         (full ? (target.Format == DXGI_FORMAT_R16G16_UNORM || target.Format == DXGI_FORMAT_R16G16_FLOAT) : (target.Format == DXGI_FORMAT_B8G8R8A8_UNORM || target.Format == DXGI_FORMAT_R8G8B8A8_UNORM)))
      {
         state.velocity.Replay(call, output, Engine::UE3::UE3RendererHooks::CurrentView().rect, full, Engine::UE3::UE3RendererHooks::CurrentFactory());
      }
      return DrawResult::None;
   }
   if (!dsv || desc.Width != output.x || desc.Height != output.y ||
      (target.Format != DXGI_FORMAT_R16G16B16A16_FLOAT && target.Format != DXGI_FORMAT_R11G11B10_FLOAT))
      return DrawResult::None;
   UINT count = 1;
   D3D11_VIEWPORT viewport{};
   call.context->RSGetViewports(&count, &viewport);
   const auto& rect = Engine::UE3::UE3RendererHooks::CurrentView().rect;
   // dgVoodoo2 adds the D3D9 half-pixel correction to the D3D11 viewport
   // origin on FL11. Keep the extent check strict to exclude subviews.
   const float origin_limit = adapter == &Arkham::asylum ? 0.5f : 0.f;
   if (count != 1 || !(std::abs(viewport.TopLeftX) <= origin_limit && std::abs(viewport.TopLeftY) <= origin_limit) ||
      viewport.Width != rect.x || viewport.Height != rect.y)
      return DrawResult::None;
   ComPtr<ID3D11Resource> depth;
   dsv->GetResource(&depth);
   if (Describe(depth.Get(), desc) && desc.Width == output.x && desc.Height == output.y)
   {
      scene_device = call.device;
      if (state.depth != depth)
         state.velocity.SetDepth(call.device, dsv.Get(), depth.Get());
      state.depth = depth;
      state.depth_format = Format::GetDepthReadFormat(desc.Format, false);
      state.scene = color;
      state.scene_format = target.Format;
      Engine::UE3::UE3RendererHooks::SceneDraw(call);
   }
   return DrawResult::None;
}

bool ObserveCopy(ID3D11DeviceContext* context, ID3D11Resource* destination, ID3D11Resource* source)
{
   if (scene_device && Engine::UE3::UE3RendererHooks::CurrentPhase() == Phase::Resolve && context->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE)
   {
      auto* device = Devices::Find(scene_device);
      if (device && device->game && device->game->scene.Get() == source)
         device->game->resolved = destination;
   }
   return false;
}

bool ObserveRegion(ID3D11DeviceContext* context, ID3D11Resource* dst, UINT sub, UINT x, UINT y, UINT z,
   ID3D11Resource* src, UINT src_sub, const D3D11_BOX*, UINT)
{
   if (!(sub | x | y | z | src_sub))
      ObserveCopy(context, dst, src);
   return false;
}

bool ObserveClearDepth(ID3D11DeviceContext* context, ID3D11DepthStencilView* view, UINT flags, FLOAT, UINT8)
{
   if (scene_device && view && (flags & D3D11_CLEAR_DEPTH) && context->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE)
   {
      auto* device = Devices::Find(scene_device);
      if (device && device->game && !device->game->evaluated && !device->game->depth_tagged && device->game->depth)
      {
         ComPtr<ID3D11Resource> resource;
         view->GetResource(&resource);
         if (resource == device->game->depth)
         {
            Db::TagResource(context, Db::Scene::DEPTH, resource.Get(), Db::Tag::Copy);
            device->game->depth_tagged = true;
         }
      }
   }
   return false;
}

bool Reconstruct(ID3D11Device* device, ID3D11DeviceContext* context, DeviceData& data, const Arkham::FrameView& view)
{
   auto& state = *data.game;
   auto* color = state.resolved ? state.resolved.Get() : state.scene.Get();
   const auto output = data.GetResolutions().output;
   const uint2 size{uint32_t(view.rect.x), uint32_t(view.rect.y)};
   D3D11_TEXTURE2D_DESC desc{};
   if (state.evaluated || !Describe(color, desc) || desc.Width != output.x || desc.Height != output.y ||
      Format::GetTypeless(desc.Format) != Format::GetTypeless(state.scene_format) || size.x > output.x || size.y > output.y)
      return false;
   data.SetRenderResolution(size, &view.camera, false);
   constexpr auto bind = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
   auto result = Db::GetTexture(device, "arkham_reconstructed"_h, output.x, output.y, state.scene_format, bind);
   if (!result || !result->uav)
      return false;
   using Motion = Engine::UE3::SceneMotion;
   if (Settings::IsEnabled() && SR::IsActive() && state.depth)
   {
      if (!state.depth_tagged)
         Db::TagResource(context, Db::Scene::DEPTH, state.depth.Get(), Db::Tag::Copy);
      const auto depth = Db::FindResource(device, Db::Scene::DEPTH);
      auto depth_srv = Motion::ReadView(device, depth.tagged ? depth.resource : nullptr, state.depth_format);
      const auto screen_mask = view.has_history ? state.cape.Replay(device, context, state.velocity, output, size) : nullptr;
      auto* objects = view.has_history ? state.velocity.objects.Get() : nullptr;
      Motion::Inputs inputs{view.reprojection, view.rect, {objects ? 1.f : 0.f, adapter == &Arkham::asylum ? 1.f : 0.f, 0.f, 0.f}};
      const Math::float2 delta{view.previous_jitter_pixels.x - view.camera.jitter_pixels.x,
         view.previous_jitter_pixels.y - view.camera.jitter_pixels.y};
      if (state.motion.Generate(device, context, size, inputs, depth_srv.Get(), objects, delta, screen_mask.Get()))
      {
         Db::TagResource(context, Db::Sr::COLOR, color);
         Db::TagResource(context, Db::Sr::OUTPUT, result->resource.Get());
         state.evaluated = SR::Draw(context, {.auto_exposure = true});
      }
   }
   if (!state.evaluated)
   {
      constexpr auto fallback = "UE3_SpatialFallback"_h;
      if (size == output || !Db::HasShader(device, fallback))
         return false;
      auto input = Db::GetTexture(device, "arkham_spatial_input"_h, output.x, output.y, state.scene_format, D3D11_BIND_SHADER_RESOURCE);
      if (!input || !input->srv)
         return false;
      context->CopySubresourceRegion(input->resource.Get(), 0, 0, 0, 0, color, 0, nullptr);
      Db::BindShader(context, fallback, {.custom_data_1 = size.x, .custom_data_2 = size.y});
      context->CSSetShaderResources(0, 1, input->srv.GetAddressOf());
      context->CSSetUnorderedAccessViews(0, 1, result->uav.GetAddressOf(), nullptr);
      context->Dispatch((output.x + 7) / 8, (output.y + 7) / 8, 1);
      ID3D11UnorderedAccessView* empty = nullptr;
      context->CSSetUnorderedAccessViews(0, 1, &empty, nullptr);
   }
   else
      data.MarkPass(PassMarker::Taa);
   context->CopySubresourceRegion(color, 0, 0, 0, 0, result->resource.Get(), 0, nullptr);
   if (state.scene.Get() != color)
      context->CopySubresourceRegion(state.scene.Get(), 0, 0, 0, 0, result->resource.Get(), 0, nullptr);
   return true;
}

} // namespace

void Arkham::OnInitDevice(DeviceData& device)
{
   device.game->hooks = Engine::UE3::UE3RendererHooks::Install(*adapter);
   if (!device.game->hooks)
      Log::Warning("Arkham Engine: waiting for matching unpacked renderer code");
}

void Arkham::OnPresent(DeviceData& data, IDXGISwapChain*)
{
   auto& state = *data.game;
   if (!state.hooks)
      state.hooks = Engine::UE3::UE3RendererHooks::Install(*adapter);
   state.scene.Reset();
   state.resolved.Reset();
   state.depth.Reset();
   state.depth_tagged = false;
   state.velocity.history.Advance();
   state.cape.Advance();
   state.velocity.objects.Reset();
   state.velocity.scene_depth.Reset();
   scene_device = nullptr;
   inspected_context = nullptr;
   const bool active = std::exchange(state.evaluated, false) && Settings::IsEnabled() && SR::IsActive();
   data.SetRenderResolution(Engine::UE3::UE3RendererHooks::BeginFrame(data.GetResolutions().output, active, Engine::UE3::GetTargetScreenPercentage()), nullptr, false);
}

void Arkham::OnInitSwapchain(DeviceData& data, IDXGISwapChain*, bool)
{
   data.game->evaluated = false;
   Display::DisplayMode::SetGameHdr(false);
   OnPresent(data, nullptr);
}

void Arkham::ApexCape::Observe(const D3D11::Call& call)
{
   auto& state = *call.device_data->game;
   state.cape.Capture(call, state.depth.Get());
}

bool Arkham::ResolvePlayerScene(const FrameView& view)
{
   auto* data = scene_device ? Devices::Find(scene_device) : nullptr;
   if (!data || !data->game)
      return false;
   Hooks::Scope::Guard scope;
   ComPtr<ID3D11DeviceContext> context;
   scene_device->GetImmediateContext(&context);
   Draw::D3D11::StateStack graphics{.mask = Draw::FULL_GRAPHICS};
   Draw::D3D11::StateStack compute{.mask = Draw::COMPUTE};
   Draw::D3D11::Save(context.Get(), graphics);
   Draw::D3D11::Save(context.Get(), compute);
   context->OMSetRenderTargets(0, nullptr, nullptr);
   const bool ok = Reconstruct(scene_device, context.Get(), *data, view);
   Draw::D3D11::Restore(context.Get(), compute);
   Draw::D3D11::Restore(context.Get(), graphics);
   return ok;
}

D3D11::Events Arkham::Configure(const Adapter& selected, Options& options)
{
   adapter = &selected;
   Engine::UE3::SceneMotion::Register();
   Db::RegisterRuntimeTexture("arkham_screen_motion");
   Db::RegisterRuntimeTexture("arkham_reconstructed");
   Db::RegisterRuntimeTexture("arkham_spatial_input");
   options.device_data = GameDeviceDataType::Of<GameDeviceData>();
   return {.on_create_shader = &Engine::UE3::ObjectVelocity::Classify,
      .on_bind_render_targets = &OnTargets,
      .on_bind_render_targets_and_unordered_access_views = &OnTargetsAndUavs,
      .on_bind_viewports = [](ID3D11DeviceContext*, UINT, const D3D11_VIEWPORT*) { inspected_context = nullptr; },
      .on_copy_resource = &ObserveCopy,
      .on_copy_subresource_region = &ObserveRegion,
      .on_clear_depth_stencil_view = &ObserveClearDepth,
      .on_draw_or_dispatch = &ObserveDraw};
}
} // namespace Luma::Game
#endif
