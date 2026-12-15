// Metal Gear Solid V: The Phantom Pain — Luma mod (Fox Engine, D3D11): native resolution SR (FSR 3, FSR 4 through DX12 interop, DLSS) in
// place of the game's FXAA. Each part below falls back to the game's own FXAA when it can't run.
// - Jitter: the game has no TAA, so the jitter goes into its camera constants as they're uploaded ("OnUnmapSceneCB()").
// - Motion vectors: a compute pass recorded next to the game's velocity pass rebuilds them in full precision ("DecodeMotionVectors()").
// - SR's slot: the game records its post processing on deferred contexts, so SR splits that command list right before bloom and runs on
//   the immediate context between its two halves ("SplitBeforeBloom()", "OnSRCommandList()"). Bloom, DoF, motion blur and the tonemap
//   then run on its output, and FXAA is skipped. A frame that can't split there runs SR at FXAA's slot instead ("SplitForSR()").
// - Startup: the game quits if its D3D11 device context is wrapped. Luma hooks the real one in place, so that check passes on its own
//   (Test and Development builds log it, see "LogWrapperCheck()").
// - Velocity: the game only draws its velocity passes with Motion Blur on and Post-Processing High or higher, so while SR runs the mod
//   asks for them itself ("InstallVelocityGateHook()"). SR needs Post-Processing Low or higher.
// Assumptions about the engine (measured):
// - A frame's velocity pass, post processing list and FXAA are recorded on the same thread. If not, SR runs at FXAA's slot, or that frame
//   keeps FXAA.
// - A frame's command lists execute before the next frame's, so the one set of motion vector and depth textures isn't rewritten before SR
//   reads it.
// - The camera constants are the only 480 byte constant buffer that matters; the other views of that size are told apart by their
//   projection ("IsMainView()").
// Development builds can also skip FXAA, jitter without SR and flip SR's jitter (the development settings, also through MCP).

#include "Luma.hpp"
#include "Effects/SuperResolution/SuperResolutionModule.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <format>
#include <mutex>
#include <set>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>

#include <safetyhook.hpp>
#include <wrl/client.h>

using namespace Luma;
using Math::float2;
using Microsoft::WRL::ComPtr;
namespace Db = Resources::Database;
namespace SR = Effects::SR;

namespace {
// FXAA 3.11 Quality, after tonemap and before the UI, at every Post-Processing level: SR replaces it, and runs here instead if the frame
// couldn't split before bloom
constexpr uint32_t kFXAAHash = 0x900968FF;
// Full screen velocity (camera motion from depth plus object velocity), only with Motion Blur on and Post-Processing High+
constexpr uint32_t kVelocityHash = 0xA13321B6;
// The first bloom reduction (CopyReductionX4, which reads the scene), early in the post processing list at every Post-Processing level:
// the SR point. Bloom, lens flare, depth of field, motion blur and the tonemap then run on SR's output, the order the FidelityFX and DLSS
// guides give.
constexpr uint32_t kBloomReductionHash = 0x72C1D157;
// "tpp3dfw_TargetMaker" (sic) draws the marked enemy and night vision thermal outlines after SR, onto the final image, with the scene
// constants: they need the game's own camera, without our jitter (see "UnjitterOutlines()")
constexpr uint32_t kOutlineVSHash = 0x3D3E9DE2;

#if DEVELOPMENT
constexpr Settings::Id<bool> kSkipFXAA = {"SkipFXAA"};
#endif
#if DEVELOPMENT || TEST
// The game records its passes on deferred contexts, from several threads
std::atomic<uint32_t> g_fxaa_draws = 0;
std::atomic<uint32_t> g_velocity_draws = 0;
std::atomic<uint32_t> g_motion_blur_draws = 0;
uint32_t g_fxaa_draws_last_frame = 0;
uint32_t g_velocity_draws_last_frame = 0;
uint32_t g_motion_blur_draws_last_frame = 0;
// "MotionBlurMcGuire", the blur itself (twice a frame while the game draws it)
constexpr uint32_t kMotionBlurHash = 0xBFC7D3C2;

// Outlier logger: logs every new FXAA target (view format and size) and every change of the per frame pass counts (menus,
// cutscenes, settings changes...), so the SR code knows each case it has to handle
std::mutex g_fxaa_targets_mutex;
std::set<std::tuple<DXGI_FORMAT, UINT, UINT>> g_fxaa_targets;
uint32_t g_logged_count_changes = 0;
constexpr uint32_t kMaxLoggedCountChanges = 100; // Loading screens might flip them every frame

void LogNewFXAATarget(ID3D11DeviceContext* native_device_context)
{
   ComPtr<ID3D11RenderTargetView> rtv;
   native_device_context->OMGetRenderTargets(1, &rtv, nullptr);
   if (!rtv)
      return;
   ComPtr<ID3D11Resource> resource;
   rtv->GetResource(&resource);
   ComPtr<ID3D11Texture2D> texture;
   if (FAILED(resource.As(&texture)))
      return;
   D3D11_TEXTURE2D_DESC texture_desc;
   texture->GetDesc(&texture_desc);
   D3D11_RENDER_TARGET_VIEW_DESC rtv_desc;
   rtv->GetDesc(&rtv_desc);

   const std::lock_guard lock(g_fxaa_targets_mutex);
   if (g_fxaa_targets.emplace(rtv_desc.Format, texture_desc.Width, texture_desc.Height).second)
   {
      Log::Info("MGSV: new FXAA target {}x{}, view format {}", texture_desc.Width, texture_desc.Height, int(rtv_desc.Format));
   }
}
#endif

#if DEVELOPMENT || TEST
// Right after creating its D3D11 device, the game checks that entries 3 to 99 of its device context's vtable point inside the module
// named "d3d11.dll", and quits (exit code 0, no message) if one doesn't: that's how it detects wrappers such as ReShade's (found by
// ghostinthecamera/mgsv-reshade-fix). Luma hooks the real context's methods in place, so the entries stay where they are and the check
// passes. The game gives no hint when it fails, so this repeats the check on the real context and logs the outcome.
void LogWrapperCheck(ID3D11Device* native_device)
{
   ComPtr<ID3D11DeviceContext> context;
   native_device->GetImmediateContext(&context);
   void* const* const vtable = *reinterpret_cast<void* const* const*>(context.Get());
   for (int entry = 3; entry < 100; entry++)
   {
      HMODULE module = nullptr;
      char path[MAX_PATH] = "no module";
      if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCSTR>(vtable[entry]), &module))
         GetModuleFileNameA(module, path, MAX_PATH);
      const char* const file_name = strrchr(path, '\\');
      if (_stricmp(file_name ? file_name + 1 : path, "d3d11.dll") != 0)
      {
         Log::Error("MGSV: the game's wrapper check will fail and the game will quit: entry {} of its device context's vtable points into \"{}\", outside d3d11.dll", entry, path);
         return;
      }
   }
   Log::Info("MGSV: the game's wrapper check will pass (entries 3 to 99 of its device context's vtable point into d3d11.dll)");
}
#endif

// A process-wide hook, installed once and kept until the process exits. Another mod's inline hook on the same function stays in the
// chain (SafetyHook relocates its jump).
// SR's motion vectors come from the game's velocity passes, which it only draws when "GrPluginMotionBlur::PreExec()" asks for them:
// with Motion Blur on and Post-Processing High or higher. The blur itself ("Exec()") checks the same, so asking after PreExec while SR
// runs gives SR its motion vectors and leaves the blur to the game's settings. PreExec (RVA 0x1E2D80 in 1.0.15.4) is found by its first
// two instructions, and its request is checked at its place in the function, which proves the flag we set. Another build doesn't match
// (nor a PreExec another mod has patched), and SR keeps those requirements.
constexpr uint8_t kVelocityGateStart[] = {0x80, 0x79, 0x68, 0x00, 0x49, 0x8B, 0x80, 0x70, 0x05, 0x00, 0x00}; // cmp byte ptr [rcx + 0x68], 0; mov rax, [r8 + 0x570]
constexpr size_t kVelocityRequestOffset = 87;
constexpr uint8_t kVelocityRequest[] = {0x48, 0x8B, 0x82, 0xD0, 0x00, 0x00, 0x00, 0x48, 0x83, 0x08, 0x01}; // mov rax, [rdx + 0xD0]; or qword ptr [rax], 1
constexpr size_t kPassFlagsOffset = 0xD0;
constexpr uint64_t kVelocityPassesFlag = 1;

