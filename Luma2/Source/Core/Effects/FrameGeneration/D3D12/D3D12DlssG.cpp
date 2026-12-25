#include "Effects/FrameGeneration/D3D12/D3D12DlssG.hpp"

#if defined(LUMA_USE_STREAMLINE) && LUMA_USE_STREAMLINE
#include <DirectXMath.h>
#include <algorithm>
#include <format>

#include "Effects/FrameGeneration/D3D12/D3D12Streamline.hpp"
#include "Log/Log.hpp"
#endif

namespace Luma {
namespace Effects {
namespace FG {
namespace D3D12 {
namespace DlssG {

#if defined(LUMA_USE_STREAMLINE) && LUMA_USE_STREAMLINE
namespace {

const sl::ViewportHandle VIEWPORT{0u};

void Warn(State& state, const char* operation, uint32_t result)
{
   if (std::exchange(state.last_error, result) != result)
      Log::Warning("FG DLSS-G: {} ({})", operation, result);
}

DirectX::XMMATRIX LoadMatrix(const float (&data)[16])
{
   DirectX::XMFLOAT4X4 values;
   std::memcpy(&values, data, sizeof(values));
   return DirectX::XMLoadFloat4x4(&values);
}

sl::float4x4 ToStreamlineMatrix(DirectX::FXMMATRIX matrix)
{
   DirectX::XMFLOAT4X4 values;
   DirectX::XMStoreFloat4x4(&values, matrix);
   sl::float4x4 result;
   for (uint32_t row = 0; row < 4; ++row)
      result[row] = {values.m[row][0], values.m[row][1], values.m[row][2], values.m[row][3]};
   return result;
}

sl::float3 ToStreamlineVector(DirectX::FXMVECTOR vector)
{
   return {DirectX::XMVectorGetX(vector), DirectX::XMVectorGetY(vector), DirectX::XMVectorGetZ(vector)};
}

sl::Constants BuildConstants(const FrameConstants& frame, bool reset)
{
   const DirectX::XMMATRIX projection = LoadMatrix(frame.view_to_clip);
   const DirectX::XMMATRIX view_to_world = DirectX::XMMatrixInverse(nullptr, LoadMatrix(frame.world_to_view));
   sl::Constants constants;
   constants.cameraViewToClip = ToStreamlineMatrix(projection);
   constants.clipToCameraView = ToStreamlineMatrix(DirectX::XMMatrixInverse(nullptr, projection));
   constants.clipToPrevClip = ToStreamlineMatrix(LoadMatrix(frame.clip_to_prev_clip));
   constants.prevClipToClip = ToStreamlineMatrix(LoadMatrix(frame.prev_clip_to_clip));
   constants.jitterOffset = {frame.jitter_x, frame.jitter_y};
   // Luma's SR vectors are in pixels. Streamline expects a scale that maps them to UV offsets.
   constants.mvecScale = {frame.mvs_scale.x / float(frame.render_size.x), frame.mvs_scale.y / float(frame.render_size.y)};
   constants.cameraPinholeOffset = {0.f, 0.f};
   constants.cameraPos = ToStreamlineVector(view_to_world.r[3]);
   constants.cameraRight = ToStreamlineVector(DirectX::XMVector3Normalize(view_to_world.r[0]));
   constants.cameraUp = ToStreamlineVector(DirectX::XMVector3Normalize(view_to_world.r[1]));
   constants.cameraFwd = ToStreamlineVector(DirectX::XMVector3Normalize(view_to_world.r[2]));
   constants.cameraNear = frame.near_plane;
   constants.cameraFar = frame.far_plane;
   constants.cameraFOV = frame.vert_fov > 0.f ? frame.vert_fov : 1.0472f;
   constants.cameraAspectRatio = float(frame.render_size.x) / float(frame.render_size.y);
   constants.depthInverted = frame.inverted_depth ? sl::Boolean::eTrue : sl::Boolean::eFalse;
   constants.cameraMotionIncluded = sl::Boolean::eTrue;
   constants.motionVectors3D = sl::Boolean::eFalse;
   constants.motionVectorsJittered = frame.mvs_jittered ? sl::Boolean::eTrue : sl::Boolean::eFalse;
   constants.reset = reset || frame.reset ? sl::Boolean::eTrue : sl::Boolean::eFalse;
   return constants;
}

bool IsOutputSized(const DXGI_SWAP_CHAIN_DESC1& swapchain, const D3D12_RESOURCE_DESC& resource)
{
   return swapchain.Width == resource.Width && swapchain.Height == resource.Height;
}
} // namespace
#endif

std::optional<Capabilities> Load([[maybe_unused]] State& state, [[maybe_unused]] ID3D12Device* device)
{
#if defined(LUMA_USE_STREAMLINE) && LUMA_USE_STREAMLINE
   if (!Streamline::Start(device))
      return std::nullopt;
   state.set_options = Streamline::GetFeatureFunction<PFun_slDLSSGSetOptions>(sl::kFeatureDLSS_G, "slDLSSGSetOptions");
   state.get_state = Streamline::GetFeatureFunction<PFun_slDLSSGGetState>(sl::kFeatureDLSS_G, "slDLSSGGetState");
   if (!state.set_options || !state.get_state)
      return std::nullopt;
   sl::DLSSGState info;
   if (state.get_state(VIEWPORT, info, nullptr) == sl::Result::eOk)
   {
      state.min_dimension = info.minWidthOrHeight;
      state.capabilities.max_generated_frames = std::clamp(info.numFramesToGenerateMax, 1u, 3u);
   }
   state.capabilities.version = std::format("Streamline {}.{}.{}", SL_VERSION_MAJOR, SL_VERSION_MINOR, SL_VERSION_PATCH);
   return state.capabilities;
#else
   return std::nullopt;
#endif
}

bool Unload([[maybe_unused]] State& state)
{
#if defined(LUMA_USE_STREAMLINE) && LUMA_USE_STREAMLINE
   // Streamline stays initialized: off, without retaining its resources
   if (state.set_options)
   {
      sl::DLSSGOptions options;
      options.mode = sl::DLSSGMode::eOff;
      if (const sl::Result result = state.set_options(VIEWPORT, options); result != sl::Result::eOk)
      {
         Log::Warning("FG DLSS-G: slDLSSGSetOptions off failed ({})", int(result));
         return false;
      }
   }
#endif
   state = {};
   return true;
}

std::expected<Microsoft::WRL::ComPtr<IDXGISwapChain1>, HRESULT> CreateSwapchain([[maybe_unused]] State& state, [[maybe_unused]] const SwapchainRequest& request)
{
#if defined(LUMA_USE_STREAMLINE) && LUMA_USE_STREAMLINE
   auto swapchain = Streamline::CreateSwapchain(request);
   if (!swapchain)
      return swapchain;
   state.swapchain = swapchain->Get();
   state.swapchain->GetDesc1(&state.desc);
   sl::DLSSGState info;
   if (state.get_state(VIEWPORT, info, nullptr) == sl::Result::eOk)
   {
      state.min_dimension = info.minWidthOrHeight;
      state.capabilities.max_generated_frames = std::clamp(info.numFramesToGenerateMax, 1u, 3u);
   }
   return swapchain;
#else
   return std::unexpected(E_NOTIMPL);
#endif
}

bool Configure([[maybe_unused]] State& state, [[maybe_unused]] const Config& config)
{
#if defined(LUMA_USE_STREAMLINE) && LUMA_USE_STREAMLINE
   const uint32_t frames = ClampGeneratedFrames(config.generated_frames, state.capabilities);
   if (state.applied_enabled == config.generate && state.applied_generated_frames == frames &&
      state.applied_dynamic_resolution == state.dynamic_resolution && state.applied_debug_view == config.debug_view)
      return true;
   sl::DLSSGOptions options;
   options.mode = config.generate ? sl::DLSSGMode::eOn : sl::DLSSGMode::eOff;
   options.numFramesToGenerate = frames;
   options.flags = sl::DLSSGFlags::eRetainResourcesWhenOff;
   if (state.dynamic_resolution)
      options.flags |= sl::DLSSGFlags::eDynamicResolutionEnabled;
   if (config.debug_view == DebugView::GeneratedOnly)
      options.flags |= sl::DLSSGFlags::eShowOnlyInterpolatedFrame;
   if (const sl::Result result = state.set_options(VIEWPORT, options); result != sl::Result::eOk)
   {
      Warn(state, "slDLSSGSetOptions", uint32_t(result));
      return false;
   }
   state.applied_enabled = config.generate;
   state.applied_generated_frames = frames;
   state.applied_dynamic_resolution = state.dynamic_resolution;
   state.applied_debug_view = config.debug_view;
   return true;
#else
   return false;
#endif
}

bool TagFrame([[maybe_unused]] State& state, [[maybe_unused]] Reflex::State& reflex, [[maybe_unused]] const FrameInputs& inputs,
   [[maybe_unused]] uint64_t frame_id)
{
#if defined(LUMA_USE_STREAMLINE) && LUMA_USE_STREAMLINE
   const sl::FrameToken* token = Reflex::GetFrameToken(reflex, frame_id);
   if (!token)
   {
      state.idle_reason = "no Streamline frame token";
      return false;
   }
   const FrameConstants& frame = inputs.constants;
   state.dynamic_resolution = frame.dynamic_resolution;
   const bool has_render_extent = frame.render_size.x > 1 && frame.render_size.y > 1;
   if (state.desc.Width == 0)
      state.swapchain->GetDesc1(&state.desc);
   const bool valid = inputs.depth && inputs.motion_vectors && has_render_extent && state.desc.Width >= state.min_dimension &&
      state.desc.Height >= state.min_dimension && state.desc.Width > 0 && state.desc.Height > 0;
   if (valid)
   {
      const sl::Constants constants = BuildConstants(frame, state.reset);
      if (const sl::Result result = Streamline::GetApi().set_constants(constants, *token, VIEWPORT); result != sl::Result::eOk)
      {
         Warn(state, "slSetConstants", uint32_t(result));
         state.idle_reason = "slSetConstants failed";
         return false;
      }
   }
   else if (!inputs.depth || !inputs.motion_vectors)
      state.idle_reason = "no depth or motion vectors";
   else if (!has_render_extent)
      state.idle_reason = "no render size";
   else
      state.idle_reason = "the swapchain is below DLSS-G's minimum size";

   const D3D12_RESOURCE_DESC depth = valid ? inputs.depth->GetDesc() : D3D12_RESOURCE_DESC{};
   const D3D12_RESOURCE_DESC motion = valid ? inputs.motion_vectors->GetDesc() : D3D12_RESOURCE_DESC{};
   const D3D12_RESOURCE_DESC hudless = valid && inputs.hudless ? inputs.hudless->GetDesc() : D3D12_RESOURCE_DESC{};
   const D3D12_RESOURCE_DESC ui = valid && inputs.ui ? inputs.ui->GetDesc() : D3D12_RESOURCE_DESC{};
   const bool use_hudless = IsOutputSized(state.desc, hudless) && state.desc.Format == hudless.Format;
   const bool use_ui = use_hudless && IsOutputSized(state.desc, ui) && GetOptions().ui_premultiplied_alpha && ui.Format != DXGI_FORMAT_R10G10B10A2_UNORM;
   const sl::Extent depth_extent{0, 0, std::min(uint32_t(depth.Width), frame.render_size.x), std::min(depth.Height, frame.render_size.y)};
   const sl::Extent motion_extent{0, 0, std::min(uint32_t(motion.Width), frame.render_size.x), std::min(motion.Height, frame.render_size.y)};
   const sl::Extent output_extent{0, 0, state.desc.Width, state.desc.Height};
   constexpr auto UNTIL_PRESENT = sl::ResourceLifecycle::eValidUntilPresent;
   sl::Resource depth_resource{sl::ResourceType::eTex2d, inputs.depth, uint32_t(inputs.states.depth)};
   sl::Resource motion_resource{sl::ResourceType::eTex2d, inputs.motion_vectors, uint32_t(inputs.states.motion_vectors)};
   sl::Resource hudless_resource{sl::ResourceType::eTex2d, inputs.hudless, uint32_t(inputs.states.hudless)};
   sl::Resource ui_resource{sl::ResourceType::eTex2d, inputs.ui, uint32_t(inputs.states.ui)};
   const sl::ResourceTag tags[] = {
      {valid ? &depth_resource : nullptr, sl::kBufferTypeDepth, UNTIL_PRESENT, &depth_extent},
      {valid ? &motion_resource : nullptr, sl::kBufferTypeMotionVectors, UNTIL_PRESENT, &motion_extent},
      {use_hudless ? &hudless_resource : nullptr, sl::kBufferTypeHUDLessColor, UNTIL_PRESENT, &output_extent},
      {use_ui ? &ui_resource : nullptr, sl::kBufferTypeUIColorAndAlpha, UNTIL_PRESENT, &output_extent},
   };
   if (const sl::Result result = Streamline::GetApi().set_tags(*token, VIEWPORT, tags, uint32_t(std::size(tags)), inputs.command_list); result != sl::Result::eOk)
   {
      Warn(state, "slSetTagForFrame", uint32_t(result));
      state.idle_reason = "slSetTagForFrame failed";
      return false;
   }
   state.reset = !valid;
   if (valid)
      state.idle_reason = nullptr;
   return valid;
#else
   return false;
#endif
}

bool Suspend([[maybe_unused]] State& state)
{
#if defined(LUMA_USE_STREAMLINE) && LUMA_USE_STREAMLINE
   if (!Configure(state, {}))
      return false;
   state.desc = {};
   state.reset = true;
#endif
   return true;
}

std::optional<PresentStatus> GetPresentStatus([[maybe_unused]] State& state)
{
#if defined(LUMA_USE_STREAMLINE) && LUMA_USE_STREAMLINE
   sl::DLSSGState info;
   if (const sl::Result result = state.get_state(VIEWPORT, info, nullptr); result != sl::Result::eOk)
      Warn(state, "slDLSSGGetState", uint32_t(result));
   else
   {
      if (info.status != sl::DLSSGStatus::eOk && state.applied_enabled.value_or(false))
         Warn(state, "present status", uint32_t(info.status));
      return PresentStatus{info.numFramesActuallyPresented, uint32_t(info.status),
         static_cast<ID3D12Fence*>(info.inputsProcessingCompletionFence), info.lastPresentInputsProcessingCompletionFenceValue};
   }
#endif
   return std::nullopt;
}

void LogGenerating([[maybe_unused]] State& state, [[maybe_unused]] const std::optional<PresentStatus>& status)
{
// Development builds only: it changes with focus and menus
#if defined(LUMA_USE_STREAMLINE) && LUMA_USE_STREAMLINE && DEVELOPMENT
   std::string reason;
   if (state.idle_reason)
      reason = state.idle_reason;
   else if (!status)
      reason = "no DLSS-G state from Streamline";
   else if (status->frames <= 1 || status->status != 0)
   {
      // DLSS-G stops interpolating while the game's window isn't the foreground one ("DLSS-G disabled: window not focused" in
      // Streamline's log), with status still eOk: a one-frame present then isn't a fault. Check focus before debugging it.
      HWND window = nullptr;
      const bool focused = !state.swapchain || FAILED(state.swapchain->GetHwnd(&window)) || GetForegroundWindow() == window;
      reason = std::format("Streamline presented {} frame(s), status 0x{:x}{}", status->frames, status->status, focused ? "" : " (the window isn't focused)");
   }
   if (reason == state.logged_idle_reason)
      return;
   if (reason.empty())
      Log::Verbose("FG DLSS-G: generating");
   else
      Log::Verbose("FG DLSS-G: not generating: {}", reason);
   state.logged_idle_reason = std::move(reason);
#endif
}
} // namespace DlssG
} // namespace D3D12
} // namespace FG
} // namespace Effects
} // namespace Luma
