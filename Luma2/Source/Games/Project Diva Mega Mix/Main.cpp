#include "Luma.hpp"
#include "Settings.hpp"
#include "Effects/SMAA/D3D11/D3D11Smaa.hpp"
#include "Effects/XeGTAO/D3D11/D3D11XeGTAO.hpp"
#include "Resources/D3D11/D3D11CBufferReadback.hpp"
#include "Shaders/D3D11/D3D11Variants.hpp"
#include "System/MemoryScan.hpp"
#include <chrono>
#include <cmath>
#include <mutex>
#include <wrl/client.h>

using namespace Luma;
using Microsoft::WRL::ComPtr;
using Clock = std::chrono::steady_clock;

struct Luma::Game::GameDeviceData
{
   int tonemap = 0;
   bool history = false, ping = false, applied = false;
   unsigned exposure_index = 0;
   Clock::time_point next_exposure{};
   ComPtr<ID3D11ShaderResourceView> depth;
   ComPtr<ID3D11SamplerState> linear;
   float px = 0, py = 0;
   Resources::CBufferReadback::D3D11::ShadowCache scene_buffers;
   float previous_progress = 0;
   float ui_white = 0;
   Clock::time_point last_present{};
};

namespace {
using Diva::cb_luma_global_settings;
using Game::DrawResult;
using Game::D3D11::Call;
using Math::uint2;
namespace DB = Resources::Database;

constexpr uint32_t TONEMAPS[] = {0x7CFCDF1A, 0x6047C5DE, 0x8CAB805E, 0x87371E76, 0xB3273DF8, 0x55660220, 0x29307B56, 0x5A8C281C, 0xCBB08175, 0xD4CB36EE, 0xF6BEC634};
constexpr uint32_t FINAL[] = {0x56443BE9, 0x26AF16B8};
constexpr uint32_t HUD[] = {0xD0162389, 0x7F6C8EC7, 0x67B157BC, 0xE67536D6, 0x5EE147A2};
constexpr uint32_t COPY[] = {0xA200B172};
constexpr uint32_t EXPOSURE[] = {0xA58C1868};
constexpr uint32_t RESOLVE[] = {0x5C5FD160};
constexpr uint32_t SKIN[] = {0x93881580, 0xCF8047E0};
constexpr uint32_t POST[] = {0x83AE9A79, 0x8814AF0D, 0x043F4B65, 0x7D2DE42C, 0xD7064E88, 0x68722F15};
constexpr int TONEMAPPED = 0x40000000, COMPOSED = 0x08000000, HEALTH_DELTA = 0x02000000;

uint32_t Pixel(const Call& call) { return call.hashes[static_cast<size_t>(ShaderStage::Pixel)]; }

ComPtr<ID3D11ShaderResourceView> Input(const Call& call, UINT slot)
{
   ComPtr<ID3D11ShaderResourceView> view;
   call.context->PSGetShaderResources(slot, 1, &view);
   return view;
}

ComPtr<ID3D11RenderTargetView> Target(const Call& call)
{
   ComPtr<ID3D11RenderTargetView> view;
   call.context->OMGetRenderTargets(1, &view, nullptr);
   return view;
}

ComPtr<ID3D11Resource> Resource(ID3D11View* view)
{
   ComPtr<ID3D11Resource> resource;
   if (view) view->GetResource(&resource);
   return resource;
}

D3D11_TEXTURE2D_DESC Describe(ID3D11Resource* resource)
{
   D3D11_TEXTURE2D_DESC desc{};
   ComPtr<ID3D11Texture2D> texture;
   if (resource && SUCCEEDED(resource->QueryInterface(IID_PPV_ARGS(&texture)))) texture->GetDesc(&desc);
   return desc;
}

uint2 Size(ID3D11View* view)
{
   const auto desc = Describe(Resource(view).Get());
   return {desc.Width, desc.Height};
}

auto Texture(const Call& call, uint64_t key, uint2 size, DXGI_FORMAT format, UINT bind = D3D11_BIND_RENDER_TARGET)
{
   return DB::GetTexture(call.device, key, size.x, size.y, format, D3D11_BIND_SHADER_RESOURCE | bind);
}

bool Dispatch(const Call& call, uint64_t shader, const DB::D3D11::Texture& output, uint2 size, std::initializer_list<ID3D11ShaderResourceView*> inputs, DB::CustomData custom = {})
{
   if (!DB::HasShader(call.device, shader))
      return false;
   Draw::D3D11::StateStack stack{.mask = Draw::COMPUTE};
   // An attached DSV would silently null the depth SRV during predication.
   stack.mask.targets = true;
   Draw::D3D11::Save(call.context, stack);
   call.context->OMSetRenderTargets(0, nullptr, nullptr);
   DB::BindShader(call.context, shader, custom);
   call.context->CSSetUnorderedAccessViews(0, 1, &output.uav, nullptr);
   call.context->CSSetShaderResources(0, UINT(inputs.size()), inputs.begin());
   call.context->Dispatch((size.x + 7) / 8, (size.y + 7) / 8, 1);
   Draw::D3D11::Restore(call.context, stack);
   return true;
}

void Original(const Call& call)
{
   Shaders::Variants::D3D11::BindRequestedResources(call.context, call.variant_stages);
   Draw::RunOriginal(call);
}

DrawResult Exposure(const Call& call)
{
   auto& game = *call.device_data->game;
   int rate = Settings::Get<int>("AutoExposureRate");
   if (!rate || game.tonemap) return DrawResult::None;
   D3D11_VIEWPORT vp{};
   UINT n = 1;
   call.context->RSGetViewports(&n, &vp);
   // The game resets its entire 32x1 exposure history on cuts.
   if (n != 1 || vp.Width != 1 || vp.Height != 1) return DrawResult::None;
   auto now = Clock::now();
   if (now < game.next_exposure) return DrawResult::Skip;
   game.next_exposure = now + std::chrono::microseconds(1000000 / rate);
   auto saved = vp;
   vp.TopLeftX = float(game.exposure_index++ % 32);
   call.context->RSSetViewports(1, &vp);
   Original(call);
   call.context->RSSetViewports(1, &saved);
   return DrawResult::Replaced;
}

// Scene b1 stores three view rows at c58, then three inverse rows and the view-projection at c64.
struct Projection
{
   float rows[8][4];
};

// Track only the Scene cbuffer. Reading it synchronously for every character would stall the GPU.
Resources::CBufferReadback::D3D11::ShadowCache* SceneCache(ID3D11Resource* resource)
{
   D3D11_RESOURCE_DIMENSION dimension;
   resource->GetType(&dimension);
   if (dimension != D3D11_RESOURCE_DIMENSION_BUFFER) return nullptr;
   D3D11_BUFFER_DESC desc;
   static_cast<ID3D11Buffer*>(resource)->GetDesc(&desc);
   if (!(desc.BindFlags & D3D11_BIND_CONSTANT_BUFFER) || desc.ByteWidth != 78 * 16) return nullptr;
   ComPtr<ID3D11Device> device;
   resource->GetDevice(&device);
   auto data = Devices::Find(device.Get());
   return data && data->game ? &data->game->scene_buffers : nullptr;
}

void MapScene(ID3D11DeviceContext* ctx, ID3D11Resource* resource, UINT, D3D11_MAP type, UINT, D3D11_MAPPED_SUBRESOURCE& mapped)
{
   if (auto cache = SceneCache(resource)) cache->OnMap(ctx, resource, type, mapped);
}

bool UnmapScene(ID3D11DeviceContext* ctx, ID3D11Resource* resource, UINT)
{
   if (auto cache = SceneCache(resource)) cache->OnUnmap(ctx, resource);
   return false;
}

bool UpdateScene(ID3D11DeviceContext*, ID3D11Resource* resource, UINT, const D3D11_BOX* box, const void* data, UINT, UINT, UINT flags)
{
   if (auto cache = SceneCache(resource)) cache->OnUpdateSubresource(resource, box, data, flags);
   return false;
}

void DestroyResource(ID3D11Device* device, const ID3D11Resource* resource)
{
   if (auto data = Devices::Find(device); data && data->game) data->game->scene_buffers.OnResourceDestroyed(resource);
}

DrawResult CaptureScene(const Call& call)
{
   auto& game = *call.device_data->game;
   const bool ao = Settings::Get<bool>("XeGTAOEnable");
   if ((!ao && Settings::Get<Settings::EnumIndex>("AntiAliasing").value != 3) || game.depth || call.context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) return DrawResult::None;
   ComPtr<ID3D11DepthStencilView> dsv;
   ComPtr<ID3D11RenderTargetView> rtv;
   call.context->OMGetRenderTargets(1, &rtv, &dsv);
   auto depth = Resource(dsv.Get()), color = Resource(rtv.Get());
   auto desc = Describe(depth.Get());
   if (!color || desc.Format != DXGI_FORMAT_R32_TYPELESS || desc.Width <= 512 || Size(rtv.Get()) != Size(dsv.Get())) return DrawResult::None;
   game.px = game.py = 0;
   if (ao)
   {
      ComPtr<ID3D11Buffer> scene;
      call.context->PSGetConstantBuffers(1, 1, &scene);
      auto projection = game.scene_buffers.Read<Projection>(scene.Get(), 58 * 16);
      if (!projection) projection = Resources::CBufferReadback::D3D11::Read<Projection>(call.context, ShaderStage::Pixel, 1u, 58u * 16);
      if (projection)
      {
         auto scale = [&](int i) {
            const auto a = projection->rows[i], b = projection->rows[6 + i];
            return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
         };
         game.px = scale(0);
         game.py = scale(1);
      }
   }
   D3D11_SHADER_RESOURCE_VIEW_DESC view{};
   view.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
   view.Format = DXGI_FORMAT_R32_FLOAT;
   view.Texture2D.MipLevels = 1;
   if (SUCCEEDED(call.device->CreateShaderResourceView(depth.Get(), &view, &game.depth)))
   {
      DB::TagResource(call.context, DB::Scene::DEPTH, depth.Get());
      DB::TagResource(call.context, "diva_scene"_h, color.Get());
   }
   return DrawResult::None;
}

// Separable filters share the same full-screen triangle and pass dimensions through LumaData.
struct Filter
{
   const Call& call;
   Draw::D3D11::StateStack stack{.mask = Draw::FULL_GRAPHICS};

