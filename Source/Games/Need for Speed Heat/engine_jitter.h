#pragma once

#include "frostbite_settings.h"

// The engine's TAA jitter length, "TemporalAAJitterCount" in Frostbite's "WorldRender" settings (the game's own is 1024 points), set to
// SR's phase count while SR is selected
class EngineJitter
{
public:
   // Once, at the first frame in game
   void Find(const Frostbite::SettingsLookup& lookup);

   // At every present, before the engine's next frame reads it. 0 phases for the game's own count.
   void Apply(uint32_t sr_phases);

   // For the Info tab
   std::string Describe() const;

private:
   static constexpr uint32_t kGameCount = 1024;
   static constexpr uint16_t kMaxSettingsOffset = 0x4000;

   static int FindCountOffset(const uint8_t* settings);
   uint32_t GetCount() const;
   void SetCount(uint32_t count);

   uint8_t* container = nullptr;
   int count_offset = -1;
   uint32_t last_written = kGameCount;
};

// The field is found as a uint16 offset near a pointer to its name, where the live settings hold the game's count
inline void EngineJitter::Find(const Frostbite::SettingsLookup& lookup)
{
   uint8_t* const settings = lookup.GetContainer("WorldRender");
   if (!settings)
   {
      Luma::Utils::Log::Warning("Heat: the engine's \"WorldRender\" settings weren't found, so SR gets the game's own jitter");
      return;
   }
   count_offset = FindCountOffset(settings);
   if (count_offset < 0)
      return;
   container = settings;
   Luma::Utils::Log::Info("Heat: the engine's jitter count is at offset 0x{:X} of its settings", count_offset);
}

// The one offset that holds the game's count, -1 (logged) if there's none or more than one
inline int EngineJitter::FindCountOffset(const uint8_t* settings)
{
   constexpr size_t kFirstByte = sizeof(void*);
   constexpr size_t kLastByte = 0x20;
   std::vector<int> offsets;
   for (const char* name : MemoryScan::FindStrings("TemporalAAJitterCount"))
   {
      for (const uint8_t* record : MemoryScan::FindPointersTo(name))
      {
         if (!MemoryScan::IsReadable(record, kLastByte + sizeof(uint16_t)))
            continue;
         for (size_t byte = kFirstByte; byte <= kLastByte; byte += sizeof(uint16_t))
         {
            const uint16_t offset = MemoryScan::Read<uint16_t>(record + byte);
            const bool holds_game_count = offset < kMaxSettingsOffset && MemoryScan::IsReadable(settings + offset, sizeof(uint32_t)) && MemoryScan::Read<uint32_t>(settings + offset) == kGameCount;
            if (holds_game_count && !Contains(offsets, int(offset)))
               offsets.push_back(int(offset));
         }
      }
   }
   if (offsets.size() == 1)
      return offsets[0];
   Luma::Utils::Log::Warning("Heat: the engine's jitter count wasn't found ({} candidate offsets), so SR gets the game's own jitter", offsets.size());
   return -1;
}

inline void EngineJitter::Apply(uint32_t sr_phases)
{
   if (!container)
      return;
   if (sr_phases > 0)
      SetCount(sr_phases);
   else
      SetCount(kGameCount);
}

// E.g. "8 points (the game's own: 1024)"
inline std::string EngineJitter::Describe() const
{
   if (!container)
      return std::format("the game's own ({} points)", kGameCount);
   return std::format("{} points (the game's own: {})", GetCount(), kGameCount);
}

// The field's offset needn't be aligned
inline uint32_t EngineJitter::GetCount() const
{
   return MemoryScan::Read<uint32_t>(container + count_offset);
}

// Writes only a change, and only over the game's count or our last one: any other value means the settings aren't where they were
inline void EngineJitter::SetCount(uint32_t count)
{
   const uint32_t current = GetCount();
   if (current == count)
      return;
   if (current != kGameCount && current != last_written)
   {
      Luma::Utils::Log::Warning("Heat: the engine's jitter count changed to {} outside the mod, so it's left alone from now on", current);
      container = nullptr;
      return;
   }
   std::memcpy(container + count_offset, &count, sizeof(count));
   last_written = count;
}
