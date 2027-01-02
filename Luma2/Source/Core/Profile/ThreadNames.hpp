#pragma once

#include <cstdint>
#include <string>

namespace Luma {
namespace Profile {
namespace ThreadNames {

// Safe under the loader lock. Development builds only; no-op elsewhere.
// Translates legacy 0x406D1388 names to Windows thread descriptions for profilers.
void Install();
// Windows description of `thread_id`, empty if unset.
std::string Get(uint32_t thread_id);
} // namespace ThreadNames
} // namespace Profile
} // namespace Luma
