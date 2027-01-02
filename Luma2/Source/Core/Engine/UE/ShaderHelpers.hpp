#pragma once

#include "Game/Game.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Luma {
namespace Engine {
namespace UE {

using ShaderDefines = std::vector<std::pair<std::string, std::string>>;

uint64_t RegisterShader(uint32_t key, std::string_view file, std::string_view entry, bool compute, ShaderDefines defines, std::string_view game_define);
bool BindShader(const Game::D3D11::Call& call, uint64_t hash, ShaderStage stage);
Game::DrawResult ReplacePixelShader(const Game::D3D11::Call& call, uint64_t hash);
} // namespace UE
} // namespace Engine
} // namespace Luma
