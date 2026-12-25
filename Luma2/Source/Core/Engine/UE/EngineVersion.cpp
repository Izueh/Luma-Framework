#include "Engine/UE/EngineVersion.hpp"

#include "Log/Log.hpp"
#include "System/MemoryScan.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <format>
#include <vector>

namespace Luma {
namespace Engine {
namespace UE {
namespace {

// Types
struct VersionPrefix
{
   uint16_t major, minor, patch;
   uint32_t changelist;
};

static_assert(offsetof(VersionPrefix, changelist) == 8);
static_assert(sizeof(VersionPrefix) == 12);

// Helpers
Version MakeVersion(uint16_t major, uint16_t minor, uint16_t patch, Source source, uint32_t changelist = 0)
{
   if (!((major == 4 && minor <= 27) || (major == 5 && minor < 100))) return {};
   return {major, minor, patch, changelist & 0x7FFFFFFFu, source};
}

bool IsChangelistGetter(const System::Memory::Image& image, const uint8_t* function)
{
   // FEngineVersionBase::GetChangelist(): load [this + 8], mask the licensee bit, return.
   // This second callee distinguishes the version call sites from generic call/mov/call sequences.
   constexpr std::array<uint8_t, 9> and_eax = {0x8B, 0x41, 0x08, 0x25, 0xFF, 0xFF, 0xFF, 0x7F, 0xC3};
   constexpr std::array<uint8_t, 10> and_eax_long = {0x8B, 0x41, 0x08, 0x81, 0xE0, 0xFF, 0xFF, 0xFF, 0x7F, 0xC3};
   constexpr std::array<uint8_t, 8> btr_eax = {0x8B, 0x41, 0x08, 0x0F, 0xBA, 0xF0, 0x1F, 0xC3};
   return (image.Contains(function, and_eax.size()) && System::Memory::IsReadable(function, and_eax.size()) && std::memcmp(function, and_eax.data(), and_eax.size()) == 0) ||
      (image.Contains(function, and_eax_long.size()) && System::Memory::IsReadable(function, and_eax_long.size()) && std::memcmp(function, and_eax_long.data(), and_eax_long.size()) == 0) ||
      (image.Contains(function, btr_eax.size()) && System::Memory::IsReadable(function, btr_eax.size()) && std::memcmp(function, btr_eax.data(), btr_eax.size()) == 0);
}

Version ReferencedVersion(const System::Memory::Image& image, const uint8_t* function)
{
   // Confirm that the accessor references an already initialized version
   // object (direct global or the lazy singleton's stored pointer).
   for (size_t offset = 0; offset + 7 <= 96; ++offset)
   {
      const auto* instruction = function + offset;
      if (!image.Contains(instruction, 7) || !System::Memory::IsReadable(instruction, 7)) break;
      if (instruction[0] != 0x48 || (instruction[1] != 0x8D && instruction[1] != 0x8B) ||
         (instruction[2] & 0xC7) != 0x05) continue;
      int32_t displacement;
      std::memcpy(&displacement, instruction + 3, sizeof(displacement));
      const auto* data = reinterpret_cast<const uint8_t*>(reinterpret_cast<intptr_t>(instruction) + 7 + displacement);
      if (!image.Contains(data, sizeof(VersionPrefix)) || !System::Memory::IsReadable(data, sizeof(VersionPrefix)) || System::Memory::IsExecutable(data)) continue;
      if (instruction[1] == 0x8B)
      {
         const uint8_t* pointer;
         std::memcpy(&pointer, data, sizeof(pointer));
         if (!image.Contains(pointer, sizeof(VersionPrefix)) || !System::Memory::IsReadable(pointer, sizeof(VersionPrefix)) || System::Memory::IsExecutable(pointer)) continue;
         data = pointer;
      }
      VersionPrefix prefix;
      std::memcpy(&prefix, data, sizeof(prefix));
      auto version = MakeVersion(prefix.major, prefix.minor, prefix.patch, Source::RuntimeAccessor, prefix.changelist);
      if (version.IsValid()) return version;
   }
   return {};
}

Version InvokeAccessor(const uint8_t* function)
{
#if defined(_M_X64)
   // Current() returns a const reference (an address in the Win64 ABI).
   // Read only its stable numeric prefix; never copy, free or call into FString.
   using Accessor = const VersionPrefix* (*)();
   __try
   {
      const VersionPrefix* version = reinterpret_cast<Accessor>(const_cast<uint8_t*>(function))();
      if (!System::Memory::IsReadable(version, sizeof(VersionPrefix))) return {};
      VersionPrefix prefix;
      std::memcpy(&prefix, version, sizeof(prefix));
      return MakeVersion(prefix.major, prefix.minor, prefix.patch, Source::RuntimeAccessor, prefix.changelist);
   }
   __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION || GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR ||
            GetExceptionCode() == EXCEPTION_ILLEGAL_INSTRUCTION
         ? EXCEPTION_EXECUTE_HANDLER
         : EXCEPTION_CONTINUE_SEARCH)
   {
      return {};
   }
#else
   (void)function;
   return {};
#endif
}

Version ParseBuildBranch(const uint8_t* suffix, size_t size, size_t char_size, uint16_t major)
{
   size_t cursor = 0;
   const auto character = [&]() -> uint32_t {
      if (cursor >= size / char_size) return UINT32_MAX;
      const auto* p = suffix + cursor * char_size;
      return char_size == 1 ? p[0] : uint32_t(p[0]) | (uint32_t(p[1]) << 8);
   };
   const auto number = [&](uint32_t limit, uint32_t& result) {
      const size_t start = cursor;
      for (uint32_t c = character(); c >= '0' && c <= '9'; c = character())
      {
         result = result * 10 + c - '0';
         if (result > limit) return false;
         ++cursor;
      }
      return cursor != start;
   };
   uint32_t minor = 0, patch = 0;
   if (!number(major == 4 ? 27 : 99, minor)) return {};
   if (character() == '.')
   {
      ++cursor;
      if (!number(UINT16_MAX, patch)) return {};
   }
   const auto end = character();
   if (end != UINT32_MAX && end != 0 && end != '-' && end != '+') return {};
   return MakeVersion(major, uint16_t(minor), uint16_t(patch), Source::BuildBranch);
}

#if defined(_M_X64)
// Older UE4 builds have GEngineVersion and GCompatibleWithEngineVersion instead of Current().
// Look for the two globals next to each other. They share the same major, minor and branch,
// even when the developer's branch name doesn't include the engine version.
Version FindGlobalVersion(const System::Memory::Image& image, const IMAGE_SECTION_HEADER* sections, unsigned count)
{
   struct GlobalVersion
   {
      VersionPrefix version;
      const wchar_t* branch;
      int32_t length, capacity;
   };

   static_assert(offsetof(GlobalVersion, branch) == 16 && sizeof(GlobalVersion) == 32);

   Version result;
   for (unsigned i = 0; i < count; ++i)
   {
      const auto& section = sections[i];
      if (!(section.Characteristics & IMAGE_SCN_MEM_WRITE) || (section.Characteristics & IMAGE_SCN_MEM_EXECUTE) || section.VirtualAddress >= image.size) continue;
      const auto* data = image.base + section.VirtualAddress;
      const size_t size = (std::min)(size_t(section.Misc.VirtualSize), image.size - size_t(section.VirtualAddress));
      if (!System::Memory::IsReadable(data, size)) continue;

      for (size_t offset = 0; offset + 2 * sizeof(GlobalVersion) <= size; offset += alignof(GlobalVersion))
      {
         if (data[offset] != 4 && data[offset] != 5) continue;
         GlobalVersion a, b;
         std::memcpy(&a, data + offset, sizeof(a));
         std::memcpy(&b, data + offset + sizeof(a), sizeof(b));
         if (a.version.major != b.version.major || a.version.minor != b.version.minor) continue;
         if (a.length < 4 || a.length > 256 || a.length != b.length || a.capacity < a.length || b.capacity < b.length) continue;

         const bool newer_patch = a.version.patch > b.version.patch;
         const bool newer_build = a.version.patch == b.version.patch && a.version.changelist >= b.version.changelist;
         const auto& current = (newer_patch || newer_build) ? a.version : b.version;
         const auto candidate = MakeVersion(current.major, current.minor, current.patch, Source::RuntimeGlobals, current.changelist);
         if (!candidate.IsValid()) continue;

         // The FString buffers are outside the image. Copy them safely before checking the branch.
         wchar_t first[256], second[256];
         const size_t bytes = a.length * sizeof(wchar_t);
         if (!ReadProcessMemory(GetCurrentProcess(), a.branch, first, bytes, nullptr) ||
            !ReadProcessMemory(GetCurrentProcess(), b.branch, second, bytes, nullptr)) continue;
         if (first[0] != L'+' || first[1] != L'+' || first[a.length - 1] != 0) continue;
         if (std::find(first, first + a.length - 1, L'\0') != first + a.length - 1 || std::memcmp(first, second, bytes) != 0) continue;
         if (result.IsValid() && result.Value() != candidate.Value()) return {};
         result = candidate;
      }
   }
   return result;
}
#endif

Version FindRuntimeVersion(const System::Memory::Image& image, const IMAGE_SECTION_HEADER* sections, unsigned count)
{
#if defined(_M_X64)
   const auto* base = image.base;

   // Call-site patterns from the UE4/UE5 example, strengthened by validating the second callee.
   // From Lyall.
   constexpr auto ue4 = std::to_array<int>({0xE8, -1, -1, -1, -1, 0x48, 0x8B, 0xC8, 0xE8, -1, -1, -1, -1, 0x44, 0x8B, 0xC8, -1, 0x89, -1, -1, -1});
   constexpr auto ue5 = std::to_array<int>({0xE8, -1, -1, -1, -1, 0x48, 0x8B, 0xC8, 0xE8, -1, -1, -1, -1, -1, 0x8B, -1, 0x48, 0x8D, -1, -1, -1, -1, -1, 0x44, -1, -1});
   std::vector<const uint8_t*> candidates;
   for (unsigned section_index = 0; section_index < count; ++section_index)
   {
      const auto& section = sections[section_index];
      if ((section.Characteristics & IMAGE_SCN_MEM_EXECUTE) == 0 || section.VirtualAddress >= image.size) continue;
      const size_t size = (std::min)(size_t(section.Misc.VirtualSize), image.size - size_t(section.VirtualAddress));
      const auto* code = base + section.VirtualAddress;
      if (size < ue4.size() || !System::Memory::IsReadable(code, size)) continue;
      for (size_t offset = 0; offset <= size - ue4.size(); ++offset)
      {
         const auto* call = code + offset;
         if (call[0] != 0xE8 || (!System::Memory::Matches(call, size - offset, ue4) && !System::Memory::Matches(call, size - offset, ue5))) continue;
         const auto* accessor = image.ResolveCall(call);
         const auto* changelist_getter = image.ResolveCall(call + 8);
         if (!accessor || !changelist_getter || !IsChangelistGetter(image, changelist_getter)) continue;
         if (!ReferencedVersion(image, accessor).IsValid()) continue;
         if (std::find(candidates.begin(), candidates.end(), accessor) != candidates.end()) continue;
         if (candidates.size() >= 16) return {}; // Ambiguous/unexpected code shape.
         candidates.push_back(accessor);
      }
   }

   Version result;
   for (const auto* accessor : candidates)
   {
      const Version candidate = InvokeAccessor(accessor);
      if (!candidate.IsValid()) continue;
      if (candidate.Value() != ReferencedVersion(image, accessor).Value()) continue;
      if (result.IsValid() && result.Value() != candidate.Value()) return {};
      // Current/CompatibleWith may share a call-site shape. Their major/minor agree;
      // prefer the newer patch/changelist for the full diagnostic version.
      if (!result.IsValid() || candidate.patch > result.patch || (candidate.patch == result.patch && candidate.changelist > result.changelist))
         result = candidate;
   }
   if (!result.IsValid()) return FindGlobalVersion(image, sections, count);
   return result;
#else

   (void)image;
   (void)sections;
   (void)count;
   return {};
#endif
}

Version Detect(HMODULE module, bool runtime)
{
   const auto* base = reinterpret_cast<const uint8_t*>(module);
   if (!System::Memory::IsReadable(base, sizeof(IMAGE_DOS_HEADER))) return {};
   const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
   if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew < 0 || dos->e_lfanew > 1024 * 1024) return {};
   const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
   if (!System::Memory::IsReadable(nt, sizeof(*nt)) || nt->Signature != IMAGE_NT_SIGNATURE || nt->FileHeader.NumberOfSections > 96) return {};
   const System::Memory::Image image{base, nt->OptionalHeader.SizeOfImage};
   const auto* sections = IMAGE_FIRST_SECTION(nt);
   if (!image.Contains(sections, sizeof(*sections) * nt->FileHeader.NumberOfSections) ||
      !System::Memory::IsReadable(sections, sizeof(*sections) * nt->FileHeader.NumberOfSections)) return {};
   if (runtime)
   {
      auto version = FindRuntimeVersion(image, sections, nt->FileHeader.NumberOfSections);
      if (version.IsValid()) return version;
   }
   bool ue3 = false;

