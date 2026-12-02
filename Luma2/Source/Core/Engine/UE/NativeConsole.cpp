#include "Engine/UE/NativeConsole.hpp"

#include <Windows.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <mutex>
#include <span>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "Engine/UE/EngineVersion.hpp"
#include "Log/Log.hpp"
#include "Settings/SettingKeys.hpp"
#include "Settings/SettingsRegistry.hpp"
#include "System/MemoryScan.hpp"

// Native UE ViewportConsole unlocking approach (constructing UEngine::ConsoleClass with UGameViewportClient as Outer
// via StaticConstructObject_Internal and assigning UGameViewportClient::ViewportConsole) and fallback AOB signatures
// are adapted from RE-UE4SS (https://github.com/UE4SS-RE/RE-UE4SS, MIT License).
namespace Luma {
namespace Engine {
namespace UE {
namespace {
#if DEVELOPMENT || TEST
constexpr bool DEFAULT_NATIVE_CONSOLE_ENABLED = true;
#else
constexpr bool DEFAULT_NATIVE_CONSOLE_ENABLED = false;
#endif

constexpr std::array SETTINGS = {
   Settings::Setting{
      .key = Settings::Core::UE_CONSOLE.key,
      .label = "Enable Console",
      .tooltip = "Unlocks Unreal Engine's native in-game developer console (press ` / ~ to open). Enabled by default in Test and Development builds.",
      .category = "Unreal Engine",
      .visibility = Settings::Visibility::Release,
      .default_value = DEFAULT_NATIVE_CONSOLE_ENABLED,
   },
};

struct Section
{
   const uint8_t* begin = nullptr;
   size_t size = 0;
   bool executable = false;
};

struct ImageLayout
{
   const uint8_t* base = nullptr;
   size_t size = 0;
   std::vector<Section> code_sections;
   std::vector<Section> data_sections;
};

// UE 4.16-4.25 StaticConstructObject_Internal calling convention
using StaticConstructObjectPre426Fn = void*(__fastcall*)(void* cls,
   void* outer,
   uint64_t name,
   uint32_t set_flags,
   uint32_t internal_flags,
   void* template_obj,
   bool copy_transients,
   void* instance_graph,
   bool assume_archetype);

// UE 4.26+ / UE5 StaticConstructObject_Internal parameter block (adapted from UE4SS / UE UObjectGlobals.h)
struct FStaticConstructObjectParameters
{
   const void* cls = nullptr;
   void* outer = nullptr;
   uint64_t name = 0;
   uint32_t set_flags = 0;
   uint32_t internal_flags = 0;
   bool copy_transients = false;
   bool assume_archetype = false;
   void* template_obj = nullptr;
   void* instance_graph = nullptr;
   void* external_package = nullptr;
};

using StaticConstructObject426PlusFn = void*(__fastcall*)(const FStaticConstructObjectParameters& params);

// Lock order: never held with another lock
std::mutex mutex;
NativeConsoleConfig active_config;
bool scanned = false;
ImageLayout image;
void** gengine_slot = nullptr;
void* static_construct_object = nullptr;
uint32_t resolved_game_viewport_offset = 0;
uint32_t resolved_console_class_offset = 0;
uint32_t resolved_viewport_console_offset = 0;
void* created_console = nullptr;

bool ParseImage(HMODULE module, ImageLayout& out)
{
   if (!module)
      return false;
   const auto* base = reinterpret_cast<const uint8_t*>(module);
   const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
   if (dos->e_magic != IMAGE_DOS_SIGNATURE)
      return false;
   const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
   if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC)
      return false;

   out.base = base;
   out.size = nt->OptionalHeader.SizeOfImage;
   out.code_sections.clear();
   out.data_sections.clear();

