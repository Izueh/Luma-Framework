#include "Profile/StackWalk.hpp"

#include <Windows.h>
#include <TlHelp32.h>

#include <algorithm>
#include <array>
#include <format>
#include <string_view>

#include "Utils/Strings.hpp"

namespace Luma {
namespace Profile {
namespace StackWalk {
namespace {

constexpr std::array SYSTEM_MODULES = {
   std::string_view("ntdll.dll"),
   std::string_view("kernelbase.dll"),
   std::string_view("kernel32.dll"),
   std::string_view("win32u.dll"),
   std::string_view("user32.dll"),
   std::string_view("ucrtbase.dll"),
   std::string_view("msvcp140.dll"),
   std::string_view("vcruntime140.dll"),
   std::string_view("vcruntime140_1.dll"),
};

constexpr std::array WAIT_FUNCTIONS = {
   std::string_view("NtWaitForSingleObject"),
   std::string_view("NtWaitForMultipleObjects"),
   std::string_view("NtWaitForAlertByThreadId"),
   std::string_view("NtWaitForKeyedEvent"),
   std::string_view("NtWaitForWorkViaWorkerFactory"),
   std::string_view("NtSignalAndWaitForSingleObject"),
   std::string_view("NtDelayExecution"),
   std::string_view("NtRemoveIoCompletion"),
   std::string_view("NtRemoveIoCompletionEx"),
   std::string_view("NtReadFile"),
   std::string_view("NtWriteFile"),
   std::string_view("NtCreateFile"),
   std::string_view("NtOpenFile"),
   std::string_view("NtQueryAttributesFile"),
   std::string_view("NtQueryFullAttributesFile"),
   std::string_view("NtDeviceIoControlFile"),
   std::string_view("NtFsControlFile"),
   std::string_view("NtFlushBuffersFile"),
   std::string_view("NtYieldExecution"),
   std::string_view("NtUserMsgWaitForMultipleObjectsEx"),
   std::string_view("NtUserGetMessage"),
   std::string_view("NtUserWaitMessage"),
   std::string_view("NtGdiDdDDIWaitForSynchronizationObjectFromCpu"),
};

using NtQueryInformationThreadFunction = LONG(NTAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);

struct ThreadBasicInformation
{
   LONG exit_status;
   PVOID teb;

   struct
   {
      HANDLE process;
      HANDLE thread;
   } client_id;

