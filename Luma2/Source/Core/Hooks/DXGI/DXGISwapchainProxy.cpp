#include "Hooks/DXGI/DXGISwapchainProxy.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

#include <intrin.h>
#include <wrl/client.h>

#include "Compatibility/ReShade/ReShadeABI.hpp"
#include "Display/D3D11/D3D12SwapchainProxy.hpp"
#include "Handlers/DXGI/DXGIHandlers.hpp"
#include "Hooks/DXGI/DXGIHooks.hpp"
#include "Hooks/DeviceProxy.hpp"
#include "Hooks/VtableSlots.h"
#include "Hooks/HookScope.hpp"
#include "Log/Log.hpp"
#include "System/Modules.hpp"

namespace Luma {

using Microsoft::WRL::ComPtr;

namespace Hooks {
namespace SwapchainProxy {
namespace {

// On the real swapchain: the proxy the game holds (weak), cleared when the proxy goes
constexpr GUID PROXY_GUID = {0x4c554d41, 0x5357, 0x5052, {0x4f, 0x58, 0x59, 0x00, 0x00, 0x00, 0x00, 0x01}};
constexpr GUID ABOVE_RESHADE_GUID = {0x4c554d41, 0x5357, 0x5052, {0x4f, 0x58, 0x59, 0x00, 0x00, 0x00, 0x00, 0x02}};
// DXGI's internal IDXGISwapChainTest: ReShade's SetColorSpace1 reads the previous color space through it
constexpr GUID SWAPCHAIN_TEST_IID = {0x8c803e30, 0x9e41, 0x4ddf, {0xb2, 0x06, 0x46, 0xf2, 0x8e, 0x90, 0xe4, 0x05}};
// Special K's color space private data, which ReShade reads and writes
constexpr GUID COLOR_SPACE_GUID = {0x18b57e4, 0x1493, 0x4953, {0xad, 0xf2, 0xde, 0x6d, 0x99, 0xcc, 0x5, 0xe5}};

thread_local uint32_t forwarding_depth = 0;
// Luma's own calls go through the proxy (ResizeBuffers and the others below), so tools hooking it see them: its methods then call the real
// swapchain inside Luma's scope
thread_local bool is_luma_own_call = false;

std::atomic<uintptr_t> reshade_begin = 0;
std::atomic<uintptr_t> reshade_end = 0;
std::atomic<bool> reshade_bridged = false;

// The real swapchain whose init window is open on this thread
thread_local IDXGISwapChain* init_window_swapchain = nullptr;

// The code that called ReShade's function is ReShade's too: its runtime reading the swapchain, not the game calling through its wrapper
// (whose forwarder returns to the game). Read from the stack, after the proxy method's own return address.
__declspec(noinline) bool IsCalledFromReShade(const void* return_address)
{
   std::array<void*, 8> frames = {};
   const USHORT count = CaptureStackBackTrace(0, ULONG(frames.size()), frames.data(), nullptr);
   for (USHORT i = 0; i + 1 < count; i++)
   {
      if (frames[i] == return_address)
         return IsReShadeCode(frames[i + 1]);
   }
   return false;
}

// Identical copies of Luma's outer Present: a tool hooks the function in the Present slot when the swapchain is created (Steam patches its
// code), so when the one in the slot has been patched, the slot moves to an untouched copy, which runs first and calls the patched one
constexpr size_t OUTER_COPIES = 4;
// The first bytes of each copy, before any tool saw them
constexpr size_t SIGNATURE_SIZE = 16;
using Signature = std::array<uint8_t, SIGNATURE_SIZE>;

Signature ReadSignature(const void* function)
{
   Signature signature;
   std::memcpy(signature.data(), function, SIGNATURE_SIZE);
   return signature;
}

// The outer Present ran Luma's prologue on this thread: the proxy's own Present, reached through other tools' hooks, doesn't again
thread_local DXGI::PresentFrame* outer_frame = nullptr;
thread_local IDXGISwapChain* outer_proxy = nullptr;
// Only a submitted frame between this thread's two ReShade callbacks can authorize a reset.
thread_local IDXGISwapChain* presented_proxy = nullptr;

struct ForwardingDepthGuard
{
   ForwardingDepthGuard() { forwarding_depth++; }

   ~ForwardingDepthGuard() { forwarding_depth--; }

   ForwardingDepthGuard(const ForwardingDepthGuard&) = delete;
   ForwardingDepthGuard& operator=(const ForwardingDepthGuard&) = delete;
};

// The proxy's interfaces, by the IDXGISwapChain version that adds them. Only those the real swapchain has are the proxy's: a game asking
// for IDXGISwapChain4 on an older DXGI must fail.
std::optional<uint32_t> GetProxiedVersion(REFIID riid)
{
   if (riid == __uuidof(IUnknown) || riid == __uuidof(IDXGIObject) || riid == __uuidof(IDXGIDeviceSubObject) || riid == __uuidof(IDXGISwapChain))
      return 0;
   if (riid == __uuidof(IDXGISwapChain1))
      return 1;
   if (riid == __uuidof(IDXGISwapChain2))
      return 2;
   if (riid == __uuidof(IDXGISwapChain3))
      return 3;
   if (riid == __uuidof(IDXGISwapChain4))
      return 4;
   return std::nullopt;
}

// A COM interface needs its virtuals. Every method forwards the game's call to the real swapchain through its vtable, so Luma's hooks and
// every other tool's see it, marked as the game's.
// Calling GetPrivateData here would be unsafe for other objects sharing the same IUnknown methods.
std::mutex proxy_mutex;
std::vector<IDXGISwapChain*> live_proxies;

class ProxiedSwapchain final : public IDXGISwapChain4
{
public:
   explicit ProxiedSwapchain(IDXGISwapChain* swapchain, bool frame_generation, bool above_reshade)
   {
      BindReal(swapchain, frame_generation, above_reshade);
      interface_version = real4 ? 4 : real3 ? 3
         : real2                            ? 2
         : real1                            ? 1
                                            : 0;
      visible_output = Handlers::OnSwapchainProxyCreated(real, above_reshade);
      // Its own vtable, Luma's outer Present in its Present slots, the compiler's methods after them
      void* const* compiled = *reinterpret_cast<void* const* const*>(static_cast<IDXGISwapChain4*>(this));
      vtable.assign(compiled, compiled + LumaMethodCount_IDXGISwapChain4);
      inner_present = vtable[LumaSlot_IDXGISwapChain_Present];
      inner_present1 = vtable[LumaSlot_IDXGISwapChain1_Present1];
      next_present = inner_present;
      next_present1 = inner_present1;
      vtable[LumaSlot_IDXGISwapChain_Present] = GetOuters().present[0];
      vtable[LumaSlot_IDXGISwapChain1_Present1] = GetOuters().present1[0];
      *reinterpret_cast<void**>(static_cast<IDXGISwapChain4*>(this)) = vtable.data();
      std::scoped_lock lock(proxy_mutex);
      live_proxies.push_back(this);
   }

   HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** object) override
   {
      if (!object)
         return E_POINTER;
      if (const std::optional<uint32_t> version = GetProxiedVersion(riid))
      {
         if (*version > interface_version)
         {
            *object = nullptr;
            return E_NOINTERFACE;
         }
         AddRef();
         *object = static_cast<IDXGISwapChain4*>(this);
         return S_OK;
      }
      // Refused rather than given from the real swapchain: callers fall back to the color space in the private data (Special K's GUID),
      // which Luma keeps on the real swapchain
      if (riid == SWAPCHAIN_TEST_IID)
      {
         *object = nullptr;
         return E_NOINTERFACE;
      }
      // Private and other interfaces (IDXGISwapChainMedia, a driver's) are the real swapchain's, as with ReShade
      ForwardingDepthGuard forwarding;
      return real->QueryInterface(riid, object);
   }

   ULONG STDMETHODCALLTYPE AddRef() override { return AddReference(); }

   ULONG AddReference() { return ++references; }

   ULONG STDMETHODCALLTYPE Release() override
   {
      // Keep the fallback separate from a detour on the COM entry.
      const volatile ULONG count = ReleaseReference();
      return count;
   }

   ULONG ReleaseReference()
   {
      const ULONG count = --references;
      if (count == 0)
      {
         {
            std::scoped_lock lock(proxy_mutex);
            std::erase(live_proxies, this);
         }
         ReleaseReal();
         delete this;
      }
      return count;
   }

   HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID name, UINT size, const void* data) override
   {
      // In Mirror the real swapchain's color space is Luma's (its own SetColorSpace1 records it): ReShade's wrapper writes the game's
      if (name == COLOR_SPACE_GUID && IsReShadeCode(_ReturnAddress()) && DXGI::GetReShadeSwapchainView(real) != ReShadeSwapchainView::SameAsOverlay)
         return S_OK;
      const HRESULT result = ForwardKeepingInitWindow([&] { return real->SetPrivateData(name, size, data); });
      if (SUCCEEDED(result) && name == Compatibility::ReShade::ABI::DXGI_WRAPPER)
      {
         IDXGISwapChain* wrapper = nullptr;
         if (data && size == sizeof(wrapper) && IsReShadeCode(_ReturnAddress()))
            std::memcpy(&wrapper, data, sizeof(wrapper));
         reshade_wrapper.store(wrapper);
      }
      return result;
   }

   HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID name, const IUnknown* unknown) override
   {
      const HRESULT result = ForwardEndingInitWindow([&] { return real->SetPrivateDataInterface(name, unknown); });
      if (SUCCEEDED(result) && name == Compatibility::ReShade::ABI::DXGI_WRAPPER)
         reshade_wrapper.store(nullptr);
      return result;
   }

   HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID name, UINT* size, void* data) override
   {
      return ForwardKeepingInitWindow([&] { return real->GetPrivateData(name, size, data); });
   }

   HRESULT STDMETHODCALLTYPE GetParent(REFIID riid, void** parent) override
   {
      return ForwardEndingInitWindow([&] { return real->GetParent(riid, parent); });
   }

   HRESULT STDMETHODCALLTYPE GetDevice(REFIID riid, void** device) override
   {
      return ForwardEndingInitWindow([&] { return real->GetDevice(riid, device); });
   }

   HRESULT STDMETHODCALLTYPE Present(UINT sync_interval, UINT flags) override
   {
      return ForwardPresent(sync_interval, flags, nullptr, false);
   }

   // An overlay that hooked the proxy (Steam does) calls these from its Present, before the proxy's, and gets the real buffers composed
   // first; the return address is its own. ReShade is answered first: its calls are the game's except inside its windows.
   HRESULT STDMETHODCALLTYPE GetBuffer(UINT index, REFIID riid, void** buffer) override
   {
      const void* caller = _ReturnAddress();
      if (const std::optional<HRESULT> result = AnswerReShadeCall(caller, [&] { return real->GetBuffer(index, riid, buffer); }))
         return *result;
      if (DXGI::UsesRealBuffers(caller))
      {
         DXGI::OnOverlayBufferRequest(real);
         return real->GetBuffer(index, riid, buffer);
      }
      if (is_hosted && !Scope::IsActive())
      {
         if (const auto result = DXGI::GetGameBuffer(real, index, riid, buffer, caller))
            return *result;
         Scope::Guard scope;
         return real->GetBuffer(index, riid, buffer);
      }
      return ForwardKeepingInitWindow([&] { return real->GetBuffer(index, riid, buffer); });
   }

   HRESULT STDMETHODCALLTYPE SetFullscreenState(BOOL fullscreen, IDXGIOutput* output) override
   {
      // A tail jump lets overlay detours follow the COM entry into the fallback used by cached native calls.
      const volatile HRESULT result = ForwardSetFullscreenState(fullscreen, output);
      return result;
   }

   HRESULT ForwardSetFullscreenState(BOOL fullscreen, IDXGIOutput* output)
   {
      if (is_hosted && !Scope::IsActive())
      {
         EndInitWindow();
         return DXGI::SetFrameGenerationFullscreen(real, fullscreen, output);
      }
      return ForwardEndingInitWindow([&] { return real->SetFullscreenState(fullscreen, output); });
   }

   HRESULT STDMETHODCALLTYPE GetFullscreenState(BOOL* fullscreen, IDXGIOutput** output) override
   {
      if (is_hosted && !Scope::IsActive())
      {
         const auto game_fullscreen = DXGI::GetGameFullscreen(real);
         Scope::Guard scope;
         const HRESULT result = real->GetFullscreenState(fullscreen, output);
         if (SUCCEEDED(result) && fullscreen && game_fullscreen)
            *fullscreen = *game_fullscreen;
         return result;
      }
      return ForwardKeepingInitWindow([&] { return real->GetFullscreenState(fullscreen, output); });
   }

