#ifndef _WIN64
#include "../ArkhamAdapter.hpp"

namespace Luma::Game::Arkham {

const Overrides asylum{
   .player = {"E8 ?? ?? ?? ?? 8B D8 85 DB 0F 84 ?? ?? ?? ?? 8B 44 24 30 8B 4C 24 34"},
   .uber = {"83 7D 0C 05 74 1C 68 ?? ?? ?? ?? 68 3D 02 00 00 68 ?? ?? ?? ?? 68 ?? ?? ?? ?? E8 ?? ?? ?? ?? 83 C4 10"},
   // The shared eligibility JBE already accepts scales away from 1, including zero.
   // Both paths call the same drawing policy with the vertex factory at mesh + 4.
   .dynamic_mesh = {"E8 ?? ?? ?? ?? B8 01 00 00 00 5F 5E 5D 5B 83 C4 1C C3 5F 5E 5D 33 C0 5B 83 C4 1C C3"},
   .static_mesh = {"50 51 8B CE FF D2 8B 45 24 24 04 83 C7 01 F6 D8 1B C0 F7 D8 83 C0 01 3B F8 7C C0 5F 5E 5D 5B C2 10 00"},
   .factory_offset = 0x04,
   .static_call_length = 6,
   .static_mesh_reg = 1, // push view (eax), push mesh (ecx), mov ecx, esi, call edx
   .on_post_scene = ResolvePlayerScene,
};
} // namespace Luma::Game::Arkham
#endif
