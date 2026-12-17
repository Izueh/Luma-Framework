#include "Display/DXGI/DXGISwapchain.hpp"

#include <algorithm>
#include <atomic>
#include <utility>
#include <mutex>
#include <variant>
#include <vector>

#include <d3d11.h>
#include <d3d12.h>

#include "Display/DisplayComposition.hpp"
#include "Display/D3D12/D3D12Composition.hpp"
#include "Display/DisplayMode.hpp"
#include "DeviceData/DeviceData.hpp"
#include "Hooks/DXGI/DXGISwapchainProxy.hpp"
#include "Hooks/ObjectLifetime.hpp"
#include "Display/D3D11/D3D11Swapchain.hpp"
#include "Display/D3D11/D3D12SwapchainProxy.hpp"
#include "Display/D3D12/D3D12Swapchain.hpp"
#include "Effects/FrameGeneration/FrameGenerationModule.hpp"
#include "Effects/FrameGeneration/D3D11/D3D11FrameGenerationModule.hpp"
#include "Effects/FrameGeneration/D3D12/D3D12FrameGenerationModule.hpp"
#include "System/MonitorDisplay.hpp"
#include "System/WindowPolicy.hpp"
#if DEVELOPMENT
#include "Trace/DebugDraw.hpp"
#endif
#include "Log/Log.hpp"
#include "Utils/Overloaded.hpp"

using Microsoft::WRL::ComPtr;

