#include "Game/GameRegistry.hpp"

#include <cstdio>
#include <string>
#include <unordered_map>
#include <vector>

namespace Luma::Game::Registry {
namespace {

D3D11::Events g_game_d3d11;
D3D11::Events g_engine_d3d11;
D3D12::Events g_game_d3d12;
D3D12::Events g_engine_d3d12;
std::unordered_map<uint32_t, D3D11::DrawCallback> g_game_draw;
std::unordered_map<uint32_t, D3D11::DrawCallback> g_engine_draw;

void ResetTestRegistry()
{
   g_game_d3d11 = {};
   g_engine_d3d11 = {};
   g_game_d3d12 = {};
   g_engine_d3d12 = {};
   g_game_draw.clear();
   g_engine_draw.clear();
}
} // namespace

const D3D11::Events& GetD3D11Events()
{
   return g_game_d3d11;
}

const D3D11::Events& GetEngineD3D11Events()
{
   return g_engine_d3d11;
}

const D3D12::Events& GetD3D12Events()
{
   return g_game_d3d12;
}

const D3D12::Events& GetEngineD3D12Events()
{
   return g_engine_d3d12;
}

D3D11::DrawCallback FindDrawCallback(uint32_t hash)
{
   const auto it = g_game_draw.find(hash);
   return it != g_game_draw.end() ? it->second : nullptr;
}

D3D11::DrawCallback FindEngineDrawCallback(uint32_t hash)
{
   const auto it = g_engine_draw.find(hash);
   return it != g_engine_draw.end() ? it->second : nullptr;
}

D3D12::DrawCallback FindD3D12DrawCallback(uint32_t)
{
   return nullptr;
}

D3D12::DrawCallback FindEngineD3D12DrawCallback(uint32_t)
{
   return nullptr;
}

bool HasDrawCallbacks()
{
   return !g_game_draw.empty() || g_game_d3d11.on_draw_or_dispatch || g_game_d3d11.on_variant_draw ||
      !g_engine_draw.empty() || g_engine_d3d11.on_draw_or_dispatch || g_engine_d3d11.on_variant_draw;
}

bool HasD3D12DrawCallbacks()
{
   return g_game_d3d12.on_draw_or_dispatch || g_game_d3d12.on_variant_draw ||
      g_engine_d3d12.on_draw_or_dispatch || g_engine_d3d12.on_variant_draw;
}
} // namespace Luma::Game::Registry

namespace {

std::vector<std::string> g_log;
Luma::Game::DrawResult g_game_variant_result = Luma::Game::DrawResult::None;
Luma::Game::DrawResult g_game_hash_result = Luma::Game::DrawResult::None;
Luma::Game::DrawResult g_engine_variant_result = Luma::Game::DrawResult::None;
Luma::Game::DrawResult g_engine_hash_result = Luma::Game::DrawResult::None;
bool g_engine_bool_result = false;

void EngineVoid()
{
   g_log.push_back("engine");
}

void GameVoid()
{
   g_log.push_back("game");
}

bool EngineBool()
{
   g_log.push_back("engine_bool");
   return g_engine_bool_result;
}

bool GameBool()
{
   g_log.push_back("game_bool");
   return true;
}

Luma::Game::DrawResult GameVariant(const Luma::Game::D3D11::Call&)
{
   g_log.push_back("game_variant");
   return g_game_variant_result;
}

Luma::Game::DrawResult GameHash(const Luma::Game::D3D11::Call&)
{
   g_log.push_back("game_hash");
   return g_game_hash_result;
}

Luma::Game::DrawResult EngineVariant(const Luma::Game::D3D11::Call&)
{
   g_log.push_back("engine_variant");
   return g_engine_variant_result;
}

Luma::Game::DrawResult EngineHash(const Luma::Game::D3D11::Call&)
{
   g_log.push_back("engine_hash");
   return g_engine_hash_result;
}
} // namespace

int TestGameRegistry()
{
   using namespace Luma;
   using namespace Luma::Game;
   using namespace Luma::Game::Registry;

   // 1. Void ordering: engine first, then game
   g_log.clear();
   CallBoth(&EngineVoid, &GameVoid);
   if (g_log.size() != 2 || g_log[0] != "engine" || g_log[1] != "game")
      return 100;

   // 2. Bool short-circuit: engine returns true -> game skipped
   g_log.clear();
   g_engine_bool_result = true;
   if (!CallBoth(&EngineBool, &GameBool) || g_log.size() != 1 || g_log[0] != "engine_bool")
      return 101;

   // 3. Bool fallthrough: engine returns false -> game runs
   g_log.clear();
   g_engine_bool_result = false;
   if (!CallBoth(&EngineBool, &GameBool) || g_log.size() != 2 || g_log[0] != "engine_bool" || g_log[1] != "game_bool")
      return 102;

   // 4. DispatchDrawEvents: game variant -> game hash -> engine variant -> engine hash on None fallthrough
   ResetTestRegistry();
   constexpr uint32_t TEST_HASH = 0xDEADBEEF;
   g_game_d3d11.on_variant_draw = &GameVariant;
   g_game_draw[TEST_HASH] = &GameHash;
   g_engine_d3d11.on_variant_draw = &EngineVariant;
   g_engine_draw[TEST_HASH] = &EngineHash;

   if (!HasDrawCallbacks())
      return 103;

   D3D11::Call call{};
   call.hashes[size_t(ShaderStage::Pixel)] = TEST_HASH;
   call.variant_stages.Set(ShaderStage::Pixel);
   const Shaders::StageSet stages = call.variant_stages;

   g_log.clear();
   g_game_variant_result = DrawResult::None;
   g_game_hash_result = DrawResult::None;
   g_engine_variant_result = DrawResult::None;
   g_engine_hash_result = DrawResult::Replaced;
   if (DispatchDrawEvents<Api::D3D11>(call, stages, [&] { return stages; }) != DrawResult::Replaced)
      return 104;
   if (g_log.size() != 4 || g_log[0] != "game_variant" || g_log[1] != "game_hash" || g_log[2] != "engine_variant" || g_log[3] != "engine_hash")
      return 105;

   // 5. Game returning non-None stops engine from running
   g_log.clear();
   g_game_hash_result = DrawResult::Skip;
   if (DispatchDrawEvents<Api::D3D11>(call, stages, [&] { return stages; }) != DrawResult::Skip)
      return 106;
   if (g_log.size() != 2 || g_log[0] != "game_variant" || g_log[1] != "game_hash")
      return 107;

   // 6. Reset clears both sets
   ResetTestRegistry();
   if (HasDrawCallbacks() || HasD3D12DrawCallbacks())
      return 108;

   std::puts("GameRegistry engine layer ordering, short-circuit, draw fallthrough, and reset tests passed");
   return 0;
}
