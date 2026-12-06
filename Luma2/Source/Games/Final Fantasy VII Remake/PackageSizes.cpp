#include "PackageSizes.hpp"

#include <Windows.h>

#include <atomic>
#include <cstring>
#include <cwctype>
#include <mutex>
#include <unordered_map>

#include "Log/Log.hpp"
#include "Utils/Strings.hpp"

namespace FF7R::PackageSizes {
namespace {
// Verified FF7R Steam (ff7remake_.exe) RVAs
constexpr uintptr_t RVA_PLATFORM_FILE_MANAGER = 0x59E0C68; // FPlatformFileManager singleton (0x141C2F0C0 returns it); +0 = TopmostPlatformFile
constexpr uintptr_t RVA_FSTRING_COPY = 0x63F940;           // FString::FString(const FString&)
constexpr uintptr_t RVA_FSTRING_DTOR = 0x62CE00;           // FString::~FString
// SE's level group name -> long package name ("/Game/GameContents/Level/Game/Field/<area>/..."), pure string rules.
// FString(FString* out, FString in): `in` is passed by value, so the callee destroys it (0x1416DC2A0 hands it a copy).
constexpr uintptr_t RVA_LEVEL_PACKAGE_NAME = 0x16CEF20;

// IPlatformFile vtable (SE's IPlatformFile has one extra virtual next to FileExists, so FileSize is slot 15 instead of
// 4.18's 14; checked against FPakPlatformFile's vtable 0x144F3BEB8, whose overrides forward to the same slot of LowerLevel).
constexpr size_t SLOT_GET_NAME = 12;
constexpr size_t SLOT_FILE_SIZE = 15;
struct FStringRaw
{
   wchar_t* data;
   int32_t num; // including the terminator
   int32_t max;
};

using FileSizeFn = int64_t(__fastcall*)(void* self, const wchar_t* filename);
using GetNameFn = const wchar_t*(__fastcall*)(void* self);
using FStringCopyFn = FStringRaw*(__fastcall*)(FStringRaw* dst, const FStringRaw* src);
using FStringDtorFn = void(__fastcall*)(FStringRaw* str);
using LevelPackageNameFn = FStringRaw*(__fastcall*)(FStringRaw* out, FStringRaw* in);

uintptr_t g_base = 0;

std::mutex g_on_disk_mutex;
std::unordered_map<std::wstring, bool> g_on_disk; // lower-cased long name -> header file on disk

// --- Calls into the game (SEH-guarded; only PODs in these frames) ---

void* PlatformFile()
{
   return *reinterpret_cast<void**>(g_base + RVA_PLATFORM_FILE_MANAGER);
}

void** VTable(void* obj)
{
   return *reinterpret_cast<void***>(obj);
}

int64_t FileSizeRaw(const wchar_t* filename)
{
   __try
   {
      void* pf = PlatformFile();
      if (!pf)
         return -1;
      return reinterpret_cast<FileSizeFn>(VTable(pf)[SLOT_FILE_SIZE])(pf, filename);
   }
   __except (EXCEPTION_EXECUTE_HANDLER)
   {
      return -1;
   }
}

const wchar_t* PlatformFileNameRaw()
{
   __try
   {
      void* pf = PlatformFile();
      return pf ? reinterpret_cast<GetNameFn>(VTable(pf)[SLOT_GET_NAME])(pf) : nullptr;
   }
   __except (EXCEPTION_EXECUTE_HANDLER)
   {
      return nullptr;
   }
}

// Copies the result into `dst` (capacity in wchar_t, incl. terminator); returns the length or -1.
int32_t LevelPackageNameRaw(const wchar_t* group, int32_t group_len, wchar_t* dst, int32_t dst_cap)
{
   __try
   {
      const FStringRaw src{const_cast<wchar_t*>(group), group_len + 1, group_len + 1};
      FStringRaw in{};
      reinterpret_cast<FStringCopyFn>(g_base + RVA_FSTRING_COPY)(&in, &src);
      FStringRaw out{};
      reinterpret_cast<LevelPackageNameFn>(g_base + RVA_LEVEL_PACKAGE_NAME)(&out, &in);
      int32_t len = -1;
      if (out.data && out.num > 1 && out.num <= dst_cap)
      {
         len = out.num - 1;
         std::memcpy(dst, out.data, size_t(out.num) * sizeof(wchar_t));
      }
      reinterpret_cast<FStringDtorFn>(g_base + RVA_FSTRING_DTOR)(&out);
      return len;
   }
   __except (EXCEPTION_EXECUTE_HANDLER)
   {
      return -1;
   }
}

// "/Game/X" -> "../../../End/Content/X"; empty for script/plugin packages.
std::wstring FileBase(const std::wstring& long_name)
{
   constexpr std::wstring_view GAME = L"/Game/";
   constexpr std::wstring_view ENGINE = L"/Engine/";
   if (long_name.starts_with(GAME))
      return L"../../../End/Content/" + long_name.substr(GAME.size());
   if (long_name.starts_with(ENGINE))
      return L"../../../Engine/Content/" + long_name.substr(ENGINE.size());
   return {};
}

std::wstring Lower(std::wstring s)
{
   for (wchar_t& c : s)
      c = wchar_t(std::towlower(c));
   return s;
}

// Whether the package's header file (.uasset or .umap) is on disk.
bool OnDiskRaw(const std::wstring& long_name)
{
   const std::wstring base = FileBase(long_name);
   if (base.empty())
      return false;
   return FileSizeRaw((base + L".uasset").c_str()) > 0 || FileSizeRaw((base + L".umap").c_str()) > 0;
}
} // namespace

bool Init(uintptr_t base)
{
   g_base = base;
   return true;
}

bool IsReady()
{
   if (!g_base || !PlatformFile())
      return false;
   static std::atomic<bool> logged{false};
   if (!logged.exchange(true, std::memory_order_relaxed))
   {
      const wchar_t* name = PlatformFileNameRaw();
      Luma::Log::Info("[PackageSizes] Top platform file: {}", name ? Luma::Utils::Strings::ToUtf8(name) : std::string("<unreadable>"));
   }
   return true;
}

std::wstring LevelPackageName(std::string_view group)
{
   if (!g_base || group.empty() || group.size() > 1024)
      return {};
   std::wstring wide(group.begin(), group.end());
   wchar_t out[2048];
   const int32_t len = LevelPackageNameRaw(wide.c_str(), int32_t(wide.size()), out, int32_t(std::size(out)));
   return len > 0 ? std::wstring(out, size_t(len)) : std::wstring{};
}

bool OnDisk(const std::wstring& long_name)
{
   if (long_name.empty() || !IsReady())
      return false;
   std::wstring key = Lower(long_name);
   {
      const std::lock_guard lock(g_on_disk_mutex);
      if (auto it = g_on_disk.find(key); it != g_on_disk.end())
         return it->second;
   }
   const bool on_disk = OnDiskRaw(long_name);
   const std::lock_guard lock(g_on_disk_mutex);
   g_on_disk.emplace(std::move(key), on_disk);
   return on_disk;
}
} // namespace FF7R::PackageSizes