   const IMAGE_SECTION_HEADER* sections = IMAGE_FIRST_SECTION(nt);
   for (WORD i = 0; i < nt->FileHeader.NumberOfSections; i++)
   {
      const IMAGE_SECTION_HEADER& header = sections[i];
      const size_t section_size = header.Misc.VirtualSize ? header.Misc.VirtualSize : header.SizeOfRawData;
      if (section_size == 0 || size_t(header.VirtualAddress) + section_size > out.size)
         continue;
      const Section section = {
         .begin = base + header.VirtualAddress,
         .size = section_size,
         .executable = (header.Characteristics & IMAGE_SCN_MEM_EXECUTE) != 0,
      };
      if (section.executable)
         out.code_sections.push_back(section);
      else if ((header.Characteristics & IMAGE_SCN_MEM_READ) != 0)
         out.data_sections.push_back(section);
   }
   return !out.code_sections.empty() && !out.data_sections.empty();
}

bool IsInsideImage(const ImageLayout& layout, uintptr_t address)
{
   const uintptr_t base = reinterpret_cast<uintptr_t>(layout.base);
   return address >= base && address + sizeof(void*) <= base + layout.size;
}

bool IsInsideDataSection(const ImageLayout& layout, uintptr_t address)
{
   for (const Section& section : layout.data_sections)
   {
      const uintptr_t start = reinterpret_cast<uintptr_t>(section.begin);
      if (address >= start && address + sizeof(void*) <= start + section.size)
         return true;
   }
   return false;
}

bool SafeReadPtr(const void* address, void*& out)
{
   if (!address || reinterpret_cast<uintptr_t>(address) < 0x10000)
      return false;
   SIZE_T read = 0;
   return ReadProcessMemory(GetCurrentProcess(), address, &out, sizeof(out), &read) && read == sizeof(out);
}

bool LooksLikeUObject(const ImageLayout& layout, void* obj)
{
   if (!obj || reinterpret_cast<uintptr_t>(obj) < 0x10000 || (reinterpret_cast<uintptr_t>(obj) & 0x7) != 0)
      return false;
   void* vtable = nullptr;
   void* class_private = nullptr;
   if (!SafeReadPtr(obj, vtable) || !IsInsideDataSection(layout, reinterpret_cast<uintptr_t>(vtable)))
      return false;
   if (!SafeReadPtr(static_cast<const uint8_t*>(obj) + 0x10, class_private) || !class_private)
      return false;
   void* class_vtable = nullptr;
   return SafeReadPtr(class_private, class_vtable) && IsInsideDataSection(layout, reinterpret_cast<uintptr_t>(class_vtable));
}

std::vector<uintptr_t> FindWideStrings(const ImageLayout& layout, std::wstring_view text)
{
   std::vector<uintptr_t> results;
   if (text.empty())
      return results;
   const size_t byte_len = (text.size() + 1) * sizeof(wchar_t);
   const auto* needle = reinterpret_cast<const uint8_t*>(text.data());

   for (const Section& section : layout.data_sections)
   {
      if (section.size < byte_len)
         continue;
      const uint8_t* ptr = section.begin;
      const uint8_t* const end = section.begin + section.size - byte_len;
      while (ptr <= end)
      {
         const void* match = std::memchr(ptr, needle[0], size_t(end - ptr) + 1);
         if (!match)
            break;
         const auto* candidate = static_cast<const uint8_t*>(match);
         if (std::memcmp(candidate, needle, text.size() * sizeof(wchar_t)) == 0 &&
            candidate[text.size() * sizeof(wchar_t)] == 0 &&
            candidate[text.size() * sizeof(wchar_t) + 1] == 0)
         {
            const bool starts_clean = candidate < section.begin + 2 || (candidate[-2] == 0 && candidate[-1] == 0);
            if (starts_clean)
               results.push_back(reinterpret_cast<uintptr_t>(candidate));
         }
         ptr = candidate + 1;
      }
   }
   return results;
}

std::vector<uintptr_t> FindAsciiStrings(const ImageLayout& layout, std::string_view text)
{
   std::vector<uintptr_t> results;
   if (text.empty())
      return results;
   const size_t byte_len = text.size() + 1;
   for (const Section& section : layout.data_sections)
   {
      if (section.size < byte_len)
         continue;
      const uint8_t* ptr = section.begin;
      const uint8_t* const end = section.begin + section.size - byte_len;
      while (ptr <= end)
      {
         const void* match = std::memchr(ptr, text[0], size_t(end - ptr) + 1);
         if (!match)
            break;
         const auto* candidate = static_cast<const uint8_t*>(match);
         if (std::memcmp(candidate, text.data(), text.size()) == 0 && candidate[text.size()] == 0)
         {
            const bool starts_clean = candidate == section.begin || candidate[-1] == 0;
            if (starts_clean)
               results.push_back(reinterpret_cast<uintptr_t>(candidate));
         }
         ptr = candidate + 1;
      }
   }
   return results;
}

std::vector<const uint8_t*> FindRipLeaRefs(const ImageLayout& layout, uintptr_t target)
{
   std::vector<const uint8_t*> refs;
   for (const Section& section : layout.code_sections)
   {
      if (section.size < 7)
         continue;
      const uint8_t* const begin = section.begin;
      const size_t limit = section.size - 7;
      for (size_t i = 0; i <= limit; i++)
      {
         if ((begin[i] == 0x48 || begin[i] == 0x4C) && begin[i + 1] == 0x8D && (begin[i + 2] & 0xC7) == 0x05)
         {
            int32_t disp = 0;
            std::memcpy(&disp, begin + i + 3, sizeof(disp));
            const uintptr_t resolved = reinterpret_cast<uintptr_t>(begin + i + 7) + intptr_t(disp);
            if (resolved == target)
               refs.push_back(begin + i);
         }
      }
   }
   return refs;
}

void* LookupFunctionStart(const uint8_t* instruction)
{
   DWORD64 image_base = 0;
   if (const PRUNTIME_FUNCTION entry = RtlLookupFunctionEntry(reinterpret_cast<DWORD64>(instruction), &image_base, nullptr))
      return reinterpret_cast<void*>(image_base + entry->BeginAddress);
   return nullptr;
}

// Finds StaticConstructObject_Internal via Fatal/Ensure wide-string xrefs inside UObjectGlobals.cpp,
// falling back to RE-UE4SS prologue AOB signatures if strings were stripped.
void* FindStaticConstructObject(const ImageLayout& layout)
{
   constexpr std::array ANCHOR_STRINGS = {
      std::wstring_view(L"Cannot construct object of type %s because it is abstract"),
      std::wstring_view(L"NewObject with empty name can't be used to create default subobjects"),
      std::wstring_view(L"Class which was supplied to StaticConstructObject is invalid"),
      std::wstring_view(L"StaticConstructObject_Internal"),
   };
   for (std::wstring_view anchor : ANCHOR_STRINGS)
   {
      for (uintptr_t str_addr : FindWideStrings(layout, anchor))
      {
         for (const uint8_t* ref : FindRipLeaRefs(layout, str_addr))
         {
            if (void* fn = LookupFunctionStart(ref))
               return fn;
         }
      }
   }

   // Fallback AOB patterns adapted from RE-UE4SS StaticConstructObject_Internal signatures
   using System::Memory::ANY;
   using System::Memory::BytePattern;
   constexpr std::array<BytePattern, 24> PATTERN_UE4 = {
      0x48,
      0x89,
      0x5C,
      0x24,
      0x10,
      0x48,
      0x89,
      0x74,
      0x24,
      0x18,
      0x48,
      0x89,
      0x7C,
      0x24,
      0x20,
      0x55,
      0x41,
      0x54,
      0x41,
      0x55,
      0x41,
      0x56,
      0x41,
      0x57,
   };
   constexpr std::array<BytePattern, 22> PATTERN_UE5 = {
      0x4C,
      0x8B,
      0xDC,
      0x55,
      0x53,
      0x41,
      0x56,
      0x49,
      0x8D,
      0xAB,
      ANY,
      ANY,
      ANY,
      ANY,
      0x48,
      0x81,
      0xEC,
      ANY,
      ANY,
      ANY,
      ANY,
      0x48,
   };

   for (const std::span<const BytePattern> pattern : {std::span<const BytePattern>(PATTERN_UE4), std::span<const BytePattern>(PATTERN_UE5)})
   {
      std::vector<const std::byte*> matches;
      for (const Section& section : layout.code_sections)
      {
         const auto found = System::Memory::ScanForPattern(
            {reinterpret_cast<const std::byte*>(section.begin), section.size}, pattern, false);
         matches.insert(matches.end(), found.begin(), found.end());
      }
      if (matches.size() == 1)
         return const_cast<std::byte*>(matches[0]);
   }
   return nullptr;
}

// Extracts a UPROPERTY member byte offset from UHT-generated FObjectPropertyParams / FClassPropertyParams in .rdata
// by locating pointer references to the exact ASCII property name and reading the Offset field.
uint32_t FindUhtPropertyOffset(const ImageLayout& layout, std::string_view prop_name, uint32_t min_offset, uint32_t max_offset)
{
   const std::vector<uintptr_t> name_addrs = FindAsciiStrings(layout, prop_name);
   if (name_addrs.empty())
      return 0;

   std::unordered_map<uint32_t, uint32_t> votes;
   for (const Section& section : layout.data_sections)
   {
      if (section.size < 0x38)
         continue;
      const uint8_t* const begin = section.begin;
      const size_t limit = section.size - 0x38;
      for (size_t i = 0; i <= limit; i += sizeof(void*))
      {
         uintptr_t ptr = 0;
         std::memcpy(&ptr, begin + i, sizeof(ptr));
         if (std::ranges::find(name_addrs, ptr) == name_addrs.end())
            continue;
         // FObjectPropertyParams / FClassPropertyParams stores uint32 Offset at +0x18..+0x2C depending on UE version.
         // Check aligned uint32 candidates in [min_offset, max_offset] and verify pointer alignment (multiple of 8).
         for (size_t off : {size_t(0x18), size_t(0x1C), size_t(0x20), size_t(0x24), size_t(0x28)})
         {
            uint32_t val = 0;
            std::memcpy(&val, begin + i + off, sizeof(val));
            if (val >= min_offset && val <= max_offset && (val & 0x7) == 0)
               votes[val]++;
         }
      }
   }

   uint32_t best_offset = 0;
   uint32_t best_votes = 0;
   for (const auto& [offset, count] : votes)
   {
      if (count > best_votes)
      {
         best_votes = count;
         best_offset = offset;
      }
   }
   return best_offset;
}

// Validates a candidate GEngine** by checking the invariant GameViewport->OuterPrivate == GEngine
bool ValidateGEngineCandidate(const ImageLayout& layout, void** candidate_slot, uint32_t& out_gv_offset, uint32_t& out_cc_offset)
{
   void* engine = nullptr;
   if (!SafeReadPtr(candidate_slot, engine) || !LooksLikeUObject(layout, engine))
      return false;

   // Scan UEngine's GameViewport pointer field (typically +0x600..+0x980 in UE 4.16-5.5):
   // UGameViewportClient is created with Outer == GEngine, so GameViewport->OuterPrivate (+0x20) == engine.
   uint32_t gv_offset = active_config.game_viewport_offset;
   if (gv_offset == 0)
   {
      for (uint32_t off = 0x400; off <= 0xB00; off += sizeof(void*))
      {
         void* field = nullptr;
         if (!SafeReadPtr(static_cast<const uint8_t*>(engine) + off, field) || !LooksLikeUObject(layout, field))
            continue;
         void* outer = nullptr;
         if (SafeReadPtr(static_cast<const uint8_t*>(field) + 0x20, outer) && outer == engine)
         {
            // Verify this isn't a small helper object: UGameViewportClient has ViewportConsole (+0x40) either null or UObject
            void* vp_console = nullptr;
            const uint32_t vc_off = resolved_viewport_console_offset ? resolved_viewport_console_offset : 0x40;
            if (SafeReadPtr(static_cast<const uint8_t*>(field) + vc_off, vp_console) && (vp_console == nullptr || LooksLikeUObject(layout, vp_console)))
            {
               gv_offset = off;
               break;
            }
         }
      }
   }
   if (gv_offset == 0)
      return false;

   // Verify ConsoleClass offset (either configured, UHT-discovered, or default UE4 range +0xB0..+0x140)
   uint32_t cc_offset = active_config.console_class_offset ? active_config.console_class_offset : resolved_console_class_offset;
   if (cc_offset != 0)
   {
      void* cc = nullptr;
      if (!SafeReadPtr(static_cast<const uint8_t*>(engine) + cc_offset, cc) || !LooksLikeUObject(layout, cc))
         cc_offset = 0;
   }
   if (cc_offset == 0)
      return false;

   out_gv_offset = gv_offset;
   out_cc_offset = cc_offset;
   return true;
}

void** FindGEngine(const ImageLayout& layout, uint32_t& out_gv_offset, uint32_t& out_cc_offset)
{
   // Scan executable sections for `MOV reg64, [rip + disp32]` loading GEngine near universal UE engine strings
   constexpr std::array ANCHOR_STRINGS = {
      std::wstring_view(L"GameEngine"),
      std::wstring_view(L"GameViewportClient"),
      std::wstring_view(L"r.VSync"),
      std::wstring_view(L"r.FullScreenMode"),
      std::wstring_view(L"r.SetRes"),
   };

   std::unordered_map<uintptr_t, bool> tested;
   for (std::wstring_view anchor : ANCHOR_STRINGS)
   {
      for (uintptr_t str_addr : FindWideStrings(layout, anchor))
      {
         for (const uint8_t* ref : FindRipLeaRefs(layout, str_addr))
         {
            const Section* owner = nullptr;
            for (const Section& s : layout.code_sections)
            {
               if (ref >= s.begin && ref < s.begin + s.size)
               {
                  owner = &s;
                  break;
               }
            }
            if (!owner)
               continue;
            const uint8_t* start = ref - std::min<size_t>(size_t(ref - owner->begin), 128);
            const uint8_t* end = ref + std::min<size_t>(size_t((owner->begin + owner->size) - ref), 128);
            for (const uint8_t* p = start; p + 7 <= end; p++)
            {
               if ((p[0] == 0x48 || p[0] == 0x4C) && p[1] == 0x8B && (p[2] & 0xC7) == 0x05)
               {
                  int32_t disp = 0;
                  std::memcpy(&disp, p + 3, sizeof(disp));
                  const uintptr_t target = reinterpret_cast<uintptr_t>(p + 7) + intptr_t(disp);
                  if (!IsInsideImage(layout, target) || tested.contains(target))
                     continue;
                  tested[target] = true;
                  auto** slot = reinterpret_cast<void**>(target);
                  if (ValidateGEngineCandidate(layout, slot, out_gv_offset, out_cc_offset))
                     return slot;
               }
            }
         }
      }
   }
   return nullptr;
}

void EnsureScanned()
{
   if (scanned)
      return;
   scanned = true;
   if (!ParseImage(GetModuleHandleW(nullptr), image))
      return;

   resolved_viewport_console_offset = active_config.viewport_console_offset
      ? active_config.viewport_console_offset
      : FindUhtPropertyOffset(image, "ViewportConsole", 0x38, 0x80);
   if (resolved_viewport_console_offset == 0)
      resolved_viewport_console_offset = 0x40; // Standard UE 4.16-5.5 UGameViewportClient::ViewportConsole offset

   resolved_console_class_offset = active_config.console_class_offset
      ? active_config.console_class_offset
      : FindUhtPropertyOffset(image, "ConsoleClass", 0x80, 0x200);

   if (active_config.static_construct_object_rva)
      static_construct_object = const_cast<uint8_t*>(image.base + active_config.static_construct_object_rva);
   else
      static_construct_object = FindStaticConstructObject(image);

   if (active_config.gengine_rva)
   {
      gengine_slot = reinterpret_cast<void**>(const_cast<uint8_t*>(image.base + active_config.gengine_rva));
      if (!ValidateGEngineCandidate(image, gengine_slot, resolved_game_viewport_offset, resolved_console_class_offset))
      {
         resolved_game_viewport_offset = active_config.game_viewport_offset;
         resolved_console_class_offset = active_config.console_class_offset ? active_config.console_class_offset : resolved_console_class_offset;
      }
   }
   else
   {
      gengine_slot = FindGEngine(image, resolved_game_viewport_offset, resolved_console_class_offset);
   }

   const uintptr_t base = reinterpret_cast<uintptr_t>(image.base);
   Log::Info("UE::NativeConsole: scan complete (GEngine=+0x{:X}, StaticConstructObject=+0x{:X}, GameViewport=+0x{:X}, ConsoleClass=+0x{:X}, ViewportConsole=+0x{:X})",
      gengine_slot ? reinterpret_cast<uintptr_t>(gengine_slot) - base : 0,
      static_construct_object ? reinterpret_cast<uintptr_t>(static_construct_object) - base : 0,
      resolved_game_viewport_offset, resolved_console_class_offset, resolved_viewport_console_offset);
}

void OnSettingChanged(const Settings::Setting& setting, const Settings::Value&)
{
   if (setting.key == Settings::Core::UE_CONSOLE.key)
      ApplyNativeConsole();
}
} // namespace

void EnableNativeConsole(const NativeConsoleConfig& config)
{
   {
      std::scoped_lock lock(mutex);
      active_config = config;
   }
   if (!Settings::Find(Settings::Core::UE_CONSOLE.key))
   {
      Settings::Register(SETTINGS, Settings::Kind::Luma);
      Settings::AddChangeListener(&OnSettingChanged);
   }
}

bool IsNativeConsoleEnabled()
{
   return Settings::Find(Settings::Core::UE_CONSOLE.key) != nullptr && Settings::Get(Settings::Core::UE_CONSOLE);
}

NativeConsoleResult ApplyNativeConsole()
{
   NativeConsoleResult result;
   if (!Settings::Find(Settings::Core::UE_CONSOLE.key))
      return result;

   const bool want_enabled = Settings::Get(Settings::Core::UE_CONSOLE);
   std::scoped_lock lock(mutex);
   EnsureScanned();

   if (!gengine_slot || resolved_game_viewport_offset == 0 || resolved_viewport_console_offset == 0)
   {
      if (want_enabled)
         Log::Warning("UE::NativeConsole: could not locate GEngine/GameViewport in this binary");
      return result;
   }

   void* engine = nullptr;
   void* viewport = nullptr;
   if (!SafeReadPtr(gengine_slot, engine) || !engine ||
      !SafeReadPtr(static_cast<const uint8_t*>(engine) + resolved_game_viewport_offset, viewport) || !viewport)
   {
      return result;
   }

   auto** viewport_console_slot = reinterpret_cast<void**>(static_cast<uint8_t*>(viewport) + resolved_viewport_console_offset);
   void* existing_console = nullptr;
   if (!SafeReadPtr(viewport_console_slot, existing_console))
      return result;

   if (!want_enabled)
   {
      if (created_console && existing_console == created_console)
      {
         *viewport_console_slot = nullptr;
         created_console = nullptr;
         Log::Info("UE::NativeConsole: detached native ViewportConsole");
      }
      return result;
   }

   if (existing_console)
   {
      result.enabled = true;
      result.already_present = true;
      result.viewport_console = existing_console;
      return result;
   }

   if (!static_construct_object || resolved_console_class_offset == 0)
   {
      Log::Warning("UE::NativeConsole: missing StaticConstructObject_Internal or ConsoleClass offset");
      return result;
   }

   void* console_class = nullptr;
   if (!SafeReadPtr(static_cast<const uint8_t*>(engine) + resolved_console_class_offset, console_class) || !console_class)
      return result;

   const Version version = GetVersion();
   const bool uses_params_struct = version.major > 4 || (version.major == 4 && version.minor >= 26);
   void* console_obj = nullptr;
   if (uses_params_struct)
   {
      FStaticConstructObjectParameters params;
      params.cls = console_class;
      params.outer = viewport;
      console_obj = reinterpret_cast<StaticConstructObject426PlusFn>(static_construct_object)(params);
   }
   else
   {
      console_obj = reinterpret_cast<StaticConstructObjectPre426Fn>(static_construct_object)(
         console_class, viewport, 0, 0, 0, nullptr, false, nullptr, false);
   }

   if (!console_obj)
   {
      Log::Warning("UE::NativeConsole: StaticConstructObject_Internal returned null");
      return result;
   }

   *viewport_console_slot = console_obj;
   created_console = console_obj;
   result.enabled = true;
   result.constructed = true;
   result.viewport_console = console_obj;
   Log::Info("UE::NativeConsole: unlocked native UE console (ViewportConsole=0x{:X})", reinterpret_cast<uintptr_t>(console_obj));
   return result;
}
} // namespace UE
} // namespace Engine
} // namespace Luma
