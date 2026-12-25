#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "Shaders/ShadersModule.hpp"

namespace Luma {
namespace Shaders {
namespace Cache {

// All cache operations are safe from any thread.
// Ignore #line paths, which do not reach non-debug bytecode, so caches are portable between machines.
uint64_t GetKey(std::string_view preprocessed, std::string_view target, std::string_view entry);

// Patched bytecode (Shaders::Patching): the game shader's hash with everything its patch was made from. Separate from source keys.
uint64_t GetPatchKey(uint32_t hash, std::string_view patch);

// Persistent entries live in Luma/Shaders/Cache.
std::optional<Bytecode> ReadShader(uint64_t key);
void WriteShader(uint64_t key, std::span<const uint8_t> bytecode);

// The reflection of a game shader, as its owner serialized it
std::optional<std::string> ReadReflection(uint32_t hash);
void WriteReflection(uint32_t hash, std::string_view text);

// The patch index: which patches matched their shader and which didn't, so a later boot patches nothing it has an answer for
std::optional<std::string> ReadPatchIndex();
void WritePatchIndex(std::string_view text);
} // namespace Cache
} // namespace Shaders
} // namespace Luma
