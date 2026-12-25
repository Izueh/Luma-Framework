#ifdef _WIN64
#include "../ArkhamAdapter.hpp"
#include "ArkhamKnightJitterPatch.hpp"
#include "Engine/UE3/Camera.hpp"
#include "Engine/UE3/Jitter.hpp"
#include "Engine/UE3/Locators.hpp"
#include "Engine/UE3/ScreenPercentage.hpp"

#include <Windows.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <cwchar>
#include <mutex>
#include <optional>
#include <ranges>
#include <span>
#include <utility>
#include <vector>

#include "Log/Log.hpp"
#include "System/MemoryScan.hpp"

namespace Luma::Game::ArkhamKnight {
namespace {

using Arkham::FrameView;
using namespace Engine::UE3;
using namespace System::Memory;

const auto* const image = reinterpret_cast<const std::byte*>(GetModuleHandleW(nullptr));

bool Detect()
{
   wchar_t path[MAX_PATH];
   const DWORD length = GetModuleFileNameW(nullptr, path, MAX_PATH);
   if (!length || length >= MAX_PATH || !image)
      return false;
   const auto* name = std::wcsrchr(path, L'\\');
   const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(image);
   const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(image + dos->e_lfanew);
   return _wcsicmp(name ? name + 1 : path, L"BatmanAK.exe") == 0 && nt->FileHeader.Machine == IMAGE_FILE_MACHINE_AMD64;
}

// Steam x64 view layout. Kept here with the build's signatures and calling conventions.
constexpr size_t RECT_X = 0x5C;
constexpr size_t RECT_Y = 0x60;
constexpr size_t SIZE_X = 0x6C;
constexpr size_t SIZE_Y = 0x70;
constexpr size_t PROJECTION = 0x110;
constexpr size_t SECONDARY_PROJECTION = 0x150;
constexpr size_t TRANSLATED_VIEW_PROJECTION = 0x380;
constexpr size_t PRE_VIEW_TRANSLATION = 0x440;
constexpr size_t JITTER = 0x520;
constexpr size_t VIEW_FLAGS = 0x800;
constexpr size_t CAMERA_CUT = 0x80C;
constexpr size_t PREVIOUS_TRANSFORMS_RESET = 0x3AE4;
constexpr uint32_t INSTANT_POST_PROCESS_SWITCH = 0x200;

using FinalizeView = void(__fastcall*)(uint8_t*);
using CameraVelocity = void(__fastcall*)(void*, uint8_t*);
FinalizeView original_view_jitter = nullptr;
CameraVelocity original_camera_velocity = nullptr;

std::once_flag installation;
std::atomic<bool> installed = false;
constexpr size_t VIEW_STATE = 0x10;
uintptr_t player_state = 0;
uint8_t* velocity_view = nullptr;
bool upscaled = false;
Math::uint2 output_size;
using InitRect = void(__fastcall*)(uint8_t*, float, float);
using Gather = void(__fastcall*)(void*, void*, uint8_t*, int);
InitRect init_rect = nullptr;
Gather original_gather = nullptr;
float* g_screen_percentages = nullptr;
const uint32_t* smaa_enabled = nullptr;
std::mutex frame_mutex;
FrameView frame_view;
Engine::UE3::ViewHistory history;
Math::float2 history_jitter;
Math::uint2 expected_size;
// A queued view may have been built before the last present changed the percentage.
Math::uint2 previous_size;
Math::uint2 history_size;
uint64_t frame_number = 0;
bool previous_cut_flag = false;
float previous_vert_fov = 0.f;
Engine::UE3::JitterState jitter_state;
thread_local bool player_velocity_dispatch = false;
#if DEVELOPMENT
const char* history_invalid_reason = "init";
uint32_t last_reset_mask = 0;
uint32_t reset_log_counter = 0;
#endif

template <typename T>
T Read(const uint8_t* view, size_t offset)
{
   T value;
   std::memcpy(&value, view + offset, sizeof(T));
   return value;
}

bool MatchesPlayerRect(const uint8_t* view, Math::uint2 size)
{
   return size.x != 0 && size.y != 0 &&
      std::abs(Read<float>(view, SIZE_X) - float(size.x)) <= 0.5f &&
      std::abs(Read<float>(view, SIZE_Y) - float(size.y)) <= 0.5f &&
      Read<float>(view, RECT_X) == 0.f && Read<float>(view, RECT_Y) == 0.f;
}

void __fastcall OnViewJitter(uint8_t* view)
{
   original_view_jitter(view);
   // The shared view initializer is also called by full-size perspective scene captures.
   // Require FSceneView -> initializer and LocalPlayer::CalcSceneView -> FSceneView.
   // The render copy carries the player's FSceneViewState and already shifted projection.
   void* stack[5] = {};
   const auto count = CaptureStackBackTrace(0, DWORD(std::size(stack)), stack, nullptr);
   auto* end = stack + count;
   auto* initializer = std::find(stack, end, image + 0x81F0BD);
   if (end - initializer < 3 || initializer[1] != image + 0x82EFC9)
      return;
   const void* caller = initializer[2];
   std::scoped_lock lock(frame_mutex);
   auto* projection = reinterpret_cast<float*>(view + PROJECTION);
   if (!MatchesPlayerRect(view, expected_size) || projection[11] != 1.f)
      return;
   const auto state = Read<uintptr_t>(view, VIEW_STATE);
   if (!state)
      return;
   Math::float2 offset = {projection[8], projection[9]};
   if (caller == image + 0x9F7301)
   {
      if (player_state != state)
      {
         history.valid = false;
         previous_cut_flag = false;
#if DEVELOPMENT
         history_invalid_reason = "player_state_changed";
#endif
      }
      player_state = state;
      if (offset != Math::float2{})
         return;
      offset = jitter_state.NextNdc(expected_size);
      if (offset == Math::float2{})
         return;
      ApplyProjectionJitter(projection, reinterpret_cast<float*>(view + SECONDARY_PROJECTION), offset);
   }
   else if ((caller != image + 0x817AD4 && caller != image + 0x773114) || state != player_state)
      return;
   std::memcpy(view + JITTER, &offset, sizeof(offset));
}

void __fastcall OnCameraVelocity(void* renderer, uint8_t* view)
{
   bool player_view = false;
   {
      std::scoped_lock lock(frame_mutex);
      const auto size = MatchesPlayerRect(view, expected_size) ? expected_size : previous_size;
      if (player_state && Read<uintptr_t>(view, VIEW_STATE) == player_state && MatchesPlayerRect(view, size) &&
         Read<float>(view, PROJECTION + 11 * sizeof(float)) == 1.f && !frame_view.has_view)
      {
         player_view = true;
         velocity_view = view;
         const auto matrix = Read<std::array<float, 16>>(view, TRANSLATED_VIEW_PROJECTION);
         const auto translation = Read<std::array<float, 3>>(view, PRE_VIEW_TRANSLATION);
         Engine::UE3::View snapshot = {};
         for (size_t i = 0; i < matrix.size(); ++i)
            snapshot.translated_view_projection[i / 4][i % 4] = matrix[i];
         for (size_t i = 0; i < translation.size(); ++i)
            snapshot.pre_view_translation[i] = translation[i];
         const bool camera_cut = Read<uint32_t>(view, CAMERA_CUT) != 0;
         const bool prev_reset = Read<uint32_t>(view, PREVIOUS_TRANSFORMS_RESET) != 0;
         const bool instant_pp = (Read<uint32_t>(view, VIEW_FLAGS) & INSTANT_POST_PROCESS_SWITCH) != 0;
         const bool raw_cut = camera_cut || prev_reset || instant_pp;
         const bool size_changed = history_size != size;
         const auto jitter = Read<Math::float2>(view, JITTER);
         frame_view.rect = {Read<float>(view, SIZE_X), Read<float>(view, SIZE_Y), Read<float>(view, RECT_X), Read<float>(view, RECT_Y)};
         const Math::uint2 rect_size = {uint32_t(frame_view.rect.x + 0.5f), uint32_t(frame_view.rect.y + 0.5f)};
         Camera camera = Engine::UE3::BuildCamera(reinterpret_cast<const float*>(view + PROJECTION), jitter, rect_size, false, false);
         bool camera_jumped = false;
         if (raw_cut && history.valid)
         {
            const double dx = snapshot.pre_view_translation[0] - history.previous.pre_view_translation[0];
            const double dy = snapshot.pre_view_translation[1] - history.previous.pre_view_translation[1];
            const double dz = snapshot.pre_view_translation[2] - history.previous.pre_view_translation[2];
            camera_jumped = std::abs(camera.vert_fov - previous_vert_fov) > 0.05f || (dx * dx + dy * dy + dz * dz) > 2500.0;
         }
         const bool cut = (raw_cut && !previous_cut_flag) || camera_jumped;
         previous_cut_flag = raw_cut;
         previous_vert_fov = camera.vert_fov;
#if DEVELOPMENT
         const bool had_valid = history.valid;
         const uint64_t prev_frame = history.frame;
#endif
         frame_view.has_history = history.Advance(snapshot, frame_number, cut || size_changed, frame_view.reprojection);
         history_size = size;
         camera.camera_cut = !frame_view.has_history;
         frame_view.camera = camera;
         frame_view.previous_jitter_pixels = frame_view.has_history ? history_jitter : frame_view.camera.jitter_pixels;
         history_jitter = frame_view.camera.jitter_pixels;
         frame_view.has_view = true;
#if DEVELOPMENT
         if (!frame_view.has_history)
         {
            const uint32_t mask = (uint32_t(!history.valid) << 0) | (uint32_t(!had_valid) << 1) |
               (uint32_t(prev_frame + 1 != frame_number) << 2) | (uint32_t(camera_cut) << 3) |
               (uint32_t(prev_reset) << 4) | (uint32_t(instant_pp) << 5) | (uint32_t(size_changed) << 6) |
               (uint32_t(cut) << 7) | (uint32_t(camera_jumped) << 8);
            if (mask != last_reset_mask || (reset_log_counter++ % 120) == 0)
            {
               last_reset_mask = mask;
               Log::Info("Arkham Knight: history reset (usable={}, had_valid={}, invalid_reason={}, prev_frame={}, frame={}, "
                         "raw_cut={}, cut={}, jumped={}, camera_cut={}, prev_reset={}, instant_pp={}, size_changed={}, size={}x{}, player_state=0x{:X}, fov={:.4f})",
                  history.valid, had_valid, history_invalid_reason, prev_frame, frame_number,
                  raw_cut, cut, camera_jumped, camera_cut, prev_reset, instant_pp, size_changed, size.x, size.y, player_state, frame_view.camera.vert_fov);
            }
         }
         else
         {
            last_reset_mask = 0;
            reset_log_counter = 0;
         }
#endif
      }
   }
   const bool previous = std::exchange(player_velocity_dispatch, player_view);
   original_camera_velocity(renderer, view);
   player_velocity_dispatch = previous;
}

void __fastcall OnGather(void* proxy, void* context, uint8_t* view, int levels)
{
   bool resize = false;
   {
      std::scoped_lock lock(frame_mutex);
      if (upscaled && view == velocity_view)
      {
         upscaled = false;
         resize = true;
         frame_view.post_scale = {frame_view.rect.x / float(output_size.x), frame_view.rect.y / float(output_size.y)};
         const Math::float2 size = {float(output_size.x), float(output_size.y)};
         std::memset(view + RECT_X, 0, sizeof(size));
         std::memcpy(view + SIZE_X, &size, sizeof(size));
      }
   }
   if (resize)
      init_rect(view, 0.f, 0.f);
   original_gather(proxy, context, view, levels);
}

// Roll back the entire group on a failed write. Resolve every signature before editing code.
struct Edits
{
   struct Backup
   {
      std::byte* site;
      std::vector<std::byte> bytes;
   };

