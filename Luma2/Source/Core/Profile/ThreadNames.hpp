#pragma once

#include <cstdint>
#include <string>

// Bridges legacy debugger thread-naming exceptions (0x406D1388, used by UE4 and older engines) to Windows SetThreadDescription,
// so Luma's hitch recorder and external profilers (WPA, Superluminal, VTune) see the game's thread names.
namespace Luma {
namespace Profile {
namespace ThreadNames {
// Safe under the loader lock. Development builds only; no-op elsewhere.
void Install();
// Windows description of `thread_id`, empty if unset.
std::string Get(uint32_t thread_id);
} // namespace ThreadNames
} // namespace Profile
} // namespace Luma
