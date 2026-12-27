#pragma once
#include "Engine/UE/EngineVersion.hpp"
#include <string_view>

namespace Luma {
namespace Engine {
namespace UE {
namespace GameSpeedHook {

void Register();
void Update();
std::string_view GetStatus();
} // namespace GameSpeedHook
} // namespace UE
} // namespace Engine
} // namespace Luma
