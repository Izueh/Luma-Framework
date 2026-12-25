#pragma once
#include "Engine/UE/EngineVersion.hpp"
#include <string_view>

namespace Luma::Engine::UE::CameraHook {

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
} // namespace Luma::Engine::UE::CameraHook