   HRESULT STDMETHODCALLTYPE GetDesc(DXGI_SWAP_CHAIN_DESC* desc) override
   {
      const void* caller = _ReturnAddress();
      // ReShade registers input using OutputWindow even when it needs the real
      // buffer description. The hidden DX11 carrier never receives game input.
      const auto output_desc = [&] {
         const HRESULT result = real->GetDesc(desc);
         if (SUCCEEDED(result) && desc)
            desc->OutputWindow = Display::D3D11::D3D12SwapchainProxy::GetGameWindow(desc->OutputWindow);
         return result;
      };
      if (const auto result = AnswerReShadeCall(caller, output_desc))
         return *result;
      if (DXGI::UsesRealBuffers(caller))
      {
         Scope::Guard scope;
         return output_desc();
      }
      if (is_hosted && !Scope::IsActive())
      {
         Scope::Guard scope;
         const HRESULT result = real->GetDesc(desc);
         if (SUCCEEDED(result) && desc)
            DXGI::ApplyGameDesc(real, *desc);
         return result;
      }
      return ForwardKeepingInitWindow([&] { return real->GetDesc(desc); });
   }

   HRESULT STDMETHODCALLTYPE ResizeBuffers(UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags) override
   {
      return ForwardResizeBuffers(count, width, height, format, flags, _ReturnAddress());
   }

   // Nonvirtual, as the ones below: an overlay that patched the entry point of the virtual one (Steam) calls DXGI's with the proxy, whose
   // hook comes back here
   // Never wait on the window thread for a Present that may itself need to pump messages.
   struct OutputUse
   {
      std::atomic_flag* owner;
      bool busy;

      explicit OutputUse(std::atomic_flag& flag) : owner(Scope::IsActive() ? nullptr : &flag),
                                                   busy(owner && owner->test_and_set(std::memory_order_acquire)) {}

      ~OutputUse()
      {
         if (owner && !busy)
            owner->clear(std::memory_order_release);
      }
   };

   HRESULT ForwardResizeBuffers(UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags, const void* caller)
   {
      const OutputUse use(output_busy);
      if (use.busy)
         return DXGI_ERROR_WAS_STILL_DRAWING;
      const HRESULT result = ResizeInner(count, width, height, format, flags, caller);
      return FinishResize(result, caller);
   }

   enum class Boundary
   {
      Present,
      ReShadeFinish
   };

   HRESULT FinishResize(HRESULT result, const void* caller)
   {
      // ReShade has dropped its views and will rebuild them when this call returns.
      if (result == S_OK && !Scope::IsActive() && (above_reshade || !IsReShadeBridged() || IsReShadeCode(caller)))
      {
         reset_failed = false;
         output_pending.store(false, std::memory_order_relaxed);
         OpenInitWindow(caller);
      }
      return result;
   }

   HRESULT ResizeInner(UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags, const void* caller)
   {
      if (pending_reset)
      {
         EndInitWindow();
         if (std::exchange(pending_reset->forwarded, true))
            return DXGI_ERROR_INVALID_CALL;
         Handlers::CommitOutput(real);
         OpenInitWindowAtCreation();
         return S_OK;
      }
      HRESULT result = E_FAIL;
      if (std::exchange(is_luma_own_call, false))
      {
         EndInitWindow();
         Scope::Guard scope;
         if (frame_generation && !DXGI::SuspendFrameGeneration(real))
            return DXGI_ERROR_WAS_STILL_DRAWING;
         result = real->ResizeBuffers(count, width, height, format, flags);
      }
      else if (is_hosted && !Scope::IsActive())
      {
         EndInitWindow();
         result = DXGI::ResizeFrameGenerationSwapchain(real, count, width, height, format, flags);
      }
      else
      {
         result = ForwardEndingInitWindow([&] { return real->ResizeBuffers(count, width, height, format, flags); });
      }
      OpenInitWindow(caller);
      return result;
   }

   HRESULT STDMETHODCALLTYPE ResizeTarget(const DXGI_MODE_DESC* mode) override
   {
      return ForwardEndingInitWindow([&] { return real->ResizeTarget(mode); });
   }

   HRESULT STDMETHODCALLTYPE GetContainingOutput(IDXGIOutput** output) override
   {
      return ForwardEndingInitWindow([&] { return real->GetContainingOutput(output); });
   }

   HRESULT STDMETHODCALLTYPE GetFrameStatistics(DXGI_FRAME_STATISTICS* statistics) override
   {
      return ForwardEndingInitWindow([&] { return (visible_output ? visible_output : real)->GetFrameStatistics(statistics); });
   }

   HRESULT STDMETHODCALLTYPE GetLastPresentCount(UINT* count) override
   {
      return ForwardEndingInitWindow([&] { return (visible_output ? visible_output : real)->GetLastPresentCount(count); });
   }

   HRESULT STDMETHODCALLTYPE GetDesc1(DXGI_SWAP_CHAIN_DESC1* desc) override
   {
      const void* caller = _ReturnAddress();
      if (const auto result = AnswerReShadeCall(caller, [&] { return real1->GetDesc1(desc); }))
         return *result;
      if (DXGI::UsesRealBuffers(caller))
      {
         Scope::Guard scope;
         return real1->GetDesc1(desc);
      }
      if (is_hosted && !Scope::IsActive())
      {
         Scope::Guard scope;
         const HRESULT result = real1->GetDesc1(desc);
         if (SUCCEEDED(result) && desc)
            DXGI::ApplyGameDesc(real, *desc);
         return result;
      }
      return ForwardKeepingInitWindow([&] { return real1->GetDesc1(desc); });
   }

   HRESULT STDMETHODCALLTYPE GetFullscreenDesc(DXGI_SWAP_CHAIN_FULLSCREEN_DESC* desc) override
   {
      return ForwardEndingInitWindow([&] { return real1->GetFullscreenDesc(desc); });
   }

   HRESULT STDMETHODCALLTYPE GetHwnd(HWND* window) override
   {
      const HRESULT result = ForwardKeepingInitWindow([&] { return real1->GetHwnd(window); });
      if (SUCCEEDED(result) && window)
         *window = Display::D3D11::D3D12SwapchainProxy::GetGameWindow(*window);
      return result;
   }

   HRESULT STDMETHODCALLTYPE GetCoreWindow(REFIID riid, void** window) override
   {
      return ForwardKeepingInitWindow([&] { return real1->GetCoreWindow(riid, window); });
   }

