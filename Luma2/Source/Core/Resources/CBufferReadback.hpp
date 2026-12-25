#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstring>
#include <optional>
#include <span>
#include <type_traits>
#include <vector>

namespace Luma {
namespace Resources {
namespace CBufferReadback {
namespace Detail {

template <typename T, typename Reader>
std::optional<T> ReadValue(Reader reader)
{
   static_assert(std::is_trivially_copyable_v<T>);
   std::array<std::byte, sizeof(T)> bytes;
   if (!reader(std::span<std::byte>(bytes)))
      return std::nullopt;
   return std::bit_cast<T>(bytes);
}

// The owning cache locks this together with the mapping. Store only written ranges (upload heaps can be large).
// Adjacent writes can satisfy a single read, but a hole never reads as zero.
class ShadowBuffer
{
   struct Range
   {
      size_t begin;
      std::vector<std::byte> bytes;

      size_t End() const { return begin + bytes.size(); }
   };

   std::vector<Range> ranges;

public:
   // The caller checks the range against the resource size before writing.
   void Write(size_t offset, std::span<const std::byte> data)
   {
      if (data.empty())
         return;
      size_t end = offset + data.size();
      auto first = std::find_if(ranges.begin(), ranges.end(), [offset](const Range& r) { return r.End() >= offset; });
      if (first == ranges.end() || first->begin > end)
      {
         ranges.insert(first, Range{offset, {data.begin(), data.end()}});
         return;
      }
      if (offset < first->begin)
      {
         first->bytes.insert(first->bytes.begin(), first->begin - offset, std::byte{});
         first->begin = offset;
      }
      auto last = first + 1;
      while (last != ranges.end() && last->begin <= end)
      {
         if (last->End() > end)
         {
            first->bytes.resize(last->End() - first->begin);
            std::memcpy(first->bytes.data() + (last->begin - first->begin), last->bytes.data(), last->bytes.size());
         }
         ++last;
      }
      if (first->End() < end)
         first->bytes.resize(end - first->begin);
      std::memcpy(first->bytes.data() + (offset - first->begin), data.data(), data.size());
      ranges.erase(first + 1, last);
   }

   bool ReadBytes(size_t offset, std::span<std::byte> out) const
   {
      for (const Range& range : ranges)
      {
         if (offset < range.begin)
            break;
         if (offset < range.End() && out.size() <= range.End() - offset)
         {
            std::memcpy(out.data(), range.bytes.data() + (offset - range.begin), out.size());
            return true;
         }
      }
      return false;
   }
};
} // namespace Detail
} // namespace CBufferReadback
} // namespace Resources
} // namespace Luma
