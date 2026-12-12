#include "Effects/FrameGeneration/D3D12/D3D12FrameGeneration.hpp"

#include <algorithm>
#include <atomic>
#include <memory>
#include <mutex>
#include <variant>

#include <dxgi1_6.h>

#include "Common/Api.hpp"
#include "DeviceData/DeviceData.hpp"
#include "Effects/FrameGeneration/D3D12/D3D12DlssG.hpp"
#include "Effects/FrameGeneration/D3D12/D3D12FfxFg.hpp"
#include "Effects/FrameGeneration/D3D12/D3D12Reflex.hpp"
#include "Effects/FrameGeneration/D3D12/D3D12XeLL.hpp"
#include "Effects/FrameGeneration/D3D12/D3D12XeSSFG.hpp"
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
namespace DlssG = D3D12::DlssG;
namespace FfxFg = D3D12::FfxFg;
namespace Reflex = D3D12::Reflex;
namespace XeLL = D3D12::XeLL;
namespace XeSSFG = D3D12::XeSSFG;
using D3D12::FrameInputs;
using D3D12::SwapchainRequest;

// One alternative per backend and per low latency library, all with the same functions (Load, Unload...)
using Backend = std::variant<std::monostate, XeSSFG::State, DlssG::State, FfxFg::State>;
using LowLatency = std::variant<std::monostate, XeLL::State, Reflex::State>;

// Set on the swapchain a backend created. Its release only flags the session: the backend is unloaded outside the swapchain's own
// release, at the next swapchain creation or with the device.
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
   Backend backend;
   LowLatency low_latency;
   IDXGISwapChain* swapchain = nullptr;
   std::shared_ptr<std::atomic<bool>> swapchain_released = std::make_shared<std::atomic<bool>>(false);
   bool output_supported = true;
   bool refresh_output = false;
   bool via_d3d11_proxy = false;
   uint64_t frame_id = 0;
   uint64_t frames_captured = 0;
   RuntimeInfo info;
};

// Backends
std::optional<LowLatencyType> GetLowLatencyType(const LowLatency& low_latency)
{
   return std::visit(Overloaded{
                        [](const std::monostate&) -> std::optional<LowLatencyType> { return std::nullopt; },
                        [](const XeLL::State&) -> std::optional<LowLatencyType> { return LowLatencyType::XeLL; },
                        [](const Reflex::State&) -> std::optional<LowLatencyType> { return LowLatencyType::Reflex; },
                     },
      low_latency);
}

void Unload(Session& session)
{
   std::visit(Overloaded{[](std::monostate&) {}, [](XeSSFG::State& state) { XeSSFG::Unload(state); },
                 [](DlssG::State& state) { DlssG::Unload(state); }, [](FfxFg::State& state) { FfxFg::Unload(state); }},
      session.backend);
   if (auto* state = std::get_if<XeLL::State>(&session.low_latency))
      XeLL::Unload(*state);
   else if (auto* reflex = std::get_if<Reflex::State>(&session.low_latency))
      Reflex::Unload(*reflex);
}