   HRESULT STDMETHODCALLTYPE Present1(UINT sync_interval, UINT flags, const DXGI_PRESENT_PARAMETERS* parameters) override
   {
      return ForwardPresent(sync_interval, flags, parameters, true);
   }

   BOOL STDMETHODCALLTYPE IsTemporaryMonoSupported() override
   {
      return ForwardEndingInitWindow([&] { return real1->IsTemporaryMonoSupported(); });
   }

   HRESULT STDMETHODCALLTYPE GetRestrictToOutput(IDXGIOutput** output) override
   {
      return ForwardEndingInitWindow([&] { return real1->GetRestrictToOutput(output); });
   }

   HRESULT STDMETHODCALLTYPE SetBackgroundColor(const DXGI_RGBA* color) override
   {
      return ForwardEndingInitWindow([&] { return real1->SetBackgroundColor(color); });
   }

   HRESULT STDMETHODCALLTYPE GetBackgroundColor(DXGI_RGBA* color) override
   {
      return ForwardEndingInitWindow([&] { return real1->GetBackgroundColor(color); });
   }

   HRESULT STDMETHODCALLTYPE SetRotation(DXGI_MODE_ROTATION rotation) override
   {
      return ForwardEndingInitWindow([&] { return real1->SetRotation(rotation); });
   }

   HRESULT STDMETHODCALLTYPE GetRotation(DXGI_MODE_ROTATION* rotation) override
   {
      return ForwardEndingInitWindow([&] { return real1->GetRotation(rotation); });
   }

   HRESULT STDMETHODCALLTYPE SetSourceSize(UINT width, UINT height) override
   {
      return ForwardEndingInitWindow([&] { return real2->SetSourceSize(width, height); });
   }

   HRESULT STDMETHODCALLTYPE GetSourceSize(UINT* width, UINT* height) override
   {
      return ForwardEndingInitWindow([&] { return real2->GetSourceSize(width, height); });
   }

   HRESULT STDMETHODCALLTYPE SetMaximumFrameLatency(UINT latency) override
   {
      return ForwardEndingInitWindow([&] { return real2->SetMaximumFrameLatency(latency); });
   }

   HRESULT STDMETHODCALLTYPE GetMaximumFrameLatency(UINT* latency) override
   {
      return ForwardEndingInitWindow([&] { return real2->GetMaximumFrameLatency(latency); });
   }

   HANDLE STDMETHODCALLTYPE GetFrameLatencyWaitableObject() override
   {
      return ForwardEndingInitWindow([&] { return real2->GetFrameLatencyWaitableObject(); });
   }

   HRESULT STDMETHODCALLTYPE SetMatrixTransform(const DXGI_MATRIX_3X2_F* matrix) override
   {
      return ForwardEndingInitWindow([&] { return real2->SetMatrixTransform(matrix); });
   }

   HRESULT STDMETHODCALLTYPE GetMatrixTransform(DXGI_MATRIX_3X2_F* matrix) override
   {
      return ForwardEndingInitWindow([&] { return real2->GetMatrixTransform(matrix); });
   }

   UINT STDMETHODCALLTYPE GetCurrentBackBufferIndex() override
   {
      const void* caller = _ReturnAddress();
      if (const std::optional<UINT> index = AnswerReShadeCall(caller, [&] { return real3->GetCurrentBackBufferIndex(); }))
         return *index;
      if (DXGI::UsesRealBuffers(caller))
      {
         DXGI::OnOverlayBufferRequest(real);
         return real3->GetCurrentBackBufferIndex();
      }
      if (is_hosted && !Scope::IsActive())
      {
         EndInitWindow();
         if (const auto index = DXGI::GetGameBufferIndex(real, caller))
            return *index;
         Scope::Guard scope;
         return real3->GetCurrentBackBufferIndex();
      }
      return ForwardEndingInitWindow([&] { return real3->GetCurrentBackBufferIndex(); });
   }

   HRESULT STDMETHODCALLTYPE CheckColorSpaceSupport(DXGI_COLOR_SPACE_TYPE color_space, UINT* support) override
   {
      return ForwardKeepingInitWindow([&] { return real3->CheckColorSpaceSupport(color_space, support); });
   }

   // ReShade's wrapper resets its runtime here when the value changes, and reads the swapchain again once this returns
   HRESULT STDMETHODCALLTYPE SetColorSpace1(DXGI_COLOR_SPACE_TYPE color_space) override
   {
      // Keep a Steam-hookable prologue: avoid a tail-jump stub and avoid `mov r8, [rsp+...]` (4C 8B 44 24), which Steam's x64 decoder rejects.
      const void* volatile caller = _ReturnAddress();
      const volatile HRESULT result = ForwardSetColorSpace1(color_space, caller);
      return result;
   }

   HRESULT SetColorSpaceFromCachedCall(DXGI_COLOR_SPACE_TYPE color_space, const void* caller)
   {
      return ForwardSetColorSpace1(color_space, caller);
   }

   HRESULT ForwardSetColorSpace1(DXGI_COLOR_SPACE_TYPE color_space, const void* caller)
   {
      HRESULT result = E_FAIL;
      if (std::exchange(is_luma_own_call, false))
      {
         EndInitWindow();
         Scope::Guard scope;
         result = is_hosted ? DXGI::SetFrameGenerationColorSpace(real3, color_space) : real3->SetColorSpace1(color_space);
      }
      else if (is_hosted && !Scope::IsActive())
      {
         EndInitWindow();
         result = DXGI::SetFrameGenerationColorSpace(real3, color_space);
      }
      else
      {
         result = ForwardEndingInitWindow([&] { return real3->SetColorSpace1(color_space); });
      }
      OpenInitWindow(caller);
      return result;
   }

   HRESULT STDMETHODCALLTYPE ResizeBuffers1(UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags, const UINT* node_masks, IUnknown* const* queues) override
   {
      return ForwardResizeBuffers1(count, width, height, format, flags, node_masks, queues, _ReturnAddress());
   }

   HRESULT ForwardResizeBuffers1(UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags, const UINT* node_masks, IUnknown* const* queues,
      const void* caller)
   {
      const OutputUse use(output_busy);
      if (use.busy)
         return DXGI_ERROR_WAS_STILL_DRAWING;
      return FinishResize(ResizeInner1(count, width, height, format, flags, node_masks, queues, caller), caller);
   }

