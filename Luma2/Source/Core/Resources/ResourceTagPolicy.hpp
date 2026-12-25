#pragma once

#include <cstdint>
#include <optional>

#include "Utils/Hash.hpp"

namespace Luma {
namespace Resources {
namespace Database {

// A managed texture can itself be the source of a copy.
constexpr uint64_t CopyKey(uint64_t name_hash)
{
   return name_hash ^ "luma_entry_copy"_h;
}

// Persistent copy selection is separate from whether this frame produced a copy.
// Native reference pointers and their lifetime remain with each backend.
struct TagPolicy
{
   bool IsCopySelected() const { return copy_tagged; }

   void OnCopy(bool available)
   {
      copy_tagged = true;
      copied = available;
   }

   void OnReference() { copied = false; }

   void OnManagedAcquired() { copy_tagged = false; }

   void ClearFrame() { copied = false; }

   uint64_t SelectedOwnKey(uint64_t own) const { return copy_tagged ? CopyKey(own) : own; }

   bool HasOwn() const { return !copy_tagged || copied; }

   std::optional<uint64_t> AvailableOwnKey(uint64_t own) const
   {
      return HasOwn() ? std::optional(SelectedOwnKey(own)) : std::nullopt;
   }

private:
   bool copy_tagged = false;
   bool copied = false;
};
} // namespace Database
} // namespace Resources
} // namespace Luma