   KAFFINITY affinity;
   LONG priority;
   LONG base_priority;
};

#ifdef _WIN64
struct ExceptionDirectory
{
   const void* functions = nullptr;
   uint32_t count = 0;
};

ExceptionDirectory ReadExceptionDirectory(uint64_t base)
{
   __try
   {
      const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
      if (dos->e_magic != IMAGE_DOS_SIGNATURE)
         return {};
      const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
      if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR_MAGIC)
         return {};
      const IMAGE_DATA_DIRECTORY& directory = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
      if (directory.VirtualAddress == 0 || directory.Size < sizeof(RUNTIME_FUNCTION))
         return {};
      return {reinterpret_cast<const void*>(base + directory.VirtualAddress), uint32_t(directory.Size / sizeof(RUNTIME_FUNCTION))};
   }
   __except (EXCEPTION_EXECUTE_HANDLER)
   {
      return {};
   }
}

#endif
const Module* FindModule(const ModuleTable& table, uint64_t address)
{
   const std::vector<Module>& modules = table.modules;
   size_t low = 0;
   size_t high = modules.size();
   while (low < high)
   {
      const size_t middle = (low + high) / 2;
      if (modules[middle].base <= address)
         low = middle + 1;
      else
         high = middle;
   }
   if (low == 0)
      return nullptr;
   const Module& module = modules[low - 1];
   return address - module.base < module.size ? &module : nullptr;
}

#ifdef _WIN64
// Guarded with SEH: a DLL may unload between Refresh() and Resolve()
const RUNTIME_FUNCTION* FindFunctionSafe(const void* functions_ptr, uint32_t function_count, uint64_t module_base, uint64_t address)
{
   __try
   {
      const auto* functions = static_cast<const RUNTIME_FUNCTION*>(functions_ptr);
      const DWORD rva = DWORD(address - module_base);
      size_t low = 0;
      size_t high = function_count;
      while (low < high)
      {
         const size_t middle = (low + high) / 2;
         const RUNTIME_FUNCTION& function = functions[middle];
         if (rva < function.BeginAddress)
            high = middle;
         else if (rva >= function.EndAddress)
            low = middle + 1;
         else
            return &function;
      }
      return nullptr;
   }
   __except (EXCEPTION_EXECUTE_HANDLER)
   {
      return nullptr;
   }
}

const RUNTIME_FUNCTION* FindFunction(const Module& module, uint64_t address)
{
   return module.functions ? FindFunctionSafe(module.functions, module.function_count, module.base, address) : nullptr;
}

// Follows UNWIND_CHAIN_INFO from cold chunks back to the primary function entry
uint32_t GetFunctionStart(uint64_t base, const RUNTIME_FUNCTION* function)
{
   constexpr uint8_t UNWIND_CHAIN_INFO = 0x4;
   const RUNTIME_FUNCTION* const entry = function;
   __try
   {
      for (int i = 0; i < 32; i++)
      {
         const auto* info = reinterpret_cast<const uint8_t*>(base + function->UnwindData);
         if (((info[0] >> 3) & UNWIND_CHAIN_INFO) == 0)
            break;
         const uint32_t codes = (uint32_t(info[2]) + 1) & ~1u;
         function = reinterpret_cast<const RUNTIME_FUNCTION*>(info + 4 + codes * 2);
      }
      return function->BeginAddress;
   }
   __except (EXCEPTION_EXECUTE_HANDLER)
   {
      return entry->BeginAddress;
   }
}

#endif
// Runs while target thread is suspended: no locks, no heap allocations
uint32_t Walk(CONTEXT& context, const NT_TIB* tib, uint64_t* frames, uint32_t max_frames, const ModuleTable& table)
{
   uint32_t depth = 0;
   __try
   {
      const uint64_t stack_base = uint64_t(tib->StackBase);
      const uint64_t stack_limit = uint64_t(tib->StackLimit);
      while (depth < max_frames)
      {
#ifdef _WIN64
         const uint64_t pc = context.Rip;
         const uint64_t sp = context.Rsp;
         if (pc < 0x10000 || sp < stack_limit || sp >= stack_base)
            break;
         frames[depth++] = pc;
         const Module* module = FindModule(table, pc);
         if (!module)
            break;
         if (const RUNTIME_FUNCTION* function = FindFunction(*module, pc))
         {
            PVOID handler_data = nullptr;
            DWORD64 establisher_frame = 0;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, module->base, pc, const_cast<RUNTIME_FUNCTION*>(function), &context, &handler_data,
               &establisher_frame, nullptr);
         }
         else
         {
            context.Rip = *reinterpret_cast<const uint64_t*>(sp);
            context.Rsp = sp + 8;
         }
         if (context.Rsp <= sp)
            break;
#else
         // x86 has no x64 unwind table. Follow only increasing, in-stack EBP links.
         if (!FindModule(table, context.Eip))
            break;
         frames[depth++] = context.Eip;
         if (context.Ebp < std::max<uint64_t>(stack_limit, context.Esp) || context.Ebp > stack_base - 8)
            break;
         const auto* frame = reinterpret_cast<const DWORD*>(context.Ebp);
         context.Esp = context.Ebp + 8;
         context.Eip = frame[1];
         context.Ebp = frame[0];
#endif
      }
   }
   __except (EXCEPTION_EXECUTE_HANDLER)
   {
   }
   return depth;
}

void ReadExports(Module& module)
{
   module.exports_read = true;
   HMODULE pinned = nullptr;
   if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(module.base), &pinned) || uint64_t(pinned) != module.base)
   {
      if (pinned)
         FreeLibrary(pinned);
      return;
   }
   const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(module.base);
   const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(module.base + dos->e_lfanew);
   const IMAGE_DATA_DIRECTORY& directory = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
   if (directory.VirtualAddress != 0 && directory.Size != 0)
   {
      const auto* exports = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(module.base + directory.VirtualAddress);
      const auto* functions = reinterpret_cast<const DWORD*>(module.base + exports->AddressOfFunctions);
      const auto* names = reinterpret_cast<const DWORD*>(module.base + exports->AddressOfNames);
      const auto* ordinals = reinterpret_cast<const WORD*>(module.base + exports->AddressOfNameOrdinals);
      module.exports.reserve(exports->NumberOfNames);
      for (DWORD i = 0; i < exports->NumberOfNames; i++)
      {
         if (ordinals[i] >= exports->NumberOfFunctions)
            continue;
         const DWORD rva = functions[ordinals[i]];
         if (rva >= directory.VirtualAddress && rva < directory.VirtualAddress + directory.Size)
            continue;
         module.exports.emplace_back(rva, reinterpret_cast<const char*>(module.base + names[i]));
      }
      std::ranges::sort(module.exports);
   }
   FreeLibrary(pinned);
}