   std::vector<Backup> backups;
   bool committed = false;

   ~Edits()
   {
      if (!committed)
         for (auto& saved : std::views::reverse(backups))
            if (!PatchMemory(saved.site, saved.bytes.data(), saved.bytes.size()))
               Log::Error("Arkham Knight: failed to restore an engine patch");
   }

   bool Write(std::byte* site, const void* bytes, size_t count)
   {
      backups.push_back({site, {site, site + count}});
      return PatchMemory(site, bytes, count);
   }

   bool Nop(std::byte* site, size_t count)
   {
      constexpr uint8_t nops[] = {0x90, 0x90, 0x90, 0x90, 0x90, 0x90};
      return count <= sizeof(nops) && Write(site, nops, count);
   }

   template <class T>
   bool Redirect(std::byte* site, T hook, T& original)
   {
      backups.push_back({site, {site, site + 5}});
      original = reinterpret_cast<T>(RedirectCall(site, reinterpret_cast<void*>(hook)));
      return original != nullptr;
   }
};

bool InstallVelocity()
{
   std::byte* motion_blur_requires_velocities = FindUniquePattern("MotionBlurRequiresVelocities", "39 3D ?? ?? ?? ?? 74 1E 39 3D ?? ?? ?? ?? 75 16 39 3D ?? ?? ?? ?? 75 0E B8 01 00 00 00");
   std::byte* velocity_stage_gate = FindUniquePattern("VelocityStageGate", "83 3D ?? ?? ?? ?? 00 49 8B D9 48 8B F2 0F 84 ?? ?? ?? ?? F7 41 28 00 04 00 00");
   std::byte* velocity_stage_end_gate = FindUniquePattern("VelocityStageEndGate", "83 3D ?? ?? ?? ?? 00 49 8B F1 48 8B EA 48 8B F9 74 ?? F7 41 28 00 04 00 00");
   std::byte* object_velocity_gate = FindUniquePattern("ObjectVelocityGate", "83 3D ?? ?? ?? ?? 00 74 ?? F7 43 28 00 04 00 00");
   std::byte* camera_velocity_cut_gates = FindUniquePattern("CameraVelocityCutGates", "83 BB E4 3A 00 00 00 75 59 F7 83 00 08 00 00 00 02 00 00 75 4D 83 BB 0C 08 00 00 00 75 44 85 C0 75 40");
   std::byte* camera_velocity_pass = FindUniquePattern("CameraVelocityPass", "E8 ?? ?? ?? ?? 85 C0 75 ?? 48 8B D3 48 8B CE E8 ?? ?? ?? ?? E9 ?? ?? ?? ??");
   std::byte* view_jitter = FindUniquePattern("ViewJitter", "E8 ?? ?? ?? ?? 8B 05 ?? ?? ?? ?? 45 33 E4 89 87 38 05 00 00");
   if (!motion_blur_requires_velocities || !velocity_stage_gate || !velocity_stage_end_gate || !object_velocity_gate || !camera_velocity_cut_gates || !camera_velocity_pass || !view_jitter)
   {
      return false;
   }

   Edits edits;
   edits.committed = edits.Redirect(camera_velocity_pass + 15, &OnCameraVelocity, original_camera_velocity) &&
      edits.Redirect(view_jitter, &OnViewJitter, original_view_jitter) &&
      edits.Nop(motion_blur_requires_velocities + 6, 2) && edits.Nop(velocity_stage_gate + 13, 6) &&
      edits.Nop(velocity_stage_end_gate + 16, 2) && edits.Nop(object_velocity_gate + 7, 2) &&
      edits.Nop(camera_velocity_cut_gates + 7, 2) && edits.Nop(camera_velocity_cut_gates + 19, 2) &&
      edits.Nop(camera_velocity_cut_gates + 28, 2) && edits.Nop(camera_velocity_pass + 7, 2);
   return edits.committed;
}

bool InstallScaling()
{
   std::byte* scale_screen_coords = FindUniquePattern("ScaleScreenCoords", "48 89 5C 24 10 57 F3 0F 10 05 ?? ?? ?? ?? 4D 8B D9 49 8B D8 0F 2E 05 ?? ?? ?? ?? 48 8B FA 0F 84 ?? ?? ?? ?? 83 B9 B8 06 00 00 00");
   std::byte* scale_screen_coords_center = FindUniquePattern("ScaleScreenCoordsCenter", "41 2B 0B D1 E9 03 CA 89 0F 45 2B 08 41 D1 E9 45 03 CA 44 89 0B");
   std::byte* unscale_screen_coords = FindUniquePattern("UnScaleScreenCoords", "83 B9 AC 05 00 00 00 0F 84 ?? ?? ?? ?? 83 B9 B8 06 00 00 00 0F 85 ?? ?? ?? ?? F3 0F 10 05 ?? ?? ?? ?? 0F 2F 81 A8 05 00 00 0F 86 ?? ?? ?? ?? F3 0F 10 05 ?? ?? ?? ??");
   std::byte* unscale_screen_coords_center = FindUniquePattern("UnScaleScreenCoordsCenter", "F3 48 0F 2A C0 F3 0F 5C 44 24 40 F3 0F 59 05 ?? ?? ?? ?? F3 0F 5C C8 0F 57 C0 F3 0F 10 C1 F3 0F 10 4C 24 38 F3 0F 2C C0 66 0F EF C0 89 02 8B 01 F3 48 0F 2A C0 F3 0F 5C 44 24 48 F3 0F 59 05 ?? ?? ?? ?? F3 0F 5C C8");
   std::byte* needs_upscale = FindUniquePattern("NeedsUpscale", "83 B9 AC 05 00 00 00 74 ?? 83 B9 B8 06 00 00 00 75 ?? F3 0F 10 05 ?? ?? ?? ?? 0F 2F 81 A8 05 00 00 76 ?? B8 01 00 00 00 C3 33 C0 C3");
   std::byte* smaa_check = FindUniquePattern("PostProxySMAA", "39 15 ?? ?? ?? ?? 44 8D 62 01 74 ?? 4C 8B C3 48 8B D7 48 8B CD E8 ?? ?? ?? ??");
   std::byte* post_gather_call = FindUniquePattern("PostProxyGather", "41 B9 09 00 00 00 4C 8B C3 48 8B D7 48 8B CD E8 ?? ?? ?? ??");
   std::byte* init_render_target_rect = FindUniquePattern("InitRenderTargetRect", "48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 57 48 83 EC 50 83 3D ?? ?? ?? ?? 00 0F 29 74 24 40 0F 29 7C 24 30 48 8B F9 44 0F 29 4C 24 20 0F 28 FA 0F 28 F1 74 ?? 83 3D ?? ?? ?? ?? 00 74 ?? FF 15 ?? ?? ?? ??");
   if (!scale_screen_coords || !scale_screen_coords_center || !unscale_screen_coords || !unscale_screen_coords_center || !needs_upscale || !smaa_check || !post_gather_call || !init_render_target_rect)
   {
      return false;
   }

   // Our screen percentages, within rip relative reach of the two functions that read them
   float* screen_percentages = static_cast<float*>(VirtualAllocNear(scale_screen_coords, sizeof(float) * 2, PAGE_READWRITE));
   if (!screen_percentages)
   {
      return false;
   }
   screen_percentages[0] = 100.f;
   screen_percentages[1] = 100.f;
   // Returns the rip relative displacement from "next_instruction" to "target", if reachable
   auto GetDisplacement = [](std::byte* next_instruction, const float* target, int32_t& displacement) {
      const int64_t offset = reinterpret_cast<int64_t>(target) - reinterpret_cast<int64_t>(next_instruction);
      displacement = static_cast<int32_t>(offset);
      return offset >= INT32_MIN && offset <= INT32_MAX;
   };
   int32_t scale_displacement, unscale_compare_displacement, unscale_load_displacement;
   if (!GetDisplacement(scale_screen_coords + 0x0E, &screen_percentages[0], scale_displacement) || !GetDisplacement(unscale_screen_coords + 0x29, &screen_percentages[1], unscale_compare_displacement) || !GetDisplacement(unscale_screen_coords + 0x37, &screen_percentages[1], unscale_load_displacement))
   {
      VirtualFree(screen_percentages, 0, MEM_RELEASE);
      return false;
   }

   // Keep the top-left origin for both raster and compute passes. The native upscale
   // reads a still-bound UAV, so leave the output transition to OnGather.
   uint8_t compare[7] = {0x0F, 0x2F, 0x05};
   std::memcpy(compare + 3, &unscale_compare_displacement, 4);
   constexpr uint8_t return_false[] = {0x33, 0xC0, 0xC3};
   Edits edits;
   if (!edits.Redirect(post_gather_call + 15, &OnGather, original_gather) ||
      !edits.Write(scale_screen_coords + 10, &scale_displacement, 4) ||
      !edits.Nop(scale_screen_coords_center + 7, 2) || !edits.Nop(scale_screen_coords_center + 0x12, 3) ||
      !edits.Nop(unscale_screen_coords + 7, 6) || !edits.Write(unscale_screen_coords + 0x22, compare, sizeof(compare)) ||
      !edits.Write(unscale_screen_coords + 0x33, &unscale_load_displacement, 4) ||
      !edits.Nop(unscale_screen_coords_center + 0x13, 4) || !edits.Nop(unscale_screen_coords_center + 0x43, 4) ||
      !edits.Write(needs_upscale, return_false, sizeof(return_false)))
      return false;

   int32_t displacement;
   std::memcpy(&displacement, smaa_check + 2, 4);
   smaa_enabled = reinterpret_cast<const uint32_t*>(smaa_check + 6 + displacement);
   init_rect = reinterpret_cast<InitRect>(init_render_target_rect);
   g_screen_percentages = screen_percentages;
   edits.committed = true;
   return true;
}

bool InstallHooks()
{
   std::call_once(installation, [] {
      if (InstallVelocity())
      {
         if (!InstallScaling())
            Log::Warning("Arkham Knight: scaling hooks unavailable, using native resolution");
         installed = true;
      }
   });
   return installed;
}

Math::uint2 AdvanceFrame(Math::uint2 output, bool evaluated, float percentage)
{
   std::scoped_lock lock(frame_mutex);
   float scale = 100.f, unscale = 100.f;
   if (g_screen_percentages)
   {
      if (evaluated && *smaa_enabled)
         // Tiled checkerboard deferred lighting (16x16 threads) packs diffuse and specular side by side at render_width / 2
         // without bounds-checking trailing threads, so render_width must be a multiple of 32 (half_width % 16 == 0).
         FindScreenPercentages(output.x, output.y, percentage, scale, unscale, 32, 2);
      g_screen_percentages[0] = scale;
      g_screen_percentages[1] = unscale;
   }
   const Math::uint2 render = {ScaleSize(output.x, scale), ScaleSize(output.y, scale)};
   if (!evaluated || expected_size != render || output_size != output)
   {
      history.valid = false;
      previous_cut_flag = false;
#if DEVELOPMENT
      history_invalid_reason = !evaluated ? "not_evaluated" : (output_size != output ? "output_size_changed" : "render_size_changed");
#endif
   }
   if (output_size != output)
      previous_size = {};
   else if (expected_size != render)
      previous_size = expected_size;
   else if (frame_view.has_view && history_size == render)
      previous_size = {};
   output_size = output;
   expected_size = render;
   jitter_state.Update(render, output, evaluated && (!smaa_enabled || *smaa_enabled));
   frame_view = {};
   velocity_view = nullptr;
   upscaled = false;
   ++frame_number;
   return render;
}

std::optional<std::vector<uint8_t>> PatchBytecode(ShaderStage stage, uint32_t hash,
   std::span<const uint8_t> instructions, std::span<const uint8_t>)
{
   if (!installed || (stage != ShaderStage::Pixel && stage != ShaderStage::Compute) || hash == 0x47811EB4)
      return std::nullopt;
   return JitterPatch::Patch(instructions, stage == ShaderStage::Compute);
}
} // namespace
} // namespace Luma::Game::ArkhamKnight

namespace Luma::Game::Arkham {

using namespace ArkhamKnight;
const Adapter knight = {
   .detect = &Detect,
   .install_hooks = &InstallHooks,
   .player_velocity = [] { return player_velocity_dispatch; },
   .frame_view = [] { std::scoped_lock lock(frame_mutex); return frame_view; },
   .advance_frame = &AdvanceFrame,
   .on_upscaled = [] { std::scoped_lock lock(frame_mutex); upscaled = true; },
   .patch_bytecode = &PatchBytecode,
   .camera = {0x47811EB4},
   .exposure = {0x44283FF8},
   .edges = {0x067FF80F},
   .weights = {0x2F55F98E},
   .neighborhood = {0x42C0137E},
   .tonemap = {0x978BFB09},
};
} // namespace Luma::Game::Arkham
#endif
