#pragma once

#include <cstdint>
#include <filesystem>

#include "Resources/Resources.hpp"

namespace Luma {
namespace Resources {
namespace Textures {

// Init only (Game::SetOptions)
void SetOptions(const Options& options);
const Options& GetOptions();

// After Init and roots: registers .dds by filename without extension (fast_noise.dds -> fast_noise). Requires Options::load.
void Register();
// Empty if no root contains this texture entry.
std::filesystem::path Find(uint32_t entry);
} // namespace Textures
} // namespace Resources
} // namespace Luma
