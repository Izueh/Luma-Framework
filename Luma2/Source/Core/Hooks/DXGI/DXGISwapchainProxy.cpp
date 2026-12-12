#include "Hooks/DXGI/DXGISwapchainProxy.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <optional>
#include <type_traits>
#include <utility>
#include <vector>
#include <atomic>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <mutex>

#include <intrin.h>
#include <wrl/client.h>

#include "Handlers/DXGI/DXGIHandlers.hpp"
#include "Hooks/DXGI/DXGIHooks.hpp"
#include "Hooks/DeviceProxy.hpp"
#include "Hooks/VtableSlots.h"
#include "Hooks/HookScope.hpp"
#include "Hooks/ThirdPartyModules.hpp"
#include "Log/Log.hpp"
#include "System/Modules.hpp"
#include "System/SemaphoreRelay.hpp"

using Microsoft::WRL::ComPtr;

namespace Luma {
namespace Hooks {
namespace SwapchainProxy {
namespace {
// On the real swapchain: the proxy the game holds (weak), cleared when the proxy goes
constexpr GUID PROXY_GUID = {0x4c554d41, 0x5357, 0x5052, {0x4f, 0x58, 0x59, 0x00, 0x00, 0x00, 0x00, 0x01}};
// On the real swapchain, set by ReShade's wrapper through the proxy: a pointer to the wrapper. Its __uuidof(DXGISwapChain) in ReShade
// 6.8.0, an internal detail to check against each release.
constexpr GUID RESHADE_WRAPPER_GUID = {0x1f445f9f, 0x9887, 0x4c4c, {0x90, 0x55, 0x4e, 0x3b, 0xad, 0xaf, 0xcc, 0xa8}};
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

bool IsReShadeCode(const void* address)
{
   const uintptr_t value = reinterpret_cast<uintptr_t>(address);
   return value >= reshade_begin.load(std::memory_order_relaxed) && value < reshade_end.load(std::memory_order_relaxed);
}

// The real swapchain whose init window is open on this thread
thread_local IDXGISwapChain* init_window_swapchain = nullptr;

// Luma's resize through ReShade's wrapper: what the real swapchain gets, and ReShade's color space read once it's resized
struct LumaResizeThroughReShade
{
   ResizeArguments real;
   DXGI_COLOR_SPACE_TYPE color_space = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
};

thread_local std::optional<LumaResizeThroughReShade> pending_luma_resize;

// A provider switch under ReShade: Luma's call through ReShade's wrapper carries it to the proxy's ResizeBuffers, which swaps the real
// swapchain where it would have resized it. ReShade let go of its views on the old buffers before, and reads the new ones after.
thread_local const Handlers::SwapchainReplacement* pending_replacement = nullptr;

// What ReShade's color space read answers inside its window, until Luma's call through its wrapper returns: the color space the real
// swapchain is getting (Luma sets it below ReShade after the resize, and it isn't in the private data yet)
struct ColorSpaceAnswer
{
   IDXGISwapChain* swapchain = nullptr;
   DXGI_COLOR_SPACE_TYPE color_space = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
};

thread_local std::optional<ColorSpaceAnswer> color_space_answer;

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

HRESULT AnswerColorSpace(DXGI_COLOR_SPACE_TYPE color_space, UINT* size, void* data)
{
   if (!size)
      return E_INVALIDARG;
   if (data && *size < sizeof(color_space))
   {
      *size = sizeof(color_space);
      return DXGI_ERROR_MORE_DATA;
   }
   if (data)
      std::memcpy(data, &color_space, sizeof(color_space));
   *size = sizeof(color_space);
   return S_OK;
}

IDXGISwapChain* FindReShadeWrapper(IDXGISwapChain* swapchain)
{
   IDXGISwapChain* wrapper = nullptr;
   UINT size = sizeof(wrapper);
   if (FAILED(swapchain->GetPrivateData(RESHADE_WRAPPER_GUID, &size, &wrapper)) || size != sizeof(wrapper))
      return nullptr;
   return wrapper;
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
thread_local std::optional<bool> prologue_done;
thread_local bool in_outer_present = false;
// Which copy of the outer Present ran last: each writes its own number, so the linker can't fold the copies into one function
thread_local uint32_t outer_copy = 0;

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
class ProxiedSwapchain final : public IDXGISwapChain4
{
   // A provider switch (presenting thread) replaces the real swapchain with the only access to the binding: it starts when no call is in flight, and calls made meanwhile wait for it.
   // Except on the window's thread: DXGI may send it messages while it creates the replacement, so its calls don't wait and are answered from what the switch recorded before it began (Snapshot).
   // Its ResizeBuffers and SetFullscreenState run after the replacement instead (DeferToSwitch); a GetBuffer meanwhile is still refused.
   struct BindingUse
   {
   public:
      explicit BindingUse(ProxiedSwapchain& proxy) : proxy(proxy)
      {
         if (binding_writer == &proxy)
         {
            result = proxy.real ? S_OK : proxy.binding_error;
            return;
         }
         int calls = proxy.binding_users.load(std::memory_order_acquire);
         while (true)
         {
            if (calls < 0)
            {
               if (GetCurrentThreadId() == proxy.window_thread)
               {
                  deferred = true;
                  return;
               }
               proxy.binding_users.wait(calls, std::memory_order_acquire);
               calls = proxy.binding_users.load(std::memory_order_acquire);
               continue;
            }
            if (proxy.binding_users.compare_exchange_weak(calls, calls + 1, std::memory_order_acquire, std::memory_order_acquire))
            {
               counted = true;
               result = proxy.real ? S_OK : proxy.binding_error;
               return;
            }
         }
      }

      ~BindingUse()
      {
         if (counted)
            proxy.binding_users.fetch_sub(1, std::memory_order_release);
      }

      BindingUse(const BindingUse&) = delete;
      BindingUse& operator=(const BindingUse&) = delete;

      bool Ready() const { return SUCCEEDED(result); }

      HRESULT Error() const { return result; }

      bool Deferred() const { return deferred; }

   private:
      ProxiedSwapchain& proxy;
      bool counted = false;
      bool deferred = false;
      HRESULT result = DXGI_ERROR_WAS_STILL_DRAWING;
   };

public:
   explicit ProxiedSwapchain(IDXGISwapChain* swapchain, bool frame_generation)
   {
      BindReal(swapchain, frame_generation);
      // The game is answered with the interfaces of the first real swapchain; its replacements come from the same DXGI
      interface_version = real4 ? 4 : real3 ? 3
         : real2                            ? 2
         : real1                            ? 1
                                            : 0;
      if (HWND window = nullptr; real1 && SUCCEEDED(real1->GetHwnd(&window)) && window)
         window_thread = GetWindowThreadProcessId(window, nullptr);
      Handlers::OnSwapchainProxyCreated(this, real, frame_generation);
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
   }

   HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** object) override
   {
      if (!object)
         return E_POINTER;
      // Answered without the real swapchain: also while a switch replaces it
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
      const BindingUse binding(*this);
      if (!binding.Ready())
      {
         *object = nullptr;
         return E_NOINTERFACE;
      }
      // Refused rather than given from the real swapchain, which would end live switching: its callers fall back to the color space in the
      // private data (Special K's GUID), which Luma keeps on the real swapchain
      if (riid == SWAPCHAIN_TEST_IID)
      {
         *object = nullptr;
         return E_NOINTERFACE;
      }
      // Private and other interfaces (IDXGISwapChainMedia, a driver's) are the real swapchain's, as with ReShade
      ForwardingDepthGuard forwarding;
      const HRESULT result = real->QueryInterface(riid, object);
      if (SUCCEEDED(result))
         MarkRealExposed("a real swapchain interface", _ReturnAddress(), &riid);
      return result;
   }

   ULONG STDMETHODCALLTYPE AddRef() override { return ++references; }

   ULONG STDMETHODCALLTYPE Release() override
   {
      const ULONG count = --references;
      if (count == 0)
      {
         Handlers::OnSwapchainProxyReleased(this);
         ReleaseReal();
         delete this;
      }
      return count;
   }

   HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID name, UINT size, const void* data) override
   {
      const BindingUse binding(*this);
      if (!binding.Ready())
         return binding.Error();
      // In Mirror the real swapchain's color space is Luma's (its own SetColorSpace1 records it): ReShade's wrapper writes the game's
      if (name == COLOR_SPACE_GUID && IsReShadeCode(_ReturnAddress()) && DXGI::GetReShadeSwapchainView(real) != ReShadeSwapchainView::SameAsOverlay)
         return S_OK;
      const HRESULT result = ForwardKeepingInitWindow([&] { return real->SetPrivateData(name, size, data); });
      if (SUCCEEDED(result))
         RecordPrivateData(name, size != 0 && data, false);
      return result;
   }

   HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID name, const IUnknown* unknown) override
   {
      const BindingUse binding(*this);
      if (!binding.Ready())
         return binding.Error();
      const HRESULT result = ForwardEndingInitWindow([&] { return real->SetPrivateDataInterface(name, unknown); });
      if (SUCCEEDED(result))
         RecordPrivateData(name, unknown != nullptr, true);
      return result;
   }

   HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID name, UINT* size, void* data) override
   {
      const BindingUse binding(*this);
      if (!binding.Ready())
         return binding.Error();
      const void* caller = _ReturnAddress();
      if (name == COLOR_SPACE_GUID && color_space_answer && color_space_answer->swapchain == real && IsReShadeCode(caller) &&
         DXGI::GetReShadeSwapchainView(real) == ReShadeSwapchainView::RealInsideWindows && IsInReShadeWindow(caller))
         return AnswerColorSpace(color_space_answer->color_space, size, data);
      return ForwardKeepingInitWindow([&] { return real->GetPrivateData(name, size, data); });
   }

   HRESULT STDMETHODCALLTYPE GetParent(REFIID riid, void** parent) override
   {
      const BindingUse binding(*this);
      if (!binding.Ready())
         return FromSnapshot(binding, [&](const Snapshot& recorded) { return recorded.factory ? recorded.factory->QueryInterface(riid, parent) : binding.Error(); });
      return ForwardEndingInitWindow([&] { return real->GetParent(riid, parent); });
   }

   HRESULT STDMETHODCALLTYPE GetDevice(REFIID riid, void** device) override
   {
      const BindingUse binding(*this);
      if (!binding.Ready())
         return FromSnapshot(binding, [&](const Snapshot& recorded) { return recorded.device ? recorded.device->QueryInterface(riid, device) : binding.Error(); });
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
      const BindingUse binding(*this);
      if (!binding.Ready())
         return binding.Error();
      const void* caller = _ReturnAddress();
      if (const std::optional<HRESULT> result = AnswerReShadeCall(caller, [&] { return real->GetBuffer(index, riid, buffer); }))
         return *result;
      if (ThirdPartyModules::FindBase(caller))
      {
         overlay_has_real_buffers.store(true, std::memory_order_relaxed);
         DXGI::OnOverlayBufferRequest(real);
         return real->GetBuffer(index, riid, buffer);
      }
      if (frame_generation && !Scope::IsActive())
      {
         if (const auto result = DXGI::GetGameBuffer(real, index, riid, buffer, caller))
            return *result;
         Scope::Guard scope;
         return real->GetBuffer(index, riid, buffer);
      }
      return ForwardKeepingInitWindow([&] { return real->GetBuffer(index, riid, buffer); });
   }

   HRESULT STDMETHODCALLTYPE SetFullscreenState(BOOL fullscreen, IDXGIOutput* output) override { return ForwardSetFullscreenState(fullscreen, output); }

   HRESULT ForwardSetFullscreenState(BOOL fullscreen, IDXGIOutput* output)
   {
      const BindingUse binding(*this);
      if (!binding.Ready())
      {
         if (binding.Deferred() &&
            DeferToSwitch([fullscreen, kept = ComPtr<IDXGIOutput>(output)](ProxiedSwapchain& proxy) { proxy.ForwardSetFullscreenState(fullscreen, kept.Get()); }))
            return S_OK;
         return binding.Error();
      }
      if (frame_generation && !Scope::IsActive())
      {
         EndInitWindow();
         return DXGI::SetFrameGenerationFullscreen(real, fullscreen, output);
      }
      return ForwardEndingInitWindow([&] { return real->SetFullscreenState(fullscreen, output); });
   }

