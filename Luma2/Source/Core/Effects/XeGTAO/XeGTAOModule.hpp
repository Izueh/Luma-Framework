#pragma once
#include "Effects/XeGTAO/XeGTAO.hpp"

namespace Luma::Effects::XeGTAO {

void SetEnabled(bool value);
bool IsEnabled();
void RegisterResources();
void RegisterShaders();
std::array<uint16_t, 4096> HilbertLut();

struct Constants
{
   std::array<float, 2> pixel_size, mul, add;
   float clip_near, clip_far;
   float radius, scale, falloff, power;
   float beta, distribution, compensation;
   uint32_t noise_index, linear_depth, reversed;
   float quality, padding;
};

static_assert(sizeof(Constants) == 80);
Constants Parameters(const Params& p);
bool Valid(const Params& p);

enum Pass : unsigned
{
   Prefilter,
   Main,
   Denoise,
   Final,
   Count
};

std::array<uint64_t, Count> ShadersFor(const Params& p, bool normals);
} // namespace Luma::Effects::XeGTAO
