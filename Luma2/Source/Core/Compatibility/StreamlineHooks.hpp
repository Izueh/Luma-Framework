#pragma once

#include <string_view>

namespace Luma {
namespace Compat {
namespace Middleware {
namespace Streamline {
void OnModuleLoaded(std::wstring_view name, void* base);
// True if the game itself loaded sl.interposer.dll (outside Luma's Scope)
bool IsGameHosted();
} // namespace Streamline
} // namespace Middleware
} // namespace Compat
} // namespace Luma
