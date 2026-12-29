#include "Effects/SuperResolution/SuperResolutionModule.hpp"
#include "Effects/SuperResolution/SuperResolutionKeys.hpp"

#include <algorithm>
#include <array>
#include <cfloat>
#include <cmath>
#include <mutex>
#include <string_view>

#include "Game/GameRegistry.hpp"
#include "Resources/LumaCBuffers.hpp"
#include "Resources/ResourceScaling.hpp"
#include "Resources/SamplerMirrors.hpp"
#include "Settings/Settings.hpp"
#include "Settings/SettingsRegistry.hpp"
#if DEVELOPMENT
#include "Trace/FrameCapture.hpp"
#endif

namespace Luma {
namespace Effects {
namespace SR {
namespace {

Options options;
std::mutex runtime_info_mutex; // Never held with another
RuntimeInfo runtime_info;

constexpr std::array<std::string_view, 6> PROVIDER_LABELS = {"Off", "Auto", "DLSS", "FSR 3", "FSR 4", "XeSS"};
// NGX's render presets in order: Default, E, F, J, K, L, M (NVSDK_NGX_DLSS_Hint_Render_Preset_*)
constexpr std::array<std::string_view, 7> DLSS_PRESET_LABELS = {"Default", "E (CNN)", "F (CNN)", "J", "K", "L", "M"};
constexpr std::array<uint32_t, 7> DLSS_PRESET_VALUES = {0u, 5u, 6u, 10u, 11u, 12u, 13u};
constexpr std::array<std::string_view, 3> AUTO_EXPOSURE_LABELS = {"Default", "Force Off", "Force On"};

std::optional<std::string> GetUnavailableReason(Type type);

template <::FidelityFX::Fsr4Model model>
std::optional<std::string> GetFsr4ModelUnavailableReason();

constexpr std::array RULES = {
   Settings::Compatibility::Rule{.id = "sr.auto-unavailable",
      .setting = Effects::SR::Keys::SR_PROVIDER.key,
      .option = int32_t(Provider::Auto),
      .check = []() -> std::optional<std::string> {
         if (GetAutoProvider(GetRuntimeInfo().backends) != Type::None)
            return std::nullopt;
         return "No super resolution backend loaded here (see Luma.log)";
      }},
   Settings::Compatibility::Rule{
      .id = "sr.dlss-unavailable", .setting = Effects::SR::Keys::SR_PROVIDER.key, .option = int32_t(Provider::Dlss), .check = [] { return GetUnavailableReason(Type::Dlss); }, .fallback = int32_t(Provider::Auto)},
   Settings::Compatibility::Rule{
      .id = "sr.fsr3-unavailable", .setting = Effects::SR::Keys::SR_PROVIDER.key, .option = int32_t(Provider::Fsr3), .check = [] { return GetUnavailableReason(Type::Fsr3); }, .fallback = int32_t(Provider::Auto)},
   Settings::Compatibility::Rule{
      .id = "sr.fsr4-unavailable", .setting = Effects::SR::Keys::SR_PROVIDER.key, .option = int32_t(Provider::Fsr4), .check = [] { return GetUnavailableReason(Type::Fsr4); }, .fallback = int32_t(Provider::Auto)},
   Settings::Compatibility::Rule{
      .id = "sr.xess-unavailable", .setting = Effects::SR::Keys::SR_PROVIDER.key, .option = int32_t(Provider::XeSS), .check = [] { return GetUnavailableReason(Type::XeSS); }, .fallback = int32_t(Provider::Auto)},
   Settings::Compatibility::Rule{.id = "sr.fsr4-fp8-unavailable",
      .setting = Effects::SR::Keys::SR_FSR4_MODEL.key,
      .option = int32_t(::FidelityFX::Fsr4Model::FP8),
      .check = &GetFsr4ModelUnavailableReason<::FidelityFX::Fsr4Model::FP8>,
      .fallback = int32_t(::FidelityFX::Fsr4Model::Auto)},
   Settings::Compatibility::Rule{.id = "sr.fsr4-int8-unavailable",
      .setting = Effects::SR::Keys::SR_FSR4_MODEL.key,
      .option = int32_t(::FidelityFX::Fsr4Model::Int8),
      .check = &GetFsr4ModelUnavailableReason<::FidelityFX::Fsr4Model::Int8>,
      .fallback = int32_t(::FidelityFX::Fsr4Model::Auto)},
   Settings::Compatibility::Rule{.id = "sr.fsr4-int8-rdna2-unavailable",
      .setting = Effects::SR::Keys::SR_FSR4_MODEL.key,
      .option = int32_t(::FidelityFX::Fsr4Model::Int8Rdna2),
      .check = &GetFsr4ModelUnavailableReason<::FidelityFX::Fsr4Model::Int8Rdna2>,
      .fallback = int32_t(::FidelityFX::Fsr4Model::Auto)},
   Settings::Compatibility::Rule{.id = "sr.fsr4-int8-lite-unavailable",
      .setting = Effects::SR::Keys::SR_FSR4_MODEL.key,
      .option = int32_t(::FidelityFX::Fsr4Model::Int8Lite),
      .check = &GetFsr4ModelUnavailableReason<::FidelityFX::Fsr4Model::Int8Lite>,
      .fallback = int32_t(::FidelityFX::Fsr4Model::Auto)},
};

// Compatibility rules. Known once the device's backends have loaded.
std::optional<std::string> GetUnavailableReason(Type type)
{
   const RuntimeInfo info = GetRuntimeInfo();
   if (info.backends[size_t(type)].supported)
      return std::nullopt;
   switch (type)
   {
   case Type::Dlss: return "Needs an NVIDIA GPU, and NGX (see Luma.log)";
   case Type::Fsr4: return "Didn't load on this GPU (see Luma.log)";
   case Type::Fsr3:
   case Type::XeSS: return "Didn't load (see Luma.log)";
   case Type::None:
   case Type::Count: break;
   }
   return std::nullopt;
}

template <::FidelityFX::Fsr4Model model>
std::optional<std::string> GetFsr4ModelUnavailableReason()
{
   const uint32_t supported = GetRuntimeInfo().backends[size_t(Type::Fsr4)].fsr4_supported_models;
   return ::FidelityFX::SupportsFsr4Model(supported, model) ? std::nullopt : std::optional<std::string>("Unavailable on this GPU with the loaded FidelityFX runtime");
}

} // namespace

bool SettingsData::operator==(const SettingsData& other) const
{
   return output_width == other.output_width && output_height == other.output_height && render_width == other.render_width &&
      render_height == other.render_height && max_render_width == other.max_render_width && max_render_height == other.max_render_height &&
      dynamic_resolution == other.dynamic_resolution && hdr == other.hdr &&
      inverted_depth == other.inverted_depth && mvs_jittered == other.mvs_jittered && auto_exposure == other.auto_exposure && render_preset == other.render_preset &&
      firefly_swatter == other.firefly_swatter && fsr4_model == other.fsr4_model;
}

float GetMipLODBias(float render_height, float output_height)
{
   if (render_height <= 0.f || output_height <= 0.f)
      return 0.f;
   return std::min(std::log2(render_height / output_height) - 1.f, 0.f);
}

Type GetAutoProvider(const std::array<Capabilities, TYPE_COUNT>& backends)
{
   // Auto prefers DLSS, then FSR 4 (AMD), XeSS (Intel), FSR 3
   constexpr std::array<Type, 4> ORDER = {Type::Dlss, Type::Fsr4, Type::XeSS, Type::Fsr3};
   for (const Type type : ORDER)
   {
      const Capabilities& cap = backends[size_t(type)];
      if (cap.supported && cap.auto_selectable)
         return type;
   }
   return Type::None;
}

std::array<bool, size_t(Provider::Count)> GetD3D11InteropRequirements()
{
   const auto info = GetRuntimeInfo();
   const Type automatic = GetAutoProvider(info.backends);
   const bool xess = info.backends[size_t(Type::XeSS)].requires_dx12_interop;
   std::array<bool, size_t(Provider::Count)> required = {};
   required[size_t(Provider::Fsr4)] = true;
   required[size_t(Provider::XeSS)] = xess;
   required[size_t(Provider::Auto)] = automatic == Type::Fsr4 || (automatic == Type::XeSS && xess);
   return required;
}

Type ResolveActiveProvider(Provider provider, const std::array<Capabilities, TYPE_COUNT>& backends)
{
   if (provider == Provider::None)
      return Type::None;
   // A selection that isn't supported, or a backend that failed and was disabled, falls back to Auto
   for (size_t i = 0; i < TYPE_COUNT; i++)
   {
      const Type type = Type(i);
      if (MatchesProvider(provider, type) && backends[i].supported)
         return type;
   }
   return GetAutoProvider(backends);
}

SettingsData BuildSettingsData(const Options& opts, const Resolutions& resolutions, const DrawOverrides& overrides)
{
   const Math::uint2 output = overrides.output_size.value_or(resolutions.output);
   const Math::uint2 render = overrides.render_size.value_or(resolutions.render);
   RenderSizeRange range = resolutions.render_range.value_or(RenderSizeRange{render, render});
   // Keep the active frame's render size inside the range (an in-flight frame can lag a CVar change by 1 frame).
   range.min.x = std::min(range.min.x, render.x);
   range.min.y = std::min(range.min.y, render.y);
   range.max.x = std::max(range.max.x, render.x);
   range.max.y = std::max(range.max.y, render.y);
   SettingsData data;
   data.output_width = std::max(1u, output.x);
   data.output_height = std::max(1u, output.y);
   data.render_width = std::max(1u, range.min.x);
   data.render_height = std::max(1u, range.min.y);
   data.max_render_width = std::max(1u, range.max.x);
   data.max_render_height = std::max(1u, range.max.y);
   data.dynamic_resolution = resolutions.render_range.has_value();
   data.hdr = opts.hdr;
   data.inverted_depth = opts.inverted_depth;
   data.mvs_jittered = opts.mvs_jittered;
   data.auto_exposure = overrides.auto_exposure.value_or(opts.auto_exposure);
#if DEVELOPMENT
   const int32_t ae_override = Settings::Get(Effects::SR::Keys::SR_AUTO_EXPOSURE);
   if (ae_override == 1)
      data.auto_exposure = false;
   else if (ae_override == 2)
      data.auto_exposure = true;
#endif
   data.render_preset = GetDlssRenderPreset();
   data.firefly_swatter = opts.firefly_swatter;
   return data;
}

DrawParams BuildDrawParams(const Resolutions& resolutions, const Camera& camera, const Timing& timing, const DrawOverrides& overrides)
{
   const Math::uint2 render = overrides.render_size.value_or(resolutions.render);
   DrawParams params;
   params.render_width = std::max(1u, render.x);
   params.render_height = std::max(1u, render.y);
   params.jitter_x = camera.jitter_pixels.x;
   params.jitter_y = camera.jitter_pixels.y;
   params.mvs_scale = camera.mvs_scale;
   params.vert_fov = camera.vert_fov;
   params.near_plane = camera.near_plane;
   params.far_plane = camera.far_plane;
   const float dev_pre_exposure = GetCustomPreExposure();
   params.pre_exposure = dev_pre_exposure > 0.f ? dev_pre_exposure : overrides.pre_exposure.value_or(camera.pre_exposure);
   params.time_delta = timing.time_delta;
   params.frame_index = timing.frame_index;
   params.reset = overrides.reset.value_or(camera.camera_cut);
   params.user_sharpness = overrides.user_sharpness.value_or(-1.f);
   params.fsr_velocity_factor = GetFsrVelocityFactor();
   params.debug_view = IsDebugViewEnabled();
   return params;
}

void SetOptions(const Options& value)
{
   options = value;
}

const Options& GetOptions()
{
   return options;
}

void Register()
{
   const std::array settings = {
      Settings::Setting{
         .key = Effects::SR::Keys::SR_PROVIDER.key,
         .label = "Super Resolution Provider",
         .tooltip = "Temporal anti-aliasing and super_resolution backend replacing the game's TAA.",
         .section = Settings::Section::SuperResolution,
         .default_value = int32_t(Provider::Auto),
         .enum_labels = PROVIDER_LABELS,
         .is_visible = []() { return options.enable && Game::Registry::HasSupportedApi({Api::D3D11, Api::D3D12}); },
      },
      Settings::Setting{
         .key = Effects::SR::Keys::SR_DLSS_PRESET.key,
         .label = "DLSS Preset",
         .tooltip = "DLSS model preset hint (Default lets NVIDIA pick; E/F are legacy CNN, J/K/L/M are Transformer models).",
         .section = Settings::Section::SuperResolution,
         .default_value = 0,
         .enum_labels = DLSS_PRESET_LABELS,
         .is_visible = []() { return options.enable && GetRuntimeInfo().active_provider == Type::Dlss; },
      },
      Settings::Setting{
         .key = Effects::SR::Keys::SR_FSR4_MODEL.key,
         .label = "FSR 4 Model",
         .tooltip = "Auto uses the best supported model. An unsupported selection falls back to Auto.",
         .section = Settings::Section::SuperResolution,
         .default_value = 0,
         .enum_labels = ::FidelityFX::FSR4_MODEL_LABELS,
         .is_visible = []() { return options.enable && GetRuntimeInfo().active_provider == Type::Fsr4; },
      },
      Settings::Setting{
         .key = Effects::SR::Keys::SR_VELOCITY_FACTOR.key,
         .label = "FSR Motion Vector Scale",
         .tooltip = "FSR 3 temporal stability factor for bright pixels (0 = more stable, 1 = default).",
         .section = Settings::Section::SuperResolution,
         .visibility = Settings::Visibility::Test,
         .default_value = 1.f,
         .range = Settings::Range{0.f, 1.f},
         .format = "%.2f",
         .is_visible = []() { return options.enable && GetRuntimeInfo().active_provider == Type::Fsr3; },
      },
      Settings::Setting{
         .key = Effects::SR::Keys::SR_USE_REACTIVE_MASK.key,
         .label = "Use Reactive Mask",
         .tooltip = "Passes the engine's reactive / responsive AA mask to Super Resolution when available.",
         .section = Settings::Section::SuperResolution,
         .default_value = true,
         .is_visible = []() { return options.enable && GetRuntimeInfo().active_provider != Type::None; },
      },
      Settings::Setting{
         .key = Effects::SR::Keys::SR_DEBUG_VIEW.key,
         .label = "FSR Debug View",
         .tooltip = "Makes FSR 3/4 draw its internal debug visualization in its output.",
         .section = Settings::Section::SuperResolution,
         .visibility = Settings::Visibility::Development,
         .default_value = false,
         .is_visible = []() {
            const Type t = GetRuntimeInfo().active_provider;
            return options.enable && (t == Type::Fsr3 || t == Type::Fsr4);
         },
      },
      Settings::Setting{
         .key = Effects::SR::Keys::SR_AUTO_EXPOSURE.key,
         .label = "Auto Exposure Override",
         .tooltip = "Overrides the game's SR auto-exposure flag (Default uses the game's setting).",
         .section = Settings::Section::SuperResolution,
         .visibility = Settings::Visibility::Development,
         .default_value = 0,
         .enum_labels = AUTO_EXPOSURE_LABELS,
         .is_visible = []() { return options.enable && GetRuntimeInfo().active_provider != Type::None; },
      },
      Settings::Setting{
         .key = Effects::SR::Keys::SR_PRE_EXPOSURE.key,
         .label = "Pre-Exposure Override",
         .tooltip = "Overrides the pre-exposure passed to SR when > 0.",
         .section = Settings::Section::SuperResolution,
         .visibility = Settings::Visibility::Development,
         .default_value = 0.f,
         .range = Settings::Range{0.f, 10.f, false},
         .format = "%.4f",
         .is_visible = []() { return options.enable && GetRuntimeInfo().active_provider != Type::None; },
      },
   };
   Settings::Register(settings, Settings::Kind::Luma);
   Settings::Compatibility::Register(RULES);
}

bool IsNeeded()
{
   return options.enable;
}

Provider GetProvider()
{
   const int32_t index = Settings::Get(Effects::SR::Keys::SR_PROVIDER);
   return (index >= 0 && index < int32_t(Provider::Count)) ? Provider(index) : Provider::None;
}

uint32_t GetDlssRenderPreset()
{
   const int32_t index = Settings::Get(Effects::SR::Keys::SR_DLSS_PRESET);
   return (index >= 0 && size_t(index) < DLSS_PRESET_VALUES.size()) ? DLSS_PRESET_VALUES[size_t(index)] : 0u;
}

float GetFsrVelocityFactor()
{
   return std::clamp(Settings::Get(Effects::SR::Keys::SR_VELOCITY_FACTOR), 0.f, 1.f);
}

bool IsReactiveMaskEnabled()
{
   return Settings::Get(Effects::SR::Keys::SR_USE_REACTIVE_MASK);
}

bool IsDebugViewEnabled()
{
#if DEVELOPMENT
   return Settings::Get(Effects::SR::Keys::SR_DEBUG_VIEW);
#else
   return false;
#endif
}

float GetCustomPreExposure()
{
#if DEVELOPMENT
   return Settings::Get(Effects::SR::Keys::SR_PRE_EXPOSURE);
#else
   return 0.f;
#endif
}

Hooks::D3D12::Functions GetD3D12Functions()
{
   Hooks::D3D12::Functions functions;
   if (!IsNeeded())
      return functions;
   using enum Hooks::D3D12::Function;
   for (const Hooks::D3D12::Function fn : {CreateResource, CreateDescriptorHeap, CreateView, CopyDescriptors, SetDescriptorHeaps, SetRootSignature,
           SetRootArguments, SetPipelineState, OMSetRenderTargets, ResourceBarrier, Reset, ClearState, ReleaseResource})
      functions.set(size_t(fn));
   return functions;
}

void PublishRuntimeInfo(const RuntimeInfo& info)
{
   std::scoped_lock lock(runtime_info_mutex);
   runtime_info = info;
}

RuntimeInfo GetRuntimeInfo()
{
   std::scoped_lock lock(runtime_info_mutex);
   return runtime_info;
}

bool IsActive()
{
   return options.enable && GetProvider() != Provider::None && GetRuntimeInfo().active_provider != Type::None;
}

void PublishRecord(const Record& record)
{
   PublishRuntimeInfo({.enabled = IsNeeded(),
      .provider = GetProvider(),
      .active_provider = record.active_provider,
      .drew_this_frame = record.drew_this_frame,
      .backends = record.capabilities,
      .settings = record.last_settings,
      .last_draw = record.last_draw,
      .jitter_phases = record.last_jitter_phases});
}

void ChooseActiveProvider(Record& record)
{
   record.active_provider = ResolveActiveProvider(GetProvider(), record.capabilities);
   PublishRecord(record);
}

void UpdateAtPresent(Record& record, Device device)
{
   const Type next_type = ResolveActiveProvider(GetProvider(), record.capabilities);
   if (next_type != record.active_provider)
   {
      record.active_provider = next_type;
      record.force_reset = true;
   }
   const uint32_t sr_type_value = uint32_t(record.active_provider == Type::None ? -1 : int32_t(record.active_provider));
   if (Resources::LumaCBuffers::cb_luma_global_settings.SRType != sr_type_value)
   {
      Resources::LumaCBuffers::cb_luma_global_settings.SRType = sr_type_value;
      Resources::LumaCBuffers::MarkSettingsDirty();
   }
   const DeviceData* data = Devices::Find(device);
   const Resolutions resolutions = data ? data->GetResolutions() : Devices::DefaultResolutions();
   Resources::Samplers::SetLodBiasOffset(device, GetMipLODBias(float(resolutions.render.y), float(resolutions.output.y)));
   // Before the draw is forgotten: the dev tools see the frame that just ended
   PublishRecord(record);
   record.drew_this_frame = false;
}

std::optional<Prepared> PrepareDraw(const Record& record, Device device, const DrawOverrides& overrides)
{
   if (record.active_provider == Type::None || record.active_provider == Type::Count)
      return std::nullopt;
   const DeviceData* data = Devices::Find(device);
   const FrameInfo frame = data ? data->GetFrameInfo() : FrameInfo{.resolutions = Devices::DefaultResolutions()};
   Prepared prepared = {BuildSettingsData(GetOptions(), frame.resolutions, overrides), BuildDrawParams(frame.resolutions, frame.camera, frame.timing, overrides)};
   if (record.active_provider == Type::Fsr4)
      prepared.settings.fsr4_model = ::FidelityFX::GetFsr4Model(uint32_t(Settings::Get(Effects::SR::Keys::SR_FSR4_MODEL)));
   if (record.active_provider == Type::Dlss && prepared.settings.dynamic_resolution)
   {
      // NGX DLSS dynamic-resolution modes cover [50%, 100%] of output:
      // - At >= 50%, size the DRS feature to full output (matching FSR 3/4) so live MaxScale changes never fail an in-flight frame.
      // - Below 50%, use an exact custom-ratio feature at the current render size so NGX never rejects InRenderSubrectDimensions.
      const bool below_half = prepared.params.render_width * 2u < prepared.settings.output_width ||
         prepared.params.render_height * 2u < prepared.settings.output_height;
      if (below_half)
      {
         prepared.settings.dynamic_resolution = false;
         prepared.settings.render_width = prepared.settings.max_render_width = prepared.params.render_width;
         prepared.settings.render_height = prepared.settings.max_render_height = prepared.params.render_height;
      }
      else
      {
         prepared.settings.max_render_width = prepared.settings.output_width;
         prepared.settings.max_render_height = prepared.settings.output_height;
      }
   }
   prepared.params.reset |= record.force_reset;
   const uint32_t min_res = record.capabilities[size_t(record.active_provider)].min_resolution;
   if (prepared.settings.output_width < min_res || prepared.settings.output_height < min_res || prepared.params.render_width < min_res ||
      prepared.params.render_height < min_res)
      return std::nullopt;
   return prepared;
}

void FinishDraw(Record& record, Device device, const Prepared& prepared, bool succeeded)
{
   if (!succeeded)
   {
      record.force_reset = true;
      return;
   }
   record.force_reset = false;
   record.drew_this_frame = true;
   record.last_settings = prepared.settings;
   record.last_draw = prepared.params;
   if (DeviceData* data = Devices::Find(device))
      data->MarkPass(PassMarker::Sr);
   const Math::uint2 render_size = {prepared.params.render_width, prepared.params.render_height};
   const Math::uint2 output_size = {prepared.settings.output_width, prepared.settings.output_height};
   if (Resources::Scaling::GetOptions().mode == Resources::Scaling::Mode::ViewportsOnly && Resources::Scaling::IsEnabled() && render_size != output_size)
   {
      Resources::Scaling::SetTargetResolution(device, output_size);
      Resources::Scaling::Begin(device);
   }
   PublishRecord(record);
}

#if DEVELOPMENT
Trace::Capture::SrInfo DescribeDraw(const Record& record, const Prepared& prepared, bool succeeded, bool copy_back)
{
   const SettingsData& settings = prepared.settings;
   const DrawParams& params = prepared.params;
   return {
      .backend = std::string(GetTypeName(record.active_provider)),
      .provider_version = record.capabilities[size_t(record.active_provider)].provider_version,
      .render_width = params.render_width,
      .render_height = params.render_height,
      .output_width = settings.output_width,
      .output_height = settings.output_height,
      .dynamic_resolution = settings.dynamic_resolution,
      .hdr = settings.hdr,
      .inverted_depth = settings.inverted_depth,
      .auto_exposure = settings.auto_exposure,
      .mvs_jittered = settings.mvs_jittered,
      .reset = params.reset,
      .succeeded = succeeded,
      .copy_back = copy_back,
      .jitter_x = params.jitter_x,
      .jitter_y = params.jitter_y,
      .jitter_phases = record.last_jitter_phases,
      .vert_fov = params.vert_fov,
      .near_plane = params.near_plane,
      .far_plane = params.far_plane,
      .pre_exposure = params.pre_exposure,
      .mvs_x_scale = params.mvs_scale.x,
      .mvs_y_scale = params.mvs_scale.y,
      .sharpness = params.user_sharpness,
      .velocity_factor = params.fsr_velocity_factor,
   };
}
#endif
} // namespace SR
} // namespace Effects
} // namespace Luma
