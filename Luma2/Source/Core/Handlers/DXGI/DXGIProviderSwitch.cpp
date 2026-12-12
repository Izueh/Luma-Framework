#include "Handlers/DXGI/DXGIHandlers.hpp"

#include <algorithm>
#include <mutex>
#include <unordered_map>

#include <d3d12.h>
#include <wrl/client.h>

#include "Display/D3D11/D3D12SwapchainProxy.hpp"
#include "Display/DXGI/DXGISwapchain.hpp"
#include "Effects/FrameGeneration/D3D12/D3D12FrameGenerationModule.hpp"
#include "Effects/FrameGeneration/FrameGenerationModule.hpp"
#include "Hooks/DXGI/DXGIHooks.hpp"
#include "Hooks/DXGI/DXGISwapchainProxy.hpp"
#include "Hooks/HookScope.hpp"
#include "Log/Log.hpp"
#include "Trace/Performance.hpp"
#include "UI/DXGI/DXGIOverlay.hpp"
#include "Validation/D3D12/D3D12Validation.hpp"

using Microsoft::WRL::ComPtr;

namespace Luma {
namespace Handlers {
namespace {

// What a game-facing proxy's swapchain was made for
struct ProxySwitch
{
   Effects::FG::Provider processed = Effects::FG::Provider::Off;
   // The provider of its frame generation swapchain, Off for a plain one
   Effects::FG::Provider resident = Effects::FG::Provider::Off;
   bool supported = false;
};

// Lock order: never held with another lock, nor across a DXGI or FG call
std::mutex mutex;
std::unordered_map<const void*, ProxySwitch> proxies;

std::optional<ProxySwitch> Find(const void* proxy)
{
   std::scoped_lock lock(mutex);
   const auto it = proxies.find(proxy);
   return it != proxies.end() ? std::optional(it->second) : std::nullopt;
}

struct Outcome
{
   std::optional<int32_t> error;
   // The provider of the swapchain now presenting, when it was replaced
   std::optional<Effects::FG::Provider> resident;
   // This swapchain can't be replaced live any more
   bool unsupported = false;
};

// The selection is handled: not asked again until it changes, and published for the overlay
void Complete(const void* proxy, Effects::FG::Provider selected, const Outcome& outcome = {})
{
   bool supported = false;
   {
      std::scoped_lock lock(mutex);
      const auto it = proxies.find(proxy);
      if (it == proxies.end())
         return;
      it->second.processed = selected;
      if (outcome.resident)
         it->second.resident = *outcome.resident;
      if (outcome.unsupported)
         it->second.supported = false;
      supported = it->second.supported;
   }
   Effects::FG::PublishProviderSwitch(selected, supported, outcome.error);
}

// The IDXGISwapChain version the game was given, through `version`
bool HasInterfaceVersion(IDXGISwapChain* swapchain, uint32_t version)
{
   ComPtr<IUnknown> unknown;
   switch (version)
   {
   case 0: return true;
   case 1: return SUCCEEDED(swapchain->QueryInterface(__uuidof(IDXGISwapChain1), &unknown));
   case 2: return SUCCEEDED(swapchain->QueryInterface(__uuidof(IDXGISwapChain2), &unknown));
   case 3: return SUCCEEDED(swapchain->QueryInterface(__uuidof(IDXGISwapChain3), &unknown));
   default: return SUCCEEDED(swapchain->QueryInterface(__uuidof(IDXGISwapChain4), &unknown));
   }
}

namespace D3D11Proxy = Display::D3D11::D3D12SwapchainProxy;

// A D3D11 game presents frame generation through Luma's own D3D12 swapchain on its window (D3D12SwapchainProxy), its own on a hidden one
bool IsD3D11Proxied(IDXGISwapChain* real)
{
   return D3D11Proxy::IsProxied(real);
}

// The swapchain frame generation presents through for `real`, null for none: the real one when it's the provider's (D3D12), else Luma's
// D3D12 swapchain behind a D3D11 one
IDXGISwapChain* FindFrameGenerationSwapchain(IDXGISwapChain* real, bool real_generates)
{
   return real_generates ? real : D3D11Proxy::GetFrameGenerationSwapchain(real);
}

// Before anything is released: the provider presents without generating first, or its interpolation is left waiting. False until it has
// (asked again at the next present).
bool DrainFrameGeneration(IDXGISwapChain* real)
{
   if (IsD3D11Proxied(real))
   {
      IDXGISwapChain* const fg_swapchain = D3D11Proxy::GetFrameGenerationSwapchain(real);
      return !fg_swapchain || Effects::FG::D3D12::DrainForSwitch(D3D11Proxy::GetQueue(real), fg_swapchain);
   }
   ID3D12CommandQueue* const queue = FindSwapchainQueue(real);
   return !queue || Effects::FG::D3D12::DrainForSwitch(queue, real);
}

// Off keeps a provider attached, to resume at once. Not a D3D11 game's D3D12 swapchain, which costs a copy every frame: the game's swapchain
// goes back to its window, when it can be replaced.
bool ReleasesWhenOff(IDXGISwapChain* real)
{
   return IsD3D11Proxied(real) && Display::Swapchain::DXGI::CanReplaceRealSwapchain(real);
}

// What both APIs share: whether the selection needs another swapchain, from the one frame generation presents through now (`fg_swapchain`,
// null for none). When it doesn't, the selection is handled.
bool NeedsNewSwapchain(const void* proxy, IDXGISwapChain* fg_swapchain, bool releases_when_off)
{
   const std::optional<ProxySwitch> state = Find(proxy);
   if (!state)
      return false;
   const Effects::FG::Provider selected = Effects::FG::GetProvider();
   if (!state->supported)
   {
      std::scoped_lock lock(mutex);
      if (const auto it = proxies.find(proxy); it != proxies.end())
         it->second.processed = selected;
      return false;
   }
   if (!Effects::FG::IsSelected())
   {
      if (releases_when_off)
         return true;
      Complete(proxy, selected);
      return false;
   }
   if (fg_swapchain && selected == state->resident)
   {
      Complete(proxy, selected);
      return false;
   }
   // The running backend is one the new choice would pick anyway
   if (const std::optional<Effects::FG::Type> resident_type = fg_swapchain ? Effects::FG::D3D12::GetSwapchainType(fg_swapchain) : std::nullopt;
      resident_type && selected != Effects::FG::Provider::Auto && std::ranges::contains(Effects::FG::GetCandidates(selected, 0), *resident_type))
   {
      Complete(proxy, selected);
      return false;
   }
   return true;
}

// The swapchain frame generation presents through stops being used: the device can't have been removed by the old provider's work
std::optional<HRESULT> FindDeviceRemoved(ID3D12Device* device)
{
   if (const HRESULT removed = device ? device->GetDeviceRemovedReason() : S_OK; FAILED(removed))
   {
      Log::Error("FG: the GPU device was removed (0x{:08X}) while the old provider stopped: no provider is started", uint32_t(removed));
      Validation::D3D12::ReportDeviceRemoved(device);
      return removed;
   }
   return std::nullopt;
}

// A D3D11 swapchain's D3D12 one goes, and the provider's session with it: the game's window is free for another swapchain
void DetachD3D12Presenter(IDXGISwapChain* real)
{
   ID3D12CommandQueue* const queue = D3D11Proxy::GetQueue(real);
   D3D11Proxy::Detach(real);
   if (queue)
      Effects::FG::D3D12::EndReleasedSession(queue);
}

std::expected<SwapchainReplacement, HRESULT> Prepare(IDXGISwapChain* swapchain, const SwapchainBinding& binding)
{
   const bool overlay_has_real_buffers = binding.overlay_has_real_buffers;
   const uint32_t interface_version = binding.interface_version;
   const bool idle = binding.through_reshade ? Hooks::DXGI::IsLastPresentDone(swapchain) : Hooks::DXGI::IsPresentIdle(swapchain);
   if (!idle || Display::Swapchain::DXGI::HasComposedEarly(swapchain))
      return std::unexpected(DXGI_ERROR_WAS_STILL_DRAWING);
   if (!DrainFrameGeneration(swapchain))
      return std::unexpected(DXGI_ERROR_WAS_STILL_DRAWING);
   SwapchainReplacement replacement;
   replacement.interface_version = interface_version;
   ComPtr<IDXGISwapChain1> chain;
   BOOL fullscreen = FALSE;
   replacement.queue = FindSwapchainQueue(swapchain);
   const bool has_presenter = replacement.queue ? SUCCEEDED(replacement.queue->GetDevice(IID_PPV_ARGS(&replacement.device)))
                                                : SUCCEEDED(swapchain->GetDevice(IID_PPV_ARGS(&replacement.device_11)));
   if (!has_presenter || FAILED(swapchain->QueryInterface(IID_PPV_ARGS(&chain))) || FAILED(chain->GetHwnd(&replacement.window)) ||
      FAILED(chain->GetDesc1(&replacement.desc)) || FAILED(chain->GetFullscreenState(&fullscreen, nullptr)) || !replacement.window ||
      replacement.desc.Stereo || replacement.desc.SampleDesc.Count != 1 || FAILED(chain->GetRestrictToOutput(&replacement.output)))
      return std::unexpected(DXGI_ERROR_UNSUPPORTED);
   // A D3D11 swapchain on its hidden window: the game's is where Luma's D3D12 swapchain presents
   replacement.window = D3D11Proxy::GetGameWindow(replacement.window);
   // Exclusive fullscreen can't move to another swapchain: the switch waits until the game is windowed again
   if (fullscreen)
      return std::unexpected(DXGI_ERROR_NOT_CURRENTLY_AVAILABLE);
   const std::optional<UINT> game_flags = Hooks::DXGI::GetGameFlags(swapchain);
   if (!game_flags)
      return std::unexpected(DXGI_ERROR_UNSUPPORTED);
   const UINT real_flags = replacement.desc.Flags;
   // An SDK can add its own waitable object. A plain replacement only needs the game's requested flag.
   if (!(*game_flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT))
      replacement.desc.Flags &= ~DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
   if (const HRESULT hr = Hooks::DXGI::CreateFactory1Direct(IID_PPV_ARGS(&replacement.factory)); FAILED(hr))
      return std::unexpected(hr);
   if (ComPtr<IDXGISwapChain2> chain2; SUCCEEDED(chain.As(&chain2)))
   {
      UINT latency = 0;
      if (SUCCEEDED(chain2->GetMaximumFrameLatency(&latency)))
         replacement.frame_latency = latency;
   }
   replacement.game_view = Hooks::DXGI::RetainGameView(swapchain);
   if (!replacement.game_view)
      return std::unexpected(DXGI_ERROR_UNSUPPORTED);
   replacement.display_state = Display::Swapchain::DXGI::RetainMirrorState(swapchain);
   if (!replacement.display_state)
      return std::unexpected(E_FAIL);

   // The composition fence covers its own work. Also retire submissions made after it, including overlay draws. D3D11 keeps what the
   // GPU still uses alive itself.
   if (replacement.queue)
   {
      ComPtr<ID3D12Fence> fence;
      if (const HRESULT hr = replacement.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)); FAILED(hr))
         return std::unexpected(hr);
      if (const HRESULT hr = replacement.queue->Signal(fence.Get(), 1); FAILED(hr))
         return std::unexpected(hr);
      if (const HRESULT hr = fence->SetEventOnCompletion(1, nullptr); FAILED(hr))
         return std::unexpected(hr);
   }
   // Neither needs undoing if what follows fails: generation resumes at the next present as after a resize, and the overlay attaches again
   SuspendFrameGeneration(swapchain);
   UI::DXGI::DetachFromSwapchain(swapchain);
   if (overlay_has_real_buffers)
   {
      // Let Present hooks release their real back buffers through their usual resize path before dropping the chain.
      const DXGI_SWAP_CHAIN_DESC1& desc = replacement.desc;
      if (const HRESULT hr = Hooks::SwapchainProxy::ResizeBuffers(swapchain, desc.BufferCount, desc.Width, desc.Height, desc.Format, real_flags);
         FAILED(hr))
         return std::unexpected(hr);
   }
   return replacement;
}

// The swapchain itself on `window`: the provider's (`by_provider`, a D3D12 game's), else plain
std::expected<ComPtr<IDXGISwapChain1>, HRESULT> CreateChain(const SwapchainReplacement& replacement, HWND window, bool by_provider)
{
   ComPtr<IDXGISwapChain1> chain;
   if (by_provider)
   {
      const Effects::FG::D3D12::SwapchainRequest request = {
         .factory = replacement.factory.Get(), .queue = replacement.queue.Get(), .window = window, .desc = &replacement.desc, .output = replacement.output.Get()};
      auto created = Effects::FG::D3D12::CreateSwapchain(request);
      if (!created)
         return std::unexpected(FAILED(created.error()) ? created.error() : E_FAIL);
      return std::move(*created);
   }
   IUnknown* const creator = replacement.queue ? static_cast<IUnknown*>(replacement.queue.Get()) : replacement.device_11.Get();
   if (const HRESULT hr = Hooks::DXGI::CreateSwapChainForHwndDirect(replacement.factory.Get(), creator, window, &replacement.desc, nullptr,
          replacement.output.Get(), &chain);
      FAILED(hr))
      return std::unexpected(hr);
   return chain;
}

// The replacement, made the game's: with frame generation, the provider's (D3D12), or the game's D3D11 swapchain on a hidden window with
// Luma's D3D12 swapchain on the game's. Without, a plain one on the game's window.
std::expected<ComPtr<IDXGISwapChain>, HRESULT> Create(const SwapchainReplacement& replacement, bool frame_generation)
{
   const bool d3d11 = replacement.device_11 != nullptr;
   const bool by_provider = frame_generation && !d3d11;
   const HWND hidden = frame_generation && d3d11 ? D3D11Proxy::CreateHiddenWindow(replacement.window) : nullptr;
   if (frame_generation && d3d11 && !hidden)
      return std::unexpected(E_FAIL);
   std::expected<ComPtr<IDXGISwapChain1>, HRESULT> chain = CreateChain(replacement, hidden ? hidden : replacement.window, by_provider);
   if (!chain)
   {
      D3D11Proxy::DestroyHiddenWindow(hidden);
      return std::unexpected(chain.error());
   }

   ComPtr<IDXGISwapChain> base;
   HRESULT error = S_OK;
   // The D3D12 swapchain's state owns the hidden window once attached
   bool attached = false;
   IUnknown* const creator = d3d11 ? static_cast<IUnknown*>(replacement.device_11.Get()) : replacement.queue.Get();
   // The proxy answers the game with the first swapchain's interfaces, through the replacement's
   if (FAILED(chain->As(&base)) || !HasInterfaceVersion(base.Get(), replacement.interface_version))
      error = E_NOINTERFACE;
   else if (!Display::Swapchain::DXGI::AttachMirrorState(base.Get(), replacement.display_state.Get()) ||
      !Hooks::DXGI::AdoptReplacement(base.Get(), creator, replacement.game_view.Get(), by_provider))
      error = E_FAIL;
   else if (hidden)
   {
      attached = Display::Swapchain::DXGI::AttachD3D12Presenter(base.Get(), hidden);
      // Without frame generation the D3D12 swapchain would only cost a copy every frame: a plain D3D11 one on the game's window instead
      if (!attached || !D3D11Proxy::GetFrameGenerationSwapchain(base.Get()))
         error = E_FAIL;
   }
   if (SUCCEEDED(error))
      return base;
   if (by_provider && base)
      NotifyFrameGenerationSwapchainReleased(base.Get());
   if (attached)
      DetachD3D12Presenter(base.Get());
   base.Reset();
   chain->Reset();
   if (!attached)
      D3D11Proxy::DestroyHiddenWindow(hidden);
   return std::unexpected(error);
}
} // namespace

