#include "Resources/ResourceAllocator.hpp"

#include <algorithm>

namespace Luma {
namespace Resources {
namespace Allocator {
namespace Internal {

Counters counters;
} // namespace Internal

Stats GetStats()
{
   const Internal::Counters& counters = Internal::counters;
   return {
      .textures = uint32_t(std::max<int64_t>(counters.textures.load(std::memory_order_relaxed), 0)),
      .bytes = uint64_t(std::max<int64_t>(counters.bytes.load(std::memory_order_relaxed), 0)),
      .transient_textures = uint32_t(std::max<int64_t>(counters.transient_textures.load(std::memory_order_relaxed), 0)),
      .transient_bytes = uint64_t(std::max<int64_t>(counters.transient_bytes.load(std::memory_order_relaxed), 0)),
      .created = counters.created.load(std::memory_order_relaxed),
      .transient_hits = counters.transient_hits.load(std::memory_order_relaxed),
      .transient_misses = counters.transient_misses.load(std::memory_order_relaxed),
   };
}
} // namespace Allocator
} // namespace Resources
} // namespace Luma
