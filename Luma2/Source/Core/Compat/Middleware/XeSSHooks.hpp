#pragma once

#include <string_view>

namespace Luma {
namespace Compat {
namespace Middleware {
namespace XeSS {
void OnModuleLoaded(std::wstring_view name, void* base);
} // namespace XeSS
} // namespace Middleware
} // namespace Compat
} // namespace Luma
