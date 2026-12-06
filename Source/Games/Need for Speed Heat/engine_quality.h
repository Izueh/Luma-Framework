#pragma once

#include "frostbite_settings.h"
#include "quality_options.h"

// Luma's quality options in the engine's settings: while a tier is picked its fields hold the tier's values, and at "Game" they get
// the game's own back. Applied every frame, as the game rewrites its settings when its options change.
class EngineQuality
{
public:
   // The picked tier of each option, 0 for the game's own (from Luma.toml or the settings tab)
   std::array<int, kQualityOptionCount> tiers = {};

   // Once, at the first frame in game
   void Find(const Frostbite::SettingsLookup& lookup);

   // At every present, before the engine's next frame
   void Apply();

private:
   // A field's live state
   struct FieldState
   {
      uint8_t* address = nullptr; // Null if its container wasn't found
      float game_value = 0.f;     // The game's last own value
      float written_value = 0.f;  // Ours, while "written"
      bool written = false;
      bool warned = false; // About a value that's neither the game's nor ours
   };

   void ApplyField(const QualityOption& option, const EngineField& field, FieldState& state, int tier);
   static bool IsGameValue(const EngineField& field, float value);
   static float Read(const EngineField& field, const uint8_t* address);
   static void Write(const EngineField& field, uint8_t* address, float value);

   std::array<std::vector<FieldState>, kQualityOptionCount> states;
};

// Each field's address in its container. Fields whose container isn't there are skipped.
inline void EngineQuality::Find(const Frostbite::SettingsLookup& lookup)
{
   size_t found = 0;
   size_t total = 0;
   for (size_t option = 0; option < kQualityOptionCount; option++)
   {
      for (const EngineField& field : kQualityOptions[option].fields)
      {
         FieldState state;
         if (uint8_t* container = lookup.GetContainer(field.container))
         {
            state.address = container + field.offset;
            found++;
         }
         states[option].push_back(state);
         total++;
      }
   }
   if (found < total)
      Luma::Utils::Log::Warning("Heat: only {} of the quality options' {} engine settings were found", found, total);
   else
      Luma::Utils::Log::Info("Heat: the quality options' {} engine settings were found", total);
}

// Each option's fields at its picked tier
inline void EngineQuality::Apply()
{
   for (size_t option = 0; option < kQualityOptionCount; option++)
   {
      const QualityOption& quality_option = kQualityOptions[option];
      for (size_t field = 0; field < states[option].size(); field++)
         ApplyField(quality_option, quality_option.fields[field], states[option][field], tiers[option]);
   }
}

// The tier's value, or the game's at tier 0. A value that's neither one of the game's nor ours means the field isn't where it was
// expected, so it's left alone.
inline void EngineQuality::ApplyField(const QualityOption& option, const EngineField& field, FieldState& state, int tier)
{
   if (!state.address)
      return;
   const float current = Read(field, state.address);
   const bool holds_ours = state.written && current == state.written_value;
   if (!holds_ours)
   {
      if (!IsGameValue(field, current))
      {
         if (!state.warned)
            Luma::Utils::Log::Warning("Heat: \"{}\" leaves the engine's \"{}\" settings at 0x{:X} alone: it holds {}, which isn't one of the game's values", option.name, field.container, field.offset, current);
         state.warned = true;
         return;
      }
      state.game_value = current;
      state.written = false;
   }

   float wanted = state.game_value;
   if (tier > 0)
      wanted = field.tiers[tier - 1];
   if (current == wanted)
      return;
   Write(field, state.address, wanted);
   state.written = tier > 0;
   state.written_value = wanted;
}

// One of the values the game's presets give the field
inline bool EngineQuality::IsGameValue(const EngineField& field, float value)
{
   return std::find(field.game_values.begin(), field.game_values.end(), value) != field.game_values.end();
}

// As a float: the integers involved are small
inline float EngineQuality::Read(const EngineField& field, const uint8_t* address)
{
   switch (field.type)
   {
   case FieldType::Bool:
      return float(MemoryScan::Read<uint8_t>(address));
   case FieldType::Uint:
      return float(MemoryScan::Read<uint32_t>(address));
   case FieldType::Float:
      return MemoryScan::Read<float>(address);
   }
   return 0.f;
}

// The field's offset needn't be aligned
inline void EngineQuality::Write(const EngineField& field, uint8_t* address, float value)
{
   switch (field.type)
   {
   case FieldType::Bool:
   {
      const uint8_t stored = uint8_t(value);
      std::memcpy(address, &stored, sizeof(stored));
      return;
   }
   case FieldType::Uint:
   {
      const uint32_t stored = uint32_t(value);
      std::memcpy(address, &stored, sizeof(stored));
      return;
   }
   case FieldType::Float:
      std::memcpy(address, &value, sizeof(value));
      return;
   }
}