// The backend `type` on `device`, with the low latency library it requires, and its swapchain
std::expected<ComPtr<IDXGISwapChain1>, HRESULT> StartSession(Session& session, Type type, ID3D12Device* device, const SwapchainRequest& request)
{
   session.type = type;
   switch (type)
   {
   case Type::XeSSFG:
   {
      XeLL::State& xell = session.low_latency.emplace<XeLL::State>();
      XeSSFG::State& xess_fg = session.backend.emplace<XeSSFG::State>();
      const std::optional<Capabilities> capabilities = XeSSFG::Load(xess_fg, device);
      if (!capabilities || !XeLL::Load(xell, device))
         return std::unexpected(E_NOINTERFACE);
      session.info.capabilities = *capabilities;
      return XeSSFG::CreateSwapchain(xess_fg, request, xell.context);
   }
   case Type::DlssG:
   {
      DlssG::State& dlss_g = session.backend.emplace<DlssG::State>();
      if (!DlssG::Load(dlss_g, device) || !Reflex::Load(session.low_latency.emplace<Reflex::State>()))
         return std::unexpected(E_NOINTERFACE);
      auto swapchain = DlssG::CreateSwapchain(dlss_g, request);
      session.info.capabilities = dlss_g.capabilities;
      return swapchain;
   }
   case Type::FsrFg:
   {
      FfxFg::State& fsr_fg = session.backend.emplace<FfxFg::State>();
      const std::optional<Capabilities> capabilities = FfxFg::Load(fsr_fg, device);
      if (!capabilities)
         return std::unexpected(E_NOINTERFACE);
      session.info.capabilities = *capabilities;
      return FfxFg::CreateSwapchain(fsr_fg, request);
   }
   case Type::Count: break;
   }
   return std::unexpected(E_INVALIDARG);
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

struct SnapshotTexture
{
   Hooks::Lifetime::D3D12::RetainedObject object;
   D3D12_RESOURCE_DESC desc = {};
};

struct DeviceState
{
   // Lock order: after the D3D11 FG state's (a D3D11 game's BeginPresent), never before another
   std::mutex mutex;
   bool released = false;
   SnapshotTexture depth;
   SnapshotTexture motion_vectors;
   SnapshotTexture hudless;
   SnapshotTexture ui;
   bool captured_depth = false;
   bool captured_mvs = false;
   bool captured_hudless = false;
   bool captured_ui = false;
   // Display composition's (SetComposedHudless), for one present
   ComPtr<ID3D12Resource> composed_hudless;
   bool dynamic_resolution = false;
   FrameConstants pending_constants;
   std::optional<Session> session;

   // The D3D11 proxy's device has no release handler: its session goes with it
   ~DeviceState()
   {
      if (session)
         Unload(*session);
   }
};

// Snapshots
ID3D12Resource* EnsureSnapshot(ID3D12Device* device, ID3D12GraphicsCommandList* command_list, SnapshotTexture& slot, ID3D12Resource* source)
{
   const D3D12_RESOURCE_DESC source_desc = source->GetDesc();
   if (!slot.object.object || slot.desc.Width != source_desc.Width || slot.desc.Height != source_desc.Height || slot.desc.Format != source_desc.Format)
   {
      D3D12_RESOURCE_DESC desc = source_desc;
      desc.MipLevels = 1;
      desc.DepthOrArraySize = 1;
      desc.Flags = D3D12_RESOURCE_FLAG_NONE;
      const D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_DEFAULT};
      ComPtr<ID3D12Resource> created;
      // COMMON between frames: the copy promotes it to COPY_DEST, and CopySnapshot puts it back (a texture doesn't decay from a write state)
      if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&created))))
         return nullptr;
      slot.desc = desc;
      Hooks::Lifetime::D3D12::Replace(slot.object, std::move(created));
   }
   return static_cast<ID3D12Resource*>(Hooks::Lifetime::D3D12::Reference(command_list, slot.object));
}

bool CopySnapshot(ID3D12Device* device, ID3D12GraphicsCommandList* command_list, SnapshotTexture& slot, ID3D12Resource* source, D3D12_RESOURCE_STATES state)
{
   if (!source)
      return false;
   Hooks::Scope::Guard scope;
   ID3D12Resource* destination = EnsureSnapshot(device, command_list, slot, source);
   if (!destination)
      return false;
   const bool transition = state != D3D12_RESOURCE_STATE_COPY_SOURCE;
   D3D12_RESOURCE_BARRIER barrier = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION};
   barrier.Transition = {source, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, state, D3D12_RESOURCE_STATE_COPY_SOURCE};
   if (transition)
      command_list->ResourceBarrier(1, &barrier);
   command_list->CopyResource(destination, source);
   std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
   // The backends are told the snapshot is in COMMON
   D3D12_RESOURCE_BARRIER after[2] = {{.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION}, barrier};
   after[0].Transition = {destination, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON};
   command_list->ResourceBarrier(transition ? 2 : 1, after);
   return true;
}

struct ListDevice
{
   ComPtr<ID3D12Device> device;
   DeviceState* state = nullptr;
};

ListDevice FindState(ID3D12GraphicsCommandList* command_list)
{
   Hooks::Scope::Guard scope;
   ListDevice found;
   if (SUCCEEDED(command_list->GetDevice(IID_PPV_ARGS(&found.device))))
      found.state = Hooks::Lifetime::GetState<DeviceState>(found.device.Get());
   return found;
}

DeviceState* FindState(ID3D12CommandQueue* queue)
{
   Hooks::Scope::Guard scope;
   ComPtr<ID3D12Device> device;
   if (!queue || FAILED(queue->GetDevice(IID_PPV_ARGS(&device))))
      return nullptr;
   return Hooks::Lifetime::GetState<DeviceState>(device.Get());
}