void OnSwapchainProxyCreated(const void* proxy, IDXGISwapChain* real, bool frame_generation)
{
   // Here, not in the decision to wrap, which a frame generation swapchain skips: ReShade's view and output switches follow it
   {
      Hooks::Scope::Guard scope;
      Display::Swapchain::DXGI::MarkWrapped(real);
   }
   if (!Effects::FG::IsNeeded())
      return;
   const Effects::FG::Provider selected = Effects::FG::GetProvider();
   bool supported = false;
   bool generating = false;
   {
      Hooks::Scope::Guard scope;
      // A D3D11 game's D3D12 swapchain changes provider in place, even when the game's swapchain can't be replaced
      supported = Display::Swapchain::DXGI::CanReplaceRealSwapchain(real) || IsD3D11Proxied(real);
      generating = FindFrameGenerationSwapchain(real, frame_generation) != nullptr;
   }
   // A plain swapchain with a provider selected (created plain to be replaced, or its provider failed): the first present switches to it
   const Effects::FG::Provider resident = generating ? selected : Effects::FG::Provider::Off;
   {
      std::scoped_lock lock(mutex);
      proxies[proxy] = {.processed = resident, .resident = resident, .supported = supported};
   }
   if (supported)
      Effects::FG::PublishProviderSwitch(resident, true);
}

