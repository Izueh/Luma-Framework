#include "Handlers/DXGI/DXGIHandlers.hpp"
#include "Handlers/D3D11/D3D11Handlers.hpp"
#include "Handlers/D3D12/D3D12Handlers.hpp"

#include <algorithm>
#include <array>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include <d3d11.h>
#include <d3d12.h>
#include <wrl/client.h>

#include "Common/Api.hpp"
#include "Effects/FrameGeneration/D3D12/D3D12FrameGenerationModule.hpp"
#include "Effects/FrameGeneration/FrameGenerationModule.hpp"
#include "Effects/SuperResolution/D3D11/D3D11SuperResolution.hpp"
#include "Effects/SuperResolution/SuperResolutionModule.hpp"
#include "Compatibility/ReShade/ReShade.hpp"
#include "Game/GameRegistry.hpp"
#include "Hooks/HookManager.hpp"
#include "Hooks/HookScope.hpp"
#include "Settings/SettingsRegistry.hpp"
#include "Resources/D3D11/D3D11Mirrors.hpp"
#include "Resources/D3D11/D3D11ResourceDatabase.hpp"
#include "Resources/D3D11/D3D11ResourcePool.hpp"
#include "Resources/D3D11/D3D11Samplers.hpp"
#include "Resources/D3D12/D3D12ResourceDatabase.hpp"
#include "Resources/D3D12/D3D12ResourcePool.hpp"
#include "Resources/ResourceMirrors.hpp"
#include "Resources/ResourcePool.hpp"
#include "Resources/SamplerMirrors.hpp"
#include "Resources/LumaCBuffers.hpp"
#include "Display/D3D11/D3D12SwapchainProxy.hpp"
#include "Display/D3D11/D3D12Interop.hpp"
#include "Display/DXGI/DXGISwapchain.hpp"
#include "Display/Swapchain.hpp"
#include "System/MonitorDisplay.hpp"
#include "Display/Vulkan/VulkanSwapchain.hpp"
#include "Display/DisplayMode.hpp"
#include "Display/DXGI/DXGISpoofing.hpp"
#include "DeviceData/DeviceData.hpp"
#include "Shaders/ShaderPatching.hpp"
#include "Shaders/D3D11/D3D11Variants.hpp"
#include "Shaders/ShaderDatabase.hpp"
#include "Shaders/ShadersModule.hpp"
#include "System/JobQueue.hpp"
#if DEVELOPMENT
#include "Trace/DebugDraw.hpp"
#include "Trace/FrameCapture.hpp"
#include "Trace/D3D11/D3D11Capture.hpp"
#include "Trace/D3D11/D3D11Readback.hpp"
#include "Trace/D3D12/D3D12Capture.hpp"
#include "Trace/D3D12/D3D12Readback.hpp"
#include "Trace/ResourceReadback.hpp"
#include "Resources/D3D12/D3D12Descriptors.hpp"
#include "Trace/D3D12/D3D12Stats.hpp"
#endif
#include "Profile/D3D11GpuTime.hpp"
#include "Profile/HitchRecorder.hpp"
#include "Trace/Performance.hpp"
#include "Trace/RuntimeStatus.hpp"
#include "Mcp/McpServer.hpp"
#include "UI/DXGI/DXGIOverlay.hpp"
#include "UI/Overlay.hpp"
#include "Log/Log.hpp"
#include "Utils/Strings.hpp"
#include "Validation/D3D11/D3D11Validation.hpp"
#include "Validation/D3D12/D3D12Validation.hpp"
#include "Utils/Overloaded.hpp"

using Microsoft::WRL::ComPtr;