   constexpr char ascii[] = "PPVolume_UberPostProcessEffect";
   constexpr wchar_t wide[] = L"PPVolume_UberPostProcessEffect";
   const auto* ascii_bytes = reinterpret_cast<const uint8_t*>(ascii);

   Version result;
   bool ambiguous = false;
   for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; ++i)
   {
      const auto& section = sections[i];
      if (!(section.Characteristics & IMAGE_SCN_MEM_READ) || (section.Characteristics & IMAGE_SCN_MEM_EXECUTE) || section.VirtualAddress >= image.size) continue;
      const size_t size = (std::min)(size_t(section.Misc.VirtualSize), image.size - size_t(section.VirtualAddress));
      const auto* begin = base + section.VirtualAddress;
      if (!System::Memory::IsReadable(begin, size)) continue;
      const auto* end = begin + size;
      auto wide_bytes = reinterpret_cast<const uint8_t*>(wide);
      ue3 |= std::search(begin, end, ascii_bytes, ascii_bytes + sizeof(ascii) - 1) != end ||
         std::search(begin, end, wide_bytes, wide_bytes + sizeof(wide) - sizeof(wchar_t)) != end;
      const auto scan = [&](const auto& prefix, uint16_t major) {
         const auto* bytes = reinterpret_cast<const uint8_t*>(prefix);
         constexpr size_t char_size = sizeof(prefix[0]);
         constexpr size_t length = sizeof(prefix) - char_size;
         for (auto* p = begin; (p = std::search(p, end, bytes, bytes + length)) != end; ++p)
         {
            const auto candidate = ParseBuildBranch(p + length, size_t(end - p) - length, char_size, major);
            if (!candidate.IsValid()) continue;
            if (result.IsValid() && result.Value() != candidate.Value()) ambiguous = true;
            if (!result.IsValid() || candidate.patch > result.patch) result = candidate;
         }
      };
      scan("++depot+UE4-Releases+4.", 4);
      scan(L"++depot+UE4-Releases+4.", 4);
      scan("++UE4+Release-4.", 4);
      scan(L"++UE4+Release-4.", 4);
      scan("++UE5+Release-5.", 5);
      scan(L"++UE5+Release-5.", 5);
   }
   if ((!result.IsValid() || ambiguous) && ue3) return {3, 0, 0, 0, Source::UE3Signature};
   return ambiguous ? Version{} : result;
}

Version Resource()
{
   auto exe = GetModuleHandleW(nullptr);
   auto resource = FindResourceW(exe, MAKEINTRESOURCEW(VS_VERSION_INFO), RT_VERSION);
   if (!resource) return {};
   auto* bytes = static_cast<const uint8_t*>(LockResource(LoadResource(exe, resource)));
   // VS_VERSIONINFO has three WORDs and the terminated key, padded to a DWORD.
   constexpr size_t offset = 40;
   if (!bytes || SizeofResource(exe, resource) < offset + sizeof(VS_FIXEDFILEINFO)) return {};
   VS_FIXEDFILEINFO info;
   std::memcpy(&info, bytes + offset, sizeof(info));
   if (info.dwSignature != VS_FFI_SIGNATURE) return {};
   auto file = MakeVersion(HIWORD(info.dwFileVersionMS), LOWORD(info.dwFileVersionMS), HIWORD(info.dwFileVersionLS), Source::FileVersionResource);
   if (file.IsValid()) return file;
   return MakeVersion(HIWORD(info.dwProductVersionMS), LOWORD(info.dwProductVersionMS), HIWORD(info.dwProductVersionLS), Source::ProductVersionResource);
}
} // namespace