// Present
void PublishInfo(const DeviceState& state)
{
   if (!state.session)
   {
      RuntimeInfo info = GetBaseRuntimeInfo();
      info.has_depth = state.captured_depth;
      info.has_motion_vectors = state.captured_mvs;
      PublishRuntimeInfo(info);
      return;
   }
   PublishRuntimeInfo(state.session->info);
}

void BeginPresent(Session& session, const FrameInputs& inputs)
{
   const bool has_inputs = inputs.depth && inputs.motion_vectors;
   const bool enabled = ShouldGenerate();
   if (std::exchange(session.refresh_output, false))
   {
      DXGI_SWAP_CHAIN_DESC desc = {};
      session.output_supported = SUCCEEDED(session.swapchain->GetDesc(&desc)) &&
         (desc.BufferDesc.Format != DXGI_FORMAT_R16G16B16A16_FLOAT || session.info.capabilities.supports_scrgb);
   }
   bool generate = enabled && has_inputs && session.output_supported;
   const LowLatencyMode requested_mode = enabled ? GetLowLatencyMode() : LowLatencyMode::Off;
   const LowLatencyMode mode = generate ? std::max(requested_mode, LowLatencyMode::On) : requested_mode;
   session.frame_id = inputs.constants.frame_index + 1;
   if (auto* xell = std::get_if<XeLL::State>(&session.low_latency))
      XeLL::SetMode(*xell, mode);
   auto* reflex = std::get_if<Reflex::State>(&session.low_latency);
   const bool reflex_failed = reflex && !Reflex::SetMode(*reflex, mode);
   if (reflex_failed)
      generate = false;
   const Config config = {.generate = generate,
      .generated_frames = ClampGeneratedFrames(GetRequestedGeneratedFrames(), session.info.capabilities),
      .debug_view = GetDebugView(session.type)};
   std::visit(Overloaded{[](std::monostate&) {},
                 [&](XeSSFG::State& state) {
                    XeSSFG::Configure(state, config);
                    if (generate)
                       XeSSFG::TagFrame(state, inputs, session.frame_id);
                 },
                 [&](DlssG::State& state) {
                    FrameInputs tags = generate ? inputs : FrameInputs{};
                    const bool tagged = DlssG::TagFrame(state, *reflex, tags, session.frame_id);
                    // The first reason wins: TagFrame's only when nothing before it stopped generation
                    if (!enabled)
                       state.idle_reason = "frame generation is off";
                    else if (!has_inputs)
                       state.idle_reason = "no depth or motion vectors captured";
                    else if (!session.output_supported)
                       state.idle_reason = "the output format isn't supported";
                    else if (reflex_failed)
                       state.idle_reason = "Reflex couldn't be turned on";
                    generate = tagged && generate;
                    if (!DlssG::Configure(state, {.generate = generate, .generated_frames = config.generated_frames, .debug_view = config.debug_view}))
                    {
                       DlssG::Suspend(state);
                       state.idle_reason = "slDLSSGSetOptions failed";
                       generate = false;
                    }
                 },
                 [&](FfxFg::State& state) { generate = FfxFg::TagFrame(state, config, inputs, session.frame_id); }},
      session.backend);
   std::visit(Overloaded{[](std::monostate&) {}, [&](XeLL::State& state) { XeLL::MarkPresentStart(state, session.frame_id); },
                 [&](Reflex::State& state) { Reflex::MarkPresentStart(state, session.frame_id); }},
      session.low_latency);

   if (has_inputs)
      session.frames_captured++;
   RuntimeInfo& info = session.info;
   const Capabilities capabilities = info.capabilities;
   info = GetBaseRuntimeInfo();
   info.capabilities = capabilities;
   if (const auto* state = std::get_if<FfxFg::State>(&session.backend))
      info.capabilities = state->capabilities;
   info.active_type = session.type;
   info.active_low_latency = GetLowLatencyType(session.low_latency);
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

void EndPresent(Session& session)
{
   std::visit(Overloaded{[](std::monostate&) {}, [&](XeLL::State& state) { XeLL::MarkPresentEnd(state, session.frame_id); },
                 [&](Reflex::State& state) { Reflex::MarkPresentEnd(state, session.frame_id); }},
      session.low_latency);
   session.info.presented_frames = std::visit(
      Overloaded{[](std::monostate&) { return 1u; }, [](XeSSFG::State& state) { return XeSSFG::GetPresentedFrames(state); },
         [&](DlssG::State& state) {
            const auto status = DlssG::GetPresentStatus(state);
            DlssG::LogGenerating(state, status);
            // False while the window isn't focused too: DLSS-G pauses then (Streamline's choice, not a failure)
            session.info.generating = session.info.generating && status && status->frames > 1 && status->status == 0;
            if (!status)
               return 1u;
            session.info.sdk_presented_frames = status->frames;
            session.info.sdk_status = status->status;
            return std::max(1u, status->frames);
         },
         [](FfxFg::State& state) { return FfxFg::GetPresentedFrames(state); }},
      session.backend);
   std::visit(Overloaded{[](std::monostate&) {}, [&](XeLL::State& state) { XeLL::Sleep(state, session.frame_id + 1); },
                 [&](Reflex::State& state) { Reflex::Sleep(state, session.frame_id + 1); }},
      session.low_latency);
}
} // namespace

