#pragma once

#include "memory_scan.h"

// Frostbite's settings containers (the ones the "-Container.Field" launch options set), found in memory: the game's exe is packed, so its
// code only exists once it runs. As in the Need for Speed 2016 mod.
namespace Frostbite
{
   // The engine's settings lookup, "container = lookup(manager, name)". It compares names by their text, so once found it can be asked
   // for any container, not only the one it was found by.
   class SettingsLookup
   {
   public:
      // From the code that looks up the container "known_name": all the call sites found have to agree on the manager and the
      // function, and there have to be at least two (Need for Speed 2016's exe has five for "WorldRender")
      bool Find(const char* known_name);
      // The live container "name", or null
      uint8_t* GetContainer(const char* name) const;

   private:
      static bool DecodeCall(const uint8_t* lea, SettingsLookup& call);
      static uint8_t* CallGuarded(const uint8_t* function, void* manager, const char* name);

      const uint8_t* manager = nullptr; // Where the settings manager pointer is stored
      const uint8_t* function = nullptr;
   };

   // A call site is a "lea rdx" of a copy of the name, next to the manager's load and the call. Any disagreement means it's not the lookup.
   inline bool SettingsLookup::Find(const char* known_name)
   {
      // Every copy of it in the exe
      const std::vector<const char*> names = MemoryScan::FindStrings(known_name);
      if (names.empty())
         return false;

      const std::vector<System::BytePattern> lea_rdx = {0x48, 0x8D, 0x15, System::ANY, System::ANY, System::ANY, System::ANY}; // lea rdx, [rip+x]
      SettingsLookup agreed;
      size_t call_sites = 0;
      for (const uint8_t* lea : MemoryScan::FindPattern(lea_rdx, MemoryScan::RegionKind::Executable))
      {
         const auto* target = reinterpret_cast<const char*>(MemoryScan::GetRipTarget(lea, 3, 7));
         SettingsLookup call;
         // The cheap name check first: there are many leas, and decoding queries the memory's protection
         if (!Contains(names, target) || !DecodeCall(lea, call))
            continue;
         if (call_sites > 0 && (call.manager != agreed.manager || call.function != agreed.function))
            return false;
         agreed = call;
         call_sites++;
      }
      if (call_sites < 2)
         return false;
      *this = agreed;
      return true;
   }

   // The manager is read at each call: the engine creates it at startup, so it's null until then
   inline uint8_t* SettingsLookup::GetContainer(const char* name) const
   {
      if (!MemoryScan::IsReadable(manager, sizeof(void*)))
         return nullptr;
      void* const manager_instance = MemoryScan::Read<void*>(manager);
      if (!manager_instance)
         return nullptr;
      return CallGuarded(function, manager_instance, name);
   }

   // The code reading a container does "mov rcx, [rip+manager]; lea rdx, [rip+name]; call lookup; test rax, rax", with the first two in
   // either order. This decodes it around the lea.
   inline bool SettingsLookup::DecodeCall(const uint8_t* lea, SettingsLookup& call)
   {
      auto is_mov_rcx = [](const uint8_t* p) // mov rcx, [rip+x]
      { return p[0] == 0x48 && p[1] == 0x8B && p[2] == 0x0D; };
      auto is_call_test = [](const uint8_t* p) // call x; test rax, rax
      { return p[0] == 0xE8 && p[5] == 0x48 && p[6] == 0x85 && p[7] == 0xC0; };

      // Room for the mov (7 bytes) on either side of the lea (7), then the call (5) and the test (3)
      if (!MemoryScan::IsReadable(lea - 7, 7 + 7 + 7 + 5 + 3))
         return false;
      const bool mov_first = is_mov_rcx(lea - 7) && is_call_test(lea + 7);
      const bool lea_first = is_mov_rcx(lea + 7) && is_call_test(lea + 14);
      if (!mov_first && !lea_first)
         return false;
      const uint8_t* mov = lea + 7;
      const uint8_t* call_instruction = lea + 14;
      if (mov_first)
      {
         mov = lea - 7;
         call_instruction = lea + 7;
      }
      call.manager = MemoryScan::GetRipTarget(mov, 3, 7);
      call.function = MemoryScan::GetRipTarget(call_instruction, 1, 5);
      return true;
   }

   // Under structured exception handling, in case the function isn't the lookup after all (so no C++ objects in here)
   inline uint8_t* SettingsLookup::CallGuarded(const uint8_t* function, void* manager, const char* name)
   {
      using Lookup = uint8_t* (*)(void* manager, const char* name);
      __try
      {
         return reinterpret_cast<Lookup>(const_cast<uint8_t*>(function))(manager, name);
      }
      __except (EXCEPTION_EXECUTE_HANDLER)
      {
         return nullptr;
      }
   }
} // namespace Frostbite
