#include "Engine/UE/DiaphragmDof.hpp"

#include "Engine/UE/ConsoleManager.hpp"
#include "Hooks/HookManager.hpp"
#include "Log/Log.hpp"
#include "Settings/SettingsRegistry.hpp"
#include "System/MemoryScan.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <format>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string_view>
#include <vector>
#if defined(_M_X64)
#include <Zydis/Zydis.h>
#endif

namespace Luma {
namespace Engine {
namespace UE {
namespace DiaphragmDof {
namespace {

// Constants
#if defined(_M_X64)
constexpr std::wstring_view CVAR_PREFIX = L"r.DOF.";
// Read by AddPasses in every version. The first one is only read there.
constexpr std::array<std::wstring_view, 7> CVAR_NAMES = {
   L"r.DOF.Recombine.Quality",
   L"r.DOF.Recombine.MinFullresBlurRadius",
   L"r.DOF.Scatter.MaxSpriteRatio",
   L"r.DOF.Scatter.ForegroundCompositing",
   L"r.DOF.Gather.AccumulatorQuality",
   L"r.DOF.Gather.RingCount",
   L"r.DOF.TemporalAAQuality",
};
constexpr size_t MIN_CVARS = 4;
// TAutoConsoleVariable: virtual table, IConsoleObject*, then the TConsoleVariableData* that GetValueOnRenderThread() reads
constexpr uint32_t CVAR_DATA_OFFSET = 0x10;
constexpr int64_t MIN_VIEW_OFFSET = 0x100;
constexpr int64_t MAX_VIEW_OFFSET = 0x8000;
// FPostprocessContext: command list, graph, then the view
constexpr uint32_t CONTEXT_VIEW_OFFSET = 0x10;
// From the stack pointer at the function's entry: return address, home space and the 5th parameter come before it
constexpr int64_t SIXTH_PARAMETER_OFFSET = 0x30;

// EPrimaryScreenPercentageMethod
constexpr int32_t SPATIAL_UPSCALE = 0;
constexpr int32_t TEMPORAL_UPSCALE = 1;
#endif

// Types
#if defined(_M_X64)
struct Section
{
   uint32_t begin = 0;
   uint32_t size = 0;
   bool executable = false;
   bool writable = false;
};

// Offsets are from the image's base
struct Module
{
   const uint8_t* base = nullptr;
   uint32_t size = 0;
   std::vector<Section> sections;
   std::span<const RUNTIME_FUNCTION> functions;
};

struct Target
{
   uint32_t function = 0;
   uint32_t view_offset = 0; // FSceneView::PrimaryScreenPercentageMethod
   bool has_context = false; // The first parameter is a FPostprocessContext (before 4.23), the third is the view otherwise
   std::string_view error; // Why "function" is 0
   bool is_modified = false; // Found, but not with Epic's parameters
};

struct Value
{
   enum class Kind : uint8_t
   {
      Unknown,
      View,
      Context, // FPostprocessContext
      Constant,
   };

   Kind kind = Kind::Unknown;
   int64_t constant = 0;
};

// Hides TAAU for the scope
class SpatialUpscaleScope
{
public:
   explicit SpatialUpscaleScope(int32_t* method_) : method(method_)
   {
      if (method)
         *method = SPATIAL_UPSCALE;
   }

   ~SpatialUpscaleScope()
   {
      if (method)
         *method = TEMPORAL_UPSCALE;
   }

