#pragma once

#include <string_view>

namespace Luma {
namespace Compat {
namespace Middleware {
namespace Ffx {
void OnModuleLoaded(std::wstring_view name, void* base);
} // namespace Ffx
} // namespace Middleware
} // namespace Compat
} // namespace Luma
