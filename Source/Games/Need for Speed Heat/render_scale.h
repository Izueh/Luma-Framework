#pragma once

#include "frostbite_settings.h"
#include "upscaling_tiers.h"

// The game's Resolution Scale ("GameRenderSettings.ResolutionScale" in Frostbite's "Render" settings) as a Luma setting, as in the Need for
// Speed 2016 mod. From 1 to 2 the game renders above the screen and scales down (supersampling). Below 1 it only takes the selected SR
// type's upscaling steps, and SR upscales. The game applies it live (it reallocates its render textures). Until it's chosen in Luma, the
// game's own value stays.
class RenderScale
{
public:
   void LoadConfig();
   // Once, at the first frame in game
   void Find(const Frostbite::SettingsLookup& lookup);
   // At every present: the game's own menu can change the field, and the SR type picks the steps below 1. "upscaler" is the selected
   // SR type, or none without SR.
   void Apply(SR::Type upscaler);
   void DrawSetting(SR::Type upscaler);

private:
   static constexpr const char* kConfigName = "ResolutionScale";
   static constexpr uint16_t kOffset = 0x50; // From the engine's type info
   static constexpr float kDefault = 1.f;
   // The game's menu range, and the slider's: anything else in the field means it isn't where it was expected
   static constexpr float kMin = 0.25f;
   static constexpr float kMax = 2.f;

   static float GetEffective(float scale, SR::Type upscaler);
   static std::string Describe(float scale, SR::Type upscaler);
   static bool IsPlausible(float value);
   float Get() const;

   uint8_t* container = nullptr;
   float scale = kDefault;   // The slider's, which changes while it's dragged
   float applied = kDefault; // The chosen one, set when an edit ends
   bool chosen = false;      // Whether a scale was chosen in Luma (else the game's own stays)
};

// The saved scale, if one was chosen. It's applied once the game's setting is found.
inline void RenderScale::LoadConfig()
{
   chosen = Config::Get(NAME, kConfigName, scale);
   scale = std::clamp(scale, kMin, kMax);
   applied = scale;
}

// Without a chosen scale, the slider starts at the game's own
inline void RenderScale::Find(const Frostbite::SettingsLookup& lookup)
{
   container = lookup.GetContainer("Render");
   if (!container || !IsPlausible(Get()))
   {
      container = nullptr;
      Luma::Utils::Log::Warning("Heat: the game's Resolution Scale wasn't found, so neither supersampling nor upscaling are available");
      return;
   }
   if (!chosen)
      scale = Get();
}

// The chosen scale, unless the field holds something else than a scale
inline void RenderScale::Apply(SR::Type upscaler)
{
   if (!container || !chosen)
      return;
   const float current = Get();
   if (!IsPlausible(current))
      return;
   const float wanted = GetEffective(applied, upscaler);
   if (current != wanted)
      std::memcpy(container + kOffset, &wanted, sizeof(wanted));
}

// A slider with a reset button, saved and applied when the edit ends, not on every drag step (each change reallocates the game's render
// textures). Below 1 it snaps to the upscaler's steps.
inline void RenderScale::DrawSetting(SR::Type upscaler)
{
   const std::span<const UpscalingTier> tiers = GetUpscalingTiers(upscaler);
   float min = 1.f;
   if (!tiers.empty())
      min = tiers.front().scale;
   ImGui::BeginDisabled(!container);
   const std::string format = Describe(scale, upscaler);
   ImGui::SliderFloat("Resolution Scale", &scale, min, kMax, format.c_str(), ImGuiSliderFlags_AlwaysClamp);
   bool changed = ImGui::IsItemDeactivatedAfterEdit();
   if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
      ImGui::SetTooltip("Renders the game at this multiple of the screen resolution.\nAbove 1, it scales down (supersampling): sharper, but much heavier (2 renders 4 times the pixels).\nBelow 1, super resolution upscales, at its own steps (Quality, Balanced, Performance...).\nGreyed out while the game's own setting isn't available (it's looked up at the first frame in game).");
   // Core's reset button draws its placeholder with an empty label, which would clash with the Settings tab's ID
   ImGui::PushID(kConfigName);
   changed |= DrawResetButton<float, false>(scale, kDefault, kConfigName);
   ImGui::PopID();
   ImGui::EndDisabled();
   if (!changed)
      return;
   if (scale < 1.f)
      scale = GetEffective(scale, upscaler);
   applied = scale;
   chosen = true;
   Config::Set(NAME, kConfigName, scale);
}

// From 1 up as chosen; below 1 the upscaler's closest step, or 1 without one
inline float RenderScale::GetEffective(float value, SR::Type upscaler)
{
   if (value >= 1.f)
      return value;
   const UpscalingTier* tier = FindClosestTier(upscaler, value);
   if (!tier)
      return 1.f;
   return tier->scale;
}

// The slider's text: the multiple from 1 up, the step's name and percentage below (1 without an upscaler, as applied)
inline std::string RenderScale::Describe(float value, SR::Type upscaler)
{
   if (value >= 1.f)
      return "%.2f";
   const UpscalingTier* tier = FindClosestTier(upscaler, value);
   if (!tier)
      return "1.00";
   return std::format("{} ({}%%)", tier->name, std::lround(tier->scale * 100.f));
}

// Within the game's menu range
inline bool RenderScale::IsPlausible(float value)
{
   return value >= kMin && value <= kMax;
}

// The game's field as it is now
inline float RenderScale::Get() const
{
   return MemoryScan::Read<float>(container + kOffset);
}