   Filter(const Call& call, uint64_t vertex) : call(call)
   {
      auto ctx = call.context;
      Draw::D3D11::Save(ctx, stack);
      ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
      ctx->IASetInputLayout(nullptr);
      ctx->RSSetState(nullptr);
      ctx->OMSetBlendState(nullptr, nullptr, ~0u);
      ctx->PSSetSamplers(0, 1, call.device_data->game->linear.GetAddressOf());
      DB::BindShader(ctx, vertex);
   }

   ~Filter() { Draw::D3D11::Restore(call.context, stack); }

   void Pass(uint64_t shader, ID3D11ShaderResourceView* src, ID3D11RenderTargetView* dst, bool vertical = false)
   {
      auto ctx = call.context;
      auto from = Size(src), to = Size(dst);
      D3D11_VIEWPORT vp{0, 0, float(to.x), float(to.y), 0, 1};
      ctx->RSSetViewports(1, &vp);
      ctx->OMSetRenderTargets(1, &dst, nullptr);
      ctx->PSSetShaderResources(0, 1, &src);
      DB::BindShader(ctx, shader, {from.x, from.y, vertical ? 1.f : 0.f, Settings::Get<float>("BloomSigma")});
      ctx->Draw(3, 0);
   }
};

constexpr uint32_t BLUR[] = {0x4E2A88FE};
constexpr uint32_t BLOOM[] = {0xCD83E95E};
constexpr uint32_t SKIN_BLUR[] = {0x086EEB5C, 0x54415551};

DrawResult Blur(const Call& call)
{
   auto src = Input(call, 0);
   auto dst = Target(call);
   auto size = Size(src.Get());
   if (!src || !dst || size != Size(dst.Get())) return DrawResult::None;
   const bool shadow = size == uint2{512, 512} && Describe(Resource(src.Get()).Get()).Format == DXGI_FORMAT_R8G8B8A8_UNORM;
   if (shadow ? !Settings::Get<bool>("ShadowFilter") : size != uint2{512, 256} || !Settings::Get<bool>("ReflectionFilter")) return DrawResult::None;
   const uint64_t shaders[] = {shadow ? "Luma_MegaMix_ESMColorGaussian_MainVS"_h : "Luma_MegaMix_DuplicateWorldReflections_MainVS"_h,
      shadow ? "Luma_MegaMix_ESMColorGaussian_DownPreFilter"_h : "Luma_MegaMix_DuplicateWorldReflections_DownFilter"_h,
      shadow ? "Luma_MegaMix_ESMColorGaussian_Down"_h : "Luma_MegaMix_DuplicateWorldReflections_Down"_h,
      shadow ? "Luma_MegaMix_ESMColorGaussian_UpPostFilter"_h : "Luma_MegaMix_DuplicateWorldReflections_Up"_h};
   for (auto shader : shaders)
      if (!DB::HasShader(call.device, shader)) return DrawResult::None;
   auto format = shadow ? DXGI_FORMAT_R16G16_FLOAT : DXGI_FORMAT_R11G11B10_FLOAT;
   auto x = Texture(call, shadow ? "diva_shadow_x"_h : "diva_reflection_x"_h, {size.x / 2, size.y}, format);
   auto y = Texture(call, shadow ? "diva_shadow_y"_h : "diva_reflection_y"_h, {size.x / 2, size.y / 2}, format);
   if (!x || !y) return DrawResult::None;
   Filter filter(call, shaders[0]);
   filter.Pass(shaders[1], src.Get(), x->rtv);
   filter.Pass(shaders[2], x->srv, y->rtv, true);
   filter.Pass(shaders[3], y->srv, dst.Get());
   // Leave the game's subsequent copy (0x58A712B5) to apply its own scale and offset.
   return DrawResult::Replaced;
}

DrawResult SkinBlur(const Call& call)
{
   if (!Settings::Get<int>("Defines.CUSTOM_SSS_HQBLUR")) return DrawResult::None;
   auto shader = Pixel(call) == 0x086EEB5C ? "Luma_MegaMix_PreSSS"_h : "Luma_MegaMix_SSS0"_h;
   if (!DB::HasShader(call.device, shader)) return DrawResult::None;
   Draw::D3D11::StateStack stack{.mask = Draw::FULL_GRAPHICS};
   Draw::D3D11::Save(call.context, stack);
   DB::BindShader(call.context, shader);
   Draw::RunOriginal(call);
   Draw::D3D11::Restore(call.context, stack);
   return DrawResult::Replaced;
}

constexpr std::string_view BLOOM_TEXTURES[] = {"diva_bloom_x0", "diva_bloom_y0", "diva_bloom_x1", "diva_bloom_y1", "diva_bloom_x2", "diva_bloom_y2", "diva_bloom_x3", "diva_bloom_y3"};

DrawResult Bloom(const Call& call)
{
   if (!Settings::Get<bool>("GaussianBloom")) return DrawResult::None;
   auto src = Input(call, 0);
   auto size = Size(src.Get());
   if (size.x < 32 || size.y < 32) return DrawResult::None;
   for (auto shader : {"Luma_Diva_Bloom_VS"_h, "Luma_Diva_Bloom_DownsampleBeforePrefilter_PS"_h, "Luma_Diva_Bloom_Prefilter_PS"_h, "Luma_Diva_Bloom_Downsample_PS"_h, "Luma_Diva_Bloom_Combine_PS"_h})
      if (!DB::HasShader(call.device, shader)) return DrawResult::None;
   ID3D11ShaderResourceView* levels[4]{};
   {
      Filter filter(call, "Luma_Diva_Bloom_VS"_h);
      auto input = src.Get();
      for (unsigned i = 0; i < 4; ++i)
      {
         const auto width = size.x >> i, height = size.y >> i;
         auto x = Texture(call, Utils::Hash::Name(BLOOM_TEXTURES[i * 2]), {width, i ? height * 2 : height}, DXGI_FORMAT_R16G16B16A16_FLOAT);
         auto y = Texture(call, Utils::Hash::Name(BLOOM_TEXTURES[i * 2 + 1]), {width, height}, DXGI_FORMAT_R16G16B16A16_FLOAT);
         if (!x || !y) return DrawResult::None;
         filter.Pass(i ? "Luma_Diva_Bloom_Downsample_PS"_h : "Luma_Diva_Bloom_DownsampleBeforePrefilter_PS"_h, input, x->rtv);
         filter.Pass(i ? "Luma_Diva_Bloom_Downsample_PS"_h : "Luma_Diva_Bloom_Prefilter_PS"_h, x->srv, y->rtv, true);
         levels[i] = input = y->srv;
      }
   }
   Draw::D3D11::StateStack stack{.mask = Draw::FULL_GRAPHICS};
   Draw::D3D11::Save(call.context, stack);
   call.context->PSSetShaderResources(0, 4, levels);
   call.context->PSSetSamplers(0, 1, call.device_data->game->linear.GetAddressOf());
   DB::BindShader(call.context, "Luma_Diva_Bloom_Combine_PS"_h);
   Draw::RunOriginal(call);
   Draw::D3D11::Restore(call.context, stack);
   return DrawResult::Replaced;
}

DrawResult Post(const Call& call)
{
   auto& game = *call.device_data->game;
   const auto ps = Pixel(call);
   if (ps != 0x68722F15 && Settings::Get<bool>("DisableDepthOfField"))
   {
      if (ps != 0xD7064E88) return DrawResult::Skip;
      // The last DoF pass normally resolves the blurred image over the original at t3.
      auto src = Resource(Input(call, 3).Get()), dst = Resource(Target(call).Get());
      auto a = Describe(src.Get()), b = Describe(dst.Get());
      if (!src || !dst || a.Width != b.Width || a.Height != b.Height || a.Format != b.Format) return DrawResult::None;
      call.context->CopySubresourceRegion(dst.Get(), 0, 0, 0, 0, src.Get(), 0, nullptr);
      return DrawResult::Replaced;
   }
   if ((ps != 0x68722F15 && ps != 0x043F4B65) || game.applied || !(game.px > 0 && game.py > 0) || !game.depth || !DB::HasShader(call.device, "Luma_MegaMix_ApplyAO"_h)) return DrawResult::None;
   const auto input = Input(call, ps == 0x043F4B65 ? 1 : 0);
   const auto scene = Resource(input.Get());
   if (!scene || scene.Get() != DB::FindResource(call.device, "diva_scene"_h).resource || Describe(scene.Get()).Format != DXGI_FORMAT_R16G16B16A16_FLOAT) return DrawResult::None;
   auto size = Size(input.Get());
   auto ao = Texture(call, "diva_ao"_h, size, DXGI_FORMAT_R8_UNORM, D3D11_BIND_UNORDERED_ACCESS);
   auto output = Texture(call, "diva_shaded"_h, size, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_UNORDERED_ACCESS);
   if (!ao || !output) return DrawResult::None;
   Effects::XeGTAO::Params params{
      .width = size.x,
      .height = size.y,
      .ndc_to_view_mul = {2 / game.px, -2 / game.py},
      .ndc_to_view_add = {-1 / game.px, 1 / game.py},
      .clip_near = 0.05f,
      .clip_far = 6000.f,
      .reversed_depth = true,
      .final_value_power = cb_luma_global_settings.GameSettings.XeGTAOFinalPower,
      .quality = static_cast<Effects::XeGTAO::Quality>(Settings::Get<Settings::EnumIndex>("XeGTAOQuality").value),
   };
   if (Effects::XeGTAO::D3D11::Draw(call.context, game.depth.Get(), ao->uav, params) && Dispatch(call, "Luma_MegaMix_ApplyAO"_h, *output, size, {input.Get(), ao->srv}))
   {
      call.context->CopySubresourceRegion(scene.Get(), 0, 0, 0, 0, output->resource, 0, nullptr);
      game.applied = true;
   }
   return DrawResult::None;
}

DrawResult Tonemap(const Call& call)
{
   auto& game = *call.device_data->game;
   if (game.tonemap & COMPOSED) return DrawResult::None;
   game.tonemap = TONEMAPPED | int(std::find(std::begin(TONEMAPS), std::end(TONEMAPS), Pixel(call)) - std::begin(TONEMAPS));
   call.device_data->MarkPass(PassMarker::MainPostProcessing);
   auto lut = Input(call, 2);
   if (!lut || !DB::HasShader(call.device, "Luma_MegaMix_LUTBiasCached"_h)) return DrawResult::None;
   auto biased = Texture(call, "diva_lut"_h, {2048, 1}, DXGI_FORMAT_R16_FLOAT, D3D11_BIND_UNORDERED_ACCESS);
   if (!biased) return DrawResult::None;
   auto ctx = call.context;
   Draw::D3D11::StateStack stack{.mask = Draw::COMPUTE};
   Draw::D3D11::Save(ctx, stack);
   DB::BindShader(ctx, "Luma_MegaMix_LUTBiasCached"_h);
   ComPtr<ID3D11SamplerState> smp;
   ctx->PSGetSamplers(2, 1, &smp);
   ctx->CSSetSamplers(0, 1, smp.GetAddressOf());
   ctx->CSSetShaderResources(0, 1, lut.GetAddressOf());
   ctx->CSSetUnorderedAccessViews(0, 1, &biased->uav, nullptr);
   ctx->Dispatch(2048 / 64, 1, 1);
   Draw::D3D11::Restore(ctx, stack);
   auto old = Input(call, 11);
   ctx->PSSetShaderResources(11, 1, &biased->srv);
   Original(call);
   ctx->PSSetShaderResources(11, 1, old.GetAddressOf());
   return DrawResult::Replaced;
}

DrawResult Resolve(const Call& call)
{
   auto mode = Settings::Get<Settings::EnumIndex>("AntiAliasing").value;
   if (!mode) return DrawResult::None;
   auto input = Input(call, 0);
   auto target = Target(call);
   auto size = Size(input.Get());
   if (!input || !target || size != Size(target.Get())) return DrawResult::None;
   auto ctx = call.context;
   if (mode == 3)
   {
      ID3D11ShaderResourceView* edges = nullptr;
      const auto& depth = call.device_data->game->depth;
      if (depth && Size(depth.Get()) == size)
      {
         auto mask = Texture(call, "diva_edges"_h, size, DXGI_FORMAT_R8_UNORM, D3D11_BIND_UNORDERED_ACCESS);
         if (mask && Dispatch(call, "Luma_MegaMix_Edges"_h, *mask, size, {depth.Get()})) edges = mask->srv;
      }
      return Effects::SMAA::D3D11::Draw(ctx, input.Get(), target.Get(), {.gamma_encoded = true}, nullptr, edges) ? DrawResult::Replaced : DrawResult::None;
   }
   if (mode == 1)
   {
      auto src = Resource(input.Get()), dst = Resource(target.Get());
      if (Describe(src.Get()).Format != Describe(dst.Get()).Format) return DrawResult::None;
      ctx->CopySubresourceRegion(dst.Get(), 0, 0, 0, 0, src.Get(), 0, nullptr);
      return DrawResult::Replaced;
   }
   auto tmp = Texture(call, "diva_dlaa"_h, size, DXGI_FORMAT_R16G16B16A16_FLOAT);
   if (!tmp || !DB::HasShader(call.device, "Luma_MegaMix_DLAA_VS"_h) || !DB::HasShader(call.device, "Luma_MegaMix_DLAA_PreFilter"_h) || !DB::HasShader(call.device, "Luma_MegaMix_DLAA_Resolve"_h)) return DrawResult::None;
   Draw::D3D11::StateStack stack{.mask = Draw::FULL_GRAPHICS};
   Draw::D3D11::Save(ctx, stack);
   DB::BindShader(ctx, "Luma_MegaMix_DLAA_VS"_h);
   DB::BindShader(ctx, "Luma_MegaMix_DLAA_PreFilter"_h);
   ctx->OMSetRenderTargets(1, &tmp->rtv, nullptr);
   Draw::RunOriginal(call);
   ctx->OMSetRenderTargets(1, target.GetAddressOf(), nullptr);
   ctx->PSSetShaderResources(0, 1, &tmp->srv);
   DB::BindShader(ctx, "Luma_MegaMix_DLAA_Resolve"_h);
   Draw::RunOriginal(call);
   Draw::D3D11::Restore(ctx, stack);
   return DrawResult::Replaced;
}

DrawResult Hud(const Call& call)
{
   auto& flags = call.device_data->game->tonemap;
   if (!(flags & COMPOSED)) return DrawResult::None;
   if (Pixel(call) == 0xD0162389) flags |= HEALTH_DELTA;
   return Settings::Get<bool>("HideHUD") || (Pixel(call) == 0x7F6C8EC7 && Settings::Get<bool>("HideText")) ? DrawResult::Skip : DrawResult::None;
}

DrawResult Final(const Call& call)
{
   auto& game = *call.device_data->game;
   const bool ssaa = Pixel(call) == 0x26AF16B8;
   if (game.tonemap & COMPOSED) return Hud(call);
   auto target = Target(call);
   auto input = Input(call, 0);
   auto size = Size(target.Get());
   if (!input || !target) return DrawResult::None;
   // SSAAEnable replaces Final with a simple sprite after the tonemap.
   if (ssaa && (!(game.tonemap & TONEMAPPED) || Size(input.Get()).x <= size.x || !DB::HasShader(call.device, "Luma_MegaMix_Final"_h))) return DrawResult::None;
   game.tonemap |= COMPOSED;
   const bool blend = Settings::Get<int>("Defines.CUSTOM_PS4BLUR_1") != 0;
   if (!ssaa && !blend)
   {
      game.history = false;
      return DrawResult::None;
   }
   auto ctx = call.context;
   Draw::D3D11::StateStack stack{.mask = Draw::FULL_GRAPHICS};
   Draw::D3D11::Save(ctx, stack);
   if (blend)
   {
      auto prev = Texture(call, game.ping ? "diva_prev_a"_h : "diva_prev_b"_h, size, DXGI_FORMAT_R11G11B10_FLOAT);
      auto next = Texture(call, game.ping ? "diva_prev_b"_h : "diva_prev_a"_h, size, DXGI_FORMAT_R11G11B10_FLOAT);
      if (prev && next)
      {
         ID3D11RenderTargetView* targets[] = {target.Get(), next->rtv};
         ctx->OMSetRenderTargets(2, targets, nullptr);
         auto source = game.history && !prev->created ? prev->srv : input.Get();
         ctx->PSSetShaderResources(1, 1, &source);
         game.ping = !game.ping;
         game.history = true;
      }
   }
   if (ssaa)
   {
      DB::BindShader(ctx, "Luma_MegaMix_Final"_h);
      ctx->PSSetSamplers(1, 1, game.linear.GetAddressOf());
      Draw::RunOriginal(call);
   }
   else
      Original(call);
   Draw::D3D11::Restore(ctx, stack);
   return DrawResult::Replaced;
}

DrawResult Output(const Call& call)
{
   if (!(call.device_data->game->tonemap & (TONEMAPPED | COMPOSED)) || !DB::HasShader(call.device, "Luma_MegaMix_ToSwapchain"_h)) return DrawResult::None;
   Draw::D3D11::StateStack stack{.mask = Draw::SIMPLE_GRAPHICS};
   Draw::D3D11::Save(call.context, stack);
   DB::BindShader(call.context, "Luma_MegaMix_ToSwapchain"_h);
   Draw::RunOriginal(call);
   Draw::D3D11::Restore(call.context, stack);
   return DrawResult::Replaced;
}

// Mega Mix exposes data fields, not call sites. No executable code needs a detour.
struct GameMemory
{
   uint32_t* limit = nullptr;
   uintptr_t* menu = nullptr;
   uint32_t* song = nullptr;
   float* time = nullptr;
   bool overridden = false;

