#include "Display/D3D11/D3D12SwapchainProxy.hpp"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <optional>
#include <unordered_map>

#include <wrl/client.h>

#include "Display/D3D11/D3D12Interop.hpp"
#include "Hooks/DXGI/DXGIHooks.hpp"
#include "Hooks/HookScope.hpp"
#include "Hooks/ObjectLifetime.hpp"
#include "Log/Log.hpp"

using Microsoft::WRL::ComPtr;

namespace Luma {
namespace Display {
namespace D3D11 {
namespace D3D12SwapchainProxy {
namespace {
constexpr wchar_t HIDDEN_WINDOW_CLASS[] = L"LumaD3D12ProxyHiddenWindow";
std::atomic<SuspendHook> suspend_hook = nullptr;
std::atomic<ReleaseHook> release_hook = nullptr;
std::atomic<int> attached_count = 0;

struct ProxyState
{
   HWND game_window = nullptr;
   HWND hidden_window = nullptr;
   D3D12Interop::Context* interop = nullptr;
   ComPtr<IDXGISwapChain3> swapchain_12;
   UINT width = 0;
   UINT height = 0;
   UINT buffer_count = 2;
   DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
   DXGI_COLOR_SPACE_TYPE color_space = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
   bool tearing = false;
   bool wrapped_by_fg = false;
   bool active = false;
   uint32_t logged_errors = 0;
   std::optional<DXGI_HDR_METADATA_HDR10> hdr_metadata;

   void SetActive(bool value)
   {
      if (active != value)
         attached_count.fetch_add(value ? 1 : -1, std::memory_order_acq_rel);
      active = value;
   }

   // The provider stops, nothing of the swapchain's (its buffers, the SDK's work on the queue) is in flight, then it goes
   void ReleaseSwapchain()
   {
      if (!swapchain_12)
         return;
      if (wrapped_by_fg)
         if (const SuspendHook suspend = suspend_hook.load(std::memory_order_acquire); suspend && interop)
            suspend(interop->command_queue.Get(), swapchain_12.Get());
      if (interop && interop->initialized)
         D3D12Interop::WaitForIdle(*interop);
      if (wrapped_by_fg)
         if (const ReleaseHook notify = release_hook.load(std::memory_order_acquire))
            notify(swapchain_12.Get());
      swapchain_12.Reset();
   }

