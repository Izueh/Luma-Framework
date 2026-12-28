#include "Handlers/D3D11/D3D11Handlers.hpp"

#include <format>
#include <optional>
#include <type_traits>
#include <utility>

#include "Effects/Bloom/D3D11/D3D11Bloom.hpp"
#include "Effects/XeGTAO/D3D11/D3D11XeGTAO.hpp"
#include "Effects/SMAA/D3D11/D3D11Smaa.hpp"
#include "Settings/SettingsRegistry.hpp"
#include "Draw/D3D11/D3D11Draw.hpp"
#include "Draw/DrawModule.hpp"
#include "Display/D3D11/D3D12Interop.hpp"
#include "Effects/FrameGeneration/D3D11/D3D11FrameGenerationModule.hpp"
#include "Effects/FrameGeneration/FrameGenerationModule.hpp"
#include "Effects/SuperResolution/D3D11/D3D11SuperResolution.hpp"
#include "Effects/SuperResolution/SuperResolutionModule.hpp"
#include "Game/D3D11/D3D11DrawEvents.hpp"
#include "Game/GameRegistry.hpp"
#include "Handlers/Handlers.hpp"
#include "Hooks/HookScope.hpp"
#include "Hooks/ObjectLifetime.hpp"
#include "Profile/D3D11GpuTime.hpp"
#include "Resources/D3D11/D3D11CBufferReadback.hpp"
#include "Resources/D3D11/D3D11LumaCBuffers.hpp"
#include "Resources/D3D11/D3D11Mirrors.hpp"
#include "Resources/D3D11/D3D11Samplers.hpp"
#include "Resources/ResourceMirrors.hpp"
#include "Resources/ResourcePool.hpp"
#include "Resources/SamplerMirrors.hpp"
#include "Resources/D3D11/D3D11ResourceAllocator.hpp"
#include "Resources/D3D11/D3D11ResourceDatabase.hpp"
#include "Resources/D3D11/D3D11ResourcePool.hpp"
#include "Resources/LumaCBuffers.hpp"
#include "Shaders/D3D11/D3D11Database.hpp"
#include "Shaders/D3D11/D3D11Variants.hpp"
#include "Shaders/ShadersModule.hpp"
#if DEVELOPMENT
#include "Trace/DebugDraw.hpp"
#include "Trace/FrameCapture.hpp"
#include "Trace/D3D11/D3D11Capture.hpp"
#include "Trace/D3D11/D3D11Readback.hpp"
#include "Trace/ResourceReadback.hpp"
#include "Trace/CbufferTracker.hpp"
#endif
#include "UI/Overlay.hpp"
#include "Utils/Hash.hpp"
#include "Log/Log.hpp"
#include "Validation/D3D11/D3D11Validation.hpp"

namespace Luma {
namespace Handlers {
namespace {

const Game::D3D11::Events& GameEvents()
{
   return Game::Registry::GetD3D11Events();
}

const Game::D3D11::Events& EngineEvents()
{
   return Game::Registry::GetEngineD3D11Events();
}

bool IsRestoringGameBuffers()
{
   return Resources::LumaCBuffers::GetOptions().restore_after_draw;
}

// The mirror owns no reference back to the original (the original owns the mirror).
// Keep the reference D3D11 would have taken on the game's view until the slot is rebound or cleared.
struct ReadbackViews
{
   template <typename View, size_t N>
   struct Slots
   {
      std::array<Microsoft::WRL::ComPtr<View>, N> originals;

      void Record(UINT start, UINT count, View** views)
      {
         if (start >= N || count > N - start)
            return;
         for (UINT i = 0; i < count; ++i)
            originals[start + i] = views ? Resources::Mirrors::D3D11::FindOriginalView(views[i]) : nullptr;
      }

      void Read(UINT start, UINT count, View** views) const;
   };

   Slots<ID3D11ShaderResourceView, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT> resources[6];
   Slots<ID3D11UnorderedAccessView, D3D11_1_UAV_SLOT_COUNT> compute, pixel;
   Slots<ID3D11RenderTargetView, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> targets;
   Slots<ID3D11DepthStencilView, 1> depth;

