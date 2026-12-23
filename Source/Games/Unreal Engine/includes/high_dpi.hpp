#pragma once

// Makes the game behave as if "bAllowHighDPIInGameMode" was enabled in its engine config ("/Script/Engine.UserInterfaceSettings", UE 4.19+).
// With it disabled the process isn't DPI aware, so Windows scales every size it reports by the display scaling (a 4k display at 200% is seen as 1080p),
// which limits the borderless and maximum resolutions.
//
// "FSlateApplication::InitHighDPI()" reads the setting once on boot, defaulting to enabled if the config doesn't have it, then makes the process DPI aware,
// all before the application and its cache of the display sizes are created. Depending on when the mod is loaded:
//  - Before that: the name of the setting is changed in the executable,
//    so the engine doesn't find it in the config, and enables everything on its own.
//  - After that: the engine has already cached the scaled display sizes, and keeps treating the DPI scale as 1.
//    The process is still made DPI aware (see "force_ignore_dpi"), and the engine is told the display changed as soon as it has a window, so it caches the sizes again.
//    The resolution the game picked on boot might have been limited already, until it applies its settings again.

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <format>
#include <string>
#include <Windows.h>
#include "engine_version.hpp"

namespace UE::HighDPI
{
   struct State
   {
      bool game_is_dpi_aware = false; // The game enabled it on its own, there's nothing to do
      uint32_t config_names_changed = 0;
      std::atomic<bool> display_change_sent = false;
   };
   inline State state;

   inline bool IsProcessPerMonitorAware()
   {
      return GetAwarenessFromDpiAwarenessContext(GetThreadDpiAwarenessContext()) == DPI_AWARENESS_PER_MONITOR_AWARE;
   }

   // Returns the number of copies of the name found. The length is kept, only the first character changes.
   inline uint32_t ChangeConfigName(HMODULE module)
   {
      using namespace EngineVersionDetail;
      const auto* base = reinterpret_cast<const uint8_t*>(module);
      if (!IsReadable(base, sizeof(IMAGE_DOS_HEADER))) return 0;
      const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
      if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew < 0 || dos->e_lfanew > 1024 * 1024) return 0;
      const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
      if (!IsReadable(nt, sizeof(*nt)) || nt->Signature != IMAGE_NT_SIGNATURE || nt->FileHeader.NumberOfSections > 96) return 0;
      const Image image{base, nt->OptionalHeader.SizeOfImage};
      const auto* sections = IMAGE_FIRST_SECTION(nt);
      if (!image.Contains(sections, sizeof(*sections) * nt->FileHeader.NumberOfSections) ||
          !IsReadable(sections, sizeof(*sections) * nt->FileHeader.NumberOfSections)) return 0;

      // The engine only looks it up as a wide string. The terminator is part of the search.
      constexpr wchar_t name[] = L"bAllowHighDPIInGameMode";
      constexpr wchar_t replaced_character = L'_';
      const auto* name_bytes = reinterpret_cast<const uint8_t*>(name);

      uint32_t count = 0;
      for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; ++i)
      {
         const auto& section = sections[i];
         if (!(section.Characteristics & IMAGE_SCN_MEM_READ) || (section.Characteristics & IMAGE_SCN_MEM_EXECUTE) || section.VirtualAddress >= image.size) continue;
         const size_t size = (std::min)(size_t(section.Misc.VirtualSize), image.size - section.VirtualAddress);
         const auto* begin = base + section.VirtualAddress;
         if (!IsReadable(begin, size)) continue;
         const auto* end = begin + size;
         for (auto* p = begin; (p = std::search(p, end, name_bytes, name_bytes + sizeof(name))) != end; p += sizeof(name))
         {
            auto* target = const_cast<uint8_t*>(p);
            DWORD protection;
            if (!VirtualProtect(target, sizeof(wchar_t), PAGE_READWRITE, &protection)) continue;
            std::memcpy(target, &replaced_character, sizeof(replaced_character));
            VirtualProtect(target, sizeof(wchar_t), protection, &protection);
            ++count;
         }
      }
      return count;
   }

   // Call it as soon as the mod is loaded, before the DPI awareness of the process is changed
   inline void OnLoad()
   {
      state.game_is_dpi_aware = IsProcessPerMonitorAware();
      if (state.game_is_dpi_aware) return;
      state.config_names_changed = ChangeConfigName(GetModuleHandleW(nullptr));
   }

   // Makes the engine cache the display sizes again, now that they aren't scaled anymore. It only does that from the messages of its own windows.
   inline void OnInitSwapchain(HWND window)
   {
      if (state.game_is_dpi_aware || !window || !IsProcessPerMonitorAware() || state.display_change_sent.exchange(true)) return;

      const HDC screen = GetDC(nullptr);
      const int bits_per_pixel = screen ? GetDeviceCaps(screen, BITSPIXEL) : 32;
      if (screen) ReleaseDC(nullptr, screen);
      PostMessageW(window, WM_DISPLAYCHANGE, bits_per_pixel, MAKELPARAM(GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)));

      Luma::Utils::Log::Write(Luma::Utils::Log::Level::Info, std::format("UE High DPI: the game wasn't DPI aware, refreshed its display sizes ({} copies of the config name changed).", state.config_names_changed).c_str());
   }
} // namespace UE::HighDPI
