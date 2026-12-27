#pragma once

#include "Engine/UE/Tonemap.hpp"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>

#if LUMA_USE_DXP
namespace dxp {
namespace sm5 {

class Recipe;
} // namespace sm5
} // namespace dxp
#endif

namespace Luma {
namespace Engine {
namespace UE {
namespace Patching {

#if LUMA_USE_DXP
std::shared_ptr<const dxp::sm5::Recipe> LoadRecipe(const std::filesystem::path& path);
#endif

// Generic UE synchronous creation-time shader patching runtime (tonemap/LUT patches, D3D12 SM5.1 redirect, position scale recipe).
std::optional<Shaders::Patching::PatchOutput> PatchForApi(const Tonemap::Options& options, Api api, ShaderStage stage, uint32_t hash, std::span<const uint8_t> code, std::span<const uint8_t> container);
} // namespace Patching
} // namespace UE
} // namespace Engine
} // namespace Luma
