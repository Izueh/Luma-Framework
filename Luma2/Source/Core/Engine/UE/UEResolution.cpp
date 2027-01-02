#include "Engine/UE/Resolution.hpp"
#include "Engine/UE/ResolutionKeys.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <format>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <Windows.h>

#include <Zydis/Zydis.h>

#include "Engine/UE/ConsoleManager.hpp"
#include "Log/Log.hpp"
#include "Profile/D3D11GpuTime.hpp"
#include "Profile/D3D12GpuTime.hpp"
#include "Settings/Settings.hpp"
#include "Settings/SettingsRegistry.hpp"
#include "System/MemoryScan.hpp"
#include "System/MonitorDisplay.hpp"
#include "Utils/Strings.hpp"

namespace Luma {
namespace Engine {
namespace UE {
namespace {

// Constants
constexpr std::string_view RESOLUTION_TABLE[] = {"Luma", "Engine", "Unreal", "Resolution"};
constexpr std::string_view ADVANCED_TABLE[] = {"Luma", "Engine", "Unreal", "Advanced"};
constexpr Settings::Id<bool> FORCE_TAA{"Luma.Engine.Unreal.Advanced.ForceTAA"};
constexpr Settings::Id<bool> SCALE_SHADOWS{"Luma.Engine.Unreal.Advanced.ScaleShadowsWithAspectRatio"};
constexpr std::array<std::string_view, 3> DYNAMIC_RES_MODE_LABELS = {"Game Default", "Off", "On"};
enum class DynamicResMode : int32_t
{
   GameDefault = 0,
   Off = 1,
   On = 2,
};
// r.DynamicRes.OperationMode
enum class OperationMode : int32_t
{
   Off = 0,
   UserSetting = 1,
   On = 2,
};
constexpr const wchar_t* OPERATION_MODE_NAME = L"r.DynamicRes.OperationMode";
constexpr const wchar_t* FRAME_TIME_BUDGET_NAME = L"r.DynamicRes.FrameTimeBudget";
constexpr const wchar_t* TAA_UPSAMPLING_NAME = L"r.TemporalAA.Upsampling";
constexpr const wchar_t* TAA_ALGORITHM_NAME = L"r.TemporalAA.Algorithm"; // UE4 Gen5 TSR = 1
constexpr float BASE_TAA_SAMPLES = 8.f;
constexpr float MAX_TAA_SAMPLES = 255.f; // The engine's own limit
constexpr const wchar_t* RT_RESIZE_METHOD_NAME = L"r.SceneRenderTargetResizeMethod";
constexpr const wchar_t* MAX_FPS_NAME = L"t.MaxFPS";
constexpr const wchar_t* GPU_TIMING_METHOD_NAME = L"r.DynamicRes.GPUTimingMeasureMethod";
constexpr const wchar_t* AA_METHOD_NAME = L"r.AntiAliasingMethod"; // UE5 TSR = 4, TAA = 2
constexpr int32_t UE_AA_METHOD_TAA = 2;
constexpr int32_t UE_AA_METHOD_TSR = 4;
constexpr int32_t UE_TAA_ALGO_TSR = 1;
// Widest range the FPS limit can be saved with; narrowed to the display's refresh rate once known
constexpr float MAX_FPS_LIMIT = 1000.f;
constexpr uint32_t DRS_VERIFY_FRAME_THRESHOLD = 15;
// Above this the render size is too close to the output's to tell whether dynamic resolution runs
constexpr float DRS_VERIFY_MAX_SCALE_PERCENT = 98.f;
constexpr float DEFAULT_FRAME_TIME_BUDGET_MS = 33.3f;
constexpr float MIN_TARGET_FPS = 20.f;
constexpr float MAX_TARGET_FPS = 360.f;
// DRS unlock scanner constants
constexpr uint32_t MIN_DRS_FUNC_SIZE = 0x30;
constexpr uint32_t MAX_DRS_FUNC_SIZE = 0x800;
constexpr int32_t MIN_ENGINE_MEMBER_OFFSET = 0x100;
constexpr int32_t MAX_ENGINE_MEMBER_OFFSET = 0x2000;
// UEngine in 4.19-5.8: DynamicResolutionState, NextDynamicResolutionState, bIsDynamicResolutionPaused, bDynamicResolutionEnableUserSetting
constexpr int32_t DRS_PAUSED_DELTA = 0x20;
constexpr int32_t DRS_USER_SETTING_DELTA = 0x21;
constexpr size_t DRS_IS_SUPPORTED_SLOT = 2;
// SetEnabled is at 6 (4.19-5.0), 7 (5.1-5.3) or 8 (5.4+), IsEnabled follows it
constexpr size_t DRS_FIRST_SET_ENABLED_SLOT = 6;
constexpr size_t DRS_LAST_SET_ENABLED_SLOT = 8;

// Types
enum class DrsSupport : uint8_t
{
   Unknown,
   Checking,
   Supported,
   UnsupportedNoCVar,
   UnsupportedByEngine,
};

struct DynamicResTuning
{
   float effective_fps = 60.f;
   float gpu_headroom_percent = 5.f;
   float change_percentage_threshold = 3.f;
   float frame_weight_exponent = 0.9f;
   float increase_amortization_blend_factor = 0.9f;
   int32_t history_size = 32;
   int32_t min_resolution_change_period = 16;
   int32_t max_consecutive_overbudget_frames = 4;
};

struct DrsSection
{
   const uint8_t* begin = nullptr;
   size_t size = 0;
   bool executable = false;
   bool writable = false;
};

struct DrsPeLayout
{
   const uint8_t* base = nullptr;
   size_t size = 0;
   std::vector<DrsSection> code;
   std::vector<DrsSection> readable_data;
   std::vector<DrsSection> writable_data;
};

struct DrsTarget
{
   uintptr_t engine_slot = 0;
   int32_t state_offset = -1;
   int32_t smoothing_offset = -1; // UEngine::bSmoothFrameRate's bit field, -1 when not found
};

enum class DrsSearchState : uint8_t
{
   WaitingForEngine,
   Found,
   Unavailable,
};

// In FDefaultDynamicResolutionStateProxy::BeginFrame
struct GpuTimeTarget
{
   uintptr_t rhi_slot = 0; // GDynamicRHI
   uint32_t vtable_offset = 0; // RHIGetGPUFrameCycles
   uintptr_t idle_removed_flag = 0; // GRHISupportsFrameCyclesBubblesRemoval, 0 for an engine that trusts the time without reading it (5.1+)

   bool operator==(const GpuTimeTarget&) const = default;
};

using GetGpuFrameCyclesFn = uint32_t (*)(void* rhi, uint32_t gpu_index); // No index before 4.23

struct FloatRangeBound
{
   uint8_t type = 0; // ERangeBoundTypes: Exclusive, Inclusive, Open
   float value = 0.f;
};

// -1 when unknown
struct DrsGates
{
   int32_t paused = -1;
   int32_t operation_mode = -1;
   int32_t rhi_flag = -1;
   int32_t enabled = -1;
   int32_t taau = -1;
};

enum class ActiveScalingMode : uint8_t
{
   None,
   DynamicRes,
   ScreenPctTaau,
   ScreenPctEarlyScaling, // Engine renders up to TAA at the scaled size; Luma SR upscales there
};

enum class TemporalUpscaler : uint8_t
{
   Taa,
   Taau,
   Tsr,
};

struct ScalingInputs
{
   bool luma_enabled = true;
   DynamicResMode setting_mode = DynamicResMode::GameDefault;
   std::optional<OperationMode> game_operation_mode;
   float resolution_scale = MAX_SCALE_PERCENT;
   bool drs_unsupported = false;
   bool has_ue5_aa_method = false;
   bool has_taa_algorithm = false;
   bool has_taau = false;

   bool HasTsr() const { return has_ue5_aa_method || has_taa_algorithm; }

   TemporalUpscaler BestUpscaler() const
   {
      if (HasTsr())
         return TemporalUpscaler::Tsr;
      if (has_taau)
         return TemporalUpscaler::Taau;
      return TemporalUpscaler::Taa;
   }

   bool operator==(const ScalingInputs&) const = default;
};

// A console variable Luma overrides, holding the game's value from the first Set() to Restore()
template <typename T>
class CvarOverride
{
public:
   constexpr explicit CvarOverride(const wchar_t* cvar_name) : name(cvar_name) {}

   bool Set(T value)
   {
      const std::optional<T> live = Console::Get<T>(name);
      if (!live || !Console::Set(name, value))
         return false;
      if (!original)
         original = live;
      target = value;
      return true;
   }

   void Restore()
   {
      if (!original)
         return;
      Console::Restore(name);
      original.reset();
      target.reset();
   }

   bool IsOwned() const { return original.has_value(); }

   // The game wrote it after Luma
   bool IsOverwritten() const { return target && Console::Get<T>(name) != target; }

   std::optional<T> Original() const { return original; }