void OnSwapchainProxyReleased(const void* proxy)
{
   bool supported = false;
   {
      std::scoped_lock lock(mutex);
      const auto it = proxies.find(proxy);
      if (it == proxies.end())
         return;
      supported = it->second.supported;
      proxies.erase(it);
   }
   if (supported)
      Effects::FG::PublishProviderSwitch(Effects::FG::GetProvider(), false);
}

bool OnRealSwapchainExposed(const void* proxy)
{
   Effects::FG::Provider processed = Effects::FG::Provider::Off;
   {
      std::scoped_lock lock(mutex);
      const auto it = proxies.find(proxy);
      if (it == proxies.end() || !it->second.supported)
         return false;
      it->second.supported = false;
      processed = it->second.processed;
   }
   Effects::FG::PublishProviderSwitch(processed, false);
   return true;
}

bool WantsSwapchainReplacement(const void* proxy)
{
   if (!Effects::FG::IsNeeded())
      return false;
   const std::optional<ProxySwitch> state = Find(proxy);
   return state && state->processed != Effects::FG::GetProvider();
}

std::optional<SwapchainReplacement> PrepareSwapchainReplacement(const void* proxy, const SwapchainBinding& binding)
{
   const Effects::FG::Provider selected = Effects::FG::GetProvider();
   if (!binding.real)
   {
      std::scoped_lock lock(mutex);
      if (const auto it = proxies.find(proxy); it != proxies.end())
         it->second.processed = selected;
      return std::nullopt;
   }
   Hooks::Scope::Guard scope;
   if (!NeedsNewSwapchain(proxy, FindFrameGenerationSwapchain(binding.real, binding.frame_generation), ReleasesWhenOff(binding.real)))
      return std::nullopt;
   if (!Display::Swapchain::DXGI::CanReplaceRealSwapchain(binding.real))
   {
      Complete(proxy, selected, {.unsupported = true});
      return std::nullopt;
   }
   std::expected<SwapchainReplacement, HRESULT> prepared = Prepare(binding.real, binding);
   if (!prepared)
   {
      // Asked again at the next present
      if (prepared.error() == DXGI_ERROR_WAS_STILL_DRAWING)
         return std::nullopt;
      if (prepared.error() == DXGI_ERROR_NOT_CURRENTLY_AVAILABLE)
      {
         Effects::FG::PublishSwitchWaiting();
         return std::nullopt;
      }
      Complete(proxy, selected, {.error = prepared.error(), .unsupported = prepared.error() == DXGI_ERROR_UNSUPPORTED});
      return std::nullopt;
   }
   return std::move(*prepared);
}