   bool InMenu() const
   {
      if (!menu || !*menu) return false;
      uint8_t flag = 0;
      return ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(*menu + 0x780), &flag, sizeof(flag), nullptr) && (flag & 1);
   }

   void SetLimit(uint32_t value)
   {
      if (limit && *limit != value) System::Memory::PatchMemory(limit, &value, sizeof(value));
   }
} memory;

void OnInitDevice(DeviceData& data)
{
   static std::once_flag once;
   std::call_once(once, [] {
      auto base = reinterpret_cast<std::byte*>(GetModuleHandleW(L"DivaMegaMix.exe"));
      if (!base) return;
      auto dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
      auto nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
      if (nt->OptionalHeader.SizeOfImage < 0x14ABBBC) return;
      // Only accept the known frame cap field in writable image data.
      auto limit = reinterpret_cast<uint32_t*>(base + 0x14ABBB8);
      MEMORY_BASIC_INFORMATION page{};
      if (!VirtualQuery(limit, &page, sizeof(page)) || page.Protect != PAGE_READWRITE || *limit != 60) return;
      for (auto offset : {0x11481E8, 0x12B6350, 0x12EF668})
      {
         if (!VirtualQuery(base + offset, &page, sizeof(page)) || page.Protect != PAGE_READWRITE || page.AllocationBase != base) return;
      }
      memory.limit = limit;
      memory.menu = reinterpret_cast<uintptr_t*>(base + 0x11481E8);
      memory.song = reinterpret_cast<uint32_t*>(base + 0x12B6350);
      memory.time = reinterpret_cast<float*>(base + 0x12EF668);
   });
   D3D11_SAMPLER_DESC desc{};
   desc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
   desc.AddressU = desc.AddressV = desc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
   desc.MaxLOD = D3D11_FLOAT32_MAX;
   desc.ComparisonFunc = D3D11_COMPARISON_NEVER;
   std::get<ID3D11Device*>(data.device)->CreateSamplerState(&desc, &data.game->linear);
}

