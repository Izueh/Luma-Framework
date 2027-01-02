#include "System/Modules.hpp"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <vector>

#include <winternl.h>

#include "Log/Log.hpp"
#include "Utils/Strings.hpp"

namespace Luma {
namespace System {
namespace Modules {
namespace {

HMODULE self = nullptr;
std::atomic<bool> pinned = false;

// Luma's dll, also when SetSelf wasn't called (Tests links Core into its executable)
HMODULE FindSelf()
{
   HMODULE module = nullptr;
   GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(&FindSelf), &module);
   return module;
}

const IMAGE_DATA_DIRECTORY* FindExportDirectory(HMODULE module)
{
   const auto* base = reinterpret_cast<const uint8_t*>(module);
   const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
   if (!module || dos->e_magic != IMAGE_DOS_SIGNATURE)
      return nullptr;
   const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
   if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR_MAGIC)
      return nullptr;
   const IMAGE_DATA_DIRECTORY& directory = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
   return directory.VirtualAddress && directory.Size ? &directory : nullptr;
}

// The function's entry in the export table, null if none
DWORD* FindExportEntry(HMODULE module, const char* name)
{
   const IMAGE_DATA_DIRECTORY* directory = FindExportDirectory(module);
   if (!directory || !name)
      return nullptr;
   auto* base = reinterpret_cast<uint8_t*>(module);
   const auto* exports = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(base + directory->VirtualAddress);
   auto* functions = reinterpret_cast<DWORD*>(base + exports->AddressOfFunctions);

   DWORD index = DWORD(-1);
   if (IS_INTRESOURCE(name))
      index = DWORD(reinterpret_cast<uintptr_t>(name)) - exports->Base;
   else
   {
      const auto* names = reinterpret_cast<const DWORD*>(base + exports->AddressOfNames);
      const auto* ordinals = reinterpret_cast<const WORD*>(base + exports->AddressOfNameOrdinals);
      DWORD low = 0;
      DWORD high = exports->NumberOfNames;
      while (low < high)
      {
         const DWORD middle = (low + high) / 2;
         const int order = std::strcmp(name, reinterpret_cast<const char*>(base + names[middle]));
         if (order == 0)
         {
            index = ordinals[middle];
            break;
         }
         if (order < 0)
            high = middle;
         else
            low = middle + 1;
      }
   }
   return index < exports->NumberOfFunctions && functions[index] ? &functions[index] : nullptr;
}
} // namespace

void SetSelf(HMODULE module)
{
   self = module;
}

std::filesystem::path GetPath(HMODULE module)
{
   std::wstring path(MAX_PATH, L'\0');
   while (true)
   {
      const DWORD length = GetModuleFileNameW(module, path.data(), DWORD(path.size()));
      if (length == 0)
         return {};
      if (length < path.size())
      {
         path.resize(length);
         return path;
      }
      path.resize(path.size() * 2);
   }
}

HMODULE GetSelf()
{
   return self;
}

std::filesystem::path GetSelfDirectory()
{
   return GetPath(self).parent_path();
}

std::filesystem::path GetSystemPath(std::wstring_view name)
{
   wchar_t system_directory[MAX_PATH];
   const UINT length = GetSystemDirectoryW(system_directory, MAX_PATH);
   return std::filesystem::path(std::wstring_view(system_directory, length)) / name;
}

HMODULE FindSystemModule(std::wstring_view name)
{
   return GetModuleHandleW(GetSystemPath(name).c_str());
}

ExportLookup LookupExport(HMODULE module, const char* name)
{
   const DWORD* entry = FindExportEntry(module, name);
   if (!entry)
      return {};
   const auto* base = reinterpret_cast<const uint8_t*>(module);
   const IMAGE_DATA_DIRECTORY& directory = *FindExportDirectory(module);
   const DWORD rva = *entry;
   // A forwarder: the address is a "Dll.Export" (or "Dll.#Ordinal") string inside the export directory
   if (rva >= directory.VirtualAddress && rva < directory.VirtualAddress + directory.Size)
   {
      const std::string_view forwarder = reinterpret_cast<const char*>(base + rva);
      const size_t dot = forwarder.rfind('.');
      if (dot == std::string_view::npos)
         return {};
      const std::string dll = std::string(forwarder.substr(0, dot)) + ".dll";
      const std::string target = std::string(forwarder.substr(dot + 1));
      // Loading it here could deadlock under the loader lock: the hook waits for the dll's own load
      HMODULE forwarded = GetModuleHandleA(dll.c_str());
      if (!forwarded)
         return {.address = nullptr, .waits_for_dll = true};
      if (target.starts_with('#'))
      {
         unsigned int ordinal = 0;
         const char* digits = target.data() + 1;
         const auto parsed = std::from_chars(digits, target.data() + target.size(), ordinal);
         if (parsed.ec != std::errc() || ordinal > 0xFFFF)
            return {};
         return LookupExport(forwarded, MAKEINTRESOURCEA(ordinal));
      }
      return LookupExport(forwarded, target.c_str());
   }
   return {.address = const_cast<uint8_t*>(base + rva), .waits_for_dll = false};
}

void* FindExport(HMODULE module, const char* name)
{
   return LookupExport(module, name).address;
}

bool HasExport(HMODULE module, const char* name)
{
   return FindExportEntry(module, name) != nullptr;
}

bool RemoveExports(HMODULE module, std::span<const char* const> names)
{
   std::vector<DWORD*> entries;
   for (const char* name : names)
   {
      if (DWORD* entry = FindExportEntry(module, name))
         entries.push_back(entry);
   }
   if (entries.empty())
      return true;
   const auto [first, last] = std::ranges::minmax(entries);
   const size_t size = (last + 1 - first) * sizeof(DWORD);
   DWORD protection = 0;
   if (!VirtualProtect(first, size, PAGE_READWRITE, &protection))
      return false;
   for (DWORD* entry : entries)
      *entry = 0;
   VirtualProtect(first, size, protection, &protection);
   return true;
}

void* LoadSystemExport(std::wstring_view dll, const char* name)
{
   // Even if loaded: waits for a thread still loading it
   HMODULE module = LoadLibraryW(GetSystemPath(dll).c_str());
   if (!module)
   {
      const DWORD error = GetLastError();
      Log::Error("Core: the system's {} didn't load, error {}", Utils::Strings::ToUtf8(dll), error);
      return nullptr;
   }
   // OptiScaler's hook loads the system's vulkan-1.dll, but returns the first loaded dll of that name
   if (module == GetSelf())
      module = FindSystemModule(dll);
   if (!module || module == GetSelf())
   {
      Log::Error("Core: the system's {} is Luma itself", Utils::Strings::ToUtf8(dll));
      return nullptr;
   }
   // Loads what the export forwards to (Wine's winevulkan.dll). The result isn't used, it can be a hook's.
   GetProcAddress(module, name);
   return FindExport(module, name);
}

std::string GetName(const void* address)
{
   HMODULE module = nullptr;
   if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCWSTR>(address), &module))
      return "?";
   return Utils::Strings::ToUtf8(GetPath(module).filename());
}

