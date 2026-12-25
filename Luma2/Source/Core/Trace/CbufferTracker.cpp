#include "Trace/CbufferTracker.hpp"

#if DEVELOPMENT
#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>

namespace Luma {
namespace Trace {
namespace Track {
namespace {

std::atomic<bool> active = false;
std::atomic<uint32_t> calls = 0;
std::atomic<uint64_t> generation = 1;
// Never held with another lock
std::mutex mutex;
std::optional<Target> target;
std::optional<Reading> last;
uint64_t frame = 0;
} // namespace

void SetTarget(std::optional<Target> value)
{
   std::scoped_lock lock(mutex);
   if (target == value)
      return;
   target = value;
   last.reset();
   frame = 0;
   calls = 0;
   generation.fetch_add(1, std::memory_order_release);
   active = target.has_value();
}

std::optional<Target> GetTarget()
{
   std::scoped_lock lock(mutex);
   return target;
}

bool IsActive()
{
   return active.load(std::memory_order_relaxed);
}

uint32_t CountCall()
{
   return calls.fetch_add(1, std::memory_order_relaxed);
}

uint32_t AdvanceCalls(uint32_t count)
{
   return calls.fetch_add(count, std::memory_order_relaxed);
}

uint64_t GetGeneration()
{
   return generation.load(std::memory_order_acquire);
}

void SetReading(std::optional<Reading> reading, const Target* recorded_target)
{
   std::scoped_lock lock(mutex);
   if (!target || (recorded_target && *recorded_target != *target))
      return;
   const uint32_t counted = calls.exchange(0, std::memory_order_relaxed);
   frame++;
   if (!reading)
   {
      if (last)
      {
         last->calls = counted;
         last->stale = true;
      }
      return;
   }
   reading->frame = frame;
   reading->calls = counted;
   reading->changed.assign((reading->contents.size() + 3) / 4, 0);
   // A word that differs from the last reading changed this frame, the others keep when they last did
   if (last && last->contents.size() == reading->contents.size())
   {
      for (size_t word = 0; word < reading->changed.size(); word++)
      {
         const size_t offset = word * 4;
         const size_t size = std::min<size_t>(4, reading->contents.size() - offset);
         reading->changed[word] = std::memcmp(reading->contents.data() + offset, last->contents.data() + offset, size) != 0 ? frame : last->changed[word];
      }
   }
   last = std::move(reading);
}

std::optional<Reading> GetReading()
{
   std::scoped_lock lock(mutex);
   return last;
}

uint64_t GetFrame()
{
   std::scoped_lock lock(mutex);
   return frame;
}

std::optional<MatchedCall> MatchPass(std::span<const Shaders::Database::Shader* const> shaders, Shaders::StageSet stages, uint64_t pipeline_hash)
{
   const std::optional<Target> current = GetTarget();
   if (!current || !stages.Has(current->stage) || size_t(current->stage) >= shaders.size())
      return std::nullopt;
   const Shaders::Database::Shader* shader = shaders[size_t(current->stage)];
   if (!shader)
      return std::nullopt;
   if (current->pipeline_hash != 0 && pipeline_hash != 0)
   {
      if (pipeline_hash != current->pipeline_hash)
         return std::nullopt;
   }
   else if (shader->hash != current->hash)
   {
      return std::nullopt;
   }
   return MatchedCall{*current, shader};
}

std::optional<MatchedCall> MatchCall(std::span<const Shaders::Database::Shader* const> shaders, Shaders::StageSet stages, uint64_t pipeline_hash)
{
   const std::optional<MatchedCall> matched = MatchPass(shaders, stages, pipeline_hash);
   if (!matched || CountCall() != matched->target.instance)
      return std::nullopt;
   return matched;
}
} // namespace Track
} // namespace Trace
} // namespace Luma
#endif
