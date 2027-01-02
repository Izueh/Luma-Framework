#pragma once

#include <filesystem>

namespace Luma {
namespace Log {

// Truncates the file, then flushes buffered startup messages into it. Safe under the loader lock.
void Open(const std::filesystem::path& path);
void Close();
} // namespace Log
} // namespace Luma