bool IsSystemModule(HMODULE module)
{
   if (!module)
      return false;
   const std::filesystem::path directory = GetPath(module).parent_path();
   wchar_t system_directory[MAX_PATH];
   UINT length = GetSystemDirectoryW(system_directory, MAX_PATH);
   if (Utils::Strings::EqualsIgnoreCase(directory.native(), std::wstring_view(system_directory, length)))
      return true;
   // A 32-bit process loads its system dlls from SysWOW64, while GetSystemDirectory says System32
   length = GetSystemWow64DirectoryW(system_directory, MAX_PATH);
   return length != 0 && Utils::Strings::EqualsIgnoreCase(directory.native(), std::wstring_view(system_directory, length));
}

bool IsInSystemModule(const void* address)
{
   HMODULE module = nullptr;
   if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCWSTR>(address), &module))
      return false;
   return IsSystemModule(module);
}

bool IsLoaderLockHeld()
{
   // PEB::LoaderLock, at the same place since Windows XP
#ifdef _WIN64
   constexpr size_t LOADER_LOCK_OFFSET = 0x110;
#else
   constexpr size_t LOADER_LOCK_OFFSET = 0xA0;
#endif
   const auto* peb = reinterpret_cast<const uint8_t*>(NtCurrentTeb()->ProcessEnvironmentBlock);
   const auto* lock = *reinterpret_cast<const RTL_CRITICAL_SECTION* const*>(peb + LOADER_LOCK_OFFSET);
   return lock && lock->OwningThread == reinterpret_cast<HANDLE>(uintptr_t(GetCurrentThreadId()));
}

void Pin()
{
   if (pinned.exchange(true))
      return;
   HMODULE module = nullptr;
   GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, reinterpret_cast<LPCWSTR>(&FindSelf), &module);
   Log::Info("Core: Luma's dll stays loaded until the process exits");
}
} // namespace Modules
} // namespace System
} // namespace Luma
