#pragma once
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace Luma::Engine::UE3 {

struct Site
{
   std::string_view pattern;
};

struct DiscoveredLayout
{
   uint32_t player{}, scale{}, construct{}, init_views{}, velocity{}, resolve{}, post{};
   uint32_t scale_function{}, receiver{}, screen_percentage{}, constructor{}, motion_blur{}, render_velocities{};
   uint32_t allocation_branch{}, gate{}, velocity_args{}, targets{}, velocity_surface{};
   uint32_t views{}, rect{}, projection{}, percentage{}, construct_arg_offset{}, post_dpg{}, renderer_reg{};
   uint32_t eligibility{}, screen_position_bias{};
   bool txaa{};
   uint32_t velocity_flags{}, velocity_enable{}, velocity_skip{};
};

// Addresses are target-process VAs even when inspecting a relocated image offline.
class UE3Discovery
{
public:
   struct Region
   {
      uint32_t address;
      std::span<const uint8_t> bytes;
      bool executable;
   };

   std::vector<Region> regions;
   static UE3Discovery MainModule();
   uint32_t Unique(Site site) const;
   bool FindScreenScale(DiscoveredLayout& out) const;
   bool FindSceneViewCtor(DiscoveredLayout& out) const;
   bool FindVelocityPipeline(DiscoveredLayout& out) const;
   bool FindInitViews(DiscoveredLayout& out) const;
   bool FindResolveToPost(DiscoveredLayout& out) const;

private:
   const uint8_t* At(uint32_t address, size_t length, bool code = false) const;
};
} // namespace Luma::Engine::UE3
