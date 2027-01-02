#include "Trace/Performance.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <mutex>
#include <vector>

namespace Luma {
namespace Trace {
namespace Performance {
namespace {

constexpr double WINDOW_SECONDS = 1.0;
// A second at 2000 fps
constexpr size_t MAX_SAMPLES = 2048;

// Lock order: never held with another lock
std::mutex mutex;
std::array<PresentSample, MAX_SAMPLES> samples;
size_t next = 0;
size_t count = 0;

double GetSeconds()
{
   return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
} // namespace

void RecordPresent(uint32_t presented_frames)
{
   const PresentSample sample = {.seconds = GetSeconds(), .presented_frames = presented_frames};
   std::scoped_lock lock(mutex);
   samples[next] = sample;
   next = (next + 1) % MAX_SAMPLES;
   count = std::min(count + 1, MAX_SAMPLES);
}

FramePacing GetFramePacing()
{
   const double now = GetSeconds();
   std::vector<PresentSample> recent;
   {
      std::scoped_lock lock(mutex);
      recent.reserve(count);
      for (size_t i = 0; i < count; i++)
      {
         const PresentSample& sample = samples[(next + MAX_SAMPLES - count + i) % MAX_SAMPLES];
         if (now - sample.seconds <= WINDOW_SECONDS)
            recent.push_back(sample);
      }
   }
   return ComputeFramePacing(recent);
}

void Reset()
{
   std::scoped_lock lock(mutex);
   count = 0;
}

FramePacing ComputeFramePacing(std::span<const PresentSample> recent)
{
   if (recent.size() < 2)
      return {};
   const double seconds = recent.back().seconds - recent.front().seconds;
   if (seconds <= 0.0)
      return {};
   // The first present opens the window: what it put on screen came before it
   uint64_t presented = 0;
   for (size_t i = 1; i < recent.size(); i++)
      presented += recent[i].presented_frames;
   const double frames = double(recent.size() - 1);
   return {
      .native_fps = float(frames / seconds),
      .output_fps = float(double(presented) / seconds),
      .frame_time_ms = float(seconds * 1000.0 / frames),
   };
}
} // namespace Performance
} // namespace Trace
} // namespace Luma