namespace Luma {
namespace Handlers {
namespace {

using Display::Swapchain::DXGI::GetApi;
using Display::Swapchain::DXGI::Presenter;

struct KnownSwapchain
{
   const void* swapchain;
   Presenter presenter;
   Device device;
   bool logical = true;
};

// DXGI can't be asked what a swapchain was created with. Never held with another lock.
std::shared_mutex known_mutex;
std::vector<KnownSwapchain> known;

// Overlays hooking DXGI too explain most present and resize issues
constexpr std::array<const wchar_t*, 4> OVERLAY_MODULES = {
   L"RTSSHooks64.dll",
   L"GameOverlayRenderer64.dll", // Steam
   L"DiscordHook64.dll",
   L"nvspcap64.dll", // NVIDIA overlay
};

std::optional<Presenter> FindPresenter(const void* swapchain)
{
   std::shared_lock lock(known_mutex);
   const auto it = std::ranges::find(known, swapchain, &KnownSwapchain::swapchain);
   return it != known.end() ? std::optional(it->presenter) : std::nullopt;
}

Device GetPresenterDevice(const Presenter& presenter)
{
   return std::visit(
      Overloaded{
         [](ID3D11Device* d3d11) -> Device { return d3d11; },
         [](ID3D12CommandQueue* queue) -> Device {
            ComPtr<ID3D12Device> queue_device;
            return SUCCEEDED(queue->GetDevice(IID_PPV_ARGS(&queue_device))) ? Device(queue_device.Get()) : Device{};
         },
      },
      presenter);
}

Device FindDevice(const void* swapchain)
{
   std::shared_lock lock(known_mutex);
   const auto it = std::ranges::find(known, swapchain, &KnownSwapchain::swapchain);
   return it != known.end() ? it->device : Device{};
}

std::optional<Presenter> GetPresenter(IUnknown* creator)
{
   if (ComPtr<ID3D12CommandQueue> queue; SUCCEEDED(creator->QueryInterface(IID_PPV_ARGS(&queue))))
      return queue.Get();
   if (ComPtr<ID3D11Device> device; SUCCEEDED(creator->QueryInterface(IID_PPV_ARGS(&device))))
      return device.Get();
   return std::nullopt;
}

// When the set changes: overlays are often injected after the first swapchain
void LogOverlays()
{
   std::string loaded;
   for (const wchar_t* name : OVERLAY_MODULES)
   {
      if (GetModuleHandleW(name))
         loaded += (loaded.empty() ? "" : ", ") + Utils::Strings::ToUtf8(name);
   }
   static std::mutex mutex;
   static std::string logged;
   std::scoped_lock lock(mutex);
   if (loaded != logged)
   {
      Log::Info("DXGI: overlays loaded: {}", loaded.empty() ? "none" : loaded);
      logged = loaded;
   }
}

DXGI_SWAP_CHAIN_DESC Describe(IDXGISwapChain* swapchain, const Presenter& presenter, const char* event)
{
   DXGI_SWAP_CHAIN_DESC desc = {};
   swapchain->GetDesc(&desc);
   const std::string_view api = GetName(GetApi(presenter));
   Log::Info("DXGI: {} swapchain {} {} ({}x{}, format {}, {} buffers, flags 0x{:X}, window {})", api, static_cast<void*>(swapchain), event,
      desc.BufferDesc.Width, desc.BufferDesc.Height, uint32_t(desc.BufferDesc.Format), desc.BufferCount, desc.Flags, static_cast<void*>(desc.OutputWindow));
   Trace::SetSwapchain({reinterpret_cast<uint64_t>(swapchain), std::string(api), desc.BufferDesc.Width, desc.BufferDesc.Height, uint32_t(desc.BufferDesc.Format),
      desc.BufferCount});
   return desc;
}

// Empty for a creator that isn't a device or queue of an API the game uses: its swapchain is left alone
std::optional<Api> GetCreatorApi(IUnknown* creator)
{
   const std::optional<Presenter> presenter = creator ? GetPresenter(creator) : std::nullopt;
   if (!presenter || !Game::Registry::GetSupportedApis().Has(GetApi(*presenter)))
      return std::nullopt;
   return GetApi(*presenter);
}

void ReportInitSwapchain(IDXGISwapChain* swapchain, const Presenter& presenter, bool resize)
{
#if DEVELOPMENT
   if (std::holds_alternative<ID3D12CommandQueue*>(presenter))
   {
      DXGI_SWAP_CHAIN_DESC desc = {};
      swapchain->GetDesc(&desc);
      for (UINT i = 0; i < desc.BufferCount; i++)
      {
         ComPtr<ID3D12Resource> buffer;
         if (SUCCEEDED(swapchain->GetBuffer(i, IID_PPV_ARGS(&buffer))))
            Resources::Descriptors::D3D12::TrackResource(buffer.Get());
      }
   }
#endif
   if (DeviceData* device_data = Devices::Find(GetPresenterDevice(presenter)))
      Game::Registry::CallBoth(Game::Registry::GetEngineEvents().on_init_swapchain, Game::Registry::GetEvents().on_init_swapchain, *device_data, swapchain, resize);
}

// ---- Swapchain creation and destruction ----

// Only an identified game device can host the private presenter. Combined device creation starts direct.
bool StartsInterop(IUnknown* creator, HWND window, DXGI_FORMAT format, BOOL windowed)
{
   if (!creator || !window || !windowed || !Effects::FG::IsSelected() || Display::Swapchain::IsCompatibilityMode() || format == DXGI_FORMAT_R16G16B16A16_FLOAT)
      return false;
   const auto presenter = GetPresenter(creator);
   if (!presenter)
      return false;
   std::shared_lock lock(known_mutex);
   return std::ranges::none_of(known, [&](const KnownSwapchain& entry) { return entry.logical && entry.presenter == *presenter; });
}

} // namespace

bool IsTrackedGamePresenter(IUnknown* creator)
{
   if (Display::Swapchain::Vulkan::IsCreatingSwapchain())
      return true;
   const std::optional<Presenter> presenter = creator ? GetPresenter(creator) : std::nullopt;
   return presenter && Devices::Find(GetPresenterDevice(*presenter)) != nullptr;
}

HRESULT FinishCreation(IDXGISwapChain* swapchain, HRESULT result)
{
   const bool unattached = Display::Swapchain::DXGI::CancelCreation();
   if (FAILED(result))
      return result;
   if (unattached || !swapchain)
      return E_FAIL;
   return Display::Swapchain::DXGI::OutputStatus(swapchain);
}

void PreCreateSwapChain(IUnknown* creator, DXGI_SWAP_CHAIN_DESC& desc, std::optional<Api> known_api)
{
   if (Display::Swapchain::Vulkan::IsCreatingSwapchain())
      return;
   // D3D11CreateDeviceAndSwapChain creates the device and swapchain together so `creator` is null,
   // but the caller already knows it is D3D11 and passes `known_api`.
   const std::optional<Api> api =
      (known_api && Game::Registry::GetSupportedApis().Has(*known_api)) ? known_api : GetCreatorApi(creator);
   if (!api)
      return;
   if (Game::Registry::GetEngineEvents().on_create_swapchain || Game::Registry::GetEvents().on_create_swapchain)
   {
      Game::SwapchainDesc reported = {*api, desc.BufferDesc.Format, desc.BufferCount, desc.Flags, desc.SwapEffect, desc.SampleDesc.Count, desc.Windowed != FALSE};
      Game::Registry::CallBoth(Game::Registry::GetEngineEvents().on_create_swapchain, Game::Registry::GetEvents().on_create_swapchain, reported);
      desc.BufferDesc.Format = reported.format;
      desc.BufferCount = reported.buffer_count;
      desc.Flags = reported.flags;
      desc.SwapEffect = reported.swap_effect;
      desc.SampleDesc.Count = reported.sample_count;
      desc.Windowed = reported.windowed;
   }
   Display::Swapchain::DXGI::PrepareCreation(desc);
   if (*api == Api::D3D11 && StartsInterop(creator, desc.OutputWindow, desc.BufferDesc.Format, desc.Windowed))
   {
      if (HWND hidden = Display::D3D11::D3D12SwapchainProxy::CreateHiddenWindow(desc.OutputWindow))
      {
         Display::Swapchain::DXGI::SetPendingHiddenWindow(hidden);
         desc.OutputWindow = hidden;
      }
   }
}

void PreCreateSwapChainForHwnd(IUnknown* creator, DXGI_SWAP_CHAIN_DESC1& desc, DXGI_SWAP_CHAIN_FULLSCREEN_DESC& fullscreen_desc, HWND& hwnd)
{
   if (Display::Swapchain::Vulkan::IsCreatingSwapchain())
      return;
   const std::optional<Api> api = GetCreatorApi(creator);
   if (!api)
      return;
   if (Game::Registry::GetEngineEvents().on_create_swapchain || Game::Registry::GetEvents().on_create_swapchain)
   {
      Game::SwapchainDesc reported = {*api, desc.Format, desc.BufferCount, desc.Flags, desc.SwapEffect, desc.SampleDesc.Count, fullscreen_desc.Windowed != FALSE};
      Game::Registry::CallBoth(Game::Registry::GetEngineEvents().on_create_swapchain, Game::Registry::GetEvents().on_create_swapchain, reported);
      desc.Format = reported.format;
      desc.BufferCount = reported.buffer_count;
      desc.Flags = reported.flags;
      desc.SwapEffect = reported.swap_effect;
      desc.SampleDesc.Count = reported.sample_count;
      fullscreen_desc.Windowed = reported.windowed;
   }
   Display::Swapchain::DXGI::PrepareCreation(desc, fullscreen_desc, hwnd);
   if (*api == Api::D3D11 && StartsInterop(creator, hwnd, desc.Format, fullscreen_desc.Windowed))
   {
      if (HWND hidden = Display::D3D11::D3D12SwapchainProxy::CreateHiddenWindow(hwnd))
      {
         Display::Swapchain::DXGI::SetPendingHiddenWindow(hidden);
         hwnd = hidden;
      }
   }
}

bool CreateSwapChainFrameGen(IDXGIFactory* factory, IUnknown* creator, const DXGI_SWAP_CHAIN_DESC* desc, IDXGISwapChain** out_swapchain)
{
   ComPtr<IDXGIFactory2> factory2;
   if (FAILED(factory->QueryInterface(IID_PPV_ARGS(&factory2))))
      return false;
   const DXGI_SWAP_CHAIN_DESC1 desc1 = {
      .Width = desc->BufferDesc.Width,
      .Height = desc->BufferDesc.Height,
      .Format = desc->BufferDesc.Format,
      .SampleDesc = desc->SampleDesc,
      .BufferUsage = desc->BufferUsage,
      .BufferCount = desc->BufferCount,
      .Scaling = DXGI_SCALING_STRETCH,
      .SwapEffect = desc->SwapEffect,
      .Flags = desc->Flags,
   };
   const DXGI_SWAP_CHAIN_FULLSCREEN_DESC fullscreen_desc = {
      .RefreshRate = desc->BufferDesc.RefreshRate,
      .ScanlineOrdering = desc->BufferDesc.ScanlineOrdering,
      .Scaling = desc->BufferDesc.Scaling,
      .Windowed = desc->Windowed,
   };
   IDXGISwapChain1* swapchain1 = nullptr;
   if (!CreateSwapChainForHwndFrameGen(factory2.Get(), creator, desc->OutputWindow, &desc1, desc->Windowed ? nullptr : &fullscreen_desc, nullptr, &swapchain1))
      return false;
   *out_swapchain = swapchain1;
   return true;
}

bool CreateSwapChainForHwndFrameGen(IDXGIFactory2* factory, IUnknown* creator, HWND hwnd, const DXGI_SWAP_CHAIN_DESC1* desc,
   const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen_desc, IDXGIOutput* output, IDXGISwapChain1** out_swapchain)
{
   if (!Effects::FG::IsSelected())
      return false;
   Hooks::Scope::Guard scope;
   ComPtr<ID3D12CommandQueue> queue;
   if (FAILED(creator->QueryInterface(IID_PPV_ARGS(&queue))))
      return false;
   std::expected<ComPtr<IDXGISwapChain1>, HRESULT> swapchain = Effects::FG::D3D12::CreateSwapchain(
      {.factory = factory, .queue = queue.Get(), .window = hwnd, .desc = desc, .fullscreen_desc = fullscreen_desc, .output = output});
   if (!swapchain)
      return false;
   *out_swapchain = swapchain->Detach();
   return true;
}

void NotifyFrameGenerationSwapchainReleased(IDXGISwapChain* swapchain)
{
   Effects::FG::D3D12::NotifyGameSwapchainReleased(swapchain);
}

bool SuspendFrameGeneration(IDXGISwapChain* swapchain)
{
   if (const std::optional<Presenter> presenter = FindPresenter(swapchain))
      if (auto* const* queue = std::get_if<ID3D12CommandQueue*>(&*presenter); queue && *queue)
         return Effects::FG::D3D12::SuspendSwapchain(*queue, swapchain);
   return true;
}

void PostCreateSwapChain(IDXGISwapChain* swapchain, IUnknown* creator)
{
   if (Display::Swapchain::Vulkan::NotifyDxgiSwapchainCreated(swapchain))
   {
      Log::Info("DXGI: swapchain {} created under Vulkan-on-DXGI (deferred to Vulkan handlers)", static_cast<void*>(swapchain));
      return;
   }
   Compatibility::ReShade::FindReShadeLoadedAfterLuma();
   const std::optional<Presenter> presenter = GetPresenter(creator);
   if (!presenter || !GetCreatorApi(creator))
   {
      static std::atomic<bool> logged = false;
      if (!logged.exchange(true))
         Log::Warning("DXGI: swapchain {} was created with {}, not a device or queue of an API the game uses: left alone", static_cast<void*>(swapchain),
            static_cast<void*>(creator));
      return;
   }
   const Device device = GetPresenterDevice(*presenter);
   {
      std::scoped_lock lock(known_mutex);
      known.push_back({swapchain, *presenter, device});
   }
   const DXGI_SWAP_CHAIN_DESC desc = Describe(swapchain, *presenter, "created");
   if (DeviceData* data = Devices::Find(device))
      data->SetOutputResolution({desc.BufferDesc.Width, desc.BufferDesc.Height});
   // Its state and the game's buffers (whose upgrade rules match the output resolution), before anything asks for them
   Display::Swapchain::DXGI::TrackCreated(swapchain, *presenter);
   if (FAILED(Display::Swapchain::DXGI::OutputStatus(swapchain)))
   {
      RetirePhysicalSwapchain(swapchain);
      return;
   }
   LogOverlays();
   ReportInitSwapchain(swapchain, *presenter, false);
}

ID3D12CommandQueue* FindSwapchainQueue(IDXGISwapChain* swapchain)
{
   if (const std::optional<Presenter> presenter = FindPresenter(swapchain))
      if (auto* const* queue = std::get_if<ID3D12CommandQueue*>(&*presenter))
         return *queue;
   return nullptr;
}

IDXGISwapChain* OnSwapchainProxyCreated(IDXGISwapChain* real, bool above_reshade)
{
   Hooks::Scope::Guard scope;
   return Display::Swapchain::DXGI::MarkWrapped(real, above_reshade);
}

void ReleaseRealSwapchain(IDXGISwapChain* real, bool frame_generation)
{
   if (!real)
      return;
   Hooks::Scope::Guard scope;
   ComPtr<ID3D12CommandQueue> queue;
   if (Display::D3D11::D3D12SwapchainProxy::IsProxied(real))
   {
      queue = Display::D3D11::D3D12SwapchainProxy::GetQueue(real);
      Display::D3D11::D3D12SwapchainProxy::Detach(real);
   }
   else if (frame_generation)
   {
      queue = FindSwapchainQueue(real);
      NotifyFrameGenerationSwapchainReleased(real);
   }
   real->Release();
   if (queue)
      Effects::FG::D3D12::EndReleasedSession(queue.Get());
}

void RetirePhysicalSwapchain(IDXGISwapChain* swapchain)
{
   std::scoped_lock lock(known_mutex);
   if (auto it = std::ranges::find(known, swapchain, &KnownSwapchain::swapchain); it != known.end())
      it->logical = false;
}

void OnSwapChainDestroyed(IDXGISwapChain* swapchain)
{
   if (Display::Swapchain::Vulkan::IsVulkanDxgiSwapchain(swapchain))
   {
      Display::Swapchain::Vulkan::NotifyDxgiSwapchainDestroyed(swapchain);
      Log::Info("DXGI: Vulkan-on-DXGI swapchain {} destroyed", static_cast<const void*>(swapchain));
      return;
   }
   bool logical = false;
   bool last_output = false;
   {
      std::scoped_lock lock(known_mutex);
      if (auto it = std::ranges::find(known, swapchain, &KnownSwapchain::swapchain); it != known.end())
      {
         logical = it->logical;
         known.erase(it);
         last_output = logical && std::ranges::none_of(known, &KnownSwapchain::logical);
      }
   }
   // Initialized modules are pinned. Restore the output before process detach, outside the loader lock.
   if (last_output)
      System::Display::UpdateHdr10PlusGaming(nullptr, false);
   if (logical)
      Game::Registry::CallBoth(Game::Registry::GetEvents().on_destroy_swapchain, Game::Registry::GetEngineEvents().on_destroy_swapchain, swapchain);
   UI::DXGI::DetachFromSwapchain(swapchain);
   Trace::RemoveSwapchain(swapchain);
   Log::Info("DXGI: swapchain {} destroyed", static_cast<const void*>(swapchain));
}

void ForgetSwapchains(const void* device)
{
   // The device can retire its swapchains before their individual destruction notifications.
   bool last_output = false;
   {
      std::scoped_lock lock(known_mutex);
      const size_t removed = std::erase_if(known, [device](const KnownSwapchain& entry) { return GetRawDeviceKey(entry.device) == device; });
      last_output = removed && std::ranges::none_of(known, &KnownSwapchain::logical);
   }
   if (last_output)
      System::Display::UpdateHdr10PlusGaming(nullptr, false);
}

// ---- Proxy and overlay routing ----

bool ShouldWrapSwapChain(IDXGISwapChain* swapchain)
{
   return Display::Swapchain::DXGI::Wraps(swapchain);
}

Hooks::SwapchainProxy::ReShadeSwapchainView GetReShadeSwapchainView(IDXGISwapChain* swapchain)
{
   return Display::Swapchain::DXGI::GetReShadeSwapchainView(swapchain);
}

bool HasPendingOutput(IDXGISwapChain* swapchain)
{
   return Display::Swapchain::DXGI::HasPendingOutput(swapchain);
}

void CommitOutput(IDXGISwapChain* swapchain)
{
   Display::Swapchain::DXGI::CommitOutput(swapchain);
}

void PublishOverlayColorSpace(IDXGISwapChain* swapchain)
{
   Hooks::Scope::Guard scope;
   Display::Swapchain::DXGI::PublishOverlayColorSpace(swapchain);
}

void OnPresentHookChanged(IDXGISwapChain* swapchain)
{
   Display::Swapchain::DXGI::OnPresentHookChanged(swapchain);
}

void OnOverlayBufferRequest(IDXGISwapChain* swapchain)
{
   Display::Swapchain::DXGI::ComposeForOverlay(swapchain);
}

// ---- Resize and fullscreen ----

HRESULT PreResizeBuffers(IDXGISwapChain* swapchain, UINT& count, UINT& width, UINT& height, DXGI_FORMAT& format, UINT& flags, const UINT*, IUnknown* const* present_queues)
{
   if (present_queues)
   {
      ID3D12CommandQueue* queue = FindSwapchainQueue(swapchain);
      if (queue && (ComposesWholeBuffer(swapchain) || Effects::FG::D3D12::OwnsSwapchain(swapchain)))
      {
         ComPtr<IUnknown> owner;
         if (FAILED(queue->QueryInterface(IID_PPV_ARGS(&owner))))
            return E_FAIL;
         for (UINT i = 0; i < count; ++i)
         {
            ComPtr<IUnknown> requested;
            if (!present_queues[i] || FAILED(present_queues[i]->QueryInterface(IID_PPV_ARGS(&requested))) || owner.Get() != requested.Get())
            {
               Log::Warning("DXGI: ResizeBuffers1 cannot move managed output to a different queue");
               return DXGI_ERROR_UNSUPPORTED;
            }
         }
      }
   }
   if (!SuspendFrameGeneration(swapchain))
      return DXGI_ERROR_WAS_STILL_DRAWING;
   if (Resources::Pool::IsNeeded())
   {
      const Device device = FindDevice(swapchain);
      if (const auto* d3d11 = std::get_if<ID3D11Device*>(&device); d3d11 && *d3d11)
         Resources::Pool::D3D11::FlushDevice(*d3d11);
      else if (const auto* d3d12 = std::get_if<ID3D12Device*>(&device); d3d12 && *d3d12)
         Resources::Pool::D3D12::FlushDevice(*d3d12);
   }
   const std::optional<Presenter> presenter = FindPresenter(swapchain);
   if (!presenter)
      return S_OK;
   if (Game::Registry::GetEngineEvents().on_create_swapchain || Game::Registry::GetEvents().on_create_swapchain)
   {
      DXGI_SWAP_CHAIN_DESC current = {};
      swapchain->GetDesc(&current);
      const DXGI_FORMAT resolved_format = format == DXGI_FORMAT_UNKNOWN ? current.BufferDesc.Format : format;
      const UINT resolved_count = count == 0 ? current.BufferCount : count;
      Game::SwapchainDesc reported = {GetApi(*presenter), resolved_format, resolved_count, flags, current.SwapEffect, current.SampleDesc.Count, current.Windowed != FALSE, true};
      Game::Registry::CallBoth(Game::Registry::GetEngineEvents().on_create_swapchain, Game::Registry::GetEvents().on_create_swapchain, reported);
      if (reported.format != resolved_format)
         format = reported.format;
      if (reported.buffer_count != resolved_count)
         count = reported.buffer_count;
      flags = reported.flags;
   }
   // After the game's event: what it asked for becomes its buffers, the real ones Luma's
   return Display::Swapchain::DXGI::PrepareResize(swapchain, count, width, height, format, flags);
}

HRESULT PostResizeBuffers(IDXGISwapChain* swapchain, HRESULT result)
{
   const std::optional<Presenter> presenter = FindPresenter(swapchain);
   result = Display::Swapchain::DXGI::TrackResized(swapchain, result);
   if (FAILED(result) || !presenter)
      return result;
   const DXGI_SWAP_CHAIN_DESC desc = Describe(swapchain, *presenter, "resized");
   Display::Swapchain::DXGI::ClearColorSpaceOnFormatChange(swapchain, desc.BufferDesc.Format);
   const Device device = FindDevice(swapchain);
   const Math::uint2 new_size = {desc.BufferDesc.Width, desc.BufferDesc.Height};
   if (DeviceData* data = Devices::Find(device))
   {
      const bool size_changed = data->GetResolutions().output != new_size;
      data->SetOutputResolution(new_size);
      if (!size_changed)
         Resources::Database::Invalidate(device, Resources::Database::Invalidation::SwapchainResize);
   }
   else
      Resources::Database::Invalidate(device, Resources::Database::Invalidation::SwapchainResize);
   LogOverlays();
   ReportInitSwapchain(swapchain, *presenter, true);
   return result;
}

bool PreSetFullscreenState(IDXGISwapChain* swapchain, BOOL fullscreen, IDXGIOutput* output)
{
   (void)output;
   SuspendFrameGeneration(swapchain);
   const bool borderless = Display::Swapchain::DXGI::SetFullscreenState(swapchain, fullscreen);
   Log::Info("DXGI: swapchain {} {} fullscreen{}", static_cast<void*>(swapchain), fullscreen ? "enters" : "leaves", borderless ? " (borderless)" : "");
   return borderless;
}

std::optional<BOOL> GetFullscreenState(IDXGISwapChain* swapchain)
{
   return Display::Swapchain::DXGI::GetFullscreenState(swapchain);
}

// ---- Buffer and index queries ----

std::optional<HRESULT> GetBuffer(IDXGISwapChain* swapchain, UINT index, REFIID riid, void** buffer, bool third_party)
{
   return Display::Swapchain::DXGI::GetBuffer(swapchain, index, riid, buffer, third_party);
}

std::optional<UINT> GetCurrentBackBufferIndex(IDXGISwapChain* swapchain, bool third_party)
{
   return Display::Swapchain::DXGI::GetCurrentBackBufferIndex(swapchain, third_party);
}

// ---- Color space, HDR and display spoofing ----

bool PreSetColorSpace(IDXGISwapChain* swapchain, DXGI_COLOR_SPACE_TYPE color_space)
{
   return Display::Swapchain::DXGI::SetColorSpace(swapchain, color_space);
}

void PostSetColorSpace(IDXGISwapChain3* swapchain, DXGI_COLOR_SPACE_TYPE color_space)
{
   Display::Swapchain::DXGI::RecordColorSpace(swapchain, color_space);
}

bool PreSetHdrMetadata(IDXGISwapChain* swapchain, DXGI_HDR_METADATA_TYPE type, UINT size, const void* metadata)
{
   return Display::Swapchain::DXGI::SetHdrMetadata(swapchain, type, size, metadata);
}

void PostCheckColorSpaceSupport(IDXGISwapChain*, DXGI_COLOR_SPACE_TYPE color_space, UINT& support)
{
   Display::Spoofing::DXGI::SpoofColorSpaceSupport(color_space, support);
}

void PostGetOutputDesc1(IDXGIOutput6*, DXGI_OUTPUT_DESC1& desc)
{
   Display::Spoofing::DXGI::SpoofOutputDesc(desc);
}

// ---- Present ----

void PrePresentWork(IDXGISwapChain* swapchain)
{
   const std::optional<Presenter> presenter = FindPresenter(swapchain);
   if (!presenter)
      return;
   Trace::RecordPresent();
   Hooks::VerifyOnPresent();
   // After the hooks were verified, whose counts it logs
   Compatibility::ReShade::CheckHookOrderAtFirstPresent();
#if DEVELOPMENT
   std::visit(
      Overloaded{
         [&](ID3D11Device* device) {
            Trace::Capture::D3D11::ReadBackTracked();
            Trace::Readback::D3D11::ReadBack(swapchain, device);
         },
         [&](ID3D12CommandQueue* queue) {
            Trace::Capture::D3D12::ReadBackTracked();
            Trace::Readback::D3D12::ReadBack(swapchain, queue);
         },
      },
      *presenter);
   Trace::Readback::CompletePending();
#endif
   Settings::ApplyQueued();
#if DEVELOPMENT
   Mcp::RunPendingJobs();
#endif
   System::Jobs::RunFinished();
#if DEVELOPMENT || TEST
   if (Shaders::IsNeeded())
      Shaders::Database::QueueDumps();
#endif
   Shaders::Patching::PublishCompleted();
   const Device device = FindDevice(swapchain);
   Shaders::CountFrame(device);
   if (DeviceData* device_data = Devices::Find(device))
      Game::Registry::CallBoth(Game::Registry::GetEngineEvents().on_present, Game::Registry::GetEvents().on_present, *device_data, swapchain);
   std::visit(
      Overloaded{
         [&](ID3D11Device* device) {
            PresentD3D11(device, Display::D3D11::D3D12SwapchainProxy::GetFrameGenerationSwapchain(swapchain) != nullptr,
               Display::Swapchain::DXGI::IsMirror(swapchain));
         },
         [&](ID3D12CommandQueue* queue) {
            Game::Registry::CallBoth(Game::Registry::GetEngineD3D12Events().on_present, Game::Registry::GetD3D12Events().on_present, swapchain, queue);
            PresentD3D12(queue, swapchain);
#if DEVELOPMENT
            Trace::Stats::D3D12::CountFrame();
#endif
         },
      },
      *presenter);
   // A switch of the game's own HDR option this frame, then the game's image into the real buffer, once the game's frame is done (its
   // on_present included)
   Display::DisplayMode::Update();
   Display::Swapchain::DXGI::Compose(swapchain);
   std::visit(Overloaded{
                 [](ID3D11Device* device) {
                    Resources::Database::ClearFrameTags(device);
                 },
                 [](ID3D12CommandQueue* queue) {
                    ComPtr<ID3D12Device> device;
                    if (SUCCEEDED(queue->GetDevice(IID_PPV_ARGS(&device))))
                       Resources::Database::ClearFrameTags(device.Get());
                 }},
      *presenter);
}

void PrePresent(IDXGISwapChain* swapchain, UINT sync_interval, UINT& flags, bool present_work_done)
{
   const std::optional<Presenter> presenter = FindPresenter(swapchain);
   if (!presenter)
      return;
   flags = Display::Swapchain::DXGI::GetPresentFlags(swapchain, sync_interval, flags);
   if (!present_work_done)
      PrePresentWork(swapchain);
   Compatibility::ReShade::RecordWherePresentWorkRan(present_work_done);
#if DEVELOPMENT
   // What ran since the event passed through untraced: one entry stands for it
   if (present_work_done && Trace::Capture::IsCapturing())
      Trace::Capture::Add({.type = Trace::Capture::EventType::ThirdPartyWork, .name = "ReShade and add-on work at the last present (effects, overlay, present handlers)"});
   // Finish the captured frame after on_present, Display Composition, and ThirdPartyWork so they appear at the end of the trace
   if (Trace::Capture::IsCapturing())
   {
      Trace::Capture::D3D11::ReadBackConstantBuffers();
      Trace::Capture::FinishFrame();
   }
#endif
   UI::DXGI::AttachOverlay(swapchain, *presenter, FindDevice(swapchain));
   // Last, on top of everything the game, Luma and ReShade drew
   UI::DXGI::DrawOverlay(swapchain);
#if DEVELOPMENT
   // Start any capture requested by the UI or MCP now, so the next frame starts cleanly at its first draw
   Trace::Capture::StartRequestedFrame();
   Trace::DebugDraw::ResetFrame();
#endif
   // After the game's on_present and the overlay: what they changed (its settings object, the dev sliders) uploads from
   // the next draw
   Resources::LumaCBuffers::MarkSettingsDirty();
   Validation::D3D11::ReadMessages();
   Validation::D3D12::ReadMessages();
}

bool IsGameSwapchain(IDXGISwapChain* swapchain)
{
   return FindPresenter(swapchain).has_value();
}

std::optional<HRESULT> TestVisiblePresent(IDXGISwapChain* swapchain, UINT sync_interval, UINT flags)
{
   if (auto* visible = Display::D3D11::D3D12SwapchainProxy::GetD3D12Swapchain(swapchain))
      return visible->Present(sync_interval, flags);
   return std::nullopt;
}

HRESULT StageInteropPresent(IDXGISwapChain* swapchain)
{
   HRESULT result = Display::Swapchain::DXGI::OutputStatus(swapchain);
   if (SUCCEEDED(result))
      result = Display::D3D11::D3D12SwapchainProxy::StagePresent(swapchain);
   const Device device = FindDevice(swapchain);
   if (ID3D11Device* const* const d3d11_device = std::get_if<ID3D11Device*>(&device))
      Profile::GpuTime::D3D11::EndFrame(*d3d11_device);
   return result;
}

HRESULT PresentStaged(IDXGISwapChain* swapchain, UINT sync_interval, UINT flags, bool submitted)
{
   return Display::D3D11::D3D12SwapchainProxy::PresentStaged(swapchain, sync_interval, flags, submitted);
}

void BeginFrameGenerationPresent(IDXGISwapChain* swapchain)
{
   if (!Effects::FG::D3D12::OwnsSwapchain(swapchain))
      return;
   if (const std::optional<Presenter> presenter = FindPresenter(swapchain))
      if (auto* const* queue = std::get_if<ID3D12CommandQueue*>(&*presenter); queue && *queue)
         Effects::FG::D3D12::BeginPresent(*queue, swapchain,
            Display::Swapchain::DXGI::GetColorSpace(swapchain) == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
}

bool ComposesWholeBuffer(IDXGISwapChain* swapchain)
{
   return Display::Swapchain::DXGI::ComposesWholeBuffer(swapchain);
}

void PresentFailed(IDXGISwapChain* swapchain, HRESULT result)
{
   Display::Swapchain::DXGI::FinishFrame(swapchain, false);
   if (result != DXGI_ERROR_DEVICE_REMOVED && result != DXGI_ERROR_DEVICE_RESET && result != DXGI_ERROR_DEVICE_HUNG)
      return;
   const Device device = FindDevice(swapchain);
   if (ID3D12Device* const* device_12 = std::get_if<ID3D12Device*>(&device); device_12 && *device_12)
      Validation::D3D12::ReportDeviceRemoved(*device_12);
   else if (auto* const* device_11 = std::get_if<ID3D11Device*>(&device))
      if (auto* interop = Display::D3D11::D3D12Interop::Find(*device_11))
         Display::D3D11::D3D12Interop::CheckDevice(*interop);
}

// The game's part of a present is on_present, inside Core's handling
HRESULT PostPresent(IDXGISwapChain* swapchain, HRESULT result)
{
   const std::optional<Presenter> presenter = FindPresenter(swapchain);
   if (!presenter)
      return result;
   if (auto* const* queue = std::get_if<ID3D12CommandQueue*>(&*presenter); queue && *queue)
      if (const HRESULT completion = Effects::FG::D3D12::EndPresent(*queue, swapchain); FAILED(completion))
         return completion;
   if (result == DXGI_STATUS_OCCLUDED)
   {
      Display::Swapchain::DXGI::FinishFrame(swapchain, false);
      return result;
   }
   // After FG's status: how many frames this present put on screen
   Trace::Performance::RecordPresent(Effects::FG::GetRuntimeInfo().presented_frames);
   Profile::HitchRecorder::OnPresent();
   Display::Swapchain::DXGI::FinishFrame(swapchain, true);
   UI::DXGI::RenderDetachedOverlay(swapchain);
   if (DeviceData* device_data = Devices::Find(GetPresenterDevice(*presenter)))
      Game::Registry::CallBoth(Game::Registry::GetEngineEvents().on_post_present, Game::Registry::GetEvents().on_post_present, *device_data, swapchain);
   return result;
}
} // namespace Handlers
} // namespace Luma