safetyhook::InlineHook g_velocity_gate_hook;
std::atomic<bool> g_request_velocity = false; // SR is on and has a point to run at (refreshed every present)

void HookedVelocityGate(void* plugin, uint8_t* context, void* view)
{
   g_velocity_gate_hook.call<void>(plugin, context, view);
   if (!g_request_velocity.load(std::memory_order_relaxed))
      return;
   if (uint64_t* const pass_flags = *reinterpret_cast<uint64_t**>(context + kPassFlagsOffset))
      *pass_flags |= kVelocityPassesFlag; // PreExec's own write, on the same recording thread
}

// Counts the matches of PreExec in one section and keeps the last one. A page that can't be read ends the scan (once, at startup).
bool ScanForVelocityGate(const uint8_t* begin, const uint8_t* end, const std::boyer_moore_horspool_searcher<const uint8_t*>& searcher, const uint8_t*& found, uint32_t& matches)
{
   __try
   {
      for (const uint8_t* it = std::search(begin, end, searcher); it != end; it = std::search(it + 1, end, searcher))
      {
         if (size_t(end - it) < kVelocityRequestOffset + sizeof(kVelocityRequest))
            break;
         if (std::memcmp(it + kVelocityRequestOffset, kVelocityRequest, sizeof(kVelocityRequest)) == 0)
         {
            found = it;
            matches++;
         }
      }
      return true;
   }
   __except (EXCEPTION_EXECUTE_HANDLER)
   {
      return false;
   }
}

// The single match of PreExec in the game's executable sections, or null
const uint8_t* FindVelocityGate()
{
   const auto* base = reinterpret_cast<const uint8_t*>(GetModuleHandleW(nullptr));
   const auto* nt_headers = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
   const IMAGE_SECTION_HEADER* section = IMAGE_FIRST_SECTION(nt_headers);
   const std::boyer_moore_horspool_searcher<const uint8_t*> searcher(std::cbegin(kVelocityGateStart), std::cend(kVelocityGateStart));
   const uint8_t* found = nullptr;
   uint32_t matches = 0;
   for (WORD i = 0; i < nt_headers->FileHeader.NumberOfSections; i++, section++)
   {
      constexpr DWORD kReadableCode = IMAGE_SCN_MEM_EXECUTE | IMAGE_SCN_MEM_READ;
      if ((section->Characteristics & kReadableCode) != kReadableCode)
         continue;
      const uint8_t* const begin = base + section->VirtualAddress;
      if (!ScanForVelocityGate(begin, begin + section->Misc.VirtualSize, searcher, found, matches))
         return nullptr;
   }
   return matches == 1 ? found : nullptr;
}

// At device creation, before the game records its first frame. Never unhooked: the game's recording threads call PreExec until the
// process exits, and unhooking under them isn't safe.
void InstallVelocityGateHook()
{
   if (g_velocity_gate_hook)
      return;
   const auto scan_start = std::chrono::steady_clock::now();
   const uint8_t* const gate = FindVelocityGate();
   const double scan_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - scan_start).count();
   if (!gate)
   {
      Log::Warning("MGSV: the motion blur plugin's velocity request wasn't found (another game build?), so SR needs Motion Blur on and Post-Processing High or higher");
      return;
   }
   auto hook = safetyhook::InlineHook::create(const_cast<uint8_t*>(gate), reinterpret_cast<void*>(&HookedVelocityGate));
   if (!hook)
   {
      Log::Warning("MGSV: couldn't hook the motion blur plugin's velocity request, so SR needs Motion Blur on and Post-Processing High or higher");
      return;
   }
   g_velocity_gate_hook = std::move(*hook);
   Log::Info("MGSV: SR asks for the game's velocity passes itself (motion blur plugin at exe + 0x{:X}, found in {:.1f} ms)", gate - reinterpret_cast<const uint8_t*>(GetModuleHandleW(nullptr)), scan_ms);
}

// Fox Engine's scene constants ("cVSScene" and "cPSScene", the same 30 float4 rows for both stages) carry the camera, and shaders dot
// the rows with the position (clip.x = dot(row 0, position)).
// The engine supports off center cameras: geometry uses the off center terms of the projections, and position reconstruction
// (lighting, shadows, velocity) subtracts "m_cameraCenterOffset" (NDC) from the screen position. So the jitter shifts both together.
constexpr UINT kSceneCBSize = 480;
constexpr int kRowProjectionView = 0; // "m_projectionView"
constexpr int kRowProjection = 4; // "m_projection"
constexpr int kRowViewOrPrevProjectionView = 8; // "m_view", but the velocity passes get the previous view projection here
constexpr int kRowInvView = 16; // "m_shadowProjection2", but the velocity pass gets its view to world here
constexpr int kRowEyePos = 20; // "m_eyepos"
constexpr int kRowProjectionParam = 21; // "m_projectionParam" (view position reconstruction terms)
constexpr int kRowViewportSize = 22; // "m_viewportSize" (width, height, near, far)
constexpr int kRowCameraCenterOffset = 28; // "m_cameraCenterOffset"
using SceneRows = float[kSceneCBSize / 16][4];

// A frame that can't split before bloom (seen on a scene's first frame) runs SR at FXAA's slot instead. That's a soft failure, logged as a
// warning on its 1st, 10th, 100th... time, so a layout that never fits can't flood the log.
enum class SRFallback : int
{
   NoBloomReduction, // FXAA came first on the frame's thread
   BloomSplitImpossible, // The bloom reduction's input isn't a render size scene SR can write, or a split is still pending
   Count
};

// Repeated warnings are logged on their 1st, 10th, 100th, 1000th, then every 10000th time
bool IsLoggedCount(uint32_t count)
{
   return count == 1 || count == 10 || count == 100 || count == 1000 || count % 10000 == 0;
}

std::atomic<uint32_t> g_sr_fallbacks[int(SRFallback::Count)] = {};

void LogSRFallback(SRFallback kind, const char* reason)
{
   const uint32_t count = ++g_sr_fallbacks[int(kind)];
   if (IsLoggedCount(count))
   {
      Log::Warning("MGSV: SR couldn't run before bloom, so it runs at FXAA's slot ({} time{}): {}", count, count == 1 ? "" : "s", reason);
   }
}

#if DEVELOPMENT
constexpr Settings::Id<bool> kJitterEnable = {"JitterWithoutSR"}; // Jitter without SR too (to see it with FXAA)
constexpr Settings::Id<bool> kDecodeMotionVectors = {"DecodeMotionVectorsWithoutSR"}; // Decode without SR too (for the MCP readbacks)
constexpr Settings::Id<bool> kFlipJitterX = {"FlipJitterX"}; // SR input A/B knobs, in case a sign convention is off
constexpr Settings::Id<bool> kFlipJitterY = {"FlipJitterY"};
#endif

// SR state: what the per map and per draw checks read
bool SrActive()
{
   return Settings::IsEnabled() && SR::IsActive(); // The game's maps are reported while Luma is off too
}

// Without the velocity pass there are no motion vectors, so SR and its jitter stay off
std::atomic<uint32_t> g_presents_since_velocity = UINT32_MAX / 2;
// Without the bloom reduction and FXAA (Post-Processing Off) SR has no point to run at, and its jitter alone would shake the image
std::atomic<uint32_t> g_presents_since_sr_point = UINT32_MAX / 2;
// Worked out once per present, so the per map and per draw checks only read flags: SR is picked and not paused ("g_sr_selected"), and
// it also has its inputs ("g_sr_usable")
std::atomic<bool> g_sr_selected = false;
std::atomic<bool> g_sr_usable = false;
// Safety net: if split command lists keep going unexecuted, or SR keeps failing or not taking FXAA's place, SR and its jitter pause for a
// few seconds (FXAA meanwhile), then SR tries again
constexpr uint32_t kFailuresToPauseSR = 10;
constexpr uint32_t kPresentsPerSRPause = 300; // About 5 seconds at 60 fps
std::atomic<bool> g_sr_paused = false;
std::atomic<uint32_t> g_sr_pauses = 0;
std::atomic<uint32_t> g_sr_failures_in_a_row = 0;
// FXAA drew over a jittered scene (SR didn't take its place), so that frame shakes. Counted at present, like an SR failure.
std::atomic<bool> g_fxaa_over_jitter = false;