const std::string* FindExport(Module& module, uint32_t rva)
{
   if (!module.exports_read)
      ReadExports(module);
   const auto it = std::ranges::lower_bound(module.exports, rva, {}, &std::pair<uint32_t, std::string>::first);
   return it != module.exports.end() && it->first == rva ? &it->second : nullptr;
}

constexpr uint32_t MAX_LEAF_DISTANCE = 0x40;

const std::pair<uint32_t, std::string>* FindExportBefore(Module& module, uint32_t rva)
{
   if (!module.exports_read)
      ReadExports(module);
   const auto it = std::ranges::upper_bound(module.exports, rva, {}, &std::pair<uint32_t, std::string>::first);
   if (it == module.exports.begin())
      return nullptr;
   const auto& found = *std::prev(it);
   return rva - found.first <= MAX_LEAF_DISTANCE ? &found : nullptr;
}

const std::string* GetExportName(Module& module, const Function& function, uint32_t& offset)
{
   offset = 0;
   if (function.known)
      return FindExport(module, function.start);
   const auto* found = FindExportBefore(module, function.start);
   if (!found)
      return nullptr;
   offset = function.start - found->first;
   return &found->second;
}
} // namespace

bool Refresh(ModuleTable& table)
{
   std::vector<Module> modules;
   HANDLE snapshot = INVALID_HANDLE_VALUE;
   for (int attempt = 0; attempt < 4 && snapshot == INVALID_HANDLE_VALUE; attempt++)
      snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, 0);
   if (snapshot == INVALID_HANDLE_VALUE)
      return false;
   MODULEENTRY32W entry = {.dwSize = sizeof(entry)};
   for (BOOL more = Module32FirstW(snapshot, &entry); more; more = Module32NextW(snapshot, &entry))
   {
      Module& module = modules.emplace_back();
      module.base = uint64_t(entry.modBaseAddr);
      module.size = entry.modBaseSize;
      module.name = Utils::Strings::ToUtf8(entry.szModule);
   }
   CloseHandle(snapshot);
   std::ranges::sort(modules, {}, &Module::base);

   const bool same = std::ranges::equal(modules, table.modules, [](const Module& a, const Module& b) { return a.base == b.base && a.size == b.size; });
   if (same)
      return false;
   for (Module& module : modules)
   {
#ifdef _WIN64
      const ExceptionDirectory directory = ReadExceptionDirectory(module.base);
      module.functions = directory.functions;
      module.function_count = directory.count;
#endif
      std::string lower = module.name;
      std::ranges::transform(lower, lower.begin(), [](char c) { return char(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c); });
      module.system = std::ranges::find(SYSTEM_MODULES, std::string_view(lower)) != SYSTEM_MODULES.end();
      const auto old = std::ranges::find_if(table.modules, [&](const Module& m) { return m.base == module.base && m.size == module.size; });
      if (old != table.modules.end() && old->exports_read)
      {
         module.exports_read = true;
         module.exports = std::move(old->exports);
      }
   }
   table.modules = std::move(modules);
   table.generation++;
   return true;
}