void RestoreLimit()
{
   if (memory.overridden) memory.SetLimit(60);
   memory.overridden = false;
}

void OnPresent(DeviceData& data, IDXGISwapChain*)
{
   auto& game = *data.game;
   game.depth.Reset();
   game.applied = false;
   if (!(game.tonemap & COMPOSED)) game.history = false;
   game.tonemap = 0;
   auto& cb = cb_luma_global_settings;
   auto& settings = cb.GameSettings;
   const bool menu = memory.InMenu();
   if (memory.limit && Settings::IsEnabled() && Settings::Get<bool>("FrameLimitOverride"))
   {
      // The game resets its limit to 60 every frame.
      memory.SetLimit(menu && Settings::Get<bool>("LimitMenus") ? 60u : Settings::Get<int>("FrameLimit"));
      memory.overridden = true;
   }
   else
      RestoreLimit();
   settings.ProgressBarColorPacked = Settings::Get<int>("ProgressRed") | (Settings::Get<int>("ProgressGreen") << 8) | (Settings::Get<int>("ProgressBlue") << 16);
   const float progress = !menu && memory.time && memory.time[0] > 0 ? std::clamp(memory.time[1] / memory.time[0], 0.f, 1.f) : 0;
   settings.ProgressBarRatio = progress > game.previous_progress ? progress : -1.f;
   game.previous_progress = progress;
   // Clamp unusually bright songs to one stop without changing the user's saved display peak.
   constexpr uint32_t limited[] = {40, 615, 3, 814, 807, 739, 250, 261, 82, 727, 629, 434, 243, 244, 234};
   const float paper = cb.DisplayMode == 0 ? 80.f : std::max(1.f, cb.GamePaperWhiteNits);
   float peak = cb.DisplayMode == 0 ? paper : std::max(paper, cb.PeakWhiteNits);
   if (!menu && memory.song && Settings::Get<bool>("SongHighlights") && std::ranges::find(limited, *memory.song) != std::end(limited)) peak = std::min(peak, 2 * paper);
   auto correct = [](float x) {
      if (!Settings::Get<int>("Defines.CUSTOM_HDTVREC709_1")) return x;
      x = x <= 0.0031308f ? 12.92f * x : 1.055f * powf(x, 1.f / 2.4f) - 0.055f;
      return x <= 0.081f ? x / 4.5f : powf((x + 0.099f) / 1.099f, 1.f / 0.45f);
   };
   settings.TonemapperPeakCached = correct(peak / paper);
   // Scale the scene before UI blending and undo that scale in ToSwapchain. Core keeps its own paper white.
   const auto now = Clock::now();
   if (memory.menu && Settings::Get<bool>("SeparateUI"))
   {
      const auto menu_white = Settings::Get<float>("MenuWhite"), play_white = Settings::Get<float>("GameplayWhite");
      const auto target = menu ? menu_white : play_white;
      const auto duration = Settings::Get<float>(target > game.ui_white ? "UIFadeUp" : "UIFadeDown");
      if (!game.ui_white || duration <= 0 || menu_white == play_white)
         game.ui_white = target;
      else
      {
         const auto elapsed = std::chrono::duration<float, std::milli>(now - game.last_present).count();
         const float delta = std::abs(play_white - menu_white) * elapsed / duration;
         game.ui_white += std::clamp(target - game.ui_white, -delta, delta);
      }
   }
   else
      game.ui_white = std::max(1.f, cb.UIPaperWhiteNits);
   game.last_present = now;
   settings.IntermediateScalingCached = cb.DisplayMode == 0 ? 1.f : correct(paper / game.ui_white);
   settings.TonemapperMaxExpectedCached = settings.WhiteClip / paper * 6000000.f * powf(peak / 1000.f, peak < 1000 ? 4.4f : 3.6f);
}