bool SrUsable()
{
   return g_sr_usable.load(std::memory_order_relaxed) && !g_sr_paused.load(std::memory_order_relaxed);
}

void PauseSR(const char* reason)
{
   if (g_sr_paused.exchange(true))
      return;
   const uint32_t pauses = ++g_sr_pauses;
   if (IsLoggedCount(pauses))
   {
      Log::Warning("MGSV: SR paused for a few seconds, FXAA meanwhile ({} time{}): {}", pauses, pauses == 1 ? "" : "s", reason);
   }
}

// A frame SR doesn't draw has no AA (FXAA was skipped for it), and FXAA over the jitter shakes: if either keeps happening, SR pauses
void CountSRResult(bool drawn, const char* failure)
{
   if (drawn)
      g_sr_failures_in_a_row = 0;
   else if (++g_sr_failures_in_a_row >= kFailuresToPauseSR)
      PauseSR(std::format("{}, {} frames in a row", failure, kFailuresToPauseSR).c_str());
}

// The velocity pass's camera of the frame being recorded on this thread, without our jitter: its upload comes right before its draw,
// where the motion vector decode rebuilds camera motion from it. It also carries the frame's jitter for SR: the game records the
// velocity pass and FXAA of a frame on the same thread (measured).
struct VelocityCamera
{
   CB::LumaGameData data = {};
   float jitter_x = 0.f; // Pixels, as SR takes them
   float jitter_y = 0.f;
   float vertical_fov = 0.f; // Radians
   float near_plane = 0.f;
   float far_plane = 0.f;
   bool valid = false;
};

thread_local VelocityCamera t_velocity_camera;
// This thread decoded the motion vectors of the frame it's recording (at its velocity pass), so that frame's FXAA can become SR
thread_local bool t_decoded_motion_vectors = false;
// Whether the frame this thread records split before bloom (the same thread records its velocity pass, the post processing list and
// FXAA's list): set at the bloom reduction, read at FXAA, reset at FXAA and at the velocity pass
enum class BloomSplit : uint8_t
{
   None, // No bloom reduction yet
   Done, // SR runs before bloom, FXAA goes
   Failed, // Logged there: SR runs at FXAA's slot
};
thread_local BloomSplit t_bloom_split = BloomSplit::None;

// The aspect ratio of the camera the velocity pass uses (the only upload with the previous view projection), i.e. the main camera,
// whatever the resolution, aspect ratio or pillarboxing. Until it's seen, the output's aspect ratio stands in. Another camera that
// uploaded the previous view projection too would take its place.
std::atomic<float> g_main_aspect_ratio = 0.f;

// Frame identity: the jitter phase. Every main view upload of a frame gets that frame's phase, and consecutive frames get consecutive
// phases; a misfire of the still camera rule below repeats or skips one phase.
// The jitter phase of each frame, keyed by the frame's camera state. The game records its frames on worker threads, and the passes of
// a frame in no fixed order (some of them after its FXAA, sometimes the next frame's before it), so no record time event (present,
// FXAA draw) is a reliable frame boundary. All the main view uploads of a frame carry the same camera state instead: the depth row of
// the view projection (the camera's forward axis and distance term, independent of the projection) and the eye position.
// A mismatch between the passes of a frame would break depth pre-passes (the terrain's goes black).
struct FrameKey
{
   float rows[2][4];

   bool operator==(const FrameKey& other) const
   {
      return std::memcmp(rows, other.rows, sizeof(rows)) == 0;
   }
};

struct FramePhase
{
   FrameKey key;
   uint32_t frame = 0;
   uint32_t phase = 0;
   bool counted = false; // Its velocity pass upload was seen
   bool valid = false;
   uint32_t generation = 0; // See "g_generation"
};

std::mutex g_frame_phases_mutex;
std::array<FramePhase, 8> g_frame_phases; // The latest camera keys (interleaved recording spans two frames)
uint32_t g_next_frame = 0;
// Main camera frames so far, counted at their velocity pass upload (exactly one per frame), picks the phase of each new camera key.
// Other uploads with a camera state of their own (the previous camera's values re-uploaded early in many frames) can't consume phases.
uint32_t g_main_frames = 0;

// A perfectly still camera uploads the same key every frame, which would freeze the jitter. Its next frame starts at the first main view
// upload after a present that follows a pause of at least 1 ms in the uploads (the gap between two frames' recording): that starts a new
// generation, and a key from an older generation takes the next phase.
uint32_t g_generation = 0;
std::atomic<uint32_t> g_presents = 0;
uint32_t g_last_upload_present = UINT32_MAX; // "g_presents" at the last main view upload
std::chrono::steady_clock::time_point g_last_upload_time;

// Frames with an identical camera state share a phase, until a still camera's next frame (see "g_generation")
uint32_t GetJitterPhase(const SceneRows& rows, bool velocity_upload)
{
   FrameKey key;
   std::memcpy(key.rows[0], rows[kRowProjectionView + 3], sizeof(key.rows[0]));
   std::memcpy(key.rows[1], rows[kRowEyePos], sizeof(key.rows[1]));

   const std::lock_guard lock(g_frame_phases_mutex);
   FramePhase* frame_phase = nullptr;
   for (FramePhase& candidate : g_frame_phases)
   {
      if (candidate.valid && candidate.key == key)
      {
         frame_phase = &candidate;
         break;
      }
   }

   // A still camera's next frame (see "g_generation")
   const auto now = std::chrono::steady_clock::now();
   const uint32_t present = g_presents.load(std::memory_order_relaxed);
   if (present != g_last_upload_present && now - g_last_upload_time >= std::chrono::milliseconds(1))
      g_generation++;
   g_last_upload_present = present;
   g_last_upload_time = now;
   if (frame_phase && frame_phase->generation != g_generation)
   {
      // The same camera in a later frame takes that frame's phase
      frame_phase->phase = g_main_frames % SR::GetDefaultJitterPhases();
      frame_phase->counted = false;
      frame_phase->generation = g_generation;
   }

   if (!frame_phase)
   {
      const uint32_t frame = g_next_frame++;
      frame_phase = &g_frame_phases[frame % g_frame_phases.size()];
      *frame_phase = {key, frame, g_main_frames % SR::GetDefaultJitterPhases(), false, true};
      frame_phase->generation = g_generation;
   }
   if (velocity_upload && !frame_phase->counted)
   {
      frame_phase->counted = true;
      g_main_frames++;
   }
   return frame_phase->phase;
}

// The scene cbuffer this thread mapped (each deferred context is recorded by one thread at a time)
struct PendingSceneCBMap
{
   const ID3D11Buffer* buffer = nullptr; // Not owned, only compared
   void* data = nullptr;
};

thread_local PendingSceneCBMap t_pending_scene_cb_map;

// This thread's last jittered scene cbuffer upload, with the game's own rows, for the outlines (see "UnjitterOutlines()")
struct JitteredUpload
{
   const ID3D11Buffer* buffer = nullptr; // Not owned, only compared
   SceneRows game_rows;
   bool restored = false; // The game's rows are back in the buffer
};

thread_local JitteredUpload t_last_jittered_upload;

// The depth (w) row of a view projection is the camera's unit forward axis (plus its distance term)
bool IsViewProjectionWRow(const float (&row)[4], const float (&current_w_row)[4])
{
   const float length_sq = row[0] * row[0] + row[1] * row[1] + row[2] * row[2];
   const float alignment = row[0] * current_w_row[0] + row[1] * current_w_row[1] + row[2] * current_w_row[2];
   return std::abs(length_sq - 1.f) < 0.01f && alignment > 0.5f;
}

// Main view only: a perspective projection (w = view z, which leaves out orthographic shadow views) with the main camera's aspect
// ratio (spot light shadow views are square). Every view reports the output size as its viewport, so that can't tell them apart.
bool IsMainView(const SceneRows& rows, float2 output_size, bool& prev_projection_view)
{
   const float (&w_row)[4] = rows[kRowProjection + 3];
   const bool perspective = w_row[0] == 0.f && w_row[1] == 0.f && w_row[2] == 1.f && w_row[3] == 0.f;
   prev_projection_view = IsViewProjectionWRow(rows[kRowViewOrPrevProjectionView + 3], rows[kRowProjectionView + 3]);
   const float aspect_ratio = rows[kRowProjection][0] != 0.f ? std::abs(rows[kRowProjection + 1][1] / rows[kRowProjection][0]) : 0.f;
   if (perspective && prev_projection_view)
   {
      g_main_aspect_ratio = aspect_ratio;
   }
   const float main_aspect_ratio = g_main_aspect_ratio > 0.f ? g_main_aspect_ratio.load() : (output_size.x / output_size.y);
   const bool main_view = perspective && std::abs(aspect_ratio - main_aspect_ratio) < main_aspect_ratio * 0.005f;
   return main_view;
}