   std::optional<T> Target() const { return target; }

private:
   const wchar_t* name;
   std::optional<T> original;
   std::optional<T> target;
};

struct ResolutionCvars
{
   CvarOverride<int32_t> operation_mode{OPERATION_MODE_NAME};
   CvarOverride<float> drs_min_scale{L"r.DynamicRes.MinScreenPercentage"};
   CvarOverride<float> drs_max_scale{L"r.DynamicRes.MaxScreenPercentage"};
   CvarOverride<float> frame_time_budget{FRAME_TIME_BUDGET_NAME};
   CvarOverride<float> gpu_headroom{L"r.DynamicRes.TargetedGPUHeadRoomPercentage"};
   CvarOverride<int32_t> history_size{L"r.DynamicRes.HistorySize"};
   CvarOverride<int32_t> min_change_period{L"r.DynamicRes.MinResolutionChangePeriod"};
   CvarOverride<int32_t> max_overbudget_frames{L"r.DynamicRes.MaxConsecutiveOverbudgetGPUFrameCount"};
   CvarOverride<float> change_threshold{L"r.DynamicRes.ChangePercentageThreshold"};
   CvarOverride<float> frame_weight_exponent{L"r.DynamicRes.FrameWeightExponent"};
   CvarOverride<float> increase_blend_factor{L"r.DynamicRes.IncreaseAmortizationBlendFactor"};
   CvarOverride<float> screen_percentage{L"r.ScreenPercentage"};
   CvarOverride<float> secondary_screen_percentage{L"r.SecondaryScreenPercentage.GameViewport"};
   CvarOverride<int32_t> aa_method{AA_METHOD_NAME};
   CvarOverride<int32_t> taa_algorithm{TAA_ALGORITHM_NAME};
   CvarOverride<int32_t> taa_upsampling{TAA_UPSAMPLING_NAME};
   CvarOverride<int32_t> rt_resize_method{RT_RESIZE_METHOD_NAME};
   CvarOverride<int32_t> taa_samples{L"r.TemporalAASamples"};
   CvarOverride<float> max_fps{MAX_FPS_NAME};
   CvarOverride<int32_t> gpu_timing_method{GPU_TIMING_METHOD_NAME};
};

struct DrsCheck
{
   float max_scale = MAX_SCALE_PERCENT;
   uint32_t frames = 0;
};

// State
std::mutex status_mutex;
std::string g_resolution_status = "Not run";
std::string g_tweaks_status = "Idle";
std::atomic<DrsSupport> g_drs_support = DrsSupport::Unknown;
std::atomic<ActiveScalingMode> g_scaling_mode = ActiveScalingMode::None;
std::atomic<bool> g_early_scaling_active = false;
std::atomic<bool> g_drs_cpu_bound_risk = false;
std::atomic<bool> g_allow_screen_percentage = true;

// Lock order: state_mutex before status_mutex and Console's mutex / tracked_mutex. Also guards DRS unlock state.
std::mutex state_mutex;
ResolutionCvars cvars;
std::optional<ScalingInputs> applied_inputs; // Empty until the console manager is ready
std::optional<DrsCheck> drs_check;
std::string last_drs_gates;
std::optional<int32_t> scale_samples, sr_samples;
// t.MaxFPS the frame time budget was last derived from
std::optional<float> budget_max_fps;
bool scale_ranges_set = false;
bool max_fps_range_set = false;
std::string last_summary;
DrsPeLayout drs_pe;
DrsTarget drs_target;
DrsSearchState drs_search_state = DrsSearchState::Unavailable;
uint8_t* drs_rhi_flag = nullptr; // GRHISupportsDynamicResolution
bool overrode_rhi_flag = false;
#if defined(_M_X64)
std::optional<GpuTimeTarget> gpu_time_target;
bool gpu_time_missing = false;
#endif
bool trusts_gpu_time = false; // The engine doesn't keep its scale when CPU limited
uint8_t* idle_removed_flag = nullptr; // Null when it stays as is
GetGpuFrameCyclesFn original_get_gpu_frame_cycles = nullptr; // Null until RHIGetGPUFrameCycles is replaced
std::atomic<uint32_t> busy_gpu_cycles = 0; // 0 for the engine's own

// Helpers
// DRS unlock (caller holds state_mutex)
bool ReadDrsPeLayout(HMODULE module, DrsPeLayout& out)
{
#ifndef _M_X64
   (void)module;
   (void)out;
   return false;
#else
   if (!module)
      return false;
   const auto* base = reinterpret_cast<const uint8_t*>(module);
   const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
   if (!System::Memory::IsReadable(dos, sizeof(IMAGE_DOS_HEADER)) || dos->e_magic != IMAGE_DOS_SIGNATURE)
      return false;
   const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
   if (!System::Memory::IsReadable(nt, sizeof(IMAGE_NT_HEADERS)) || nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR_MAGIC)
      return false;
   out.base = base;
   out.size = nt->OptionalHeader.SizeOfImage;
   out.code.clear();
   out.readable_data.clear();
   out.writable_data.clear();
   const IMAGE_SECTION_HEADER* sections = IMAGE_FIRST_SECTION(nt);
   for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i)
   {
      const IMAGE_SECTION_HEADER& header = sections[i];
      const size_t section_size = header.Misc.VirtualSize ? header.Misc.VirtualSize : header.SizeOfRawData;
      if (section_size == 0 || size_t(header.VirtualAddress) + section_size > out.size || !System::Memory::IsReadable(base + header.VirtualAddress, section_size))
         continue;
      const DrsSection section = {
         .begin = base + header.VirtualAddress,
         .size = section_size,
         .executable = (header.Characteristics & IMAGE_SCN_MEM_EXECUTE) != 0,
         .writable = (header.Characteristics & IMAGE_SCN_MEM_WRITE) != 0,
      };
      if (section.executable)
         out.code.push_back(section);
      else if ((header.Characteristics & IMAGE_SCN_MEM_READ) != 0)
      {
         out.readable_data.push_back(section);
         if (section.writable)
            out.writable_data.push_back(section);
      }
   }
   return !out.code.empty() && !out.readable_data.empty() && !out.writable_data.empty();
#endif
}

bool IsInDrsSections(const std::vector<DrsSection>& sections, uintptr_t address, size_t size)
{
   for (const DrsSection& section : sections)
   {
      const uintptr_t begin = reinterpret_cast<uintptr_t>(section.begin);
      if (address >= begin && address - begin <= section.size && size <= section.size - (address - begin))
         return true;
   }
   return false;
}

template <typename T>
std::optional<T> SafeRead(uintptr_t address)
{
   T value{};
   SIZE_T read = 0;
   if (!address || !ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(address), &value, sizeof(value), &read) || read != sizeof(value))
      return std::nullopt;
   return value;
}

// The target of a relative operand that ends its instruction
uintptr_t GetRelativeTarget(const uint8_t* next_instruction)
{
   int32_t disp = 0;
   std::memcpy(&disp, next_instruction - sizeof(disp), sizeof(disp));
   return reinterpret_cast<uintptr_t>(next_instruction) + intptr_t(disp);
}

std::vector<uintptr_t> FindDrsPointers(const std::vector<DrsSection>& sections, uintptr_t value)
{
   std::vector<uintptr_t> results;
   for (const DrsSection& section : sections)
   {
      for (size_t i = 0; i + sizeof(uintptr_t) <= section.size; i += sizeof(uintptr_t))
      {
         uintptr_t pointer = 0;
         std::memcpy(&pointer, section.begin + i, sizeof(pointer));
         if (pointer == value)
            results.push_back(reinterpret_cast<uintptr_t>(section.begin + i));
      }
   }
   return results;
}

std::vector<const uint8_t*> FindDrsRipMovLoads(const DrsPeLayout& layout, uintptr_t target)
{
   std::vector<const uint8_t*> loads;
   for (const DrsSection& section : layout.code)
   {
      if (section.size < 7)
         continue;
      const uint8_t* const begin = section.begin;
      const size_t limit = section.size - 7;
      for (size_t i = 0; i <= limit; ++i)
      {
         if ((begin[i] == 0x48 || begin[i] == 0x4C) && begin[i + 1] == 0x8B && (begin[i + 2] & 0xC7) == 0x05 && GetRelativeTarget(begin + i + 7) == target)
            loads.push_back(begin + i);
      }
   }
   return loads;
}

bool GetDrsFunctionBounds(const uint8_t* addr, const uint8_t*& out_begin, const uint8_t*& out_end)
{
#ifndef _M_X64
   (void)addr;
   (void)out_begin;
   (void)out_end;
   return false;
#else
   DWORD64 image_base = 0;
   PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(reinterpret_cast<DWORD64>(addr), &image_base, nullptr);
   if (!fn || !image_base)
      return false;
   // Walk UNW_FLAG_CHAININFO to the root RUNTIME_FUNCTION (MSVC shrink-wraps prologues on x64).
   RUNTIME_FUNCTION cur = *fn;
   uint32_t min_begin = cur.BeginAddress;
   uint32_t max_end = cur.EndAddress;
   for (int depth = 0; depth < 32; ++depth)
   {
      const auto* unwind = reinterpret_cast<const uint8_t*>(image_base + cur.UnwindData);
      if (!System::Memory::IsReadable(unwind, 4))
         break;
      if (((unwind[0] >> 3) & UNW_FLAG_CHAININFO) == 0)
         break;
      const uint8_t* parent = unwind + 4 + ((size_t(unwind[2]) + 1) & ~size_t(1)) * 2;
      if (!System::Memory::IsReadable(parent, sizeof(RUNTIME_FUNCTION)))
         break;
      std::memcpy(&cur, parent, sizeof(cur));
      min_begin = std::min(min_begin, uint32_t(cur.BeginAddress));
      max_end = std::max(max_end, uint32_t(cur.EndAddress));
   }
   out_begin = reinterpret_cast<const uint8_t*>(image_base + min_begin);
   out_end = reinterpret_cast<const uint8_t*>(image_base + max_end);
   if (out_begin > addr || out_end <= addr)
      return false;
   const size_t size = size_t(out_end - out_begin);
   return size >= MIN_DRS_FUNC_SIZE && size <= MAX_DRS_FUNC_SIZE;
#endif
}

// Offsets of the byte members that compares and loads access
void CollectByteMembers(const uint8_t* begin, const uint8_t* end, std::vector<int32_t>& out)
{
   for (const uint8_t* p = begin; p + 7 <= end; ++p)
   {
      const bool movzx = p[0] == 0x0F && p[1] == 0xB6;
      const uint8_t modrm = movzx ? p[2] : p[1];
      const bool cmp_imm = p[0] == 0x80 && (modrm & 0x38) == 0x38;
      if (!movzx && !cmp_imm && p[0] != 0x38 && p[0] != 0x3A && p[0] != 0x8A)
         continue;
      if ((modrm & 0xC0) != 0x80 || (modrm & 0x07) == 4)
         continue;
      int32_t offset = 0;
      std::memcpy(&offset, p + (movzx ? 3 : 2), sizeof(offset));
      if (offset >= MIN_ENGINE_MEMBER_OFFSET && offset <= MAX_ENGINE_MEMBER_OFFSET)
         out.push_back(offset);
   }
}

// UpdateDynamicResolutionStatus or a function it's inlined in: compares r.DynamicRes.OperationMode with 2 and reads the state, paused and user
// setting members. Returns UEngine::DynamicResolutionState's offset.
std::optional<int32_t> FindDrsStateOffset(const DrsPeLayout& layout, const uint8_t* begin, const uint8_t* end)
{
   constexpr size_t COLD_BLOCK_SIZE = 48;
   std::vector<int32_t> states, bytes;
   bool compares_with_force_on = false;
   CollectByteMembers(begin, end, bytes);
   for (const uint8_t* p = begin; p + 7 <= end; ++p)
   {
      if (p[0] == 0x83 && (p[1] & 0x38) == 0x38 && p[2] == 2)
         compares_with_force_on = true;

      // Profile guided builds move the user setting check out of the function
      const bool jcc = p[0] == 0x0F && (p[1] & 0xF0) == 0x80;
      if (jcc || p[0] == 0xE9)
      {
         const uintptr_t target = GetRelativeTarget(p + (jcc ? 6 : 5));
         const auto* block = reinterpret_cast<const uint8_t*>(target);
         if ((block < begin || block >= end) && IsInDrsSections(layout.code, target, COLD_BLOCK_SIZE))
            CollectByteMembers(block, block + COLD_BLOCK_SIZE, bytes);
      }

      const bool compare = p[1] == 0x83 && (p[2] & 0x38) == 0x38;
      if ((p[0] & 0xFA) != 0x48 || (p[1] != 0x8B && p[1] != 0x8D && !compare) || (p[2] & 0xC0) != 0x80 || (p[2] & 0x07) == 4)
         continue;
      int32_t offset = 0;
      std::memcpy(&offset, p + 3, sizeof(offset));
      if (offset >= MIN_ENGINE_MEMBER_OFFSET && offset <= MAX_ENGINE_MEMBER_OFFSET && offset % 8 == 0)
         states.push_back(offset);
   }
   if (!compares_with_force_on)
      return std::nullopt;

   std::optional<int32_t> found;
   for (const int32_t state : states)
   {
      if (std::ranges::find(bytes, state + DRS_PAUSED_DELTA) == bytes.end() || std::ranges::find(bytes, state + DRS_USER_SETTING_DELTA) == bytes.end())
         continue;
      if (found && *found != state)
         return std::nullopt;
      found = state;
   }
   return found;
}

// GEngine, from the `mov rcx, [rip + GEngine]` before the calls to its functions
uintptr_t FindDrsEngineSlot(const DrsPeLayout& layout, const std::vector<uintptr_t>& functions)
{
   constexpr size_t MAX_DISTANCE = 32;
   std::unordered_map<uintptr_t, uint32_t> votes;
   for (const DrsSection& section : layout.code)
   {
      const uint8_t* const begin = section.begin;
      for (size_t i = 7; i + 5 <= section.size; ++i)
      {
         // Calls and tail calls
         if ((begin[i] & 0xFE) != 0xE8 || std::ranges::find(functions, GetRelativeTarget(begin + i + 5)) == functions.end())
            continue;
         for (size_t distance = 0; distance <= MAX_DISTANCE && i >= distance + 7; ++distance)
         {
            const uint8_t* const load = begin + i - distance - 7;
            if (load[0] != 0x48 || load[1] != 0x8B || load[2] != 0x0D)
               continue;
            if (const uintptr_t slot = GetRelativeTarget(load + 7); IsInDrsSections(layout.writable_data, slot, sizeof(void*)))
            {
               ++votes[slot];
               break;
            }
         }
      }
   }
   const auto best = std::ranges::max_element(votes, {}, [](const auto& vote) { return vote.second; });
   return best != votes.end() ? best->first : 0;
}

// From its reflection data: bSmoothFrameRate's name next to its setter, `or dword ptr [rcx + offset], 0x20; ret`
int32_t FindSmoothFrameRateOffset(const DrsPeLayout& layout)
{
   constexpr std::string_view NAME("\0bSmoothFrameRate\0", 18);
   constexpr size_t MAX_FIELDS = 16;
   for (const DrsSection& section : layout.readable_data)
   {
      const std::string_view text(reinterpret_cast<const char*>(section.begin), section.size);
      for (size_t i = text.find(NAME); i != std::string_view::npos; i = text.find(NAME, i + 1))
      {
         for (const uintptr_t params : FindDrsPointers(layout.readable_data, reinterpret_cast<uintptr_t>(section.begin + i + 1)))
         {
            for (size_t field = 1; field <= MAX_FIELDS; ++field)
            {
               const uintptr_t setter = SafeRead<uintptr_t>(params + field * sizeof(uintptr_t)).value_or(0);
               if (!IsInDrsSections(layout.code, setter, 8))
                  continue;
               const auto* code = reinterpret_cast<const uint8_t*>(setter);
               int32_t offset = 0;
               std::memcpy(&offset, code + 2, sizeof(offset));
               if (code[0] == 0x83 && code[1] == 0x89 && code[6] == 0x20 && code[7] == 0xC3 && offset >= MIN_ENGINE_MEMBER_OFFSET && offset <= MAX_ENGINE_MEMBER_OFFSET)
                  return offset;
            }
         }
      }
   }
   return -1;
}

// The bool that the default IDynamicResolutionState::IsSupported() returns once GEngine has no stereo device
uint8_t* FindDrsRhiFlag(const DrsPeLayout& layout, uintptr_t engine_slot, const uint8_t* code)
{
   constexpr size_t SCAN_BYTES = 64, MAX_TAIL = 12;
   if (!IsInDrsSections(layout.code, reinterpret_cast<uintptr_t>(code), SCAN_BYTES + MAX_TAIL))
      return nullptr;
   bool loads_engine = false;
   for (const uint8_t* p = code; p < code + SCAN_BYTES; ++p)
   {
      if (p[0] == 0x48 && p[1] == 0x8B && (p[2] & 0xC7) == 0x05 && GetRelativeTarget(p + 7) == engine_slot)
         loads_engine = true;
      const bool movzx = p[0] == 0x0F && p[1] == 0xB6 && p[2] == 0x05;
      if (!loads_engine || (!movzx && (p[0] != 0x8A || p[1] != 0x05)))
         continue;
      const uint8_t* const next = p + (movzx ? 7 : 6);
      const bool frees_stack = next[0] == 0x48 && next[1] == 0x83 && next[2] == 0xC4;
      auto* flag = reinterpret_cast<uint8_t*>(GetRelativeTarget(next));
      if (next[frees_stack ? 4 : 0] == 0xC3 && System::Memory::IsModuleData(flag) && *flag <= 1)
         return flag;
   }
   return nullptr;
}

// Null until the engine has made them.
uintptr_t GetDrsEngine()
{
   return SafeRead<uintptr_t>(drs_target.engine_slot).value_or(0);
}

uintptr_t GetDrsState()
{
   const uintptr_t engine = GetDrsEngine();
   return engine ? SafeRead<uintptr_t>(engine + drs_target.state_offset).value_or(0) : 0;
}

const uint8_t* GetDrsStateFunction(uintptr_t state, size_t slot)
{
   const uintptr_t vtable = SafeRead<uintptr_t>(state).value_or(0);
   const uintptr_t function = vtable ? SafeRead<uintptr_t>(vtable + slot * sizeof(void*)).value_or(0) : 0;
   return System::Memory::ResolveJumpThunk(reinterpret_cast<const void*>(function));
}

// The globals that point at a variable's values (TAutoConsoleVariable::Ref)
std::vector<uintptr_t> FindCvarRefs(const wchar_t* name)
{
   const Console::Variable cvar = Console::FindVariable(name);
   if (cvar.data_slot)
      return {reinterpret_cast<uintptr_t>(cvar.data_slot)};
   return cvar.game_value ? FindDrsPointers(drs_pe.writable_data, reinterpret_cast<uintptr_t>(cvar.game_value)) : std::vector<uintptr_t>{};
}

void FindDrsUnlockTarget()
{
   const std::vector<uintptr_t> refs = FindCvarRefs(OPERATION_MODE_NAME);
   std::vector<uintptr_t> functions;
   for (const uintptr_t ref : refs)
   {
      for (const uint8_t* load : FindDrsRipMovLoads(drs_pe, ref))
      {
         const uint8_t* begin = nullptr;
         const uint8_t* end = nullptr;
         if (!GetDrsFunctionBounds(load, begin, end) || std::ranges::find(functions, reinterpret_cast<uintptr_t>(begin)) != functions.end())
            continue;
         const std::optional<int32_t> offset = FindDrsStateOffset(drs_pe, begin, end);
         if (!offset)
            continue;
         if (!functions.empty() && *offset != drs_target.state_offset)
         {
            Log::Warning("UE::Resolution: UEngine::DynamicResolutionState is ambiguous (+0x{:X}, +0x{:X}); DRS unlock skipped", drs_target.state_offset, *offset);
            return;
         }
         drs_target.state_offset = *offset;
         functions.push_back(reinterpret_cast<uintptr_t>(begin));
      }
   }
   if (!functions.empty())
      drs_target.engine_slot = FindDrsEngineSlot(drs_pe, functions);
   if (!drs_target.engine_slot)
   {
      Log::Warning("UE::Resolution: {} not found ({} OperationMode reference(s)); DRS unlock skipped", functions.empty() ? "UEngine::UpdateDynamicResolutionStatus" : "GEngine", refs.size());
      return;
   }
   drs_target.smoothing_offset = FindSmoothFrameRateOffset(drs_pe);
   drs_search_state = DrsSearchState::WaitingForEngine;
   Log::Info("UE::Resolution: GEngine +0x{:X}, DynamicResolutionState +0x{:X}, bSmoothFrameRate {}", drs_target.engine_slot - reinterpret_cast<uintptr_t>(drs_pe.base),
      drs_target.state_offset, drs_target.smoothing_offset >= 0 ? std::format("+0x{:X}", drs_target.smoothing_offset) : "not found");
}

bool IsWaitingForDrsEngine()
{
   return drs_search_state == DrsSearchState::WaitingForEngine;
}

bool UnlockDrs()
{
   bool found = false;
   if (const uintptr_t state = drs_search_state == DrsSearchState::WaitingForEngine ? GetDrsState() : 0)
   {
      drs_rhi_flag = FindDrsRhiFlag(drs_pe, drs_target.engine_slot, GetDrsStateFunction(state, DRS_IS_SUPPORTED_SLOT));
      found = drs_rhi_flag != nullptr;
      drs_search_state = found ? DrsSearchState::Found : DrsSearchState::Unavailable;
      if (found)
         Log::Info("UE::Resolution: GRHISupportsDynamicResolution +0x{:X}, {}", uintptr_t(drs_rhi_flag - drs_pe.base), *drs_rhi_flag ? "already set by the game" : "setting it");
      else
         Log::Info("UE::Resolution: the game has its own dynamic resolution state; left as is");
   }
   if (drs_rhi_flag && std::atomic_ref(*drs_rhi_flag).load(std::memory_order_relaxed) == 0)
   {
      std::atomic_ref(*drs_rhi_flag).store(1, std::memory_order_relaxed);
      overrode_rhi_flag = true;
   }
   return found;
}

void RelockDrs()
{
   if (!overrode_rhi_flag)
      return;
   std::atomic_ref(*drs_rhi_flag).store(0, std::memory_order_relaxed);
   overrode_rhi_flag = false;
   Log::Info("UE::Resolution: restored GRHISupportsDynamicResolution");
}

DrsGates ReadDrsGates()
{
   DrsGates gates;
   gates.operation_mode = Console::Get<int32_t>(L"r.DynamicRes.OperationMode").value_or(-1);
   gates.taau = Console::Get<int32_t>(L"r.TemporalAA.Upsampling").value_or(-1);
   if (drs_rhi_flag)
      gates.rhi_flag = *drs_rhi_flag;
   const uintptr_t state = GetDrsState();
   if (!state)
      return gates;
   if (const auto paused = SafeRead<uint8_t>(GetDrsEngine() + drs_target.state_offset + DRS_PAUSED_DELTA))
      gates.paused = *paused;
   for (size_t slot = DRS_FIRST_SET_ENABLED_SLOT; slot <= DRS_LAST_SET_ENABLED_SLOT; ++slot)
   {
      // `mov [rcx + offset], dl; ret` then `movzx eax, byte ptr [rcx + offset]; ret`
      const uint8_t* const setter = GetDrsStateFunction(state, slot);
      const uint8_t* const getter = GetDrsStateFunction(state, slot + 1);
      if (!setter || !getter || setter[0] != 0x88 || setter[1] != 0x51 || setter[3] != 0xC3 ||
         getter[0] != 0x0F || getter[1] != 0xB6 || getter[2] != 0x41 || getter[3] != setter[2] || getter[4] != 0xC3)
         continue;
      if (const auto enabled = SafeRead<uint8_t>(state + setter[2]))
         gates.enabled = *enabled;
      break;
   }
   return gates;
}

std::string FormatDrsGates(const DrsGates& gates)
{
   const auto text = [](int32_t value) { return value >= 0 ? std::to_string(value) : std::string("?"); };
   return std::format("paused={}, OperationMode={}, RHI flag={}, IsEnabled={}, TAAU={}", text(gates.paused), text(gates.operation_mode), text(gates.rhi_flag), text(gates.enabled), text(gates.taau));
}

// The engine's own limit without t.MaxFPS: UEngine::SmoothedFrameRateRange's upper bound, when smoothing is on (the default in 4.19-4.23).
std::optional<float> GetSmoothedMaxFps()
{
   constexpr uint32_t SMOOTH_FRAME_RATE = 0x20;
   constexpr uint8_t OPEN_BOUND = 2;
   const uintptr_t engine = drs_target.smoothing_offset >= 0 ? GetDrsEngine() : 0;
   if (!engine || !(SafeRead<uint32_t>(engine + drs_target.smoothing_offset).value_or(0) & SMOOTH_FRAME_RATE))
      return std::nullopt;
   // The bit field, FixedFrameRate, then the range's two bounds
   const auto upper = SafeRead<FloatRangeBound>(engine + drs_target.smoothing_offset + 8 + sizeof(FloatRangeBound));
   return upper && upper->type < OPEN_BOUND ? std::optional(upper->value) : std::nullopt;
}

#if defined(_M_X64)
// Follows the code from a load of r.DynamicRes.GPUTimingMeasureMethod to `GDynamicRHI->RHIGetGPUFrameCycles()`, whose result is converted to a
// double, then to the check of the flag passed with it
std::optional<GpuTimeTarget> FindGpuTimeTarget(const DrsPeLayout& layout, const uint8_t* load)
{
   constexpr size_t MAX_INSTRUCTIONS = 1500, MAX_INSTRUCTIONS_AFTER_CALL = 60;

   struct Instruction
   {
      ZydisDecodedInstruction info;
      std::array<ZydisDecodedOperand, ZYDIS_MAX_OPERAND_COUNT> operands;
   };

   ZydisDecoder decoder;
   ZydisDecoderInit(&decoder, ZYDIS_MACHINE_MODE_LONG_64, ZYDIS_STACK_WIDTH_64);
   const auto decode = [&](uintptr_t address, Instruction& out) {
      return IsInDrsSections(layout.code, address, ZYDIS_MAX_INSTRUCTION_LENGTH) &&
         ZYAN_SUCCESS(ZydisDecoderDecodeFull(&decoder, reinterpret_cast<const void*>(address), ZYDIS_MAX_INSTRUCTION_LENGTH, &out.info, out.operands.data()));
   };
   // Of `[rip + x]`, 0 for other operands
   const auto get_global = [](uintptr_t address, const Instruction& instruction, size_t operand) -> uintptr_t {
      const auto& memory = instruction.operands[operand];
      return memory.type == ZYDIS_OPERAND_TYPE_MEMORY && memory.mem.base == ZYDIS_REGISTER_RIP ? address + instruction.info.length + intptr_t(memory.mem.disp.value) : 0;
   };
   const auto get_branch = [](uintptr_t address, const Instruction& instruction) -> uintptr_t {
      const auto& target = instruction.operands[0];
      return target.type == ZYDIS_OPERAND_TYPE_IMMEDIATE ? address + instruction.info.length + intptr_t(target.imm.value.s) : 0;
   };
   const auto is_end = [](const Instruction& instruction) { return instruction.info.mnemonic == ZYDIS_MNEMONIC_RET || instruction.info.mnemonic == ZYDIS_MNEMONIC_INT3; };

   // Empty when the call's result isn't converted. 0 without a flag: `cmp byte ptr [flag], 0`, then `setz` for the parameter.
   const auto find_flag = [&](uintptr_t address) -> std::optional<uintptr_t> {
      bool converted = false;
      uintptr_t compared = 0;
      Instruction instruction;
      for (size_t i = 0; i < MAX_INSTRUCTIONS_AFTER_CALL && decode(address, instruction) && !is_end(instruction); ++i)
      {
         const ZydisMnemonic mnemonic = instruction.info.mnemonic;
         if (mnemonic == ZYDIS_MNEMONIC_CVTSI2SD || mnemonic == ZYDIS_MNEMONIC_VCVTSI2SD)
            converted = true;
         else if (!converted && mnemonic == ZYDIS_MNEMONIC_CALL)
            return std::nullopt;
         else if (converted && (mnemonic == ZYDIS_MNEMONIC_CMP || mnemonic == ZYDIS_MNEMONIC_CALL))
         {
            const uintptr_t global = get_global(address, instruction, 0);
            const auto& value = instruction.operands[1];
            compared = mnemonic == ZYDIS_MNEMONIC_CMP && instruction.operands[0].size == 8 && value.type == ZYDIS_OPERAND_TYPE_IMMEDIATE && value.imm.value.s == 0 && IsInDrsSections(layout.writable_data, global, 1) ? global : 0;
         }
         else if (compared && mnemonic == ZYDIS_MNEMONIC_SETZ)
            return compared;
         const uintptr_t branch = mnemonic == ZYDIS_MNEMONIC_JMP ? get_branch(address, instruction) : 0;
         address = branch ? branch : address + instruction.info.length;
      }
      return converted ? std::optional<uintptr_t>(0) : std::nullopt;
   };

   std::optional<GpuTimeTarget> found;
   std::unordered_set<uintptr_t> visited;
   std::vector<uintptr_t> blocks = {reinterpret_cast<uintptr_t>(load)};
   while (!blocks.empty())
   {
      uintptr_t address = blocks.back();
      blocks.pop_back();
      uintptr_t rhi_slot = 0; // The last global loaded in rcx, `this` for a call
      Instruction instruction;
      while (visited.size() < MAX_INSTRUCTIONS && visited.insert(address).second && decode(address, instruction) && !is_end(instruction))
      {
         const uintptr_t next = address + instruction.info.length;
         const auto& operand = instruction.operands[0];
         if (instruction.info.mnemonic == ZYDIS_MNEMONIC_MOV && operand.type == ZYDIS_OPERAND_TYPE_REGISTER && operand.reg.value == ZYDIS_REGISTER_RCX)
            rhi_slot = get_global(address, instruction, 1);
         else if (instruction.info.mnemonic == ZYDIS_MNEMONIC_CALL)
         {
            if (rhi_slot && operand.type == ZYDIS_OPERAND_TYPE_MEMORY && operand.mem.base != ZYDIS_REGISTER_RIP && operand.mem.disp.value > 0 && operand.mem.disp.value % sizeof(void*) == 0)
               if (const std::optional<uintptr_t> flag = find_flag(next))
               {
                  const GpuTimeTarget target = {.rhi_slot = rhi_slot, .vtable_offset = uint32_t(operand.mem.disp.value), .idle_removed_flag = *flag};
                  if (found && *found != target)
                     return std::nullopt;
                  found = target;
               }
            rhi_slot = 0;
         }
         else if (instruction.info.meta.category == ZYDIS_CATEGORY_COND_BR)
            blocks.push_back(get_branch(address, instruction));
         else if (instruction.info.mnemonic == ZYDIS_MNEMONIC_JMP)
         {
            blocks.push_back(get_branch(address, instruction));
            break;
         }
         address = next;
      }
   }
   return found;
}

uint32_t GetGpuFrameCycles(void* rhi, uint32_t gpu_index)
{
   const uint32_t cycles = busy_gpu_cycles.load(std::memory_order_relaxed);
   return cycles ? cycles : original_get_gpu_frame_cycles(rhi, gpu_index);
}

// `mov eax, [rip + GGPUFrameTime]; ret`. D3D11's can check for Intel's metrics before it: `cmp byte ptr [rip + x], 0; je`.
bool ReadsGpuFrameTime(const uint8_t* code)
{
   if (code && System::Memory::IsReadable(code, 9) && code[0] == 0x80 && code[1] == 0x3D && code[6] == 0 && code[7] == 0x74)
      code += 9 + int8_t(code[8]);
   return code && System::Memory::IsReadable(code, 7) && code[0] == 0x8B && code[1] == 0x05 && code[6] == 0xC3 && System::Memory::IsModuleData(reinterpret_cast<const void*>(GetRelativeTarget(code + 6)));
}

void ReplaceGpuFrameCycles(bool is_d3d11)
{
   if (gpu_time_missing)
   {
      gpu_time_missing = false;
      Log::Warning("UE::Resolution: RHIGetGPUFrameCycles not found; dynamic resolution keeps the engine's GPU time, idle included");
      return;
   }
   if (!gpu_time_target)
      return;
   const GpuTimeTarget target = *gpu_time_target;
   gpu_time_target.reset();
   const uintptr_t rhi = SafeRead<uintptr_t>(target.rhi_slot).value_or(0);
   const uintptr_t vtable = SafeRead<uintptr_t>(rhi).value_or(0);
   const uintptr_t entry = vtable ? vtable + target.vtable_offset : 0;
   const uintptr_t function = SafeRead<uintptr_t>(entry).value_or(0);
   if (!ReadsGpuFrameTime(System::Memory::ResolveJumpThunk(reinterpret_cast<const void*>(function))))
   {
      Log::Warning("UE::Resolution: RHIGetGPUFrameCycles isn't the engine's; dynamic resolution keeps the engine's GPU time, idle included");
      return;
   }
   auto* const flag = reinterpret_cast<uint8_t*>(target.idle_removed_flag);
   if (flag ? *flag != 0 : !is_d3d11)
   {
      Log::Info("UE::Resolution: the engine's GPU time has no idle time already; left as is");
      return;
   }
   original_get_gpu_frame_cycles = reinterpret_cast<GetGpuFrameCyclesFn>(function);
   const auto replacement = &GetGpuFrameCycles;
   if (!System::Memory::PatchMemory(reinterpret_cast<void*>(entry), &replacement, sizeof(replacement)))
   {
      original_get_gpu_frame_cycles = nullptr;
      return;
   }
   // D3D11's time still has the GPU's waits for the CPU within the frame: the engine has to keep its CPU limited checks
   idle_removed_flag = is_d3d11 ? nullptr : flag;
   const auto base = reinterpret_cast<uintptr_t>(drs_pe.base);
   Log::Info("UE::Resolution: dynamic resolution uses the GPU's busy time (GDynamicRHI +0x{:X}, RHIGetGPUFrameCycles +0x{:X} at 0x{:X}, GRHISupportsFrameCyclesBubblesRemoval {})", target.rhi_slot - base,
      function - base, target.vtable_offset, flag ? std::format("+0x{:X}", target.idle_removed_flag - base) : "not read");
}
#endif

// Once per frame. Gives the engine the GPU's busy time while active, its own otherwise.
void UpdateGpuTime(const Device& device, bool active)
{
#if defined(_M_X64)
   ID3D11Device* const* const d3d11_device = std::get_if<ID3D11Device*>(&device);
   ID3D12Device* const* const d3d12_device = std::get_if<ID3D12Device*>(&device);
   if (!d3d11_device && !d3d12_device)
      return;
   if (active)
      ReplaceGpuFrameCycles(d3d11_device != nullptr);
   if (!original_get_gpu_frame_cycles)
      return;
   std::optional<double> seconds;
   if (d3d11_device)
   {
      Profile::GpuTime::D3D11::SetDevice(active ? *d3d11_device : nullptr);
      seconds = Profile::GpuTime::D3D11::GetBusySeconds();
   }
   else
   {
      Profile::GpuTime::D3D12::SetDevice(active ? *d3d12_device : nullptr);
      Profile::GpuTime::D3D12::EndFrame();
      seconds = Profile::GpuTime::D3D12::GetBusySeconds();
   }
   LARGE_INTEGER frequency;
   QueryPerformanceFrequency(&frequency);
   busy_gpu_cycles.store(seconds ? std::max(uint32_t(*seconds * double(frequency.QuadPart)), 1u) : 0, std::memory_order_relaxed);
   if (idle_removed_flag)
      std::atomic_ref(*idle_removed_flag).store(seconds ? 1 : 0, std::memory_order_relaxed);
   // 1 has the engine time the frame with its own queries, idle included
   if (!seconds)
      cvars.gpu_timing_method.Restore();
   else if (Console::Get<int32_t>(GPU_TIMING_METHOD_NAME).value_or(0) != 0)
      cvars.gpu_timing_method.Set(0);
#else
   (void)device;
   (void)active;
#endif
}

bool IsScreenPercentageScalingActive()
{
   const ActiveScalingMode mode = g_scaling_mode.load(std::memory_order_relaxed);
   return mode == ActiveScalingMode::ScreenPctTaau || mode == ActiveScalingMode::ScreenPctEarlyScaling;
}

bool IsEarlyScalingFallbackActive()
{
   return g_early_scaling_active.load(std::memory_order_relaxed);
}

// Scale the heuristics to keep wall-clock hysteresis consistent across frame rates.
DynamicResTuning ComputeDynamicResTuning(float target_fps)
{
   const float clamped_fps = std::clamp(target_fps, MIN_TARGET_FPS, MAX_TARGET_FPS);
   // Default frame-count thresholds (HistorySize=16, MinResolutionChangePeriod=8, MaxConsecutiveOverbudget=2)
   // were authored for 30 FPS (33.3 ms). Scale them with FPS/30 so wall-clock hysteresis stays stable at 60/90/120+ FPS,
   // paired with 5% headroom, 3% change threshold, and smooth scale-up amortization.
   const float fps_scale = std::max(1.f, clamped_fps / 30.f);

   DynamicResTuning tuning;
   tuning.effective_fps = clamped_fps;
   tuning.gpu_headroom_percent = 5.f;
   tuning.change_percentage_threshold = 3.f;
   tuning.frame_weight_exponent = 0.9f;
   tuning.increase_amortization_blend_factor = 0.9f;
   tuning.history_size = std::clamp(int32_t(std::lround(16.f * fps_scale)), 16, 64);
   tuning.min_resolution_change_period = std::clamp(int32_t(std::lround(8.f * fps_scale)), 8, 32);
   tuning.max_consecutive_overbudget_frames = std::clamp(int32_t(std::lround(2.f * fps_scale)), 2, 8);
   return tuning;
}

bool IsDrsUnsupported()
{
   const DrsSupport support = g_drs_support.load(std::memory_order_relaxed);
   return support == DrsSupport::UnsupportedNoCVar || support == DrsSupport::UnsupportedByEngine;
}

bool IsDrsForcedOn()
{
   return !IsDrsUnsupported() && static_cast<DynamicResMode>(Settings::Get(Resolution::Keys::UE_DYNAMIC_RESOLUTION)) == DynamicResMode::On;
}

bool IsDrsActive()
{
   return IsDrsForcedOn() || (!IsDrsUnsupported() && g_scaling_mode.load(std::memory_order_relaxed) == ActiveScalingMode::DynamicRes);
}

bool IsTsrActiveCvar()
{
   return Console::Get<int32_t>(AA_METHOD_NAME).value_or(0) == UE_AA_METHOD_TSR ||
      Console::Get<int32_t>(TAA_ALGORITHM_NAME).value_or(0) == UE_TAA_ALGO_TSR;
}

bool IsUpsamplingActiveCvar()
{
   return IsTsrActiveCvar() || Console::Get<int32_t>(TAA_UPSAMPLING_NAME).value_or(0) != 0;
}

bool IsResolutionSetting(std::string_view key)
{
   return key == "Luma.Enabled" || key == Resolution::Keys::UE_DYNAMIC_RESOLUTION.key || key == Resolution::Keys::UE_DRS_MIN_SCALE.key ||
      key == Resolution::Keys::UE_DRS_MAX_SCALE.key || key == Resolution::Keys::UE_SCREEN_PERCENTAGE.key || key == Resolution::Keys::UE_MAX_FPS.key;
}

ActiveScalingMode ResolveScalingMode(const ScalingInputs& inputs)
{
   const bool is_scaled = inputs.resolution_scale < MAX_SCALE_PERCENT - 0.1f;
   if (!inputs.drs_unsupported)
   {
      if (inputs.setting_mode == DynamicResMode::On)
         return ActiveScalingMode::DynamicRes;
      // In user-setting mode the game's DRS may be off, so a manual scale wins.
      const OperationMode game_mode = inputs.game_operation_mode.value_or(OperationMode::Off);
      if (inputs.setting_mode == DynamicResMode::GameDefault && game_mode != OperationMode::Off && (game_mode != OperationMode::UserSetting || !is_scaled))
         return ActiveScalingMode::DynamicRes;
   }
   if (!is_scaled)
      return ActiveScalingMode::None;
   const TemporalUpscaler best = inputs.BestUpscaler();
   if (best == TemporalUpscaler::Tsr)
      return ActiveScalingMode::ScreenPctTaau;
   if (best == TemporalUpscaler::Taau && inputs.resolution_scale >= TAAU_MIN_SCALE_PERCENT)
      return ActiveScalingMode::ScreenPctTaau;
   return ActiveScalingMode::ScreenPctEarlyScaling;
}

int32_t ComputeTaaSamples(float upscale_ratio)
{
   return int32_t(std::clamp(std::ceil(BASE_TAA_SAMPLES * upscale_ratio * upscale_ratio), BASE_TAA_SAMPLES, MAX_TAA_SAMPLES));
}

// Under state_mutex, as are the helpers below
ScalingInputs ReadScalingInputs()
{
   const std::optional<int32_t> game_op = cvars.operation_mode.IsOwned() ? cvars.operation_mode.Original() : Console::Get<int32_t>(OPERATION_MODE_NAME);
   return {
      .luma_enabled = Settings::IsEnabled(),
      .setting_mode = static_cast<DynamicResMode>(Settings::Get(Resolution::Keys::UE_DYNAMIC_RESOLUTION)),
      .game_operation_mode = game_op ? std::optional<OperationMode>(static_cast<OperationMode>(*game_op)) : std::nullopt,
      .resolution_scale = g_allow_screen_percentage.load(std::memory_order_relaxed) ? Settings::Get(Resolution::Keys::UE_SCREEN_PERCENTAGE) : MAX_SCALE_PERCENT,
      .drs_unsupported = IsDrsUnsupported(),
      .has_ue5_aa_method = Console::Get<int32_t>(AA_METHOD_NAME).has_value(),
      .has_taa_algorithm = Console::Get<int32_t>(TAA_ALGORITHM_NAME).has_value(),
      .has_taau = Console::Get<int32_t>(TAA_UPSAMPLING_NAME).has_value(),
   };
}

void UpdateSamples()
{
   std::optional<int32_t> desired = sr_samples ? sr_samples : scale_samples;
   // TAAU/TSR multiply r.TemporalAASamples by the squared upscale ratio themselves
   if (desired && IsUpsamplingActiveCvar())
      desired = int32_t(BASE_TAA_SAMPLES);
   if (desired == cvars.taa_samples.Target())
      return;
   if (desired)
      cvars.taa_samples.Set(*desired);
   else
      cvars.taa_samples.Restore();
}

// The game's window when it's in front (MonitorFromWindow picks the primary display otherwise)
HWND FindGameWindow()
{
   HWND window = GetForegroundWindow();
   DWORD process_id = 0;
   return window && GetWindowThreadProcessId(window, &process_id) && process_id == GetCurrentProcessId() ? window : nullptr;
}

// Below 50% needs TSR (supports down to 25% natively) or early scaling (render target resizing) for fixed Resolution Scale.
void UpdateScaleRanges()
{
   if (scale_ranges_set)
      return;
   scale_ranges_set = true;
   const bool has_tsr = Console::Get<int32_t>(AA_METHOD_NAME).has_value() || Console::Get<int32_t>(TAA_ALGORITHM_NAME).has_value();
   const Settings::Range drs_range = {has_tsr ? MIN_SCALE_PERCENT : TAAU_MIN_SCALE_PERCENT, MAX_SCALE_PERCENT};
   Settings::SetRange(Resolution::Keys::UE_DRS_MIN_SCALE.key, drs_range);
   Settings::SetRange(Resolution::Keys::UE_DRS_MAX_SCALE.key, drs_range);
   const bool below_taau = has_tsr || Console::Get<int32_t>(RT_RESIZE_METHOD_NAME).has_value();
   Settings::SetRange(Resolution::Keys::UE_SCREEN_PERCENTAGE.key, {below_taau ? MIN_SCALE_PERCENT : TAAU_MIN_SCALE_PERCENT, MAX_SCALE_PERCENT});
}

// True once, when the refresh rate of the game's display bounds the setting. Waits for its window: another display's could clamp the saved value.
bool UpdateMaxFpsRange()
{
   const HWND window = max_fps_range_set ? nullptr : FindGameWindow();
   if (!window)
      return false;
   max_fps_range_set = true;
   const uint32_t refresh_hz = System::Display::GetMaxRefreshRate(window);
   return refresh_hz > 0 && Settings::SetRange(Resolution::Keys::UE_MAX_FPS.key, Settings::Range{0.f, float(refresh_hz)});
}

void UpdateDrsSupport()
{
   if (!Console::Get<int32_t>(OPERATION_MODE_NAME))
   {
      if (g_drs_support.exchange(DrsSupport::UnsupportedNoCVar, std::memory_order_relaxed) != DrsSupport::UnsupportedNoCVar)
         Log::Info("UE::Resolution: r.DynamicRes.OperationMode not found, using the resolution scale instead of DRS");
      return;
   }
   if (g_drs_support.load(std::memory_order_relaxed) == DrsSupport::UnsupportedNoCVar)
      g_drs_support.store(DrsSupport::Unknown, std::memory_order_relaxed);
   if (IsDrsForcedOn())
      UnlockDrs();
   else
      RelockDrs();
}

void UpdateDrsCheck(bool forced_drs, float max_scale)
{
   const DrsSupport support = g_drs_support.load(std::memory_order_relaxed);
   if (!forced_drs || max_scale >= DRS_VERIFY_MAX_SCALE_PERCENT)
   {
      drs_check.reset();
      if (support == DrsSupport::Checking)
         g_drs_support.store(DrsSupport::Unknown, std::memory_order_relaxed);
   }
   else if (support != DrsSupport::Supported && (!drs_check || std::abs(drs_check->max_scale - max_scale) > 0.5f))
   {
      drs_check = DrsCheck{.max_scale = max_scale};
      g_drs_support.store(DrsSupport::Checking, std::memory_order_relaxed);
   }
}

// Priority: Luma's Max FPS, t.MaxFPS, smoothed max FPS, non-default game frame time budget, display refresh rate, 60 fps.
float DetectTargetFps()
{
   budget_max_fps = Console::Get<float>(MAX_FPS_NAME);
   if (const float max_fps = Settings::Get(Resolution::Keys::UE_MAX_FPS); max_fps > 0.f)
      return max_fps;
   const auto is_valid = [](std::optional<float> fps) { return fps && *fps >= MIN_TARGET_FPS && *fps <= MAX_TARGET_FPS; };
   if (is_valid(budget_max_fps))
      return *budget_max_fps;
   if (const std::optional<float> smoothed_fps = GetSmoothedMaxFps(); is_valid(smoothed_fps))
      return *smoothed_fps;
   const std::optional<float> budget_ms = cvars.frame_time_budget.IsOwned() ? cvars.frame_time_budget.Original() : Console::Get<float>(FRAME_TIME_BUDGET_NAME);
   if (budget_ms && *budget_ms > 1.f && *budget_ms < 200.f && std::abs(*budget_ms - DEFAULT_FRAME_TIME_BUDGET_MS) > 0.1f)
      return 1000.f / *budget_ms;
   if (const float refresh_hz = float(System::Display::GetRefreshRate(FindGameWindow())); is_valid(refresh_hz))
      return refresh_hz;
   return 60.f;
}

// 0 leaves it to the game (its own frame rate option writes it)
void ApplyMaxFps()
{
   if (const float wanted = Settings::Get(Resolution::Keys::UE_MAX_FPS); wanted > 0.f)
      cvars.max_fps.Set(wanted);
   else
      cvars.max_fps.Restore();
}

float ApplyDynamicRes(float min_scale, float max_scale)
{
   const DynamicResTuning tuning = ComputeDynamicResTuning(DetectTargetFps());
   cvars.drs_min_scale.Set(min_scale);
   cvars.drs_max_scale.Set(max_scale);
   cvars.frame_time_budget.Set(1000.f / tuning.effective_fps);
   cvars.gpu_headroom.Set(tuning.gpu_headroom_percent);
   cvars.history_size.Set(tuning.history_size);
   cvars.min_change_period.Set(tuning.min_resolution_change_period);
   cvars.max_overbudget_frames.Set(tuning.max_consecutive_overbudget_frames);
   cvars.change_threshold.Set(tuning.change_percentage_threshold);
   cvars.frame_weight_exponent.Set(tuning.frame_weight_exponent);
   cvars.increase_blend_factor.Set(tuning.increase_amortization_blend_factor); // Ignored if absent
   return tuning.effective_fps;
}

void RestoreDynamicRes()
{
   cvars.drs_min_scale.Restore();
   cvars.drs_max_scale.Restore();
   cvars.frame_time_budget.Restore();
   cvars.gpu_headroom.Restore();
   cvars.history_size.Restore();
   cvars.min_change_period.Restore();
   cvars.max_overbudget_frames.Restore();
   cvars.change_threshold.Restore();
   cvars.frame_weight_exponent.Restore();
   cvars.increase_blend_factor.Restore();
}

// Early scaling needs BufferSize == ViewRect, so that InUV stays in [0, 1].
// Priority when forcing temporal upscaling: TSR > TAAU > TAA (CVar existence only, no version checks).
void ApplyUpsampling(const ScalingInputs& inputs, TemporalUpscaler upscaler, bool early_scaling)
{
   if (upscaler == TemporalUpscaler::Tsr)
   {
      if (inputs.has_ue5_aa_method)
         cvars.aa_method.Set(UE_AA_METHOD_TSR);
      else if (inputs.has_taa_algorithm)
         cvars.taa_algorithm.Set(UE_TAA_ALGO_TSR);
      if (inputs.has_taau)
         cvars.taa_upsampling.Set(1);
   }
   else if (upscaler == TemporalUpscaler::Taau)
   {
      cvars.aa_method.Restore();
      cvars.taa_algorithm.Restore();
      cvars.taa_upsampling.Set(1);
   }
   else
   {
      cvars.aa_method.Restore();
      cvars.taa_algorithm.Restore();
      cvars.taa_upsampling.Set(0);
   }
   cvars.secondary_screen_percentage.Set(100.f);
   if (early_scaling)
      cvars.rt_resize_method.Set(0);
   else
      cvars.rt_resize_method.Restore();
}

void RestoreUpsampling()
{
   cvars.aa_method.Restore();
   cvars.taa_algorithm.Restore();
   cvars.taa_upsampling.Restore();
   cvars.secondary_screen_percentage.Restore();
   cvars.rt_resize_method.Restore();
}

void ApplyControls()
{
   if (!Console::GetManager())
   {
      std::scoped_lock lock(status_mutex);
      g_resolution_status = "No console manager";
      return;
   }
   UpdateScaleRanges();

   if (!Settings::IsEnabled())
   {
      applied_inputs = ReadScalingInputs();
      RelockDrs();
      drs_check.reset();
      cvars.max_fps.Restore();
      cvars.operation_mode.Restore();
      RestoreDynamicRes();
      cvars.screen_percentage.Restore();
      RestoreUpsampling();
      scale_samples.reset();
      sr_samples.reset();
      UpdateSamples();
      g_scaling_mode.store(ActiveScalingMode::None, std::memory_order_relaxed);
      g_early_scaling_active.store(false, std::memory_order_relaxed);
      g_drs_cpu_bound_risk.store(false, std::memory_order_relaxed);
      if (last_summary != "Disabled")
      {
         last_summary = "Disabled";
         Log::Info("UE::Resolution: restored game CVars (Luma disabled)");
         std::scoped_lock lock(status_mutex);
         g_resolution_status = "Disabled";
      }
      return;
   }

   UpdateDrsSupport();

   const ScalingInputs inputs = ReadScalingInputs();
   applied_inputs = inputs;
   const ActiveScalingMode mode = ResolveScalingMode(inputs);
   const bool forced_drs = mode == ActiveScalingMode::DynamicRes && inputs.setting_mode == DynamicResMode::On;
   const auto [min_scale, max_scale] = std::minmax({Settings::Get(Resolution::Keys::UE_DRS_MIN_SCALE), Settings::Get(Resolution::Keys::UE_DRS_MAX_SCALE)});

   ApplyMaxFps();
   if (inputs.drs_unsupported || inputs.setting_mode == DynamicResMode::GameDefault)
      cvars.operation_mode.Restore();
   else
      cvars.operation_mode.Set(static_cast<int32_t>(inputs.setting_mode == DynamicResMode::On ? OperationMode::On : OperationMode::Off));
   UpdateDrsCheck(forced_drs, max_scale);

   std::string summary;
   switch (mode)
   {
   case ActiveScalingMode::DynamicRes:
   {
      const float target_fps = ApplyDynamicRes(min_scale, max_scale);
      cvars.screen_percentage.Restore();
      ApplyUpsampling(inputs, inputs.BestUpscaler(), false);
      scale_samples = ComputeTaaSamples(MAX_SCALE_PERCENT / min_scale);
      summary = std::format("DRS {:.0f}-{:.0f}%, ~{:.0f} fps", min_scale, max_scale, target_fps);
      break;
   }
   case ActiveScalingMode::ScreenPctTaau:
   case ActiveScalingMode::ScreenPctEarlyScaling:
   {
      RestoreDynamicRes();
      const bool early_scaling = mode == ActiveScalingMode::ScreenPctEarlyScaling;
      const TemporalUpscaler upscaler = early_scaling ? TemporalUpscaler::Taa : inputs.BestUpscaler();
      const char* upscaler_label = early_scaling ? "early scaling" : (upscaler == TemporalUpscaler::Tsr ? "TSR" : "TAAU");
      cvars.screen_percentage.Set(inputs.resolution_scale);
      ApplyUpsampling(inputs, upscaler, early_scaling);
      scale_samples = ComputeTaaSamples(MAX_SCALE_PERCENT / inputs.resolution_scale);
      summary = std::format("resolution scale {:.0f}% ({})", inputs.resolution_scale, upscaler_label);
      break;
   }
   case ActiveScalingMode::None:
      RestoreDynamicRes();
      cvars.screen_percentage.Restore();
      RestoreUpsampling();
      scale_samples.reset();
      summary = "game resolution";
      break;
   }
   UpdateSamples();
   g_scaling_mode.store(mode, std::memory_order_relaxed);

   summary = std::format("mode={}, {}{}", static_cast<int32_t>(inputs.setting_mode), summary, inputs.drs_unsupported ? " (DRS unsupported)" : "");
   if (summary == last_summary)
      return;
   last_summary = summary;
   Log::Info("UE::Resolution: {}", summary);
   std::scoped_lock lock(status_mutex);
   g_resolution_status = std::move(summary);
}

void OnSettingChanged(const Settings::Setting& setting, const Settings::Value&)
{
   if (!IsResolutionSetting(setting.key))
      return;
   // Min above max moves max up, max below min moves min down: the nested change applies them both
   const float min_scale = Settings::Get(Resolution::Keys::UE_DRS_MIN_SCALE);
   const float max_scale = Settings::Get(Resolution::Keys::UE_DRS_MAX_SCALE);
   if (min_scale > max_scale)
   {
      if (setting.key == Resolution::Keys::UE_DRS_MIN_SCALE.key)
         Settings::Set(Resolution::Keys::UE_DRS_MAX_SCALE, min_scale);
      else
         Settings::Set(Resolution::Keys::UE_DRS_MIN_SCALE, max_scale);
      return;
   }
   ApplyResolutionControls();
}
} // namespace

void SyncTemporalAASamples(uint2 render_size, uint2 output_size, bool sr_active)
{
   std::scoped_lock lock(state_mutex);
   if (sr_active)
   {
      if (!render_size.y || !output_size.y)
         return;
      sr_samples = ComputeTaaSamples(float(output_size.y) / float(render_size.y));
   }
   else
      sr_samples.reset();
   UpdateSamples();
}

void RegisterConsoleTweaks()
{
   static const std::array tweaks = {
      Settings::WithSchema(FORCE_TAA, {ADVANCED_TABLE, "ForceTAA"}, false, Settings::Setting{
                                                                              .label = "Force temporal anti-aliasing",
                                                                              .section = Settings::Section::UnrealEngine,
                                                                              .category = "Unreal Engine - Advanced",
                                                                           }),
      Settings::WithSchema(SCALE_SHADOWS, {ADVANCED_TABLE, "ScaleShadowsWithAspectRatio"}, false, Settings::Setting{
                                                                                                     .label = "Scale shadow resolution for wider displays",
                                                                                                     .section = Settings::Section::UnrealEngine,
                                                                                                     .category = "Unreal Engine - Advanced",
                                                                                                  }),
   };
   Settings::Register(tweaks, Settings::Kind::Luma);
}

void UpdateConsoleTweaks(ConsoleTweaks& state, uint2 output, bool sr_active, bool enabled)
{
   const bool screen_pct_scaling = IsScreenPercentageScalingActive();
   const bool resolution_owns_upscaler = screen_pct_scaling || g_scaling_mode.load(std::memory_order_relaxed) == ActiveScalingMode::DynamicRes;
   const bool force = enabled && (sr_active || Settings::Get(FORCE_TAA));
   // Automatically force 100% screen percentage for UE 4 when neither AA, SR nor our upscaling scale is active.
   const bool check_scale = enabled && !force && !screen_pct_scaling;
   constexpr auto DEFAULT_AA_NAME = L"r.DefaultFeature.AntiAliasing";
   constexpr auto QUALITY_NAME = L"r.PostProcessAAQuality";
   constexpr int32_t TAA_QUALITY_VALUE = 6;
   auto apply = [](bool& owned, const wchar_t* name, bool wanted, Console::Value value) {
      if (wanted)
      {
         const bool was_owned = owned;
         owned = Console::Set(name, value) || owned;
         if (!was_owned && owned)
            Log::Info("UE::ConsoleTweaks: overriding {}", Utils::Strings::ToUtf8(name));
      }
      else if (owned && Console::Restore(name))
      {
         owned = false;
         Log::Info("UE::ConsoleTweaks: restored {}", Utils::Strings::ToUtf8(name));
      }
   };
   int32_t default_aa = -1;
   int32_t aa_method = -1;
   int32_t taa_algorithm = -1;
   int32_t taa_upsampling = -1;
   int32_t quality = -1;
   if (resolution_owns_upscaler)
   {
      // Release ownership without overwriting CVars while Resolution owns them.
      state.aa_method = false;
      state.taa_algorithm = false;
      state.taa_upsampling = false;
   }
   if (force || check_scale || state.default_aa || state.aa_method || state.taa_algorithm || state.taa_upsampling || state.quality)
   {
      default_aa = Console::Get<int32_t>(DEFAULT_AA_NAME).value_or(-1);
      aa_method = Console::Get<int32_t>(AA_METHOD_NAME).value_or(-1);
      taa_algorithm = Console::Get<int32_t>(TAA_ALGORITHM_NAME).value_or(-1);
      taa_upsampling = Console::Get<int32_t>(TAA_UPSAMPLING_NAME).value_or(-1);
      quality = Console::Get<int32_t>(QUALITY_NAME).value_or(-1);
      // Priority: TSR (UE5 r.AntiAliasingMethod=4 or UE4 Gen5 r.TemporalAA.Algorithm=1) > TAAU (r.TemporalAA.Upsampling=1) > TAA.
      const int32_t desired_aa = aa_method >= 0 ? UE_AA_METHOD_TSR : UE_AA_METHOD_TAA;
      apply(state.default_aa, DEFAULT_AA_NAME, force && default_aa >= 0 && (default_aa != desired_aa || state.default_aa), desired_aa);
      if (!resolution_owns_upscaler)
      {
         apply(state.aa_method, AA_METHOD_NAME, force && aa_method >= 0 && (aa_method != UE_AA_METHOD_TSR || state.aa_method), UE_AA_METHOD_TSR);
         apply(state.taa_algorithm, TAA_ALGORITHM_NAME,
            force && aa_method < 0 && taa_algorithm >= 0 && (taa_algorithm != UE_TAA_ALGO_TSR || state.taa_algorithm), UE_TAA_ALGO_TSR);
         apply(state.taa_upsampling, TAA_UPSAMPLING_NAME,
            force && taa_upsampling >= 0 && (taa_upsampling != 1 || state.taa_upsampling), int32_t(1));
      }
      apply(state.quality, QUALITY_NAME, force && quality >= 0 && (quality != TAA_QUALITY_VALUE || state.quality), TAA_QUALITY_VALUE);
   }
   // Disable game-shipped UE upscaler plugins (FSR 2/3/4, DLSS, XeSS) while Luma SR is active so UE routes to TSR/TAAU/TAA.
   static constexpr std::array<const wchar_t*, 5> NATIVE_SR_CVARS = {
      L"r.FidelityFX.FSR2.Enabled",
      L"r.FidelityFX.FSR3.Enabled",
      L"r.FidelityFX.FSR4.Enabled",
      L"r.NGX.DLSS.Enable",
      L"r.XeSS.Enabled",
   };
   const bool disable_native_sr = enabled && sr_active;
   for (size_t i = 0; i < NATIVE_SR_CVARS.size(); ++i)
   {
      const bool active_or_owned = state.disable_native_sr[i] || Console::Get<int32_t>(NATIVE_SR_CVARS[i]).value_or(0) != 0;
      apply(state.disable_native_sr[i], NATIVE_SR_CVARS[i], disable_native_sr && active_or_owned, int32_t(0));
   }
   const bool force_screen_100 = enabled && !screen_pct_scaling &&
      Settings::Find(Resolution::Keys::UE_FORCE_SCREEN_PERCENTAGE_100.key) &&
      Settings::Get(Resolution::Keys::UE_FORCE_SCREEN_PERCENTAGE_100) &&
      !IsDrsForcedOn();
   const bool native = !screen_pct_scaling && (force_screen_100 || (check_scale && aa_method < 0 && (default_aa == 0 || quality == 0)));
   if (screen_pct_scaling)
   {
      // Release ownership without overwriting r.ScreenPercentage / SecondaryScreenPercentage while Resolution owns them.
      state.primary = false;
      state.secondary = false;
   }
   else
   {
      apply(state.primary, L"r.ScreenPercentage", native, 100.f);
      apply(state.secondary, L"r.SecondaryScreenPercentage.GameViewport", enabled, 100.f);
   }

   const bool early_scaling = enabled && IsEarlyScalingFallbackActive();
   // Compute variants dispatch render-size thread groups, which can't fill a scaled target.
   const auto prefer_pixel = [&](bool& owned, const wchar_t* name) {
      apply(owned, name, early_scaling && (owned || Console::Get<int32_t>(name).value_or(0) != 0), int32_t(0));
   };
   prefer_pixel(state.post_process_compute, L"r.PostProcessing.PreferCompute");
   prefer_pixel(state.motion_blur_compute, L"r.MotionBlur.PreferCompute");

   const bool disable_mb = early_scaling &&
      Settings::Find(Resolution::Keys::UE_DISABLE_MOTION_BLUR_EARLY_SCALING.key) &&
      Settings::Get(Resolution::Keys::UE_DISABLE_MOTION_BLUR_EARLY_SCALING);
   apply(state.motion_blur, L"r.MotionBlurQuality", disable_mb && Console::Get<int32_t>(L"r.MotionBlurQuality").has_value(), int32_t(0));

   constexpr auto shadow = L"r.Shadow.MaxCSMResolution";
   constexpr double reference = 16.0 / 9.0;
   const double aspect = output.y ? double(output.x) / output.y : 0;
   if (enabled && Settings::Get(SCALE_SHADOWS) && aspect > reference)
   {
      auto current = Console::Get<int32_t>(shadow);
      if (current && *current > 0 && *current <= 16384)
      {
         if (*current != state.shadow_target) state.shadow_base = *current;
         const double scale = std::sqrt((aspect * aspect + 1) / (reference * reference + 1));
         const auto target = int32_t(std::lround(std::min(16384.0, state.shadow_base * scale)));
         if (Console::Set(shadow, target))
         {
            if (state.shadow_target != target)
               Log::Info("UE::ConsoleTweaks: r.Shadow.MaxCSMResolution {} -> {}", state.shadow_base, target);
            state.shadow_target = target;
         }
      }
   }
   else if (state.shadow_target && Console::Restore(shadow))
   {
      Log::Info("UE::ConsoleTweaks: restored r.Shadow.MaxCSMResolution");
      state.shadow_target = 0;
   }

   const std::string summary = std::format("taa={}, screen100={}, mb={}, compute={}, shadow={}",
      state.default_aa || state.aa_method || state.taa_algorithm || state.taa_upsampling || state.quality ? "forced" : "auto",
      screen_pct_scaling ? "upscaling" : (state.primary || state.secondary ? "100%" : "auto"),
      state.motion_blur ? "off(early)" : "auto",
      state.post_process_compute || state.motion_blur_compute ? "off(early)" : "auto",
      state.shadow_target ? std::to_string(state.shadow_target) : "auto");
   std::scoped_lock lock(status_mutex);
   g_tweaks_status = summary;
}

void EnableResolutionControls(const ResolutionConfig& config)
{
   g_allow_screen_percentage.store(config.allow_screen_percentage, std::memory_order_relaxed);
   if (!Settings::Find(Resolution::Keys::UE_DYNAMIC_RESOLUTION.key))
   {
      static const std::array SETTINGS = {
         Settings::WithSchema(Resolution::Keys::UE_DYNAMIC_RESOLUTION, {RESOLUTION_TABLE, "DynamicResolution"}, static_cast<int32_t>(DynamicResMode::GameDefault), Settings::Setting{
                                                                                                                                                                      .label = "Dynamic Resolution",
                                                                                                                                                                      .tooltip = "Adjusts the render resolution to hold the frame rate.\n"
                                                                                                                                                                                 "Game Default: the game's own setting.\n"
                                                                                                                                                                                 "Off: always disabled.\n"
                                                                                                                                                                                 "On: always enabled, between the minimum and maximum resolution scale.",
                                                                                                                                                                      .section = Settings::Section::UnrealEngine,
                                                                                                                                                                      .category = "Unreal Engine - Resolution",
                                                                                                                                                                      .enum_labels = DYNAMIC_RES_MODE_LABELS,
                                                                                                                                                                      .is_visible = [] { return !IsDrsUnsupported(); },
                                                                                                                                                                   }),
         Settings::WithSchema(Resolution::Keys::UE_DRS_MIN_SCALE, {RESOLUTION_TABLE, "MinScale"}, TAAU_MIN_SCALE_PERCENT, Settings::Setting{
                                                                                                                             .label = "Minimum Resolution Scale",
                                                                                                                             .tooltip = "The lowest render resolution that dynamic resolution can drop to, as a percentage of the output resolution.",
                                                                                                                             .section = Settings::Section::UnrealEngine,
                                                                                                                             .category = "Unreal Engine - Resolution",
                                                                                                                             .range = Settings::Range{TAAU_MIN_SCALE_PERCENT, MAX_SCALE_PERCENT},
                                                                                                                             .format = "%.0f%%",
                                                                                                                             .live = true,
                                                                                                                             .is_visible = &IsDrsActive,
                                                                                                                          }),
         Settings::WithSchema(Resolution::Keys::UE_DRS_MAX_SCALE, {RESOLUTION_TABLE, "MaxScale"}, MAX_SCALE_PERCENT, Settings::Setting{
                                                                                                                        .label = "Maximum Resolution Scale",
                                                                                                                        .tooltip = "The highest render resolution that dynamic resolution can reach, as a percentage of the output resolution.",
                                                                                                                        .section = Settings::Section::UnrealEngine,
                                                                                                                        .category = "Unreal Engine - Resolution",
                                                                                                                        .range = Settings::Range{TAAU_MIN_SCALE_PERCENT, MAX_SCALE_PERCENT},
                                                                                                                        .format = "%.0f%%",
                                                                                                                        .live = true,
                                                                                                                        .is_visible = &IsDrsActive,
                                                                                                                     }),
         Settings::WithSchema(Resolution::Keys::UE_SCREEN_PERCENTAGE, {RESOLUTION_TABLE, "ScreenPercentage"}, MAX_SCALE_PERCENT, Settings::Setting{
                                                                                                                                    .label = "Resolution Scale",
                                                                                                                                    .tooltip = "The render resolution, as a percentage of the output resolution. Lower is faster, and Super Resolution upscales it. 100% leaves it to the game.",
                                                                                                                                    .section = Settings::Section::UnrealEngine,
                                                                                                                                    .category = "Unreal Engine - Resolution",
                                                                                                                                    .range = Settings::Range{MIN_SCALE_PERCENT, MAX_SCALE_PERCENT},
                                                                                                                                    .format = "%.0f%%",
                                                                                                                                    .live = true,
                                                                                                                                    .is_visible = [] { return g_allow_screen_percentage.load(std::memory_order_relaxed) && !IsDrsActive(); },
                                                                                                                                 }),
         Settings::WithSchema(Resolution::Keys::UE_DISABLE_MOTION_BLUR_EARLY_SCALING, {RESOLUTION_TABLE, "DisableMotionBlurEarlyScaling"}, false, Settings::Setting{
                                                                                                                                                     .label = "Disable Motion Blur During Early Scaling",
                                                                                                                                                     .tooltip = "Sets r.MotionBlurQuality = 0 while the early post-process scaling fallback is active. Only needed if motion blur still shows artifacts there.",
                                                                                                                                                     .section = Settings::Section::UnrealEngine,
                                                                                                                                                     .category = "Unreal Engine - Resolution",
                                                                                                                                                     .visibility = Settings::Visibility::Development,
                                                                                                                                                     .live = true,
                                                                                                                                                  }),
         Settings::WithSchema(Resolution::Keys::UE_MAX_FPS, {RESOLUTION_TABLE, "MaxFps"}, 0.f, Settings::Setting{
                                                                                                  .label = "Frame Rate Limit",
                                                                                                  .tooltip = "Up to the display's refresh rate. 0 leaves it to the game's own frame rate option.",
                                                                                                  .section = Settings::Section::UnrealEngine,
                                                                                                  .category = "Unreal Engine - Resolution",
                                                                                                  .range = Settings::Range{0.f, MAX_FPS_LIMIT},
                                                                                                  .format = "%.0f fps",
                                                                                                  .live = true,
                                                                                               }),
         Settings::WithSchema(Resolution::Keys::UE_FORCE_SCREEN_PERCENTAGE_100, {RESOLUTION_TABLE, "ForceScreenPercentage100"}, false, Settings::Setting{
                                                                                                                                          .label = "Force 100% Screen Percentage",
                                                                                                                                          .tooltip = "Forces r.ScreenPercentage and r.SecondaryScreenPercentage.GameViewport to 100%.",
                                                                                                                                          .section = Settings::Section::UnrealEngine,
                                                                                                                                          .category = "Unreal Engine - Resolution",
                                                                                                                                          .visibility = Settings::Visibility::Development,
                                                                                                                                       }),
      };
      Settings::Register(SETTINGS, Settings::Kind::Luma);
      auto drs_unavailable_reason = []() -> std::optional<std::string> {
         if (IsDrsUnsupported())
            return "Not supported by this game or graphics API, Resolution Scale is used instead";
         return std::nullopt;
      };
      static const Settings::Compatibility::Rule rules[] = {
         {
            .id = "ue.DynamicResolution",
            .setting = Resolution::Keys::UE_DYNAMIC_RESOLUTION.key,
            .check = drs_unavailable_reason,
         },
         {
            .id = "ue.DrsMinScale",
            .setting = Resolution::Keys::UE_DRS_MIN_SCALE.key,
            .check = drs_unavailable_reason,
         },
         {
            .id = "ue.DrsMaxScale",
            .setting = Resolution::Keys::UE_DRS_MAX_SCALE.key,
            .check = drs_unavailable_reason,
         },
         {
            .id = "ue.ForceScreenPercentage100",
            .setting = Resolution::Keys::UE_FORCE_SCREEN_PERCENTAGE_100.key,
            .check = []() -> std::optional<std::string> {
               if (IsDrsForcedOn())
                  return "Dynamic Resolution is active";
               if (IsScreenPercentageScalingActive())
                  return "Resolution Scale is active";
               return std::nullopt;
            },
         },
      };
      Settings::Compatibility::Register(rules);
      Settings::AddChangeListener(&OnSettingChanged);
   }
   Settings::SetDefault(Resolution::Keys::UE_DYNAMIC_RESOLUTION, std::clamp(config.default_dynamic_resolution_mode, static_cast<int32_t>(DynamicResMode::GameDefault), static_cast<int32_t>(DynamicResMode::On)));
   Settings::SetDefault(Resolution::Keys::UE_DRS_MIN_SCALE, config.default_min_screen_percentage);
   Settings::SetDefault(Resolution::Keys::UE_DRS_MAX_SCALE, config.default_max_screen_percentage);
}

void InitializeDynamicResolution()
{
   std::scoped_lock lock(state_mutex);
   if (!Console::GetManager() || !ReadDrsPeLayout(GetModuleHandleW(nullptr), drs_pe))
      return;
   const bool has_operation_mode = bool(Console::FindVariable(OPERATION_MODE_NAME));
   if (has_operation_mode)
      FindDrsUnlockTarget();
#if defined(_M_X64)
   if (!Console::FindVariable(GPU_TIMING_METHOD_NAME))
   {
      // Removed along with RHIGetGPUFrameCycles in 5.6
      trusts_gpu_time = has_operation_mode;
      return;
   }
   for (const uintptr_t ref : FindCvarRefs(GPU_TIMING_METHOD_NAME))
      for (const uint8_t* load : FindDrsRipMovLoads(drs_pe, ref))
         if (const auto found = FindGpuTimeTarget(drs_pe, load))
            gpu_time_target = found;
   trusts_gpu_time = gpu_time_target && !gpu_time_target->idle_removed_flag;
   gpu_time_missing = !gpu_time_target;
#else
   (void)has_operation_mode;
#endif
}

void ApplyResolutionControls()
{
   if (!Settings::Find(Resolution::Keys::UE_DYNAMIC_RESOLUTION.key))
      return;
   std::scoped_lock lock(state_mutex);
   ApplyControls();
}

void UpdateDynamicResolution(const DeviceData& device_data)
{
   if (!Settings::Find(Resolution::Keys::UE_DYNAMIC_RESOLUTION.key))
      return;
   std::scoped_lock lock(state_mutex);
   bool apply = UpdateMaxFpsRange();
   if (applied_inputs)
   {
      const bool enabled = Settings::IsEnabled();
      // The engine can finish starting after the runtime check gave up
      if (enabled && static_cast<DynamicResMode>(Settings::Get(Resolution::Keys::UE_DYNAMIC_RESOLUTION)) == DynamicResMode::On && (IsWaitingForDrsEngine() || !IsDrsUnsupported()) && UnlockDrs())
      {
         g_drs_support.store(DrsSupport::Unknown, std::memory_order_relaxed);
         drs_check.reset();
         apply = true;
      }
      // The game's scalability settings can write r.ScreenPercentage after Luma, on startup or from its menu
      apply |= ReadScalingInputs() != *applied_inputs || (enabled && cvars.screen_percentage.IsOverwritten());
      if (enabled && IsDrsActive() && Settings::Get(Resolution::Keys::UE_MAX_FPS) <= 0.f)
         apply |= Console::Get<float>(MAX_FPS_NAME) != budget_max_fps;
   }
   if (apply || !applied_inputs)
      ApplyControls();

   UpdateGpuTime(device_data.device, Settings::IsEnabled() && IsDrsActive());

   const bool cpu_bound_risk = Settings::IsEnabled() && std::holds_alternative<ID3D11Device*>(device_data.device) && IsDrsForcedOn() && trusts_gpu_time &&
      Settings::Get(Resolution::Keys::UE_DRS_MIN_SCALE) < Settings::Get(Resolution::Keys::UE_DRS_MAX_SCALE);
   if (cpu_bound_risk && !g_drs_cpu_bound_risk.load(std::memory_order_relaxed))
      Log::Warning("UE::Resolution: on DX11 this engine version can drop to the minimum scale when CPU limited (its GPU times include the waits for the CPU); raise the minimum scale if it does");
   g_drs_cpu_bound_risk.store(cpu_bound_risk, std::memory_order_relaxed);
}

void ObserveDrsRuntime(uint2 render_size, uint2 output_size)
{
   if (!render_size.x || !render_size.y || !output_size.x || !output_size.y || g_drs_support.load(std::memory_order_relaxed) != DrsSupport::Checking)
      return;

   std::scoped_lock lock(state_mutex);
   if (!drs_check)
      return;
   const float render_ratio = float(render_size.y) / float(output_size.y);
   if ((render_size.x + 4 < output_size.x && render_size.y + 4 < output_size.y) || render_ratio < 0.985f)
   {
      drs_check.reset();
      g_drs_support.store(DrsSupport::Supported, std::memory_order_relaxed);
      Log::Info("UE::Resolution: DRS verified active ({}x{} / {}x{}; {})", render_size.x, render_size.y, output_size.x, output_size.y, FormatDrsGates(ReadDrsGates()));
      return;
   }
   if (++drs_check->frames < DRS_VERIFY_FRAME_THRESHOLD)
      return;
   const DrsGates gates = ReadDrsGates();
   const std::string gates_text = FormatDrsGates(gates);
   // The game's own choice (menus, loading screens): check again once it lets dynamic resolution run
   if (gates.paused == 1 || (gates.operation_mode >= 0 && static_cast<OperationMode>(gates.operation_mode) != OperationMode::On))
   {
      drs_check->frames = 0;
      if (gates_text != last_drs_gates)
         Log::Info("UE::Resolution: DRS held by the game ({})", gates_text);
      last_drs_gates = gates_text;
      return;
   }
   // UpdateDynamicResolution restores the game's values and switches to the resolution scale
   g_drs_support.store(DrsSupport::UnsupportedByEngine, std::memory_order_relaxed);
   Log::Warning("UE::Resolution: DRS unsupported by game/API (render stayed at {}x{} for {} frames with max_scale={:.0f}%; {}), using the resolution scale instead",
      render_size.x, render_size.y, drs_check->frames, drs_check->max_scale, gates_text);
   drs_check.reset();
}

void SetEarlyScalingFallbackActive(bool active)
{
   g_early_scaling_active.store(active, std::memory_order_relaxed);
}

std::optional<RenderSizeRange> GetRenderSizeRange(uint2 render_size, uint2 output_size)
{
   if (IsDrsUnsupported())
      return std::nullopt;
   const OperationMode mode = static_cast<OperationMode>(Console::Get<int32_t>(OPERATION_MODE_NAME).value_or(static_cast<int32_t>(OperationMode::On)));
   const float default_min = (Console::Get<int32_t>(AA_METHOD_NAME).has_value() || Console::Get<int32_t>(TAA_ALGORITHM_NAME).has_value())
      ? MIN_SCALE_PERCENT
      : TAAU_MIN_SCALE_PERCENT;
   const float min_scale = std::clamp(Console::Get<float>(L"r.DynamicRes.MinScreenPercentage").value_or(default_min), MIN_SCALE_PERCENT, MAX_SCALE_PERCENT) / 100.f;
   const float max_scale = std::clamp(Console::Get<float>(L"r.DynamicRes.MaxScreenPercentage").value_or(MAX_SCALE_PERCENT) / 100.f, min_scale, 1.f);
   const float scale = float(render_size.x) / float(std::max(output_size.x, 1u));
   if (mode == OperationMode::Off || min_scale >= max_scale || scale <= min_scale - 0.01f)
      return std::nullopt;
   const auto scale_size = [&](float s) { return uint2{uint32_t(std::ceil(float(output_size.x) * s)), uint32_t(std::ceil(float(output_size.y) * s))}; };
   return RenderSizeRange{scale_size(min_scale), scale_size(max_scale)};
}

std::string GetResolutionStatus()
{
   if (!Settings::Find(Resolution::Keys::UE_DYNAMIC_RESOLUTION.key))
      return "Skipped";
   std::string status;
   {
      std::scoped_lock lock(status_mutex);
      status = g_resolution_status;
   }
   if (g_drs_support.load(std::memory_order_relaxed) == DrsSupport::Checking)
      status += " [verifying]";
   if (g_drs_cpu_bound_risk.load(std::memory_order_relaxed))
      status += " (DX11: may drop to the minimum when CPU limited)";
   const std::optional<double> d3d11_seconds = Profile::GpuTime::D3D11::GetBusySeconds();
   if (const std::optional<double> seconds = d3d11_seconds ? d3d11_seconds : Profile::GpuTime::D3D12::GetBusySeconds())
      status += std::format(", GPU busy {:.2f} ms", *seconds * 1000.);
   return status;
}

std::string GetConsoleTweaksStatus()
{
   std::scoped_lock lock(status_mutex);
   return g_tweaks_status;
}
} // namespace UE
} // namespace Engine
} // namespace Luma