void Instance(CB::LumaInstanceData& data, const Game::GameDeviceData* game, const Resolutions&)
{
   data.GameData.TonemapInfo = game ? game->tonemap : 0;
}

std::optional<std::string> NeedsLimit()
{
   if (!memory.limit) return "The game's frame limit address could not be verified.";
   if (!Settings::Get<bool>("FrameLimitOverride")) return "Enable the frame limit override first.";
   return {};
}

std::optional<std::string> NeedsAO()
{
   if (!Settings::Get<bool>("XeGTAOEnable")) return "Enable XeGTAO first.";
   return {};
}

std::optional<std::string> NeedsUI()
{
   if (!memory.menu) return "The menu address could not be verified.";
   if (!Settings::Get<bool>("SeparateUI")) return "Enable separate menu and gameplay brightness first.";
   return {};
}

const Settings::Compatibility::Rule RULES[] = {
   {.id = "diva_ui_game", .setting = "GameplayWhite", .check = NeedsUI},
   {.id = "diva_ui_menu", .setting = "MenuWhite", .check = NeedsUI},
   {.id = "diva_ui_up", .setting = "UIFadeUp", .check = NeedsUI},
   {.id = "diva_ui_down", .setting = "UIFadeDown", .check = NeedsUI},
   {.id = "diva_limit", .setting = "FrameLimit", .check = NeedsLimit},
   {.id = "diva_menu", .setting = "LimitMenus", .check = NeedsLimit},
   {.id = "diva_ao", .setting = "XeGTAOQuality", .check = NeedsAO},
   {.id = "diva_power", .setting = "XeGTAOFinalPower", .check = NeedsAO}};
} // namespace