// Shifts the view by "offset" (NDC), like an off center projection: clip.xy += offset * clip.w
void JitterView(SceneRows& rows, bool prev_projection_view, float offset_x, float offset_y)
{
   const auto shift = [&](int first_row) {
      for (int i = 0; i < 4; i++)
      {
         rows[first_row][i] += offset_x * rows[first_row + 3][i];
         rows[first_row + 1][i] += offset_y * rows[first_row + 3][i];
      }
   };
   shift(kRowProjection);
   shift(kRowProjectionView);
   // The velocity pass computes velocity from the rasterized (jittered) pixel position and the previous view projection:
   // shifting that one by the same offset keeps velocity, and thus motion blur, free of jitter
   if (prev_projection_view)
   {
      shift(kRowViewOrPrevProjectionView);
   }
   rows[kRowCameraCenterOffset][0] += offset_x;
   rows[kRowCameraCenterOffset][1] += offset_y;
}

// For write discard maps of buffers (see "PostMap()")
void OnMapSceneCB(ID3D11Buffer* buffer, void* data)
{
   // Only SR (or the development tools) needs the scene constants: skip the per map work otherwise (the game maps thousands of buffers).
   // The camera is parsed whenever SR is picked, so the first frame SR runs on already has its own.
   bool needed = g_sr_selected.load(std::memory_order_relaxed);
#if DEVELOPMENT
   needed |= Settings::Get(kJitterEnable) || Settings::Get(kDecodeMotionVectors);
#endif
   if (!needed)
      return;
   D3D11_BUFFER_DESC desc;
   buffer->GetDesc(&desc);
   if (desc.ByteWidth == kSceneCBSize && (desc.BindFlags & D3D11_BIND_CONSTANT_BUFFER) != 0)
   {
      t_pending_scene_cb_map = {buffer, data};
   }
}

// The unmap of a scene cbuffer this thread mapped, before the real one, so the mapped memory still takes our changes
void OnUnmapSceneCB(const DeviceData& device_data, ID3D11Buffer* buffer, void* data)
{
   // A new upload replaces the rows that buffer held (they're kept again below if we jitter them)
   if (t_last_jittered_upload.buffer == buffer)
      t_last_jittered_upload.buffer = nullptr;

   // Work on a copy, the mapped memory is write combined (slow to read)
   SceneRows rows;
   std::memcpy(rows, data, sizeof(rows));
   bool prev_projection_view = false;
   const Math::uint2 output_size = device_data.GetResolutions().output;
   const float2 output_resolution = {float(output_size.x), float(output_size.y)};
   if (!IsMainView(rows, output_resolution, prev_projection_view))
      return;

   if (prev_projection_view)
   {
      VelocityCamera& camera = t_velocity_camera;
      // Previous view projection x view to world, in double: both carry the eye position (hundreds of meters to kilometers from the
      // map origin), which cancels out here instead of in the decode's float math
      float view_to_prev_clip[4][4];
      for (int i = 0; i < 4; i++)
      {
         for (int j = 0; j < 4; j++)
         {
            double sum = 0.0;
            for (int k = 0; k < 4; k++)
            {
               sum += double(rows[kRowViewOrPrevProjectionView + i][k]) * double(rows[kRowInvView + k][j]);
            }
            view_to_prev_clip[i][j] = float(sum);
         }
      }
      std::memcpy(camera.data.ViewToPrevClip, view_to_prev_clip, sizeof(camera.data.ViewToPrevClip));
      std::memcpy(&camera.data.ProjectionParam, rows[kRowProjectionParam], sizeof(camera.data.ProjectionParam));
      camera.data.CameraCenterOffset = {rows[kRowCameraCenterOffset][0], rows[kRowCameraCenterOffset][1]};
      camera.data.RenderSize = {rows[kRowViewportSize][0], rows[kRowViewportSize][1]};
      camera.jitter_x = 0.f;
      camera.jitter_y = 0.f;
      camera.vertical_fov = rows[kRowProjection + 1][1] != 0.f ? 2.f * std::atan(1.f / std::abs(rows[kRowProjection + 1][1])) : 0.f;
      camera.near_plane = rows[kRowViewportSize][2];
      camera.far_plane = rows[kRowViewportSize][3];
      camera.valid = true;
   }

   bool jitter = SrUsable();
#if DEVELOPMENT
   jitter |= Settings::Get(kJitterEnable);
#endif
   if (!jitter)
      return;

   // Halton(2, 3) in pixels of the game's render viewport, as an NDC offset (NDC y goes up, pixels go down)
   const uint32_t phase = GetJitterPhase(rows, prev_projection_view);
   const float jitter_x = SR::HaltonSequence(phase, 2);
   const float jitter_y = SR::HaltonSequence(phase, 3);
   const float render_width = rows[kRowViewportSize][0] > 0.f ? rows[kRowViewportSize][0] : output_resolution.x;
   const float render_height = rows[kRowViewportSize][1] > 0.f ? rows[kRowViewportSize][1] : output_resolution.y;
   const float offset_x = 2.f * jitter_x / render_width;
   const float offset_y = -2.f * jitter_y / render_height;
   JitteredUpload& last_upload = t_last_jittered_upload;
   std::memcpy(last_upload.game_rows, rows, sizeof(rows));
   last_upload.buffer = buffer;
   last_upload.restored = false;
   JitterView(rows, prev_projection_view, offset_x, offset_y);
   std::memcpy(data, rows, sizeof(rows));
   if (prev_projection_view)
   {
      t_velocity_camera.data.CameraCenterOffset.x += offset_x;
      t_velocity_camera.data.CameraCenterOffset.y += offset_y;
      t_velocity_camera.jitter_x = jitter_x;
      t_velocity_camera.jitter_y = jitter_y;
   }
}

