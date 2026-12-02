#include "Engine/UE/EngineVersion.hpp"

#include <Windows.h>
#pragma comment(lib, "version.lib")

#include <array>
#include <cstring>
#include <format>
#include <mutex>
#include <vector>

#include "Log/Log.hpp"

namespace Luma {
namespace Engine {
namespace UE {
namespace {
constexpr std::array BRANCH_PREFIXES = {
   std::wstring_view(L"++UE4+Release-"),
   std::wstring_view(L"++UE5+Release-"),
};

bool ParseUint(std::wstring_view text, size_t& pos, uint32_t& out)
{
   if (pos >= text.size() || text[pos] < L'0' || text[pos] > L'9')
      return false;
   uint32_t value = 0;
   while (pos < text.size() && text[pos] >= L'0' && text[pos] <= L'9')
   {
      value = value * 10u + uint32_t(text[pos] - L'0');
      pos++;
   }
   out = value;
   return true;
}

Version DetectFromEmbeddedBranchString(HMODULE module)
{
   if (!module)
      return {};
   const auto* base = reinterpret_cast<const uint8_t*>(module);
   const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
   if (dos->e_magic != IMAGE_DOS_SIGNATURE)
      return {};
   const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
   if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC)
      return {};

   const size_t image_size = nt->OptionalHeader.SizeOfImage;
   const IMAGE_SECTION_HEADER* sections = IMAGE_FIRST_SECTION(nt);
   for (WORD i = 0; i < nt->FileHeader.NumberOfSections; i++)
   {
      const IMAGE_SECTION_HEADER& header = sections[i];
      if ((header.Characteristics & IMAGE_SCN_MEM_READ) == 0 || (header.Characteristics & IMAGE_SCN_MEM_EXECUTE) != 0)
         continue;
      const size_t section_size = header.Misc.VirtualSize ? header.Misc.VirtualSize : header.SizeOfRawData;
      if (section_size < 32 || size_t(header.VirtualAddress) + section_size > image_size)
         continue;
      const uint8_t* begin = base + header.VirtualAddress;
      for (std::wstring_view prefix : BRANCH_PREFIXES)
      {
         const size_t prefix_bytes = prefix.size() * sizeof(wchar_t);
         const auto* needle = reinterpret_cast<const uint8_t*>(prefix.data());
         const uint8_t* ptr = begin;
         const uint8_t* const end = begin + section_size - prefix_bytes;
         while (ptr <= end)
         {
            const void* match = std::memchr(ptr, needle[0], size_t(end - ptr) + 1);
            if (!match)
               break;
            const auto* candidate = static_cast<const uint8_t*>(match);
            if (std::memcmp(candidate, needle, prefix_bytes) == 0)
            {
               const size_t max_chars = std::min<size_t>(48, size_t((begin + section_size) - candidate) / sizeof(wchar_t));
               const std::wstring_view view(reinterpret_cast<const wchar_t*>(candidate), max_chars);
               if (const Version parsed = ParseVersionString(view); parsed.IsValid())
                  return parsed;
            }
            ptr = candidate + 1;
         }
      }
   }
   return {};
}

Version DetectFromFileVersion(HMODULE module)
{
   wchar_t path[MAX_PATH] = {};
   if (!GetModuleFileNameW(module, path, MAX_PATH))
      return {};
   DWORD handle = 0;
   const DWORD info_size = GetFileVersionInfoSizeW(path, &handle);
   if (info_size == 0)
      return {};
   std::vector<uint8_t> buffer(info_size);
   if (!GetFileVersionInfoW(path, handle, info_size, buffer.data()))
      return {};
   VS_FIXEDFILEINFO* fixed = nullptr;
   UINT fixed_len = 0;
   if (!VerQueryValueW(buffer.data(), L"\\", reinterpret_cast<void**>(&fixed), &fixed_len) || !fixed || fixed_len < sizeof(VS_FIXEDFILEINFO))
      return {};
   const Version v = {
      .major = HIWORD(fixed->dwFileVersionMS),
      .minor = LOWORD(fixed->dwFileVersionMS),
      .patch = HIWORD(fixed->dwFileVersionLS),
   };
   return (v.major == 4 || v.major == 5) ? v : Version{};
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
   for (std::wstring_view prefix : BRANCH_PREFIXES)
   {
      const size_t found = text.find(prefix);
      if (found == std::wstring_view::npos)
         continue;
      size_t pos = found + prefix.size();
      Version v;
      if (!ParseUint(text, pos, v.major))
         continue;
      if (pos >= text.size() || text[pos] != L'.')
         continue;
      pos++;
      if (!ParseUint(text, pos, v.minor))
         continue;
      if (pos < text.size() && text[pos] == L'.')
      {
         pos++;
         ParseUint(text, pos, v.patch);
      }
      if (v.IsValid())
         return v;
   }
   return {};
}

Version GetVersion()
{
   static std::once_flag once;
   static Version cached;
   std::call_once(once, [] {
      const HMODULE exe = GetModuleHandleW(nullptr);
      cached = DetectFromEmbeddedBranchString(exe);
      if (!cached.IsValid())
         cached = DetectFromFileVersion(exe);
      if (cached.IsValid())
         Log::Info("UE::Version: detected Unreal Engine {}", cached.ToString());
   });
   return cached;
}
} // namespace UE
} // namespace Engine
} // namespace Luma
