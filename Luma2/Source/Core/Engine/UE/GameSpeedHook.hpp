#pragma once
#include "Engine/UE/EngineVersion.hpp"
#include <string_view>

namespace Luma::Engine::UE::GameSpeedHook {

void Register();
void Update();
std::string_view GetStatus();
} // namespace Luma::Engine::UE::GameSpeedHook