   HRESULT STDMETHODCALLTYPE GetFullscreenState(BOOL* fullscreen, IDXGIOutput** output) override
   {
      const BindingUse binding(*this);
      if (!binding.Ready())
         return FromSnapshot(binding, [&](const Snapshot& recorded) {
            // A replaceable swapchain isn't in exclusive fullscreen: it has no output
            if (fullscreen)
               *fullscreen = recorded.fullscreen;
            if (output)
               *output = nullptr;
            return S_OK;
         });
      if (frame_generation && !Scope::IsActive())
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
      const BindingUse binding(*this);
      if (!binding.Ready())
         return FromSnapshot(binding, [&](const Snapshot& recorded) { return desc ? (*desc = recorded.desc, S_OK) : E_INVALIDARG; });
      if (const std::optional<HRESULT> result = AnswerReShadeCall(_ReturnAddress(), [&] { return real->GetDesc(desc); }))
         return *result;
      if (frame_generation && !Scope::IsActive())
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
   HRESULT ForwardResizeBuffers(UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags, const void* caller)
   {
      const BindingUse binding(*this);
      if (!binding.Ready())
      {
         if (binding.Deferred() && DeferToSwitch([=](ProxiedSwapchain& proxy) { proxy.ForwardResizeBuffers(count, width, height, format, flags, caller); }))
            return S_OK;
         return binding.Error();
      }
      HRESULT result = E_FAIL;
      if (const Handlers::SwapchainReplacement* replacement = is_luma_own_call ? std::exchange(pending_replacement, nullptr) : nullptr)
      {
         is_luma_own_call = false;
         EndInitWindow();
         result = SwapReal(*replacement);
      }
      else if (std::exchange(is_luma_own_call, false))
      {
         EndInitWindow();
         // Luma's call through ReShade's wrapper came with the game's values
         const std::optional<LumaResizeThroughReShade> through_reshade = std::exchange(pending_luma_resize, std::nullopt);
         if (through_reshade)
         {
            count = through_reshade->real.count;
            width = through_reshade->real.width;
            height = through_reshade->real.height;
            format = through_reshade->real.format;
            flags = through_reshade->real.flags;
         }
         {
            Scope::Guard scope;
            if (frame_generation)
               DXGI::SuspendFrameGeneration(real);
            result = real->ResizeBuffers(count, width, height, format, flags);
         }
         if (through_reshade && SUCCEEDED(result))
            color_space_answer = ColorSpaceAnswer{real, through_reshade->color_space};
      }
      else if (frame_generation && !Scope::IsActive())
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
      const BindingUse binding(*this);
      if (!binding.Ready())
         return binding.Error();
      return ForwardEndingInitWindow([&] { return real->ResizeTarget(mode); });
   }

   HRESULT STDMETHODCALLTYPE GetContainingOutput(IDXGIOutput** output) override
   {
      const BindingUse binding(*this);
      if (!binding.Ready())
         return binding.Error();
      return ForwardEndingInitWindow([&] { return real->GetContainingOutput(output); });
   }

   HRESULT STDMETHODCALLTYPE GetFrameStatistics(DXGI_FRAME_STATISTICS* statistics) override
   {
      const BindingUse binding(*this);
      if (!binding.Ready())
         return binding.Error();
      return ForwardEndingInitWindow([&] { return real->GetFrameStatistics(statistics); });
   }

   HRESULT STDMETHODCALLTYPE GetLastPresentCount(UINT* count) override
   {
      const BindingUse binding(*this);
      if (!binding.Ready())
         return binding.Error();
      return ForwardEndingInitWindow([&] { return real->GetLastPresentCount(count); });
   }

   HRESULT STDMETHODCALLTYPE GetDesc1(DXGI_SWAP_CHAIN_DESC1* desc) override
   {
      const BindingUse binding(*this);
      if (!binding.Ready())
         return FromSnapshot(binding, [&](const Snapshot& recorded) { return desc ? (*desc = recorded.desc1, S_OK) : E_INVALIDARG; });
      if (const std::optional<HRESULT> result = AnswerReShadeCall(_ReturnAddress(), [&] { return real1->GetDesc1(desc); }))
         return *result;
      if (frame_generation && !Scope::IsActive())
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
      const BindingUse binding(*this);
      if (!binding.Ready())
         return FromSnapshot(binding, [&](const Snapshot& recorded) { return desc ? (*desc = recorded.fullscreen_desc, S_OK) : E_INVALIDARG; });
      return ForwardEndingInitWindow([&] { return real1->GetFullscreenDesc(desc); });
   }

   HRESULT STDMETHODCALLTYPE GetHwnd(HWND* window) override
   {
      const BindingUse binding(*this);
      if (!binding.Ready())
         return FromSnapshot(binding, [&](const Snapshot& recorded) { return window ? (*window = recorded.window, S_OK) : E_INVALIDARG; });
      return ForwardKeepingInitWindow([&] { return real1->GetHwnd(window); });
   }

   HRESULT STDMETHODCALLTYPE GetCoreWindow(REFIID riid, void** window) override
   {
      const BindingUse binding(*this);
      if (!binding.Ready())
         return binding.Error();
      return ForwardKeepingInitWindow([&] { return real1->GetCoreWindow(riid, window); });
   }

   HRESULT STDMETHODCALLTYPE Present1(UINT sync_interval, UINT flags, const DXGI_PRESENT_PARAMETERS* parameters) override
   {
      return ForwardPresent(sync_interval, flags, parameters, true);
   }

   BOOL STDMETHODCALLTYPE IsTemporaryMonoSupported() override
   {
      const BindingUse binding(*this);
      if (!binding.Ready())
         return FALSE;
      return ForwardEndingInitWindow([&] { return real1->IsTemporaryMonoSupported(); });
   }

   HRESULT STDMETHODCALLTYPE GetRestrictToOutput(IDXGIOutput** output) override
   {
      const BindingUse binding(*this);
      if (!binding.Ready())
         return binding.Error();
      return ForwardEndingInitWindow([&] { return real1->GetRestrictToOutput(output); });
   }

   HRESULT STDMETHODCALLTYPE SetBackgroundColor(const DXGI_RGBA* color) override
   {
      const BindingUse binding(*this);
      if (!binding.Ready())
         return binding.Error();
      return ForwardEndingInitWindow([&] { return real1->SetBackgroundColor(color); });
   }

   HRESULT STDMETHODCALLTYPE GetBackgroundColor(DXGI_RGBA* color) override
   {
      const BindingUse binding(*this);
      if (!binding.Ready())
         return binding.Error();
      return ForwardEndingInitWindow([&] { return real1->GetBackgroundColor(color); });
   }

   HRESULT STDMETHODCALLTYPE SetRotation(DXGI_MODE_ROTATION rotation) override
   {
      const BindingUse binding(*this);
      if (!binding.Ready())
         return binding.Error();
      return ForwardEndingInitWindow([&] { return real1->SetRotation(rotation); });
   }

   HRESULT STDMETHODCALLTYPE GetRotation(DXGI_MODE_ROTATION* rotation) override
   {
      const BindingUse binding(*this);
      if (!binding.Ready())
         return binding.Error();
      return ForwardEndingInitWindow([&] { return real1->GetRotation(rotation); });
   }

   HRESULT STDMETHODCALLTYPE SetSourceSize(UINT width, UINT height) override
   {
      const BindingUse binding(*this);
      if (!binding.Ready())
         return binding.Error();
      return ForwardEndingInitWindow([&] { return real2->SetSourceSize(width, height); });
   }

   HRESULT STDMETHODCALLTYPE GetSourceSize(UINT* width, UINT* height) override
   {
      const BindingUse binding(*this);
      if (!binding.Ready())
         return binding.Error();
      return ForwardEndingInitWindow([&] { return real2->GetSourceSize(width, height); });
   }

   HRESULT STDMETHODCALLTYPE SetMaximumFrameLatency(UINT latency) override
   {
      const BindingUse binding(*this);
      if (!binding.Ready())
         return binding.Error();
      return ForwardEndingInitWindow([&] { return real2->SetMaximumFrameLatency(latency); });
   }

   HRESULT STDMETHODCALLTYPE GetMaximumFrameLatency(UINT* latency) override
   {
      const BindingUse binding(*this);
      if (!binding.Ready())
         return binding.Error();
      return ForwardEndingInitWindow([&] { return real2->GetMaximumFrameLatency(latency); });
   }

   HANDLE STDMETHODCALLTYPE GetFrameLatencyWaitableObject() override
   {
      const BindingUse binding(*this);
      if (!binding.Ready())
         return nullptr;
      // Mirror: the game waits on Luma's semaphore, relayed from the real swapchain's, and a switch moves the relay to the replacement's.
      // Any other gets the real handle, without the relay's thread pool wake-up per frame.
      if (Handlers::PreGetFrameLatencyWaitableObject(real))
      {
         std::scoped_lock lock(latency_mutex);
         if (!latency_relay)
         {
            const HANDLE source = ForwardEndingInitWindow([&] { return real2->GetFrameLatencyWaitableObject(); });
            if (!source)
               return nullptr;
            auto relay = std::make_unique<System::Semaphores::Relay>();
            if (System::Semaphores::IsValid(*relay))
            {
               System::Semaphores::Rebind(*relay, source);
               latency_relay = std::move(relay);
               latency_relayed.store(true, std::memory_order_release);
            }
            else
               CloseHandle(source);
         }
         if (latency_relay)
            return System::Semaphores::Duplicate(*latency_relay);
      }
      const HANDLE handle = ForwardEndingInitWindow([&] { return real2->GetFrameLatencyWaitableObject(); });
      if (handle)
         MarkRealExposed("the frame-latency handle", _ReturnAddress());
      return handle;
   }

   HRESULT STDMETHODCALLTYPE SetMatrixTransform(const DXGI_MATRIX_3X2_F* matrix) override
   {
      const BindingUse binding(*this);
      if (!binding.Ready())
         return binding.Error();
      return ForwardEndingInitWindow([&] { return real2->SetMatrixTransform(matrix); });
   }

   HRESULT STDMETHODCALLTYPE GetMatrixTransform(DXGI_MATRIX_3X2_F* matrix) override
   {
      const BindingUse binding(*this);
      if (!binding.Ready())
         return binding.Error();
      return ForwardEndingInitWindow([&] { return real2->GetMatrixTransform(matrix); });
   }

   UINT STDMETHODCALLTYPE GetCurrentBackBufferIndex() override
   {
      const BindingUse binding(*this);
      if (!binding.Ready())
         return FromSnapshot(binding, [](const Snapshot& recorded) { return recorded.buffer_index; });
      const void* caller = _ReturnAddress();
      if (const std::optional<UINT> index = AnswerReShadeCall(caller, [&] { return real3->GetCurrentBackBufferIndex(); }))
         return *index;
      if (ThirdPartyModules::FindBase(caller))
      {
         DXGI::OnOverlayBufferRequest(real);
         return real3->GetCurrentBackBufferIndex();
      }
      if (frame_generation && !Scope::IsActive())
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
      const BindingUse binding(*this);
      if (!binding.Ready())
         return binding.Error();
      return ForwardKeepingInitWindow([&] { return real3->CheckColorSpaceSupport(color_space, support); });
   }

   // ReShade's wrapper resets its runtime here when the value changes, and reads the swapchain again once this returns
   HRESULT STDMETHODCALLTYPE SetColorSpace1(DXGI_COLOR_SPACE_TYPE color_space) override { return ForwardSetColorSpace1(color_space, _ReturnAddress()); }

   HRESULT ForwardSetColorSpace1(DXGI_COLOR_SPACE_TYPE color_space, const void* caller)
   {
      const BindingUse binding(*this);
      if (!binding.Ready())
         return binding.Error();
      HRESULT result = E_FAIL;
      if (std::exchange(is_luma_own_call, false))
      {
         EndInitWindow();
         Scope::Guard scope;
         result = frame_generation ? DXGI::SetFrameGenerationColorSpace(real3, color_space) : real3->SetColorSpace1(color_space);
      }
      else if (frame_generation && !Scope::IsActive())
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
      const BindingUse binding(*this);
      if (!binding.Ready())
      {
         if (binding.Deferred() && DeferResizeBuffers1(count, width, height, format, flags, node_masks, queues, caller))
            return S_OK;
         return binding.Error();
      }
      EndInitWindow();
      const HRESULT result = frame_generation && !Scope::IsActive()
         ? DXGI::ResizeFrameGenerationSwapchain(real3, count, width, height, format, flags, node_masks, queues)
         : ForwardEndingInitWindow([&] { return real3->ResizeBuffers1(count, width, height, format, flags, node_masks, queues); });
      OpenInitWindow(caller);
      return result;
   }

   HRESULT STDMETHODCALLTYPE SetHDRMetaData(DXGI_HDR_METADATA_TYPE type, UINT size, void* metadata) override
   {
      const BindingUse binding(*this);
      if (!binding.Ready())
         return binding.Error();
      if (std::exchange(is_luma_own_call, false))
      {
         EndInitWindow();
         Scope::Guard scope;
         return real4->SetHDRMetaData(type, size, metadata);
      }
      if (frame_generation && !Scope::IsActive())
      {
         EndInitWindow();
         return DXGI::SetFrameGenerationHdrMetadata(real4, type, size, metadata);
      }
      return ForwardEndingInitWindow([&] { return real4->SetHDRMetaData(type, size, metadata); });
   }

   IDXGISwapChain* GetReal() const { return real; }

   // Nonvirtual: recovering a cached native hook must not re-enter an overlay's patched Present entry point.
   HRESULT ForwardPresent(UINT sync_interval, UINT flags, const DXGI_PRESENT_PARAMETERS* parameters, bool present1)
   {
      const BindingUse binding(*this);
      if (!binding.Ready())
      {
         ReleaseUnsourcedLatency(flags);
         return binding.Error();
      }
      EndInitWindow();
      const HRESULT result = DXGI::PresentForGame(real, sync_interval, flags, parameters, present1, std::exchange(prologue_done, std::nullopt));
      ReleaseUnsourcedLatency(flags);
      return result;
   }

   bool IsFirstMissingWrapperReport() { return !std::exchange(missing_wrapper_logged, true); }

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
   void MarkRealExposed(std::string_view reason, const void* caller, const GUID* iid = nullptr)
   {
      if (real_exposed.exchange(true, std::memory_order_relaxed) || !Handlers::OnRealSwapchainExposed(this))
         return;
      if (iid)
         Log::Info("FG: live switching unavailable: {} obtained {} ({:08X}-{:04X}-{:04X})", System::Modules::GetName(caller), reason, iid->Data1,
            iid->Data2, iid->Data3);
      else
         Log::Info("FG: live switching unavailable: {} obtained {}", System::Modules::GetName(caller), reason);
   }

   void BindReal(IDXGISwapChain* swapchain, bool generation)
   {
      real = swapchain;
      frame_generation = generation;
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
      if (frame_generation)
         DXGI::NotifyFrameGenerationSwapchainReleased(real);
      real->SetPrivateData(PROXY_GUID, 0, nullptr);
      std::exchange(real, nullptr)->Release();
      real1 = nullptr;
      real2 = nullptr;
      real3 = nullptr;
      real4 = nullptr;
   }

   // What the window's thread is told while a switch runs
   struct Snapshot
   {
      DXGI_SWAP_CHAIN_DESC desc = {};
      DXGI_SWAP_CHAIN_DESC1 desc1 = {};
      DXGI_SWAP_CHAIN_FULLSCREEN_DESC fullscreen_desc = {};
      BOOL fullscreen = FALSE;
      HWND window = nullptr;
      UINT buffer_index = 0;
      ComPtr<IUnknown> device;
      ComPtr<IUnknown> factory;
   };

   // The game's answers, through the proxy's own methods (the binding is this thread's)
   Snapshot RecordSnapshot()
   {
      Snapshot recorded;
      GetDesc(&recorded.desc);
      GetDesc1(&recorded.desc1);
      GetFullscreenDesc(&recorded.fullscreen_desc);
      GetFullscreenState(&recorded.fullscreen, nullptr);
      GetHwnd(&recorded.window);
      recorded.buffer_index = GetCurrentBackBufferIndex();
      GetDevice(IID_PPV_ARGS(&recorded.device));
      GetParent(IID_PPV_ARGS(&recorded.factory));
      return recorded;
   }

   // A call the binding refused (the window's thread, during a switch): answered from the snapshot, else refused
   template <typename Answer>
   auto FromSnapshot(const BindingUse& binding, Answer answer)
   {
      std::scoped_lock lock(snapshot_mutex);
      using Result = decltype(answer(*snapshot));
      if constexpr (std::is_same_v<Result, HRESULT>)
         return snapshot ? answer(*snapshot) : binding.Error();
      else
         return snapshot ? answer(*snapshot) : Result{};
   }

   void SetSnapshot(std::optional<Snapshot> recorded)
   {
      std::scoped_lock lock(snapshot_mutex);
      snapshot = std::move(recorded);
   }

   void ReplaceReal()
   {
      Scope::Guard scope;
      if (Handlers::SwitchProviderInPlace(this, real))
         return;
      // ReShade's runtime holds views on the real buffers, which only its own ResizeBuffers lets go of (and takes the new ones in)
      IDXGISwapChain* const wrapper = IsReShadeBridged() ? FindReShadeWrapper(real) : nullptr;
      if (IsReShadeBridged() && !wrapper && DXGI::GetReShadeSwapchainView(real) == ReShadeSwapchainView::RealInsideWindows)
      {
         if (Handlers::OnRealSwapchainExposed(this))
            Log::Warning("FG: live switching unavailable: ReShade's wrapper of {} isn't in its private data (a ReShade newer than 6.8 keeps it elsewhere?)",
               static_cast<void*>(real));
         return;
      }
      // Through ReShade's wrapper, an overlay holding the real buffers lets go of them as for any resize
      const std::optional<Handlers::SwapchainReplacement> replacement = Handlers::PrepareSwapchainReplacement(this,
         {.real = real,
            .frame_generation = frame_generation,
            .overlay_has_real_buffers = !wrapper && overlay_has_real_buffers.load(std::memory_order_relaxed),
            .through_reshade = wrapper != nullptr,
            .interface_version = interface_version});
      if (!replacement)
         return;
      if (!wrapper)
      {
         SwapReal(*replacement);
         return;
      }
      DXGI_SWAP_CHAIN_DESC1 game = {};
      {
         std::scoped_lock lock(snapshot_mutex);
         if (snapshot)
            game = snapshot->desc1;
      }
      pending_replacement = &*replacement;
      is_luma_own_call = true;
      const HRESULT result = wrapper->ResizeBuffers(game.BufferCount, game.Width, game.Height, game.Format, game.Flags);
      is_luma_own_call = false;
      // ReShade answered without calling the proxy: its runtime still holds the old buffers, so they stay
      if (std::exchange(pending_replacement, nullptr))
         Handlers::AbandonSwapchainReplacement(this, FAILED(result) ? result : E_FAIL);
   }

   // The real swapchain replaced with the provider's (or a plain one), what was set on it through the proxy carried over
   HRESULT SwapReal(const Handlers::SwapchainReplacement& replacement)
   {
      const std::vector<CarriedPrivateData> carried = ReadPrivateData();
      // Inside ReShade's ResizeBuffers from the proxy's Present: the frame was composed into the old buffers at ReShade's event
      const bool present_work_done = DXGI::IsPresentWorkDone(real);
      Handlers::ReleasingRealSwapchain(real);
      ReleaseReal();
      std::expected<Handlers::ReplacedSwapchain, HRESULT> replaced = Handlers::ReplaceSwapchain(this, replacement);
      if (!replaced)
      {
         binding_error = replaced.error();
         RelayFrameLatency();
         return replaced.error();
      }
      BindReal(replaced->swapchain.Detach(), replaced->frame_generation);
      WritePrivateData(carried);
      overlay_has_real_buffers.store(false, std::memory_order_relaxed);
      Handlers::FinishSwapchainReplacement(real, replacement);
      if (present_work_done)
         DXGI::ComposeReplacement(real);
      RelayFrameLatency();
      return S_OK;
   }

   // What a tool or the game set on the swapchain through the proxy (ReShade's wrapper is found by its own), for a replacement to get
   struct ForwardedPrivateData
   {
      GUID name = {};
      bool is_interface = false;
   };

   struct CarriedPrivateData
   {
      GUID name = {};
      std::vector<uint8_t> bytes;
      ComPtr<IUnknown> unknown;
   };

   void RecordPrivateData(REFGUID name, bool set, bool is_interface)
   {
      std::scoped_lock lock(private_data_mutex);
      std::erase_if(private_data, [&](const ForwardedPrivateData& entry) { return entry.name == name; });
      if (set)
         private_data.push_back({name, is_interface});
   }

   std::vector<CarriedPrivateData> ReadPrivateData() const
   {
      std::vector<ForwardedPrivateData> names;
      {
         std::scoped_lock lock(private_data_mutex);
         names = private_data;
      }
      std::vector<CarriedPrivateData> carried;
      for (const ForwardedPrivateData& entry : names)
      {
         CarriedPrivateData data = {.name = entry.name};
         if (entry.is_interface)
         {
            UINT size = sizeof(IUnknown*);
            IUnknown* unknown = nullptr;
            if (FAILED(real->GetPrivateData(entry.name, &size, &unknown)) || !unknown)
               continue;
            data.unknown.Attach(unknown);
         }
         else
         {
            UINT size = 0;
            if (FAILED(real->GetPrivateData(entry.name, &size, nullptr)) || size == 0)
               continue;
            data.bytes.resize(size);
            if (FAILED(real->GetPrivateData(entry.name, &size, data.bytes.data())))
               continue;
            data.bytes.resize(size);
         }
         carried.push_back(std::move(data));
      }
      return carried;
   }

   void WritePrivateData(const std::vector<CarriedPrivateData>& carried)
   {
      for (const CarriedPrivateData& data : carried)
      {
         if (data.unknown)
            real->SetPrivateDataInterface(data.name, data.unknown.Get());
         else
            real->SetPrivateData(data.name, UINT(data.bytes.size()), data.bytes.data());
      }
   }

   // The game's frame-latency semaphore follows the real swapchain's (its frame latency is already the game's)
   void RelayFrameLatency()
   {
      if (!latency_relayed.load(std::memory_order_acquire))
         return;
      const HANDLE source = real2 ? real2->GetFrameLatencyWaitableObject() : nullptr;
      System::Semaphores::Rebind(*latency_relay, source);
      latency_unsourced.store(!source, std::memory_order_release);
      if (!source)
      {
         Log::Warning("FG: the replaced swapchain has no frame-latency handle, the game's is released at its presents");
         System::Semaphores::Release(*latency_relay);
      }
   }

   // Without a source the game's semaphore gets one count per present, so its wait doesn't block for good
   void ReleaseUnsourcedLatency(UINT flags)
   {
      if (!(flags & DXGI_PRESENT_TEST) && latency_unsourced.load(std::memory_order_acquire))
         System::Semaphores::Release(*latency_relay);
   }

   // The window's thread during a switch: `call` runs once the replacement is bound. False if the switch already ended.
   bool DeferToSwitch(std::function<void(ProxiedSwapchain&)> call)
   {
      std::scoped_lock lock(snapshot_mutex);
      if (!snapshot)
         return false;
      window_calls.push_back(std::move(call));
      return true;
   }

   bool DeferResizeBuffers1(UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags, const UINT* node_masks, IUnknown* const* queues, const void* caller)
   {
      UINT buffers = count;
      if (!buffers)
      {
         std::scoped_lock lock(snapshot_mutex);
         buffers = snapshot ? snapshot->desc1.BufferCount : 0;
      }
      std::vector<UINT> masks = node_masks ? std::vector<UINT>(node_masks, node_masks + buffers) : std::vector<UINT>();
      std::vector<ComPtr<IUnknown>> kept_queues;
      if (queues)
         kept_queues.assign(queues, queues + buffers);
      return DeferToSwitch([=, masks = std::move(masks), kept_queues = std::move(kept_queues)](ProxiedSwapchain& proxy) {
         std::vector<IUnknown*> raw_queues;
         for (const ComPtr<IUnknown>& queue : kept_queues)
            raw_queues.push_back(queue.Get());
         proxy.ForwardResizeBuffers1(count, width, height, format, flags, masks.empty() ? nullptr : masks.data(), raw_queues.empty() ? nullptr : raw_queues.data(), caller);
      });
   }

   // The window thread's deferred calls, in order, on the replacement; the snapshot goes with the last, so none is left behind
   void RunWindowCalls()
   {
      while (true)
      {
         std::vector<std::function<void(ProxiedSwapchain&)>> calls;
         {
            std::scoped_lock lock(snapshot_mutex);
            if (window_calls.empty())
            {
               snapshot.reset();
               return;
            }
            calls.swap(window_calls);
         }
         for (const auto& call : calls)
            call(*this);
      }
   }

   void TryProviderChange(UINT flags)
   {
      if (Scope::IsActive() || (flags & (DXGI_PRESENT_TEST | DXGI_PRESENT_DO_NOT_WAIT)) || !Handlers::WantsSwapchainReplacement(this) ||
         binding_users.load(std::memory_order_acquire) != 0)
         return;
      // Recorded before the binding is taken, so the window's thread has answers from its first refused call
      {
         ProxiedSwapchain* const old_writer = std::exchange(binding_writer, this);
         std::optional<Snapshot> recorded = real ? std::optional(RecordSnapshot()) : std::nullopt;
         binding_writer = old_writer;
         SetSnapshot(std::move(recorded));
      }
      int idle = 0;
      if (!binding_users.compare_exchange_strong(idle, -1, std::memory_order_acquire, std::memory_order_relaxed))
      {
         SetSnapshot(std::nullopt);
         return;
      }

      struct EndSwitch
      {
         ProxiedSwapchain& proxy;
         ProxiedSwapchain* old_writer;

         ~EndSwitch()
         {
            proxy.SetSnapshot(std::nullopt);
            binding_writer = old_writer;
            proxy.binding_users.store(0, std::memory_order_release);
            proxy.binding_users.notify_all();
         }
      } end_switch{*this, std::exchange(binding_writer, this)};

      ReplaceReal();
      RunWindowCalls();
   }

   // A frame generation swapchain presents the final images through DXGI's Present, where tools hooked on it see them (XeSS-FG and FSR FG
   // from their own threads): a tool's Present on the proxy would hold its lock (the Steam overlay's) while the provider's thread waits on
   // it. So the proxy's own Present, as when frame generation started on and no tool hooked the proxy.
   void* NextPresent(void* next, void* inner) const { return frame_generation ? inner : next; }

   using PresentFunction = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain4* self, UINT sync_interval, UINT flags);
   using Present1Function = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain4* self, UINT sync_interval, UINT flags, const DXGI_PRESENT_PARAMETERS* parameters);

