#pragma once

#include <array>
#include <cmath>
#include <concepts>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "Common/Device.hpp"
#include "Common/Math.hpp"
#include "DeviceData/DeviceData.hpp"
#include "Hooks/HookFunctions.hpp"
#include "Resources/Resources.hpp"
#include "FidelityFX/Fsr4Models.hpp"
#include "Effects/SuperResolution/SuperResolution.hpp"

#if DEVELOPMENT
namespace Luma {
namespace Trace {
namespace Capture {
struct SrInfo;
} // namespace Capture
} // namespace Trace
} // namespace Luma
#endif

namespace Luma {
namespace Effects {
namespace SR {
enum class Provider : uint8_t
{
   None = 0,
   Auto,
   Dlss,
   Fsr3,
   Fsr4,
   XeSS,
   Count,
};

constexpr size_t TYPE_COUNT = size_t(Type::Count);

constexpr std::string_view GetTypeName(Type type)
{
   switch (type)
   {
   case Type::Dlss: return "DLSS";
   case Type::Fsr3: return "FSR 3";
   case Type::Fsr4: return "FSR 4";
   case Type::XeSS: return "XeSS";
   default: return "None";
   }
}

constexpr bool MatchesProvider(Provider provider, Type type)
{
   switch (provider)
   {
   case Provider::None: return type == Type::None;
   case Provider::Auto: return false;
   case Provider::Dlss: return type == Type::Dlss;
   case Provider::Fsr3: return type == Type::Fsr3;
   case Provider::Fsr4: return type == Type::Fsr4;
   case Provider::XeSS: return type == Type::XeSS;
   default: return false;
   }
}

struct SettingsData
{
   uint32_t output_width = 1;
   uint32_t output_height = 1;
   uint32_t render_width = 1;
   uint32_t render_height = 1;
   bool dynamic_resolution = false;
   bool hdr = true;
   bool inverted_depth = false;
   bool mvs_jittered = false;
   float mvs_x_scale = 1.f;
   float mvs_y_scale = 1.f;
   bool auto_exposure = false;
   uint32_t render_preset = 0;
   bool firefly_swatter = false;
   ::FidelityFX::Fsr4Model fsr4_model = ::FidelityFX::Fsr4Model::Auto;