std::string Version::ToString() const
{
   if (!IsValid())
      return "unknown";
   return patch > 0 ? std::format("{}.{}.{}", major, minor, patch) : std::format("{}.{}", major, minor);
}

Version ParseVersionString(std::wstring_view text)
{
   Version best;
   for (std::wstring_view prefix : {L"++depot+UE4-Releases+4.", L"++UE4+Release-4.", L"++UE5+Release-5."})
   {
      for (size_t pos = 0; (pos = text.find(prefix, pos)) != text.npos;)
      {
         pos += prefix.size();
         auto version = ParseBuildBranch(reinterpret_cast<const uint8_t*>(text.data() + pos), (text.size() - pos) * sizeof(wchar_t), sizeof(wchar_t), prefix[prefix.size() - 2] == '4' ? 4 : 5);
         if (!version.IsValid()) continue;
         if (best.IsValid() && best.Value() != version.Value()) return {};
         if (!best.IsValid() || version.patch > best.patch) best = version;
      }
   }
   return best;
}

Version GetStaticVersion()
{
   static const Version CACHED = [] {
      auto resource = Resource();
      return resource.IsValid() ? resource : Detect(GetModuleHandleW(nullptr), false);
   }();
   return CACHED;
}

const char* SourceName(Source source)
{
   switch (source)
   {
   case Source::RuntimeAccessor: return "RuntimeAccessor";
   case Source::RuntimeGlobals: return "RuntimeGlobals";
   case Source::BuildBranch: return "BuildBranch";
   case Source::FileVersionResource: return "FileVersionResource";
   case Source::ProductVersionResource: return "ProductVersionResource";
   case Source::UE3Signature: return "UE3Signature";
   default: return "Unknown";
   }
}

Version GetVersion()
{
   static const Version cached = [] {
      auto resource = Resource();
      const Version detected = resource.IsValid() ? resource : Detect(GetModuleHandleW(nullptr), true);
      if (detected.IsValid())
         Log::Info("UE::EngineVersion: detected {} (source: {})", detected.ToString(), SourceName(detected.source));
      else
         Log::Warning("UE::EngineVersion: could not detect Unreal Engine version");
      return detected;
   }();
   return cached;
}
} // namespace UE
} // namespace Engine
} // namespace Luma
