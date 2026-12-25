#pragma once

#include <cstdint>
#include <expected>
#include <optional>

#include "Effects/FrameGeneration/D3D12/D3D12FrameGenerationModule.hpp"

namespace Luma {
namespace Effects {
namespace FG {
namespace D3D12 {
namespace XeSSFG {

struct State
{
   void* handle = nullptr; // xefg_swapchain_handle_t
   Capabilities capabilities;
   bool has_swapchain = false;
   std::optional<bool> applied_enabled;
   std::optional<bool> applied_ui_composition;
   std::optional<DebugView> applied_debug_view;
   uint32_t applied_generated_frames = 1;
   uint32_t presented_frames = 1;
   uint32_t logged_errors = 0;
};

// The context on `device`, and what it can do there
std::optional<Capabilities> Load(State& state, ID3D12Device* device);
bool Unload(State& state);
// `low_latency` is XeLL's context, which XeSS-FG requires
std::expected<Microsoft::WRL::ComPtr<IDXGISwapChain1>, HRESULT> CreateSwapchain(State& state, const SwapchainRequest& request, void* low_latency);
void Configure(State& state, const Config& config);
bool TagFrame(State& state, const FrameInputs& inputs, uint64_t frame_id);
// After the real Present: frames presented for the last real one, the real one included
uint32_t GetPresentedFrames(State& state);
} // namespace XeSSFG
} // namespace D3D12
} // namespace FG
} // namespace Effects
} // namespace Luma