bool SwitchProviderInPlace(const void* proxy, IDXGISwapChain* real)
{
   Hooks::Scope::Guard scope;
   // Turning frame generation off moves the game's swapchain back to its window: a replacement
   if (!real || !IsD3D11Proxied(real) || !Effects::FG::IsSelected())
      return false;
   if (!NeedsNewSwapchain(proxy, D3D11Proxy::GetFrameGenerationSwapchain(real), ReleasesWhenOff(real)))
      return true;
   if (!DrainFrameGeneration(real))
      return true;
   ID3D12CommandQueue* const queue = D3D11Proxy::GetQueue(real);
   if (!queue)
      return true;
   const Effects::FG::Provider selected = Effects::FG::GetProvider();
   ComPtr<ID3D12Device> device;
   queue->GetDevice(IID_PPV_ARGS(&device));
   if (const std::optional<HRESULT> removed = FindDeviceRemoved(device.Get()))
   {
      Complete(proxy, selected, {.error = *removed});
      return true;
   }
   Effects::FG::PublishRuntimeInfo(Effects::FG::GetBaseRuntimeInfo());
   const std::expected<bool, HRESULT> recreated = D3D11Proxy::Recreate(real);
   if (!recreated)
   {
      Log::Error("FG: the D3D12 swapchain couldn't be created again (0x{:08X}): the game isn't shown until a restart", uint32_t(recreated.error()));
      Complete(proxy, selected, {.error = recreated.error(), .resident = Effects::FG::Provider::Off, .unsupported = true});
      return true;
   }
   if (!*recreated)
      Log::Warning("FG: the selected provider didn't start: the D3D12 swapchain presents without frame generation");
   Complete(proxy, selected, {.resident = *recreated ? selected : Effects::FG::Provider::Off});
   Trace::Performance::Reset();
   return true;
}