   template <size_t Copy>
   static HRESULT STDMETHODCALLTYPE OuterPresent(IDXGISwapChain4* self, UINT sync_interval, UINT flags)
   {
      DXGI::CloseThirdPartyWorkWindowAtPresent();
      ProxiedSwapchain* proxy = static_cast<ProxiedSwapchain*>(self);
      proxy->EndInitWindow();
      // Reached again through a tool that called what it hooked (an outer Present): the proxy's own Present
      if (in_outer_present)
         return reinterpret_cast<PresentFunction>(proxy->inner_present)(self, sync_interval, flags);
      proxy->TryProviderChange(flags);
      const BindingUse binding(*proxy);
      if (!binding.Ready())
         return binding.Error();
      outer_copy = uint32_t(Copy);
      proxy->Reclaim(LumaSlot_IDXGISwapChain_Present, GetOuters().present, GetOuters().present_signatures, proxy->next_present);
      in_outer_present = true;
      prologue_done = DXGI::PresentPrologue(proxy->real, sync_interval, flags);
      const HRESULT result = reinterpret_cast<PresentFunction>(proxy->NextPresent(proxy->next_present, proxy->inner_present))(self, sync_interval, flags);
      prologue_done.reset();
      in_outer_present = false;
      return result;
   }

   template <size_t Copy>
   static HRESULT STDMETHODCALLTYPE OuterPresent1(IDXGISwapChain4* self, UINT sync_interval, UINT flags, const DXGI_PRESENT_PARAMETERS* parameters)
   {
      DXGI::CloseThirdPartyWorkWindowAtPresent();
      ProxiedSwapchain* proxy = static_cast<ProxiedSwapchain*>(self);
      proxy->EndInitWindow();
      if (in_outer_present)
         return reinterpret_cast<Present1Function>(proxy->inner_present1)(self, sync_interval, flags, parameters);
      proxy->TryProviderChange(flags);
      const BindingUse binding(*proxy);
      if (!binding.Ready())
         return binding.Error();
      outer_copy = uint32_t(Copy) + 100;
      proxy->Reclaim(LumaSlot_IDXGISwapChain1_Present1, GetOuters().present1, GetOuters().present1_signatures, proxy->next_present1);
      in_outer_present = true;
      prologue_done = DXGI::PresentPrologue(proxy->real, sync_interval, flags);
      const HRESULT result =
         reinterpret_cast<Present1Function>(proxy->NextPresent(proxy->next_present1, proxy->inner_present1))(self, sync_interval, flags, parameters);
      prologue_done.reset();
      in_outer_present = false;
      return result;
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
      static const Outers outers = MakeOuters(std::make_index_sequence<OUTER_COPIES>());
      return outers;
   }

