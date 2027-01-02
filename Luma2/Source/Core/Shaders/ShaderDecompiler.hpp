#pragma once

#if DEVELOPMENT
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

#include "Shaders/ShadersModule.hpp"

namespace Luma {
namespace Shaders {
namespace Decompiler {

enum class State : uint8_t
{
   Idle,
   Running,
   Ready,
   Failed,
};

struct Result
{
   State state = State::Idle;
   bool cached = false;
   std::string tool; // "cmd_Decompiler.exe" or "decomp.exe"
   std::string hlsl;
   std::string error;
};

// Returns current cached/in-progress result for (hash, tag) where tag is e.g. "original" or "patched"
Result GetResult(uint32_t hash, std::string_view tag);
// Queues only if uncached and idle; persists results in Luma/Shaders/Cache/Decomp.
void Request(uint32_t hash, std::string_view tag, Bytecode bytecode);
// The source file as Luma resolves it, with the game's root taking precedence over Global's.
std::filesystem::path FindSourceFile(std::string_view file);
// Reads an HLSL file from the shader roots (optionally preprocessed with #includes inlined).
std::optional<std::string> ReadReplacementSource(std::string_view file, bool inline_includes);
} // namespace Decompiler
} // namespace Shaders
} // namespace Luma
#endif
