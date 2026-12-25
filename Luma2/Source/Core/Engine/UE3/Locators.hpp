#pragma once

#include <algorithm>
#include <charconv>
#include <cstring>
#include <string_view>

#include "Log/Log.hpp"
#include "System/MemoryScan.hpp"

namespace Luma::Engine::UE3 {

inline std::byte* FindUniquePattern(std::string_view name, std::string_view text, HMODULE module = nullptr)
{
   using namespace System::Memory;
   std::vector<BytePattern> pattern;
   while (!text.empty())
   {
      const auto end = text.find(' ');
      const auto token = text.substr(0, end);
      if (token == "??" || token == "?")
         pattern.push_back(ANY);
      else if (!token.empty())
      {
         unsigned value = 0;
         const auto result = std::from_chars(token.data(), token.data() + token.size(), value, 16);
         if (token.size() != 2 || result.ec != std::errc{} || result.ptr != token.data() + token.size())
            return nullptr;
         pattern.emplace_back(value);
      }
      if (end == text.npos)
         break;
      text.remove_prefix(end + 1);
   }
   const auto matches = ScanModuleForPattern(pattern, module);
   if (matches.size() == 1)
      return matches.front();
   Log::Warning("UE3: {} matched {} times", name, matches.size());
   return nullptr;
}

// Return instruction addresses, leaving the title-specific registration code to the adapter.
inline std::vector<const std::byte*> LocalVertexFactoryReferences(HMODULE module = nullptr)
{
   using namespace System::Memory;
   const auto* base = reinterpret_cast<const std::byte*>(module ? module : GetModuleHandleW(nullptr));
   const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
   if (!base || dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0)
      return {};
   const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
   if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR_MAGIC)
      return {};
   std::vector<const std::byte*> strings, references;
   const auto* sections = IMAGE_FIRST_SECTION(nt);
   for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i)
   {
      const auto& section = sections[i];
      if (!(section.Characteristics & IMAGE_SCN_MEM_READ) || (section.Characteristics & IMAGE_SCN_MEM_EXECUTE) ||
         section.VirtualAddress >= nt->OptionalHeader.SizeOfImage)
         continue;
      const size_t size = std::min(section.Misc.VirtualSize, nt->OptionalHeader.SizeOfImage - section.VirtualAddress);
      for (std::wstring_view name : {L"FLocalVertexFactory", L"LocalVertexFactory"})
      {
         const auto bytes = std::as_bytes(std::span(name.data(), name.size() + 1));
         for (auto* address : ScanForPattern({base + section.VirtualAddress, size}, bytes))
            strings.push_back(address);
      }
   }
#ifdef _WIN64
   const BytePattern lea[] = {ANY, 0x8D, ANY, ANY, ANY, ANY, ANY};
   for (auto* site : ScanModuleForPattern(lea, module))
   {
      const auto* code = reinterpret_cast<const uint8_t*>(site);
      if ((code[0] & 0xF8) != 0x48 || (code[2] & 0xC7) != 0x05)
         continue;
      int32_t offset;
      std::memcpy(&offset, site + 3, sizeof(offset));
      if (std::ranges::find(strings, site + 7 + offset) != strings.end())
         references.push_back(site);
   }
#else
   for (auto* address : strings)
   {
      const auto value = reinterpret_cast<uintptr_t>(address);
      const BytePattern load[] = {ANY, value & 255, (value >> 8) & 255, (value >> 16) & 255, value >> 24};
      for (auto* site : ScanModuleForPattern(load, module))
         if (*site == std::byte{0x68} || (*site & std::byte{0xF8}) == std::byte{0xB8})
            references.push_back(site); // push imm32 or mov reg, imm32
   }
#endif
   return references;
}
} // namespace Luma::Engine::UE3
