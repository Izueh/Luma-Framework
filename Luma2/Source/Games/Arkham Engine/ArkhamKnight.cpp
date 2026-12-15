#ifdef _WIN64
#include "Luma.hpp"
#include "Display/Display.hpp"
#include "Engine/UE3/Resolution.hpp"
#include "ArkhamAdapter.hpp"
#include "Effects/FrameGeneration/FrameGenerationModule.hpp"
#include <array>
#include <cstring>
#include <optional>
#include <string_view>
#include <utility>
#include <wrl/client.h>

struct Luma::Game::GameDeviceData
{
   Microsoft::WRL::ComPtr<ID3D11Resource> motion_vectors;
   Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> motion_srv;
   Microsoft::WRL::ComPtr<ID3D11Resource> eye_adaptation;
   Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> eye_adaptation_srv;
   bool evaluated = false;
   bool hooks = false;

   struct PendingDraw
   {
      Draw::D3D11::StateStack state{.mask = Draw::EXTENDED_GRAPHICS};
      D3D11::DrawCall draw;

      explicit PendingDraw(const D3D11::Call& call) : draw(*call.draw)
      {
         Draw::D3D11::Save(call.context, state);
      }
   };

   std::optional<PendingDraw> edges, weights;
};

namespace Luma::Game {
namespace {
using Microsoft::WRL::ComPtr;
namespace Db = Resources::Database;
namespace FG = Effects::FG;
namespace SR = Effects::SR;

const Arkham::Adapter* adapter = nullptr;
constexpr uint64_t MOTION_SHADER = "UE3_UnjitterMVs"_h;
constexpr uint64_t EXPOSURE_SHADER = "BAK_SRExposure"_h;
constexpr std::string_view MOTION_TEXTURE_NAME = "arkham_motion_pixels";
constexpr std::string_view EXPOSURE_TEXTURE_NAME = "arkham_exposure_multiplier";
constexpr uint64_t MOTION_TEXTURE = "arkham_motion_pixels"_h;
constexpr uint64_t EXPOSURE_TEXTURE = "arkham_exposure_multiplier"_h;
constexpr UINT COMPUTE_TEXTURE = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
constexpr Settings::Id<bool> USE_ENGINE_EXPOSURE = {"Arkham.UseEngineExposure"};
constexpr Settings::Id<bool> LENS_EFFECTS = {"Arkham.LensFlareAndDirt"};
constinit const std::array GAME_SETTINGS = {
   Settings::Setting{.key = LENS_EFFECTS.key, .label = "Lens Flare and Dirt", .category = "Post Processing", .default_value = true},
   Settings::Setting{
      .key = USE_ENGINE_EXPOSURE.key,
      .label = "Use Game Exposure",
      .tooltip = "Use Knight's eye adaptation for temporal anti-aliasing when available.",
      .category = "Upscaling",
      .default_value = true,
   },
};

// These are sampled by Luma from the game draw scope, where the context's calls bypass its own hooks.
ComPtr<ID3D11Resource> BoundComputeOutput(ID3D11DeviceContext* context)
{
   ComPtr<ID3D11UnorderedAccessView> view;
   context->CSGetUnorderedAccessViews(0, 1, &view);
   ComPtr<ID3D11Resource> resource;
   if (view)
      view->GetResource(&resource);
   return resource;
}

bool Covers(ID3D11Resource* resource, uint2 size, DXGI_FORMAT required_format = DXGI_FORMAT_UNKNOWN)
{
   ComPtr<ID3D11Texture2D> texture;
   if (!resource || FAILED(resource->QueryInterface(IID_PPV_ARGS(&texture))))
      return false;
   D3D11_TEXTURE2D_DESC desc = {};
   texture->GetDesc(&desc);
   return desc.Width >= size.x && desc.Height >= size.y && desc.SampleDesc.Count == 1 &&
      (required_format == DXGI_FORMAT_UNKNOWN || desc.Format == required_format);
}

void DispatchTexture(const D3D11::Call& call, uint64_t shader, ID3D11ShaderResourceView* input, ID3D11UnorderedAccessView* output,
   uint2 groups, const Db::CustomData& constants = {})
{
   Draw::D3D11::StateStack state{.mask = Draw::COMPUTE};
   Draw::D3D11::Save(call.context, state);
   Db::BindShader(call.context, shader, constants);
   call.context->CSSetShaderResources(0, 1, &input);
   call.context->CSSetUnorderedAccessViews(0, 1, &output, nullptr);
   call.context->Dispatch(groups.x, groups.y, 1);
   Draw::D3D11::Restore(call.context, state);
}

void CacheInputView(ID3D11Device* device, ID3D11Resource* source, ComPtr<ID3D11Resource>& cached_resource,
   ComPtr<ID3D11ShaderResourceView>& cached_view)
{
   if (source == cached_resource.Get())
      return;
   cached_view.Reset();
   cached_resource.Reset();
   if (source && SUCCEEDED(device->CreateShaderResourceView(source, nullptr, &cached_view)))
      cached_resource = source;
}

void UpdateConstants(CB::LumaInstanceData& data, const GameDeviceData*, const Resolutions&)
{
   const Arkham::FrameView view = adapter->frame_view();
   data.GameData.PostRenderScale = {view.post_scale.x, view.post_scale.y, 0.f, 0.f};
   data.GameData.DisableLensEffects = !Settings::Get(LENS_EFFECTS);
   static_assert(sizeof(data.GameData.ReprojectionMatrix) == sizeof(view.reprojection));
   static_assert(sizeof(data.GameData.CameraVelocityViewRect) == sizeof(view.rect));
   std::memcpy(data.GameData.ReprojectionMatrix, view.reprojection.data(), sizeof(view.reprojection));
   std::memcpy(&data.GameData.CameraVelocityViewRect, &view.rect, sizeof(view.rect));
}

DrawResult OnCameraVelocity(const D3D11::Call& call)
{
   if (!call.dispatch || !call.device_data || !call.variant_stages.Has(ShaderStage::Compute))
      return DrawResult::None;
   if (!adapter->player_velocity() || (!SR::IsActive() && !FG::ShouldGenerate()))
   {
      Shaders::Variants::UseOriginal(call.context, ShaderStage::Compute);
      return DrawResult::None;
   }
   GameDeviceData& state = *call.device_data->game;
   const auto view = adapter->frame_view();
   const uint2 render = {uint32_t(view.rect.x + 0.5f), uint32_t(view.rect.y + 0.5f)};
   call.device_data->SetRenderResolution(render, &view.camera, false);
   const auto velocity = BoundComputeOutput(call.context);
   if (!Covers(velocity.Get(), render, DXGI_FORMAT_R16G16_FLOAT))
      return DrawResult::None;
   CacheInputView(call.device, velocity.Get(), state.motion_vectors, state.motion_srv);
   if (state.motion_srv)
      Db::TagResource(call.context, Db::Scene::MOTION_VECTORS, velocity.Get());
   return DrawResult::None;
}

DrawResult OnEyeAdaptation(const D3D11::Call& call)
{
   if (call.dispatch && call.device_data && SR::IsActive())
   {
      const auto exposure = BoundComputeOutput(call.context);
      GameDeviceData& state = *call.device_data->game;
      // The dispatch runs normally and populates the divisor before the next frame reads it.
      CacheInputView(call.device, exposure.Get(), state.eye_adaptation, state.eye_adaptation_srv);
   }
   return DrawResult::None;
}

// Defer just the two immediate fullscreen draws. If a late input is missing or the
// provider refuses evaluation, replay them before letting the native neighborhood pass run.
void ReplaySmaa(const D3D11::Call& call, GameDeviceData& state)
{
   Draw::D3D11::StateStack graphics{.mask = Draw::EXTENDED_GRAPHICS};
   Draw::D3D11::StateStack compute{.mask = Draw::COMPUTE};
   Draw::D3D11::Save(call.context, graphics);
   Draw::D3D11::Save(call.context, compute);
   // The neighborhood dispatch reads the weights texture that the second draw writes.
   ID3D11ShaderResourceView* empty[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT] = {};
   call.context->CSSetShaderResources(0, UINT(std::size(empty)), empty);
   for (auto* pass : {&state.edges, &state.weights})
   {
      if (!*pass)
         continue;
      Draw::D3D11::Restore(call.context, (*pass)->state);
      Draw::RunOriginal({.device = call.device, .context = call.context, .device_data = call.device_data, .draw = &(*pass)->draw});
      pass->reset();
   }
   Draw::D3D11::Restore(call.context, graphics);
   Draw::D3D11::Restore(call.context, compute);
}

DrawResult OnSmaaEdges(const D3D11::Call& call)
{
   const bool need_sr = SR::IsActive();
   const bool need_fg = FG::ShouldGenerate();
   if (!call.draw || call.draw->arguments || !call.device_data || !Settings::IsEnabled() || (!need_sr && !need_fg) ||
      call.context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE || !Db::HasShader(call.device, MOTION_SHADER))
      return DrawResult::None;
   auto& state = *call.device_data->game;
   if (state.evaluated || state.edges || !state.hooks || !state.motion_srv || !adapter->frame_view().has_view ||
      !Db::FindResource(call.device, Db::Scene::MOTION_VECTORS).tagged)
      return DrawResult::None;
   auto* depth = Db::TagBoundSRV(call.context, ShaderStage::Pixel, 1, Db::Scene::DEPTH, Db::Tag::Copy);
   if (!Covers(depth, call.device_data->GetResolutions().render))
      return DrawResult::None;
   if (!need_sr)
      return DrawResult::None;
   state.edges.emplace(call);
   return DrawResult::Skip;
}

DrawResult OnSmaaWeights(const D3D11::Call& call)
{
   if (!call.draw || !call.device_data || call.context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE)
      return DrawResult::None;
   auto& state = *call.device_data->game;
   if (!state.edges)
      return DrawResult::None;
   if (call.draw->arguments || state.weights)
   {
      ReplaySmaa(call, state);
      return DrawResult::None;
   }
   state.weights.emplace(call);
   return DrawResult::Skip;
}

bool ConvertMotionVectors(const D3D11::Call& call, GameDeviceData& state, uint2 size, Math::float2 jitter_delta)
{
   const auto converted = Db::GetTexture(call.device, MOTION_TEXTURE, size.x, size.y, DXGI_FORMAT_R16G16_FLOAT, COMPUTE_TEXTURE);
   if (!converted || !converted->uav || !state.motion_srv || !Db::HasShader(call.device, MOTION_SHADER))
      return false;
   DispatchTexture(call, MOTION_SHADER, state.motion_srv.Get(), converted->uav.Get(),
      {(size.x + 7) / 8, (size.y + 7) / 8},
      {.custom_data_1 = size.x, .custom_data_2 = size.y, .custom_data_3 = jitter_delta.x, .custom_data_4 = jitter_delta.y});
   Db::TagResource(call.context, Db::Scene::MOTION_VECTORS, converted->resource.Get());
   return true;
}

bool Evaluate(const D3D11::Call& call, GameDeviceData& state)
{
   const auto view = adapter->frame_view();
   const auto output_size = call.device_data->GetResolutions().output;
   const uint2 size = {uint32_t(view.rect.x + 0.5f), uint32_t(view.rect.y + 0.5f)};
   const auto motion = Db::FindResource(call.device, Db::Scene::MOTION_VECTORS);
   const auto depth = Db::FindResource(call.device, Db::Scene::DEPTH);
   const auto output = BoundComputeOutput(call.context);
   if (!view.has_view || !state.motion_srv || !motion.tagged || !depth.tagged || !Covers(depth.resource, size) || !Covers(output.Get(), output_size))
      return false;
   ID3D11Resource* color = Db::TagBoundSRV(call.context, ShaderStage::Compute, 0, Db::Sr::COLOR);
   if (!Covers(color, size) || color == output.Get())
      return false;

   if (!ConvertMotionVectors(call, state, size,
          {view.previous_jitter_pixels.x - view.camera.jitter_pixels.x, view.previous_jitter_pixels.y - view.camera.jitter_pixels.y}))
      return false;

   ID3D11Resource* exposure = nullptr;
   if (Settings::Get(USE_ENGINE_EXPOSURE) && state.eye_adaptation_srv && Db::HasShader(call.device, EXPOSURE_SHADER))
   {
      const auto converted_exposure = Db::GetTexture(call.device, EXPOSURE_TEXTURE, 1, 1, DXGI_FORMAT_R32_FLOAT, COMPUTE_TEXTURE);
      if (converted_exposure && converted_exposure->uav)
      {
         DispatchTexture(call, EXPOSURE_SHADER, state.eye_adaptation_srv.Get(), converted_exposure->uav.Get(), {1, 1});
         exposure = converted_exposure->resource.Get();
      }
   }
   if (exposure)
      Db::TagResource(call.context, Db::Sr::EXPOSURE, exposure);
   Db::TagResource(call.context, Db::Sr::OUTPUT, output.Get());

   call.device_data->SetRenderResolution(size, &view.camera, false);
   if (!SR::Draw(call.context, {.auto_exposure = exposure == nullptr}))
      return false;
   call.device_data->MarkPass(PassMarker::Taa);
   if (output_size != size)
      adapter->on_upscaled();
   return true;
}

DrawResult OnSmaaNeighborhood(const D3D11::Call& call)
{
   if (!call.dispatch || !call.device_data || call.context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE)
      return DrawResult::None;
   auto& state = *call.device_data->game;
   if (!state.edges)
   {
      if (!SR::IsActive() && FG::ShouldGenerate() && state.motion_srv)
      {
         const auto view = adapter->frame_view();
         if (view.has_view)
         {
            const uint2 size = {uint32_t(view.rect.x + 0.5f), uint32_t(view.rect.y + 0.5f)};
            ConvertMotionVectors(call, state, size, {});
         }
      }
      return DrawResult::None;
   }
   if (!state.weights || !Evaluate(call, state))
   {
      ReplaySmaa(call, state);
      return DrawResult::None;
   }
   state.evaluated = true;
   state.edges.reset();
   state.weights.reset();
   return DrawResult::Replaced;
}

DrawResult OnTonemap(const D3D11::Call& call)
{
   if (!call.dispatch || !call.device_data || call.context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE || !FG::ShouldGenerate())
      return DrawResult::None;
   const auto output = BoundComputeOutput(call.context);
   const uint2 output_size = call.device_data->GetResolutions().output;
   if (!output || !Covers(output.Get(), output_size))
      return DrawResult::None;
   Draw::RunOriginal(call);
   Db::TagResource(call.context, Db::Fg::HUDLESS, output.Get(), Db::Tag::Copy);
   return DrawResult::Replaced;
}

} // namespace

void Arkham::OnInitDevice(DeviceData& device)
{
   device.game->hooks = adapter->install_hooks();
   if (!device.game->hooks)
      Log::Warning("Arkham Engine: engine hooks unavailable, retaining native SMAA");
}

void Arkham::OnPresent(DeviceData& device, IDXGISwapChain*)
{
   auto& state = *device.game;
   const bool evaluated = std::exchange(state.evaluated, false) && SR::IsActive() && Settings::IsEnabled();
   state.edges.reset();
   state.weights.reset();
   const auto render = adapter->advance_frame(device.GetResolutions().output, evaluated,
      Engine::UE3::GetTargetScreenPercentage());
   device.SetRenderResolution(render, nullptr, false);
}

void Arkham::OnInitSwapchain(DeviceData& device, IDXGISwapChain*, bool)
{
   auto& state = *device.game;
   state.evaluated = false;
   state.motion_srv.Reset();
   state.motion_vectors.Reset();
   state.eye_adaptation_srv.Reset();
   state.eye_adaptation.Reset();
   Display::DisplayMode::SetGameHdr(false);
   OnPresent(device, nullptr);
}

D3D11::Events Arkham::Configure(const Adapter& selected, Options& options)
{
   adapter = &selected;
   Settings::Register(GAME_SETTINGS);
   Db::RegisterRuntimeTexture(MOTION_TEXTURE_NAME);
   Db::RegisterRuntimeTexture(EXPOSURE_TEXTURE_NAME, Db::Invalidation::SwapchainResize);
   Shaders::Database::SetDebugName("Camera velocity", adapter->camera);
   Shaders::Database::SetDebugName("Eye adaptation", adapter->exposure);
   Shaders::Database::SetDebugName("SMAA edge detection", adapter->edges);
   Shaders::Database::SetDebugName("SMAA blending weights", adapter->weights);
   Shaders::Database::SetDebugName("SMAA neighborhood blending", adapter->neighborhood);
   Shaders::Database::SetDebugName("Tonemap", adapter->tonemap);

   options.cbuffers.update_luma_instance_data = &UpdateConstants;
   options.patching.patch_sync = adapter->patch_bytecode;
   options.fg.enable = true;
   options.device_data = GameDeviceDataType::Of<GameDeviceData>();
   return {.on_shader_draw = {
              {adapter->camera, &OnCameraVelocity},
              {adapter->exposure, &OnEyeAdaptation},
              {adapter->edges, &OnSmaaEdges},
              {adapter->weights, &OnSmaaWeights},
              {adapter->neighborhood, &OnSmaaNeighborhood},
              {adapter->tonemap, &OnTonemap},
           }};
}
} // namespace Luma::Game
#endif
