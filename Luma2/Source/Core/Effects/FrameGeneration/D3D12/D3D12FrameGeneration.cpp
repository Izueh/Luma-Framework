#include "Effects/FrameGeneration/D3D12/D3D12FrameGenerationModule.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string_view>
#include <variant>

#include <dxgi1_6.h>

#include "DeviceData/DeviceData.hpp"
#include "Effects/FrameGeneration/D3D12/D3D12FrameGenerationProviders.hpp"
#include "Hooks/D3D12/D3D12Lifetime.hpp"
#include "Hooks/HookScope.hpp"
#include "Hooks/ObjectLifetime.hpp"
#include "Log/Log.hpp"
#include "Resources/D3D12/D3D12ResourceDatabase.hpp"
#include "Resources/ResourceDatabase.hpp"

using Microsoft::WRL::ComPtr;

namespace Luma {
namespace Effects {
namespace FG {
namespace {

using D3D12::FrameInputs;
using D3D12::SwapchainRequest;

namespace ProviderAdapters = D3D12::Providers;
using Backend = ProviderAdapters::Backend;

// Swapchain release only flags the session. Unload outside that release, at EndReleasedSession, replacement, or device cleanup.
struct SwapchainWatch
{
   std::shared_ptr<std::atomic<bool>> released;
   bool sdk_holds_reference = false;
   Type type;

   ~SwapchainWatch()
   {
      if (released)
         released->store(true);
   }
};

struct Session
{
   Type type = Type::XeSSFG;
   Backend provider;
   IDXGISwapChain* swapchain = nullptr;
   std::shared_ptr<std::atomic<bool>> swapchain_released = std::make_shared<std::atomic<bool>>(false);
   bool output_supported = true;
   bool refresh_output = false;
   bool via_d3d11_proxy = false;
   uint64_t frame_id = 0;
   uint64_t frames_captured = 0;
   RuntimeInfo info;
};

// ---- Backends ----

bool Unload(Session& session)
{
   const bool closed = std::visit([](auto& provider) { return ProviderAdapters::Unload(provider); }, session.provider);
   if (!closed)
      Log::Error("FG: {} failed to close, keeping the session unavailable for replacement", GetTypeName(session.type));
   return closed;
}

// Construct and load only the selected provider and its required latency integration.
ProviderAdapters::SwapchainResult StartSession(Session& session, Type type, ID3D12Device* device, const SwapchainRequest& request)
{
   session.type = type;
   switch (type)
   {
   case Type::XeSSFG: session.provider.emplace<ProviderAdapters::XeSSProvider>(); break;
   case Type::DlssG: session.provider.emplace<ProviderAdapters::DlssProvider>(); break;
   case Type::FsrFg: session.provider.emplace<ProviderAdapters::FsrProvider>(); break;
   case Type::Count: return std::unexpected(E_INVALIDARG);
   }
   return std::visit([&](auto& provider) -> ProviderAdapters::SwapchainResult {
      if (!ProviderAdapters::Load(provider, device))
         return std::unexpected(E_NOINTERFACE);
      auto swapchain = ProviderAdapters::CreateSwapchain(provider, request);
      session.info.capabilities = ProviderAdapters::GetCapabilities(provider);
      return swapchain;
   },
      session.provider);
}

uint32_t GetVendorId(IDXGIFactory2* factory, ID3D12Device* device)
{
   ComPtr<IDXGIFactory4> factory4;
   ComPtr<IDXGIAdapter1> adapter;
   DXGI_ADAPTER_DESC1 desc = {};
   if (FAILED(factory->QueryInterface(IID_PPV_ARGS(&factory4))) || FAILED(factory4->EnumAdapterByLuid(device->GetAdapterLuid(), IID_PPV_ARGS(&adapter))) ||
      FAILED(adapter->GetDesc1(&desc)))
      return 0;
   return desc.VendorId;
}

// A present's inputs, held until the queue has passed that present: the provider's work reads them after the database lets them go
struct HeldInputs
{
   std::array<ComPtr<ID3D12Resource>, 5> resources;
   uint64_t fence_value = 0;
};

struct DeviceState
{
   // Guards session admission. The active provider may call back through DXGI.
   std::mutex mutex;
   ID3D12Device* device = nullptr; // Its own: the state goes with it
   bool released = false;
   bool transitioning = false;
   HRESULT completion = S_OK;
   FrameInputs pending_inputs;
   ComPtr<ID3D12Resource> composed_hudless;
   bool use_composed_hudless = false;
   std::deque<HeldInputs> held_inputs;
   // Signaled after each present of the session's queue
   ComPtr<ID3D12Fence> present_fence;
   uint64_t present_value = 0;
   std::optional<Session> session;