   HRESULT ResizeInner1(UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags, const UINT* node_masks, IUnknown* const* queues, const void* caller)
   {
      EndInitWindow();
      std::vector<ComPtr<IUnknown>> unwrapped_refs;
      std::vector<IUnknown*> unwrapped_queues;
      if (frame_generation && above_reshade && queues && !Scope::IsActive())
      {
         UINT queue_count = count;
         if (queue_count == 0)
         {
            Scope::Guard scope;
            DXGI_SWAP_CHAIN_DESC1 desc = {};
            queue_count = (real1 && SUCCEEDED(real1->GetDesc1(&desc))) ? desc.BufferCount : 1;
         }
         unwrapped_refs.reserve(queue_count);
         unwrapped_queues.resize(queue_count);
         for (UINT i = 0; i < queue_count; ++i)
         {
            ComPtr<IUnknown> native_queue;
            if (queues[i] && SUCCEEDED(queues[i]->QueryInterface(RESHADE_UNWRAPPED_OBJECT_IID, &native_queue)))
            {
               unwrapped_queues[i] = native_queue.Get();
               unwrapped_refs.push_back(std::move(native_queue));
            }
            else
               unwrapped_queues[i] = queues[i];
         }
         queues = unwrapped_queues.data();
      }
      const HRESULT result = is_hosted && !Scope::IsActive()
         ? DXGI::ResizeFrameGenerationSwapchain(real3, count, width, height, format, flags, node_masks, queues)
         : ForwardEndingInitWindow([&] { return real3->ResizeBuffers1(count, width, height, format, flags, node_masks, queues); });
      OpenInitWindow(caller);
      return result;
   }

   HRESULT STDMETHODCALLTYPE SetHDRMetaData(DXGI_HDR_METADATA_TYPE type, UINT size, void* metadata) override
   {
      if (std::exchange(is_luma_own_call, false))
      {
         EndInitWindow();
         Scope::Guard scope;
         return real4->SetHDRMetaData(type, size, metadata);
      }
      if (is_hosted && !Scope::IsActive())
      {
         EndInitWindow();
         return DXGI::SetFrameGenerationHdrMetadata(real4, type, size, metadata);
      }
      return ForwardEndingInitWindow([&] { return real4->SetHDRMetaData(type, size, metadata); });
   }

   void PresentEvent()
   {
      const OutputUse use(output_busy);
      if (use.busy)
         return;
      DXGI::RunPresentWorkAtEvent(real);
   }

   void FinishPresentEvent()
   {
      const OutputUse use(output_busy);
      if (use.busy || Scope::IsActive())
         return;
      matched_finish = true;
      CommitChanges(Boundary::ReShadeFinish);
   }

   bool CanResetViews() const
   {
      return matched_finish && !reset_failed && reshade_wrapper.load();
   }

   bool ViewsReleased() const
   {
      return pending_reset && pending_reset->forwarded;
   }

   // Nonvirtual: recovering a cached native hook must not re-enter an overlay's patched Present entry point.
   HRESULT ForwardPresent(UINT sync_interval, UINT flags, const DXGI_PRESENT_PARAMETERS* parameters, bool present1)
   {
      if (outer_proxy == this)
         return PresentInner(sync_interval, flags, parameters, present1);
      // A cached entry already passed the tool that called it. Use the same transaction without invoking that tool again.
      return PresentOutput({sync_interval, flags, parameters, OUTER_COPIES, present1});
   }

   HRESULT PresentInner(UINT sync_interval, UINT flags, const DXGI_PRESENT_PARAMETERS* parameters, bool present1)
   {
      EndInitWindow();
      auto* frame = outer_frame && outer_frame->swapchain == real ? std::exchange(outer_frame, nullptr) : nullptr;
      return DXGI::PresentForGame(real, sync_interval, flags, parameters, present1, frame);
   }

   // The proxy's creation returned: ReShade wraps it and reads it next
   void OpenInitWindowAtCreation()
   {
      if (DXGI::GetReShadeSwapchainView(real) == ReShadeSwapchainView::RealInsideWindows)
         init_window_swapchain = real;
   }

   void EndInitWindow()
   {
      if (init_window_swapchain == real)
         init_window_swapchain = nullptr;
   }

private:
   void BindReal(IDXGISwapChain* swapchain, bool generation, bool reshade)
   {
      real = swapchain;
      frame_generation = generation;
      above_reshade = reshade;
      is_hosted = generation || reshade;
      real->QueryInterface(IID_PPV_ARGS(&real1));
      real->QueryInterface(IID_PPV_ARGS(&real2));
      real->QueryInterface(IID_PPV_ARGS(&real3));
      real->QueryInterface(IID_PPV_ARGS(&real4));
      // The versions borrow the proxy's reference to real.
      for (IUnknown* version : {static_cast<IUnknown*>(real1), static_cast<IUnknown*>(real2), static_cast<IUnknown*>(real3), static_cast<IUnknown*>(real4)})
         if (version)
            version->Release();
      ProxiedSwapchain* self = this;
      real->SetPrivateData(PROXY_GUID, sizeof(self), &self);
   }

   void ReleaseReal()
   {
      if (!real)
         return;
      real->SetPrivateData(PROXY_GUID, 0, nullptr);
      Handlers::ReleaseRealSwapchain(std::exchange(real, nullptr), frame_generation);
      real1 = nullptr;
      real2 = nullptr;
      real3 = nullptr;
      real4 = nullptr;
   }

   struct Reset
   {
      bool forwarded = false;
   };

   // ReShade and downstream overlays release their views before forwarding ResizeBuffers.
   // Consume the request there, so they rebuild against the final binding on return.
   void ResetViews(IDXGISwapChain* wrapper, const DXGI_SWAP_CHAIN_DESC1& game)
   {
      Reset reset;
      pending_reset = &reset;
      const HRESULT result = wrapper->ResizeBuffers(game.BufferCount, game.Width, game.Height, game.Format, game.Flags);
      pending_reset = nullptr;
      if (!reset.forwarded || FAILED(result))
      {
         reset_failed = true;
         Log::Warning("ReShade: view reset failed (0x{:08X}, forwarded {}). Automatic reset disabled until game resize", uint32_t(result), reset.forwarded);
      }
      else
         Log::Info("ReShade: rebuilt swapchain views after output change");
   }

