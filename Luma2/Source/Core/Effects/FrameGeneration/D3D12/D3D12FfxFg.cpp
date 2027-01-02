#include "Effects/FrameGeneration/D3D12/D3D12FfxFg.hpp"

#if defined(LUMA_USE_FSR_FG) && LUMA_USE_FSR_FG
#include <DirectXMath.h>
#include <algorithm>
#include <atomic>
#include <cfloat>
#include <mutex>
#include <optional>
#include <vector>

#include <framegeneration/include/ffx_framegeneration.h>
#include <framegeneration/include/dx12/ffx_api_framegeneration_dx12.h>

#include "Hooks/HookScope.hpp"
#include "Display/D3D12/D3D12Fence.hpp"
#include "Log/Log.hpp"
#include "System/Modules.hpp"
#include "System/Paths.hpp"
#include "Utils/Debug.hpp"
#endif

using Microsoft::WRL::ComPtr;

namespace Luma {
namespace Effects {
namespace FG {
namespace D3D12 {
namespace FfxFg {

#if defined(LUMA_USE_FSR_FG) && LUMA_USE_FSR_FG
namespace {

constexpr wchar_t LOADER_DLL[] = L"amd_fidelityfx_loader_dx12.dll";
constexpr wchar_t FG_DLL[] = L"amd_fidelityfx_framegeneration_dx12.dll";

struct Api
{
   PfnFfxCreateContext create = nullptr;
   PfnFfxDestroyContext destroy = nullptr;
   PfnFfxConfigure configure = nullptr;
   PfnFfxDispatch dispatch = nullptr;
   PfnFfxQuery query = nullptr;
};

std::once_flag api_once;
Api api;

bool LoadApi()
{
   std::call_once(api_once, [] {
      const std::filesystem::path folder = System::Paths::GetRuntimeDirectory(L"FidelityFXFG", L"amd_fidelityfx_framegeneration_dx12.dll", L"FidelityFXFG");
      const std::filesystem::path fg_path = folder / FG_DLL;
      // The AMD loader uses an already-loaded effect before looking beside its own DLL.
      if (HMODULE existing = GetModuleHandleW(FG_DLL); existing && System::Modules::GetPath(existing) != fg_path)
      {
         Log::Info("FG FSR: a game-owned FidelityFX FG runtime is loaded");
         return;
      }
      const HMODULE fg = LoadLibraryExW(fg_path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
      const HMODULE loader = fg ? LoadLibraryExW((folder / LOADER_DLL).c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS) : nullptr;
      if (!loader)
      {
         if (fg)
            FreeLibrary(fg);
         Log::Warning("FG FSR: runtime unavailable at {}", folder.string());
         return;
      }
      const auto find = [loader]<typename T>(T& target, const char* name) { target = reinterpret_cast<T>(GetProcAddress(loader, name)); };
      find(api.create, "ffxCreateContext");
      find(api.destroy, "ffxDestroyContext");
      find(api.configure, "ffxConfigure");
      find(api.dispatch, "ffxDispatch");
      find(api.query, "ffxQuery");
      if (!api.create || !api.destroy || !api.configure || !api.dispatch || !api.query)
      {
         api = {};
         FreeLibrary(loader);
         FreeLibrary(fg);
         Log::Warning("FG FSR: runtime is missing required exports");
         return;
      }
      Hooks::Scope::AddIgnoredModule(fg);
      Hooks::Scope::AddIgnoredModule(loader);
   });
   return api.create != nullptr;
}

bool Check(State& state, const char* operation, ffxReturnCode_t result)
{
   if (result == FFX_API_RETURN_OK)
      return true;
   if (std::exchange(state.last_error, uint32_t(result)) != uint32_t(result))
      Log::Warning("FG FSR: {} failed ({})", operation, uint32_t(result));
   return false;
}

void FindVersions(State& state)
{
   uint64_t count = 0;
   ffxQueryDescGetVersions query = {};
   query.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
   query.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
   query.device = state.device;
   query.outputCount = &count;
   if (api.query(nullptr, &query.header) != FFX_API_RETURN_OK || !count)
      return;
   std::vector<uint64_t> ids(count);
   std::vector<const char*> names(count);
   query.versionIds = ids.data();
   query.versionNames = names.data();
   if (api.query(nullptr, &query.header) != FFX_API_RETURN_OK)
      return;
   for (size_t i = 0; i < std::min<size_t>(count, names.size()); ++i)
   {
      const std::string_view name = names[i] ? names[i] : "";
      if (!state.analytical_version && name.contains("3.1."))
         state.analytical_version = ids[i];
      if (!state.ml_version && name.contains("4.0."))
         state.ml_version = ids[i];
   }
}

ffxReturnCode_t DispatchGeneration(ffxDispatchDescFrameGeneration* desc, void* user_context)
{
   Hooks::Scope::Guard scope;
#if DEVELOPMENT
   static std::atomic<uint32_t> traced = 0;
   if (traced.load(std::memory_order_relaxed) < 24 && traced.fetch_add(1, std::memory_order_relaxed) < 24)
      Log::Verbose("FG FSR: dispatch frame {}, generation context {}", desc->frameID, user_context);
#endif
   return api.dispatch(&user_context, &desc->header);
}

// FFX names fewer states than D3D12: none for one it can't name
std::optional<uint32_t> FindFfxState(D3D12_RESOURCE_STATES state)
{
   constexpr D3D12_RESOURCE_STATES SHADER_READ = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
   switch (state)
   {
   case D3D12_RESOURCE_STATE_COMMON: return FFX_API_RESOURCE_STATE_COMMON;
   case D3D12_RESOURCE_STATE_UNORDERED_ACCESS: return FFX_API_RESOURCE_STATE_UNORDERED_ACCESS;
   case D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE: return FFX_API_RESOURCE_STATE_COMPUTE_READ;
   case D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE: return FFX_API_RESOURCE_STATE_PIXEL_READ;
   case SHADER_READ: return FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ;
   case D3D12_RESOURCE_STATE_COPY_SOURCE: return FFX_API_RESOURCE_STATE_COPY_SRC;
   case D3D12_RESOURCE_STATE_COPY_DEST: return FFX_API_RESOURCE_STATE_COPY_DEST;
   case D3D12_RESOURCE_STATE_RENDER_TARGET: return FFX_API_RESOURCE_STATE_RENDER_TARGET;
   case D3D12_RESOURCE_STATE_DEPTH_WRITE: return FFX_API_RESOURCE_STATE_DEPTH_ATTACHMENT;
   default: return std::nullopt;
   }
}

// The resource with its state, null for a state FFX can't name
FfxApiResource FindFfxResource(ID3D12Resource* resource, D3D12_RESOURCE_STATES state)
{
   const std::optional<uint32_t> ffx_state = resource ? FindFfxState(state) : std::nullopt;
   ASSERT_ONCE_MSG(!resource || ffx_state, "An FSR-FG input is in a state FFX can't name: it's left out");
   return ffxApiGetResourceDX12(ffx_state ? resource : nullptr, ffx_state.value_or(FFX_API_RESOURCE_STATE_COMMON));
}

bool Configure(State& state, uint64_t frame_id, bool generate, ID3D12Resource* hudless = nullptr, D3D12_RESOURCE_STATES hudless_state = D3D12_RESOURCE_STATE_COMMON)
{
   if (!state.generation_context)
      return !generate;
   ffxConfigureDescFrameGeneration config = {};
   config.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
   config.swapChain = state.swapchain;
   config.frameGenerationEnabled = generate;
   config.frameGenerationCallback = generate ? &DispatchGeneration : nullptr;
   config.frameGenerationCallbackUserContext = generate ? state.generation_context : nullptr;
   config.HUDLessColor = FindFfxResource(hudless, hudless_state);
   config.generationRect = {0, 0, int32_t(state.desc.Width), int32_t(state.desc.Height)};
   config.frameID = frame_id;
   config.onlyPresentGenerated = generate && state.debug_view == DebugView::GeneratedOnly;
   switch (state.debug_view)
   {
   case DebugView::Overlay: config.flags = FFX_FRAMEGENERATION_FLAG_DRAW_DEBUG_VIEW; break;
   case DebugView::TearLines: config.flags = FFX_FRAMEGENERATION_FLAG_DRAW_DEBUG_TEAR_LINES; break;
   case DebugView::ResetIndicators: config.flags = FFX_FRAMEGENERATION_FLAG_DRAW_DEBUG_RESET_INDICATORS; break;
   case DebugView::PacingLines: config.flags = FFX_FRAMEGENERATION_FLAG_DRAW_DEBUG_PACING_LINES; break;
   default: break;
   }
   return Check(state, "frame configuration", api.configure(&state.generation_context, &config.header));
}

bool WaitForWork(State& state)
{
   if (state.swapchain_context)
   {
      ffxDispatchDescFrameGenerationSwapChainWaitForPresentsDX12 wait = {};
      wait.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_WAIT_FOR_PRESENTS_DX12;
      if (!Check(state, "waiting for presents", api.dispatch(&state.swapchain_context, &wait.header)))
         return false;
   }
   if (state.prepare_failed)
      return false;
   return !state.prepare_fence || SUCCEEDED(Display::D3D12::WaitForFence(state.prepare_fence.Get(), state.prepare_fence_value));
}

bool DestroyGenerationContext(State& state)
{
   if (!state.generation_context)
      return true;
   if (!WaitForWork(state) || !Configure(state, 0, false))
      return false;
   if (!Check(state, "destroying generation context", api.destroy(&state.generation_context, nullptr)))
      return false;
   state.generation_context = nullptr;
   return true;
}

bool CreateGenerationContext(State& state, uint64_t provider_version, uint32_t flags, Math::uint2 max_size)
{
   if (!DestroyGenerationContext(state))
      return false;

   ffxOverrideVersion version_override = {};
   version_override.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
   version_override.versionId = provider_version;
   ffxCreateBackendDX12Desc backend = {};
   backend.header = {FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12, &version_override.header};
   backend.device = state.device;
   ffxCreateContextDescFrameGenerationVersion version = {};
   version.header = {FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_VERSION, &backend.header};
   version.version = FFX_FRAMEGENERATION_VERSION;
   ffxCreateContextDescFrameGeneration desc = {};
   desc.header = {FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION, &version.header};
   desc.flags = flags;
   desc.maxRenderSize = {max_size.x, max_size.y};
   desc.displaySize = {state.desc.Width, state.desc.Height};
   desc.backBufferFormat = ffxApiGetSurfaceFormatDX12(state.desc.Format);
   if (!Check(state, "creating frame generation context", api.create(&state.generation_context, &desc.header, nullptr)))
      return false;
   state.max_render_size = max_size;
   state.context_flags = flags;
   state.active_version = provider_version;
   state.reset = true;
   ffxQueryGetProviderVersion provider = {};
   provider.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
   if (api.query(&state.generation_context, &provider.header) == FFX_API_RETURN_OK && provider.versionName)
      state.capabilities.version = provider.versionName;
   return true;
}

bool InitPrepareList(State& state)
{
   if (state.prepare_list)
      return true;
   for (auto& frame : state.prepare_frames)
      if (FAILED(state.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&frame.allocator))))
         return false;
   if (FAILED(state.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&state.prepare_fence))))
      return false;
   ComPtr<ID3D12GraphicsCommandList> command_list;
   if (FAILED(state.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, state.prepare_frames[0].allocator.Get(), nullptr, IID_PPV_ARGS(&command_list))) ||
      FAILED(command_list->Close()))
      return false;
   state.prepare_list = std::move(command_list);
   return true;
}

ID3D12Resource* FindHudless(const State& state, const FrameInputs& inputs)
{
   if (!inputs.hudless)
      return nullptr;
   const D3D12_RESOURCE_DESC desc = inputs.hudless->GetDesc();
   return desc.Width == state.desc.Width && desc.Height == state.desc.Height && desc.Format == state.desc.Format ? inputs.hudless : nullptr;
}

bool RegisterUi(State& state, ID3D12Resource* ui, D3D12_RESOURCE_STATES ui_state = D3D12_RESOURCE_STATE_COMMON)
{
   if (!ui && !state.ui)
      return true;
   ffxConfigureDescFrameGenerationSwapChainRegisterUiResourceDX12 config = {};
   config.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_REGISTERUIRESOURCE_DX12;
   config.uiResource = FindFfxResource(ui, ui_state);
   config.flags = FFX_FRAMEGENERATION_UI_COMPOSITION_FLAG_ENABLE_INTERNAL_UI_DOUBLE_BUFFERING;
   if (GetOptions().ui_premultiplied_alpha)
      config.flags |= FFX_FRAMEGENERATION_UI_COMPOSITION_FLAG_USE_PREMUL_ALPHA;
   if (!Check(state, "registering UI", api.configure(&state.swapchain_context, &config.header)))
      return false;
   state.ui = ui;
   return true;
}

void SetCamera(ffxDispatchDescFrameGenerationPrepareV2& prepare, const FrameConstants& frame)
{
   DirectX::XMFLOAT4X4 world_to_view;
   std::memcpy(&world_to_view, frame.world_to_view, sizeof(world_to_view));
   const DirectX::XMMATRIX view = DirectX::XMMatrixInverse(nullptr, DirectX::XMLoadFloat4x4(&world_to_view));
   const auto store = [](float (&out)[3], DirectX::FXMVECTOR value) {
      DirectX::XMFLOAT3 components;
      DirectX::XMStoreFloat3(&components, value);
      out[0] = components.x;
      out[1] = components.y;
      out[2] = components.z;
   };
   store(prepare.cameraPosition, view.r[3]);
   store(prepare.cameraRight, DirectX::XMVector3Normalize(view.r[0]));
   store(prepare.cameraUp, DirectX::XMVector3Normalize(view.r[1]));
   store(prepare.cameraForward, DirectX::XMVector3Normalize(view.r[2]));
}
} // namespace
#endif

std::optional<Capabilities> Load([[maybe_unused]] State& state, [[maybe_unused]] ID3D12Device* device)
{
#if defined(LUMA_USE_FSR_FG) && LUMA_USE_FSR_FG
   Hooks::Scope::Guard scope;
   if (!LoadApi())
      return std::nullopt;
   state.device = device;
   FindVersions(state);
   if (!state.analytical_version && !state.ml_version)
      return std::nullopt;
   state.capabilities.version = "FSR SDK 2.4.0";
   return state.capabilities;
#else
   return std::nullopt;
#endif
}

bool Unload([[maybe_unused]] State& state)
{
#if defined(LUMA_USE_FSR_FG) && LUMA_USE_FSR_FG
   Hooks::Scope::Guard scope;
   if (!Suspend(state))
      return false;
   if (state.swapchain_context && !Check(state, "destroying swapchain context", api.destroy(&state.swapchain_context, nullptr)))
      return false;
#endif
   state = {};
   return true;
}

std::expected<ComPtr<IDXGISwapChain1>, HRESULT> CreateSwapchain([[maybe_unused]] State& state, [[maybe_unused]] const SwapchainRequest& request)
{
#if defined(LUMA_USE_FSR_FG) && LUMA_USE_FSR_FG
   if (request.output)
      return std::unexpected(E_NOTIMPL);
   ffxCreateContextDescFrameGenerationSwapChainVersionDX12 version = {};
   version.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_VERSION_DX12;
   version.version = FFX_FRAMEGENERATION_SWAPCHAIN_DX12_VERSION;
   DXGI_SWAP_CHAIN_DESC1 desc = *request.desc;
   DXGI_SWAP_CHAIN_FULLSCREEN_DESC fullscreen = request.fullscreen_desc ? *request.fullscreen_desc : DXGI_SWAP_CHAIN_FULLSCREEN_DESC{};
   ComPtr<IDXGISwapChain4> swapchain;
   ffxCreateContextDescFrameGenerationSwapChainForHwndDX12 create = {};
   create.header = {FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_FOR_HWND_DX12, &version.header};
   create.swapchain = swapchain.GetAddressOf();
   create.hwnd = request.window;
   create.desc = &desc;
   create.fullscreenDesc = request.fullscreen_desc ? &fullscreen : nullptr;
   create.dxgiFactory = request.factory;
   create.gameQueue = request.queue;
   if (!Check(state, "creating swapchain", api.create(&state.swapchain_context, &create.header, nullptr)) || !swapchain)
      return std::unexpected(E_FAIL);
   state.swapchain = swapchain.Get();
   state.queue = request.queue;
   state.swapchain->GetDesc1(&state.desc);
   state.has_present_count = SUCCEEDED(state.swapchain->GetLastPresentCount(&state.last_present_count));
   return ComPtr<IDXGISwapChain1>(std::move(swapchain));
#else
   return std::unexpected(E_NOTIMPL);
#endif
}

bool TagFrame([[maybe_unused]] State& state, [[maybe_unused]] const Config& config, [[maybe_unused]] const FrameInputs& inputs,
   [[maybe_unused]] uint64_t frame_id)
{
#if defined(LUMA_USE_FSR_FG) && LUMA_USE_FSR_FG
   const FrameConstants& frame = inputs.constants;
   state.debug_view = config.debug_view;
   const uint64_t provider = frame.has_camera_matrices && state.ml_version ? state.ml_version : state.analytical_version;
   if (state.prepare_failed || !config.generate || !provider || frame.render_size.x <= 1 || frame.render_size.y <= 1)
   {
      Configure(state, frame_id, false);
      RegisterUi(state, nullptr);
      state.reset = true;
      return false;
   }
   if (!state.desc.Width && FAILED(state.swapchain->GetDesc1(&state.desc)))
      return false;

   uint32_t flags = 0;
   if (frame.inverted_depth)
      flags |= FFX_FRAMEGENERATION_ENABLE_DEPTH_INVERTED;
   if (frame.far_plane == FLT_MAX)
      flags |= FFX_FRAMEGENERATION_ENABLE_DEPTH_INFINITE;
   if (frame.mvs_jittered)
      flags |= FFX_FRAMEGENERATION_ENABLE_MOTION_VECTORS_JITTER_CANCELLATION;
   if (inputs.hdr)
      flags |= FFX_FRAMEGENERATION_ENABLE_HIGH_DYNAMIC_RANGE;
   // Luma's motion vectors are always rendered into the top-left render_size sub-rect in render-pixel units,
   // even when the backing texture is display-sized for dynamic resolution.
   const Math::uint2 max_size = {std::max(state.desc.Width, frame.render_size.x), std::max(state.desc.Height, frame.render_size.y)};
   if ((!state.generation_context || state.context_flags != flags || state.active_version != provider ||
          state.max_render_size.x < frame.render_size.x || state.max_render_size.y < frame.render_size.y) &&
      !CreateGenerationContext(state, provider, flags, max_size))
      return false;

   ID3D12GraphicsCommandList* command_list = inputs.command_list;
   State::PrepareFrame* native_frame = nullptr;
   if (!command_list)
   {
      if (!InitPrepareList(state))
         return false;
      native_frame = &state.prepare_frames[frame_id % state.prepare_frames.size()];
      if (FAILED(Display::D3D12::WaitForFence(state.prepare_fence.Get(), native_frame->fence_value)))
         return false;
      if (FAILED(native_frame->allocator->Reset()) || FAILED(state.prepare_list->Reset(native_frame->allocator.Get(), nullptr)))
         return false;
      command_list = state.prepare_list.Get();
   }

   ID3D12Resource* const hudless = FindHudless(state, inputs);
   ID3D12Resource* ui = inputs.ui;
   if (ui)
   {
      const D3D12_RESOURCE_DESC ui_desc = ui->GetDesc();
      if (ui_desc.Width != state.desc.Width || ui_desc.Height != state.desc.Height)
         ui = nullptr;
   }
   ffxDispatchDescFrameGenerationPrepareV2 prepare = {};
   prepare.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2;
   prepare.frameID = frame_id;
   prepare.commandList = command_list;
   prepare.renderSize = {frame.render_size.x, frame.render_size.y};
   prepare.jitterOffset = {frame.jitter_x, frame.jitter_y};
   prepare.motionVectorScale = {frame.mvs_scale.x, frame.mvs_scale.y};
   prepare.frameTimeDelta = std::max(0.1f, frame.time_delta * 1000.f);
   prepare.reset = frame.reset || state.reset;
   prepare.cameraNear = frame.near_plane;
   prepare.cameraFar = frame.far_plane;
   prepare.cameraFovAngleVertical = frame.vert_fov > 0.f ? frame.vert_fov : 1.0472f;
   prepare.viewSpaceToMetersFactor = 1.f;
   prepare.depth = FindFfxResource(inputs.depth, inputs.states.depth);
   prepare.motionVectors = FindFfxResource(inputs.motion_vectors, inputs.states.motion_vectors);
   SetCamera(prepare, frame);
   if (state.traced_frames++ < 4)
      Log::Verbose("FG FSR: configure/prepare {} ({}x{} -> {}x{}, format {}, depth {}, motion {}, HUD-less {}, UI {})",
         frame_id, frame.render_size.x, frame.render_size.y, state.desc.Width, state.desc.Height, int(state.desc.Format),
         static_cast<void*>(inputs.depth), static_cast<void*>(inputs.motion_vectors), static_cast<void*>(hudless), static_cast<void*>(ui));
   const bool prepared = RegisterUi(state, ui, inputs.states.ui) && Configure(state, frame_id, true, hudless, inputs.states.hudless) &&
      Check(state, "preparing frame", api.dispatch(&state.generation_context, &prepare.header));
   bool submitted = true;
   if (native_frame)
   {
      submitted = SUCCEEDED(command_list->Close());
      if (submitted && prepared)
      {
         native_frame->inputs = {ComPtr<ID3D12Resource>(inputs.depth), ComPtr<ID3D12Resource>(inputs.motion_vectors)};
         ID3D12CommandList* command_lists[] = {command_list};
         state.queue->ExecuteCommandLists(1, command_lists);
         const uint64_t value = state.prepare_fence_value + 1;
         submitted = SUCCEEDED(state.queue->Signal(state.prepare_fence.Get(), value));
         if (submitted)
         {
            native_frame->fence_value = value;
            state.prepare_fence_value = value;
         }
         else
         {
            state.prepare_failed = true;
            Log::Error("FG FSR: prepare submission could not be fenced, disabling command list reuse");
         }
      }
   }
   state.hudless = hudless;
   state.reset = !prepared || !submitted;
   if (state.reset)
      Configure(state, frame_id, false);
   return !state.reset;
#else
   return false;
#endif
}

bool Suspend([[maybe_unused]] State& state)
{
#if defined(LUMA_USE_FSR_FG) && LUMA_USE_FSR_FG
   if (state.generation_context ? !DestroyGenerationContext(state) : !WaitForWork(state))
      return false;
   if (state.swapchain_context && !RegisterUi(state, nullptr))
      return false;
   state.hudless.Reset();
   state.desc = {};
   state.has_present_count = false;
   state.reset = true;
#endif
   return true;
}

uint32_t GetPresentedFrames([[maybe_unused]] State& state)
{
#if defined(LUMA_USE_FSR_FG) && LUMA_USE_FSR_FG
   uint32_t count = 0;
   if (SUCCEEDED(state.swapchain->GetLastPresentCount(&count)))
   {
      const uint32_t presented = state.has_present_count ? count - state.last_present_count : 1;
      state.last_present_count = count;
      state.has_present_count = true;
      return presented;
   }
   state.has_present_count = false;
#endif
   return 1;
}
} // namespace FfxFg
} // namespace D3D12
} // namespace FG
} // namespace Effects
} // namespace Luma