   // The D3D11 proxy's device has no release handler: its session goes with it
   ~DeviceState()
   {
      if (session)
         Unload(*session);
   }
};

// The device is pinned by the caller. Block session admission while an SDK can re-enter DXGI.
struct Transition
{
   DeviceState& state;
   std::unique_lock<std::mutex>& lock;

   Transition(DeviceState& target, std::unique_lock<std::mutex>& held) : state(target), lock(held)
   {
      state.transitioning = true;
      lock.unlock();
   }

   ~Transition()
   {
      lock.lock();
      if (state.released && state.session)
      {
         lock.unlock();
         if (Unload(*state.session))
            state.session.reset();
         lock.lock();
      }
      state.transitioning = false;
   }
};

bool CloseSession(DeviceState& state)
{
   if (state.session && !Unload(*state.session))
      return false;
   state.session.reset();
   return true;
}

// ---- Present inputs ----

// What the database has for this present (FindResource), for a provider reading it at present: written this frame, and not a game
// resource tagged by reference (its D3D12 state is known only on the list that tagged it). Held until the queue has passed the present.
void TakeInputs(DeviceState& state)
{
   constexpr std::array KEYS = {Resources::Database::Scene::DEPTH, Resources::Database::Scene::MOTION_VECTORS, Resources::Database::Fg::HUDLESS,
      Resources::Database::Fg::UI};
   FrameInputs& inputs = state.pending_inputs;
   const std::array<std::pair<ID3D12Resource**, D3D12_RESOURCE_STATES*>, KEYS.size()> outputs = {{{&inputs.depth, &inputs.states.depth},
      {&inputs.motion_vectors, &inputs.states.motion_vectors}, {&inputs.hudless, &inputs.states.hudless}, {&inputs.ui, &inputs.states.ui}}};
   const uint64_t completed = state.present_fence ? state.present_fence->GetCompletedValue() : 0;
   if (completed == UINT64_MAX)
      return;
   while (!state.held_inputs.empty() && state.held_inputs.front().fence_value <= completed)
      state.held_inputs.pop_front();
   HeldInputs held = {.fence_value = state.present_value + 1};
   for (size_t i = 0; i < KEYS.size(); i++)
   {
      const Resources::Database::D3D12::EntryResource found = Resources::Database::FindResource(state.device, KEYS[i]);
      if (!found.resource || !found.tagged || found.reference)
         continue;
      *outputs[i].first = found.resource.Get();
      *outputs[i].second = found.state;
      held.resources[i] = found.resource;
   }
   // Without a session nothing reads them after present
   if (state.session && std::ranges::any_of(held.resources, [](const ComPtr<ID3D12Resource>& resource) { return resource != nullptr; }))
      state.held_inputs.push_back(std::move(held));
}

DeviceState* FindState(ID3D12CommandQueue* queue)
{
   Hooks::Scope::Guard scope;
   ComPtr<ID3D12Device> device;
   if (!queue || FAILED(queue->GetDevice(IID_PPV_ARGS(&device))))
      return nullptr;
   return Hooks::Lifetime::GetState<DeviceState>(device.Get());
}

// ---- Present ----

void PublishInfo(const DeviceState& state)
{
   if (!state.session)
   {
      RuntimeInfo info = GetBaseRuntimeInfo();
      info.has_depth = state.pending_inputs.depth != nullptr;
      info.has_motion_vectors = state.pending_inputs.motion_vectors != nullptr;
      PublishRuntimeInfo(info);
      return;
   }
   PublishRuntimeInfo(state.session->info);
}

void BeginPresent(Session& session, const FrameInputs& inputs)
{
   const bool has_inputs = inputs.depth && inputs.motion_vectors;
   const bool enabled = ShouldGenerate() && MatchesSelection(session.type, GetProvider());
   if (std::exchange(session.refresh_output, false))
   {
      DXGI_SWAP_CHAIN_DESC desc = {};
      session.output_supported = SUCCEEDED(session.swapchain->GetDesc(&desc)) &&
         (desc.BufferDesc.Format != DXGI_FORMAT_R16G16B16A16_FLOAT || session.info.capabilities.supports_scrgb);
   }
   const bool requested = enabled && has_inputs && session.output_supported;
   const LowLatencyMode requested_mode = enabled ? GetLowLatencyMode() : LowLatencyMode::Off;
   const LowLatencyMode mode = requested ? std::max(requested_mode, LowLatencyMode::On) : requested_mode;
   // A provider switch or menu frame can have no captured inputs. Never recycle its Present token.
   session.frame_id = session.type == Type::FsrFg ? session.frame_id + 1 : std::max(session.frame_id + 1, inputs.constants.frame_index + 1);
   const Config config = {.generate = requested,
      .generated_frames = ClampGeneratedFrames(GetRequestedGeneratedFrames(), session.info.capabilities),
      .debug_view = GetDebugView(session.type)};
   const ProviderAdapters::FrameRequest frame = {
      .config = config,
      .inputs = inputs,
      .frame_id = session.frame_id,
      .low_latency = mode,
      .idle_reason = !enabled ? "frame generation is off" : !has_inputs ? "no depth or motion vectors captured"
         : !session.output_supported                                    ? "the output format isn't supported"
                                                                        : nullptr,
   };
   const bool generate = std::visit([&](auto& provider) { return ProviderAdapters::BeginFrame(provider, frame); }, session.provider);

   if (has_inputs)
      session.frames_captured++;
   RuntimeInfo& info = session.info;
   info = GetBaseRuntimeInfo();
   std::visit([&](const auto& provider) {
      info.capabilities = ProviderAdapters::GetCapabilities(provider);
      info.active_low_latency = provider.low_latency;
   },
      session.provider);
   info.active_provider = session.type;
   info.using_d3d12_proxy = session.via_d3d11_proxy;
   info.generating = generate;
   info.requested_multiplier = config.generated_frames + 1;
   info.output_supported = session.output_supported;
   info.has_depth = inputs.depth != nullptr;
   info.has_motion_vectors = inputs.motion_vectors != nullptr;
   info.has_hudless = inputs.hudless != nullptr;
   info.has_ui = inputs.ui != nullptr;
   info.frames_captured = session.frames_captured;
}

HRESULT EndPresent(Session& session, ID3D12CommandQueue* queue)
{
   const ProviderAdapters::PresentResult result = std::visit([&](auto& provider) { return ProviderAdapters::EndFrame(provider, session.frame_id); }, session.provider);
   session.info.presented_frames = result.frames;
   session.info.generating = session.info.generating && result.generating;
   session.info.sdk_presented_frames = result.sdk_frames;
   session.info.sdk_status = result.sdk_status;
   if (result.inputs_ready && result.inputs_value)
      return queue->Wait(result.inputs_ready, result.inputs_value);
   return S_OK;
}
} // namespace

void CreateDeviceObjects(ID3D12Device* device)
{
   if (IsNeeded())
      if (DeviceState* state = Hooks::Lifetime::SetState<DeviceState>(device))
         state->device = device;
}

void ReleaseDeviceObjects(ID3D12Device* device)
{
   DeviceState* state = Hooks::Lifetime::GetState<DeviceState>(device);
   if (!state)
      return;
   std::unique_lock lock(state->mutex);
   state->released = true;
   if (state->transitioning)
      return;
   state->transitioning = true;
   lock.unlock();
   if (!CloseSession(*state))
      return;
   state->pending_inputs = {};
   state->composed_hudless.Reset();
   state->held_inputs.clear();
   state->present_fence.Reset();
}

void SetComposedHudless(ID3D12Device* device, ID3D12Resource* hudless)
{
   if (!ShouldGenerate() || !device)
      return;
   DeviceState* state = Hooks::Lifetime::GetState<DeviceState>(device);
   if (!state)
      return;
   std::scoped_lock lock(state->mutex);
   if (!state->released && !state->transitioning && SUCCEEDED(state->completion) &&
      (!state->session || MatchesSelection(state->session->type, GetProvider())))
   {
      state->composed_hudless = hudless;
      state->use_composed_hudless = true;
   }
}

std::expected<ComPtr<IDXGISwapChain1>, HRESULT> D3D12::CreateSwapchain(const SwapchainRequest& request)
{
   if (!IsSelected())
      return std::unexpected(S_FALSE);
   if (!request.factory || !request.queue || !request.window || !request.desc)
      return std::unexpected(E_INVALIDARG);
   Hooks::Scope::Guard scope;
   ComPtr<ID3D12Device> device;
   if (FAILED(request.queue->GetDevice(IID_PPV_ARGS(&device))))
      return std::unexpected(E_INVALIDARG);
   // The D3D11 proxy's device is Luma's own: its state starts here
   DeviceState* state = Hooks::Lifetime::GetState<DeviceState>(device.Get());
   if (!state)
   {
      state = Hooks::Lifetime::GetOrCreateState<DeviceState>(device.Get(), [&device] {
         auto* created = new DeviceState();
         created->device = device.Get();
         return created;
      });
   }
   if (!state)
      return std::unexpected(E_FAIL);
   if (const HRESULT removed = device->GetDeviceRemovedReason(); FAILED(removed))
      return std::unexpected(removed);
   std::unique_lock lock(state->mutex);
   if (FAILED(state->completion))
      return std::unexpected(state->completion);
   if (state->released || state->transitioning || (state->session && !state->session->swapchain_released->load()))
      return std::unexpected(E_ACCESSDENIED);
   Transition transition(*state, lock);
   if (!CloseSession(*state))
      return std::unexpected(E_FAIL);
   if (const HRESULT removed = device->GetDeviceRemovedReason(); FAILED(removed))
      return std::unexpected(removed);
   if (request.desc->Format == DXGI_FORMAT_R16G16B16A16_FLOAT)
      return std::unexpected(DXGI_ERROR_UNSUPPORTED);
   HRESULT failure = DXGI_ERROR_UNSUPPORTED;
   for (const Type type : GetCandidates(GetProvider(), GetVendorId(request.factory, device.Get())))
   {
      Session session;
      session.via_d3d11_proxy = request.via_d3d11_proxy;
      std::expected<ComPtr<IDXGISwapChain1>, HRESULT> swapchain = StartSession(session, type, device.Get(), request);
      if (!swapchain)
      {
         if (!Unload(session))
         {
            session.swapchain_released->store(true);
            state->session = std::move(session);
            return std::unexpected(E_FAIL);
         }
         if (swapchain.error() != E_NOTIMPL)
         {
            failure = swapchain.error();
            Log::Info("FG: {} could not start (0x{:08X})", GetTypeName(type), uint32_t(swapchain.error()));
         }
         continue;
      }
      session.swapchain = swapchain->Get();
      // XeSS and FSR keep the swapchain alive until their session is destroyed.
      if (!Hooks::Lifetime::SetState<SwapchainWatch>(session.swapchain, session.swapchain_released, type != Type::DlssG, type))
      {
         if (!Unload(session))
         {
            session.swapchain_released->store(true);
            state->session = std::move(session);
            return std::unexpected(E_FAIL);
         }
         failure = E_FAIL;
         continue;
      }
      session.info = {.active_provider = type, .capabilities = session.info.capabilities};
      Log::Info("FG: {} started ({}, up to {}x)", GetTypeName(type), session.info.capabilities.version, session.info.capabilities.max_generated_frames + 1);
      state->session = std::move(session);
      return swapchain;
   }
   Log::Warning("FG: no {} backend could create the swapchain, presenting without frame generation", GetProvider() == Provider::Auto ? "available" : "selected");
   return std::unexpected(failure);
}

void D3D12::BeginPresent(ID3D12CommandQueue* queue, IDXGISwapChain* swapchain, const FrameInputs& inputs)
{
   DeviceState* state = FindState(queue);
   if (!state)
      return;
   std::unique_lock lock(state->mutex);
   if (state->released || state->transitioning || !state->session || state->session->swapchain_released->load() || state->session->swapchain != swapchain)
      return;
   Transition transition(*state, lock);
   BeginPresent(*state->session, inputs);
}

void D3D12::BeginPresent(ID3D12CommandQueue* queue, IDXGISwapChain* swapchain, bool hdr)
{
   DeviceState* state = FindState(queue);
   if (!state)
      return;
   std::unique_lock lock(state->mutex);
   if (state->released || state->transitioning || FAILED(state->completion) || !state->session || state->session->swapchain_released->load() || state->session->swapchain != swapchain)
      return;
   Transition transition(*state, lock);
   FrameInputs inputs = state->pending_inputs;
   inputs.hdr = hdr;
   // Display composition supplies the source tag in the actual swapchain's size and encoding.
   if (state->use_composed_hudless)
   {
      inputs.hudless = state->composed_hudless.Get();
      if (inputs.hudless)
      {
         const uint64_t value = state->present_value + 1;
         if (state->held_inputs.empty() || state->held_inputs.back().fence_value != value)
            state->held_inputs.push_back({.fence_value = value});
         state->held_inputs.back().resources.back() = inputs.hudless;
      }
      inputs.states.hudless = D3D12_RESOURCE_STATE_COMMON;
   }
   BeginPresent(*state->session, inputs);
   state->pending_inputs = {};
   state->composed_hudless.Reset();
   state->use_composed_hudless = false;
}

HRESULT D3D12::EndPresent(ID3D12CommandQueue* queue, IDXGISwapChain* swapchain)
{
   DeviceState* state = FindState(queue);
   if (!state)
      return S_FALSE;
   std::unique_lock lock(state->mutex);
   if (state->released || state->transitioning || (state->session && state->session->swapchain_released->load()))
      return S_FALSE;
   if (FAILED(state->completion))
      return state->completion;
   HRESULT result = S_OK;
   if (state->session && state->session->swapchain == swapchain)
   {
      Transition transition(*state, lock);
      Hooks::Scope::Guard scope;
      result = EndPresent(*state->session, queue);
      if (SUCCEEDED(result) && !state->session->via_d3d11_proxy)
      {
         if (!state->present_fence)
            result = state->device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&state->present_fence));
         if (SUCCEEDED(result))
            result = queue->Signal(state->present_fence.Get(), state->present_value + 1);
         if (SUCCEEDED(result))
            ++state->present_value;
      }
      if (FAILED(result))
      {
         state->completion = result;
         Log::Error("FG: input completion failed (0x{:08X})", uint32_t(result));
      }
   }
   if (!state->session || state->session->swapchain == swapchain)
      PublishInfo(*state);
   return result;
}

void UpdateAtPresent(ID3D12CommandQueue* queue, IDXGISwapChain* swapchain)
{
   DeviceState* state = FindState(queue);
   if (!state)
      return;
   std::scoped_lock lock(state->mutex);
   if (state->released || state->transitioning || (state->session && (state->session->swapchain_released->load() || state->session->swapchain != swapchain)))
      return;
   state->pending_inputs = {};
   state->composed_hudless.Reset();
   state->use_composed_hudless = false;
   if (const DeviceData* data = Devices::Find(state->device))
   {
      const FrameInfo frame = data->GetFrameInfo();
      state->pending_inputs.constants = BuildFrameConstants(frame.resolutions, frame.camera, frame.timing, GetMotionConventions());
   }
   if (ShouldGenerate() && SUCCEEDED(state->completion) && (!state->session || MatchesSelection(state->session->type, GetProvider())))
   {
      TakeInputs(*state);
      if (state->pending_inputs.depth || state->pending_inputs.motion_vectors)
         ReportMissingInputs(state->pending_inputs.depth != nullptr, state->pending_inputs.motion_vectors != nullptr);
   }
   if (!state->session)
   {
      PublishInfo(*state);
      state->pending_inputs = {};
   }
}

bool D3D12::SuspendSwapchain(ID3D12CommandQueue* queue, IDXGISwapChain* swapchain)
{
   DeviceState* state = FindState(queue);
   if (!state)
      return true;
   std::unique_lock lock(state->mutex);
   if (state->transitioning || state->released)
      return false;
   if (!state->session || state->session->swapchain != swapchain)
      return true;
   Transition transition(*state, lock);
   if (!std::visit([](auto& provider) { return ProviderAdapters::Suspend(provider); }, state->session->provider))
      return false;
   state->session->refresh_output = true;
   state->pending_inputs = {};
   state->composed_hudless.Reset();
   state->use_composed_hudless = false;
   return true;
}

bool D3D12::OwnsSwapchain(IDXGISwapChain* swapchain)
{
   return Hooks::Lifetime::GetState<SwapchainWatch>(swapchain) != nullptr;
}

std::optional<Type> D3D12::GetSwapchainType(IDXGISwapChain* swapchain)
{
   const auto* watch = Hooks::Lifetime::GetState<SwapchainWatch>(swapchain);
   return watch ? std::optional(watch->type) : std::nullopt;
}

void D3D12::NotifyGameSwapchainReleased(IDXGISwapChain* swapchain)
{
   if (const auto* watch = Hooks::Lifetime::GetState<SwapchainWatch>(swapchain); watch && watch->sdk_holds_reference)
      watch->released->store(true);
}

void D3D12::EndReleasedSession(ID3D12CommandQueue* queue)
{
   DeviceState* state = FindState(queue);
   if (!state)
      return;
   Hooks::Scope::Guard scope;
   std::unique_lock lock(state->mutex);
   if (state->transitioning || state->released || !state->session || !state->session->swapchain_released->load())
      return;
   Transition transition(*state, lock);
   CloseSession(*state);
}
} // namespace FG
} // namespace Effects
} // namespace Luma