   // Luma's outer Present in the slot, untouched: a tool that replaced the slot or patched the outer Present there comes after it now (it
   // calls what it hooked, an outer Present, which then goes on to the proxy's own)
   void Reclaim(uint32_t slot, const std::array<void*, OUTER_COPIES>& copies, const std::array<Signature, OUTER_COPIES>& signatures, void*& next)
   {
      const auto is_untouched = [&](size_t i) { return ReadSignature(copies[i]) == signatures[i]; };
      const auto current = std::ranges::find(copies, vtable[slot]);
      if (current != copies.end() && is_untouched(size_t(current - copies.begin())))
         return;
      for (size_t i = 0; i < OUTER_COPIES; i++)
      {
         if (copies[i] != vtable[slot] && copies[i] != next && is_untouched(i))
         {
            next = vtable[slot];
            vtable[slot] = copies[i];
            return;
         }
      }
   }

   std::vector<void*> vtable;
   void* inner_present = nullptr; // The compiler's Present (a tool may have patched its code: it still runs after Luma's outer one)
   void* inner_present1 = nullptr;
   void* next_present = nullptr; // What the outer Present calls: a tool's function, or the inner Present
   void* next_present1 = nullptr;

   // The game's call. A method outside what ReShade's runtime reads when it initialises ends this swapchain's init window.
   template <typename Call>
   auto ForwardEndingInitWindow(Call call)
   {
      EndInitWindow();
      ForwardingDepthGuard forwarding;
      return call();
   }

