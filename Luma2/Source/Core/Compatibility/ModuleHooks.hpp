#pragma once

#include <vector>

#include "Hooks/HookManager.hpp"
#include "System/Modules.hpp"

namespace Luma {
namespace Compatibility {

// Resolve against the observed module instance. Keep detour and trampoline types checked up to the hook boundary.
class ModuleHooks
{
public:
   explicit ModuleHooks(void* base) : module(static_cast<HMODULE>(base)) {}

   template <typename Fn>
   void Add(const char* name, Fn detour, Fn& original)
   {
      if (void* address = System::Modules::FindExport(module, name))
         hooks.push_back({Hooks::AddressTarget{address, name}, reinterpret_cast<void*>(detour), reinterpret_cast<void**>(&original)});
   }

   size_t Declare() const
   {
      if (!hooks.empty())
         Hooks::Declare(hooks);
      return hooks.size();
   }

private:
   HMODULE module;
   std::vector<Hooks::Hook> hooks;
};
} // namespace Compatibility
} // namespace Luma