void Luma::Game::Init()
{
   SetInfo({.version = "2.0.0", .description = "Project DIVA Mega Mix+ HDR. Select MLAA in the game for SMAA or DLAA."});
   Diva::RegisterSettings();
   Settings::Compatibility::Register(RULES);
   SetOptions({
      .cbuffers = {.settings_slot = 13, .data_slot = 12, .update_luma_instance_data = Instance},
      .smaa = true,
      .xegtao = true,
      .samplers = {.upgrade = true},
      .swapchain = {.mode = Display::Swapchain::Mode::Mirror, .hdr_output = Display::Swapchain::OutputMode::ScRgb},
      .composition = {.post_process_space = 1, .early_display_encoding = false, .vanilla_encoding = 0, .gamma_correction = 0, .ui_draw_type = 2},
      .device_data = GameDeviceDataType::Of<GameDeviceData>(),
      .supported_apis = {Api::D3D11},
   });
   using Resources::Upgrade::SizeFilters;
   Resources::Upgrade::SetRules({.formats = {DXGI_FORMAT_R8G8B8A8_UNORM}, .size_filters = SizeFilters::CustomAspectRatio | SizeFilters::SwapchainAspectRatio, .aspect_ratio_pixel_threshold = 32});
   for (auto name : BLOOM_TEXTURES)
      Resources::Database::RegisterRuntimeTexture(name);
   for (auto name : {"diva_edges", "diva_shadow_x", "diva_shadow_y", "diva_reflection_x", "diva_reflection_y", "diva_scene", "diva_ao", "diva_shaded", "diva_lut", "diva_dlaa", "diva_prev_a", "diva_prev_b"})
      Resources::Database::RegisterRuntimeTexture(name);
   SetEvents(Events{.on_init_device = OnInitDevice, .on_destroy_device = [](DeviceData&) { RestoreLimit(); }, .on_present = OnPresent});
   SetEvents(D3D11::Events{
      .on_resource_destroyed = DestroyResource,
      .on_map = MapScene,
      .on_unmap = UnmapScene,
      .on_update_subresource = UpdateScene,
      .on_shader_draw = {
         {BLUR, Blur},
         {BLOOM, Bloom},
         {SKIN_BLUR, SkinBlur},
         {SKIN, CaptureScene},
         {POST, Post},
         {EXPOSURE, Exposure},
         {TONEMAPS, Tonemap},
         {RESOLVE, Resolve},
         {FINAL, Final},
         {HUD, Hud},
         {COPY, Output},
      },
   });
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID reserved) { return Luma::DllMain(module, reason, reserved); }
