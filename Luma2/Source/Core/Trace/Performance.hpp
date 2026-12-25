#pragma once

#include <cstdint>
#include <span>

namespace Luma {
namespace Trace {
namespace Performance {

struct FramePacing
{
   float native_fps = 0.f;
   // Real and generated frames put on screen
   float output_fps = 0.f;
   float frame_time_ms = 0.f;
};

struct PresentSample
{
   double seconds = 0.0;
   uint32_t presented_frames = 1;
};

// At every game present (the overlay and MCP's status show it): `presented_frames` is how many frames that present put on screen, more
// than one when frame generation added some
void RecordPresent(uint32_t presented_frames);
// Over the last second of recorded presents; zero when there were none
FramePacing GetFramePacing();
void Reset();
// The pacing of `samples` (oldest first). Public for the tests.
FramePacing ComputeFramePacing(std::span<const PresentSample> samples);
} // namespace Performance
} // namespace Trace
} // namespace Luma