   template <typename Call>
   static auto ForwardKeepingInitWindow(Call call)
   {
      ForwardingDepthGuard forwarding;
      return call();
   }

   bool IsInReShadeWindow(const void* caller) const
   {
      return DXGI::IsThirdPartyWorkWindowOpenFor(real) || (init_window_swapchain == real && IsCalledFromReShade(caller));
   }

   // A read from ReShade's code (SwapchainProxy::ReShadeSwapchainView): from the real swapchain inside its window, the game's view otherwise,
   // even while Luma calls ReShade's wrapper inside its own scope. Empty when ReShade isn't the caller, or is an overlay here.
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

   bool missing_wrapper_logged = false;
   std::atomic<ULONG> references = 1;
   IDXGISwapChain* real = nullptr; // Owned (the reference the creation returned)
   // Weak: the same object
   IDXGISwapChain1* real1 = nullptr;
   IDXGISwapChain2* real2 = nullptr;
   IDXGISwapChain3* real3 = nullptr;
   IDXGISwapChain4* real4 = nullptr;
   bool frame_generation = false;
   uint32_t interface_version = 0;
   DWORD window_thread = 0;
   std::atomic<bool> real_exposed = false;
   std::atomic<bool> overlay_has_real_buffers = false;
   mutable std::mutex private_data_mutex; // Lock order: never held with another lock
   std::vector<ForwardedPrivateData> private_data;
   // The game's frame-latency handle: Luma's, so a switch doesn't take it away. Mirror only, made when the game first asks for it;
   // `latency_relayed` publishes it to the present thread.
   std::mutex latency_mutex; // Lock order: never held with another lock
   std::unique_ptr<System::Semaphores::Relay> latency_relay;
   std::atomic<bool> latency_relayed = false;
   std::atomic<bool> latency_unsourced = false; // No real swapchain latency handle backs the relay
   HRESULT binding_error = E_FAIL;
   // The calls in flight, -1 while a switch replaces the real swapchain
   std::atomic<int> binding_users = 0;
   inline static thread_local ProxiedSwapchain* binding_writer = nullptr;
   // Lock order: never held with another lock. Snapshot answers may query device/factory interfaces while held.
   std::mutex snapshot_mutex;
   std::optional<Snapshot> snapshot; // Set while a switch runs
   std::vector<std::function<void(ProxiedSwapchain&)>> window_calls; // Under snapshot_mutex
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

void Wrap(IDXGISwapChain** swapchain, bool frame_generation)
{
   if (!swapchain || !*swapchain || FindProxy(*swapchain))
      return;
   ProxiedSwapchain* proxy = new ProxiedSwapchain(*swapchain, frame_generation);
   *swapchain = proxy;
   proxy->OpenInitWindowAtCreation();
}

void Wrap(IDXGISwapChain1** swapchain, bool frame_generation)
{
   if (!swapchain || !*swapchain || FindProxy(*swapchain))
      return;
   // The real reference moves into the proxy, through its base interface
   IDXGISwapChain* base = nullptr;
   (*swapchain)->QueryInterface(IID_PPV_ARGS(&base));
   (*swapchain)->Release();
   ProxiedSwapchain* proxy = new ProxiedSwapchain(base, frame_generation);
   *swapchain = proxy;
   proxy->OpenInitWindowAtCreation();
}

// The proxy itself, not the real swapchain it names in its private data
ProxiedSwapchain* FindProxyItself(IDXGISwapChain* swapchain)
{
   ProxiedSwapchain* proxy = FindProxy(swapchain);
   return proxy && static_cast<IDXGISwapChain*>(static_cast<IDXGISwapChain4*>(proxy)) == swapchain ? proxy : nullptr;
}

IDXGISwapChain* Unwrap(IDXGISwapChain* swapchain)
{
   // A proxy's private data is the real swapchain's, which names the proxy: the pointer asked about is the proxy itself, or the real one
   ProxiedSwapchain* proxy = FindProxyItself(swapchain);
   return proxy ? proxy->GetReal() : swapchain;
}

bool HasProxy(IDXGISwapChain* swapchain)
{
   return FindProxy(swapchain) != nullptr;
}

std::optional<HRESULT> PresentIfProxy(IDXGISwapChain* swapchain, UINT sync_interval, UINT flags,
   const DXGI_PRESENT_PARAMETERS* parameters, bool present1)
{
   ProxiedSwapchain* proxy = FindProxyItself(swapchain);
   return proxy ? std::optional(proxy->ForwardPresent(sync_interval, flags, parameters, present1)) : std::nullopt;
}

std::optional<HRESULT> ResizeBuffersIfProxy(IDXGISwapChain* swapchain, UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags, const void* caller)
{
   ProxiedSwapchain* proxy = FindProxyItself(swapchain);
   return proxy ? std::optional(proxy->ForwardResizeBuffers(count, width, height, format, flags, caller)) : std::nullopt;
}

std::optional<HRESULT> ResizeBuffers1IfProxy(IDXGISwapChain3* swapchain, UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags,
   const UINT* node_masks, IUnknown* const* queues, const void* caller)
{
   ProxiedSwapchain* proxy = FindProxyItself(swapchain);
   return proxy ? std::optional(proxy->ForwardResizeBuffers1(count, width, height, format, flags, node_masks, queues, caller)) : std::nullopt;
}

std::optional<HRESULT> SetColorSpace1IfProxy(IDXGISwapChain3* swapchain, DXGI_COLOR_SPACE_TYPE color_space, const void* caller)
{
   ProxiedSwapchain* proxy = FindProxyItself(swapchain);
   return proxy ? std::optional(proxy->ForwardSetColorSpace1(color_space, caller)) : std::nullopt;
}

std::optional<HRESULT> SetFullscreenStateIfProxy(IDXGISwapChain* swapchain, BOOL fullscreen, IDXGIOutput* output)
{
   ProxiedSwapchain* proxy = FindProxyItself(swapchain);
   return proxy ? std::optional(proxy->ForwardSetFullscreenState(fullscreen, output)) : std::nullopt;
}

bool IsForwarding()
{
   return forwarding_depth != 0;
}

HRESULT ResizeBuffers(IDXGISwapChain* swapchain, UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags)
{
   ProxiedSwapchain* proxy = FindProxy(swapchain);
   if (!proxy)
      return swapchain->ResizeBuffers(count, width, height, format, flags);
   is_luma_own_call = true;
   // Through its vtable: a tool's hook on it runs first
   IDXGISwapChain* game_facing = proxy;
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
   IDXGISwapChain4* game_facing = proxy;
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
   IDXGISwapChain4* game_facing = proxy;
   const HRESULT result = game_facing->SetHDRMetaData(type, size, metadata);
   is_luma_own_call = false;
   return result;
}

void SetReShadeModule(const void* base, size_t size)
{
   reshade_end.store(reinterpret_cast<uintptr_t>(base) + size, std::memory_order_relaxed);
   reshade_begin.store(reinterpret_cast<uintptr_t>(base), std::memory_order_relaxed);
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

std::optional<HRESULT> ResizeBuffersThroughReShade(IDXGISwapChain* swapchain, const ResizeArguments& game, const ResizeArguments& real,
   DXGI_COLOR_SPACE_TYPE color_space)
{
   ProxiedSwapchain* proxy = FindProxy(swapchain);
   IDXGISwapChain* wrapper = proxy ? FindReShadeWrapper(proxy->GetReal()) : nullptr;
   if (!wrapper)
   {
      if (proxy && proxy->IsFirstMissingWrapperReport())
         Log::Warning("ReShade: swapchain {} has no ReShade wrapper in its private data (ReShade didn't wrap it, or a ReShade newer than 6.8 keeps it elsewhere): "
                      "Luma doesn't switch its output mode while ReShade is loaded, it keeps presenting the current one",
            static_cast<void*>(proxy->GetReal()));
      return std::nullopt;
   }
   is_luma_own_call = true;
   pending_luma_resize = LumaResizeThroughReShade{real, color_space};
   const HRESULT result = wrapper->ResizeBuffers(game.count, game.width, game.height, game.format, game.flags);
   is_luma_own_call = false;
   pending_luma_resize.reset();
   color_space_answer.reset();
   return result;
}

std::optional<HRESULT> SetColorSpace1ThroughReShade(IDXGISwapChain* swapchain, DXGI_COLOR_SPACE_TYPE color_space)
{
   ProxiedSwapchain* proxy = FindProxy(swapchain);
   IDXGISwapChain* wrapper = proxy ? FindReShadeWrapper(proxy->GetReal()) : nullptr;
   ComPtr<IDXGISwapChain3> wrapper3;
   if (!wrapper || FAILED(wrapper->QueryInterface(IID_PPV_ARGS(&wrapper3))))
      return std::nullopt;
   // Its reads come once the real swapchain has it
   color_space_answer = ColorSpaceAnswer{proxy->GetReal(), color_space};
   is_luma_own_call = true;
   const HRESULT result = wrapper3->SetColorSpace1(color_space);
   // ReShade answers without calling the proxy when an add-on changed the format: the real swapchain didn't get it
   const bool reached_proxy = !std::exchange(is_luma_own_call, false);
   color_space_answer.reset();
   return reached_proxy ? std::optional(result) : std::nullopt;
}
} // namespace SwapchainProxy
} // namespace Hooks
} // namespace Luma
