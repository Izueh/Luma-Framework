#pragma once

#include <cstddef>
#include <string>
#include <string_view>

#include <Windows.h>

namespace Luma {
namespace Compatibility {
namespace ReShade {
namespace AddonEvents {

void Install(HMODULE reshade, bool registered_before_luma);

void OnModuleLoaded(std::wstring_view name, const void* base, size_t size);
void OnModuleUnloaded(const void* base);

// Excludes Luma and ReShade itself, even though Luma is registered as an add-on.
bool IsAddonAddress(const void* address);

std::string Describe();
} // namespace AddonEvents
} // namespace ReShade
} // namespace Compatibility
} // namespace Luma