void CreateDeviceObjects(ID3D12Device* device)
{
   if (IsNeeded())
      Hooks::Lifetime::SetState<DeviceState>(device);
}

void ReleaseDeviceObjects(ID3D12Device* device)
{
   DeviceState* state = Hooks::Lifetime::GetState<DeviceState>(device);
   if (!state)
      return;
   std::scoped_lock lock(state->mutex);
   state->released = true;
   Hooks::Lifetime::D3D12::Replace(state->depth.object, nullptr);
   Hooks::Lifetime::D3D12::Replace(state->motion_vectors.object, nullptr);
   Hooks::Lifetime::D3D12::Replace(state->hudless.object, nullptr);
   Hooks::Lifetime::D3D12::Replace(state->ui.object, nullptr);
   if (state->session)
      Unload(*state->session);
   state->session.reset();
}

void CaptureInputs(ID3D12GraphicsCommandList* command_list, bool dynamic_resolution)
{
   if (!ShouldGenerate() || !command_list)
      return;
   ID3D12Resource* const depth = Resources::Database::D3D12::ReferenceResource(command_list, Resources::Database::Scene::DEPTH);
   ID3D12Resource* const motion_vectors = Resources::Database::D3D12::ReferenceResource(command_list, Resources::Database::Scene::MOTION_VECTORS);
   if (!depth || !motion_vectors)
      return;
   constexpr D3D12_RESOURCE_STATES depth_state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
   constexpr D3D12_RESOURCE_STATES mv_state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
   const ListDevice found = FindState(command_list);
   if (!found.state)
      return;
   DeviceState& state = *found.state;
   std::scoped_lock lock(state.mutex);
   if (state.released)
      return;
   state.captured_depth = CopySnapshot(found.device.Get(), command_list, state.depth, depth, depth_state);
   state.captured_mvs = CopySnapshot(found.device.Get(), command_list, state.motion_vectors, motion_vectors, mv_state);
   state.dynamic_resolution = dynamic_resolution;
}

void CaptureHudless(ID3D12GraphicsCommandList* command_list, ID3D12Resource* hudless, D3D12_RESOURCE_STATES hudless_state, ID3D12Resource* ui,
   D3D12_RESOURCE_STATES ui_state)
{
   if (!ShouldGenerate() || !command_list)
      return;
   const ListDevice found = FindState(command_list);
   if (!found.state)
      return;
   DeviceState& state = *found.state;
   std::scoped_lock lock(state.mutex);
   if (state.released)
      return;
   state.captured_hudless = CopySnapshot(found.device.Get(), command_list, state.hudless, hudless, hudless_state);
   state.captured_ui = CopySnapshot(found.device.Get(), command_list, state.ui, ui, ui_state);
}