   ~ProxyState()
   {
      ReleaseSwapchain();
      SetActive(false);
      DestroyHiddenWindow(hidden_window);
   }
};

std::atomic<SwapchainCreateHook> create_hook = nullptr;
std::atomic<PrePresentHook> pre_present_hook = nullptr;
std::atomic<PostPresentHook> post_present_hook = nullptr;
std::mutex window_map_mutex;
std::unordered_map<HWND, HWND> hidden_to_game_window;

void EnsureWindowClass()
{
   static std::once_flag once;
   std::call_once(once, [] {
      WNDCLASSEXW wc = {};
      wc.cbSize = sizeof(wc);
      wc.lpfnWndProc = DefWindowProcW;
      wc.hInstance = GetModuleHandleW(nullptr);
      wc.lpszClassName = HIDDEN_WINDOW_CLASS;
      RegisterClassExW(&wc);
   });
}

ProxyState* Find(IDXGISwapChain* swapchain)
{
   return swapchain ? Hooks::Lifetime::GetState<ProxyState>(swapchain) : nullptr;
}

struct Created
{
   ComPtr<IDXGISwapChain3> swapchain;
   UINT buffer_count = 0;
   bool wrapped_by_fg = false;
};

// On the game's window, through frame generation's hook when it takes it (the selected provider's), else plain
std::expected<Created, HRESULT> CreateSwapchain(ID3D11Device* device, D3D12Interop::Context& interop, HWND game_window, UINT width, UINT height,
   UINT buffer_count, DXGI_FORMAT format, DXGI_COLOR_SPACE_TYPE color_space, bool tearing)
{
   Hooks::Scope::Guard scope;
   ComPtr<IDXGIFactory4> factory;
   if (FAILED(Hooks::DXGI::CreateFactory1Direct(IID_PPV_ARGS(&factory))) || !factory)
   {
      Log::Error("D3D12SwapchainProxy: failed to create direct DXGI factory");
      return std::unexpected(E_FAIL);
   }

   DXGI_SWAP_CHAIN_DESC1 desc = {};
   desc.Width = width;
   desc.Height = height;
   desc.Format = format;
   desc.SampleDesc.Count = 1;
   desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
   desc.BufferCount = std::max(2u, buffer_count);
   desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
   desc.Scaling = DXGI_SCALING_STRETCH;
   desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
   desc.Flags = tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0u;

   ComPtr<IDXGISwapChain1> sc1;
   HRESULT hr = E_FAIL;
   bool wrapped = false;
   if (SwapchainCreateHook hook = create_hook.load(std::memory_order_acquire))
   {
      if (std::expected<ComPtr<IDXGISwapChain1>, HRESULT> created = hook(device, factory.Get(), interop.command_queue.Get(), game_window, &desc))
      {
         sc1 = std::move(*created);
         hr = S_OK;
         wrapped = true;
      }
   }
   if (!wrapped)
      hr = Hooks::DXGI::CreateSwapChainForHwndDirect(factory.Get(), interop.command_queue.Get(), game_window, &desc, nullptr, nullptr, &sc1);

   ComPtr<IDXGISwapChain3> sc3;
   if (SUCCEEDED(hr) && sc1)
      hr = sc1.As(&sc3);
   if (FAILED(hr) || !sc3)
   {
      Log::Error("D3D12SwapchainProxy: failed to create D3D12 swapchain ({}x{}, format {}, hr = 0x{:08X})", width, height, int(format), uint32_t(hr));
      if (wrapped && sc1)
         if (const ReleaseHook notify = release_hook.load(std::memory_order_acquire))
            notify(sc1.Get());
      return std::unexpected(FAILED(hr) ? hr : E_NOINTERFACE);
   }
   sc3->SetColorSpace1(color_space);
   return Created{.swapchain = std::move(sc3), .buffer_count = desc.BufferCount, .wrapped_by_fg = wrapped};
}
} // namespace

void SetSwapchainCreateHook(SwapchainCreateHook hook)
{
   create_hook.store(hook, std::memory_order_release);
}

void SetPresentHooks(PrePresentHook pre_hook, PostPresentHook post_hook)
{
   pre_present_hook.store(pre_hook, std::memory_order_release);
   post_present_hook.store(post_hook, std::memory_order_release);
}

void SetLifetimeHooks(SuspendHook suspend, ReleaseHook release)
{
   suspend_hook.store(suspend, std::memory_order_release);
   release_hook.store(release, std::memory_order_release);
}

HWND GetGameWindow(HWND window)
{
   if (!window)
      return nullptr;
   std::scoped_lock lock(window_map_mutex);
   const auto it = hidden_to_game_window.find(window);
   return it != hidden_to_game_window.end() ? it->second : window;
}

HWND CreateHiddenWindow(HWND game_window)
{
   if (!game_window || !IsWindow(game_window))
      return nullptr;
   EnsureWindowClass();
   RECT rect = {};
   GetClientRect(game_window, &rect);
   const int w = std::max(1, int(rect.right - rect.left));
   const int h = std::max(1, int(rect.bottom - rect.top));
   HWND hidden = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, HIDDEN_WINDOW_CLASS, L"Luma Hidden D3D11 Target", WS_POPUP, -32000, -32000, w,
      h, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
   if (!hidden)
   {
      Log::Error("D3D12SwapchainProxy: failed to create hidden offscreen window (error {})", GetLastError());
      return nullptr;
   }
   {
      std::scoped_lock lock(window_map_mutex);
      hidden_to_game_window[hidden] = game_window;
   }
   return hidden;
}

void DestroyHiddenWindow(HWND hidden_window)
{
   if (!hidden_window)
      return;
   {
      std::scoped_lock lock(window_map_mutex);
      hidden_to_game_window.erase(hidden_window);
   }
   if (IsWindow(hidden_window))
      DestroyWindow(hidden_window);
}

bool Attach(IDXGISwapChain* game_swapchain, ID3D11Device* device, HWND game_window, HWND hidden_window, UINT width, UINT height, UINT buffer_count,
   DXGI_FORMAT format, DXGI_COLOR_SPACE_TYPE color_space, bool tearing)
{
   if (!game_swapchain || !device || !game_window)
      return false;

   D3D12Interop::Context* interop = D3D12Interop::GetOrCreate(device);
   if (!interop || !D3D12Interop::Init(*interop, device))
   {
      Log::Error("D3D12SwapchainProxy: failed to initialize shared D3D12Interop");
      return false;
   }

   std::expected<Created, HRESULT> created = CreateSwapchain(device, *interop, game_window, width, height, buffer_count, format, color_space, tearing);
   if (!created)
      return false;

   ProxyState* state = Hooks::Lifetime::SetState<ProxyState>(game_swapchain);
   if (!state)
      return false;
   state->game_window = game_window;
   state->hidden_window = hidden_window;
   state->interop = interop;
   state->swapchain_12 = std::move(created->swapchain);
   state->width = width;
   state->height = height;
   state->buffer_count = created->buffer_count;
   state->format = format;
   state->color_space = color_space;
   state->tearing = tearing;
   state->wrapped_by_fg = created->wrapped_by_fg;
   state->SetActive(true);

   Log::Info("D3D12SwapchainProxy: attached D3D12 swapchain ({}x{}, {} buffers, format {}) for D3D11 swapchain {}", width, height,
      created->buffer_count, int(format), static_cast<void*>(game_swapchain));
   return true;
}

std::expected<bool, HRESULT> Recreate(IDXGISwapChain* game_swapchain)
{
   ProxyState* state = Find(game_swapchain);
   if (!state || !state->active || !state->swapchain_12 || !state->interop || !state->interop->device_11)
      return std::unexpected(E_FAIL);
   Hooks::Scope::Guard scope;
   state->ReleaseSwapchain();
   std::expected<Created, HRESULT> created = CreateSwapchain(state->interop->device_11.Get(), *state->interop, state->game_window, state->width,
      state->height, state->buffer_count, state->format, state->color_space, state->tearing);
   if (!created)
   {
      // The game presents into its hidden window's swapchain, which nobody sees, until a restart
      state->SetActive(false);
      return std::unexpected(created.error());
   }
   state->swapchain_12 = std::move(created->swapchain);
   state->buffer_count = created->buffer_count;
   state->wrapped_by_fg = created->wrapped_by_fg;
   state->logged_errors = 0;
   if (state->hdr_metadata)
      if (ComPtr<IDXGISwapChain4> sc4; SUCCEEDED(state->swapchain_12.As(&sc4)))
         sc4->SetHDRMetaData(DXGI_HDR_METADATA_TYPE_HDR10, sizeof(*state->hdr_metadata), &*state->hdr_metadata);
   Log::Info("D3D12SwapchainProxy: recreated the D3D12 swapchain for D3D11 swapchain {}{}", static_cast<void*>(game_swapchain),
      created->wrapped_by_fg ? " with frame generation" : "");
   return created->wrapped_by_fg;
}

ID3D12CommandQueue* GetQueue(IDXGISwapChain* game_swapchain)
{
   const ProxyState* state = Find(game_swapchain);
   return (state && state->active && state->interop) ? state->interop->command_queue.Get() : nullptr;
}

IDXGISwapChain* GetFrameGenerationSwapchain(IDXGISwapChain* game_swapchain)
{
   const ProxyState* state = Find(game_swapchain);
   return (state && state->active && state->wrapped_by_fg) ? state->swapchain_12.Get() : nullptr;
}

void Detach(IDXGISwapChain* game_swapchain)
{
   ProxyState* state = Find(game_swapchain);
   if (!state)
      return;
   Hooks::Scope::Guard scope;
   state->ReleaseSwapchain();
   state->SetActive(false);
}

bool IsAttached()
{
   return attached_count.load(std::memory_order_acquire) > 0;
}

bool IsProxied(IDXGISwapChain* game_swapchain)
{
   const ProxyState* state = Find(game_swapchain);
   return state && state->active && state->swapchain_12 != nullptr;
}

IDXGISwapChain3* GetD3D12Swapchain(IDXGISwapChain* game_swapchain)
{
   const ProxyState* state = Find(game_swapchain);
   return (state && state->active) ? state->swapchain_12.Get() : nullptr;
}

bool Resize(IDXGISwapChain* game_swapchain, UINT buffer_count, UINT width, UINT height, DXGI_FORMAT format, DXGI_COLOR_SPACE_TYPE color_space)
{
   ProxyState* state = Find(game_swapchain);
   if (!state || !state->active || !state->swapchain_12 || !state->interop)
      return false;

   Hooks::Scope::Guard scope;
   if (state->wrapped_by_fg)
      if (const SuspendHook suspend = suspend_hook.load(std::memory_order_acquire))
         suspend(state->interop->command_queue.Get(), state->swapchain_12.Get());
   D3D12Interop::WaitForIdle(*state->interop);
   const UINT count = std::max(2u, buffer_count ? buffer_count : state->buffer_count);
   const UINT flags = state->tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0u;
   const HRESULT hr = state->swapchain_12->ResizeBuffers(count, width, height, format, flags);
   if (FAILED(hr))
   {
      Log::Error("D3D12SwapchainProxy: ResizeBuffers failed ({}x{}, format {}, hr = 0x{:08X})", width, height, int(format), uint32_t(hr));
      return false;
   }
   state->swapchain_12->SetColorSpace1(color_space);
   state->width = width;
   state->height = height;
   state->buffer_count = count;
   state->format = format;
   state->color_space = color_space;
   return true;
}

bool SetColorSpace(IDXGISwapChain* game_swapchain, DXGI_COLOR_SPACE_TYPE color_space)
{
   ProxyState* state = Find(game_swapchain);
   if (!state || !state->active || !state->swapchain_12)
      return false;
   Hooks::Scope::Guard scope;
   if (FAILED(state->swapchain_12->SetColorSpace1(color_space)))
      return false;
   state->color_space = color_space;
   return true;
}

bool SetHdrMetadata(IDXGISwapChain* game_swapchain, DXGI_HDR_METADATA_TYPE type, UINT size, void* metadata)
{
   ProxyState* state = Find(game_swapchain);
   if (!state || !state->active || !state->swapchain_12)
      return false;
   Hooks::Scope::Guard scope;
   if (type == DXGI_HDR_METADATA_TYPE_HDR10 && size == sizeof(DXGI_HDR_METADATA_HDR10) && metadata)
      state->hdr_metadata = *static_cast<const DXGI_HDR_METADATA_HDR10*>(metadata);
   else if (type == DXGI_HDR_METADATA_TYPE_NONE)
      state->hdr_metadata.reset();
   ComPtr<IDXGISwapChain4> sc4;
   if (FAILED(state->swapchain_12.As(&sc4)))
      return false;
   return SUCCEEDED(sc4->SetHDRMetaData(type, size, metadata));
}

bool Present(IDXGISwapChain* game_swapchain, ID3D11DeviceContext* context, ID3D11Resource* composed_back_buffer, UINT sync_interval, UINT flags)
{
   ProxyState* state = Find(game_swapchain);
   if (!state || !state->active || !state->swapchain_12 || !state->interop || !context || !composed_back_buffer)
      return false;

   D3D12Interop::Context& interop = *state->interop;
   D3D12Interop::SharedTexture& shared_bb = interop.textures[size_t(D3D12Interop::TextureSlot::FgBackBuffer)];
   if (!D3D12Interop::UpdateSharedTextureFrom(interop, shared_bb, composed_back_buffer))
      return false;

   Hooks::Scope::Guard scope;
   context->CopyResource(shared_bb.resource_11.Get(), composed_back_buffer);

   ID3D12GraphicsCommandList* const command_list = D3D12Interop::BeginCommandList(interop, context);
   if (!command_list)
      return false;

   const UINT bb_index = state->swapchain_12->GetCurrentBackBufferIndex();
   ComPtr<ID3D12Resource> d3d12_bb;
   if (FAILED(state->swapchain_12->GetBuffer(bb_index, IID_PPV_ARGS(&d3d12_bb))) || !d3d12_bb)
      return false;

   D3D12_RESOURCE_BARRIER pre[2] = {};
   pre[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
   pre[0].Transition = {d3d12_bb.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST};
   pre[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
   pre[1].Transition = {shared_bb.resource_12.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON,
      D3D12_RESOURCE_STATE_COPY_SOURCE};
   command_list->ResourceBarrier(2, pre);

   command_list->CopyResource(d3d12_bb.Get(), shared_bb.resource_12.Get());

   D3D12_RESOURCE_BARRIER post[2] = {};
   post[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
   post[0].Transition = {d3d12_bb.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT};
   post[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
   post[1].Transition = {shared_bb.resource_12.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_SOURCE,
      D3D12_RESOURCE_STATE_COMMON};
   command_list->ResourceBarrier(2, post);

   if (PrePresentHook pre_cb = pre_present_hook.load(std::memory_order_acquire))
      pre_cb(interop.device_11.Get(), interop.command_queue.Get(), state->swapchain_12.Get(), command_list,
         state->color_space == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);

   if (!D3D12Interop::ExecuteCommandListAsync(interop, context))
      return false;

   const UINT present_flags = (sync_interval == 0 && state->tearing) ? (flags | DXGI_PRESENT_ALLOW_TEARING) : (flags & ~UINT(DXGI_PRESENT_ALLOW_TEARING));
   // Wrapped FG swapchains must go through their COM Present vtable (inside Scope::Guard) so FG interpolates
   const HRESULT hr = state->wrapped_by_fg ? state->swapchain_12->Present(sync_interval, present_flags)
                                           : Hooks::DXGI::PresentDirect(state->swapchain_12.Get(), sync_interval, present_flags);
   if (PostPresentHook post_cb = post_present_hook.load(std::memory_order_acquire))
      post_cb(interop.device_11.Get(), interop.command_queue.Get(), state->swapchain_12.Get());
   if (FAILED(hr) && state->logged_errors++ < 10)
      Log::Error("D3D12SwapchainProxy: Present failed (0x{:08X})", uint32_t(hr));
   return SUCCEEDED(hr);
}
} // namespace D3D12SwapchainProxy
} // namespace D3D11
} // namespace Display
} // namespace Luma