namespace Luma {
namespace Display {
namespace Swapchain {
namespace DXGI {
namespace {
// What Luma made of the game's request at creation. A resize keeps all of it but the format.
struct Real
{
   UINT count = 2;
   UINT flags = 0;
   bool flip = true;
   bool tearing = false;
   DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
   OutputMode output = OutputMode::Sdr;
   UINT width = 0;
   UINT height = 0;
};

struct Pending
{
   Mode mode = Mode::Mirror;
   BufferDesc game;
   Real real;
   HWND window = nullptr;
   HWND hidden_window = nullptr;
   bool game_fullscreen = false;
   System::Display::Info display;
};

thread_local std::optional<Pending> pending;

struct ResizePlan
{
   BufferDesc game;
   Real real;
   std::optional<DXGI_COLOR_SPACE_TYPE> game_color_space;
};

struct State
{
   std::optional<ResizePlan> resize;
   HRESULT output_error = S_OK;
   Mode mode = Mode::Mirror;
   Presenter presenter;
   HWND window = nullptr;
   BufferDesc game;
   Real real;
   bool game_fullscreen = false; // What the game asked for, borderless
   bool borderless = false; // Fullscreen as it was when the swapchain was created (the setting applies at the next one)
   // The game's back buffers and which one it draws next (Mirror). The game asks for them from any thread.
   std::mutex mutex;
   std::vector<ComPtr<IUnknown>> buffers;
   UINT index = 0;
   std::optional<DXGI_COLOR_SPACE_TYPE> game_color_space;
   DXGI_COLOR_SPACE_TYPE color_space = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
   System::Display::Info display;
   D3D11::Composition d3d11;
   Display::Composition::D3D12::RendererPtr d3d12;
   bool composed = false;
   bool switch_failed_logged = false;
   bool color_confirmed = true;
   std::optional<OutputMode> blocked_output;
   std::atomic<bool> output_pending = false;
   bool hdr_requested = false;
   // The thread presenting, and a composition an overlay's request ran ahead of this frame's present
   std::atomic<DWORD> present_thread = 0;
   bool composed_early = false;
   // This frame's composition ran (until the real present returns): an overlay asking for a buffer after it doesn't compose again
   bool composed_this_frame = false;
   bool wrapped = false;
   bool above_reshade = false;
   // The game set a color space or HDR metadata, or an overlay hook attached: republish across the next couple of presents so lazy overlay renderers see it
   std::atomic<uint8_t> reapply_color_space = 0;
   bool waits_for_resize = false;
   // Shader-side SDR fallback when OutputMode wants SDR but the real HDR swapchain can't resize live (InPlace or ReShade-blocked Mirror)
   bool shader_sdr = false;
};

constexpr uint8_t COLOR_SPACE_PUBLISH_FRAMES = 2;

void ScheduleColorSpacePublish(State& state)
{
   state.reapply_color_space.store(COLOR_SPACE_PUBLISH_FRAMES, std::memory_order_relaxed);
}

bool ConsumeColorSpacePublish(State& state)
{
   uint8_t remaining = state.reapply_color_space.load(std::memory_order_relaxed);
   while (remaining > 0)
   {
      if (state.reapply_color_space.compare_exchange_weak(remaining, uint8_t(remaining - 1), std::memory_order_relaxed))
         return true;
   }
   return false;
}

std::mutex status_mutex;
Status status;

State* Find(IDXGISwapChain* swapchain)
{
   return swapchain ? Hooks::Lifetime::GetState<State>(swapchain) : nullptr;
}

bool IsD3D11(const State& state)
{
   return std::holds_alternative<ID3D11Device*>(state.presenter);
}

bool IsLinear(DXGI_FORMAT format)
{
   return format == DXGI_FORMAT_R16G16B16A16_FLOAT || format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
}

// The real buffers' format for an output mode. SDR keeps the game's 10 bits or BGRA order, without sRGB (flip model has none).
DXGI_FORMAT GetFormat(OutputMode output, DXGI_FORMAT game)
{
   switch (output)
   {
   case OutputMode::Hdr10: return DXGI_FORMAT_R10G10B10A2_UNORM;
   case OutputMode::ScRgb: return DXGI_FORMAT_R16G16B16A16_FLOAT;
   default:
      if (game == DXGI_FORMAT_R10G10B10A2_UNORM)
         return game;
      if (game == DXGI_FORMAT_B8G8R8A8_UNORM || game == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB)
         return DXGI_FORMAT_B8G8R8A8_UNORM;
      return DXGI_FORMAT_R8G8B8A8_UNORM;
   }
}

DXGI_COLOR_SPACE_TYPE GetColorSpace(OutputMode output, DXGI_FORMAT format)
{
   if (output == OutputMode::Hdr10)
      return DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
   return format == DXGI_FORMAT_R16G16B16A16_FLOAT ? DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709 : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
}

// Windows performs scRGB's sRGB encoding on SDR output.
Display::Composition::Encoding GetEncoding(OutputMode output, DXGI_FORMAT format)
{
   if (output == OutputMode::Hdr10)
      return Display::Composition::Encoding::Pq;
   return format == DXGI_FORMAT_R16G16B16A16_FLOAT ? Display::Composition::Encoding::Linear : Display::Composition::Encoding::Srgb;
}

// Luma's changes to the game's swapchain flags, the same at creation and every resize (a resize can't change tearing)
UINT GetFlags(UINT game_flags, bool flip, bool tearing)
{
   UINT flags = game_flags;
   if (IsBorderless())
      flags &= ~UINT(DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH);
   if (flip)
      flags &= ~UINT(DXGI_SWAP_CHAIN_FLAG_GDI_COMPATIBLE); // Not with a float format, and the game's buffers carry it
   if (tearing)
      flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
   return flags;
}

// The real buffers' size for the game's: the same, but scaled by Development.Swapchain.Scale in Mirror (the game's zero size then
// resolved to the window's, which a scaled one isn't)
void ScaleSize(Mode mode, bool flip, HWND window, BufferDesc& game, UINT& width, UINT& height)
{
   const float scale = GetScale();
   width = game.width;
   height = game.height;
   if (mode != Mode::Mirror || !flip || scale == 1.f)
      return;
   if (game.width == 0 || game.height == 0)
   {
      RECT client = {};
      GetClientRect(window, &client);
      game.width = UINT(std::max(client.right - client.left, LONG(1)));
      game.height = UINT(std::max(client.bottom - client.top, LONG(1)));
   }
   width = std::max(1u, UINT(float(game.width) * scale + 0.5f));
   height = std::max(1u, UINT(float(game.height) * scale + 0.5f));
}

bool IsFlipFormat(DXGI_FORMAT format)
{
   return format == DXGI_FORMAT_R8G8B8A8_UNORM || format == DXGI_FORMAT_B8G8R8A8_UNORM || format == DXGI_FORMAT_R10G10B10A2_UNORM ||
      format == DXGI_FORMAT_R16G16B16A16_FLOAT;
}

// The game asked for an HDR swapchain: an HDR color space, or a float format without one (DXGI presents those as scRGB)
bool GameRequestsHdr(DXGI_FORMAT format, std::optional<DXGI_COLOR_SPACE_TYPE> color_space)
{
   if (!color_space)
      return format == DXGI_FORMAT_R16G16B16A16_FLOAT;
   return *color_space == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 || *color_space == DXGI_COLOR_SPACE_RGB_STUDIO_G2084_NONE_P2020 ||
      (*color_space == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709 && format == DXGI_FORMAT_R16G16B16A16_FLOAT);
}

bool GameRequestsHdr(const State& state)
{
   return GameRequestsHdr(state.game.format, state.game_color_space);
}

// Native: what the real buffers present, from the color space the game set, or their format without one (what the overlay encodes for)
void DescribeNativeOutput(State& state)
{
   state.color_space = state.game_color_space.value_or(
      state.real.format == DXGI_FORMAT_R16G16B16A16_FLOAT ? DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709 : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
   if (state.color_space == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 || state.color_space == DXGI_COLOR_SPACE_RGB_STUDIO_G2084_NONE_P2020)
      state.real.output = OutputMode::Hdr10;
   else if (state.real.format == DXGI_FORMAT_R16G16B16A16_FLOAT && state.color_space == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709)
      state.real.output = OutputMode::ScRgb;
   else
      state.real.output = OutputMode::Sdr;
}

Pending Rewrite(const BufferDesc& game, DXGI_SWAP_EFFECT& swap_effect, BOOL& windowed, HWND window)
{
   Pending request = {.mode = GetMode(), .game = game, .window = window, .game_fullscreen = !windowed};
   request.display = System::Display::Query(window);
   const bool chooses_output = ManagesOutput(request.mode);
   Real& real = request.real;
   real.flip = UsesFlipModel() && (chooses_output || IsFlipFormat(game.format));
   // The game's own flags may already ask for it
   real.tearing = (game.flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) || (real.flip && AllowsTearing());
   if (chooses_output)
   {
      // The game sets its color space after creating the swapchain: a change from this guess switches at present
      real.output = GetOutputMode(request.display.hdr_enabled, GameRequestsHdr(game.format, std::nullopt));
      real.format = real.flip ? GetFormat(real.output, game.format) : game.format;
   }
   else
   {
      real.format = game.format;
   }
   real.count = real.flip ? std::max(2u, game.count) : game.count;
   real.flags = GetFlags(game.flags, real.flip, real.tearing);
   ScaleSize(request.mode, real.flip, window, request.game, real.width, real.height);
   if (real.flip)
      swap_effect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
   if (IsBorderless())
      windowed = TRUE;
   return request;
}

Hooks::SwapchainProxy::ReShadeSwapchainView GetReShadeSwapchainViewOfState(const State& state)
{
   if (state.mode != Mode::Mirror || !state.wrapped || state.above_reshade)
      return Hooks::SwapchainProxy::ReShadeSwapchainView::SameAsOverlay;
   return Hooks::SwapchainProxy::IsReShadeBridged() ? Hooks::SwapchainProxy::ReShadeSwapchainView::RealInsideWindows : Hooks::SwapchainProxy::ReShadeSwapchainView::SameAsGame;
}

void ApplyColorSpace(IDXGISwapChain* swapchain, State& state, bool at_present = false)
{
   if (!state.real.flip)
      return;
   state.color_confirmed = false;
   const DXGI_COLOR_SPACE_TYPE color_space = GetColorSpace(state.real.output, state.real.format);
   ComPtr<IDXGISwapChain3> swapchain3;
   UINT support = 0;
   if (FAILED(swapchain->QueryInterface(IID_PPV_ARGS(&swapchain3))) || FAILED(swapchain3->CheckColorSpaceSupport(color_space, &support)) ||
      !(support & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT) || FAILED(Hooks::SwapchainProxy::SetColorSpace1(swapchain3.Get(), color_space)))
   {
      Log::Warning("Swapchain: {} can't present color space {} (format {})", static_cast<void*>(swapchain), GetName(color_space), uint32_t(state.real.format));
      return;
   }
   // A wrapper can still be creating or rebuilding its views. Notify it across the next presents after its call returns.
   if (!at_present)
      ScheduleColorSpacePublish(state);
   if (Display::D3D11::D3D12SwapchainProxy::IsProxied(swapchain) && !Display::D3D11::D3D12SwapchainProxy::SetColorSpace(swapchain, color_space))
   {
      Log::Warning("Swapchain: visible output rejected {}", GetName(color_space));
      return;
   }
   state.color_confirmed = true;
   state.color_space = color_space;
   RecordColorSpace(swapchain, color_space);
   ComPtr<IDXGISwapChain4> swapchain4;
   if (FAILED(swapchain->QueryInterface(IID_PPV_ARGS(&swapchain4))))
      return;
   if (state.real.output == OutputMode::Hdr10 && SetsHdrMetadata())
   {
      // BT.2020 primaries and a D65 white point, in 0.00002 units; the display's luminance, the minimum in 0.0001 nits
      constexpr auto CHROMATICITY = [](float value) { return UINT16(value * 50000.f + 0.5f); };
      const DXGI_HDR_METADATA_HDR10 metadata = {
         .RedPrimary = {CHROMATICITY(0.708f), CHROMATICITY(0.292f)},
         .GreenPrimary = {CHROMATICITY(0.170f), CHROMATICITY(0.797f)},
         .BluePrimary = {CHROMATICITY(0.131f), CHROMATICITY(0.046f)},
         .WhitePoint = {CHROMATICITY(0.3127f), CHROMATICITY(0.3290f)},
         .MaxMasteringLuminance = UINT(state.display.peak_nits + 0.5f),
         .MinMasteringLuminance = UINT(state.display.min_nits * 10000.f + 0.5f),
         .MaxContentLightLevel = UINT16(std::min(state.display.peak_nits, 65535.f)),
         .MaxFrameAverageLightLevel = UINT16(std::min(state.display.max_full_frame_nits, 65535.f)),
      };
      Hooks::SwapchainProxy::SetHDRMetaData(swapchain4.Get(), DXGI_HDR_METADATA_TYPE_HDR10, sizeof(metadata), const_cast<DXGI_HDR_METADATA_HDR10*>(&metadata));
      Display::D3D11::D3D12SwapchainProxy::SetHdrMetadata(swapchain, DXGI_HDR_METADATA_TYPE_HDR10, sizeof(metadata),
         const_cast<DXGI_HDR_METADATA_HDR10*>(&metadata));
   }
   else
   {
      Hooks::SwapchainProxy::SetHDRMetaData(swapchain4.Get(), DXGI_HDR_METADATA_TYPE_NONE, 0, nullptr);
      Display::D3D11::D3D12SwapchainProxy::SetHdrMetadata(swapchain, DXGI_HDR_METADATA_TYPE_NONE, 0, nullptr);
   }
}

bool CreateBuffers(State& state, const BufferDesc& game)
{
   std::vector<ComPtr<IUnknown>> buffers;
   std::visit(
      Overloaded{
         [&](ID3D11Device* device) {
            if (ComPtr<ID3D11Texture2D> buffer = D3D11::CreateBuffer(device, game))
               buffers.push_back(std::move(buffer));
         },
         [&](ID3D12CommandQueue* queue) {
            ComPtr<ID3D12Device> device;
            if (SUCCEEDED(queue->GetDevice(IID_PPV_ARGS(&device))))
            {
               for (UINT i = 0; i < std::max(1u, game.count); i++)
               {
                  if (ComPtr<ID3D12Resource> buffer = D3D12::CreateBuffer(device.Get(), game, i))
                     buffers.push_back(std::move(buffer));
               }
            }
         },
      },
      state.presenter);
   const UINT expected = std::holds_alternative<ID3D11Device*>(state.presenter) ? 1u : std::max(1u, game.count);
   if (buffers.size() != expected)
      return false;
   std::scoped_lock lock(state.mutex);
   state.buffers = std::move(buffers);
   state.index = 0;
   return true;
}

void ResolveSizes(IDXGISwapChain* swapchain, State& state)
{
   DXGI_SWAP_CHAIN_DESC real = {};
   swapchain->GetDesc(&real);
   state.real.width = real.BufferDesc.Width;
   state.real.height = real.BufferDesc.Height;
   if (state.game.width == 0 || state.game.height == 0)
   {
      state.game.width = real.BufferDesc.Width;
      state.game.height = real.BufferDesc.Height;
   }
   ComPtr<ID3D12Device> d3d12_ref;
   const Device device = std::visit(
      Overloaded{
         [](ID3D11Device* d3d11) -> Device { return d3d11; },
         [&](ID3D12CommandQueue* queue) -> Device {
            return SUCCEEDED(queue->GetDevice(IID_PPV_ARGS(&d3d12_ref))) ? Device(d3d12_ref.Get()) : Device{};
         },
      },
      state.presenter);
   MONITORINFO monitor = {.cbSize = sizeof(monitor)};
   GetMonitorInfoW(MonitorFromWindow(state.window, MONITOR_DEFAULTTONEAREST), &monitor);
   if (DeviceData* data = Devices::Find(device))
   {
      data->SetOutputResolution({state.game.width, state.game.height});
      data->SetSwapchainResolution({state.real.width, state.real.height},
         {uint32_t(monitor.rcMonitor.right - monitor.rcMonitor.left), uint32_t(monitor.rcMonitor.bottom - monitor.rcMonitor.top)});
   }
}

bool ReleaseRealBuffers(State& state)
{
   return std::visit(
      Overloaded{
         [&](ID3D11Device* device) { D3D11::PrepareResize(device, state.d3d11); return true; },
         [&](ID3D12CommandQueue*) {
            return !state.d3d12 || Display::Composition::D3D12::WaitIdle(*state.d3d12);
         },
      },
      state.presenter);
}

bool RefreshDisplay(IDXGISwapChain* swapchain, State& state, bool force)
{
   // Asked again only when something changed: the queries take long enough to hitch a frame
   const HMONITOR monitor = MonitorFromWindow(state.window, MONITOR_DEFAULTTONEAREST);
   const bool changed = System::Display::HasChanged();
   if (!force && !changed && monitor == state.display.monitor)
      return false;
   ComPtr<IDXGIOutput> output;
   swapchain->GetContainingOutput(&output);
   const System::Display::Info display = System::Display::Query(state.window, output.Get());
   const bool display_changed = display.hdr_enabled != state.display.hdr_enabled || display.monitor != state.display.monitor ||
      display.peak_nits != state.display.peak_nits || display.sdr_white_nits != state.display.sdr_white_nits;
   if (display_changed || force)
   {
      Log::Info("Swapchain: display {} HDR {}{}, peak {:.0f} nits, SDR white {:.0f} nits", static_cast<void*>(display.monitor),
         display.hdr_enabled ? "on" : "off", display.hdr_supported ? "" : " (unsupported)", display.peak_nits, display.sdr_white_nits);
   }
   state.display = display;
   return display_changed;
}

bool ResizeRealBuffers(IDXGISwapChain* swapchain, State& state, OutputMode output, DXGI_FORMAT format)
{
   DXGI_SWAP_CHAIN_DESC real = {};
   swapchain->GetDesc(&real);
   const HRESULT result = Hooks::SwapchainProxy::ResizeBuffers(swapchain, real.BufferCount, real.BufferDesc.Width, real.BufferDesc.Height, format, real.Flags);
   if (SUCCEEDED(result))
      return true;
   if (!state.switch_failed_logged)
      Log::Error("Swapchain: {} couldn't switch to {} (0x{:X})", static_cast<void*>(swapchain), GetName(output), uint32_t(result));
   state.switch_failed_logged = true;
   return false;
}

HRESULT ResizeVisible(IDXGISwapChain* swapchain, const Real& real)
{
   namespace Proxy = Display::D3D11::D3D12SwapchainProxy;
   if (!Proxy::IsProxied(swapchain))
      return S_OK;
   return Proxy::Resize(swapchain, real.count, real.width, real.height, real.format, GetColorSpace(real.output, real.format), IsMirror(swapchain));
}

void SwitchOutput(IDXGISwapChain* swapchain, State& state, OutputMode output)
{
   const DXGI_FORMAT format = GetFormat(output, state.game.format);
   if (!ReleaseRealBuffers(state) || !ResizeRealBuffers(swapchain, state, output, format))
      return;
   Real candidate = state.real;
   candidate.format = format;
   candidate.output = output;
   const Real previous = state.real;
   HRESULT hr = ResizeVisible(swapchain, candidate);
   if (SUCCEEDED(hr))
   {
      state.real = candidate;
      ApplyColorSpace(swapchain, state, true);
      if (!state.color_confirmed)
         hr = DXGI_ERROR_UNSUPPORTED;
   }
   if (FAILED(hr))
   {
      state.real = previous;
      state.switch_failed_logged = true;
      if (!ResizeRealBuffers(swapchain, state, state.real.output, state.real.format) || FAILED(ResizeVisible(swapchain, state.real)))
         state.output_error = hr;
      else
         ApplyColorSpace(swapchain, state, true);
      Log::Error("Swapchain: visible output change failed (0x{:08X}), rollback {}", uint32_t(hr), SUCCEEDED(state.output_error));
      return;
   }
   Log::Info("Swapchain: {} now presents {} (format {})", static_cast<void*>(swapchain), GetName(output), uint32_t(format));
   state.switch_failed_logged = false;
   state.shader_sdr = false;
   if (state.wrapped)
      ScheduleColorSpacePublish(state);
   Display::DisplayMode::ApplyOutputMode(output != OutputMode::Sdr, state.display, state.window, false);
}

// At present: Windows HDR for the user's HDR choice, Luma's color space again after the game set its own, and in Mirror the output
// mode the display wants (or shader-side SDR when an HDR swapchain can't resize live)
void FollowOutputMode(IDXGISwapChain* swapchain, State& state, bool display_changed, bool commit = false)
{
   const bool game_hdr = GameRequestsHdr(state);
   const bool requests_hdr = RequestsHdr(game_hdr);
   if (requests_hdr && !state.hdr_requested && state.display.hdr_supported && !state.display.hdr_enabled)
   {
      Log::Info("Swapchain: turning Windows HDR on for the HDR output picked: {}", System::Display::SetHdrEnabled(state.window, true) ? "done" : "failed");
      display_changed |= RefreshDisplay(swapchain, state, true);
   }
   state.hdr_requested = requests_hdr;
   const OutputMode desired = GetOutputMode(state.display.hdr_enabled, game_hdr);
   if (display_changed || state.blocked_output != desired)
      state.blocked_output.reset();
   const bool needs_resize = state.mode == Mode::Mirror && state.real.flip && desired != state.real.output;
   const bool defer = needs_resize && !commit &&
      GetReShadeSwapchainViewOfState(state) == Hooks::SwapchainProxy::ReShadeSwapchainView::RealInsideWindows &&
      !Hooks::SwapchainProxy::CanResetReShadeViews(swapchain);
   if (defer && !state.waits_for_resize)
      Log::Info("Swapchain: ReShade holds the output views, switching to {} after a paired frame or game resize", GetName(desired));
   state.waits_for_resize = defer;
   const bool change = needs_resize && !defer && !state.blocked_output;
   if (state.wrapped && !commit)
   {
      if (display_changed)
         ScheduleColorSpacePublish(state);
      state.output_pending = change;
      if (state.output_pending)
         return;
   }
   bool switched = false;
   if (change)
   {
      SwitchOutput(swapchain, state, desired);
      switched = state.real.output == desired;
      if (!switched)
         state.blocked_output = desired;
   }
   const bool shader_sdr = desired == OutputMode::Sdr && state.real.output != OutputMode::Sdr;
   const bool shader_sdr_changed = shader_sdr != state.shader_sdr;
   state.shader_sdr = shader_sdr;
   if (!switched && (display_changed || shader_sdr_changed))
   {
      Display::DisplayMode::ApplyOutputMode(state.real.output != OutputMode::Sdr, state.display, state.window, shader_sdr);
      if (display_changed)
         ScheduleColorSpacePublish(state);
   }
   if (!state.wrapped && !switched && ConsumeColorSpacePublish(state))
      ApplyColorSpace(swapchain, state, true);
}

void UpdateStatus(IDXGISwapChain* swapchain, const State& state)
{
   DXGI_SWAP_CHAIN_DESC real = {};
   swapchain->GetDesc(&real);
   std::scoped_lock lock(status_mutex);
   status = {
      .known = true,
      .mode = std::string(GetName(state.mode)),
      .output_mode = state.color_confirmed ? std::string(GetName(state.real.output)) : "Color space unconfirmed",
      .game_format = state.game.format,
      .real_format = real.BufferDesc.Format,
      .color_space = state.color_space,
      .game_color_space = state.game_color_space,
      .game_width = state.game.width,
      .game_height = state.game.height,
      .real_width = real.BufferDesc.Width,
      .real_height = real.BufferDesc.Height,
      .game_buffers = state.game.count,
      .real_buffers = real.BufferCount,
      .flip_model = state.real.flip,
      .tearing = state.real.tearing,
      .borderless = IsBorderless(),
      .game_fullscreen = state.game_fullscreen,
      .composed = state.composed,
      .wrapped = state.wrapped,
      .reshade_reads_real_swapchain = GetReShadeSwapchainViewOfState(state) == Hooks::SwapchainProxy::ReShadeSwapchainView::RealInsideWindows,
      .waits_for_resize = state.waits_for_resize,
      .hdr_supported = state.display.hdr_supported,
      .hdr_enabled = state.display.hdr_enabled,
      .peak_nits = state.display.peak_nits,
      .sdr_white_nits = state.display.sdr_white_nits,
   };
}
} // namespace

// ---- Creation and resize ----

void PrepareCreation(DXGI_SWAP_CHAIN_DESC& desc)
{
   const BufferDesc game = {desc.BufferDesc.Width, desc.BufferDesc.Height, desc.BufferDesc.Format, desc.BufferCount, desc.SampleDesc.Count, desc.BufferUsage, desc.Flags};
   pending = Rewrite(game, desc.SwapEffect, desc.Windowed, desc.OutputWindow);
   const Real& real = pending->real;
   desc.BufferDesc.Format = real.format;
   desc.BufferDesc.Width = real.width;
   desc.BufferDesc.Height = real.height;
   desc.BufferCount = real.count;
   desc.Flags = real.flags;
   if (real.flip)
      desc.SampleDesc = {1, 0};
   if (pending->mode == Mode::Mirror)
      desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
   else
      desc.BufferUsage |= DXGI_USAGE_RENDER_TARGET_OUTPUT;
}

void PrepareCreation(DXGI_SWAP_CHAIN_DESC1& desc, DXGI_SWAP_CHAIN_FULLSCREEN_DESC& fullscreen_desc, HWND window)
{
   const BufferDesc game = {desc.Width, desc.Height, desc.Format, desc.BufferCount, desc.SampleDesc.Count, desc.BufferUsage, desc.Flags};
   pending = Rewrite(game, desc.SwapEffect, fullscreen_desc.Windowed, window);
   const Real& real = pending->real;
   desc.Format = real.format;
   desc.Width = real.width;
   desc.Height = real.height;
   desc.BufferCount = real.count;
   desc.Flags = real.flags;
   if (real.flip)
   {
      desc.SampleDesc = {1, 0};
      // Only composition swapchains have it
      if (desc.Scaling == DXGI_SCALING_ASPECT_RATIO_STRETCH)
         desc.Scaling = DXGI_SCALING_STRETCH;
   }
   if (pending->mode == Mode::Mirror)
      desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
   else
      desc.BufferUsage |= DXGI_USAGE_RENDER_TARGET_OUTPUT;
}

bool CancelCreation()
{
   const auto request = std::exchange(pending, std::nullopt);
   if (!request || !request->hidden_window)
      return false;
   Display::D3D11::D3D12SwapchainProxy::DestroyHiddenWindow(request->hidden_window);
   return true;
}

void SetPendingHiddenWindow(HWND hidden_window)
{
   if (pending)
      pending->hidden_window = hidden_window;
}

void TrackCreated(IDXGISwapChain* swapchain, const Presenter& presenter)
{
   if (!pending)
      return;
   State* state = Hooks::Lifetime::SetState<State>(swapchain);
   if (!state)
      return;
   Pending request = *std::exchange(pending, std::nullopt);
   state->mode = request.mode;
   state->presenter = presenter;
   state->window = request.window;
   state->game = request.game;
   state->real = request.real;
   state->game_fullscreen = request.game_fullscreen;
   state->display = request.display;
   ResolveSizes(swapchain, *state);
   if (state->mode == Mode::InPlace && IsD3D11(*state))
      D3D11::AttachInPlaceBuffer(swapchain, state->game.format);
   RefreshDisplay(swapchain, *state, true);
   if (state->mode == Mode::Mirror && !CreateBuffers(*state, state->game))
      state->output_error = E_OUTOFMEMORY;
   if (ManagesOutput(state->mode))
   {
      std::visit(
         Overloaded{
            [](ID3D11Device*) {},
            [&](ID3D12CommandQueue* queue) {
               state->d3d12 = Display::Composition::D3D12::CreateRenderer(queue);
               if (!state->d3d12)
                  Log::Error("Swapchain: display composition couldn't be set up on queue {}", static_cast<void*>(queue));
            },
         },
         presenter);
   }
   if (ManagesOutput(state->mode))
   {
      ApplyColorSpace(swapchain, *state);
      Display::DisplayMode::ApplyOutputMode(state->real.output != OutputMode::Sdr, state->display, state->window);
   }
   else
   {
      Display::DisplayMode::SetUnmanaged();
      DescribeNativeOutput(*state);
   }
   state->borderless = IsBorderless();
   if (state->borderless)
   {
      // DXGI's own Alt+Enter would go to exclusive fullscreen without calling the hooked SetFullscreenState
      ComPtr<IDXGIFactory> factory;
      if (SUCCEEDED(swapchain->GetParent(IID_PPV_ARGS(&factory))))
         factory->MakeWindowAssociation(state->window, DXGI_MWA_NO_ALT_ENTER);
      if (state->game_fullscreen)
         System::Window::MakeBorderless(state->window);
   }
   System::Window::SetFocusLossSuppression(state->window, SuppressesFocusLoss());
   Log::Info("Swapchain: {} is {}, {} ({}x{} format {} x{} for the game, format {} x{}{}{})", static_cast<void*>(swapchain), GetName(state->mode),
      GetName(state->real.output), state->game.width, state->game.height, uint32_t(state->game.format), state->game.count, uint32_t(state->real.format),
      state->real.count, state->real.flip ? ", flip" : ", the game's swap effect", state->real.tearing ? ", tearing" : "");
   // Created on a hidden window for frame generation (Handlers::PreCreateSwapChain)
   if (request.hidden_window && (FAILED(state->output_error) || !AttachD3D12Presenter(swapchain, request.hidden_window)))
   {
      Display::D3D11::D3D12SwapchainProxy::DestroyHiddenWindow(request.hidden_window);
      state->output_error = E_FAIL;
      Log::Error("Swapchain: failed to attach a visible DX12 presenter");
   }
   UpdateStatus(swapchain, *state);
}

bool AttachD3D12Presenter(IDXGISwapChain* swapchain, HWND hidden_window)
{
   State* state = Find(swapchain);
   auto* const* device = state ? std::get_if<ID3D11Device*>(&state->presenter) : nullptr;
   if (!device || !*device || !state->window)
      return false;
   return Display::D3D11::D3D12SwapchainProxy::Attach(swapchain, *device, state->window, hidden_window, state->real.width, state->real.height,
      state->real.count, state->real.format, state->color_space, state->real.tearing);
}

bool IsMirror(IDXGISwapChain* swapchain)
{
   const State* state = Find(swapchain);
   return state && state->mode == Mode::Mirror;
}

bool HasComposedEarly(IDXGISwapChain* swapchain)
{
   const State* state = Find(swapchain);
   return state && state->composed_early;
}

HRESULT OutputStatus(IDXGISwapChain* swapchain)
{
   const State* state = Find(swapchain);
   return state ? state->output_error : S_OK;
}

HRESULT PrepareResize(IDXGISwapChain* swapchain, UINT& count, UINT& width, UINT& height, DXGI_FORMAT& format, UINT& flags)
{
   State* state = Find(swapchain);
   if (!state)
      return S_OK;
   if (state->resize)
      return DXGI_ERROR_INVALID_CALL;
   if (!ReleaseRealBuffers(*state))
      return DXGI_ERROR_WAS_STILL_DRAWING;

   ResizePlan& plan = state->resize.emplace(ResizePlan{state->game, state->real, state->game_color_space});
   if (!count)
      count = plan.game.count;
   if (format == DXGI_FORMAT_UNKNOWN)
      format = plan.game.format;
   if (format != plan.game.format)
      plan.game_color_space.reset();
   plan.game = {width, height, format, count, plan.game.sample_count, plan.game.usage, flags};
   Real& real = plan.real;
   ScaleSize(state->mode, real.flip, state->window, plan.game, width, height);
   if (ManagesOutput(state->mode))
   {
      real.output = real.flip ? GetOutputMode(state->display.hdr_enabled, GameRequestsHdr(format, plan.game_color_space)) : OutputMode::Sdr;
      real.format = real.flip ? GetFormat(real.output, format) : format;
      format = real.format;
   }
   count = real.count = real.flip ? std::max(2u, count) : count;
   flags = real.flags = GetFlags(flags, real.flip, real.tearing);
   return S_OK;
}

HRESULT TrackResized(IDXGISwapChain* swapchain, HRESULT result)
{
   State* state = Find(swapchain);
   if (!state || !state->resize)
      return result;
   ResizePlan plan = *std::exchange(state->resize, std::nullopt);
   if (FAILED(result))
      return result;

   DXGI_SWAP_CHAIN_DESC real = {};
   HRESULT hr = swapchain->GetDesc(&real);
   if (SUCCEEDED(hr))
   {
      plan.real.format = real.BufferDesc.Format;
      plan.real.width = real.BufferDesc.Width;
      plan.real.height = real.BufferDesc.Height;
      plan.real.count = real.BufferCount;
      if (!plan.game.width || !plan.game.height)
      {
         plan.game.width = plan.real.width;
         plan.game.height = plan.real.height;
      }
      hr = ResizeVisible(swapchain, plan.real);
      if (SUCCEEDED(hr) && state->mode == Mode::Mirror && !CreateBuffers(*state, plan.game))
         hr = E_OUTOFMEMORY;
   }
   if (FAILED(hr))
   {
      const Real& old = state->real;
      const HRESULT restored = Hooks::SwapchainProxy::ResizeBuffers(swapchain, old.count, old.width, old.height, old.format, old.flags);
      if (FAILED(restored) || FAILED(ResizeVisible(swapchain, old)))
         state->output_error = hr;
      else
      {
         if (state->mode == Mode::InPlace && IsD3D11(*state))
            D3D11::AttachInPlaceBuffer(swapchain, state->game.format);
         if (ManagesOutput(state->mode))
            ApplyColorSpace(swapchain, *state);
      }
      Log::Error("Swapchain: resize failed after carrier resize (0x{:08X}), rollback {}", uint32_t(hr), SUCCEEDED(state->output_error));
      return hr;
   }

   state->waits_for_resize = false;
   state->blocked_output.reset();
   state->output_pending = false;
   state->game = plan.game;
   state->real = plan.real;
   state->game_color_space = plan.game_color_space;
   ClearColorSpaceOnFormatChange(swapchain, plan.real.format);
   ResolveSizes(swapchain, *state);
   if (state->mode == Mode::InPlace && IsD3D11(*state))
      D3D11::AttachInPlaceBuffer(swapchain, state->game.format);
   RefreshDisplay(swapchain, *state, true);
   if (!ManagesOutput(state->mode))
   {
      Display::DisplayMode::SetUnmanaged();
      DescribeNativeOutput(*state);
      UpdateStatus(swapchain, *state);
      return result;
   }
   ApplyColorSpace(swapchain, *state);
   state->shader_sdr = false;
   Display::DisplayMode::ApplyOutputMode(state->real.output != OutputMode::Sdr, state->display, state->window, false);
   UpdateStatus(swapchain, *state);
   return result;
}

// ---- Proxy, buffers and overlay routing ----

bool HasPendingOutput(IDXGISwapChain* swapchain)
{
   const State* state = Find(swapchain);
   return state && state->output_pending.load();
}

void CommitOutput(IDXGISwapChain* swapchain)
{
   State* state = Find(swapchain);
   if (!state || !state->output_pending.exchange(false) || state->resize || FAILED(state->output_error))
      return;
   FollowOutputMode(swapchain, *state, false, true);
   UpdateStatus(swapchain, *state);
}

void PublishOverlayColorSpace(IDXGISwapChain* swapchain)
{
   State* state = Find(swapchain);
   if (state && ManagesOutput(state->mode) && !state->resize && SUCCEEDED(state->output_error) && ConsumeColorSpacePublish(*state))
   {
      ApplyColorSpace(swapchain, *state, true);
      Log::Verbose("DXGI: overlay color space {} on {} (confirmed {})", GetName(state->color_space), static_cast<void*>(swapchain), state->color_confirmed);
   }
}

void OnPresentHookChanged(IDXGISwapChain* swapchain)
{
   if (State* state = Find(swapchain))
      ScheduleColorSpacePublish(*state);
}

void ComposeForOverlay(IDXGISwapChain* swapchain)
{
   State* state = Find(swapchain);
   if (!state || state->mode != Mode::Mirror || GetCurrentThreadId() != state->present_thread || state->composed_early || state->composed_this_frame)
      return;
   Compose(swapchain);
   state->composed_early = true;
}

std::optional<HRESULT> GetBuffer(IDXGISwapChain* swapchain, UINT index, REFIID riid, void** buffer, bool third_party)
{
   State* state = Find(swapchain);
   if (!state || state->mode != Mode::Mirror)
      return std::nullopt;
   if (third_party)
   {
      ComposeForOverlay(swapchain);
      return std::nullopt;
   }
   std::scoped_lock lock(state->mutex);
   if (state->buffers.empty())
      return std::nullopt;
   if (!buffer)
      return E_INVALIDARG;
   // D3D11's buffer 0 is always the one the game draws
   if (IsD3D11(*state))
      index = 0;
   if (index >= state->buffers.size())
      return DXGI_ERROR_INVALID_CALL;
   return state->buffers[index]->QueryInterface(riid, buffer);
}

std::optional<UINT> GetCurrentBackBufferIndex(IDXGISwapChain* swapchain, bool third_party)
{
   State* state = Find(swapchain);
   if (!state || state->mode != Mode::Mirror)
      return std::nullopt;
   if (third_party)
   {
      ComposeForOverlay(swapchain);
      return std::nullopt;
   }
   std::scoped_lock lock(state->mutex);
   return state->index;
}

ComPtr<IUnknown> GetGameBuffer(IDXGISwapChain* swapchain)
{
   State* state = Find(swapchain);
   if (!state || state->mode != Mode::Mirror)
      return nullptr;
   std::scoped_lock lock(state->mutex);
   if (state->buffers.empty())
      return nullptr;
   return state->buffers[IsD3D11(*state) ? 0 : state->index % state->buffers.size()];
}

bool Wraps(IDXGISwapChain* swapchain)
{
   return Find(swapchain) && Swapchain::Wraps();
}

IDXGISwapChain* MarkWrapped(IDXGISwapChain* swapchain, bool above_reshade)
{
   State* state = Find(swapchain);
   if (!state)
      return nullptr;
   state->wrapped = true;
   state->above_reshade = above_reshade;
   Log::Info("Swapchain: the game gets a proxy of {}{}", static_cast<void*>(swapchain), above_reshade ? " (ReShade's wrapper: ReShade and its add-ons present below Luma)" : "");

   // Mirror owns game buffer rotation. Other modes expose the carrier's buffers, and a waitable
   // chain must still signal its own latency handle. The visible output may be plain or provider-owned.
   if (above_reshade || state->mode != Mode::Mirror || !IsD3D11(*state) || (state->real.flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT))
      return nullptr;

   auto* visible = Display::D3D11::D3D12SwapchainProxy::GetD3D12Swapchain(swapchain);
   if (visible)
      Log::Info("Swapchain: presenting only on {} with D3D11 carrier {} idle", static_cast<void*>(visible), static_cast<void*>(swapchain));
   return visible;
}

Hooks::SwapchainProxy::ReShadeSwapchainView GetReShadeSwapchainView(IDXGISwapChain* swapchain)
{
   const State* state = Find(swapchain);
   return state ? GetReShadeSwapchainViewOfState(*state) : Hooks::SwapchainProxy::ReShadeSwapchainView::SameAsOverlay;
}

// ---- Color space, HDR and fullscreen ----

bool SetColorSpace(IDXGISwapChain* swapchain, DXGI_COLOR_SPACE_TYPE color_space)
{
   State* state = Find(swapchain);
   if (!state)
      return false;
   // Native: the game's goes to the real swapchain, recorded for the status
   if (!ManagesOutput(state->mode))
   {
      state->game_color_space = color_space;
      DescribeNativeOutput(*state);
      return false;
   }
   if (!state->real.flip)
      return false;
   if (state->game_color_space != color_space)
      Log::Info("Swapchain: the game set color space {} (kept as its image's, Luma presents {})", GetName(color_space), GetName(state->color_space));
   state->game_color_space = color_space;
   ScheduleColorSpacePublish(*state);
   return true;
}

namespace {
// Where ReShade and Special K keep a swapchain's color space, so they agree on it
constexpr GUID COLOR_SPACE_GUID = {0x18b57e4, 0x1493, 0x4953, {0xad, 0xf2, 0xde, 0x6d, 0x99, 0xcc, 0x5, 0xe5}};
// Luma's own: the format the color space was set for, which a resize to another format ends
constexpr GUID COLOR_SPACE_FORMAT_GUID = {0x6f1c2a7e, 0x3d4b, 0x4c8a, {0x9b, 0x52, 0x1e, 0x7a, 0x60, 0x2d, 0x84, 0x31}};
} // namespace

void RecordColorSpace(IDXGISwapChain* swapchain, DXGI_COLOR_SPACE_TYPE color_space)
{
   // Logged when it changes: games set it again after every resize
   if (GetColorSpace(swapchain) == color_space)
      return;
   swapchain->SetPrivateData(COLOR_SPACE_GUID, sizeof(color_space), &color_space);
   DXGI_SWAP_CHAIN_DESC desc = {};
   swapchain->GetDesc(&desc);
   swapchain->SetPrivateData(COLOR_SPACE_FORMAT_GUID, sizeof(desc.BufferDesc.Format), &desc.BufferDesc.Format);
   Log::Info("DXGI: swapchain {} color space {} ({}), format {}", static_cast<void*>(swapchain), GetName(color_space), uint32_t(color_space),
      uint32_t(desc.BufferDesc.Format));
}

void ClearColorSpaceOnFormatChange(IDXGISwapChain* swapchain, DXGI_FORMAT format)
{
   // A color space set for another format no longer describes the buffers: forgotten until the game sets one again
   DXGI_FORMAT color_space_format = DXGI_FORMAT_UNKNOWN;
   UINT size = sizeof(color_space_format);
   if (SUCCEEDED(swapchain->GetPrivateData(COLOR_SPACE_FORMAT_GUID, &size, &color_space_format)) && color_space_format != format)
   {
      swapchain->SetPrivateData(COLOR_SPACE_GUID, 0, nullptr);
      swapchain->SetPrivateData(COLOR_SPACE_FORMAT_GUID, 0, nullptr);
      Log::Info("DXGI: swapchain {} color space forgotten, its format changed", static_cast<void*>(swapchain));
   }
}

std::optional<DXGI_COLOR_SPACE_TYPE> GetColorSpace(IDXGISwapChain* swapchain)
{
   DXGI_COLOR_SPACE_TYPE color_space = DXGI_COLOR_SPACE_RESERVED;
   UINT size = sizeof(color_space);
   if (FAILED(swapchain->GetPrivateData(COLOR_SPACE_GUID, &size, &color_space)) || size != sizeof(color_space))
      return std::nullopt;
   return color_space;
}

bool SetHdrMetadata(IDXGISwapChain* swapchain, DXGI_HDR_METADATA_TYPE, UINT, const void*)
{
   State* state = Find(swapchain);
   if (!state || !ManagesOutput(state->mode) || !state->real.flip)
      return false;
   ScheduleColorSpacePublish(*state);
   return true;
}

bool SetFullscreenState(IDXGISwapChain* swapchain, BOOL fullscreen)
{
   State* state = Find(swapchain);
   if (!state || !IsBorderless())
      return false;
   state->game_fullscreen = fullscreen;
   if (fullscreen)
      System::Window::MakeBorderless(state->window);
   else
      System::Window::RestoreBorderless(state->window);
   return true;
}

std::optional<BOOL> GetFullscreenState(IDXGISwapChain* swapchain)
{
   State* state = Find(swapchain);
   if (!state || !IsBorderless())
      return std::nullopt;
   return BOOL(state->game_fullscreen);
}

// ---- Present and composition ----

UINT GetPresentFlags(IDXGISwapChain* swapchain, UINT sync_interval, UINT flags)
{
   if (sync_interval != 0 || (flags & DXGI_PRESENT_ALLOW_TEARING))
      return flags;
   State* state = Find(swapchain);
   if (!state || !state->real.tearing)
      return flags;
   // Not in exclusive fullscreen, where DXGI refuses it
   if (!IsBorderless())
   {
      BOOL fullscreen = FALSE;
      if (FAILED(swapchain->GetFullscreenState(&fullscreen, nullptr)) || fullscreen)
         return flags;
   }
   return flags | DXGI_PRESENT_ALLOW_TEARING;
}

bool ComposesWholeBuffer(IDXGISwapChain* swapchain)
{
   const State* state = Find(swapchain);
   return state && state->mode == Mode::Mirror;
}

void Compose(IDXGISwapChain* swapchain)
{
   State* state = Find(swapchain);
   if (!state)
      return;
   // An overlay's request composed this frame already (its own drawing is on the real buffer now)
   if (std::exchange(state->composed_early, false))
      return;
   state->present_thread = GetCurrentThreadId();
   state->composed_this_frame = true;
   const bool display_changed = RefreshDisplay(swapchain, *state, false);
   const bool mirror = state->mode == Mode::Mirror;
   if (ManagesOutput(state->mode))
      FollowOutputMode(swapchain, *state, display_changed);
   const bool game_pq = state->game_color_space &&
      (*state->game_color_space == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 || *state->game_color_space == DXGI_COLOR_SPACE_RGB_STUDIO_G2084_NONE_P2020);
   const Display::Composition::Inputs inputs = {
      .encoding = GetEncoding(state->real.output, state->real.format),
      .game_linear = IsLinear(state->game.format),
      .game_pq = game_pq,
      .always = mirror,
      .off = !ManagesOutput(state->mode),
#if DEVELOPMENT
      .debug_draw_active = Trace::DebugDraw::IsActive(),
#endif
      // The scale stage: the game's image over the real buffer (Mirror only)
      .source_scale = {mirror ? float(state->game.width) / float(std::max(state->real.width, 1u)) : 1.f,
         mirror ? float(state->game.height) / float(std::max(state->real.height, 1u)) : 1.f},
   };
   state->composed = false;
   // The game drew "fg_hudless" this frame: composed like its image, without the UI, for FG (Mirror, where the game's size is known)
   const bool hudless = mirror && Effects::FG::ShouldGenerate();
   if (const std::optional<Display::Composition::Pass> pass = Display::Composition::Plan(inputs))
   {
      ComPtr<IUnknown> game_buffer = mirror ? GetGameBuffer(swapchain) : nullptr;
      std::visit(
         Overloaded{
            [&](ID3D11Device* device) {
               ComPtr<ID3D11Texture2D> texture;
               if (!mirror || (game_buffer && SUCCEEDED(game_buffer.As(&texture))))
                  state->composed = D3D11::Compose(swapchain, device, texture.Get(), state->d3d11, *pass);
               if (hudless && Display::D3D11::D3D12SwapchainProxy::GetFrameGenerationSwapchain(swapchain))
               {
                  ID3D11Texture2D* composed = state->composed
                     ? D3D11::ComposeHudless(swapchain, device, state->game.width, state->game.height, state->d3d11,
                          Display::Composition::MakeHudlessPass(*pass))
                     : nullptr;
                  ComPtr<ID3D11DeviceContext> context;
                  device->GetImmediateContext(&context);
                  Effects::FG::SetComposedHudless(context.Get(), composed);
               }
            },
            [&](ID3D12CommandQueue* queue) {
               ComPtr<ID3D12Resource> resource;
               if (state->d3d12 && (!mirror || (game_buffer && SUCCEEDED(game_buffer.As(&resource)))))
                  state->composed = D3D12::Compose(swapchain, *state->d3d12, resource.Get(), *pass);
               if (hudless)
               {
                  ID3D12Resource* composed = state->composed
                     ? D3D12::ComposeHudless(swapchain, *state->d3d12, state->game.width, state->game.height,
                          Display::Composition::MakeHudlessPass(*pass))
                     : nullptr;
                  ComPtr<ID3D12Device> device;
                  if (SUCCEEDED(queue->GetDevice(IID_PPV_ARGS(&device))))
                     Effects::FG::SetComposedHudless(device.Get(), composed);
               }
            },
         },
         state->presenter);
   }
   UpdateStatus(swapchain, *state);
}

void FinishFrame(IDXGISwapChain* swapchain, bool advance)
{
   State* state = Find(swapchain);
   if (!state)
      return;
   state->composed_this_frame = false;
   state->composed_early = false;
   if (!advance || state->mode != Mode::Mirror)
      return;
   std::scoped_lock lock(state->mutex);
   if (!state->buffers.empty())
      state->index = (state->index + 1) % UINT(state->buffers.size());
}

// ---- Status and formatting ----

Status GetStatus()
{
   std::scoped_lock lock(status_mutex);
   return status;
}

std::string_view GetName(DXGI_COLOR_SPACE_TYPE color_space)
{
   switch (color_space)
   {
   case DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709: return "sRGB (G22 P709)";
   case DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709: return "scRGB (G10 P709)";
   case DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020: return "HDR10 (G2084 P2020)";
   case DXGI_COLOR_SPACE_RGB_STUDIO_G2084_NONE_P2020: return "HDR10 studio (G2084 P2020)";
   case DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P2020: return "G22 P2020";
   default: return "other";
   }
}
} // namespace DXGI
} // namespace Swapchain
} // namespace Display
} // namespace Luma