   void CommitChanges(Boundary boundary)
   {
      if (Scope::IsActive() || !output_pending.load(std::memory_order_acquire) || !DXGI::IsPresentIdle(real))
         return;
      const bool bridged = !above_reshade && IsReShadeBridged();
      IDXGISwapChain* wrapper = bridged && boundary == Boundary::ReShadeFinish && !reset_failed ? reshade_wrapper.load() : nullptr;
      DXGI_SWAP_CHAIN_DESC1 game = {};
      if (wrapper && (!real1 || FAILED(GetDesc1(&game))))
         return;
      if (!output_pending.exchange(false) || (bridged && !wrapper))
         return;
      Scope::Guard scope;
      if (wrapper)
      {
         if (!frame_generation || DXGI::SuspendFrameGeneration(real))
            ResetViews(wrapper, game);
      }
      else
         Handlers::CommitOutput(real);
   }

   // A frame generation swapchain presents the final images through DXGI's Present, where tools hooked on it see them (XeSS-FG and FSR FG
   // from their own threads): a tool's Present on the proxy would hold its lock (the Steam overlay's) while the provider's thread waits on
   // it. So the proxy's own Present, as when frame generation started on and no tool hooked the proxy.
   void* NextPresent(bool present1, size_t entry, bool& attached)
   {
      const auto& outers = GetOuters();
      const uint32_t slot = present1 ? LumaSlot_IDXGISwapChain1_Present1 : LumaSlot_IDXGISwapChain_Present;
      void* inner = present1 ? inner_present1 : inner_present;
      auto& next = present1 ? next_present1 : next_present;
      if (Reclaim(slot, present1 ? outers.present1 : outers.present, present1 ? outers.present1_signatures : outers.present_signatures, next))
      {
         attached = true;
         // The newly discovered hook may be the caller. Chain it starting with the next frame.
         Log::Verbose("DXGI: overlay attached to {} entry {} on proxy {}, {} presentation", present1 ? "Present1" : "Present",
            entry, static_cast<void*>(this), frame_generation ? "provider" : "proxy");
         Handlers::OnPresentHookChanged(real);
         return inner;
      }
      return frame_generation ? inner : next.load(std::memory_order_acquire);
   }

