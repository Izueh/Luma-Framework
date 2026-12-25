#include "Effects/FrameGeneration/D3D12/D3D12XeSSFG.hpp"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <format>
#include <mutex>

#include "Hooks/HookScope.hpp"
#include "Log/Log.hpp"
#include "System/Modules.hpp"
#include "System/Paths.hpp"

#if defined(LUMA_USE_XESS_FG) && LUMA_USE_XESS_FG
#include <xess_fg/xefg_swapchain.h>
#include <xess_fg/xefg_swapchain_d3d12.h>
#include <xess_fg/xefg_swapchain_debug.h>
#endif

using Microsoft::WRL::ComPtr;

namespace Luma {
namespace Effects {
namespace FG {
namespace D3D12 {
namespace XeSSFG {

#if defined(LUMA_USE_XESS_FG) && LUMA_USE_XESS_FG
namespace {

// libxess_fg.dll's exports, loaded once and kept for the process (ignored by Luma's hooks)
struct Api
{
   decltype(&xefgSwapChainD3D12CreateContext) create_context = nullptr;
   decltype(&xefgSwapChainDestroy) destroy = nullptr;
   decltype(&xefgSwapChainGetProperties) get_properties = nullptr;
   decltype(&xefgSwapChainGetVersion) get_version = nullptr;
   decltype(&xefgSwapChainSetLoggingCallback) set_logging_callback = nullptr;
   decltype(&xefgSwapChainSetLatencyReduction) set_latency_reduction = nullptr;
   decltype(&xefgSwapChainD3D12InitFromSwapChainDesc) init_from_desc = nullptr;
   decltype(&xefgSwapChainD3D12GetSwapChainPtr) get_swapchain = nullptr;
   decltype(&xefgSwapChainSetEnabled) set_enabled = nullptr;
   decltype(&xefgSwapChainSetNumInterpolatedFrames) set_interpolated_frames = nullptr;
   decltype(&xefgSwapChainSetUiCompositionState) set_ui_composition = nullptr;
   decltype(&xefgSwapChainTagFrameConstants) tag_constants = nullptr;
   decltype(&xefgSwapChainD3D12TagFrameResource) tag_resource = nullptr;
   decltype(&xefgSwapChainSetPresentId) set_present_id = nullptr;
   decltype(&xefgSwapChainGetLastPresentStatus) get_present_status = nullptr;
   decltype(&xefgSwapChainEnableDebugFeature) enable_debug_feature = nullptr;
};

std::once_flag api_once;
std::optional<Api> api;

void OnLog(const char* message, xefg_swapchain_logging_level_t level, void*)
{
   if (!message)
      return;
   if (level >= XEFG_SWAPCHAIN_LOGGING_LEVEL_ERROR)
      Log::Error("FG XeSS-FG: {}", message);
   else
      Log::Warning("FG XeSS-FG: {}", message);
}

const Api* LoadApi()
{
   std::call_once(api_once, [] {
      const std::filesystem::path local = System::Paths::GetRuntimeDirectory(L"XeSS", L"libxess_fg.dll") / L"libxess_fg.dll";
      HMODULE module = LoadLibraryW(local.c_str());
      if (!module)
         module = LoadLibraryW(L"libxess_fg.dll");
      if (!module)
      {
         Log::Info("FG: libxess_fg.dll not found, XeSS-FG unavailable");
         return;
      }
      Hooks::Scope::AddIgnoredModule(module);
      const auto find = [module]<typename T>(T& target, const char* name) { target = reinterpret_cast<T>(GetProcAddress(module, name)); };
      Api loaded;
      find(loaded.create_context, "xefgSwapChainD3D12CreateContext");
      find(loaded.destroy, "xefgSwapChainDestroy");
      find(loaded.get_properties, "xefgSwapChainGetProperties");
      find(loaded.get_version, "xefgSwapChainGetVersion");
      find(loaded.set_logging_callback, "xefgSwapChainSetLoggingCallback");
      find(loaded.set_latency_reduction, "xefgSwapChainSetLatencyReduction");
      find(loaded.init_from_desc, "xefgSwapChainD3D12InitFromSwapChainDesc");
      find(loaded.get_swapchain, "xefgSwapChainD3D12GetSwapChainPtr");
      find(loaded.set_enabled, "xefgSwapChainSetEnabled");
      find(loaded.set_interpolated_frames, "xefgSwapChainSetNumInterpolatedFrames");
      find(loaded.set_ui_composition, "xefgSwapChainSetUiCompositionState");
      find(loaded.tag_constants, "xefgSwapChainTagFrameConstants");
      find(loaded.tag_resource, "xefgSwapChainD3D12TagFrameResource");
      find(loaded.set_present_id, "xefgSwapChainSetPresentId");
      find(loaded.get_present_status, "xefgSwapChainGetLastPresentStatus");
      find(loaded.enable_debug_feature, "xefgSwapChainEnableDebugFeature");
      if (!loaded.create_context || !loaded.destroy || !loaded.set_latency_reduction || !loaded.init_from_desc || !loaded.get_swapchain ||
         !loaded.set_enabled || !loaded.tag_constants || !loaded.tag_resource || !loaded.set_present_id)
      {
         Log::Warning("FG: libxess_fg.dll is missing exports, XeSS-FG unavailable");
         return;
      }
      api = loaded;
   });
   return api ? &*api : nullptr;
}

xefg_swapchain_handle_t GetHandle(const State& state)
{
   return static_cast<xefg_swapchain_handle_t>(state.handle);
}

uint32_t GetInitFlags()
{
   const MotionConventions conventions = GetMotionConventions();
   uint32_t flags = XEFG_SWAPCHAIN_INIT_FLAG_NONE;
   if (conventions.inverted_depth)
      flags |= XEFG_SWAPCHAIN_INIT_FLAG_INVERTED_DEPTH;
   if (conventions.mvs_jittered)
      flags |= XEFG_SWAPCHAIN_INIT_FLAG_JITTERED_MV;
   if (!GetOptions().ui_premultiplied_alpha)
      flags |= XEFG_SWAPCHAIN_INIT_FLAG_UITEXTURE_NOT_PREMUL_ALPHA;
   return flags;
}

std::optional<xefg_swapchain_debug_feature_t> GetDebugFeature(DebugView view)
{
   switch (view)
   {
   case DebugView::Off: return std::nullopt;
   case DebugView::GeneratedOnly: return XEFG_SWAPCHAIN_DEBUG_FEATURE_SHOW_ONLY_INTERPOLATION;
   case DebugView::TagGenerated: return XEFG_SWAPCHAIN_DEBUG_FEATURE_TAG_INTERPOLATED_FRAMES;
   case DebugView::ShowFailures: return XEFG_SWAPCHAIN_DEBUG_FEATURE_PRESENT_FAILED_INTERPOLATION;
   case DebugView::Overlay:
   case DebugView::TearLines:
   case DebugView::ResetIndicators:
   case DebugView::PacingLines:
   case DebugView::Count: break;
   }
   return std::nullopt;
}

void ApplyDebugView(State& state, DebugView view)
{
   if (!api->enable_debug_feature || state.applied_debug_view == view)
      return;
   if (state.applied_debug_view)
   {
      if (const std::optional<xefg_swapchain_debug_feature_t> previous = GetDebugFeature(*state.applied_debug_view))
         api->enable_debug_feature(GetHandle(state), *previous, 0, nullptr);
   }
   if (const std::optional<xefg_swapchain_debug_feature_t> feature = GetDebugFeature(view))
      api->enable_debug_feature(GetHandle(state), *feature, 1, nullptr);
   state.applied_debug_view = view;
}

void Warn(State& state, std::string_view call, xefg_swapchain_result_t result)
{
   if (state.logged_errors++ < 10)
      Log::Warning("FG XeSS-FG: {} failed (result {})", call, int(result));
}
} // namespace
#endif

std::optional<Capabilities> Load([[maybe_unused]] State& state, [[maybe_unused]] ID3D12Device* device)
{
   if (!Unload(state))
      return std::nullopt;
#if defined(LUMA_USE_XESS_FG) && LUMA_USE_XESS_FG
   Hooks::Scope::Guard scope;
   const Api* loaded = LoadApi();
   if (!loaded || !device)
      return std::nullopt;
   xefg_swapchain_handle_t handle = nullptr;
   if (const xefg_swapchain_result_t result = loaded->create_context(device, &handle); result != XEFG_SWAPCHAIN_RESULT_SUCCESS || !handle)
   {
      Log::Info("FG: XeSS-FG isn't supported on this device (result {})", int(result));
      return std::nullopt;
   }
   state.handle = handle;
   if (loaded->set_logging_callback)
      loaded->set_logging_callback(handle, XEFG_SWAPCHAIN_LOGGING_LEVEL_WARNING, &OnLog, nullptr);

   Capabilities& capabilities = state.capabilities;
   if (xefg_swapchain_properties_t properties = {};
      loaded->get_properties && loaded->get_properties(handle, &properties) == XEFG_SWAPCHAIN_RESULT_SUCCESS && properties.maxSupportedInterpolations > 0)
      capabilities.max_generated_frames = properties.maxSupportedInterpolations;
   if (xefg_swapchain_version_t version = {}; loaded->get_version && loaded->get_version(&version) == XEFG_SWAPCHAIN_RESULT_SUCCESS)
      capabilities.version = std::format("{}.{}.{}", version.major, version.minor, version.patch);
   Log::Info("FG: XeSS-FG {} loaded (up to {}x)", capabilities.version, capabilities.max_generated_frames + 1);
   return capabilities;
#else
   return std::nullopt;
#endif
}

bool Unload([[maybe_unused]] State& state)
{
#if defined(LUMA_USE_XESS_FG) && LUMA_USE_XESS_FG
   if (state.handle && api)
   {
      Hooks::Scope::Guard scope;
      if (const auto result = api->destroy(GetHandle(state)); result != XEFG_SWAPCHAIN_RESULT_SUCCESS)
      {
         Warn(state, "xefgSwapChainDestroy", result);
         return false;
      }
   }
#endif
   state = {};
   return true;
}

std::expected<ComPtr<IDXGISwapChain1>, HRESULT> CreateSwapchain([[maybe_unused]] State& state, [[maybe_unused]] const SwapchainRequest& request,
   [[maybe_unused]] void* low_latency)
{
#if defined(LUMA_USE_XESS_FG) && LUMA_USE_XESS_FG
   if (!state.handle || !low_latency)
      return std::unexpected(E_INVALIDARG);
   Hooks::Scope::Guard scope;
   if (const xefg_swapchain_result_t result = api->set_latency_reduction(GetHandle(state), low_latency); result != XEFG_SWAPCHAIN_RESULT_SUCCESS)
   {
      Log::Error("FG XeSS-FG: xefgSwapChainSetLatencyReduction failed (result {})", int(result));
      return std::unexpected(E_FAIL);
   }
   const xefg_swapchain_d3d12_init_params_t params = {
      .initFlags = GetInitFlags(),
      .maxInterpolatedFrames = XEFG_SWAPCHAIN_USE_MAX_SUPPORTED_INTERPOLATED_FRAMES,
      .uiMode = XEFG_SWAPCHAIN_UI_MODE_AUTO,
   };
   if (const xefg_swapchain_result_t result = api->init_from_desc(GetHandle(state), request.window, request.desc, request.fullscreen_desc, request.queue,
          request.factory, &params);
      result != XEFG_SWAPCHAIN_RESULT_SUCCESS)
   {
      Log::Error("FG XeSS-FG: xefgSwapChainD3D12InitFromSwapChainDesc failed (result {})", int(result));
      return std::unexpected(E_FAIL);
   }
   ComPtr<IDXGISwapChain1> swapchain;
   if (const xefg_swapchain_result_t result = api->get_swapchain(GetHandle(state), IID_PPV_ARGS(&swapchain));
      result != XEFG_SWAPCHAIN_RESULT_SUCCESS || !swapchain)
   {
      Log::Error("FG XeSS-FG: xefgSwapChainD3D12GetSwapChainPtr failed (result {})", int(result));
      return std::unexpected(E_FAIL);
   }
   state.has_swapchain = true;
   state.applied_generated_frames = state.capabilities.max_generated_frames;
   Log::Info("FG XeSS-FG: swapchain created ({}x{}, format {})", request.desc->Width, request.desc->Height, int(request.desc->Format));
   return swapchain;
#else
   return std::unexpected(E_NOTIMPL);
#endif
}

void Configure([[maybe_unused]] State& state, [[maybe_unused]] const Config& config)
{
#if defined(LUMA_USE_XESS_FG) && LUMA_USE_XESS_FG
   if (!state.has_swapchain)
      return;
   Hooks::Scope::Guard scope;
   if (state.applied_enabled != config.generate)
   {
      if (const xefg_swapchain_result_t result = api->set_enabled(GetHandle(state), config.generate ? 1u : 0u); result == XEFG_SWAPCHAIN_RESULT_SUCCESS)
         state.applied_enabled = config.generate;
      else
         Warn(state, "xefgSwapChainSetEnabled", result);
   }
   const uint32_t generated_frames = ClampGeneratedFrames(config.generated_frames, state.capabilities);
   if (api->set_interpolated_frames && generated_frames != state.applied_generated_frames)
   {
      if (const xefg_swapchain_result_t result = api->set_interpolated_frames(GetHandle(state), generated_frames); result == XEFG_SWAPCHAIN_RESULT_SUCCESS)
         state.applied_generated_frames = generated_frames;
      else
         Warn(state, "xefgSwapChainSetNumInterpolatedFrames", result);
   }
   ApplyDebugView(state, config.debug_view);
#endif
}

bool TagFrame([[maybe_unused]] State& state, [[maybe_unused]] const FrameInputs& inputs, [[maybe_unused]] uint64_t frame_id)
{
#if defined(LUMA_USE_XESS_FG) && LUMA_USE_XESS_FG
   if (!state.has_swapchain || !inputs.depth || !inputs.motion_vectors)
      return false;
   Hooks::Scope::Guard scope;
   const xefg_swapchain_handle_t handle = GetHandle(state);
   const uint32_t present_id = uint32_t(frame_id);
   // Without a HUDless image or the UI, the whole back buffer is interpolated
   const bool ui_composition = inputs.hudless || inputs.ui;
   if (api->set_ui_composition && state.applied_ui_composition != ui_composition)
   {
      if (const auto result = api->set_ui_composition(handle, ui_composition ? XEFG_SWAPCHAIN_UI_COMPOSITION_STATE_ENABLED : XEFG_SWAPCHAIN_UI_COMPOSITION_STATE_DISABLED);
         result != XEFG_SWAPCHAIN_RESULT_SUCCESS)
      {
         Warn(state, "xefgSwapChainSetUiCompositionState", result);
         return false;
      }
      state.applied_ui_composition = ui_composition;
   }

   const FrameConstants& constants = inputs.constants;
   xefg_swapchain_frame_constant_data_t data = {};
   std::memcpy(data.viewMatrix, constants.world_to_view, sizeof(data.viewMatrix));
   std::memcpy(data.projectionMatrix, constants.view_to_clip, sizeof(data.projectionMatrix));
   data.jitterOffsetX = constants.jitter_x;
   data.jitterOffsetY = constants.jitter_y;
   data.motionVectorScaleX = constants.mvs_scale.x;
   data.motionVectorScaleY = constants.mvs_scale.y;
   data.resetHistory = constants.reset ? 1u : 0u;
   data.frameRenderTime = std::max(constants.time_delta * 1000.f, 0.1f);
   if (const xefg_swapchain_result_t result = api->tag_constants(handle, present_id, &data); result != XEFG_SWAPCHAIN_RESULT_SUCCESS)
   {
      Warn(state, "xefgSwapChainTagFrameConstants", result);
      return false;
   }
   bool accepted = true;

   const auto tag = [&](xefg_swapchain_resource_type_t type, ID3D12Resource* resource, D3D12_RESOURCE_STATES incoming_state, bool clamp_to_render) {
      if (!resource)
         return;
      const D3D12_RESOURCE_DESC desc = resource->GetDesc();
      const uint32_t width = clamp_to_render && constants.render_size.x > 0 ? std::min(uint32_t(desc.Width), constants.render_size.x) : uint32_t(desc.Width);
      const uint32_t height = clamp_to_render && constants.render_size.y > 0 ? std::min(desc.Height, constants.render_size.y) : desc.Height;
      const xefg_swapchain_d3d12_resource_data_t resource_data = {
         .type = type,
         .validity = inputs.command_list ? XEFG_SWAPCHAIN_RV_ONLY_NOW : XEFG_SWAPCHAIN_RV_UNTIL_NEXT_PRESENT,
         .resourceBase = {0, 0},
         .resourceSize = {width, height},
         .pResource = resource,
         .incomingState = incoming_state,
      };
      if (const xefg_swapchain_result_t result = api->tag_resource(handle, inputs.command_list, present_id, &resource_data); result != XEFG_SWAPCHAIN_RESULT_SUCCESS)
      {
         Warn(state, "xefgSwapChainD3D12TagFrameResource", result);
         accepted = false;
      }
   };
   tag(XEFG_SWAPCHAIN_RES_DEPTH, inputs.depth, inputs.states.depth, true);
   tag(XEFG_SWAPCHAIN_RES_MOTION_VECTOR, inputs.motion_vectors, inputs.states.motion_vectors, true);
   tag(XEFG_SWAPCHAIN_RES_HUDLESS_COLOR, inputs.hudless, inputs.states.hudless, false);
   tag(XEFG_SWAPCHAIN_RES_UI, inputs.ui, inputs.states.ui, false);
   if (!accepted)
      return false;
   if (const auto result = api->set_present_id(handle, present_id); result != XEFG_SWAPCHAIN_RESULT_SUCCESS)
   {
      Warn(state, "xefgSwapChainSetPresentId", result);
      return false;
   }
   return true;
#else
   return false;
#endif
}

uint32_t GetPresentedFrames([[maybe_unused]] State& state)
{
#if defined(LUMA_USE_XESS_FG) && LUMA_USE_XESS_FG
   if (!state.has_swapchain || !api->get_present_status)
      return 1;
   Hooks::Scope::Guard scope;
   state.presented_frames = 1;
   if (xefg_swapchain_present_status_t status = {};
      api->get_present_status(GetHandle(state), &status) == XEFG_SWAPCHAIN_RESULT_SUCCESS && status.framesPresented > 0)
      state.presented_frames = status.framesPresented;
#endif
   return state.presented_frames;
}
} // namespace XeSSFG
} // namespace D3D12
} // namespace FG
} // namespace Effects
} // namespace Luma
