#include "Effects/FrameGeneration/FrameGenerationModule.hpp"
#include "Display/DisplayKeys.hpp"
#include "Effects/FrameGeneration/FrameGenerationKeys.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <format>
#include <mutex>
#include <span>

#include "Compatibility/CompatibilityModule.hpp"
#include "Effects/SuperResolution/SuperResolutionModule.hpp"
#include "Log/Log.hpp"
#include "Notifications/Notifications.hpp"
#include "Settings/Settings.hpp"
#include "Settings/SettingsRegistry.hpp"
#include "Utils/Debug.hpp"

namespace Luma {
namespace Effects {
namespace FG {
namespace {
constexpr uint32_t VENDOR_NVIDIA = 0x10DE;
constexpr uint32_t VENDOR_AMD = 0x1002;
constexpr uint32_t VENDOR_INTEL = 0x8086;

constexpr std::array<std::string_view, size_t(Provider::Count)> PROVIDER_LABELS = {"Off", "Auto", "DLSS-G", "XeSS-FG", "FSR FG"};
constexpr std::array<std::string_view, 3> MULTIPLIER_LABELS = {"2x", "3x", "4x"};
constexpr std::array<std::string_view, size_t(LowLatencyMode::Count)> LOW_LATENCY_LABELS = {"Off", "On", "On + Boost"};

// Each backend's debug views: its setting's options, and what they are
struct DebugViews
{
   Settings::Id<Settings::EnumIndex> setting;
   std::span<const std::string_view> labels;
   std::span<const DebugView> views;
};

constexpr std::array<std::string_view, 4> XESS_FG_DEBUG_VIEW_LABELS = {"Off", "Interpolated Only", "Tag Interpolated", "Failed Interpolations"};
constexpr std::array XESS_FG_DEBUG_VIEWS = {DebugView::Off, DebugView::GeneratedOnly, DebugView::TagGenerated, DebugView::ShowFailures};
constexpr std::array<std::string_view, 2> DLSS_G_DEBUG_VIEW_LABELS = {"Off", "Interpolated Only"};
constexpr std::array DLSS_G_DEBUG_VIEWS = {DebugView::Off, DebugView::GeneratedOnly};
constexpr std::array<std::string_view, 6> FSR_FG_DEBUG_VIEW_LABELS = {"Off", "Interpolated Only", "Debug View", "Tear Lines", "Reset Indicators", "Pacing Lines"};
constexpr std::array FSR_FG_DEBUG_VIEWS = {
   DebugView::Off, DebugView::GeneratedOnly, DebugView::Overlay, DebugView::TearLines, DebugView::ResetIndicators, DebugView::PacingLines};
static_assert(XESS_FG_DEBUG_VIEW_LABELS.size() == XESS_FG_DEBUG_VIEWS.size() && DLSS_G_DEBUG_VIEW_LABELS.size() == DLSS_G_DEBUG_VIEWS.size() &&
   FSR_FG_DEBUG_VIEW_LABELS.size() == FSR_FG_DEBUG_VIEWS.size());

constexpr std::optional<DebugViews> GetDebugViews(Type type)
{
   switch (type)
   {
   case Type::XeSSFG: return DebugViews{Effects::FG::Keys::FG_XESS_FG_DEBUG_VIEW, XESS_FG_DEBUG_VIEW_LABELS, XESS_FG_DEBUG_VIEWS};
   case Type::DlssG: return DebugViews{Effects::FG::Keys::FG_DLSS_G_DEBUG_VIEW, DLSS_G_DEBUG_VIEW_LABELS, DLSS_G_DEBUG_VIEWS};
   case Type::FsrFg: return DebugViews{Effects::FG::Keys::FG_FSR_FG_DEBUG_VIEW, FSR_FG_DEBUG_VIEW_LABELS, FSR_FG_DEBUG_VIEWS};
   case Type::Count: break;
   }
   return std::nullopt;
}

Options options;
std::mutex runtime_info_mutex;
RuntimeInfo runtime_info;
Provider processed_provider = Provider::Off;
bool live_switch_supported = false;
bool switch_waiting = false;
std::optional<int32_t> switch_error;

// Only what the running backend can do; everything before it starts
std::optional<Capabilities> GetActiveCapabilities()
{
   const RuntimeInfo info = GetRuntimeInfo();
   return info.active_provider ? std::optional(info.capabilities) : std::nullopt;
}

// The backends in this build
constexpr bool IsBuilt(Type type)
{
   switch (type)
   {
   case Type::DlssG:
#if defined(LUMA_USE_STREAMLINE) && LUMA_USE_STREAMLINE
      return true;
#else
      return false;
#endif
   case Type::XeSSFG:
#if defined(LUMA_USE_XESS_FG) && LUMA_USE_XESS_FG
      return true;
#else
      return false;
#endif
   case Type::FsrFg:
#if defined(LUMA_USE_FSR_FG) && LUMA_USE_FSR_FG
      return true;
#else
      return false;
#endif
   case Type::Count: return false;
   }
   return false;
}

// ---- Compatibility rules ----

// The real swapchain may be scRGB: no backend that can't present it runs or may start at the next swapchain creation
std::optional<Type> GetScRgbBlocker()
{
   // A running backend keeps the swapchain until the next start, whatever the user picks meanwhile
   if (const RuntimeInfo info = GetRuntimeInfo(); info.active_provider)
      return info.capabilities.supports_scrgb ? std::nullopt : info.active_provider;
   if (!IsSelected())
      return std::nullopt;
   for (const Type type : GetCandidates(GetProvider(), 0))
      if (IsBuilt(type))
         return type;
   return std::nullopt;
}

std::optional<std::string> GetOffReason()
{
   if (IsNeeded() && Compatibility::HasNativeFg())
      return "The game's frame generation is running";
   if (GetProvider() == Provider::Off)
      return "Frame generation is off";
   return std::nullopt;
}

std::optional<std::string> GetMultiplierReason(uint32_t generated_frames)
{
   const RuntimeInfo info = GetRuntimeInfo();
   if (!info.active_provider || info.capabilities.max_generated_frames >= generated_frames)
      return std::nullopt;
   return std::format("{} does up to {}x on this GPU", GetTypeName(*info.active_provider), info.capabilities.max_generated_frames + 1);
}

std::optional<std::string> GetLowLatencyOffReason()
{
   if (auto reason = GetOffReason())
      return reason;
   const RuntimeInfo info = GetRuntimeInfo();
   if (info.active_provider == Type::FsrFg || (!info.active_provider && GetProvider() == Provider::FsrFg))
      return "FSR FG has no low latency mode";
   return std::nullopt;
}

// scRGB output, while a backend that can't present it runs or may start
std::optional<std::string> GetScRgbOutputReason()
{
   const std::optional<Type> blocker = GetScRgbBlocker();
   if (!blocker)
      return std::nullopt;
   if (GetProvider() == Provider::Off)
      return std::format("{} can't present scRGB, and it runs until the game restarts", GetTypeName(*blocker));
   return std::format("{} can't present scRGB", GetTypeName(*blocker));
}

// A provider whose backends can't present the scRGB output picked (frame generation wins when both come from the file)
std::optional<std::string> GetScRgbProviderReason(Provider provider)
{
   if (Settings::Get(Display::Keys::OUTPUT_MODE).value != 2 || GetScRgbBlocker())
      return std::nullopt;
   for (const Type type : GetCandidates(provider, 0))
      if (IsBuilt(type))
         return std::format("Output Format is scRGB, which {} can't present: pick HDR10 first", GetTypeName(type));
   return std::nullopt;
}

constexpr std::array RULES = {
   Settings::Compatibility::Rule{.id = "fg.multiplier-off", .setting = Effects::FG::Keys::FG_MULTIPLIER.key, .check = &GetOffReason},
   Settings::Compatibility::Rule{.id = "fg.low-latency-off", .setting = Effects::FG::Keys::FG_LOW_LATENCY.key, .check = &GetLowLatencyOffReason},
   Settings::Compatibility::Rule{
      .id = "fg.multiplier-3x", .setting = Effects::FG::Keys::FG_MULTIPLIER.key, .option = 1, .check = [] { return GetMultiplierReason(2); }},
   Settings::Compatibility::Rule{
      .id = "fg.multiplier-4x", .setting = Effects::FG::Keys::FG_MULTIPLIER.key, .option = 2, .check = [] { return GetMultiplierReason(3); }},
   Settings::Compatibility::Rule{.id = "fg.scrgb-output", .setting = Display::Keys::OUTPUT_MODE.key, .option = 2, .check = &GetScRgbOutputReason, .fallback = 1},
   Settings::Compatibility::Rule{.id = "fg.xess-fg-scrgb",
      .setting = Effects::FG::Keys::FG_PROVIDER.key,
      .option = int32_t(Provider::XeSSFG),
      .check = [] { return GetScRgbProviderReason(Provider::XeSSFG); }},
   Settings::Compatibility::Rule{.id = "fg.dlss-g-scrgb",
      .setting = Effects::FG::Keys::FG_PROVIDER.key,
      .option = int32_t(Provider::DlssG),
      .check = [] { return GetScRgbProviderReason(Provider::DlssG); }},
   Settings::Compatibility::Rule{.id = "fg.fsr-fg-scrgb",
      .setting = Effects::FG::Keys::FG_PROVIDER.key,
      .option = int32_t(Provider::FsrFg),
      .check = [] { return GetScRgbProviderReason(Provider::FsrFg); }},
   Settings::Compatibility::Rule{.id = "fg.auto-scrgb",
      .setting = Effects::FG::Keys::FG_PROVIDER.key,
      .option = int32_t(Provider::Auto),
      .check = [] { return GetScRgbProviderReason(Provider::Auto); }},
};

// The provider picked since launch isn't running, and this swapchain can't switch to it live (Setting::requires_restart)
bool ProviderNeedsRestart(const Settings::Setting& setting)
{
   if (!Settings::ChangedSinceLaunch(setting))
      return false;
   const RuntimeInfo info = GetRuntimeInfo();
   // Off stops generation at once
   if (info.live_switch_supported || info.deferred_to_native_fg || info.provider == Provider::Off)
      return false;
   return !info.active_provider || !std::ranges::contains(GetCandidates(info.provider, 0), *info.active_provider);
}

constexpr std::array SETTINGS = {
   Settings::Setting{
      .key = Effects::FG::Keys::FG_PROVIDER.key,
      .label = "Frame Generation Provider",
      .tooltip = "Luma's frame generation. Off stops it at once. Mirror swapchains in a window or borderless can turn it on and switch providers during play (DX11 games present through a DX12 swapchain only while it's on).",
      .section = Settings::Section::FrameGeneration,
      .default_value = Settings::EnumIndex{0},
      .enum_labels = PROVIDER_LABELS,
      .requires_restart = &ProviderNeedsRestart,
      .is_visible = &IsNeeded,
   },
   Settings::Setting{
      .key = Effects::FG::Keys::FG_MULTIPLIER.key,
      .label = "Frame Multiplier",
      .tooltip = "Frames on screen per rendered frame.",
      .section = Settings::Section::FrameGeneration,
      .default_value = Settings::EnumIndex{0},
      .enum_labels = MULTIPLIER_LABELS,
      // Shown once the backend runs and can do more than 2x
      .is_visible = []() {
         const std::optional<Capabilities> capabilities = GetActiveCapabilities();
         return IsNeeded() && capabilities && capabilities->max_generated_frames > 1;
      },
   },
   Settings::Setting{
      .key = Effects::FG::Keys::FG_LOW_LATENCY.key,
      .label = "Low Latency Mode",
      .tooltip = "NVIDIA Reflex or Intel XeLL, whichever the provider uses. On while generating, whatever this says.",
      .section = Settings::Section::FrameGeneration,
      .default_value = Settings::EnumIndex{1},
      .enum_labels = LOW_LATENCY_LABELS,
      .is_visible = &IsNeeded,
   },
   Settings::Setting{
      .key = Effects::FG::Keys::FG_XESS_FG_DEBUG_VIEW.key,
      .label = "XeSS-FG Debug View",
      .tooltip = "XeSS-FG's debug features: only its interpolated frames, a mark on them, or the frames whose interpolation failed.",
      .section = Settings::Section::FrameGeneration,
      .visibility = Settings::Visibility::Development,
      .default_value = Settings::EnumIndex{0},
      .enum_labels = XESS_FG_DEBUG_VIEW_LABELS,
      .is_visible = []() { return IsNeeded() && GetRuntimeInfo().active_provider == Type::XeSSFG; },
   },
   Settings::Setting{
      .key = Effects::FG::Keys::FG_DLSS_G_DEBUG_VIEW.key,
      .label = "DLSS-G Debug View",
      .tooltip = "DLSS-G's debug feature: only its interpolated frames are presented.",
      .section = Settings::Section::FrameGeneration,
      .visibility = Settings::Visibility::Development,
      .default_value = Settings::EnumIndex{0},
      .enum_labels = DLSS_G_DEBUG_VIEW_LABELS,
      .is_visible = []() { return IsNeeded() && GetRuntimeInfo().active_provider == Type::DlssG; },
   },
   Settings::Setting{
      .key = Effects::FG::Keys::FG_FSR_FG_DEBUG_VIEW.key,
      .label = "FSR FG Debug View",
      .tooltip = "FSR FG's debug features: only its interpolated frames, its debug view (motion, disocclusion and inputs), or lines "
                 "drawn on the generated frames for tearing, resets and frame pacing.",
      .section = Settings::Section::FrameGeneration,
      .visibility = Settings::Visibility::Development,
      .default_value = Settings::EnumIndex{0},
      .enum_labels = FSR_FG_DEBUG_VIEW_LABELS,
      .is_visible = []() { return IsNeeded() && GetRuntimeInfo().active_provider == Type::FsrFg; },
   },
};

void SynthesizePerspectiveProjection(float out_matrix[16], float vert_fov_rad, float aspect, float near_plane, float far_plane, bool inverted_depth)
{
   std::memset(out_matrix, 0, sizeof(float) * 16);
   const float fov = (vert_fov_rad > 0.01f && vert_fov_rad < 3.1f) ? vert_fov_rad : 1.04719755f; // 60 degrees
   const float safe_aspect = aspect > 0.01f ? aspect : (16.f / 9.f);
   const float n = std::max(near_plane, 0.001f);
   const float f = std::max(far_plane, n + 0.1f);
   const float y_scale = 1.f / std::tan(fov * 0.5f);
   const float x_scale = y_scale / safe_aspect;
   // Left-handed, row-major (clip = view * proj)
   out_matrix[0] = x_scale;
   out_matrix[5] = y_scale;
   out_matrix[11] = 1.f;
   if (inverted_depth)
   {
      out_matrix[10] = n / (n - f);
      out_matrix[14] = (f * n) / (f - n);
   }
   else
   {
      out_matrix[10] = f / (f - n);
      out_matrix[14] = (-n * f) / (f - n);
   }
}
} // namespace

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
   Settings::Register(SETTINGS, Settings::Kind::Luma);
   Settings::Compatibility::Register(RULES);
}

bool IsNeeded()
{
   return options.enable;
}

bool IsSelected()
{
   return IsNeeded() && !Compatibility::HasNativeFg() && GetProvider() != Provider::Off;
}

void ReportMissingInputs([[maybe_unused]] bool has_depth, [[maybe_unused]] bool has_motion_vectors)
{
#if DEVELOPMENT
   static std::atomic<bool> reported = false;
   if ((has_depth && has_motion_vectors) || reported.exchange(true))
      return;
   const std::string_view missing = !has_depth && !has_motion_vectors ? "depth and motion vectors" : (!has_depth ? "depth" : "motion vectors");
   Log::Warning("FG: the game mod tagged no scene {} for frame generation, which generates frames without", missing);
   Notifications::Post(Notifications::Kind::Warning, std::format("Frame generation has no scene {}: tag it in the game mod", missing));
   ASSERT_ONCE_MSG(false, "frame generation is missing a required input");
#endif
}

bool ShouldGenerate()
{
   return IsSelected() && Settings::IsEnabled();
}

Provider GetProvider()
{
   const uint32_t value = Settings::Get(Effects::FG::Keys::FG_PROVIDER).value;
   return value < uint32_t(Provider::Count) ? Provider(value) : Provider::Off;
}

uint32_t GetRequestedGeneratedFrames()
{
   const uint32_t requested = std::clamp(Settings::Get(Effects::FG::Keys::FG_MULTIPLIER).value + 1u, 1u, 3u);
   const std::optional<Capabilities> capabilities = GetActiveCapabilities();
   return capabilities ? ClampGeneratedFrames(requested, *capabilities) : requested;
}

LowLatencyMode GetLowLatencyMode()
{
   const uint32_t value = Settings::Get(Effects::FG::Keys::FG_LOW_LATENCY).value;
   return value < uint32_t(LowLatencyMode::Count) ? LowLatencyMode(value) : LowLatencyMode::Off;
}

DebugView GetDebugView([[maybe_unused]] Type type)
{
#if DEVELOPMENT
   const std::optional<DebugViews> views = GetDebugViews(type);
   if (!views)
      return DebugView::Off;
   const uint32_t value = Settings::Get(views->setting).value;
   return value < views->views.size() ? views->views[value] : DebugView::Off;
#else
   return DebugView::Off;
#endif
}

MotionConventions GetMotionConventions()
{
   const SR::Options& sr = SR::GetOptions();
   return {
      .inverted_depth = options.inverted_depth.value_or(sr.inverted_depth),
      .mvs_jittered = options.mvs_jittered.value_or(sr.mvs_jittered),
      .mvs_x_scale = options.mvs_x_scale.value_or(sr.mvs_x_scale),
      .mvs_y_scale = options.mvs_y_scale.value_or(sr.mvs_y_scale),
   };
}

std::vector<Type> GetCandidates(Provider provider, uint32_t vendor_id)
{
   switch (provider)
   {
   case Provider::Off: return {};
   case Provider::DlssG: return {Type::DlssG};
   case Provider::XeSSFG: return {Type::XeSSFG};
   case Provider::FsrFg: return {Type::FsrFg};
   case Provider::Auto:
      // The GPU vendor's own first
      if (vendor_id == VENDOR_AMD)
         return {Type::FsrFg, Type::XeSSFG, Type::DlssG};
      if (vendor_id == VENDOR_INTEL)
         return {Type::XeSSFG, Type::FsrFg, Type::DlssG};
      if (vendor_id == VENDOR_NVIDIA)
         return {Type::DlssG, Type::XeSSFG, Type::FsrFg};
      return {Type::XeSSFG, Type::FsrFg, Type::DlssG};
   case Provider::Count: break;
   }
   return {};
}

uint32_t ClampGeneratedFrames(uint32_t requested, const Capabilities& capabilities)
{
   return std::clamp(requested, 1u, std::max(1u, capabilities.max_generated_frames));
}

FrameConstants BuildFrameConstants(const Resolutions& resolutions, const Camera& camera, const Timing& timing, const MotionConventions& conventions)
{
   FrameConstants out;
   out.render_size = resolutions.render;
   out.output_size = resolutions.output;
   out.dynamic_resolution = resolutions.dynamic_resolution;
   out.vert_fov = camera.vert_fov;
   out.near_plane = camera.near_plane;
   out.far_plane = camera.far_plane;
   out.jitter_x = camera.jitter_pixels.x;
   out.jitter_y = camera.jitter_pixels.y;
   out.mvs_x_scale = conventions.mvs_x_scale;
   out.mvs_y_scale = conventions.mvs_y_scale;
   out.time_delta = timing.time_delta;
   out.frame_index = timing.frame_index;
   out.reset = camera.camera_cut;
   out.has_camera_matrices = camera.has_matrices;
   out.inverted_depth = conventions.inverted_depth;
   out.mvs_jittered = conventions.mvs_jittered;
   if (camera.has_matrices)
   {
      std::memcpy(out.world_to_view, camera.world_to_view, sizeof(out.world_to_view));
      std::memcpy(out.view_to_clip, camera.view_to_clip, sizeof(out.view_to_clip));
      std::memcpy(out.clip_to_prev_clip, camera.clip_to_prev_clip, sizeof(out.clip_to_prev_clip));
      std::memcpy(out.prev_clip_to_clip, camera.prev_clip_to_clip, sizeof(out.prev_clip_to_clip));
   }
   else
   {
      const float aspect = resolutions.render.y > 0 ? float(resolutions.render.x) / float(resolutions.render.y) : (16.f / 9.f);
      SynthesizePerspectiveProjection(out.view_to_clip, camera.vert_fov, aspect, camera.near_plane, camera.far_plane, conventions.inverted_depth);
   }
   return out;
}

RuntimeInfo GetBaseRuntimeInfo()
{
   return {
      .provider = GetProvider(),
      .deferred_to_native_fg = IsNeeded() && Compatibility::HasNativeFg(),
      .enabled = ShouldGenerate(),
      .requested_multiplier = GetRequestedGeneratedFrames() + 1,
   };
}

void PublishRuntimeInfo(const RuntimeInfo& info)
{
   std::scoped_lock lock(runtime_info_mutex);
   runtime_info = info;
}

void PublishProviderSwitch(Provider processed, bool supported, std::optional<int32_t> error)
{
   std::scoped_lock lock(runtime_info_mutex);
   processed_provider = processed;
   live_switch_supported = supported;
   switch_waiting = false;
   switch_error = error;
}

void PublishSwitchWaiting()
{
   std::scoped_lock lock(runtime_info_mutex);
   switch_waiting = true;
}

RuntimeInfo GetRuntimeInfo()
{
   const Provider selected = GetProvider();
   std::scoped_lock lock(runtime_info_mutex);
   RuntimeInfo info = runtime_info;
   info.provider = selected;
   info.live_switch_supported = live_switch_supported;
   info.switch_pending = live_switch_supported && selected != Provider::Off && selected != processed_provider;
   info.switch_waits_for_window = info.switch_pending && switch_waiting;
   if (selected == processed_provider)
      info.switch_error = switch_error;
   return info;
}
} // namespace FG
} // namespace Effects
} // namespace Luma