void ReleasingRealSwapchain(IDXGISwapChain* real)
{
   Hooks::Scope::Guard scope;
   if (real && IsD3D11Proxied(real))
      DetachD3D12Presenter(real);
}

std::expected<ReplacedSwapchain, HRESULT> ReplaceSwapchain(const void* proxy, const SwapchainReplacement& replacement)
{
   Hooks::Scope::Guard scope;
   const Effects::FG::Provider selected = Effects::FG::GetProvider();
   // The old provider's teardown can be where the GPU hangs: no SDK is given a removed device, some dereference what it failed to create
   if (const std::optional<HRESULT> removed = FindDeviceRemoved(replacement.device.Get()))
   {
      Complete(proxy, selected, {.error = *removed});
      return std::unexpected(*removed);
   }
   // D3D11 destroys a released swapchain at the next flush: until then it holds its window
   if (replacement.device_11)
   {
      ComPtr<ID3D11DeviceContext> context;
      replacement.device_11->GetImmediateContext(&context);
      context->Flush();
   }
   Effects::FG::PublishRuntimeInfo(Effects::FG::GetBaseRuntimeInfo());
   // Only a D3D12 proxy's swapchain is the provider's: a D3D11 one stays the game's own
   const bool real_generates = !replacement.device_11;
   std::optional<HRESULT> fg_result;
   if (Effects::FG::IsSelected())
   {
      std::expected<ComPtr<IDXGISwapChain>, HRESULT> created = Create(replacement, true);
      if (created)
      {
         Complete(proxy, selected, {.resident = selected});
         return ReplacedSwapchain{.swapchain = std::move(*created), .frame_generation = real_generates};
      }
      fg_result = created.error();
      Log::Warning("FG: live provider switch failed (0x{:08X}); restoring plain Mirror output", uint32_t(*fg_result));
   }
   std::expected<ComPtr<IDXGISwapChain>, HRESULT> plain = Create(replacement, false);
   if (!plain)
   {
      Log::Error("FG: plain Mirror output could not be restored (0x{:08X})", uint32_t(plain.error()));
      Complete(proxy, selected, {.error = plain.error()});
      return std::unexpected(plain.error());
   }
   Complete(proxy, selected, {.error = fg_result, .resident = Effects::FG::Provider::Off});
   return ReplacedSwapchain{.swapchain = std::move(*plain), .frame_generation = false};
}