   void RecordTargets(UINT count, ID3D11RenderTargetView** views, ID3D11DepthStencilView* dsv)
   {
      targets.Record(0, count, views);
      targets.Record(count, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT - count, nullptr);
      depth.Record(0, 1, &dsv);
   }
};

ReadbackViews* GetReadbackViews(ID3D11DeviceContext* context)
{
   return Hooks::Lifetime::GetOrCreateStateCached<ReadbackViews>(context);
}

// A Get call transfers one reference per non-null output to the caller.
template <typename T>
T* ReturnOriginal(T* bound, T* game)
{
   if (!bound || !game || game == bound)
      return bound;
   game->AddRef();
   bound->Release();
   return game;
}

template <typename View, size_t N>
void ReadbackViews::Slots<View, N>::Read(UINT start, UINT count, View** views) const
{
   if (!views || start >= N || count > N - start)
      return;
   for (UINT i = 0; i < count; ++i)
   {
      // The runtime can implicitly unbind conflicting views. Only translate the actual mirror.
      View* game = originals[start + i].Get();
      if (game && Resources::Mirrors::D3D11::FindOriginalView(views[i]) == game)
         views[i] = ReturnOriginal(views[i], game);
   }
}

void ForgetContextState(ID3D11DeviceContext* context)
{
   const auto groups = Draw::GetRecorded();
   if (groups.pipeline_state_readback)
   {
      if (auto* state = Hooks::Lifetime::GetState<ReadbackViews>(context))
         *state = {};
   }
   if (Shaders::IsNeeded())
      Shaders::Variants::D3D11::ForgetBoundShaders(context);
   if (groups.Any())
      Draw::D3D11::ForgetBoundState(context);
   if (IsRestoringGameBuffers())
      Resources::LumaCBuffers::D3D11::ForgetGameBuffers(context);
   if (Resources::Mirrors::IsNeeded())
      Resources::Mirrors::D3D11::ForgetContextState(context);
   if (Resources::Samplers::IsNeeded())
      Resources::Samplers::D3D11::ForgetContextState(context);
}

// With the game's buffers restored after draws, after Luma's cbuffers were bound on `stages`
// (by the fulfil step for a call the API is about to run, or by a callback's Resources::Database::BindShader): Luma issues the call itself unless a
// callback ran or skipped it, and binds the game's buffers back at its slots. Whether the call was handled.
bool RestoreGameBuffers(const Game::D3D11::Call& call, Shaders::StageSet stages, bool handled)
{
   if (!stages.Any() || !IsRestoringGameBuffers())
      return handled;
   if (!handled)
      Draw::RunOriginal(call);
   Resources::LumaCBuffers::D3D11::RestoreGameBuffers(call.context, stages);
   return true;
}

// Before the events: a patch's resources, so a callback sees the call as it will run (a patch missing one already gave way to the game's shader). The stages where something was bound.
Shaders::StageSet FulfilBeforeEvents(ID3D11DeviceContext* context, Shaders::StageSet stages)
{
   if (!Shaders::IsNeeded() || !Settings::IsEnabled())
      return {};
   return Shaders::Variants::D3D11::BindPatchResources(context, stages);
}

// After the callbacks, which may have bound other shaders: the variants' requests are bound only for a call that runs as the game
// made it, and not when a callback bound Luma's cbuffers itself, nor again where a patch's were bound before the events. The
// stages where Luma's cbuffers are bound.
Shaders::StageSet FulfilAfterEvents(ID3D11DeviceContext* context, Shaders::StageSet stages, const Game::DrawEvents::D3D11::Result& events, bool skipped,
   Shaders::StageSet before)
{
   if (events.luma_stages.Any())
      return events.luma_stages | before;
   if (events.result != Game::DrawResult::None || skipped || !Shaders::IsNeeded())
      return before;
   return Shaders::Variants::D3D11::BindRequestedResources(context, stages - before) | before;
}

void OnTrackedMirrorResourceDestroyed(IUnknown* device, const IUnknown* resource)
{
   Hooks::Scope::Guard scope;
   OnResourceDestroyed(static_cast<ID3D11Device*>(device), static_cast<const ID3D11Resource*>(resource));
}

void OnTrackedMirrorViewDestroyed(IUnknown* device, const IUnknown* view)
{
   Hooks::Scope::Guard scope;
   OnViewDestroyed(static_cast<ID3D11Device*>(device), static_cast<const ID3D11View*>(view));
}

void TrackMirrorResourceDestruction(ID3D11Device* device, ID3D11Resource* original)
{
   if (ID3D11Resource* mirror = Resources::Mirrors::FindMirror(original))
      Hooks::Lifetime::Track(mirror, device, &OnTrackedMirrorResourceDestroyed);
}

void TrackMirrorViewDestruction(ID3D11Device* device, ID3D11View* original)
{
   if (ID3D11View* mirror = Resources::Mirrors::D3D11::FindMirrorView(original))
      Hooks::Lifetime::Track(mirror, device, &OnTrackedMirrorViewDestroyed);
}

template <typename Desc, typename Texture>
void UpgradeTexture(ID3D11Device* device, const Desc& desc, const D3D11_SUBRESOURCE_DATA* initial_data, Texture* texture)
{
   if (!Resources::Mirrors::IsNeeded())
      return;
   Resources::Mirrors::D3D11::UpgradeTexture(device, desc, initial_data, texture);
   TrackMirrorResourceDestruction(device, texture);
}
} // namespace

// ---- Device lifecycle ----

void PreCreateDevice(UINT& flags, const D3D_FEATURE_LEVEL*& feature_levels, UINT& feature_level_count)
{
   if (flags & D3D11_CREATE_DEVICE_SINGLETHREADED)
   {
      Log::Info("D3D11: stripping D3D11_CREATE_DEVICE_SINGLETHREADED (flags 0x{:X})", flags);
      flags &= ~D3D11_CREATE_DEVICE_SINGLETHREADED;
   }
   flags = Validation::D3D11::GetCreateFlags(flags);
   if (Effects::SR::IsNeeded())
      Effects::SR::D3D11::UpgradeFeatureLevels(feature_levels, feature_level_count);
}

void PostCreateDevice(ID3D11Device* device)
{
   HandlePostCreateDevice<Api::D3D11>(
      device, std::format("feature level 0x{:X}", uint32_t(device->GetFeatureLevel())),
      [&] { Validation::D3D11::WatchDeviceMessages(device); },
      [&] {
         if (Shaders::IsNeeded())
            Shaders::Variants::D3D11::CreateVariantStore(device);
         Resources::Allocator::D3D11::CreateDeviceObjects(device);
         Resources::Database::CreateDeviceObjects(device);
         if (Effects::SR::IsNeeded())
            Effects::SR::CreateDeviceObjects(device);
         if (Effects::FG::IsNeeded())
            Effects::FG::CreateDeviceObjects(device);
      });
}

void OnDeviceDestroyed(ID3D11Device* device)
{
   HandleOnDeviceDestroyed<Api::D3D11>(
      device,
      [&] {
#if DEVELOPMENT
         Trace::DebugDraw::ReleaseD3D11(device);
#endif
         Profile::GpuTime::D3D11::ReleaseDeviceObjects(device);
         Effects::SMAA::D3D11::ReleaseDeviceObjects(device);
         Effects::Bloom::D3D11::ReleaseDeviceObjects(device);
         Effects::XeGTAO::D3D11::ReleaseDeviceObjects(device);
         Effects::SR::ReleaseDeviceObjects(device);
         Effects::FG::ReleaseDeviceObjects(device);
         Display::D3D11::D3D12Interop::Release(device);
         if (Shaders::IsNeeded())
            Shaders::Variants::D3D11::ReleaseVariants(device);
         Resources::Mirrors::ReleaseDeviceObjects(device);
         Resources::CBufferReadback::D3D11::ReleaseDeviceObjects(device);
         Resources::Pool::D3D11::ReleaseDeviceObjects(device);
         Resources::Database::ReleaseDeviceObjects(device);
         Resources::Allocator::D3D11::ReleaseDeviceObjects(device);
      },
      [&] { Validation::D3D11::StopWatchingDevice(device); });
}

// ---- Resources and GetDesc ----

void PreCreateBuffer(ID3D11Device* device, D3D11_BUFFER_DESC& desc, const D3D11_SUBRESOURCE_DATA*& initial_data)
{
   Game::Registry::CallBoth(EngineEvents().on_create_buffer, GameEvents().on_create_buffer, device, desc, initial_data);
}

void PostCreateBuffer(ID3D11Device* device, const D3D11_BUFFER_DESC& desc, const D3D11_SUBRESOURCE_DATA* initial_data, ID3D11Buffer* buffer)
{
   Game::Registry::CallBoth(EngineEvents().on_init_buffer, GameEvents().on_init_buffer, device, desc, initial_data, buffer);
}

void PreCreateTexture1D(ID3D11Device* device, D3D11_TEXTURE1D_DESC& desc, const D3D11_SUBRESOURCE_DATA*& initial_data)
{
   if (Resources::Mirrors::IsNeeded())
      Resources::Mirrors::D3D11::PrepareTexture(device, desc, initial_data);
}

void PostCreateTexture1D(ID3D11Device* device, const D3D11_TEXTURE1D_DESC& desc, const D3D11_SUBRESOURCE_DATA* initial_data, ID3D11Texture1D* texture)
{
   UpgradeTexture(device, desc, initial_data, texture);
}

// The game's event first: Luma upgrades the desc the game settled on
void PreCreateTexture2D(ID3D11Device* device, D3D11_TEXTURE2D_DESC1& desc, const D3D11_SUBRESOURCE_DATA*& initial_data)
{
   Game::Registry::CallBoth(EngineEvents().on_create_texture_2d, GameEvents().on_create_texture_2d, device, desc, initial_data);
   if (Resources::Mirrors::IsNeeded())
      Resources::Mirrors::D3D11::PrepareTexture(device, desc, initial_data);
}

void PostCreateTexture2D(ID3D11Device* device, const D3D11_TEXTURE2D_DESC1& desc, const D3D11_SUBRESOURCE_DATA* initial_data, ID3D11Texture2D* texture)
{
   UpgradeTexture(device, desc, initial_data, texture);
   ID3D11Texture2D* effective = texture;
   // The game's event sees the desc it asked for (the initial data converted is Luma's)
   D3D11_TEXTURE2D_DESC1 game_desc = desc;
   if (Resources::Mirrors::IsNeeded())
   {
      effective = static_cast<ID3D11Texture2D*>(Resources::Mirrors::GetEffectiveResource(texture));
      Resources::Mirrors::D3D11::WriteGameDesc(texture, game_desc);
   }
   Game::Registry::CallBoth(EngineEvents().on_init_texture_2d, GameEvents().on_init_texture_2d, device, game_desc, initial_data, effective);
}

void PreCreateTexture3D(ID3D11Device* device, D3D11_TEXTURE3D_DESC1& desc, const D3D11_SUBRESOURCE_DATA*& initial_data)
{
   if (Resources::Mirrors::IsNeeded())
      Resources::Mirrors::D3D11::PrepareTexture(device, desc, initial_data);
}

void PostCreateTexture3D(ID3D11Device* device, const D3D11_TEXTURE3D_DESC1& desc, const D3D11_SUBRESOURCE_DATA* initial_data, ID3D11Texture3D* texture)
{
   UpgradeTexture(device, desc, initial_data, texture);
}

void PostOpenSharedResource(ID3D11Device*, ID3D11Resource*) {}

void PostGetDesc(ID3D11Resource* texture, D3D11_TEXTURE1D_DESC& desc)
{
   Resources::Mirrors::SpoofDesc(texture, desc);
}

void PostGetDesc(ID3D11Resource* texture, D3D11_TEXTURE2D_DESC& desc)
{
   Resources::Mirrors::SpoofDesc(texture, desc);
}

void PostGetDesc(ID3D11Resource* texture, D3D11_TEXTURE2D_DESC1& desc)
{
   Resources::Mirrors::SpoofDesc(texture, desc);
}

void PostGetDesc(ID3D11Resource* texture, D3D11_TEXTURE3D_DESC& desc)
{
   Resources::Mirrors::SpoofDesc(texture, desc);
}

void PostGetDesc(ID3D11Resource* texture, D3D11_TEXTURE3D_DESC1& desc)
{
   Resources::Mirrors::SpoofDesc(texture, desc);
}

void OnResourceDestroyed(ID3D11Device* device, const ID3D11Resource* resource)
{
   Game::Registry::CallBoth(EngineEvents().on_resource_destroyed, GameEvents().on_resource_destroyed, device, resource);
}

// ---- Views and state objects ----

void PreCreateShaderResourceView(ID3D11Device*, ID3D11Resource* resource, std::optional<D3D11_SHADER_RESOURCE_VIEW_DESC1>& desc)
{
   Resources::Mirrors::D3D11::PrepareView(resource, desc);
}

void PostCreateShaderResourceView(ID3D11Device* device, ID3D11Resource* resource, const D3D11_SHADER_RESOURCE_VIEW_DESC1* desc, ID3D11ShaderResourceView* view)
{
   ID3D11Resource* effective_resource = resource;
   ID3D11ShaderResourceView* effective_view = view;
   D3D11_SHADER_RESOURCE_VIEW_DESC1 game_desc;
   const D3D11_SHADER_RESOURCE_VIEW_DESC1* event_desc = desc;
   if (Resources::Mirrors::IsNeeded())
   {
      event_desc = Resources::Mirrors::D3D11::UpgradeView(device, resource, desc, view, game_desc);
      TrackMirrorViewDestruction(device, view);
      effective_resource = Resources::Mirrors::GetEffectiveResource(resource);
      effective_view = Resources::Mirrors::D3D11::GetEffectiveView(view);
   }
   else
   {
      Resources::Mirrors::D3D11::TrackView(resource, view);
   }
   Game::Registry::CallBoth(EngineEvents().on_init_shader_resource_view, GameEvents().on_init_shader_resource_view, device, effective_resource, event_desc, effective_view);
}

void PreCreateRenderTargetView(ID3D11Device*, ID3D11Resource* resource, std::optional<D3D11_RENDER_TARGET_VIEW_DESC1>& desc)
{
   Resources::Mirrors::D3D11::PrepareView(resource, desc);
}

void PostCreateRenderTargetView(ID3D11Device* device, ID3D11Resource* resource, const D3D11_RENDER_TARGET_VIEW_DESC1* desc, ID3D11RenderTargetView* view)
{
   ID3D11Resource* effective_resource = resource;
   ID3D11RenderTargetView* effective_view = view;
   D3D11_RENDER_TARGET_VIEW_DESC1 game_desc;
   const D3D11_RENDER_TARGET_VIEW_DESC1* event_desc = desc;
   if (Resources::Mirrors::IsNeeded())
   {
      event_desc = Resources::Mirrors::D3D11::UpgradeView(device, resource, desc, view, game_desc);
      TrackMirrorViewDestruction(device, view);
      effective_resource = Resources::Mirrors::GetEffectiveResource(resource);
      effective_view = Resources::Mirrors::D3D11::GetEffectiveView(view);
   }
   else
   {
      Resources::Mirrors::D3D11::TrackView(resource, view);
   }
   Game::Registry::CallBoth(EngineEvents().on_init_render_target_view, GameEvents().on_init_render_target_view, device, effective_resource, event_desc, effective_view);
}

void PreCreateUnorderedAccessView(ID3D11Device*, ID3D11Resource* resource, std::optional<D3D11_UNORDERED_ACCESS_VIEW_DESC1>& desc)
{
   Resources::Mirrors::D3D11::PrepareView(resource, desc);
}

void PostCreateUnorderedAccessView(ID3D11Device* device, ID3D11Resource* resource, const D3D11_UNORDERED_ACCESS_VIEW_DESC1* desc, ID3D11UnorderedAccessView* view)
{
   ID3D11Resource* effective_resource = resource;
   ID3D11UnorderedAccessView* effective_view = view;
   D3D11_UNORDERED_ACCESS_VIEW_DESC1 game_desc;
   const D3D11_UNORDERED_ACCESS_VIEW_DESC1* event_desc = desc;
   if (Resources::Mirrors::IsNeeded())
   {
      event_desc = Resources::Mirrors::D3D11::UpgradeView(device, resource, desc, view, game_desc);
      TrackMirrorViewDestruction(device, view);
      effective_resource = Resources::Mirrors::GetEffectiveResource(resource);
      effective_view = Resources::Mirrors::D3D11::GetEffectiveView(view);
   }
   else
   {
      Resources::Mirrors::D3D11::TrackView(resource, view);
   }
   Game::Registry::CallBoth(EngineEvents().on_init_unordered_access_view, GameEvents().on_init_unordered_access_view, device, effective_resource, event_desc, effective_view);
}

void PreCreateDepthStencilView(ID3D11Device*, ID3D11Resource* resource, std::optional<D3D11_DEPTH_STENCIL_VIEW_DESC>& desc)
{
   Resources::Mirrors::D3D11::PrepareView(resource, desc);
}

void PostCreateDepthStencilView(ID3D11Device* device, ID3D11Resource* resource, const D3D11_DEPTH_STENCIL_VIEW_DESC* desc, ID3D11DepthStencilView* view)
{
   ID3D11Resource* effective_resource = resource;
   ID3D11DepthStencilView* effective_view = view;
   D3D11_DEPTH_STENCIL_VIEW_DESC game_desc;
   const D3D11_DEPTH_STENCIL_VIEW_DESC* event_desc = desc;
   if (Resources::Mirrors::IsNeeded())
   {
      event_desc = Resources::Mirrors::D3D11::UpgradeView(device, resource, desc, view, game_desc);
      TrackMirrorViewDestruction(device, view);
      effective_resource = Resources::Mirrors::GetEffectiveResource(resource);
      effective_view = Resources::Mirrors::D3D11::GetEffectiveView(view);
   }
   else
   {
      Resources::Mirrors::D3D11::TrackView(resource, view);
   }
   Game::Registry::CallBoth(EngineEvents().on_init_depth_stencil_view, GameEvents().on_init_depth_stencil_view, device, effective_resource, event_desc, effective_view);
}

void OnViewDestroyed(ID3D11Device* device, const ID3D11View* view)
{
   Game::Registry::CallBoth(EngineEvents().on_view_destroyed, GameEvents().on_view_destroyed, device, view);
}

void PreCreateSamplerState(ID3D11Device* device, D3D11_SAMPLER_DESC& desc)
{
   Game::Registry::CallBoth(EngineEvents().on_create_sampler_state, GameEvents().on_create_sampler_state, device, desc);
}

void PostCreateSamplerState(ID3D11Device* device, const D3D11_SAMPLER_DESC& desc, ID3D11SamplerState* sampler)
{
   if (Resources::Samplers::IsNeeded())
      Resources::Samplers::D3D11::TrackSampler(device, desc, sampler);
}

void OnSamplerDestroyed(ID3D11Device*, const ID3D11SamplerState*) {}

void PreCreateBlendState(ID3D11Device* device, D3D11_BLEND_DESC1& desc)
{
   Game::Registry::CallBoth(EngineEvents().on_create_blend_state, GameEvents().on_create_blend_state, device, desc);
}

void PostCreateBlendState(ID3D11Device*, const D3D11_BLEND_DESC1&, ID3D11BlendState*) {}

// ---- Shaders and input layouts ----

// Nothing changes the game's bytecode, which is what Core hashes: shaders are changed through variants
void PreCreateShader(ID3D11Device* device, ShaderStage stage, const void* bytecode, SIZE_T length, bool stream_output, ID3D11ClassLinkage* linkage)
{
   if (Shaders::IsNeeded() && bytecode && !stream_output)
      Shaders::Variants::D3D11::CreateVariant(device, Shaders::Database::Track(Shaders::GetStore(device).get(), stage, {static_cast<const uint8_t*>(bytecode), length}), linkage);
}

void PostCreateShader(ID3D11Device* device, ShaderStage stage, const void* bytecode, SIZE_T length, bool stream_output, ID3D11DeviceChild* shader)
{
   const std::span<const uint8_t> code(static_cast<const uint8_t*>(bytecode), length);
   std::optional<uint32_t> hash;
   // The database first: the variant is found by the shader's hash
   if (Shaders::IsNeeded())
   {
      hash = Shaders::Database::D3D11::TrackShader(device, stage, code, shader);
      Shaders::Variants::D3D11::AttachVariant(device, shader, stream_output);
   }
   if (EngineEvents().on_create_shader || GameEvents().on_create_shader)
      Game::Registry::CallBoth(EngineEvents().on_create_shader, GameEvents().on_create_shader, device, stage, hash ? *hash : Utils::Hash::CRC32(code), code, shader);
}

void OnShaderDestroyed(ID3D11Device*, const ID3D11DeviceChild*) {}

void PostCreateInputLayout(ID3D11Device*, const D3D11_INPUT_ELEMENT_DESC*, UINT, const void*, SIZE_T, ID3D11InputLayout*) {}

void OnInputLayoutDestroyed(ID3D11Device*, const ID3D11InputLayout*) {}

// ---- Pipeline and state binds ----

ID3D11DeviceChild* PostGetShader(ID3D11DeviceContext* context, ShaderStage stage, ID3D11DeviceChild* shader)
{
   const auto* state = Shaders::Variants::D3D11::GetBoundShaders(context);
   return state ? ReturnOriginal(shader, state->originals[size_t(stage)].Get()) : shader;
}

void PostGetSamplers(ID3D11DeviceContext* context, ShaderStage stage, UINT start, UINT count, ID3D11SamplerState** samplers)
{
   Resources::Samplers::D3D11::ReadSamplers(context, stage, start, count, samplers);
}

void PostGetShaderResources(ID3D11DeviceContext* context, ShaderStage stage, UINT start, UINT count, ID3D11ShaderResourceView** views)
{
   if (auto* state = Hooks::Lifetime::GetState<ReadbackViews>(context))
      state->resources[size_t(stage)].Read(start, count, views);
}

void PostCSGetUnorderedAccessViews(ID3D11DeviceContext* context, UINT start, UINT count, ID3D11UnorderedAccessView** views)
{
   if (auto* state = Hooks::Lifetime::GetState<ReadbackViews>(context))
      state->compute.Read(start, count, views);
}

void PostOMGetRenderTargets(ID3D11DeviceContext* context, UINT count, ID3D11RenderTargetView** views, ID3D11DepthStencilView** depth)
{
   if (auto* state = Hooks::Lifetime::GetState<ReadbackViews>(context))
   {
      state->targets.Read(0, count, views);
      state->depth.Read(0, 1, depth);
   }
}

void PostOMGetRenderTargetsAndUnorderedAccessViews(ID3D11DeviceContext* context, UINT count, ID3D11RenderTargetView** views, ID3D11DepthStencilView** depth, UINT start, UINT uav_count, ID3D11UnorderedAccessView** uavs)
{
   PostOMGetRenderTargets(context, count, views, depth);
   if (auto* state = Hooks::Lifetime::GetState<ReadbackViews>(context))
      state->pixel.Read(start, uav_count, uavs);
}

bool PreSetShader(ID3D11DeviceContext* context, ShaderStage stage, ID3D11DeviceChild*& shader)
{
   if (Shaders::IsNeeded())
      Shaders::Variants::D3D11::SwapInVariant(context, stage, shader);
   return false;
}

bool PreSetShaderResources(ID3D11DeviceContext* context, ShaderStage stage, UINT start, UINT count, ID3D11ShaderResourceView** views)
{
   if (Resources::Mirrors::IsNeeded() && Resources::Mirrors::IsSwapping())
      Resources::Mirrors::D3D11::SwapViews(context, stage, start, views, count);
   return false;
}

bool PreSetShaderResourcesReadback(ID3D11DeviceContext* context, ShaderStage stage, UINT start, UINT count, ID3D11ShaderResourceView** views)
{
   if (PreSetShaderResources(context, stage, start, count, views))
      return true;
   if (auto* state = GetReadbackViews(context))
      state->resources[size_t(stage)].Record(start, count, views);
   return false;
}

bool PreSetConstantBuffers(ID3D11DeviceContext* context, ShaderStage stage, UINT start, UINT count, ID3D11Buffer** buffers, UINT* first_constant,
   UINT* num_constants)
{
   // Reported before Core records them
   Game::Registry::CallBoth(EngineEvents().on_bind_constant_buffers, GameEvents().on_bind_constant_buffers, context, stage, start, count, buffers, first_constant, num_constants);
   if (IsRestoringGameBuffers())
      Resources::LumaCBuffers::D3D11::RecordGameBuffers(context, stage, start, count, buffers, first_constant, num_constants);
   return false;
}

bool PreSetSamplers(ID3D11DeviceContext* context, ShaderStage stage, UINT start, UINT count, ID3D11SamplerState** samplers)
{
   if (Resources::Samplers::IsNeeded() && Resources::Samplers::IsSwapping())
      Resources::Samplers::D3D11::SwapSamplers(context, stage, start, count, samplers);
   return false;
}

bool PreSetSamplersReadback(ID3D11DeviceContext* context, ShaderStage stage, UINT start, UINT count, ID3D11SamplerState** samplers)
{
   if (Resources::Samplers::IsNeeded() && Resources::Samplers::IsSwapping())
      Resources::Samplers::D3D11::SwapSamplers(context, stage, start, count, samplers);
   else
      Resources::Samplers::D3D11::ForgetSamplers(context, stage, start, count);
   return false;
}

bool PreCSSetUnorderedAccessViews(ID3D11DeviceContext* context, UINT start, UINT count, ID3D11UnorderedAccessView** views, const UINT*)
{
   if (Resources::Mirrors::IsNeeded() && Resources::Mirrors::IsSwapping())
      Resources::Mirrors::D3D11::SwapViews(context, ShaderStage::Compute, start, views, count);
   return false;
}

bool PreCSSetUnorderedAccessViewsReadback(ID3D11DeviceContext* context, UINT start, UINT count, ID3D11UnorderedAccessView** views, const UINT* initial_counts)
{
   if (PreCSSetUnorderedAccessViews(context, start, count, views, initial_counts))
      return true;
   if (auto* state = GetReadbackViews(context))
      state->compute.Record(start, count, views);
   return false;
}

// Core swaps mirrors first so the game's event sees the effective views (matching draw-time OMGetRenderTargets)
bool PreOMSetRenderTargets(ID3D11DeviceContext* context, UINT count, ID3D11RenderTargetView** views, ID3D11DepthStencilView*& depth_stencil)
{
   if (Resources::Mirrors::IsNeeded() && Resources::Mirrors::IsSwapping())
      Resources::Mirrors::D3D11::SwapTargets(context, count, views, depth_stencil);
   return Game::Registry::CallBoth(EngineEvents().on_bind_render_targets, GameEvents().on_bind_render_targets, context, count, views, depth_stencil);
}

bool PreOMSetRenderTargetsReadback(ID3D11DeviceContext* context, UINT count, ID3D11RenderTargetView** views, ID3D11DepthStencilView*& depth_stencil)
{
   if (PreOMSetRenderTargets(context, count, views, depth_stencil))
      return true;
   if (auto* state = GetReadbackViews(context))
      state->RecordTargets(count, views, depth_stencil);
   return false;
}

bool PreOMSetRenderTargetsAndUnorderedAccessViews(ID3D11DeviceContext* context, UINT count, ID3D11RenderTargetView** views,
   ID3D11DepthStencilView*& depth_stencil, UINT uav_start, UINT uav_count, ID3D11UnorderedAccessView** uavs, const UINT* initial_counts)
{
   if (Resources::Mirrors::IsNeeded() && Resources::Mirrors::IsSwapping())
   {
      // D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL preserves both RTVs and the DSV.
      // By contrast, count == 0 with views == nullptr unbinds RTVs while still binding a supplied DSV (depth-only pass),
      // so depth_stencil must be swapped independently of whether `views` is null.
      if (count != D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL)
         Resources::Mirrors::D3D11::SwapTargets(context, count, views, depth_stencil);
      if (uavs && uav_count != D3D11_KEEP_UNORDERED_ACCESS_VIEWS)
         Resources::Mirrors::D3D11::SwapViews(context, ShaderStage::Pixel, uav_start, uavs, uav_count);
   }
   return Game::Registry::CallBoth(EngineEvents().on_bind_render_targets_and_unordered_access_views, GameEvents().on_bind_render_targets_and_unordered_access_views, context, count, views, depth_stencil, uav_start, uav_count, uavs,
      initial_counts);
}

bool PreOMSetRenderTargetsAndUnorderedAccessViewsReadback(ID3D11DeviceContext* context, UINT count, ID3D11RenderTargetView** views,
   ID3D11DepthStencilView*& depth_stencil, UINT uav_start, UINT uav_count, ID3D11UnorderedAccessView** uavs, const UINT* initial_counts)
{
   if (PreOMSetRenderTargetsAndUnorderedAccessViews(context, count, views, depth_stencil, uav_start, uav_count, uavs, initial_counts))
      return true;
   if (auto* state = GetReadbackViews(context))
   {
      if (count != D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL)
         state->RecordTargets(count, views, depth_stencil);
      if (uav_count != D3D11_KEEP_UNORDERED_ACCESS_VIEWS)
         state->pixel.Record(uav_start, uav_count, uavs);
   }
   return false;
}

void PostRSSetViewports(ID3D11DeviceContext* context, UINT count, const D3D11_VIEWPORT* viewports)
{
   if (Draw::GetRecorded().viewports)
      Draw::D3D11::RecordViewports(context, count, viewports);
   if (Resources::Mirrors::IsNeeded())
      Resources::Mirrors::BindViewports(context, count, viewports);
   Game::Registry::CallBoth(EngineEvents().on_bind_viewports, GameEvents().on_bind_viewports, context, count, viewports);
}

void PostRSSetScissorRects(ID3D11DeviceContext* context, UINT count, const D3D11_RECT* rects)
{
   if (Draw::GetRecorded().viewports)
      Draw::D3D11::RecordScissorRects(context, count, rects);
   if (Resources::Mirrors::IsNeeded())
      Resources::Mirrors::BindScissorRects(context, count, rects);
   Game::Registry::CallBoth(EngineEvents().on_bind_scissor_rects, GameEvents().on_bind_scissor_rects, context, count, rects);
}

void PostOMSetBlendState(ID3D11DeviceContext* context, ID3D11BlendState* state, const FLOAT blend_factor[4], UINT sample_mask)
{
   if (Draw::GetRecorded().blend)
      Draw::D3D11::RecordBlendState(context, state, blend_factor, sample_mask);
   Game::Registry::CallBoth(EngineEvents().on_bind_blend_state, GameEvents().on_bind_blend_state, context, state, blend_factor, sample_mask);
}

void PostOMSetDepthStencilState(ID3D11DeviceContext* context, ID3D11DepthStencilState* state, UINT stencil_ref)
{
   if (Draw::GetRecorded().depth)
      Draw::D3D11::RecordDepthStencilState(context, state, stencil_ref);
   Game::Registry::CallBoth(EngineEvents().on_bind_depth_stencil_state, GameEvents().on_bind_depth_stencil_state, context, state, stencil_ref);
}

void PostIASetVertexBuffers(ID3D11DeviceContext* context, UINT start, UINT count, ID3D11Buffer* const* buffers, const UINT* strides, const UINT* offsets)
{
   Game::Registry::CallBoth(EngineEvents().on_bind_vertex_buffers, GameEvents().on_bind_vertex_buffers, context, start, count, buffers, strides, offsets);
}

void PostIASetIndexBuffer(ID3D11DeviceContext* context, ID3D11Buffer* buffer, DXGI_FORMAT format, UINT offset)
{
   Game::Registry::CallBoth(EngineEvents().on_bind_index_buffer, GameEvents().on_bind_index_buffer, context, buffer, format, offset);
}

void PostClearState(ID3D11DeviceContext* context)
{
   ForgetContextState(context);
   Game::Registry::CallBoth(EngineEvents().on_clear_state, GameEvents().on_clear_state, context);
}

// ---- CPU writes ----

void PostMap(ID3D11DeviceContext* context, ID3D11Resource* resource, UINT subresource, D3D11_MAP type, UINT flags, D3D11_MAPPED_SUBRESOURCE& mapped)
{
#if DEVELOPMENT
   if (Trace::Capture::IsCapturing())
   {
      const auto get_map_type = [](D3D11_MAP map_type) -> std::string {
         switch (map_type)
         {
         case D3D11_MAP_READ: return "Read";
         case D3D11_MAP_WRITE: return "Write";
         case D3D11_MAP_READ_WRITE: return "ReadWrite";
         case D3D11_MAP_WRITE_DISCARD: return "WriteDiscard";
         case D3D11_MAP_WRITE_NO_OVERWRITE: return "WriteNoOverwrite";
         default: return std::to_string(uint32_t(map_type));
         }
      };
      const Trace::Capture::CpuAccess access = {
         .api_function = "Map",
         .map_type = get_map_type(type),
         .subresource = subresource,
         .row_pitch = mapped.RowPitch,
         .depth_pitch = mapped.DepthPitch,
      };
      Trace::Capture::D3D11::AddWrite(context, "Map", resource, access,
         type == D3D11_MAP_READ ? Trace::Capture::EventType::CpuRead : Trace::Capture::EventType::CpuWrite);
   }
#endif
   if (Resources::Mirrors::IsNeeded())
      Resources::Mirrors::D3D11::TrackMappedMirror(context, resource, subresource, type, mapped);
   Game::Registry::CallBoth(EngineEvents().on_map, GameEvents().on_map, context, resource, subresource, type, flags, mapped);
}

// Both the game's on_unmap and Core's mapped mirror commit must finish while the Map() pointer (pData)
// is still valid, before native Unmap() invalidates it. on_unmap runs first so any edits it makes to mapped bytes are seen
// by Core; if it returns true (takes ownership of Unmap), Core discards its tracked entries without reading pData.
bool PreUnmap(ID3D11DeviceContext* context, ID3D11Resource* resource, UINT subresource)
{
   if (Game::Registry::CallBoth(EngineEvents().on_unmap, GameEvents().on_unmap, context, resource, subresource))
   {
      if (Resources::Mirrors::IsNeeded())
         Resources::Mirrors::D3D11::DiscardMappedMirror(context, resource, subresource);
      return true;
   }
   if (Resources::Mirrors::IsNeeded())
      Resources::Mirrors::D3D11::CommitMappedMirror(context, resource, subresource);
   return false;
}

void PostUnmap(ID3D11DeviceContext* context, ID3D11Resource* resource, UINT subresource)
{
   Game::Registry::CallBoth(EngineEvents().on_unmapped, GameEvents().on_unmapped, context, resource, subresource);
}

bool PreUpdateSubresource(ID3D11DeviceContext* context, ID3D11Resource* resource, UINT subresource, const D3D11_BOX* box, const void* data,
   UINT row_pitch, UINT depth_pitch, UINT copy_flags)
{
   if (Game::Registry::CallBoth(EngineEvents().on_update_subresource, GameEvents().on_update_subresource, context, resource, subresource, box, data, row_pitch, depth_pitch, copy_flags))
      return true;
#if DEVELOPMENT
   if (Trace::Capture::IsCapturing())
   {
      Trace::Capture::CpuAccess access = {
         .api_function = "UpdateSubresource",
         .subresource = subresource,
         .row_pitch = row_pitch,
         .depth_pitch = depth_pitch,
      };
      if (box)
         access.destination_box = std::array<uint32_t, 6>{box->left, box->top, box->front, box->right, box->bottom, box->back};
      Trace::Capture::D3D11::AddWrite(context, "UpdateSubresource", resource, access, Trace::Capture::EventType::CpuWrite);
   }
#endif
   if (!Resources::Mirrors::IsNeeded())
      return false;
   return Resources::Mirrors::D3D11::WriteSubresource(context, resource, subresource, box, data, row_pitch, depth_pitch);
}

// ---- Copies and resolves ----

bool PreCopyResource(ID3D11DeviceContext* context, ID3D11Resource* destination, ID3D11Resource* source)
{
   Profile::GpuTime::D3D11::BeginFrame(context);
   ID3D11Resource* effective_dst = destination;
   ID3D11Resource* effective_src = source;
   if (Resources::Mirrors::IsNeeded())
      Resources::Mirrors::D3D11::PrepareCopyTargets(context, effective_dst, effective_src);
   if (Game::Registry::CallBoth(EngineEvents().on_copy_resource, GameEvents().on_copy_resource, context, effective_dst, effective_src))
      return true;
#if DEVELOPMENT
   if (Trace::Capture::IsCapturing())
      Trace::Capture::D3D11::AddCopy(context, "CopyResource", destination, source, {});
   if (Trace::DebugDraw::IsActive())
      Trace::DebugDraw::CaptureD3D11(context, source);
#endif
   return Resources::Mirrors::IsNeeded() && Resources::Mirrors::D3D11::RedirectCopy(context, destination, source);
}

bool PreCopySubresourceRegion(ID3D11DeviceContext* context, ID3D11Resource* destination, UINT destination_subresource, UINT x, UINT y, UINT z,
   ID3D11Resource* source, UINT source_subresource, const D3D11_BOX* box, UINT copy_flags)
{
   Profile::GpuTime::D3D11::BeginFrame(context);
   ID3D11Resource* effective_dst = destination;
   ID3D11Resource* effective_src = source;
   if (Resources::Mirrors::IsNeeded())
      Resources::Mirrors::D3D11::PrepareCopyTargets(context, effective_dst, effective_src);
   if (Game::Registry::CallBoth(EngineEvents().on_copy_subresource_region, GameEvents().on_copy_subresource_region, context, effective_dst, destination_subresource, x, y, z, effective_src,
          source_subresource, box, copy_flags))
      return true;
#if DEVELOPMENT
   if (Trace::Capture::IsCapturing())
   {
      D3D11_RESOURCE_DIMENSION dimension = D3D11_RESOURCE_DIMENSION_UNKNOWN;
      destination->GetType(&dimension);
      Trace::Capture::Copy copy = {.kind = dimension == D3D11_RESOURCE_DIMENSION_BUFFER ? Trace::Capture::CopyKind::BufferRegion : Trace::Capture::CopyKind::Region,
         .source_subresource = source_subresource,
         .destination_subresource = destination_subresource,
         .destination_offset = {x, y, z}};
      if (box)
         copy.source_box = std::array<uint64_t, 6>{box->left, box->top, box->front, box->right, box->bottom, box->back};
      Trace::Capture::D3D11::AddCopy(context, "CopySubresourceRegion", destination, source, copy);
   }
   if (Trace::DebugDraw::IsActive())
      Trace::DebugDraw::CaptureD3D11(context, source);
#endif
   return Resources::Mirrors::IsNeeded() &&
      Resources::Mirrors::D3D11::RedirectCopyRegion(context, destination, destination_subresource, x, y, z, source, source_subresource, box, copy_flags);
}

bool PreCopyStructureCount(ID3D11DeviceContext* context, ID3D11Buffer* destination, UINT destination_offset, ID3D11UnorderedAccessView* source)
{
   return Game::Registry::CallBoth(EngineEvents().on_copy_structure_count, GameEvents().on_copy_structure_count, context, destination, destination_offset, source);
}

bool PreResolveSubresource(ID3D11DeviceContext* context, ID3D11Resource* destination, UINT destination_subresource, ID3D11Resource* source,
   UINT source_subresource, DXGI_FORMAT format)
{
   Profile::GpuTime::D3D11::BeginFrame(context);
   ID3D11Resource* effective_dst = destination;
   ID3D11Resource* effective_src = source;
   if (Resources::Mirrors::IsNeeded())
      Resources::Mirrors::D3D11::PrepareCopyTargets(context, effective_dst, effective_src);
   if (Game::Registry::CallBoth(EngineEvents().on_resolve_subresource, GameEvents().on_resolve_subresource, context, effective_dst, destination_subresource, effective_src, source_subresource, format))
      return true;
#if DEVELOPMENT
   if (Trace::Capture::IsCapturing())
      Trace::Capture::D3D11::AddCopy(context, "ResolveSubresource", destination, source,
         {.kind = Trace::Capture::CopyKind::Resolve, .source_subresource = source_subresource, .destination_subresource = destination_subresource, .resolve_format = uint32_t(format)});
   if (Trace::DebugDraw::IsActive())
      Trace::DebugDraw::CaptureD3D11(context, source);
#endif
   return Resources::Mirrors::IsNeeded() && Resources::Mirrors::D3D11::RedirectResolve(context, destination, destination_subresource, source, source_subresource, format);
}

// ---- Clears ----

bool PreClearRenderTargetView(ID3D11DeviceContext* context, ID3D11RenderTargetView* view, const FLOAT color[4])
{
   Profile::GpuTime::D3D11::BeginFrame(context);
   ID3D11RenderTargetView* effective_view = Resources::Mirrors::IsNeeded() ? Resources::Mirrors::D3D11::GetEffectiveView(view) : view;
   if (Game::Registry::CallBoth(EngineEvents().on_clear_render_target_view, GameEvents().on_clear_render_target_view, context, effective_view, color))
      return true;
#if DEVELOPMENT
   if (Trace::Capture::IsCapturing())
      Trace::Capture::D3D11::AddClear(context, "ClearRenderTargetView", view, {color[0], color[1], color[2], color[3]});
#endif
   return Resources::Mirrors::IsNeeded() && Resources::Mirrors::D3D11::RedirectClear(context, view, color);
}

bool PreClearDepthStencilView(ID3D11DeviceContext* context, [[maybe_unused]] ID3D11DepthStencilView* view, [[maybe_unused]] UINT flags,
   [[maybe_unused]] FLOAT depth, [[maybe_unused]] UINT8 stencil)
{
   Profile::GpuTime::D3D11::BeginFrame(context);
   ID3D11DepthStencilView* effective_view = Resources::Mirrors::IsNeeded() ? Resources::Mirrors::D3D11::GetEffectiveView(view) : view;
   if (Game::Registry::CallBoth(EngineEvents().on_clear_depth_stencil_view, GameEvents().on_clear_depth_stencil_view, context, effective_view, flags, depth, stencil))
      return true;
#if DEVELOPMENT
   if (Trace::Capture::IsCapturing())
      Trace::Capture::D3D11::AddClear(context, "ClearDepthStencilView", view,
         {(flags & D3D11_CLEAR_DEPTH) ? depth : 0.f, (flags & D3D11_CLEAR_STENCIL) ? float(stencil) : 0.f, 0.f, 0.f});
#endif
   return Resources::Mirrors::IsNeeded() && Resources::Mirrors::D3D11::RedirectClear(context, view, flags, depth, stencil);
}

bool PreClearUnorderedAccessViewUint(ID3D11DeviceContext* context, [[maybe_unused]] ID3D11UnorderedAccessView* view,
   [[maybe_unused]] const UINT values[4])
{
   Profile::GpuTime::D3D11::BeginFrame(context);
#if DEVELOPMENT
   if (Trace::Capture::IsCapturing())
      Trace::Capture::D3D11::AddClear(context, "ClearUnorderedAccessViewUint", view, {float(values[0]), float(values[1]), float(values[2]), float(values[3])});
#endif
   return Resources::Mirrors::IsNeeded() && Resources::Mirrors::D3D11::RedirectClear(context, view, values);
}

bool PreClearUnorderedAccessViewFloat(ID3D11DeviceContext* context, [[maybe_unused]] ID3D11UnorderedAccessView* view,
   [[maybe_unused]] const FLOAT values[4])
{
   Profile::GpuTime::D3D11::BeginFrame(context);
#if DEVELOPMENT
   if (Trace::Capture::IsCapturing())
      Trace::Capture::D3D11::AddClear(context, "ClearUnorderedAccessViewFloat", view, {values[0], values[1], values[2], values[3]});
#endif
   return Resources::Mirrors::IsNeeded() && Resources::Mirrors::D3D11::RedirectClear(context, view, values);
}

bool PreClearView(ID3D11DeviceContext* context, ID3D11View* view, const FLOAT color[4], const D3D11_RECT* rects, UINT rect_count)
{
   Profile::GpuTime::D3D11::BeginFrame(context);
   ID3D11View* effective_view = Resources::Mirrors::IsNeeded() ? Resources::Mirrors::D3D11::GetEffectiveView(view) : view;
   if (Game::Registry::CallBoth(EngineEvents().on_clear_view, GameEvents().on_clear_view, context, effective_view, color, rects, rect_count))
      return true;
#if DEVELOPMENT
   if (Trace::Capture::IsCapturing())
      Trace::Capture::D3D11::AddClear(context, "ClearView", view, {color[0], color[1], color[2], color[3]});
#endif
   return Resources::Mirrors::IsNeeded() && Resources::Mirrors::D3D11::RedirectClearView(context, view, color, rects, rect_count);
}

template <typename Call>
bool RunCall(ID3D11DeviceContext* context, const Call& call)
{
   Profile::GpuTime::D3D11::BeginFrame(context);
   constexpr bool DISPATCH = std::is_same_v<Call, DispatchCall>;
   Game::D3D11::Call original = {.context = context};
   if constexpr (DISPATCH)
      original.dispatch = &call;
   else
      original.draw = &call;
#if DEVELOPMENT
   const auto run_draw = [&](Shaders::StageSet stages, Game::DrawResult& result, bool& skipped, Trace::Capture::D3D11::Recording* recording,
                            const std::optional<Trace::Track::Target>& tracked_luma) {
#else
   const auto run_draw = [&](Shaders::StageSet stages, Game::DrawResult& result, bool& skipped) {
#endif
      if (Resources::Mirrors::IsNeeded())
         Resources::Mirrors::PrepareDrawOrDispatch(context, DISPATCH);
      const Shaders::StageSet before = FulfilBeforeEvents(context, stages);
#if DEVELOPMENT
      Trace::DebugDraw::D3D11DrawGuard debug_draw_guard =
         Trace::DebugDraw::IsActive() ? Trace::DebugDraw::BeginCallD3D11(context, stages, DISPATCH) : Trace::DebugDraw::D3D11DrawGuard{};
#endif
      const Game::DrawEvents::D3D11::Result events =
         Game::Registry::HasDrawCallbacks<Api::D3D11>() ? Game::DrawEvents::D3D11::Run(context, call) : Game::DrawEvents::D3D11::Result();
      result = events.result;
#if DEVELOPMENT
      skipped = result == Game::DrawResult::None && Trace::Capture::D3D11::IsSkipped(context, stages);
#endif
      const Shaders::StageSet bound = FulfilAfterEvents(context, stages, events, skipped, before);
#if DEVELOPMENT
      if ((recording || tracked_luma) && result == Game::DrawResult::None && !skipped)
         Trace::Capture::D3D11::ReadLumaCbuffers(context, recording, tracked_luma);
#endif
      const bool replaced = result != Game::DrawResult::None || skipped;
      bool handled = RestoreGameBuffers(original, bound, replaced);
#if DEVELOPMENT
      if (Trace::DebugDraw::IsActive() || debug_draw_guard.disabled_blends)
      {
         debug_draw_guard.replaced = replaced;
         handled = Trace::DebugDraw::CaptureCallD3D11(original, stages, handled, debug_draw_guard);
      }
#endif
      return handled;
   };
#if DEVELOPMENT
   return HandleDrawOrDispatch<DISPATCH>(
      [&] {
         if constexpr (DISPATCH)
            return Trace::Capture::D3D11::BeginDispatch(context, call);
         else
            return Trace::Capture::D3D11::BeginDraw(context, call);
      },
      [&](Shaders::StageSet stages) { return Trace::Capture::D3D11::TrackCall(context, stages); },
      [&](Shaders::StageSet stages, bool handled) { return Trace::Readback::D3D11::ReadAfterCall(original, stages, handled); },
      [](Trace::Capture::D3D11::Recording recording, Trace::Capture::Outcome outcome) { Trace::Capture::D3D11::End(std::move(recording), outcome); },
      run_draw);
#else
   Game::DrawResult result = Game::DrawResult::None;
   bool skipped = false;
   return run_draw(DISPATCH ? Shaders::COMPUTE_STAGES : Shaders::GRAPHICS_STAGES, result, skipped);
#endif
}

// ---- Draws and dispatches ----

bool PreDraw(ID3D11DeviceContext* context, const DrawCall& draw)
{
   return RunCall(context, draw);
}

void PostDraw(ID3D11DeviceContext* context)
{
   if (Resources::Mirrors::IsNeeded())
      Resources::Mirrors::FinishDrawOrDispatch(context, false);
}

bool PreDispatch(ID3D11DeviceContext* context, const DispatchCall& dispatch)
{
   return RunCall(context, dispatch);
}

void PostDispatch(ID3D11DeviceContext* context)
{
   if (Resources::Mirrors::IsNeeded())
      Resources::Mirrors::FinishDrawOrDispatch(context, true);
}

// ---- Deferred contexts and command lists ----

void PostCreateDeferredContext(ID3D11Device* device, ID3D11DeviceContext* context)
{
   Game::Registry::CallBoth(EngineEvents().on_init_deferred_context, GameEvents().on_init_deferred_context, device, context);
}

void OnDeferredContextDestroyed(ID3D11Device* device, const ID3D11DeviceContext* context)
{
   Game::Registry::CallBoth(EngineEvents().on_deferred_context_destroyed, GameEvents().on_deferred_context_destroyed, device, context);
}

void PostFinishCommandList(ID3D11DeviceContext* context, BOOL restore, ID3D11CommandList* command_list)
{
   if (!restore)
      ForgetContextState(context);
   if (Shaders::IsNeeded())
      Resources::Database::D3D11::ForgetUploads(context);
#if DEVELOPMENT
   if (Trace::Track::IsActive())
      Trace::Capture::D3D11::FinishCommandList(context, command_list);
   if (Trace::DebugDraw::IsActive())
      Trace::DebugDraw::FinishCommandListD3D11(context, command_list);
#endif
   Game::Registry::CallBoth(EngineEvents().on_finish_command_list, GameEvents().on_finish_command_list, context, restore, command_list);
}

void OnCommandListDestroyed(ID3D11Device*, const ID3D11CommandList*) {}

bool PreExecuteCommandList(ID3D11DeviceContext* context, ID3D11CommandList* command_list, BOOL restore)
{
   Profile::GpuTime::D3D11::BeginFrame(context);
   // Before Core's handling: the game may execute its own lists or passes first, or skip this one
   if (Game::Registry::CallBoth(EngineEvents().on_execute_command_list, GameEvents().on_execute_command_list, context, command_list, restore))
      return true;
#if DEVELOPMENT
   // Executed right after this, before the present reads the copy back
   if (Trace::Track::IsActive())
      Trace::Capture::D3D11::MergeCommandList(context, command_list);
   if (Trace::DebugDraw::IsActive())
      Trace::DebugDraw::ExecuteCommandListD3D11(context, command_list);
#endif
   // Without restoring, the execution leaves the context's state at the defaults
   if (!restore)
      ForgetContextState(context);
   if (Shaders::IsNeeded())
      Resources::Database::D3D11::ForgetUploads(context);
   return false;
}

bool PreFlush(ID3D11DeviceContext*)
{
   return false;
}

// ---- Present ----

void PresentD3D11(ID3D11Device* device, bool fg_attached, bool mirror)
{
   if (Shaders::IsNeeded())
      Shaders::Variants::D3D11::PublishVariants(device);
   if (Resources::Samplers::IsNeeded())
      Resources::Samplers::D3D11::RefreshMirrors(device);
   if (Resources::Mirrors::IsNeeded())
      Resources::Mirrors::FlushFrame(device);
   if (Resources::Pool::IsNeeded())
      Resources::Pool::D3D11::OnPresent(device);
   if (Effects::SR::IsNeeded())
      Effects::SR::UpdateAtPresent(device);
   if (Effects::FG::IsNeeded())
   {
      Microsoft::WRL::ComPtr<ID3D11DeviceContext> ctx;
      device->GetImmediateContext(&ctx);
      Effects::FG::UpdateAtPresent(device, ctx.Get(), fg_attached, mirror);
   }
   if (DeviceData* data = Devices::Find(device))
      data->AdvanceFrame();
   Resources::Database::D3D11::UpdateShaderObjects(device);
}
} // namespace Handlers
} // namespace Luma
