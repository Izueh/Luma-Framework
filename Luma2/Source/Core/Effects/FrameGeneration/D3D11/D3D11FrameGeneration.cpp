#include "Effects/FrameGeneration/D3D11/D3D11FrameGenerationModule.hpp"

#include <mutex>

#include <wrl/client.h>

#include "DeviceData/DeviceData.hpp"
#include "Display/D3D11/D3D12Interop.hpp"
#include "Display/D3D11/D3D12SwapchainProxy.hpp"
#include "Effects/FrameGeneration/D3D12/D3D12FrameGenerationModule.hpp"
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
   FrameConstants constants;
};

DeviceState* FindState(ID3D11Device* device)
{
   return device ? Hooks::Lifetime::GetState<DeviceState>(device) : nullptr;
}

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
   D3D12Interop::SharedTexture& target = interop.textures[size_t(slot)];
   if (!D3D12Interop::UpdateSharedTextureFrom(interop, target, source))
      return false;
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
   return D3D12::CreateSwapchain({.factory = factory, .queue = queue, .window = hwnd, .desc = desc, .via_d3d11_proxy = true});
}

void BeginPresent(ID3D11Device* device, ID3D12CommandQueue* queue, IDXGISwapChain* swapchain, ID3D12GraphicsCommandList* command_list, bool hdr)
{
   DeviceState* state = FindState(device);
   if (!state)
      return;
   std::unique_lock lock(state->mutex);
   D3D12Interop::Context* interop = D3D12Interop::Find(device);
   if (state->released || !interop || !interop->initialized)
      return;
   const ComPtr<ID3D12Resource> depth = GetShared(*interop, TextureSlot::Depth, state->captured_depth);
   const ComPtr<ID3D12Resource> motion = GetShared(*interop, TextureSlot::MotionVectors, state->captured_mvs);
   const ComPtr<ID3D12Resource> hudless = GetShared(*interop, TextureSlot::FgHudless, state->captured_hudless);
   const ComPtr<ID3D12Resource> ui = GetShared(*interop, TextureSlot::FgUi, state->captured_ui);
   const auto constants = state->constants;
   lock.unlock();
   D3D12::BeginPresent(queue, swapchain, {
                                            .command_list = command_list,
                                            .constants = constants,
                                            .depth = depth.Get(),
                                            .motion_vectors = motion.Get(),
                                            .hudless = hudless.Get(),
                                            .ui = ui.Get(),
                                            .hdr = hdr,
                                         });
}

HRESULT EndPresent(ID3D11Device*, ID3D12CommandQueue* queue, IDXGISwapChain* swapchain)
{
   return D3D12::EndPresent(queue, swapchain);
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

void SetComposedHudless(ID3D11DeviceContext* context, ID3D11Resource* hudless)
{
   if (!ShouldGenerate() || !context)
      return;
   const ContextDevice found = FindState(context);
   if (!found.state)
      return;
   std::scoped_lock lock(found.state->mutex);
   found.state->captured_hudless = false;
   D3D12Interop::Context* interop = found.state->released ? nullptr : GetInterop(found.device.Get());
   if (interop && CopyToShared(*interop, TextureSlot::FgHudless, context, hudless))
      found.state->captured_hudless = true;
}

void UpdateAtPresent(ID3D11Device* device, ID3D11DeviceContext* context, bool attached, bool mirror)
{
   DeviceState* state = FindState(device);
   if (!state)
      return;
   std::scoped_lock lock(state->mutex);
   if (state->released)
      return;
   state->captured_depth = false;
   state->captured_mvs = false;
   state->captured_hudless = false;
   state->captured_ui = false;
   // Tags preserve the TAA inputs; interop only transports the current frame to the proxy's device.
   if (attached && ShouldGenerate() && context)
   {
      if (D3D12Interop::Context* interop = GetInterop(device))
      {
         // Written this frame: an untagged texture of Luma's is an older frame's
         const auto get = [device](uint64_t key) {
            const Resources::Database::D3D11::EntryResource found = Resources::Database::FindResource(device, key);
            return found.tagged ? found.resource : nullptr;
         };
         const auto depth = get(Resources::Database::Scene::DEPTH);
         const auto motion_vectors = get(Resources::Database::Scene::MOTION_VECTORS);
         if (depth || motion_vectors)
            ReportMissingInputs(depth != nullptr, motion_vectors != nullptr);
         state->captured_depth = D3D12Interop::CopyInput(*interop, TextureSlot::Depth, context, depth.Get());
         state->captured_mvs = D3D12Interop::CopyInput(*interop, TextureSlot::MotionVectors, context, motion_vectors.Get());
         // Mirror supplies the final size and encoding once, after composition.
         if (!mirror)
            state->captured_hudless = CopyToShared(*interop, TextureSlot::FgHudless, context, get(Resources::Database::Fg::HUDLESS).Get());
         state->captured_ui = CopyToShared(*interop, TextureSlot::FgUi, context, get(Resources::Database::Fg::UI).Get());
      }
   }
   if (const DeviceData* data = Devices::Find(device))
   {
      const FrameInfo frame = data->GetFrameInfo();
      state->constants = BuildFrameConstants(frame.resolutions, frame.camera, frame.timing, GetMotionConventions());
   }
   // Without the D3D12 swapchain (frame generation off, or not moved to it yet) no Present of its runs: the status comes from here
   if (!attached)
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
