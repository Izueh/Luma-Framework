#ifndef _WIN64
#include "../ArkhamAdapter.hpp"
#include "ArkhamApexCape.hpp"

namespace Luma::Game::Arkham {

const Overrides city{
   .player = {"E8 ?? ?? ?? ?? 8B F0 85 F6 0F 84 ?? ?? ?? ?? 8B 06 8B 40 14 25 00 08 00 00"},
   .fxaa = {"8B 0D ?? ?? ?? ?? 83 F9 03 77 02 89 08 81 3D ?? ?? ?? ?? 02 10 00 00 75 07"},
   .scale_reject = {"0F 87 ?? ?? ?? ?? 8B 77 18 85 F6 7C 12 8B 83 2C 07 00 00"},
   .dynamic_mesh = {"E8 ?? ?? ?? ?? B8 01 00 00 00 5F 5E 5B 83 C4 24 C3 5F 5E 33 C0 5B 83 C4 24 C3"},
   .static_mesh = {"50 8B CE FF D2 47 F6 43 24 04 B8 00 00 00 00 0F 95 C0 40 3B F8 7C C9 5F 5E 5D 5B C2 10 00"},
   .factory_offset = 0x84,
   .static_call_length = 5,
   .on_install_extra = ApexCape::Install,
   .on_scene_draw = ApexCape::Observe,
   .on_velocity_draw = ApexCape::PaletteKey,
   .on_post_scene = ResolvePlayerScene,
};
} // namespace Luma::Game::Arkham
#endif