   using PresentFunction = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain4* self, UINT sync_interval, UINT flags);
   using Present1Function = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain4* self, UINT sync_interval, UINT flags, const DXGI_PRESENT_PARAMETERS* parameters);

   // Keep the COM entries independent of compiler-generated TLS lookups. Steam's x64
   // overlay cannot hook an entry beginning with the RIP-relative TLS index load.
   struct PresentCall
   {
      UINT sync_interval;
      UINT flags;
      const DXGI_PRESENT_PARAMETERS* parameters;
      size_t entry;
      bool present1;
   };

   __forceinline HRESULT PresentOutput(const PresentCall& call)
   {
      const auto [sync_interval, requested_flags, parameters, entry, present1] = call;
      UINT flags = requested_flags;
      const bool cached = entry == OUTER_COPIES;
      const auto invoke = [&](void* next) {
         if (cached)
            return PresentInner(sync_interval, flags, parameters, present1);
         return present1 ? reinterpret_cast<Present1Function>(next)(this, sync_interval, flags, parameters)
                         : reinterpret_cast<PresentFunction>(next)(this, sync_interval, flags);
      };
      if (outer_proxy == this)
         return invoke(present1 ? inner_present1 : inner_present);

      IDXGISwapChain* const event_chain = DXGI::CloseThirdPartyWorkWindowAtPresent();
      const OutputUse use(output_busy);
      if (use.busy)
         return DXGI_ERROR_WAS_STILL_DRAWING;
      bool at_event = false;
      bool attached = false;
      HRESULT result;
      bool accepted = false;
      {
         at_event = event_chain == real;
         EndInitWindow();
         void* const next = NextPresent(present1, entry, attached);

         struct OuterScope
         {
            IDXGISwapChain* previous_proxy;
            DXGI::PresentFrame* previous_frame;

            ~OuterScope()
            {
               outer_frame = previous_frame;
               outer_proxy = previous_proxy;
            }
         } scope{std::exchange(outer_proxy, this), std::exchange(outer_frame, nullptr)};

         DXGI::PresentFrame frame{real, DXGI::PresentPrologue(real, sync_interval, flags), visible_output != nullptr};
         if (frame.is_game && !attached && DXGI::IsPresentIdle(real))
            Handlers::PublishOverlayColorSpace(real);
         outer_frame = &frame;
         result = invoke(next);
         const bool forwarded = outer_frame == nullptr;
         outer_frame = nullptr;
         result = DXGI::FinishStagedPresent(frame, result);
         accepted = frame.is_game && forwarded && result == S_OK;
         if (accepted)
            output_pending = Handlers::HasPendingOutput(real);
      }
      if (accepted && !outer_proxy && !(flags & (DXGI_PRESENT_TEST | DXGI_PRESENT_DO_NOT_WAIT)))
      {
         if (at_event)
            presented_proxy = this;
         else if (!cached && !attached) // A cached or newly attached caller can still hold an overlay lock.
            CommitChanges(Boundary::Present);
      }
      return result;
   }

   template <size_t Copy>
   static HRESULT STDMETHODCALLTYPE OuterPresent(IDXGISwapChain4* self, UINT sync_interval, UINT flags)
   {
      return static_cast<ProxiedSwapchain*>(self)->PresentOutput({sync_interval, flags, nullptr, Copy, false});
   }

   template <size_t Copy>
   static HRESULT STDMETHODCALLTYPE OuterPresent1(IDXGISwapChain4* self, UINT sync_interval, UINT flags, const DXGI_PRESENT_PARAMETERS* parameters)
   {
      return static_cast<ProxiedSwapchain*>(self)->PresentOutput({sync_interval, flags, parameters, Copy, true});
   }

   struct Outers
   {
      std::array<void*, OUTER_COPIES> present;
      std::array<void*, OUTER_COPIES> present1;
      std::array<Signature, OUTER_COPIES> present_signatures;
      std::array<Signature, OUTER_COPIES> present1_signatures;
   };

   template <size_t... Copies>
   static Outers MakeOuters(std::index_sequence<Copies...>)
   {
      Outers outers = {{reinterpret_cast<void*>(&OuterPresent<Copies>)...}, {reinterpret_cast<void*>(&OuterPresent1<Copies>)...}};
      for (size_t i = 0; i < OUTER_COPIES; i++)
      {
         outers.present_signatures[i] = ReadSignature(outers.present[i]);
         outers.present1_signatures[i] = ReadSignature(outers.present1[i]);
      }
      return outers;
   }

   // Made with the first proxy, before any tool saw one
   static const Outers& GetOuters()
   {
      static const Outers OUTERS = MakeOuters(std::make_index_sequence<OUTER_COPIES>());
      return OUTERS;
   }

   // Luma's outer Present in the slot, untouched: a tool that replaced the slot or patched the outer Present there comes after it now (it
   // calls what it hooked, an outer Present, which then goes on to the proxy's own)
   bool Reclaim(uint32_t slot, const std::array<void*, OUTER_COPIES>& copies, const std::array<Signature, OUTER_COPIES>& signatures, std::atomic<void*>& next)
   {
      std::atomic_ref<void*> entry(vtable[slot]);
      void* current = entry.load(std::memory_order_acquire);
      const auto is_untouched = [&](size_t i) { return ReadSignature(copies[i]) == signatures[i]; };
      const auto found = std::ranges::find(copies, current);
      if (found != copies.end() && is_untouched(size_t(found - copies.begin())))
         return false;

      // Publish the continuation before another thread can enter the new slot. Never overwrite a newer hook.
      std::scoped_lock lock(reclaim_mutex);
      if (entry.load() != current)
         return false;
      for (size_t i = 0; i < OUTER_COPIES; i++)
      {
         if (copies[i] == current || copies[i] == next.load() || !is_untouched(i))
            continue;
         void* previous = next.exchange(current);
         if (entry.compare_exchange_strong(current, copies[i]))
            return true;
         next.store(previous);
         break;
      }
      return false;
   }

   std::mutex reclaim_mutex;
   std::vector<void*> vtable;
   void* inner_present = nullptr; // The compiler's Present (a tool may have patched its code: it still runs after Luma's outer one)
   void* inner_present1 = nullptr;
   std::atomic<void*> next_present = nullptr; // What the outer Present calls: a tool's function, or the inner Present
   std::atomic<void*> next_present1 = nullptr;

   // The game's call. A method outside what ReShade's runtime reads when it initialises ends this swapchain's init window.
   template <typename Call>
   auto ForwardEndingInitWindow(Call call) -> decltype(call())
   {
      EndInitWindow();
      ForwardingDepthGuard forwarding;
      return call();
   }

   template <typename Call>
   static auto ForwardKeepingInitWindow(Call call) -> decltype(call())
   {
      ForwardingDepthGuard forwarding;
      return call();
   }

   bool IsInReShadeWindow(const void* caller) const
   {
      return DXGI::IsThirdPartyWorkWindowOpenFor(real) || (init_window_swapchain == real && IsCalledFromReShade(caller));
   }

   // A read from ReShade's code (SwapchainProxy::ReShadeSwapchainView): from the real swapchain inside its window, the game's view otherwise,
   // including nested calls. Empty when ReShade isn't the caller or acts as an overlay.
   template <typename Call>
   std::optional<std::invoke_result_t<Call>> AnswerReShadeCall(const void* caller, Call call)
   {
      if (!IsReShadeCode(caller))
         return std::nullopt;
      const ReShadeSwapchainView view = DXGI::GetReShadeSwapchainView(real);
      if (view == ReShadeSwapchainView::SameAsOverlay)
         return std::nullopt;
      if (view == ReShadeSwapchainView::RealInsideWindows && IsInReShadeWindow(caller))
      {
         Scope::Guard scope;
         return call();
      }
      Scope::Suspension suspension;
      ForwardingDepthGuard forwarding;
      return call();
   }

   // A resize or color space change returned to ReShade's wrapper, which reads the swapchain again next
   void OpenInitWindow(const void* caller)
   {
      if (IsReShadeCode(caller) && DXGI::GetReShadeSwapchainView(real) == ReShadeSwapchainView::RealInsideWindows)
         init_window_swapchain = real;
   }

   std::atomic<ULONG> references = 1;
   IDXGISwapChain* real = nullptr; // Owned (the reference the creation returned)
   IDXGISwapChain* visible_output = nullptr; // Borrowed from the interop state attached to real
   // Weak: the same object
   IDXGISwapChain1* real1 = nullptr;
   IDXGISwapChain2* real2 = nullptr;
   IDXGISwapChain3* real3 = nullptr;
   IDXGISwapChain4* real4 = nullptr;
   bool frame_generation = false;
   bool above_reshade = false;
   bool is_hosted = false;
   uint32_t interface_version = 0;
   // Weak, used only during the matching wrapper's finish_present callback.
   std::atomic<IDXGISwapChain*> reshade_wrapper = nullptr;
   Reset* pending_reset = nullptr;
   std::atomic<bool> matched_finish = false;
   std::atomic<bool> reset_failed = false;
   std::atomic<bool> output_pending = false;
   std::atomic_flag output_busy = ATOMIC_FLAG_INIT;
};

ProxiedSwapchain* FindProxy(IDXGISwapChain* swapchain)
{
   ProxiedSwapchain* proxy = nullptr;
   UINT size = sizeof(proxy);
   if (!swapchain || FAILED(swapchain->GetPrivateData(PROXY_GUID, &size, &proxy)) || size != sizeof(proxy))
      return nullptr;
   return proxy;
}
} // namespace

void Wrap(IDXGISwapChain** swapchain, bool frame_generation, bool above_reshade)
{
   if (!swapchain || !*swapchain || FindProxy(*swapchain))
      return;
   ProxiedSwapchain* proxy = new ProxiedSwapchain(*swapchain, frame_generation, above_reshade);
   *swapchain = proxy;
   proxy->OpenInitWindowAtCreation();
}

void Wrap(IDXGISwapChain1** swapchain, bool frame_generation, bool above_reshade)
{
   if (!swapchain || !*swapchain || FindProxy(*swapchain))
      return;
   // The real reference moves into the proxy, through its base interface
   IDXGISwapChain* base = nullptr;
   (*swapchain)->QueryInterface(IID_PPV_ARGS(&base));
   (*swapchain)->Release();
   ProxiedSwapchain* proxy = new ProxiedSwapchain(base, frame_generation, above_reshade);
   *swapchain = proxy;
   proxy->OpenInitWindowAtCreation();
}

bool HasProxy(IDXGISwapChain* swapchain)
{
   return FindProxy(swapchain) != nullptr;
}

void MarkAboveReShade(IDXGISwapChain* native)
{
   constexpr uint8_t MARK = 1;
   native->SetPrivateData(ABOVE_RESHADE_GUID, sizeof(MARK), &MARK);
}

