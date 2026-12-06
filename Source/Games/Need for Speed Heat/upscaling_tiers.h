#pragma once

#include <span>

// SR's upscaling steps, each type with its vendor's names and render scales (render resolution over output resolution, per axis).
// Below 1, the Resolution Scale only takes these.
struct UpscalingTier
{
   const char* name;
   float scale;
};

// NVIDIA's DLSS modes
constexpr UpscalingTier kDlssTiers[] = {{"Ultra Performance", 1.f / 3.f}, {"Performance", 0.5f}, {"Balanced", 0.58f}, {"Quality", 1.f / 1.5f}};
// AMD's FSR 3 and FSR 4 modes
constexpr UpscalingTier kFsrTiers[] = {{"Ultra Performance", 1.f / 3.f}, {"Performance", 0.5f}, {"Balanced", 1.f / 1.7f}, {"Quality", 1.f / 1.5f}};
// Intel's XeSS 1.3 and later modes
constexpr UpscalingTier kXessTiers[] = {{"Ultra Performance", 1.f / 3.f}, {"Performance", 1.f / 2.3f}, {"Balanced", 0.5f}, {"Quality", 1.f / 1.7f}, {"Ultra Quality", 1.f / 1.5f}, {"Ultra Quality Plus", 1.f / 1.3f}};

// An SR type's steps, lowest first (none without an upscaler)
inline std::span<const UpscalingTier> GetUpscalingTiers(SR::Type type)
{
   switch (type)
   {
   case SR::Type::DLSS:
      return kDlssTiers;
   case SR::Type::FSR:
   case SR::Type::FSR_4:
      return kFsrTiers;
   case SR::Type::XeSS:
      return kXessTiers;
   default:
      return {};
   }
}

// The step closest to a scale below 1, null if the type has none
inline const UpscalingTier* FindClosestTier(SR::Type type, float scale)
{
   const UpscalingTier* closest = nullptr;
   for (const UpscalingTier& tier : GetUpscalingTiers(type))
   {
      if (!closest || std::abs(tier.scale - scale) < std::abs(closest->scale - scale))
         closest = &tier;
   }
   return closest;
}