void ComposeReplacement(IDXGISwapChain* replacement)
{
   Display::Swapchain::DXGI::Compose(replacement);
}

void AbandonSwapchainReplacement(const void* proxy, HRESULT error)
{
   Log::Warning("FG: ReShade's ResizeBuffers didn't reach Luma's swapchain (0x{:08X}): the provider changes at the next restart", uint32_t(error));
   Complete(proxy, Effects::FG::GetProvider(), {.error = error, .unsupported = true});
}

void FinishSwapchainReplacement(IDXGISwapChain* swapchain, const SwapchainReplacement& replacement)
{
   Hooks::Scope::Guard scope;
   if (replacement.frame_latency)
      if (ComPtr<IDXGISwapChain2> chain; SUCCEEDED(swapchain->QueryInterface(IID_PPV_ARGS(&chain))))
         chain->SetMaximumFrameLatency(*replacement.frame_latency);
   const Display::Swapchain::DXGI::Presenter presenter =
      replacement.device_11 ? Display::Swapchain::DXGI::Presenter(replacement.device_11.Get()) : Display::Swapchain::DXGI::Presenter(replacement.queue.Get());
   TrackReplacementSwapChain(swapchain, presenter);
   Display::Swapchain::DXGI::RestoreMirrorOutput(swapchain);
   Trace::Performance::Reset();
}
} // namespace Handlers
} // namespace Luma