// The outlines draw after SR (see "kOutlineVSHash") with this thread's last scene cbuffer upload, which carries our jitter: before their
// first draw, that buffer gets the game's own rows back. They stay for the rest of its draws, which all come after SR too.
// Luma doesn't report its own calls to the hooks, so this write isn't taken for an upload of the game's.
void UnjitterOutlines(ID3D11DeviceContext* native_device_context, const std::array<uint32_t, 6>& original_shader_hashes)
{
   JitteredUpload& last_upload = t_last_jittered_upload;
   if (last_upload.buffer == nullptr || last_upload.restored || original_shader_hashes[size_t(ShaderStage::Vertex)] != kOutlineVSHash)
      return;
   if (!SrUsable())
   {
      last_upload.buffer = nullptr; // Uploads aren't followed without SR, so this one could be stale
      return;
   }
   ComPtr<ID3D11Buffer> bound;
   native_device_context->VSGetConstantBuffers(2, 1, &bound);
   if (bound.Get() != last_upload.buffer)
      return;
   // A new version of the buffer for the draws recorded from here on (deferred contexts take write discard maps of dynamic buffers)
   D3D11_MAPPED_SUBRESOURCE mapped;
   if (SUCCEEDED(native_device_context->Map(bound.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
   {
      std::memcpy(mapped.pData, last_upload.game_rows, sizeof(SceneRows));
      native_device_context->Unmap(bound.Get(), 0);
      last_upload.restored = true;
   }
}

// A split command list waiting for SR (split at the bloom reduction, or at FXAA), run when the rest of that command list executes
struct SRJob
{
   ComPtr<ID3D11CommandList> partial_command_list; // Everything the deferred context recorded before the split
   ComPtr<ID3D11ShaderResourceView> source_srv; // The scene before bloom, or FXAA's input (a copy of the tonemapped image)
   ComPtr<ID3D11RenderTargetView> target_rtv; // The same scene, or FXAA's output (where the UI draws next)
   ComPtr<ID3D11Texture2D> motion_vectors; // The textures this frame's decode wrote (they're recreated on resolution changes)
   ComPtr<ID3D11Texture2D> depth;
   UINT width = 0;
   UINT height = 0;
   float jitter_x = 0.f;
   float jitter_y = 0.f;
   float vertical_fov = 0.f;
   float near_plane = 0.f;
   float far_plane = 0.f;
   uint32_t present_index = 0;
   bool before_bloom = false; // SR writes the scene it read back in place, colour only (depth of field and motion blur read its alpha)
};

std::mutex g_sr_jobs_mutex;
std::unordered_map<ID3D11DeviceContext*, SRJob> g_sr_jobs_by_context; // Split, until the game finishes the rest of the list
std::unordered_map<ID3D11CommandList*, SRJob> g_sr_jobs_by_command_list; // Until that command list executes
} // namespace

struct Luma::Game::GameDeviceData
{
   std::mutex textures_mutex;
   // SR's motion vectors (R16G16_FLOAT) and depth (R32_FLOAT), at render size, written by "MGSV_DecodeMotionVectors"
   ComPtr<ID3D11Texture2D> motion_vectors;
   ComPtr<ID3D11UnorderedAccessView> motion_vectors_uav;
   ComPtr<ID3D11Texture2D> depth;
   ComPtr<ID3D11UnorderedAccessView> depth_uav;
   // SR's input and output (which must be a UAV, FXAA's target isn't one). They're R8G8B8A8 because the FidelityFX DX11 backend has no
   // B8G8R8A8 formats (FXAA's input and target are): copied from FXAA's input and into its target with Luma's copy shaders
   ComPtr<ID3D11Texture2D> sr_input;
   ComPtr<ID3D11RenderTargetView> sr_input_rtv;
   ComPtr<ID3D11Texture2D> sr_output;
   ComPtr<ID3D11ShaderResourceView> sr_output_srv;
   // Before bloom, SR writes the scene back through this view of it (the game only reads the scene there)
   ComPtr<ID3D11Texture2D> scene;
   ComPtr<ID3D11RenderTargetView> scene_rtv;
   // Writes colour only, so SR keeps the scene's alpha before bloom (depth of field and motion blur read it)
   ComPtr<ID3D11BlendState> color_only_blend_state;
   // SR drew since the last present (otherwise its history resets on the next SR frame)
   std::atomic<bool> sr_drawn = false;
   bool force_reset_sr = false;
   // The SR type at the last present: picking another one ends a safety net pause
   SR::Type sr_type_at_present = SR::Type::None;
};

namespace {
Game::GameDeviceData& GetGameDeviceData(DeviceData& device_data)
{
   return *device_data.game;
}

// (Re)creates a render size texture (shader resource and unordered access, plus render target when its view is asked for), and the views asked for
bool EnsureTexture(ID3D11Device* native_device, ComPtr<ID3D11Texture2D>& texture, ComPtr<ID3D11UnorderedAccessView>* uav, UINT width, UINT height, DXGI_FORMAT format,
   ComPtr<ID3D11ShaderResourceView>* srv = nullptr, ComPtr<ID3D11RenderTargetView>* rtv = nullptr)
{
   D3D11_TEXTURE2D_DESC desc = {};
   if (texture)
   {
      texture->GetDesc(&desc);
      if (desc.Width == width && desc.Height == height && desc.Format == format)
         return true;
   }
   texture.Reset();
   if (uav)
      uav->Reset();
   if (srv)
      srv->Reset();
   if (rtv)
      rtv->Reset();
   desc = {};
   desc.Width = width;
   desc.Height = height;
   desc.MipLevels = 1;
   desc.ArraySize = 1;
   desc.Format = format;
   desc.SampleDesc.Count = 1;
   desc.Usage = D3D11_USAGE_DEFAULT;
   desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
   if (rtv)
      desc.BindFlags |= D3D11_BIND_RENDER_TARGET;
   if (FAILED(native_device->CreateTexture2D(&desc, nullptr, &texture)))
      return false;
   if ((uav && FAILED(native_device->CreateUnorderedAccessView(texture.Get(), nullptr, uav->ReleaseAndGetAddressOf()))) ||
      (srv && FAILED(native_device->CreateShaderResourceView(texture.Get(), nullptr, srv->ReleaseAndGetAddressOf()))) ||
      (rtv && FAILED(native_device->CreateRenderTargetView(texture.Get(), nullptr, rtv->ReleaseAndGetAddressOf()))))
   {
      texture.Reset();
      return false;
   }
   return true;
}

// Recorded in the game's own deferred command list, right before its velocity pass draws: its depth and object velocity are bound there
bool DecodeMotionVectors(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, DeviceData& device_data)
{
   ComPtr<ID3D11ShaderResourceView> srvs[2]; // t2 depth, t3 object velocity (see the pass map)
   native_device_context->PSGetShaderResources(2, 2, srvs[0].GetAddressOf());
   if (!srvs[0] || !srvs[1])
      return false;

   const UINT width = UINT(t_velocity_camera.data.RenderSize.x);
   const UINT height = UINT(t_velocity_camera.data.RenderSize.y);
   auto& game_device_data = GetGameDeviceData(device_data);
   ComPtr<ID3D11UnorderedAccessView> uavs[2];
   {
      const std::lock_guard lock(game_device_data.textures_mutex);
      if (!EnsureTexture(native_device, game_device_data.motion_vectors, std::addressof(game_device_data.motion_vectors_uav), width, height, DXGI_FORMAT_R16G16_FLOAT) ||
         !EnsureTexture(native_device, game_device_data.depth, std::addressof(game_device_data.depth_uav), width, height, DXGI_FORMAT_R32_FLOAT))
         return false;
      uavs[0] = game_device_data.motion_vectors_uav;
      uavs[1] = game_device_data.depth_uav;
   }

   constexpr uint64_t kShader = "MGSV_DecodeMotionVectors"_h;
   if (!Db::HasShader(native_device, kShader))
      return false;

   Draw::D3D11::StateStack compute_state{.mask = Draw::COMPUTE};
   Draw::D3D11::Save(native_device_context, compute_state);
   Db::BindShader(native_device_context, kShader); // With LumaData
   ID3D11ShaderResourceView* const cs_srvs[2] = {srvs[0].Get(), srvs[1].Get()};
   native_device_context->CSSetShaderResources(0, 2, cs_srvs);
   ID3D11UnorderedAccessView* const cs_uavs[2] = {uavs[0].Get(), uavs[1].Get()};
   native_device_context->CSSetUnorderedAccessViews(0, 2, cs_uavs, nullptr);
   native_device_context->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
   Draw::D3D11::Restore(native_device_context, compute_state);
   return true;
}

bool FillSRJobFrame(SRJob& job, DeviceData& device_data);

// At the FXAA draw, on its deferred context, if the frame couldn't split before bloom: close the command list before FXAA (SR runs
// between this part and the rest)
bool SplitForSR(ID3D11DeviceContext* native_device_context, DeviceData& device_data)
{
   ComPtr<ID3D11ShaderResourceView> source_srv;
   native_device_context->PSGetShaderResources(0, 1, &source_srv);
   ComPtr<ID3D11RenderTargetView> target_rtv;
   native_device_context->OMGetRenderTargets(1, &target_rtv, nullptr);
   if (!source_srv || !target_rtv)
      return false;

   SRJob job;
   ComPtr<ID3D11Resource> target;
   target_rtv->GetResource(&target);
   ComPtr<ID3D11Texture2D> target_texture;
   if (FAILED(target.As(&target_texture)))
      return false;
   D3D11_TEXTURE2D_DESC target_desc;
   target_texture->GetDesc(&target_desc);
   job.width = target_desc.Width;
   job.height = target_desc.Height;
   // SR replaces AA at the render size, into a single sample target (else FXAA stays). The copies in and out of SR take any format.
   if (target_desc.SampleDesc.Count != 1 || job.width != UINT(t_velocity_camera.data.RenderSize.x) || job.height != UINT(t_velocity_camera.data.RenderSize.y))
      return false;
   job.source_srv = std::move(source_srv);
   job.target_rtv = std::move(target_rtv);
   if (!FillSRJobFrame(job, device_data))
      return false;

   // Closed before the job is registered: our own split must never pass for the end of the game's command list
   if (FAILED(native_device_context->FinishCommandList(TRUE, &job.partial_command_list)))
      return false;
   const std::lock_guard lock(g_sr_jobs_mutex);
   g_sr_jobs_by_context[native_device_context] = std::move(job);
   return true;
}

// The frame's motion vectors, depth and camera for SR, from this thread's velocity pass
bool FillSRJobFrame(SRJob& job, DeviceData& device_data)
{
   {
      auto& game_device_data = GetGameDeviceData(device_data);
      const std::lock_guard lock(game_device_data.textures_mutex);
      job.motion_vectors = game_device_data.motion_vectors;
      job.depth = game_device_data.depth;
   }
   if (!job.motion_vectors || !job.depth)
      return false;
   job.jitter_x = t_velocity_camera.jitter_x;
   job.jitter_y = t_velocity_camera.jitter_y;
   job.vertical_fov = t_velocity_camera.vertical_fov;
   job.near_plane = t_velocity_camera.near_plane;
   job.far_plane = t_velocity_camera.far_plane;
   job.present_index = g_presents;
   return true;
}

// At the first bloom reduction, on the thread that decoded this frame's motion vectors: close the post processing list there, so SR runs
// before the rest of it, in place on the scene the reduction reads (through the game's own view of it, and a render target view alike)
bool SplitBeforeBloom(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, DeviceData& device_data)
{
   {
      const std::lock_guard lock(g_sr_jobs_mutex);
      if (g_sr_jobs_by_context.contains(native_device_context))
         return false;
   }
   ComPtr<ID3D11ShaderResourceView> scene_srv;
   native_device_context->PSGetShaderResources(0, 1, &scene_srv);
   if (!scene_srv)
      return false;
   ComPtr<ID3D11Resource> resource;
   scene_srv->GetResource(&resource);
   ComPtr<ID3D11Texture2D> scene;
   if (FAILED(resource.As(&scene)))
      return false;
   D3D11_TEXTURE2D_DESC desc;
   scene->GetDesc(&desc);
   SRJob job;
   job.before_bloom = true;
   job.width = UINT(t_velocity_camera.data.RenderSize.x);
   job.height = UINT(t_velocity_camera.data.RenderSize.y);
   if (desc.SampleDesc.Count != 1 || desc.Width != job.width || desc.Height != job.height || (desc.BindFlags & D3D11_BIND_RENDER_TARGET) == 0)
      return false;

   ComPtr<ID3D11RenderTargetView> scene_rtv;
   {
      auto& game_device_data = GetGameDeviceData(device_data);
      const std::lock_guard lock(game_device_data.textures_mutex);
      if (game_device_data.scene.Get() != scene.Get())
      {
         D3D11_SHADER_RESOURCE_VIEW_DESC srv_desc;
         scene_srv->GetDesc(&srv_desc);
         D3D11_RENDER_TARGET_VIEW_DESC rtv_desc = {};
         rtv_desc.Format = srv_desc.Format; // The stored, gamma encoded values (UNORM), like the game reads them
         rtv_desc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
         game_device_data.scene = scene;
         game_device_data.scene_rtv.Reset();
         native_device->CreateRenderTargetView(scene.Get(), &rtv_desc, &game_device_data.scene_rtv);
      }
      scene_rtv = game_device_data.scene_rtv;
   }
   if (!scene_rtv || !FillSRJobFrame(job, device_data))
      return false;
   job.source_srv = std::move(scene_srv);
   job.target_rtv = std::move(scene_rtv);

   // Closed before the job is registered, like at FXAA
   if (FAILED(native_device_context->FinishCommandList(TRUE, &job.partial_command_list)))
      return false;
   const std::lock_guard lock(g_sr_jobs_mutex);
   g_sr_jobs_by_context[native_device_context] = std::move(job);
#if DEVELOPMENT || TEST
   static std::atomic<bool> logged = false;
   if (!logged.exchange(true))
   {
      Log::Info("MGSV: SR runs before bloom (scene {}x{}, texture format {})", desc.Width, desc.Height, int(desc.Format));
   }
#endif
   return true;
}

// On the immediate context, after the part of the command list before the split executed: the source into SR's input, SR, then SR's
// output into the target
void DrawSR(ID3D11DeviceContext* native_device_context, DeviceData& device_data, const SRJob& job)
{
   if (!SrActive())
      return; // Turned off since the split: FXAA's target keeps the image without AA for this frame

   auto& game_device_data = GetGameDeviceData(device_data);
   ComPtr<ID3D11Texture2D> input, output;
   ComPtr<ID3D11RenderTargetView> input_rtv;
   ComPtr<ID3D11ShaderResourceView> output_srv;
   ID3D11BlendState* const output_blend_state = job.before_bloom ? game_device_data.color_only_blend_state.Get() : nullptr; // Null is the default one
   {
      ComPtr<ID3D11Device> native_device;
      native_device_context->GetDevice(&native_device);
      const std::lock_guard lock(game_device_data.textures_mutex);
      if (EnsureTexture(native_device.Get(), game_device_data.sr_input, nullptr, job.width, job.height, DXGI_FORMAT_R8G8B8A8_UNORM, nullptr, std::addressof(game_device_data.sr_input_rtv)) &&
         EnsureTexture(native_device.Get(), game_device_data.sr_output, nullptr, job.width, job.height, DXGI_FORMAT_R8G8B8A8_UNORM, std::addressof(game_device_data.sr_output_srv)))
      {
         input = game_device_data.sr_input;
         input_rtv = game_device_data.sr_input_rtv;
         output = game_device_data.sr_output;
         output_srv = game_device_data.sr_output_srv;
      }
   }
   const char* missing = nullptr;
   if (!input || !output)
      missing = "no SR input or output texture";
   else if (job.before_bloom && !output_blend_state)
      missing = "no blend state";
   else if (!Draw::D3D11::Copy(native_device_context, job.source_srv.Get(), input_rtv.Get()))
      missing = "no copy shaders";
   if (missing)
   {
      CountSRResult(false, missing);
      return;
   }

   float jitter_scale_x = 1.f, jitter_scale_y = 1.f;
#if DEVELOPMENT
   jitter_scale_x = Settings::Get(kFlipJitterX) ? -1.f : 1.f;
   jitter_scale_y = Settings::Get(kFlipJitterY) ? -1.f : 1.f;
#endif

   Camera camera;
   camera.jitter_pixels = {job.jitter_x * jitter_scale_x, job.jitter_y * jitter_scale_y};
   camera.vert_fov = job.vertical_fov;
   camera.near_plane = job.near_plane;
   camera.far_plane = job.far_plane;
   const Math::uint2 size = {job.width, job.height};
   device_data.SetRenderResolution(size, &camera, false); // Before the tags: a new size drops them
   Db::TagResource(native_device_context, Db::Sr::COLOR, input.Get());
   Db::TagResource(native_device_context, Db::Sr::OUTPUT, output.Get());
   Db::TagResource(native_device_context, Db::Scene::MOTION_VECTORS, job.motion_vectors.Get());
   Db::TagResource(native_device_context, Db::Scene::DEPTH, job.depth.Get());
   const bool drawn = SR::Draw(native_device_context, {.output_size = size, .render_size = size, .reset = game_device_data.force_reset_sr});
   if (drawn)
   {
      Draw::D3D11::DrawFullscreen(native_device_context, {
                                                            .shaders = {.name = "MGSV SR Output", .vertex_shader = "Copy_VS"_h, .pixel_shader = "Copy_PS"_h},
                                                            .source = output_srv.Get(),
                                                            .target = job.target_rtv.Get(),
                                                            .blend = output_blend_state,
                                                            .state_mask = Draw::FULL_GRAPHICS, // The target can be bound as any of the game's inputs
                                                         });
      game_device_data.sr_drawn = true;
   }
   CountSRResult(drawn, "the SR pass didn't draw");
}

// The resource as a buffer, or null if it isn't one
ID3D11Buffer* AsBuffer(ID3D11Resource* resource)
{
   D3D11_RESOURCE_DIMENSION dimension = D3D11_RESOURCE_DIMENSION_UNKNOWN;
   resource->GetType(&dimension);
   return dimension == D3D11_RESOURCE_DIMENSION_BUFFER ? static_cast<ID3D11Buffer*>(resource) : nullptr;
}

// These two run for every map and unmap of the game's, so they rule out most calls before anything else
void PostMap(ID3D11DeviceContext*, ID3D11Resource* resource, UINT, D3D11_MAP type, UINT, D3D11_MAPPED_SUBRESOURCE& mapped)
{
   if (type != D3D11_MAP_WRITE_DISCARD) // How the game uploads its scene constants
      return;
   if (ID3D11Buffer* buffer = AsBuffer(resource))
      OnMapSceneCB(buffer, mapped.pData);
}

bool PreUnmap(ID3D11DeviceContext* context, ID3D11Resource* resource, UINT)
{
   if (t_pending_scene_cb_map.buffer == nullptr || resource != t_pending_scene_cb_map.buffer)
      return false;
   void* const data = std::exchange(t_pending_scene_cb_map, {}).data;
   ComPtr<ID3D11Device> native_device;
   context->GetDevice(&native_device);
   if (const DeviceData* device_data = Devices::Find(native_device.Get()))
      OnUnmapSceneCB(*device_data, static_cast<ID3D11Buffer*>(resource), data);
   return false;
}

// A deferred context recorded a command list: its SR job moves with it
void PostFinishCommandList(ID3D11DeviceContext* deferred_context, BOOL, ID3D11CommandList* finished_command_list)
{
   const std::lock_guard lock(g_sr_jobs_mutex);
   const auto it = g_sr_jobs_by_context.find(deferred_context);
   if (it != g_sr_jobs_by_context.end())
   {
      g_sr_jobs_by_command_list[finished_command_list] = std::move(it->second);
      g_sr_jobs_by_context.erase(it);
   }
}

// Before the immediate context replays a command list
bool PreExecuteCommandList(ID3D11DeviceContext* native_device_context, ID3D11CommandList* command_list, BOOL)
{
   if (native_device_context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE)
      return false;
   ComPtr<ID3D11Device> native_device;
   native_device_context->GetDevice(&native_device);
   DeviceData* device_data = Devices::Find(native_device.Get());
   if (!device_data)
      return false;
   SRJob job;
   {
      const std::lock_guard lock(g_sr_jobs_mutex);
      const auto it = g_sr_jobs_by_command_list.find(command_list);
      if (it == g_sr_jobs_by_command_list.end())
         return false;
      job = std::move(it->second);
      g_sr_jobs_by_command_list.erase(it);
   }
   // Restoring the state keeps the game's own immediate context state as it was around its call
   native_device_context->ExecuteCommandList(job.partial_command_list.Get(), TRUE);
   DrawSR(native_device_context, *device_data, job);
   return false;
}

void OnCreateDevice(DeviceData& device_data)
{
   ID3D11Device* const native_device = std::get<ID3D11Device*>(device_data.device);
#if DEVELOPMENT || TEST
   LogWrapperCheck(native_device);
#endif
   InstallVelocityGateHook();
   D3D11_BLEND_DESC blend_desc = {};
   D3D11_RENDER_TARGET_BLEND_DESC& target_blend = blend_desc.RenderTarget[0];
   target_blend.SrcBlend = target_blend.SrcBlendAlpha = D3D11_BLEND_ONE;
   target_blend.DestBlend = target_blend.DestBlendAlpha = D3D11_BLEND_ZERO;
   target_blend.BlendOp = target_blend.BlendOpAlpha = D3D11_BLEND_OP_ADD;
   target_blend.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE;
   native_device->CreateBlendState(&blend_desc, &GetGameDeviceData(device_data).color_only_blend_state);
}

void OnDestroyDeviceData(DeviceData&)
{
   const std::lock_guard lock(g_sr_jobs_mutex);
   g_sr_jobs_by_context.clear();
   g_sr_jobs_by_command_list.clear();
}

Game::DrawResult OnDrawOrDispatch(const Game::D3D11::Call& call)
{
   if (!call.device_data || !call.device_data->game)
      return Game::DrawResult::None;
   UnjitterOutlines(call.context, call.hashes);
   if (call.hashes[size_t(ShaderStage::Pixel)] == kFXAAHash)
   {
      g_presents_since_sr_point.store(0, std::memory_order_relaxed);
#if DEVELOPMENT || TEST
      g_fxaa_draws++;
      LogNewFXAATarget(call.context);
#endif
#if DEVELOPMENT
      // The FXAA target already holds the tonemapped image (FXAA reads a copy of it), so skipping it leaves that unchanged
      if (Settings::Get(kSkipFXAA))
         return Game::DrawResult::Skip;
#endif
      // SR replaces FXAA when this thread decoded this frame's motion vectors (no velocity pass, no SR: FXAA stays)
      const bool decoded = t_decoded_motion_vectors;
      t_decoded_motion_vectors = false;
      const BloomSplit bloom_split = t_bloom_split;
      t_bloom_split = BloomSplit::None;
      if (decoded && bloom_split == BloomSplit::Done)
         return Game::DrawResult::Skip; // SR ran before bloom
      if (SrUsable())
      {
         if (decoded && SplitForSR(call.context, *call.device_data))
         {
            if (bloom_split == BloomSplit::None)
               LogSRFallback(SRFallback::NoBloomReduction, "no bloom reduction on this frame's thread");
            return Game::DrawResult::Skip;
         }
         g_fxaa_over_jitter = true; // The scene uploads were jittered for SR
      }
   }
   else if (call.hashes[size_t(ShaderStage::Pixel)] == kBloomReductionHash)
   {
      g_presents_since_sr_point.store(0, std::memory_order_relaxed);
      // The SR point (see "kBloomReductionHash"). The reduction draws twice a frame: the first one splits.
      if (t_decoded_motion_vectors && t_bloom_split == BloomSplit::None && SrUsable())
      {
         t_bloom_split = SplitBeforeBloom(call.device, call.context, *call.device_data) ? BloomSplit::Done : BloomSplit::Failed;
         if (t_bloom_split == BloomSplit::Failed)
            LogSRFallback(SRFallback::BloomSplitImpossible, "couldn't split at the bloom reduction");
      }
   }
   else if (call.hashes[size_t(ShaderStage::Pixel)] == kVelocityHash)
   {
#if DEVELOPMENT || TEST
      g_velocity_draws++;
#endif
      g_presents_since_velocity = 0;
      bool decode = SrUsable();
#if DEVELOPMENT
      decode |= Settings::Get(kDecodeMotionVectors);
#endif
      t_bloom_split = BloomSplit::None; // A new frame on this thread
      if (decode && t_velocity_camera.valid)
      {
         t_decoded_motion_vectors = DecodeMotionVectors(call.device, call.context, *call.device_data);
      }
   }
#if DEVELOPMENT || TEST
   else if (call.hashes[size_t(ShaderStage::Pixel)] == kMotionBlurHash)
   {
      g_motion_blur_draws++;
   }
#endif
   return Game::DrawResult::None;
}

// Only our motion vector decode uses the game data: the camera of the frame being recorded on this thread
void UpdateLumaInstanceDataCB(CB::LumaInstanceData& data, const Game::GameDeviceData*, const Resolutions&)
{
   if (t_velocity_camera.valid)
   {
      data.GameData = t_velocity_camera.data;
   }
}

void OnPresent(DeviceData& device_data, IDXGISwapChain*)
{
   // A frame without SR (no velocity pass, SR just turned on...) resets SR's history on the next SR frame
   auto& game_device_data = GetGameDeviceData(device_data);
   // Picking another SR type tries SR again right away (e.g. FSR 3 after FSR 4 failed)
   const SR::Type sr_type = SR::GetRuntimeInfo().active_provider;
   if (sr_type != game_device_data.sr_type_at_present)
   {
      game_device_data.sr_type_at_present = sr_type;
      g_sr_failures_in_a_row = 0;
      g_sr_paused = false;
   }
   const bool sr_drawn = game_device_data.sr_drawn.exchange(false);
   game_device_data.force_reset_sr = !sr_drawn;
   // A frame shown with FXAA over the jitter shakes (e.g. FXAA's target isn't at the render size)
   if (g_fxaa_over_jitter.exchange(false) && !sr_drawn)
      CountSRResult(false, "SR couldn't replace FXAA");
   // A pause ends after a few seconds, and SR tries again
   static uint32_t paused_presents = 0;
   if (!g_sr_paused)
   {
      paused_presents = 0;
   }
   else if (++paused_presents >= kPresentsPerSRPause)
   {
      g_sr_failures_in_a_row = 0;
      g_sr_paused = false;
   }
   if (g_presents_since_velocity < UINT32_MAX / 2)
      g_presents_since_velocity++;
   if (g_presents_since_sr_point < UINT32_MAX / 2)
      g_presents_since_sr_point++;
   const bool sr_point = g_presents_since_sr_point < 2;
   const bool sr_selected = SrActive() && !g_sr_paused;
   g_sr_selected.store(sr_selected, std::memory_order_relaxed);
   g_sr_usable.store(sr_selected && g_presents_since_velocity < 2 && sr_point, std::memory_order_relaxed);
   // Players on FXAA, or without an SR point (Post-Processing Off), keep the game's own behaviour and cost
   g_request_velocity = sr_selected && sr_point;
   const uint32_t presents = ++g_presents;
   // Split command lists the game never finished or executed (they hold references to the game's resources). The game dropped the
   // rest of such a list too, so nothing is lost; only a game that keeps doing it pauses SR.
   {
      size_t dropped = 0;
      {
         const std::lock_guard lock(g_sr_jobs_mutex);
         dropped += std::erase_if(g_sr_jobs_by_context, [presents](const auto& job) { return presents - job.second.present_index > 8; });
         dropped += std::erase_if(g_sr_jobs_by_command_list, [presents](const auto& job) { return presents - job.second.present_index > 8; });
      }
      static uint32_t dropped_presents = 0;
      static uint32_t dropped_presents_in_a_row = 0;
      if (dropped != 0)
      {
         if (IsLoggedCount(++dropped_presents))
         {
            Log::Warning("MGSV: dropped {} split command list{} the game never executed ({} time{})", dropped, dropped == 1 ? "" : "s", dropped_presents, dropped_presents == 1 ? "" : "s");
         }
         if (++dropped_presents_in_a_row >= 3)
            PauseSR("split command lists were never executed, 3 presents in a row");
      }
      else
      {
         dropped_presents_in_a_row = 0;
      }
   }
#if DEVELOPMENT || TEST
   const uint32_t fxaa_draws = g_fxaa_draws.exchange(0);
   const uint32_t velocity_draws = g_velocity_draws.exchange(0);
   const uint32_t motion_blur_draws = g_motion_blur_draws.exchange(0);
   if ((fxaa_draws != g_fxaa_draws_last_frame || velocity_draws != g_velocity_draws_last_frame || motion_blur_draws != g_motion_blur_draws_last_frame) && g_logged_count_changes < kMaxLoggedCountChanges)
   {
      g_logged_count_changes++;
      Log::Info("MGSV: per frame draws changed: FXAA {} -> {}, velocity {} -> {}, motion blur {} -> {}", g_fxaa_draws_last_frame, fxaa_draws, g_velocity_draws_last_frame, velocity_draws, g_motion_blur_draws_last_frame, motion_blur_draws);
   }
   g_fxaa_draws_last_frame = fxaa_draws;
   g_velocity_draws_last_frame = velocity_draws;
   g_motion_blur_draws_last_frame = motion_blur_draws;
#endif
}

#if DEVELOPMENT || TEST
void PrintImGuiInfo(DeviceData&)
{
   UI::Widgets::Text(std::format("FXAA draws (last frame): {}", g_fxaa_draws_last_frame));
   UI::Widgets::Text(std::format("Velocity draws (last frame): {}", g_velocity_draws_last_frame));
   UI::Widgets::Text(std::format("Motion blur draws (last frame): {}", g_motion_blur_draws_last_frame));
   if (g_presents_since_sr_point >= 2)
      UI::Widgets::Text("No SR point: SR needs Post-Processing Low or higher");
   else if (g_presents_since_velocity >= 2)
      UI::Widgets::Text("No velocity pass: SR is off");
}
#endif

#if DEVELOPMENT
constinit const std::array kDevSettings = {
   Settings::Setting{.key = kSkipFXAA.key, .label = "Skip FXAA", .category = "Development", .visibility = Settings::Visibility::Development, .default_value = false},
   Settings::Setting{.key = kJitterEnable.key, .label = "Jitter without SR (Halton 2,3, 8 phases)", .category = "Development", .visibility = Settings::Visibility::Development, .default_value = false},
   Settings::Setting{.key = kDecodeMotionVectors.key, .label = "Decode motion vectors without SR", .category = "Development", .visibility = Settings::Visibility::Development, .default_value = true},
   Settings::Setting{.key = kFlipJitterX.key, .label = "SR: flip jitter X", .category = "Development", .visibility = Settings::Visibility::Development, .default_value = false},
   Settings::Setting{.key = kFlipJitterY.key, .label = "SR: flip jitter Y", .category = "Development", .visibility = Settings::Visibility::Development, .default_value = false},
};
#endif

constexpr std::string_view kDescription =
   "Luma for \"Metal Gear Solid V: The Phantom Pain\" is developed by PetarBadzhakov and is open source and free.\n"
   "It replaces the game's FXAA with FSR 4, FSR 3 or DLSS at native resolution.\n"
   "Thanks to the Luma team and contributors.";
constexpr std::array<std::string_view, 10> kCredits = {
   "Main:",
   "PetarBadzhakov",
   "Acknowledgments:",
   "ghostinthecamera (found the game's wrapper check)",
   "PhantomFX (the motion blur plugin gates the velocity passes)",
   "Third Party:",
   "ImGui",
   "SafetyHook",
   "AMD FidelityFX Super Resolution",
   "NVIDIA DLSS",
};

// The draws that reach "OnDrawOrDispatch()"
constexpr std::array kHookedShaderHashes = {
   kFXAAHash,
   kVelocityHash,
   kBloomReductionHash,
   kOutlineVSHash,
#if DEVELOPMENT || TEST
   kMotionBlurHash,
#endif
};

// Metal Gear Online ("mgsvmgo.exe") shares the game folder, and thus Luma's dxgi.dll, with The Phantom Pain
bool IsMetalGearOnline()
{
   char path[MAX_PATH] = {};
   GetModuleFileNameA(nullptr, path, MAX_PATH);
   const char* file_name = strrchr(path, '\\');
   return _stricmp(file_name ? file_name + 1 : path, "mgsvmgo.exe") == 0;
}
} // namespace

void Luma::Game::Init()
{
   SetInfo({
      .name = "Metal Gear Solid V: The Phantom Pain",
      .version = "2.0.0",
      .description = kDescription,
      .credits = kCredits,
      .state = DevelopmentState::Playable,
   });

   // MGO imports dxgi.dll, so failing its load would stop MGO from starting: stay loaded without hooking its device, the exports
   // still forward to the system dxgi.dll
   if (IsMetalGearOnline())
   {
      SetOptions({.supported_apis = {}});
      return;
   }

#if DEVELOPMENT
   Settings::Register(kDevSettings);
#endif

   SetOptions({
      // We replace no shaders. Luma's per pass data cbuffer carries the camera to our own passes (b12, free in the game).
      .cbuffers = {.settings_slot = 13, .data_slot = 12, .update_luma_instance_data = &UpdateLumaInstanceDataCB},
      // AA only (like Mass Effect Andromeda): leave HDR / swapchain / texture formats alone, and keep the game's fullscreen behaviour as is
      .swapchain = {.mode = Display::Swapchain::Mode::Native, .borderless = false},
      .sr = {
         .enable = true,
         .hdr = false, // Gamma space LDR (the scene composite tonemaps it)
         .inverted_depth = true, // Reverse Z, infinite far
         .mvs_jittered = false, // Our motion vectors subtract the jitter
         .mvs_x_scale = 1.f, // They're in pixels, current to previous
         .mvs_y_scale = 1.f,
      },
      .device_data = GameDeviceDataType::Of<GameDeviceData>(),
      // No message boxes: they halt the game while it loads the mod, and asserts go to the overlay
      .notifications = {.silent_asserts = true},
      .supported_apis = {Api::D3D11},
   });
   SetEvents(Events{
      .on_init_device = &OnCreateDevice,
      .on_destroy_device = &OnDestroyDeviceData,
      .on_present = &OnPresent,
#if DEVELOPMENT || TEST
      .on_draw_info = &PrintImGuiInfo,
#endif
   });
   SetEvents(D3D11::Events{
      .on_map = &PostMap,
      .on_unmap = &PreUnmap,
      .on_shader_draw = {{kHookedShaderHashes, &OnDrawOrDispatch}},
      .on_finish_command_list = &PostFinishCommandList,
      .on_execute_command_list = &PreExecuteCommandList,
   });
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID reserved)
{
   return Luma::DllMain(module, reason, reserved);
}
