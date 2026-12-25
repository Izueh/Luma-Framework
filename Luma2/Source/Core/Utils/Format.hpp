#pragma once

#include <cstdint>
#include <string_view>

namespace Luma {
namespace Utils {
namespace Format {

// Without the prefix ("R16G16B16A16_FLOAT"); "UNKNOWN" for 0 and unknown values.
std::string_view GetName(uint32_t format);
} // namespace Format
} // namespace Utils
} // namespace Luma
