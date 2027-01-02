#pragma once

#include "Engine/UE/Tonemap.hpp"

#include <cstdint>
#include <mutex>
#include <span>
#include <string>
#include <unordered_map>

namespace Luma {
namespace Engine {
namespace UE3 {
namespace HDR {

struct State
{
   std::mutex mutex;
   std::unordered_map<uint32_t, uint64_t> shaders;
};

void Track(State& state, const UE::CombineLUT::Options& options, uint32_t hash, std::span<const uint8_t> code);
Game::DrawResult DrawPass(State& state, const Game::D3D11::Call& call);
std::string GetStatus();
} // namespace HDR
} // namespace UE3
} // namespace Engine
} // namespace Luma
