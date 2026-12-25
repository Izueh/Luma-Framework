#pragma once

#include <cstdint>

#include <d3d12.h>

#include "Effects/FrameGeneration/FrameGenerationModule.hpp"

namespace Luma {
namespace Effects {
namespace FG {
namespace D3D12 {
namespace XeLL {

struct State
{
   void* context = nullptr; // xell_context_handle_t
   std::optional<LowLatencyMode> applied_mode;
   uint32_t logged_errors = 0;
};

bool Load(State& state, ID3D12Device* device);
void Unload(State& state);
void SetMode(State& state, LowLatencyMode mode);
void MarkPresentStart(State& state, uint64_t frame_id);
void MarkPresentEnd(State& state, uint64_t frame_id);
// Waits until the next frame should start, then marks its simulation start
void Sleep(State& state, uint64_t frame_id);
} // namespace XeLL
} // namespace D3D12
} // namespace FG
} // namespace Effects
} // namespace Luma
