#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "Common/Api.hpp"
#include "Common/ShaderStage.hpp"
#include "Shaders/ShaderContainer.hpp"

namespace Luma {
namespace Shaders {
namespace Signatures {

// Compilation misses cross-stage register mismatches: D3D12 refuses the PSO; D3D11 can read wrong data.
// One difference per line; empty if compatible.
std::vector<std::string> Compare(ShaderStage stage, Api api, const Container::Signature& original, const Container::Signature& replacement);
#if DEVELOPMENT
// Any thread: logs the differences (an error on D3D12, a warning on D3D11), once per replacement bytecode. Development builds only: the
// replacements a mod ships were checked while it was made, Publishing builds don't pay for it.
void Check(uint32_t hash, ShaderStage stage, Api api, const Container::Signature& original, std::span<const uint8_t> replacement, std::string_view file);
#endif
} // namespace Signatures
} // namespace Shaders
} // namespace Luma