   SpatialUpscaleScope(const SpatialUpscaleScope&) = delete;
   SpatialUpscaleScope& operator=(const SpatialUpscaleScope&) = delete;

private:
   int32_t* method;
};

struct FunctionUse
{
   std::map<uint32_t, uint32_t> view_compares; // The `View.Member == 1` compares, by the member's offset
   bool has_frame = false; // Whether the parameters on the stack could be followed
   bool has_extra_parameters = false; // More than five
};

// 4.23+: FRDGTextureRef AddPasses(FRDGBuilder&, const FSceneTextureParameters&, const FViewInfo&, FRDGTextureRef, separate translucency)
// Before: bool WireSceneColorPasses(FPostprocessContext&, velocity, separate translucency)
using AddPassesFn = void* (*)(void*, void*, void*, void*, void*);
#endif

// State
std::once_flag install_once;
std::mutex status_mutex;
std::string status = "Not run";
std::atomic<bool> is_hooked = false;
std::atomic<bool> is_hiding_taau = false; // In the last call
#if defined(_M_X64)
AddPassesFn original_add_passes = nullptr;
uint32_t view_method_offset = 0;
bool uses_context = false; // Before 4.23
#endif

// Helpers
void SetStatus(std::string text, bool warn = false)
{
   if (warn)
      Log::Warning("UE::DiaphragmDOF: {}", text);
   else
      Log::Info("UE::DiaphragmDOF: {}", text);
   std::scoped_lock lock(status_mutex);
   status = std::move(text);
}

#if defined(_M_X64)
bool ReadModule(const uint8_t* base, Module& out)
{
   if (!System::Memory::IsReadable(base, sizeof(IMAGE_DOS_HEADER)))
      return false;
   const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
   if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew < 0 || dos->e_lfanew > 1024 * 1024)
      return false;
   const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
   if (!System::Memory::IsReadable(nt, sizeof(*nt)) || nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC)
      return false;
   out.base = base;
   out.size = nt->OptionalHeader.SizeOfImage;
   const auto* headers = IMAGE_FIRST_SECTION(nt);
   if (!System::Memory::IsReadable(headers, sizeof(*headers) * nt->FileHeader.NumberOfSections))
      return false;
   for (const auto& header : std::span(headers, nt->FileHeader.NumberOfSections))
   {
      if (header.VirtualAddress >= out.size)
         continue;
      const uint32_t size = (std::min)(uint32_t(header.Misc.VirtualSize), uint32_t(out.size - header.VirtualAddress));
      if (System::Memory::IsReadable(base + header.VirtualAddress, size))
         out.sections.push_back({header.VirtualAddress, size, (header.Characteristics & IMAGE_SCN_MEM_EXECUTE) != 0, (header.Characteristics & IMAGE_SCN_MEM_WRITE) != 0});
   }
   const auto& directory = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
   if (!directory.VirtualAddress || directory.VirtualAddress >= out.size || directory.Size > out.size - directory.VirtualAddress ||
      !System::Memory::IsReadable(base + directory.VirtualAddress, directory.Size))
      return false;
   out.functions = {reinterpret_cast<const RUNTIME_FUNCTION*>(base + directory.VirtualAddress), directory.Size / sizeof(RUNTIME_FUNCTION)};
   return true;
}

const Section* FindSection(const Module& module, uint32_t offset)
{
   const auto it = std::ranges::find_if(module.sections, [&](const Section& section) { return offset >= section.begin && offset - section.begin < section.size; });
   return it != module.sections.end() ? &*it : nullptr;
}

const RUNTIME_FUNCTION* FindFragment(const Module& module, uint32_t offset)
{
   auto it = std::ranges::upper_bound(module.functions, offset, {}, [](const RUNTIME_FUNCTION& function) { return uint32_t(function.BeginAddress); });
   if (it == module.functions.begin())
      return nullptr;
   --it;
   return offset < it->EndAddress ? &*it : nullptr;
}

// The start of the function a fragment belongs to, 0 if invalid
uint32_t GetFunctionStart(const Module& module, RUNTIME_FUNCTION fragment)
{
   for (int depth = 0; depth < 32; ++depth)
   {
      const uint32_t info = fragment.UnwindData;
      const Section* const section = FindSection(module, info);
      if (!section || section->begin + section->size - info < 4)
         return 0;
      const uint8_t* const unwind = module.base + info;
      if (((unwind[0] >> 3) & UNW_FLAG_CHAININFO) == 0)
         return fragment.BeginAddress;
      const uint32_t parent = info + 4 + ((unwind[2] + 1u) & ~1u) * 2;
      if (parent - section->begin > section->size || section->size - (parent - section->begin) < sizeof(fragment))
         return 0;
      std::memcpy(&fragment, module.base + parent, sizeof(fragment));
   }
   return 0;
}

// Each string's offset, with its index in CVAR_NAMES
std::map<uint32_t, size_t> FindNames(const Module& module)
{
   std::map<uint32_t, size_t> names;
   const std::boyer_moore_horspool_searcher searcher(reinterpret_cast<const char*>(CVAR_PREFIX.data()), reinterpret_cast<const char*>(CVAR_PREFIX.data() + CVAR_PREFIX.size()));
   for (const Section& section : module.sections)
   {
      if (section.executable)
         continue;
      const char* const end = reinterpret_cast<const char*>(module.base + section.begin + section.size);
      for (const char* at = end - section.size; (at = std::search(at, end, searcher)) != end; ++at)
         for (size_t i = 0; i < CVAR_NAMES.size(); ++i)
         {
            const size_t bytes = (CVAR_NAMES[i].size() + 1) * sizeof(wchar_t); // The literals are null terminated
            if (size_t(end - at) >= bytes && std::memcmp(at, CVAR_NAMES[i].data(), bytes) == 0)
               names.emplace(uint32_t(reinterpret_cast<const uint8_t*>(at) - module.base), i);
         }
   }
   return names;
}

// Calls `found(offset of the reference, target)` for everything in the code that could be a rip relative reference to a target
template <typename Fn>
void FindReferences(const Module& module, const std::map<uint32_t, size_t>& targets, Fn&& found)
{
   if (targets.empty())
      return;
   const uint32_t first = targets.begin()->first;
   const uint32_t range = targets.rbegin()->first - first;
   for (const Section& section : module.sections)
   {
      if (!section.executable || section.size < sizeof(int32_t))
         continue;
      const uint32_t end = section.begin + section.size - uint32_t(sizeof(int32_t));
      for (uint32_t at = section.begin; at <= end; ++at)
      {
         uint32_t displacement;
         std::memcpy(&displacement, module.base + at, sizeof(displacement));
         const uint32_t target = at + uint32_t(sizeof(displacement)) + displacement;
         if (target - first <= range)
            if (const auto it = targets.find(target); it != targets.end())
               found(at, *it);
      }
   }
}

// Calls `visit(offset, instruction, operands)` for a range's instructions
template <typename Fn>
void Decode(const Module& module, uint32_t begin, uint32_t end, Fn&& visit)
{
   static const ZydisDecoder decoder = [] {
      ZydisDecoder result;
      ZydisDecoderInit(&result, ZYDIS_MACHINE_MODE_LONG_64, ZYDIS_STACK_WIDTH_64);
      return result;
   }();
   const Section* const section = FindSection(module, begin);
   if (!section || !section->executable || end < begin || end - section->begin > section->size)
      return;
   ZydisDecodedInstruction info;
   std::array<ZydisDecodedOperand, ZYDIS_MAX_OPERAND_COUNT> operands;
   for (uint32_t at = begin; at < end;)
   {
      if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(&decoder, module.base + at, end - at, &info, operands.data())))
      {
         ++at;
         continue;
      }
      visit(at, info, operands);
      at += info.length;
   }
}

// The globals only one console variable's registration uses, with its index in CVAR_NAMES
std::map<uint32_t, size_t> FindVariables(const Module& module, const std::map<uint32_t, size_t>& names, std::set<uint32_t>& registrations)
{
   std::map<uint32_t, std::set<size_t>> users;
   FindReferences(module, names, [&](uint32_t at, const std::pair<const uint32_t, size_t>& name) {
      const RUNTIME_FUNCTION* const fragment = FindFragment(module, at);
      if (!fragment || !registrations.insert(GetFunctionStart(module, *fragment)).second)
         return;
      Decode(module, fragment->BeginAddress, fragment->EndAddress, [&](uint32_t address, const ZydisDecodedInstruction& info, const auto& operands) {
         for (size_t i = 0; i < info.operand_count_visible; ++i)
         {
            if (operands[i].type != ZYDIS_OPERAND_TYPE_MEMORY || operands[i].mem.base != ZYDIS_REGISTER_RIP)
               continue;
            const uint32_t global = address + info.length + uint32_t(operands[i].mem.disp.value);
            const Section* const section = FindSection(module, global);
            if (!section || !section->writable)
               continue;
            users[global].insert(name.second);
            // The variable itself, for a constructor that isn't inlined
            if (info.mnemonic == ZYDIS_MNEMONIC_LEA)
               users[global + CVAR_DATA_OFFSET].insert(name.second);
         }
      });
   });
   std::map<uint32_t, size_t> variables;
   for (const auto& [global, indices] : users)
      if (indices.size() == 1)
         variables.emplace(global, *indices.begin());
   return variables;
}

int GetRegisterIndex(ZydisRegister reg)
{
   const ZydisRegister full = ZydisRegisterGetLargestEnclosing(ZYDIS_MACHINE_MODE_LONG_64, reg);
   return full >= ZYDIS_REGISTER_RAX && full <= ZYDIS_REGISTER_R15 ? int(full - ZYDIS_REGISTER_RAX) : -1;
}

// Follows the view from its parameter, through registers and the stack
FunctionUse ReadFunction(const Module& module, uint32_t function, bool has_context)
{
   FunctionUse use;
   std::array<Value, 16> registers;
   std::map<std::pair<int, int64_t>, Value> stack;
   registers[size_t(GetRegisterIndex(has_context ? ZYDIS_REGISTER_RCX : ZYDIS_REGISTER_R8))] = {has_context ? Value::Kind::Context : Value::Kind::View};
   // The prologue's: from the stack pointer at entry
   int64_t rsp = 0;
   std::optional<int64_t> rax, rbp;
   const auto get_register = [&](ZydisRegister reg) {
      const int index = GetRegisterIndex(reg);
      return index >= 0 ? registers[size_t(index)] : Value{};
   };
   const auto is_stack = [](const ZydisDecodedOperand& operand) {
      return operand.type == ZYDIS_OPERAND_TYPE_MEMORY && operand.mem.index == ZYDIS_REGISTER_NONE &&
         (operand.mem.base == ZYDIS_REGISTER_RSP || operand.mem.base == ZYDIS_REGISTER_RBP);
   };
   const auto get_slot = [](const ZydisDecodedOperand& operand) { return std::pair(int(operand.mem.base), int64_t(operand.mem.disp.value)); };
   const auto get_value = [&](const ZydisDecodedOperand& operand) -> Value {
      if (operand.type == ZYDIS_OPERAND_TYPE_REGISTER)
         return get_register(operand.reg.value);
      if (operand.type == ZYDIS_OPERAND_TYPE_IMMEDIATE)
         return {Value::Kind::Constant, operand.imm.value.s};
      if (is_stack(operand))
         if (const auto it = stack.find(get_slot(operand)); it != stack.end())
            return it->second;
      if (operand.type == ZYDIS_OPERAND_TYPE_MEMORY && operand.size == 64 && operand.mem.index == ZYDIS_REGISTER_NONE && operand.mem.disp.value == CONTEXT_VIEW_OFFSET &&
         get_register(operand.mem.base).kind == Value::Kind::Context)
         return {Value::Kind::View};
      return {};
   };
   const auto get_frame_offset = [&](ZydisRegister reg) -> std::optional<int64_t> {
      return reg == ZYDIS_REGISTER_RSP ? rsp : reg == ZYDIS_REGISTER_RBP ? rbp
         : reg == ZYDIS_REGISTER_RAX                                     ? rax
                                                                         : std::nullopt;
   };
   // Up to the stack allocation, that rsp and rbp keep their values from
   const auto read_prologue = [&](const ZydisDecodedInstruction& info, const auto& operands) {
      const auto& destination = operands[0];
      const auto& source = operands[1];
      const bool writes_register = destination.type == ZYDIS_OPERAND_TYPE_REGISTER;
      if (info.mnemonic == ZYDIS_MNEMONIC_PUSH)
         rsp -= 8;
      else if (info.mnemonic == ZYDIS_MNEMONIC_SUB && writes_register && destination.reg.value == ZYDIS_REGISTER_RSP && source.type == ZYDIS_OPERAND_TYPE_IMMEDIATE)
      {
         rsp -= source.imm.value.s;
         use.has_frame = true;
      }
      else if (writes_register && (destination.reg.value == ZYDIS_REGISTER_RAX || destination.reg.value == ZYDIS_REGISTER_RBP))
      {
         std::optional<int64_t> offset;
         if (info.mnemonic == ZYDIS_MNEMONIC_MOV && source.type == ZYDIS_OPERAND_TYPE_REGISTER)
            offset = get_frame_offset(source.reg.value);
         else if (info.mnemonic == ZYDIS_MNEMONIC_LEA && source.mem.index == ZYDIS_REGISTER_NONE)
            if (offset = get_frame_offset(source.mem.base); offset)
               *offset += source.mem.disp.value;
         (destination.reg.value == ZYDIS_REGISTER_RAX ? rax : rbp) = offset;
      }
   };

   const auto visit = [&](uint32_t, const ZydisDecodedInstruction& info, const auto& operands) {
      if (!use.has_frame)
         read_prologue(info, operands);
      else
         for (size_t i = 0; i < info.operand_count_visible; ++i)
            if (is_stack(operands[i]))
               if (const auto offset = get_frame_offset(operands[i].mem.base); offset && *offset + operands[i].mem.disp.value >= SIXTH_PARAMETER_OFFSET)
                  use.has_extra_parameters = true;
      const auto& destination = operands[0];
      const auto& source = operands[1];
      Value result;
      switch (info.mnemonic)
      {
      case ZYDIS_MNEMONIC_CMP:
      {
         const Value value = get_value(source);
         if (destination.type == ZYDIS_OPERAND_TYPE_MEMORY && destination.size == 32 && destination.mem.index == ZYDIS_REGISTER_NONE &&
            get_register(destination.mem.base).kind == Value::Kind::View && value.kind == Value::Kind::Constant && value.constant == TEMPORAL_UPSCALE)
            ++use.view_compares[uint32_t(destination.mem.disp.value)];
         return;
      }
      case ZYDIS_MNEMONIC_MOV:
         result = get_value(source);
         break;
      case ZYDIS_MNEMONIC_XOR:
         if (destination.type == ZYDIS_OPERAND_TYPE_REGISTER && source.type == ZYDIS_OPERAND_TYPE_REGISTER && destination.reg.value == source.reg.value)
            result = {Value::Kind::Constant, 0};
         break;
      case ZYDIS_MNEMONIC_LEA:
         if (const Value base = get_register(source.mem.base); base.kind == Value::Kind::Constant && source.mem.index == ZYDIS_REGISTER_NONE)
            result = {Value::Kind::Constant, base.constant + source.mem.disp.value};
         break;
      default: break;
      }
      for (size_t i = 0; i < info.operand_count; ++i)
      {
         const auto& operand = operands[i];
         if ((operand.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) == 0)
            continue;
         if (operand.type == ZYDIS_OPERAND_TYPE_REGISTER)
         {
            if (const int index = GetRegisterIndex(operand.reg.value); index >= 0)
               registers[size_t(index)] = {};
         }
         else if (is_stack(operand))
            stack.erase(get_slot(operand));
      }
      // Partial writes don't set the whole value
      if (result.kind != Value::Kind::Unknown && (destination.size == 64 || (destination.size == 32 && result.kind == Value::Kind::Constant)))
      {
         if (destination.type == ZYDIS_OPERAND_TYPE_REGISTER)
         {
            if (const int index = GetRegisterIndex(destination.reg.value); index >= 0)
               registers[size_t(index)] = result;
         }
         else if (is_stack(destination))
            stack[get_slot(destination)] = result;
      }
      if (info.mnemonic == ZYDIS_MNEMONIC_CALL)
         for (const ZydisRegister reg : {ZYDIS_REGISTER_RAX, ZYDIS_REGISTER_RCX, ZYDIS_REGISTER_RDX, ZYDIS_REGISTER_R8, ZYDIS_REGISTER_R9, ZYDIS_REGISTER_R10, ZYDIS_REGISTER_R11})
            registers[size_t(GetRegisterIndex(reg))] = {};
   };
   for (const RUNTIME_FUNCTION* fragment = FindFragment(module, function); fragment && fragment != module.functions.data() + module.functions.size() && GetFunctionStart(module, *fragment) == function; ++fragment)
      Decode(module, fragment->BeginAddress, fragment->EndAddress, visit);
   return use;
}

Target ReadTarget(const Module& module, uint32_t function, bool has_context)
{
   FunctionUse use = ReadFunction(module, function, has_context);
   auto& compares = use.view_compares;
   std::erase_if(compares, [](const std::pair<const uint32_t, uint32_t>& compare) { return compare.second < 2 || compare.first < MIN_VIEW_OFFSET || compare.first > MAX_VIEW_OFFSET || compare.first % sizeof(int32_t) != 0; });
   // Slight out of focus support, and DOF's TAA pass
   if (compares.size() != 1 || compares.begin()->second != 2)
      return {.error = "TAAU checks not found"};
   if (!use.has_frame || use.has_extra_parameters)
      return {.error = use.has_frame ? "the function has extra parameters" : "the function's parameters are unknown", .is_modified = true};
   return {.function = function, .view_offset = compares.begin()->first, .has_context = has_context};
}

Target FindTarget(const uint8_t* base)
{
   Module module;
   if (!ReadModule(base, module))
      return {.error = "no function table"};
   const auto names = FindNames(module);
   if (names.empty())
      return {.error = "no r.DOF console variables"};
   std::set<uint32_t> registrations;
   const auto variables = FindVariables(module, names, registrations);

   std::map<uint32_t, std::set<size_t>> readers;
   FindReferences(module, variables, [&](uint32_t at, const std::pair<const uint32_t, size_t>& variable) {
      const RUNTIME_FUNCTION* const fragment = FindFragment(module, at);
      if (const uint32_t function = fragment ? GetFunctionStart(module, *fragment) : 0; function && !registrations.contains(function))
         readers[function].insert(variable.second);
   });
   std::erase_if(readers, [](const auto& reader) { return reader.second.size() < MIN_CVARS || !reader.second.contains(0); });
   if (readers.size() != 1)
      return {.error = readers.empty() ? "function not found" : "more than one function matches"};

   const uint32_t function = readers.begin()->first;
   const Target view = ReadTarget(module, function, false);
   const Target context = ReadTarget(module, function, true);
   if (view.function && context.function)
      return {.error = "the function's parameters are ambiguous"};
   return context.function || context.is_modified ? context : view;
}

void* AddPasses(void* first, void* second, void* third, void* fourth, void* fifth)
{
   auto* const view = uses_context ? *reinterpret_cast<uint8_t**>(static_cast<uint8_t*>(first) + CONTEXT_VIEW_OFFSET) : static_cast<uint8_t*>(third);
   int32_t* method = view && Settings::IsEnabled() ? reinterpret_cast<int32_t*>(view + view_method_offset) : nullptr;
   if (method && *method != TEMPORAL_UPSCALE)
      method = nullptr;
   is_hiding_taau.store(method != nullptr, std::memory_order_relaxed);
   const SpatialUpscaleScope scope(method);
   return original_add_passes(first, second, third, fourth, fifth);
}
#endif

void FindAndHook()
{
#if defined(_M_X64)
   // UE 5, which has this variable, keeps the blur
   if (!Console::FindVariable(CVAR_NAMES[0]) || Console::FindVariable(L"r.AntiAliasingMethod"))
   {
      SetStatus("Not needed");
      return;
   }
   auto* const base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
   const Target target = FindTarget(base);
   if (!target.function)
   {
      SetStatus(std::format("Not hooked: {}", target.error), target.is_modified);
      return;
   }
   view_method_offset = target.view_offset;
   uses_context = target.has_context;
   const Hooks::Hook hook{Hooks::AddressTarget{base + target.function, "DiaphragmDOF::AddPasses"}, reinterpret_cast<void*>(&AddPasses), reinterpret_cast<void**>(&original_add_passes)};
   Hooks::Declare({&hook, 1});
   if (!original_add_passes)
   {
      SetStatus("Not hooked: hook failed");
      return;
   }
   SetStatus(std::format("Hooked +0x{:X}, View+0x{:X}", target.function, target.view_offset));
   is_hooked.store(true, std::memory_order_relaxed);
#else
   SetStatus("Not hooked: 32-bit");
#endif
}
} // namespace

void Install()
{
   if (Console::GetManager())
      std::call_once(install_once, &FindAndHook);
}

std::string GetStatus()
{
   std::scoped_lock lock(status_mutex);
   if (!is_hooked.load(std::memory_order_relaxed))
      return status;
   return std::format("{} ({})", status, is_hiding_taau.load(std::memory_order_relaxed) ? "active" : "idle");
}
} // namespace DiaphragmDof
} // namespace UE
} // namespace Engine
} // namespace Luma
