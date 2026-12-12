#include "Effects/FrameGeneration/D3D11/D3D11FrameGeneration.hpp"

#include <mutex>

#include <wrl/client.h>

#include "DeviceData/DeviceData.hpp"
#include "Display/D3D11/D3D12Interop.hpp"
#include "Display/D3D11/D3D12SwapchainProxy.hpp"
#include "Effects/FrameGeneration/D3D12/D3D12FrameGeneration.hpp"
#include "Hooks/HookScope.hpp"
#include "Hooks/ObjectLifetime.hpp"
#include "Resources/D3D11/D3D11ResourceDatabase.hpp"
#include "Resources/ResourceDatabase.hpp"

using Microsoft::WRL::ComPtr;

namespace Luma {
namespace Effects {
namespace FG {
namespace {
namespace D3D12Interop = Display::D3D11::D3D12Interop;
namespace D3D12Proxy = Display::D3D11::D3D12SwapchainProxy;
using D3D12Interop::TextureSlot;

// What this frame copied into the textures shared with the proxy's D3D12 device
struct DeviceState
{
   // Lock order: then the D3D12 session's (BeginPresent)
   std::mutex mutex;
   bool released = false;
   bool captured_depth = false;
   bool captured_mvs = false;
   bool captured_hudless = false;
   bool captured_ui = false;
   bool dynamic_resolution = false;
   FrameConstants constants;
};

DeviceState* FindState(ID3D11Device* device)
{
   return device ? Hooks::Lifetime::GetState<DeviceState>(device) : nullptr;
}

// A context's device, and its state
struct ContextDevice
{
   ComPtr<ID3D11Device> device;
   DeviceState* state = nullptr;
};

ContextDevice FindState(ID3D11DeviceContext* context)
{
   ContextDevice found;
   context->GetDevice(&found.device);
   found.state = FindState(found.device.Get());
   return found;
}

D3D12Interop::Context* GetInterop(ID3D11Device* device)
{
   D3D12Interop::Context* interop = D3D12Interop::GetOrCreate(device);
   return interop && D3D12Interop::Init(*interop, device) ? interop : nullptr;
}

bool CopyToShared(D3D12Interop::Context& interop, TextureSlot slot, ID3D11DeviceContext* context, ID3D11Resource* source)
{
   if (!source)
      return false;
   const bool is_depth = slot == TextureSlot::FgDepth;
   D3D12Interop::SharedTexture& target = interop.textures[size_t(slot)];
   if (!D3D12Interop::UpdateSharedTextureFrom(interop, target, source, {.is_depth = is_depth, .unordered_access = is_depth}))
      return false;
   if (is_depth)
      return D3D12Interop::CopyDepth(interop, target, context, source);
   Hooks::Scope::Guard scope;
   context->CopyResource(target.resource_11.Get(), source);
   return true;
}

ID3D12Resource* GetShared(D3D12Interop::Context& interop, TextureSlot slot, bool captured)
{
   return captured ? interop.textures[size_t(slot)].resource_12.Get() : nullptr;
}

std::expected<ComPtr<IDXGISwapChain1>, HRESULT> CreateSwapchain(ID3D11Device*, IDXGIFactory4* factory, ID3D12CommandQueue* queue, HWND hwnd,
   const DXGI_SWAP_CHAIN_DESC1* desc)
{
   return D3D12::CreateSwapchain({.factory = factory, .queue = queue, .window = hwnd, .desc = desc});
}

void BeginPresent(ID3D11Device* device, ID3D12CommandQueue* queue, IDXGISwapChain* swapchain, ID3D12GraphicsCommandList* command_list, bool hdr)
{
   DeviceState* state = FindState(device);
   if (!state)
      return;
   std::scoped_lock lock(state->mutex);
   D3D12Interop::Context* interop = D3D12Interop::Find(device);
   if (state->released || !interop || !interop->initialized)
      return;
   D3D12::BeginPresent(queue, swapchain, {
                                            .command_list = command_list,
                                            .constants = state->constants,
                                            .depth = GetShared(*interop, TextureSlot::FgDepth, state->captured_depth),
                                            .motion_vectors = GetShared(*interop, TextureSlot::FgMotionVectors, state->captured_mvs),
                                            .hudless = GetShared(*interop, TextureSlot::FgHudless, state->captured_hudless),
                                            .ui = GetShared(*interop, TextureSlot::FgUi, state->captured_ui),
                                            .hdr = hdr,
                                         });
}

void EndPresent(ID3D11Device* device, ID3D12CommandQueue* queue, IDXGISwapChain* swapchain)
{
   D3D12::EndPresent(queue, swapchain);
   DeviceState* state = FindState(device);
   if (!state)
      return;
   std::scoped_lock lock(state->mutex);
   state->captured_depth = false;
   state->captured_mvs = false;
   state->captured_hudless = false;
   state->captured_ui = false;
   state->dynamic_resolution = false;
}
} // namespace

void CreateDeviceObjects(ID3D11Device* device)
{
   if (!IsNeeded())
      return;
   Hooks::Lifetime::SetState<DeviceState>(device);
   D3D12Proxy::SetSwapchainCreateHook(&CreateSwapchain);
   D3D12Proxy::SetPresentHooks(&BeginPresent, &EndPresent);
   D3D12Proxy::SetLifetimeHooks(&D3D12::SuspendSwapchain, &D3D12::NotifyGameSwapchainReleased);
}

void ReleaseDeviceObjects(ID3D11Device* device)
{
   if (DeviceState* state = FindState(device))
   {
      std::scoped_lock lock(state->mutex);
      state->released = true;
      if (const D3D12Interop::Context* interop = D3D12Interop::Find(device); interop && interop->initialized)
         ReleaseDeviceObjects(interop->device_12.Get());
   }
}

void CaptureInputs(ID3D11DeviceContext* context, bool dynamic_resolution)
{
   if (!ShouldGenerate() || !context)
      return;
   const ContextDevice found = FindState(context);
   if (!found.state)
      return;
   ID3D11Resource* const depth = Resources::Database::GetResource(found.device.Get(), Resources::Database::Scene::DEPTH);
   ID3D11Resource* const motion_vectors = Resources::Database::GetResource(found.device.Get(), Resources::Database::Scene::MOTION_VECTORS);
   if (!depth || !motion_vectors)
      return;
   DeviceState* state = found.state;
   std::scoped_lock lock(state->mutex);
   D3D12Interop::Context* interop = state->released ? nullptr : GetInterop(found.device.Get());
   if (!interop)
      return;
   state->captured_depth = CopyToShared(*interop, TextureSlot::FgDepth, context, depth);
   state->captured_mvs = CopyToShared(*interop, TextureSlot::FgMotionVectors, context, motion_vectors);
   state->dynamic_resolution = dynamic_resolution;
}

void CaptureHudless(ID3D11DeviceContext* context, ID3D11Resource* hudless, ID3D11Resource* ui)
{
   if (!ShouldGenerate() || !context)
      return;
   const ContextDevice found = FindState(context);
   if (!found.state)
      return;
   DeviceState* state = found.state;
   std::scoped_lock lock(state->mutex);
   D3D12Interop::Context* interop = state->released ? nullptr : GetInterop(found.device.Get());
   if (!interop)
      return;
   state->captured_hudless = CopyToShared(*interop, TextureSlot::FgHudless, context, hudless);
   // Display composition's hudless comes without a UI: one captured or tagged this frame stays
   if (ui)
      state->captured_ui = CopyToShared(*interop, TextureSlot::FgUi, context, ui);
}

void UpdateAtPresent(ID3D11Device* device, ID3D11DeviceContext* context)
{
   DeviceState* state = FindState(device);
   if (!state)
      return;
   std::scoped_lock lock(state->mutex);
   if (state->released)
      return;
   // Optional inputs a mod tagged in the resource database. Its "fg_hudless" is in the game's encoding and size: display composition
   // composes it for FG after this (Display::Swapchain::Compose, Game::Effects::FG::MarkHudlessDrawn).
   if (ShouldGenerate() && context)
   {
      if (D3D12Interop::Context* interop = GetInterop(device))
      {
         const auto capture = [&](bool& captured, TextureSlot slot, uint64_t key) {
            if (!captured)
               captured = CopyToShared(*interop, slot, context, Resources::Database::GetResource(device, key));
         };
         capture(state->captured_ui, TextureSlot::FgUi, Resources::Database::Fg::UI);
      }
   }
   if (const DeviceData* data = Devices::Find(device))
   {
      const FrameInfo frame = data->GetFrameInfo();
      state->constants = BuildFrameConstants(frame.resolutions, frame.camera, frame.timing, GetMotionConventions());
   }
   state->constants.dynamic_resolution = state->dynamic_resolution;
   // Without the proxy no Present of its runs: the status comes from here
   if (!WantsD3D12Proxy())
   {
      RuntimeInfo info = GetBaseRuntimeInfo();
      info.has_depth = state->captured_depth;
      info.has_motion_vectors = state->captured_mvs;
      PublishRuntimeInfo(info);
      state->captured_depth = false;
      state->captured_mvs = false;
      state->captured_hudless = false;
      state->captured_ui = false;
   }
}
} // namespace FG
} // namespace Effects
} // namespace Luma
