#pragma once

#include <string_view>

namespace Luma {
namespace Compat {
namespace Middleware {
namespace Ngx {
void OnModuleLoaded(std::wstring_view name, void* base);
} // namespace Ngx
} // namespace Middleware
} // namespace Compat
} // namespace Luma
