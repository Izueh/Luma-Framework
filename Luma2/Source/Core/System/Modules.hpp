#pragma once

#include <filesystem>
#include <span>
#include <string>
#include <string_view>

#include <Windows.h>

namespace Luma {
namespace System {
namespace Modules {

struct ExportLookup
{
   void* address = nullptr;
   bool waits_for_dll = false;
};

void SetSelf(HMODULE module);
std::filesystem::path GetPath(HMODULE module);
std::filesystem::path GetSelfDirectory();
// Luma's dll, null (the executable) before SetSelf
HMODULE GetSelf();

std::filesystem::path GetSystemPath(std::wstring_view name);
// If it's loaded. Never a dll of the same name elsewhere, like Luma's own proxy.
HMODULE FindSystemModule(std::wstring_view name);

// Reads the export table to avoid GetProcAddress hooks looping through Luma's proxy (RenderDoc).
// Loader-lock safe; name may be a MAKEINTRESOURCEA ordinal. Unloaded forwarders return null with waits_for_dll; no DLL is loaded.
ExportLookup LookupExport(HMODULE module, const char* name);
void* FindExport(HMODULE module, const char* name);
// Counts forwarders, wherever they lead. `module` can be a file mapped as an image.
bool HasExport(HMODULE module, const char* name);
// Hides them from GetProcAddress. False if the table can't be written.
bool RemoveExports(HMODULE module, std::span<const char* const> names);
// The system's function behind Luma's export, null if none. Loads the dll and keeps a reference. Takes the loader lock.
void* LoadSystemExport(std::wstring_view dll, const char* name);

// File name of the module containing an address, "?" if none. Takes the loader lock.
std::string GetName(const void* address);
// A dll of the system directory (System32, or SysWOW64 for a 32-bit process). Takes the loader lock.
bool IsSystemModule(HMODULE module);
// Whether the address is in a dll of the system directory (an import stub's destination, never a hooker's). Takes the loader lock.
bool IsInSystemModule(const void* address);
bool IsLoaderLockHeld();

// Keeps Luma's DLL loaded until process exit.
void Pin();
} // namespace Modules
} // namespace System
} // namespace Luma
