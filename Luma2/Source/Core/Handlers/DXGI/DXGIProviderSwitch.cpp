#include "Handlers/DXGI/DXGIHandlers.hpp"

#include <algorithm>
#include <mutex>
#include <unordered_map>

#include <d3d12.h>
#include <wrl/client.h>

#include "Display/DXGI/DXGISwapchain.hpp"
#include "Effects/FrameGeneration/D3D12/D3D12FrameGeneration.hpp"
#include "Effects/FrameGeneration/FrameGeneration.hpp"
#include "Hooks/DXGI/DXGIHooks.hpp"
#include "Hooks/DXGI/DXGISwapchainProxy.hpp"
#include "Hooks/HookScope.hpp"
#include "Log/Log.hpp"
#include "Trace/Performance.hpp"
#include "UI/DXGI/DXGIOverlay.hpp"

using Microsoft::WRL::ComPtr;

namespace Luma {
namespace Handlers {
namespace {
namespace FG = Effects::FG;

// What a game-facing proxy's swapchain was made for
struct ProxySwitch
{
   FG::Provider processed = FG::Provider::Off;
   // The provider of its frame generation swapchain, Off for a plain one
   FG::Provider resident = FG::Provider::Off;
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
   std::optional<FG::Provider> resident;
   // This swapchain can't be replaced live any more
   bool unsupported = false;
};

// The selection is handled: not asked again until it changes, and published for the overlay
void Complete(const void* proxy, FG::Provider selected, const Outcome& outcome = {})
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
   FG::PublishProviderSwitch(selected, supported, outcome.error);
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

std::expected<SwapchainReplacement, HRESULT> Prepare(IDXGISwapChain* swapchain, bool overlay_has_real_buffers, uint32_t interface_version)
{
   if (!Hooks::DXGI::IsPresentIdle(swapchain) || Display::Swapchain::DXGI::HasComposedEarly(swapchain))
      return std::unexpected(DXGI_ERROR_WAS_STILL_DRAWING);
   SwapchainReplacement replacement;
   replacement.interface_version = interface_version;
   ComPtr<IDXGISwapChain1> chain;
   BOOL fullscreen = FALSE;
   replacement.queue = FindSwapchainQueue(swapchain);
   if (!replacement.queue || FAILED(replacement.queue->GetDevice(IID_PPV_ARGS(&replacement.device))) ||
      FAILED(swapchain->QueryInterface(IID_PPV_ARGS(&chain))) || FAILED(chain->GetHwnd(&replacement.window)) ||
      FAILED(chain->GetDesc1(&replacement.desc)) || FAILED(chain->GetFullscreenState(&fullscreen, nullptr)) || !replacement.window ||
      replacement.desc.Stereo || replacement.desc.SampleDesc.Count != 1 || FAILED(chain->GetRestrictToOutput(&replacement.output)))
      return std::unexpected(DXGI_ERROR_UNSUPPORTED);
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

   // The composition fence covers its own work. Also retire submissions made after it, including overlay draws.
   ComPtr<ID3D12Fence> fence;
   if (const HRESULT hr = replacement.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)); FAILED(hr))
      return std::unexpected(hr);
   if (const HRESULT hr = replacement.queue->Signal(fence.Get(), 1); FAILED(hr))
      return std::unexpected(hr);
   if (const HRESULT hr = fence->SetEventOnCompletion(1, nullptr); FAILED(hr))
      return std::unexpected(hr);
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

std::expected<ComPtr<IDXGISwapChain>, HRESULT> Create(const SwapchainReplacement& replacement, bool frame_generation)
{
   ComPtr<IDXGISwapChain1> chain;
   if (frame_generation)
   {
      const FG::D3D12::SwapchainRequest request = {
         .factory = replacement.factory.Get(), .queue = replacement.queue.Get(), .window = replacement.window, .desc = &replacement.desc, .output = replacement.output.Get()};
      auto created = FG::D3D12::CreateSwapchain(request);
      if (!created)
         return std::unexpected(FAILED(created.error()) ? created.error() : E_FAIL);
      chain = std::move(*created);
   }
   else if (const HRESULT hr = Hooks::DXGI::CreateSwapChainForHwndDirect(replacement.factory.Get(), replacement.queue.Get(), replacement.window,
               &replacement.desc, nullptr, replacement.output.Get(), &chain);
      FAILED(hr))
      return std::unexpected(hr);

   ComPtr<IDXGISwapChain> base;
   // The proxy answers the game with the first swapchain's interfaces, through the replacement's
   if (FAILED(chain.As(&base)) || !HasInterfaceVersion(base.Get(), replacement.interface_version))
   {
      if (frame_generation && base)
         NotifyFrameGenerationSwapchainReleased(base.Get());
      return std::unexpected(E_NOINTERFACE);
   }
   if (!Display::Swapchain::DXGI::AttachMirrorState(base.Get(), replacement.display_state.Get()) ||
      !Hooks::DXGI::AdoptReplacement(base.Get(), replacement.queue.Get(), replacement.game_view.Get(), frame_generation))
   {
      if (frame_generation)
         NotifyFrameGenerationSwapchainReleased(base.Get());
      return std::unexpected(E_FAIL);
   }
   return base;
}
} // namespace

void OnSwapchainProxyCreated(const void* proxy, IDXGISwapChain* real, bool frame_generation)
{
   if (!FG::IsNeeded())
      return;
   const FG::Provider selected = FG::GetProvider();
   bool supported = false;
   {
      Hooks::Scope::Guard scope;
      supported = Display::Swapchain::DXGI::CanReplaceRealSwapchain(real);
   }
   {
      std::scoped_lock lock(mutex);
      proxies[proxy] = {.processed = selected, .resident = frame_generation ? selected : FG::Provider::Off, .supported = supported};
   }
   if (supported)
      FG::PublishProviderSwitch(selected, true);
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
      FG::PublishProviderSwitch(FG::GetProvider(), false);
}

bool OnRealSwapchainExposed(const void* proxy)
{
   FG::Provider processed = FG::Provider::Off;
   {
      std::scoped_lock lock(mutex);
      const auto it = proxies.find(proxy);
      if (it == proxies.end() || !it->second.supported)
         return false;
      it->second.supported = false;
      processed = it->second.processed;
   }
   FG::PublishProviderSwitch(processed, false);
   return true;
}

bool WantsSwapchainReplacement(const void* proxy)
{
   if (!FG::IsNeeded())
      return false;
   const std::optional<ProxySwitch> state = Find(proxy);
   return state && state->processed != FG::GetProvider();
}

std::optional<SwapchainReplacement> PrepareSwapchainReplacement(const void* proxy, const SwapchainBinding& binding)
{
   const std::optional<ProxySwitch> state = Find(proxy);
   if (!state)
      return std::nullopt;
   const FG::Provider selected = FG::GetProvider();
   if (!state->supported || !binding.real)
   {
      std::scoped_lock lock(mutex);
      if (const auto it = proxies.find(proxy); it != proxies.end())
         it->second.processed = selected;
      return std::nullopt;
   }
   Hooks::Scope::Guard scope;
   // Off keeps the provider attached, to resume at once
   if (!FG::IsSelected() || (binding.frame_generation && selected == state->resident))
   {
      Complete(proxy, selected);
      return std::nullopt;
   }
   // The running backend is one the new choice would pick anyway
   if (const std::optional<FG::Type> resident_type = binding.frame_generation ? FG::D3D12::GetSwapchainType(binding.real) : std::nullopt;
      resident_type && selected != FG::Provider::Auto && std::ranges::contains(FG::GetCandidates(selected, 0), *resident_type))
   {
      Complete(proxy, selected);
      return std::nullopt;
   }
   if (!Display::Swapchain::DXGI::CanReplaceRealSwapchain(binding.real))
   {
      Complete(proxy, selected, {.unsupported = true});
      return std::nullopt;
   }
   std::expected<SwapchainReplacement, HRESULT> prepared = Prepare(binding.real, binding.overlay_has_real_buffers, binding.interface_version);
   if (!prepared)
   {
      // Asked again at the next present
      if (prepared.error() == DXGI_ERROR_WAS_STILL_DRAWING)
         return std::nullopt;
      if (prepared.error() == DXGI_ERROR_NOT_CURRENTLY_AVAILABLE)
      {
         FG::PublishSwitchWaiting();
         return std::nullopt;
      }
      Complete(proxy, selected, {.error = prepared.error(), .unsupported = prepared.error() == DXGI_ERROR_UNSUPPORTED});
      return std::nullopt;
   }
   return std::move(*prepared);
}

std::expected<ReplacedSwapchain, HRESULT> ReplaceSwapchain(const void* proxy, const SwapchainReplacement& replacement)
{
   Hooks::Scope::Guard scope;
   const FG::Provider selected = FG::GetProvider();
   FG::PublishRuntimeInfo(FG::GetBaseRuntimeInfo());
   std::expected<ComPtr<IDXGISwapChain>, HRESULT> created = Create(replacement, true);
   if (created)
   {
      Complete(proxy, selected, {.resident = selected});
      return ReplacedSwapchain{.swapchain = std::move(*created), .frame_generation = true};
   }
   const HRESULT fg_result = created.error();
   Log::Warning("FG: live provider switch failed (0x{:08X}); restoring plain Mirror output", uint32_t(fg_result));
   std::expected<ComPtr<IDXGISwapChain>, HRESULT> plain = Create(replacement, false);
   if (!plain)
   {
      Log::Error("FG: plain Mirror output could not be restored (0x{:08X})", uint32_t(plain.error()));
      Complete(proxy, selected, {.error = plain.error()});
      return std::unexpected(plain.error());
   }
   Complete(proxy, selected, {.error = fg_result, .resident = FG::Provider::Off});
   return ReplacedSwapchain{.swapchain = std::move(*plain), .frame_generation = false};
}

void FinishSwapchainReplacement(IDXGISwapChain* swapchain, const SwapchainReplacement& replacement)
{
   Hooks::Scope::Guard scope;
   if (replacement.frame_latency)
      if (ComPtr<IDXGISwapChain2> chain; SUCCEEDED(swapchain->QueryInterface(IID_PPV_ARGS(&chain))))
         chain->SetMaximumFrameLatency(*replacement.frame_latency);
   TrackReplacementSwapChain(swapchain, replacement.queue.Get(), replacement.device.Get());
   Display::Swapchain::DXGI::RestoreMirrorOutput(swapchain);
   Trace::Performance::Reset();
}
} // namespace Handlers
} // namespace Luma