const void* GetThreadBlock(void* thread)
{
   static const auto query = reinterpret_cast<NtQueryInformationThreadFunction>(
      reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationThread")));
   ThreadBasicInformation information = {};
   if (!query || query(thread, 0, &information, sizeof(information), nullptr) < 0)
      return nullptr;
   return information.teb;
}

uint32_t Capture(void* thread, const void* thread_block, std::span<uint64_t> frames, const ModuleTable& table)
{
   if (!thread_block || frames.empty() || SuspendThread(thread) == DWORD(-1))
      return 0;
   CONTEXT context = {};
   context.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
   uint32_t depth = 0;
   if (GetThreadContext(thread, &context))
      depth = Walk(context, static_cast<const NT_TIB*>(thread_block), frames.data(), uint32_t(frames.size()), table);
   ResumeThread(thread);
   return depth;
}

Function Resolve(const ModuleTable& table, uint64_t address, bool return_address)
{
   const uint64_t lookup = return_address ? address - 1 : address;
   const Module* module = FindModule(table, lookup);
   if (!module)
      return {.address = address};
   Function function = {.module = int32_t(module - table.modules.data())};
#ifdef _WIN64
   if (const RUNTIME_FUNCTION* entry = FindFunction(*module, lookup))
   {
      function.start = GetFunctionStart(module->base, entry);
      function.known = true;
   }
   else
#endif
      function.start = uint32_t(address - module->base);
   return function;
}

std::string Describe(ModuleTable& table, const Function& function)
{
   if (function.module < 0 || size_t(function.module) >= table.modules.size())
      return std::format("0x{:X}", function.address);
   Module& module = table.modules[size_t(function.module)];
   uint32_t offset = 0;
   if (const std::string* name = GetExportName(module, function, offset))
      return offset ? std::format("{}!{}+0x{:X}", module.name, *name, offset) : std::format("{}!{}", module.name, *name);
   return std::format("{}+0x{:X}", module.name, function.start);
}

std::string DescribeAddress(ModuleTable& table, uint64_t address, bool return_address)
{
   const Function function = Resolve(table, address, return_address);
   if (function.module < 0 || !function.known)
      return Describe(table, function);
   const uint64_t rva = address - table.modules[size_t(function.module)].base;
   // PGO/LTCG split cold chunks can live before the primary function entry
   if (rva < function.start)
      return std::format("{}-0x{:X}", Describe(table, function), function.start - rva);
   const uint64_t offset = rva - function.start;
   return offset ? std::format("{}+0x{:X}", Describe(table, function), offset) : Describe(table, function);
}

bool IsWait(ModuleTable& table, const Function& function)
{
   if (function.module < 0 || size_t(function.module) >= table.modules.size())
      return false;
   Module& module = table.modules[size_t(function.module)];
   if (!module.system)
      return false;
   uint32_t offset = 0;
   const std::string* name = GetExportName(module, function, offset);
   if (!name)
      return false;
   std::string_view export_name = *name;
   if (export_name.starts_with("Zw") || export_name.starts_with("Nt"))
      export_name.remove_prefix(2);
   else
      return false;
   return std::ranges::any_of(WAIT_FUNCTIONS, [&](std::string_view wait) { return wait.substr(2) == export_name; });
}
} // namespace StackWalk
} // namespace Profile
} // namespace Luma
