#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "DeviceData/DeviceData.hpp"

namespace Luma {
namespace Effects {
namespace FG {
// The user's choice (Luma.FG.Type), in the order of its labels
enum class Provider : uint8_t
{
   Off,
   Auto,
   DlssG,
   XeSSFG,
   FsrFg,
   Count,
};

// A backend that can run
enum class Type : uint8_t
{
   DlssG,
   XeSSFG,
   FsrFg,
   Count,
};

constexpr size_t TYPE_COUNT = size_t(Type::Count);

constexpr std::string_view GetTypeName(Type type)
{
   switch (type)
   {
   case Type::DlssG: return "DLSS-G";
   case Type::XeSSFG: return "XeSS-FG";
   case Type::FsrFg: return "FSR FG";
   case Type::Count: break;
   }
   return "None";
}

enum class LowLatencyMode : uint8_t
{
   Off,
   On,
   OnBoost,
   Count,
};

enum class LowLatencyType : uint8_t
{
   Reflex,
   XeLL,
};

constexpr std::string_view GetLowLatencyName(LowLatencyType type)
{
   switch (type)
   {
   case LowLatencyType::Reflex: return "Reflex";
   case LowLatencyType::XeLL: return "XeLL";
   }
   return "None";
}

// Development: what a backend draws to show its work, from its own setting (each backend offers some of these)
enum class DebugView : uint8_t
{
   Off,
   GeneratedOnly, // All three
   TagGenerated, // XeSS-FG
   ShowFailures, // XeSS-FG
   Overlay, // FSR FG's debug view
   TearLines, // FSR FG
   ResetIndicators, // FSR FG
   PacingLines, // FSR FG
   Count,
};

// Game::Options::fg: Luma's own Frame Generation (Compat::Middleware handles the game's). Its depth, motion vectors and camera come from
// Effects::SR's inputs, with its conventions unless overridden here.
struct Options
{
   bool enable = false;
   bool ui_premultiplied_alpha = true;
   std::optional<bool> inverted_depth;
   std::optional<bool> mvs_jittered;
   std::optional<float> mvs_x_scale;
   std::optional<float> mvs_y_scale;
};

struct Capabilities
{
   // Frames generated between two real ones: 1 is 2x, 3 is 4x
   uint32_t max_generated_frames = 1;
   bool supports_scrgb = false;
   std::string version;
};

struct MotionConventions
{
   bool inverted_depth = false;
   bool mvs_jittered = false;
   float mvs_x_scale = 1.f;
   float mvs_y_scale = 1.f;
};

// What a backend is told at every present
struct Config
{
   bool generate = false;
   uint32_t generated_frames = 1;
   DebugView debug_view = DebugView::Off;
};

// Camera and motion of the frame being presented (row-major DirectX matrices, without jitter)
struct FrameConstants
{
   float world_to_view[16] = {1.f, 0.f, 0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f, 0.f, 1.f};
   float view_to_clip[16] = {1.f, 0.f, 0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f, 0.f, 1.f};
   float clip_to_prev_clip[16] = {1.f, 0.f, 0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f, 0.f, 1.f};
   float prev_clip_to_clip[16] = {1.f, 0.f, 0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f, 0.f, 1.f};
   Math::uint2 render_size = {};
   Math::uint2 output_size = {};
   float vert_fov = 0.f;
   float near_plane = 0.01f;
   float far_plane = 1000.f;
   float jitter_x = 0.f;
   float jitter_y = 0.f;
   float mvs_x_scale = 1.f;
   float mvs_y_scale = 1.f;
   float time_delta = 1.f / 60.f;
   uint64_t frame_index = 0;
   bool reset = false;
   bool has_camera_matrices = false;
   bool inverted_depth = false;
   bool mvs_jittered = false;
   bool dynamic_resolution = false;
};

struct RuntimeInfo
{
   Provider provider = Provider::Off;
   std::optional<Type> active_type;
   std::optional<LowLatencyType> active_low_latency;
   bool deferred_to_native_fg = false;
   bool using_d3d12_proxy = false;
   bool enabled = false;
   // Generation at the last present, confirmed by Streamline's output count for DLSS-G
   bool generating = false;
   // The backend can present the swapchain's format (XeSS-FG has no scRGB)
   bool output_supported = true;
   bool has_depth = false;
   bool has_motion_vectors = false;
   bool has_hudless = false;
   bool has_ui = false;
   uint32_t requested_multiplier = 2;
   // Frames presented for the last real one, the real one included
   uint32_t presented_frames = 1;
   // Streamline reports a count since the previous query, including zero.
   std::optional<uint32_t> sdk_presented_frames;
   std::optional<uint32_t> sdk_status;
   bool live_switch_supported = false;
   bool switch_pending = false;
   // The pending switch waits for the game to leave exclusive fullscreen
   bool switch_waits_for_window = false;
   std::optional<int32_t> switch_error;
   uint64_t frames_captured = 0;
   Capabilities capabilities;
};

// Declarations and settings
void SetOptions(const Options& options);
const Options& GetOptions();
void Register();
bool IsNeeded();
// The user chose a provider and the game doesn't run its own FG
bool IsSelected();
// IsSelected and Luma is on
bool ShouldGenerate();
// A D3D11 game presents through the D3D12 swapchain proxy
bool WantsD3D12Proxy();
// Any thread: the game mod drew Resources::Database's "fg_hudless" this frame, like the game's image without its UI (its encoding and
// size). At the present, display composition composes it like the game's image and gives it to FG. One that wasn't drawn again is stale.
void MarkHudlessDrawn();
// Presenting thread, once per present: whether MarkHudlessDrawn was called since the last one
bool TakeHudlessDrawn();
Provider GetProvider();
// The multiplier's generated frames, capped at what the running backend can do
uint32_t GetRequestedGeneratedFrames();
LowLatencyMode GetLowLatencyMode();
DebugView GetDebugView(Type type);
MotionConventions GetMotionConventions();

// Backends and frames
// The backends to try, best first, for the user's choice on a GPU of `vendor_id`
std::vector<Type> GetCandidates(Provider provider, uint32_t vendor_id);
uint32_t ClampGeneratedFrames(uint32_t requested, const Capabilities& capabilities);
FrameConstants BuildFrameConstants(const Resolutions& resolutions, const Camera& camera, const Timing& timing, const MotionConventions& conventions);

// Runtime status
// What every present knows without a backend: the user's choice and the game's own FG. A backend's session fills in the rest.
RuntimeInfo GetBaseRuntimeInfo();
// Published at every present for the UI, luma_status and the frame counter
void PublishRuntimeInfo(const RuntimeInfo& info);
// The selection a swapchain was made for, whether it can switch live, and why its last switch failed
void PublishProviderSwitch(Provider processed, bool supported, std::optional<int32_t> error = {});
// The pending switch can't run while the game is in exclusive fullscreen (until the next PublishProviderSwitch)
void PublishSwitchWaiting();
RuntimeInfo GetRuntimeInfo();
} // namespace FG
} // namespace Effects
} // namespace Luma
