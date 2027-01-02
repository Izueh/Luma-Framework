#pragma once
#include "Engine/UE/EngineVersion.hpp"
#include <string_view>

namespace Luma {
namespace Engine {
namespace UE {
namespace CameraHook {

enum class Profile
{
   Generic,
   Abzu,
   Shadows,
   GetEven,
   Bulletstorm
};

void Register();
void Update(const Version& version, Profile profile = Profile::Generic);
std::string_view GetStatus();
} // namespace CameraHook
} // namespace UE
} // namespace Engine
} // namespace Luma
