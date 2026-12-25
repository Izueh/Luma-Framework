#pragma once

#include "Effects/FrameGeneration/D3D12/D3D12FrameGenerationModule.hpp"
#include "Effects/FrameGeneration/D3D12/D3D12Reflex.hpp"

#include <string>

#if defined(LUMA_USE_STREAMLINE) && LUMA_USE_STREAMLINE
#include <sl_dlss_g.h>
#endif

namespace Luma {
namespace Effects {
namespace FG {
namespace D3D12 {
namespace DlssG {

struct State
{
#if defined(LUMA_USE_STREAMLINE) && LUMA_USE_STREAMLINE
   PFun_slDLSSGSetOptions* set_options = nullptr;
   PFun_slDLSSGGetState* get_state = nullptr;
#endif
   Capabilities capabilities;
   IDXGISwapChain1* swapchain = nullptr;
   DXGI_SWAP_CHAIN_DESC1 desc = {};
   uint32_t min_dimension = 0;
   uint32_t applied_generated_frames = 0;
   std::optional<bool> applied_enabled;
   bool dynamic_resolution = false;
   bool applied_dynamic_resolution = false;
   DebugView applied_debug_view = DebugView::Off;
   uint32_t last_error = 0;
   bool reset = true;
   // Why this frame doesn't generate (null when it does), and the reason last logged
   const char* idle_reason = nullptr;
   std::string logged_idle_reason;
};

struct PresentStatus
{
   uint32_t frames = 0;
   uint32_t status = 0;
   ID3D12Fence* inputs_ready = nullptr;
   uint64_t inputs_value = 0;
};

std::optional<Capabilities> Load(State& state, ID3D12Device* device);
bool Unload(State& state);
std::expected<Microsoft::WRL::ComPtr<IDXGISwapChain1>, HRESULT> CreateSwapchain(State& state, const SwapchainRequest& request);
bool Configure(State& state, const Config& config);
bool TagFrame(State& state, Reflex::State& reflex, const FrameInputs& inputs, uint64_t frame_id);
bool Suspend(State& state);

std::optional<PresentStatus> GetPresentStatus(State& state);
// After the present: logs when the reason DLSS-G doesn't generate changes (`state.idle_reason`, or Streamline's own count and status)
void LogGenerating(State& state, const std::optional<PresentStatus>& status);
} // namespace DlssG
} // namespace D3D12
} // namespace FG
} // namespace Effects
} // namespace Luma
