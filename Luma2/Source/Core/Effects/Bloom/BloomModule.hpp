#pragma once

#include "Effects/Bloom/Bloom.hpp"
#include "Resources/Resources.hpp"
#include <array>

namespace Luma::Effects::Bloom {

void SetEnabled(bool enabled);
bool IsEnabled();
void RegisterResources();
void RegisterShaders();

inline constexpr DXGI_FORMAT FORMAT = DXGI_FORMAT_R16G16B16A16_FLOAT;
inline constexpr unsigned SOURCE = MAX_MIPS * 3;
inline constexpr unsigned TARGET = SOURCE + 1;

struct Pass
{
   uint64_t shader;
   unsigned first, second, output;
   Math::uint2 size;
   Resources::Database::CustomData custom;
};

struct Pyramid
{
   std::array<Pass, MAX_MIPS * 3> passes;
   unsigned count = 0;
   unsigned result = SOURCE;
};

uint64_t Entry(unsigned index);
Pyramid Plan(const Params& params, Math::uint2 source, Math::uint2 target);
} // namespace Luma::Effects::Bloom
