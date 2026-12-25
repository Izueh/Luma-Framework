#ifndef _WIN64
#include "../ArkhamAdapter.hpp"
#include "ArkhamApexCape.hpp"

namespace Luma::Game::Arkham {

const Overrides origins{
   .player = {"E8 ?? ?? ?? ?? 8D 8C 24 68 01 00 00 51 8D 94 24 0C 01 00 00 52 8D 4C 24 7C"},
   .fxaa = {"8B 0D ?? ?? ?? ?? 83 F9 03 77 02 89 08 C2 08 00"},
   .scale_reject = {"72 7A F7 01 00 10 00 00 74 72 8B 44 24 18 50 E8 ?? ?? ?? ??"},
   .secondary_reject = {"72 3C 8B 09 F7 C1 00 10 00 00 74 32 C1 E9 0A 83 E1 01"},
   .dynamic_mesh = {"E8 ?? ?? ?? ?? B8 01 00 00 00 E9 ?? ?? ?? ?? CC CC CC CC CC CC CC 8B 44 24 04 56 8B F1 89 46 04 89 46 08"},
   .static_mesh = {"50 8D 4B 18 FF D2 47 F6 43 24 04 B8 00 00 00 00 0F 95 C0 40 3B F8 7C C6 5F 5E 5D 5B C2 10 00"},
   .factory_offset = 0x84,
   .static_call_length = 6,
   .on_install_extra = ApexCape::Install,
   .on_scene_draw = ApexCape::Observe,
   .on_velocity_draw = ApexCape::PaletteKey,
   .on_post_scene = ResolvePlayerScene,
};
} // namespace Luma::Game::Arkham
#endif