void SetComposedHudless(ID3D12Device* device, ID3D12Resource* hudless)
{
   if (!ShouldGenerate() || !device)
      return;
   DeviceState* state = Hooks::Lifetime::GetState<DeviceState>(device);
   if (!state)
      return;
   std::scoped_lock lock(state->mutex);
   if (!state->released)
      state->composed_hudless = hudless;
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
   const bool via_d3d11_proxy = !state;
   if (!state)
      state = Hooks::Lifetime::SetState<DeviceState>(device.Get());
   if (!state)
      return std::unexpected(E_FAIL);
   std::scoped_lock lock(state->mutex);
   if (state->released)
      return std::unexpected(E_FAIL);
   if (state->session)
   {
      // One swapchain at a time: flip model allows one per window, and each backend presents its own
      if (!state->session->swapchain_released->load())
         return std::unexpected(E_ACCESSDENIED);
      Unload(*state->session);
      state->session.reset();
   }

   if (request.desc->Format == DXGI_FORMAT_R16G16B16A16_FLOAT)
      return std::unexpected(DXGI_ERROR_UNSUPPORTED);
   HRESULT failure = DXGI_ERROR_UNSUPPORTED;
   for (const Type type : GetCandidates(GetProvider(), GetVendorId(request.factory, device.Get())))
   {
      Session session;
      session.via_d3d11_proxy = via_d3d11_proxy;
      std::expected<ComPtr<IDXGISwapChain1>, HRESULT> swapchain = StartSession(session, type, device.Get(), request);
      if (!swapchain)
      {
         Unload(session);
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
         Unload(session);
         failure = E_FAIL;
         continue;
      }
      session.info = {.active_type = type, .capabilities = session.info.capabilities};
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
   std::scoped_lock lock(state->mutex);
   if (state->released || !state->session || state->session->swapchain != swapchain)
      return;
   BeginPresent(*state->session, inputs);
}

void D3D12::BeginPresent(ID3D12CommandQueue* queue, IDXGISwapChain* swapchain, bool hdr)
{
   DeviceState* state = FindState(queue);
   if (!state)
      return;
   std::scoped_lock lock(state->mutex);
   if (state->released || !state->session || state->session->swapchain != swapchain)
      return;
   const auto get = [](bool captured, SnapshotTexture& slot) { return captured ? static_cast<ID3D12Resource*>(slot.object.object.Get()) : nullptr; };
   BeginPresent(*state->session, {
                                    .constants = state->pending_constants,
                                    .depth = get(state->captured_depth, state->depth),
                                    .motion_vectors = get(state->captured_mvs, state->motion_vectors),
                                    .hudless = state->captured_hudless ? get(true, state->hudless) : state->composed_hudless.Get(),
                                    .ui = get(state->captured_ui, state->ui),
                                    .hdr = hdr,
                                 });
   state->captured_depth = false;
   state->captured_mvs = false;
   state->captured_hudless = false;
   state->captured_ui = false;
   state->composed_hudless.Reset();
   state->dynamic_resolution = false;
}

void D3D12::EndPresent(ID3D12CommandQueue* queue, IDXGISwapChain* swapchain)
{
   DeviceState* state = FindState(queue);
   if (!state)
      return;
   std::scoped_lock lock(state->mutex);
   if (state->released)
      return;
   if (state->session && state->session->swapchain == swapchain)
      EndPresent(*state->session);
   if (!state->session || state->session->swapchain == swapchain)
      PublishInfo(*state);
}

void UpdateAtPresent(ID3D12Device* device, IDXGISwapChain* swapchain)
{
   DeviceState* state = Hooks::Lifetime::GetState<DeviceState>(device);
   if (!state)
      return;
   std::scoped_lock lock(state->mutex);
   if (state->released)
      return;
   if (state->session && state->session->swapchain == swapchain)
   {
      if (const DeviceData* data = Devices::Find(device))
      {
         const FrameInfo frame = data->GetFrameInfo();
         state->pending_constants = BuildFrameConstants(frame.resolutions, frame.camera, frame.timing, GetMotionConventions());
      }
      state->pending_constants.dynamic_resolution = state->dynamic_resolution;
      return;
   }
   if (!state->session)
      PublishInfo(*state);
   else
      return;
   state->captured_depth = false;
   state->captured_mvs = false;
   state->captured_hudless = false;
   state->captured_ui = false;
}

void D3D12::SuspendSwapchain(ID3D12CommandQueue* queue, IDXGISwapChain* swapchain)
{
   DeviceState* state = FindState(queue);
   if (!state)
      return;
   std::scoped_lock lock(state->mutex);
   if (!state->session || state->session->swapchain != swapchain)
      return;
   std::visit(Overloaded{[](std::monostate&) {}, [](XeSSFG::State& backend) { XeSSFG::Configure(backend, {}); }, [](DlssG::State& backend) { DlssG::Suspend(backend); },
                 [](FfxFg::State& backend) { FfxFg::Suspend(backend); }},
      state->session->backend);
   state->session->refresh_output = true;
   state->captured_depth = false;
   state->captured_mvs = false;
   state->captured_hudless = false;
   state->captured_ui = false;
   state->composed_hudless.Reset();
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
} // namespace FG
} // namespace Effects
} // namespace Luma