bool IsAboveReShade(IDXGISwapChain* native)
{
   uint8_t mark = 0;
   UINT size = sizeof(mark);
   return native && SUCCEEDED(native->GetPrivateData(ABOVE_RESHADE_GUID, &size, &mark));
}

bool CanResetReShadeViews(IDXGISwapChain* swapchain)
{
   const auto* proxy = FindProxy(swapchain);
   return proxy && proxy->CanResetViews();
}

// Cached COM calls can target the proxy even while its real swapchain is detached.
ProxiedSwapchain* FindLiveProxy(IDXGISwapChain* swapchain)
{
   std::scoped_lock lock(proxy_mutex);
   return std::ranges::contains(live_proxies, swapchain) ? static_cast<ProxiedSwapchain*>(swapchain) : nullptr;
}

void PresentEvent(IDXGISwapChain* swapchain)
{
   presented_proxy = nullptr;
   if (auto* proxy = FindLiveProxy(swapchain))
      proxy->PresentEvent();
   else
      DXGI::RunPresentWorkAtEvent(swapchain);
}

void FinishPresentEvent(IDXGISwapChain* swapchain)
{
   if (std::exchange(presented_proxy, nullptr) != swapchain)
      return;
   if (auto* proxy = FindLiveProxy(swapchain))
      proxy->FinishPresentEvent();
}

std::optional<ULONG> AddRefIfProxy(IDXGISwapChain* swapchain)
{
   auto* proxy = FindLiveProxy(swapchain);
   return proxy ? std::optional(proxy->AddReference()) : std::nullopt;
}

std::optional<ULONG> ReleaseIfProxy(IDXGISwapChain* swapchain)
{
   auto* proxy = FindLiveProxy(swapchain);
   return proxy ? std::optional(proxy->ReleaseReference()) : std::nullopt;
}

std::optional<HRESULT> PresentIfProxy(IDXGISwapChain* swapchain, UINT sync_interval, UINT flags,
   const DXGI_PRESENT_PARAMETERS* parameters, bool present1)
{
   ProxiedSwapchain* proxy = FindLiveProxy(swapchain);
   return proxy ? std::optional(proxy->ForwardPresent(sync_interval, flags, parameters, present1)) : std::nullopt;
}

std::optional<HRESULT> ResizeBuffersIfProxy(IDXGISwapChain* swapchain, UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags, const void* caller)
{
   ProxiedSwapchain* proxy = FindLiveProxy(swapchain);
   return proxy ? std::optional(proxy->ForwardResizeBuffers(count, width, height, format, flags, caller)) : std::nullopt;
}

std::optional<HRESULT> ResizeBuffers1IfProxy(IDXGISwapChain3* swapchain, UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags,
   const UINT* node_masks, IUnknown* const* queues, const void* caller)
{
   ProxiedSwapchain* proxy = FindLiveProxy(swapchain);
   return proxy ? std::optional(proxy->ForwardResizeBuffers1(count, width, height, format, flags, node_masks, queues, caller)) : std::nullopt;
}

std::optional<HRESULT> SetColorSpace1IfProxy(IDXGISwapChain3* swapchain, DXGI_COLOR_SPACE_TYPE color_space, const void* caller)
{
   ProxiedSwapchain* proxy = FindLiveProxy(swapchain);
   return proxy ? std::optional(proxy->SetColorSpaceFromCachedCall(color_space, caller)) : std::nullopt;
}

std::optional<HRESULT> SetFullscreenStateIfProxy(IDXGISwapChain* swapchain, BOOL fullscreen, IDXGIOutput* output)
{
   ProxiedSwapchain* proxy = FindLiveProxy(swapchain);
   return proxy ? std::optional(proxy->ForwardSetFullscreenState(fullscreen, output)) : std::nullopt;
}

bool IsForwarding()
{
   return forwarding_depth != 0;
}

HRESULT ResizeBuffers(IDXGISwapChain* swapchain, UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags)
{
   ProxiedSwapchain* proxy = FindProxy(swapchain);
   // A wrapper reset already passed through the overlay resize hooks.
   if (!proxy || proxy->ViewsReleased())
      return swapchain->ResizeBuffers(count, width, height, format, flags);
   is_luma_own_call = true;
   // Through its vtable: a tool's hook on it runs first
   IDXGISwapChain* volatile game_facing = proxy;
   const HRESULT result = game_facing->ResizeBuffers(count, width, height, format, flags);
   is_luma_own_call = false;
   return result;
}

HRESULT SetColorSpace1(IDXGISwapChain3* swapchain, DXGI_COLOR_SPACE_TYPE color_space)
{
   ProxiedSwapchain* proxy = FindProxy(swapchain);
   if (!proxy)
      return swapchain->SetColorSpace1(color_space);
   is_luma_own_call = true;
   IDXGISwapChain4* volatile game_facing = proxy;
   const HRESULT result = game_facing->SetColorSpace1(color_space);
   is_luma_own_call = false;
   return result;
}

HRESULT SetHDRMetaData(IDXGISwapChain4* swapchain, DXGI_HDR_METADATA_TYPE type, UINT size, void* metadata)
{
   ProxiedSwapchain* proxy = FindProxy(swapchain);
   if (!proxy)
      return swapchain->SetHDRMetaData(type, size, metadata);
   is_luma_own_call = true;
   IDXGISwapChain4* volatile game_facing = proxy;
   const HRESULT result = game_facing->SetHDRMetaData(type, size, metadata);
   is_luma_own_call = false;
   return result;
}

void SetReShadeModule(const void* base, size_t size)
{
   reshade_end.store(reinterpret_cast<uintptr_t>(base) + size, std::memory_order_relaxed);
   reshade_begin.store(reinterpret_cast<uintptr_t>(base), std::memory_order_relaxed);
}

bool IsReShadeCode(const void* address)
{
   const uintptr_t value = reinterpret_cast<uintptr_t>(address);
   return value >= reshade_begin.load(std::memory_order_relaxed) && value < reshade_end.load(std::memory_order_relaxed);
}

void SetReShadeBridged(bool bridged)
{
   reshade_bridged.store(bridged, std::memory_order_relaxed);
}

bool IsReShadeBridged()
{
   return reshade_bridged.load(std::memory_order_relaxed);
}

void CloseReShadeInitWindow()
{
   init_window_swapchain = nullptr;
}

} // namespace SwapchainProxy
} // namespace Hooks
} // namespace Luma