   bool operator==(const SettingsData& other) const;
};

struct Capabilities
{
   bool initialized = false;
   bool supported = false;
   bool auto_selectable = true;
   uint32_t min_resolution = 32;
   std::string provider_version;
   uint32_t fsr4_supported_models = 0;
   bool requires_dx12_interop = false;
};

struct DrawParams
{
   uint32_t render_width = 0;
   uint32_t render_height = 0;
   float jitter_x = 0.f;
   float jitter_y = 0.f;
   float vert_fov = 0.f;
   float near_plane = 0.01f;
   float far_plane = 1000.f;
   float pre_exposure = 0.f;
   float time_delta = 1.f / 60.f;
   uint64_t frame_index = 0;
   bool reset = false;
   float user_sharpness = -1.f;
   float fsr_velocity_factor = 1.f;
   bool debug_view = false;
};

template <typename ResourceT>
struct DrawInputs
{
   ResourceT* output_color = nullptr;
   ResourceT* source_color = nullptr;
   ResourceT* motion_vectors = nullptr;
   ResourceT* depth_buffer = nullptr;
   ResourceT* exposure = nullptr;
   ResourceT* bias_mask = nullptr;
   ResourceT* transparency_alpha = nullptr;
};

// Compile-time contract satisfied by every per-API SR backend State struct (no virtual inheritance)
template <typename StateT, typename ContextT, typename ResourceT>
concept SrBackend = requires(StateT& state, const StateT& constant, ContextT* ctx, const SettingsData& settings, const DrawInputs<ResourceT>& inputs, const DrawParams& params) {
   { state.capabilities } -> std::convertible_to<const Capabilities&>;
   { UpdateSettings(state, ctx, settings) } -> std::same_as<bool>;
   { Evaluate(state, ctx, inputs, params) } -> std::same_as<bool>;
   { GetJitterPhases(constant) } -> std::same_as<int>;
   { Deinit(state) } -> std::same_as<void>;
   { ReleaseResources(state) } -> std::same_as<void>;
};

struct RuntimeInfo
{
   bool enabled = false;
   Provider provider = Provider::None;
   Type active_provider = Type::None;
   bool drew_this_frame = false;
   bool suppressed = false;
   std::array<Capabilities, TYPE_COUNT> backends = {};
   SettingsData settings = {};
   DrawParams last_draw = {};
   int jitter_phases = 8;
};

// ---- Pure helpers ----

constexpr int GetDefaultJitterPhases()
{
   return 8;
}

constexpr float HaltonSequence(uint32_t index, uint32_t base)
{
   index += 1;
   float result = 0.f;
   const float inv_base = 1.f / float(base);
   float fraction = inv_base;
   while (index > 0)
   {
      result += float(index % base) * fraction;
      index /= base;
      fraction *= inv_base;
   }
   return result - 0.5f;
}

// A device's choice of provider and what its draws did, the same on both APIs. Each API keeps its providers' states and native
// resources itself.
struct Record
{
   std::array<Capabilities, TYPE_COUNT> capabilities = {};
   Type active_provider = Type::None;
   bool drew_this_frame = false;
   // A provider change or a failed draw: the next draw that succeeds starts the provider's history again
   bool force_reset = false;
   SettingsData last_settings;
   DrawParams last_draw;
   int last_jitter_phases = GetDefaultJitterPhases();
};

struct Prepared
{
   SettingsData settings;
   DrawParams params;
};

enum class InputUsage : uint8_t
{
   Required,
   Optional,
   Output,
};

template <typename Resource>
struct InputBinding
{
   uint64_t key;
   Resource* DrawInputs<Resource>::* field;
   InputUsage usage;
};

template <typename Resource>
inline constexpr auto INPUT_BINDINGS = [] {
   using Inputs = DrawInputs<Resource>;
   using Binding = InputBinding<Resource>;
   namespace DB = Resources::Database;
   return std::array{
      Binding{DB::Sr::COLOR, &Inputs::source_color, InputUsage::Required},
      Binding{DB::Scene::DEPTH, &Inputs::depth_buffer, InputUsage::Required},
      Binding{DB::Scene::MOTION_VECTORS, &Inputs::motion_vectors, InputUsage::Required},
      Binding{DB::Sr::OUTPUT, &Inputs::output_color, InputUsage::Output},
      Binding{DB::Sr::EXPOSURE, &Inputs::exposure, InputUsage::Optional},
      Binding{DB::Sr::REACTIVE, &Inputs::bias_mask, InputUsage::Optional},
      Binding{DB::Sr::TRANSPARENCY, &Inputs::transparency_alpha, InputUsage::Optional},
   };
}();

template <typename Resource>
bool HasRequiredInputs(const DrawInputs<Resource>& inputs)
{
   for (const auto& binding : INPUT_BINDINGS<Resource>)
      if (binding.usage != InputUsage::Optional && !(inputs.*binding.field))
         return false;
   return true;
}

void PublishRecord(const Record& record);
// Once the providers are initialized
void ChooseActiveProvider(Record& record);
// At the device's present: the user's choice applied, SRType and the sampler LOD bias set, the record published, the frame's draw
// forgotten
void UpdateAtPresent(Record& record, Device device);
// Empty without an active provider, or below its minimum size
std::optional<Prepared> PrepareDraw(const Record& record, Device device, const DrawOverrides& overrides);
void FinishDraw(Record& record, Device device, const Prepared& prepared, bool succeeded);
#if DEVELOPMENT
Trace::Capture::SrInfo DescribeDraw(const Record& record, const Prepared& prepared, bool succeeded, bool copy_back);
#endif

float GetMipLODBias(float render_height, float output_height);
float GetMipLODBias(Type type, float render_height, float output_height);

Type GetAutoProvider(const std::array<Capabilities, TYPE_COUNT>& backends);
Type ResolveActiveProvider(Provider provider, const std::array<Capabilities, TYPE_COUNT>& backends);
SettingsData BuildSettingsData(const Options& options, const Resolutions& resolutions, const DrawOverrides& overrides);
DrawParams BuildDrawParams(const Resolutions& resolutions, const Camera& camera, const Timing& timing, const DrawOverrides& overrides);

void SetOptions(const Options& options);
const Options& GetOptions();
void Register();
bool IsNeeded();
Provider GetProvider();
uint32_t GetDlssRenderPreset();
float GetFsrVelocityFactor();
bool IsDebugViewEnabled();
float GetCustomPreExposure();

Hooks::D3D12::Functions GetD3D12Functions();

// Runtime status snapshot (any thread) for UI, luma_status, and luma_sr_state
void PublishRuntimeInfo(const RuntimeInfo& info);
RuntimeInfo GetRuntimeInfo();
std::array<bool, size_t(Provider::Count)> GetD3D11InteropRequirements();

// Updates sampler LOD bias offset from current SR type and resolutions (unless Development custom bias is active)
void UpdateSamplerLodBias(Device device, Type active_provider, bool taa_detected, uint32_t render_height, uint32_t output_height);
} // namespace SR
} // namespace Effects
} // namespace Luma
