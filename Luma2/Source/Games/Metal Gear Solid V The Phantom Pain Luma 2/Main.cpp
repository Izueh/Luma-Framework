// Metal Gear Solid V: The Phantom Pain (Fox Engine, D3D11): native resolution SR in place of the game's FXAA
// - Jitter: the game has no TAA, so the jitter goes into its camera constants as it uploads them ("OnUnmapSceneCB()").
// - Motion vectors: a compute pass next to the game's velocity pass rebuilds them in full precision ("DecodeMotionVectors()"). The game only
//   draws that pass with Motion Blur on and Post-Processing High or higher, so the mod asks for it while SR runs ("HookedPreExec()").
// - SR: the post processing command list is split before bloom, and SR runs between its two halves on the immediate context ("DrawSR()").
//   A frame that can't split there splits at FXAA, and a frame without SR keeps FXAA.
// The game records its frames on several threads, through deferred contexts. What the mod relies on there (measured):
// - A frame's velocity pass, post processing list and FXAA are recorded on the same thread, so thread_local variables carry its state.
// - A frame's command lists execute before the next frame's, so one set of motion vector and depth textures is enough.

#include "Luma.hpp"
#include "Effects/SuperResolution/SuperResolutionModule.hpp"
#include "System/MemoryScan.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <iterator>
#include <mutex>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include <safetyhook.hpp>
#include <wrl/client.h>

using namespace Luma;
using Microsoft::WRL::ComPtr;
namespace Db = Resources::Database;
namespace SR = Effects::SR;

namespace {
// Full screen velocity: camera motion from depth, and the objects' velocity
constexpr std::array<uint32_t, 1> SHADER_HASHES_VELOCITY = {0xA13321B6};
// The first bloom reduction (it draws twice), early in the post processing list. SR goes before it, so bloom, lens flare, depth of field,
// motion blur and the tonemap run on SR's output, the order the FidelityFX and DLSS guides give.
constexpr std::array<uint32_t, 1> SHADER_HASHES_BLOOM_REDUCTION = {0x72C1D157};
// FXAA 3.11 Quality, after the tonemap and before the UI
constexpr std::array<uint32_t, 1> SHADER_HASHES_FXAA = {0x900968FF};
// The vertex shader of the marked enemy and night vision outlines ("tpp3dfw_TargetMaker", sic)
constexpr std::array<uint32_t, 1> SHADER_HASHES_OUTLINES = {0x3D3E9DE2};

// SR's motion vectors (R16G16_FLOAT) and depth (R32_FLOAT), at render size, written by "MGSV_DecodeMotionVectors"
constexpr uint64_t MOTION_VECTORS_TEXTURE = "mgsv_motion_vectors"_h;
constexpr uint64_t DEPTH_TEXTURE = "mgsv_depth"_h;

#if DEVELOPMENT
constexpr Settings::Id<bool> SKIP_FXAA = {"SkipFXAA"};
constexpr Settings::Id<bool> JITTER_WITHOUT_SR = {"JitterWithoutSR"}; // To see it with FXAA
constexpr Settings::Id<bool> DECODE_WITHOUT_SR = {"DecodeMotionVectorsWithoutSR"}; // For the MCP readbacks
constexpr Settings::Id<bool> FLIP_JITTER_X = {"FlipJitterX"};
constexpr Settings::Id<bool> FLIP_JITTER_Y = {"FlipJitterY"};
#endif

// The game's maps are reported while Luma is off too
bool SrActive()
{
   return Settings::IsEnabled() && SR::IsActive();
}

// Worked out at every present, so the map and draw callbacks only read flags
std::atomic<bool> g_follow_camera = false; // SR is picked and not paused: read the camera, so SR's first frame already has its own
std::atomic<bool> g_request_velocity = false; // SR also has a point to run at
std::atomic<bool> g_run_sr = false; // SR also has its motion vectors: jitter the scene and replace FXAA
// Drawn since the last present
std::atomic<bool> g_velocity_drawn = false;
std::atomic<bool> g_sr_point_drawn = false; // The bloom reduction or FXAA. At Post-Processing Off there's neither.
std::atomic<uint32_t> g_presents = 0;

#if DEVELOPMENT || TEST
// Right after creating its device, the game checks that entries 3 to 99 of its context's vtable point into d3d11.dll (it's how it detects
// wrappers such as ReShade's) and quits without a message if one doesn't. Luma hooks the methods in place, so the check passes. This repeats
// it for the log.
void LogWrapperCheck(ID3D11Device* device)
{
   ComPtr<ID3D11DeviceContext> context;
   device->GetImmediateContext(&context);
   void* const* const vtable = *reinterpret_cast<void* const* const*>(context.Get());
   const HMODULE d3d11 = GetModuleHandleW(L"d3d11.dll");
   for (int entry = 3; entry < 100; entry++)
   {
      HMODULE module = nullptr;
      GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCWSTR>(vtable[entry]), &module);
      if (module != d3d11)
      {
         Log::Error("MGSV: the game's wrapper check will fail and the game will quit: entry {} of its device context's vtable points outside d3d11.dll", entry);
         return;
      }
   }
   Log::Info("MGSV: the game's wrapper check will pass (entries 3 to 99 of its device context's vtable point into d3d11.dll)");
}
#endif

// The game only draws its velocity passes when "GrPluginMotionBlur::PreExec()" asks for them: with Motion Blur on and Post-Processing High
// or higher. The blur itself ("Exec()") checks the same settings on its own, so asking for the passes doesn't turn the blur on.
constexpr uint8_t PRE_EXEC_START[] = {0x80, 0x79, 0x68, 0x00, 0x49, 0x8B, 0x80, 0x70, 0x05, 0x00, 0x00}; // cmp byte ptr [rcx + 0x68], 0; mov rax, [r8 + 0x570]
constexpr size_t PRE_EXEC_REQUEST_OFFSET = 87;
constexpr uint8_t PRE_EXEC_REQUEST[] = {0x48, 0x8B, 0x82, 0xD0, 0x00, 0x00, 0x00, 0x48, 0x83, 0x08, 0x01}; // mov rax, [rdx + 0xD0]; or qword ptr [rax], 1
constexpr size_t PASS_FLAGS_OFFSET = 0xD0;
constexpr uint64_t VELOCITY_PASSES_FLAG = 1;

safetyhook::InlineHook g_pre_exec_hook;

void HookedPreExec(void* plugin, uint8_t* context, void* view)
{
   g_pre_exec_hook.call<void>(plugin, context, view);
   if (!g_request_velocity)
      return;
   if (uint64_t* const pass_flags = *reinterpret_cast<uint64_t**>(context + PASS_FLAGS_OFFSET))
      *pass_flags |= VELOCITY_PASSES_FLAG; // PreExec's own write, on the same recording thread
}

// At device creation, before the game records its first frame. Never unhooked: its recording threads call PreExec until the process exits.
void InstallPreExecHook()
{
   if (g_pre_exec_hook)
      return;
   std::vector<System::Memory::BytePattern> pattern(std::begin(PRE_EXEC_START), std::end(PRE_EXEC_START));
   pattern.resize(PRE_EXEC_REQUEST_OFFSET, System::Memory::ANY);
   pattern.insert(pattern.end(), std::begin(PRE_EXEC_REQUEST), std::end(PRE_EXEC_REQUEST));
   const std::vector<std::byte*> matches = System::Memory::ScanModuleForPattern(pattern);
   if (matches.size() == 1)
   {
      if (auto hook = safetyhook::InlineHook::create(matches.front(), &HookedPreExec))
         g_pre_exec_hook = std::move(*hook);
   }
   if (g_pre_exec_hook)
      Log::Info("MGSV: SR asks for the game's velocity passes itself (motion blur plugin at exe + 0x{:X})", matches.front() - reinterpret_cast<std::byte*>(GetModuleHandleW(nullptr)));
   else
      Log::Warning("MGSV: couldn't hook the motion blur plugin (another game build, or another mod's hook?), so SR needs Motion Blur on and Post-Processing High or higher");
}

// Fox Engine's scene constants ("cVSScene" and "cPSScene", the same 30 float4 rows for both stages) carry the camera, and shaders dot
// the rows with the position (clip.x = dot(row 0, position)).
// The engine supports off center cameras: geometry uses the off center terms of the projections, and position reconstruction
// (lighting, shadows, velocity) subtracts "m_cameraCenterOffset" (NDC) from the screen position. So the jitter shifts both together.
constexpr UINT SCENE_CB_SIZE = 480;
constexpr int ROW_PROJECTION_VIEW = 0; // "m_projectionView"
constexpr int ROW_PROJECTION = 4; // "m_projection"
constexpr int ROW_VIEW_OR_PREV_PROJECTION_VIEW = 8; // "m_view", but the velocity pass gets the previous view projection here
constexpr int ROW_INV_VIEW = 16; // "m_shadowProjection2", but the velocity pass gets its view to world here
constexpr int ROW_EYE_POS = 20; // "m_eyepos"
constexpr int ROW_PROJECTION_PARAM = 21; // "m_projectionParam" (view position reconstruction terms)
constexpr int ROW_VIEWPORT_SIZE = 22; // "m_viewportSize" (width, height, near, far), the render size for every view
constexpr int ROW_CAMERA_CENTER_OFFSET = 28; // "m_cameraCenterOffset"
using SceneRows = float[SCENE_CB_SIZE / 16][4];

// The camera of the frame this thread records, from its velocity pass upload
struct VelocityCamera
{
   CB::LumaGameData data = {}; // For the motion vector decode
   Camera camera; // For SR, with the frame's jitter
   bool valid = false;
};

thread_local VelocityCamera t_velocity_camera;
// Whether this thread decoded the motion vectors of the frame it records, and split that frame before bloom
thread_local bool t_decoded_motion_vectors = false;
thread_local bool t_split_before_bloom = false;

// Of the velocity pass's camera, whatever the resolution or pillarboxing. The viewport's aspect ratio stands in until that's seen.
std::atomic<float> g_main_aspect_ratio = 0.f;

// The jitter phase of each frame. Passes of a frame with different offsets break depth pre-passes (the terrain goes black), and no event
// marks a new frame: frames are recorded in parallel, in no fixed order, and overlap. But all the main view uploads of a frame carry the
// same camera, so that's the key: the depth row of the view projection (the camera's forward axis and distance term, independent of the
// projection) and the eye position.
// A perfectly still camera uploads the same key every frame. Its next frame starts at the first upload after a present that follows a pause
// of at least 1 ms in the uploads (the gap between two frames' recording): that starts a new generation, and a key of an older generation
// takes the next phase.
struct FrameKey
{
   float rows[2][4] = {};

   bool operator==(const FrameKey& other) const
   {
      return std::memcmp(rows, other.rows, sizeof(rows)) == 0;
   }
};

struct FramePhase
{
   FrameKey key;
   uint32_t phase = 0;
   uint32_t generation = 0;
   bool counted = false; // Its velocity pass upload was seen
};

std::mutex g_frame_phases_mutex;
std::array<FramePhase, 8> g_frame_phases; // A ring of the latest keys (recording spans two frames)
uint32_t g_frame_phase_count = 0;
// Main camera frames so far, counted at their velocity pass upload (one per frame): picks the phase of a new key. Other uploads with a
// camera of their own (the previous frame's, uploaded again early in many frames) can't consume phases.
uint32_t g_main_frames = 0;
uint32_t g_generation = 0;
uint32_t g_last_upload_present = UINT32_MAX; // "g_presents" at the last main view upload
std::chrono::steady_clock::time_point g_last_upload_time;

uint32_t GetJitterPhase(const SceneRows& rows, bool velocity_upload)
{
   FrameKey key;
   std::memcpy(key.rows[0], rows[ROW_PROJECTION_VIEW + 3], sizeof(key.rows[0]));
   std::memcpy(key.rows[1], rows[ROW_EYE_POS], sizeof(key.rows[1]));

   const std::lock_guard lock(g_frame_phases_mutex);
   const auto now = std::chrono::steady_clock::now();
   const uint32_t present = g_presents;
   if (present != g_last_upload_present && now - g_last_upload_time >= std::chrono::milliseconds(1))
      g_generation++;
   g_last_upload_present = present;
   g_last_upload_time = now;

   const auto found = std::ranges::find(g_frame_phases, key, &FramePhase::key);
   const bool is_known = found != g_frame_phases.end();
   FramePhase& frame = is_known ? *found : g_frame_phases[g_frame_phase_count++ % g_frame_phases.size()];
   if (!is_known || frame.generation != g_generation)
      frame = {.key = key, .phase = g_main_frames % SR::GetDefaultJitterPhases(), .generation = g_generation};
   if (velocity_upload && !std::exchange(frame.counted, true))
      g_main_frames++;
   return frame.phase;
}

// The scene cbuffer this thread mapped (each deferred context is recorded by one thread at a time)
struct PendingSceneCBMap
{
   const ID3D11Buffer* buffer = nullptr; // Not owned, only compared
   void* data = nullptr;
};

thread_local PendingSceneCBMap t_pending_scene_cb_map;

// This thread's last jittered upload, while the buffer still holds it, with the game's own rows (see "OnDrawOutlines()")
struct JitteredUpload
{
   const ID3D11Buffer* buffer = nullptr; // Not owned, only compared
   SceneRows game_rows;
};

thread_local JitteredUpload t_last_jittered_upload;

// Only the velocity pass gets the previous view projection, whose depth row is the previous camera's unit forward axis (plus its distance
// term). A view matrix has zeros there.
bool IsVelocityUpload(const SceneRows& rows)
{
   const float (&previous)[4] = rows[ROW_VIEW_OR_PREV_PROJECTION_VIEW + 3];
   const float (&current)[4] = rows[ROW_PROJECTION_VIEW + 3];
   const float length_sq = previous[0] * previous[0] + previous[1] * previous[1] + previous[2] * previous[2];
   const float alignment = previous[0] * current[0] + previous[1] * current[1] + previous[2] * current[2];
   return std::abs(length_sq - 1.f) < 0.01f && alignment > 0.5f;
}

// A perspective projection (w = view z, which leaves out orthographic shadow views) with the main camera's aspect ratio (spot light shadow
// views are square). Every view reports the same viewport, so that can't tell them apart.
bool IsMainView(const SceneRows& rows, bool velocity_upload)
{
   const float (&w_row)[4] = rows[ROW_PROJECTION + 3];
   if (w_row[0] != 0.f || w_row[1] != 0.f || w_row[2] != 1.f || w_row[3] != 0.f)
      return false;
   const float aspect_ratio = std::abs(rows[ROW_PROJECTION + 1][1] / rows[ROW_PROJECTION][0]);
   if (velocity_upload)
      g_main_aspect_ratio = aspect_ratio;
   float main_aspect_ratio = g_main_aspect_ratio;
   if (main_aspect_ratio == 0.f)
      main_aspect_ratio = rows[ROW_VIEWPORT_SIZE][0] / rows[ROW_VIEWPORT_SIZE][1];
   return std::abs(aspect_ratio - main_aspect_ratio) < main_aspect_ratio * 0.005f;
}

// Shifts the view by "offset" (NDC), like an off center projection: clip.xy += offset * clip.w
void JitterView(SceneRows& rows, bool velocity_upload, float offset_x, float offset_y)
{
   const auto shift = [&](int first_row) {
      for (int i = 0; i < 4; i++)
      {
         rows[first_row][i] += offset_x * rows[first_row + 3][i];
         rows[first_row + 1][i] += offset_y * rows[first_row + 3][i];
      }
   };
   shift(ROW_PROJECTION);
   shift(ROW_PROJECTION_VIEW);
   // The velocity pass computes velocity from the rasterized (jittered) pixel position and the previous view projection:
   // shifting that one by the same offset keeps velocity, and thus motion blur, free of jitter
   if (velocity_upload)
      shift(ROW_VIEW_OR_PREV_PROJECTION_VIEW);
   rows[ROW_CAMERA_CENTER_OFFSET][0] += offset_x;
   rows[ROW_CAMERA_CENTER_OFFSET][1] += offset_y;
}

// The unmap of a scene cbuffer this thread mapped, before the real one, so the mapped memory still takes our changes
void OnUnmapSceneCB(const ID3D11Buffer* buffer, void* data)
{
   if (t_last_jittered_upload.buffer == buffer)
      t_last_jittered_upload.buffer = nullptr;

   // Work on a copy, the mapped memory is write combined (slow to read)
   SceneRows rows;
   std::memcpy(rows, data, sizeof(rows));
   const bool velocity_upload = IsVelocityUpload(rows);
   if (!IsMainView(rows, velocity_upload))
      return;

   const float* const viewport_size = rows[ROW_VIEWPORT_SIZE];
   if (velocity_upload)
   {
      // Previous view projection x view to world, in double: both carry the eye position (hundreds of meters to kilometers from the
      // map origin), which cancels out here instead of in the decode's float math
      float view_to_prev_clip[4][4];
      for (int i = 0; i < 4; i++)
      {
         for (int j = 0; j < 4; j++)
         {
            double sum = 0.0;
            for (int k = 0; k < 4; k++)
               sum += double(rows[ROW_VIEW_OR_PREV_PROJECTION_VIEW + i][k]) * double(rows[ROW_INV_VIEW + k][j]);
            view_to_prev_clip[i][j] = float(sum);
         }
      }
      CB::LumaGameData& decode_data = t_velocity_camera.data;
      std::memcpy(decode_data.ViewToPrevClip, view_to_prev_clip, sizeof(decode_data.ViewToPrevClip));
      std::memcpy(&decode_data.ProjectionParam, rows[ROW_PROJECTION_PARAM], sizeof(decode_data.ProjectionParam));
      decode_data.CameraCenterOffset = {rows[ROW_CAMERA_CENTER_OFFSET][0], rows[ROW_CAMERA_CENTER_OFFSET][1]};
      decode_data.RenderSize = {viewport_size[0], viewport_size[1]};
      t_velocity_camera.camera = {
         .vert_fov = 2.f * std::atan(1.f / std::abs(rows[ROW_PROJECTION + 1][1])),
         .near_plane = viewport_size[2],
         .far_plane = viewport_size[3],
      };
      t_velocity_camera.valid = true;
   }

   bool jitter_scene = g_run_sr;
#if DEVELOPMENT
   jitter_scene |= Settings::Get(JITTER_WITHOUT_SR);
#endif
   if (!jitter_scene)
      return;

   // Halton(2, 3) in pixels, as an NDC offset (NDC y goes up, pixels go down)
   const uint32_t phase = GetJitterPhase(rows, velocity_upload);
   const Math::float2 jitter = {SR::HaltonSequence(phase, 2), SR::HaltonSequence(phase, 3)};
   const float offset_x = 2.f * jitter.x / viewport_size[0];
   const float offset_y = -2.f * jitter.y / viewport_size[1];
   std::memcpy(t_last_jittered_upload.game_rows, rows, sizeof(rows));
   t_last_jittered_upload.buffer = buffer;
   JitterView(rows, velocity_upload, offset_x, offset_y);
   std::memcpy(data, rows, sizeof(rows));
   if (velocity_upload)
   {
      t_velocity_camera.data.CameraCenterOffset.x += offset_x;
      t_velocity_camera.data.CameraCenterOffset.y += offset_y;
      t_velocity_camera.camera.jitter_pixels = jitter;
   }
}

// A split command list waiting for SR, until the game executes the rest of it
struct SRJob
{
   ComPtr<ID3D11CommandList> first_half;
   ComPtr<ID3D11ShaderResourceView> source; // The scene before bloom, or FXAA's input (a copy of the tonemapped image)
   ComPtr<ID3D11RenderTargetView> target; // The same scene, or FXAA's output (where the UI draws next)
   ComPtr<ID3D11Texture2D> motion_vectors; // The textures this frame's decode wrote (they're made again on resolution changes)
   ComPtr<ID3D11Texture2D> depth;
   Math::uint2 size;
   Camera camera;
   uint32_t present = 0; // "g_presents" at the split
};

std::mutex g_sr_jobs_mutex;
std::unordered_map<ID3D11DeviceContext*, SRJob> g_sr_jobs_by_context; // Split, until the game finishes the rest of the list
std::unordered_map<ID3D11CommandList*, SRJob> g_sr_jobs_by_command_list; // Until that command list executes

// If SR keeps failing, it and its jitter pause (FXAA meanwhile), then it tries again
constexpr uint32_t FAILURES_TO_PAUSE_SR = 10;
constexpr uint32_t PRESENTS_PER_SR_PAUSE = 300; // About 5 seconds at 60 fps, doubled by each pause until SR draws again
constexpr uint32_t MAX_SR_PAUSE_DOUBLINGS = 6; // About 5 minutes
} // namespace

struct Luma::Game::GameDeviceData
{
   // Held while asking Core for the motion vectors and depth: another thread's decode replaces them at a new render size, and the two have to
   // match
   std::mutex textures_mutex;

   // SR leaves its target's alpha as it is: before bloom, it holds data that depth of field and motion blur read
   ComPtr<ID3D11BlendState> color_only_blend_state;

   // Why a jittered frame went without SR (a literal), from any thread
   std::atomic<const char*> sr_failure = nullptr;
   // The rest is only used along with the immediate context: at SR's draw and at present
   bool sr_drawn = false; // Since the last present
   bool reset_sr_history = false;
   SR::Type sr_type = SR::Type::None;
   uint32_t sr_failures_in_a_row = 0;
   uint32_t sr_pauses_in_a_row = 0;
   uint32_t sr_pause_presents_left = 0;
};

namespace {
// Recorded in the game's own deferred command list, right before its velocity pass draws: its depth and object velocity are bound there
bool DecodeMotionVectors(const Game::D3D11::Call& call)
{
   constexpr uint64_t SHADER = "MGSV_DecodeMotionVectors"_h;
   ComPtr<ID3D11ShaderResourceView> srvs[2]; // t2 depth, t3 object velocity
   call.context->PSGetShaderResources(2, 2, srvs[0].GetAddressOf());
   if (!srvs[0] || !srvs[1] || !Db::HasShader(call.device, SHADER))
      return false;

   const UINT width = UINT(t_velocity_camera.data.RenderSize.x);
   const UINT height = UINT(t_velocity_camera.data.RenderSize.y);
   Game::GameDeviceData& game = *call.device_data->game;
   ComPtr<ID3D11UnorderedAccessView> uavs[2];
   {
      const std::lock_guard lock(game.textures_mutex);
      constexpr UINT BIND_FLAGS = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
      const auto motion_vectors = Db::GetTexture(call.device, MOTION_VECTORS_TEXTURE, width, height, DXGI_FORMAT_R16G16_FLOAT, BIND_FLAGS);
      const auto depth = Db::GetTexture(call.device, DEPTH_TEXTURE, width, height, DXGI_FORMAT_R32_FLOAT, BIND_FLAGS);
      if (!motion_vectors || !motion_vectors->uav || !depth || !depth->uav)
         return false;
      uavs[0] = motion_vectors->uav;
      uavs[1] = depth->uav;
   }

   Draw::D3D11::StateStack compute_state{.mask = Draw::COMPUTE};
   Draw::D3D11::Save(call.context, compute_state);
   Db::BindShader(call.context, SHADER); // With LumaData
   call.context->CSSetShaderResources(0, 2, srvs[0].GetAddressOf());
   call.context->CSSetUnorderedAccessViews(0, 2, uavs[0].GetAddressOf(), nullptr);
   call.context->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
   Draw::D3D11::Restore(call.context, compute_state);
   return true;
}

// The view's texture if SR can work on it, or else null
ComPtr<ID3D11Texture2D> GetRenderSizeTexture(ID3D11View* view)
{
   if (!view)
      return nullptr;
   ComPtr<ID3D11Resource> resource;
   view->GetResource(&resource);
   ComPtr<ID3D11Texture2D> texture;
   if (FAILED(resource.As(&texture)))
      return nullptr;
   D3D11_TEXTURE2D_DESC desc;
   texture->GetDesc(&desc);
   const Math::float2 render_size = t_velocity_camera.data.RenderSize;
   if (desc.SampleDesc.Count != 1 || desc.Width != UINT(render_size.x) || desc.Height != UINT(render_size.y))
      return nullptr;
   return texture;
}

// Closes the deferred context's command list here, so that SR runs between this half and the rest
bool SplitCommandList(const Game::D3D11::Call& call, ComPtr<ID3D11ShaderResourceView> source, ComPtr<ID3D11RenderTargetView> target)
{
   SRJob job = {
      .source = std::move(source),
      .target = std::move(target),
      .size = {uint32_t(t_velocity_camera.data.RenderSize.x), uint32_t(t_velocity_camera.data.RenderSize.y)},
      .camera = t_velocity_camera.camera,
      .present = g_presents,
   };
   {
      Game::GameDeviceData& game = *call.device_data->game;
      const std::lock_guard lock(game.textures_mutex);
      const auto motion_vectors = Db::FindTexture(call.device, MOTION_VECTORS_TEXTURE);
      const auto depth = Db::FindTexture(call.device, DEPTH_TEXTURE);
      if (!motion_vectors || !depth)
         return false;
      job.motion_vectors = motion_vectors->resource;
      job.depth = depth->resource;
   }
   if (FAILED(call.context->FinishCommandList(TRUE, &job.first_half)))
      return false;
   const std::lock_guard lock(g_sr_jobs_mutex);
   g_sr_jobs_by_context[call.context] = std::move(job);
   return true;
}

// SR reads the scene and writes it back in place (the game only reads it from here on, until depth of field)
bool SplitBeforeBloom(const Game::D3D11::Call& call)
{
   ComPtr<ID3D11ShaderResourceView> scene_srv;
   call.context->PSGetShaderResources(0, 1, &scene_srv);
   const ComPtr<ID3D11Texture2D> scene = GetRenderSizeTexture(scene_srv.Get());
   if (!scene)
      return false;
   D3D11_SHADER_RESOURCE_VIEW_DESC srv_desc;
   scene_srv->GetDesc(&srv_desc);
   const CD3D11_RENDER_TARGET_VIEW_DESC rtv_desc(D3D11_RTV_DIMENSION_TEXTURE2D, srv_desc.Format); // The stored, gamma encoded values (UNORM)
   ComPtr<ID3D11RenderTargetView> scene_rtv;
   if (FAILED(call.device->CreateRenderTargetView(scene.Get(), &rtv_desc, &scene_rtv)))
      return false;
   return SplitCommandList(call, std::move(scene_srv), std::move(scene_rtv));
}

bool SplitAtFXAA(const Game::D3D11::Call& call)
{
   ComPtr<ID3D11ShaderResourceView> source;
   call.context->PSGetShaderResources(0, 1, &source);
   ComPtr<ID3D11RenderTargetView> target;
   call.context->OMGetRenderTargets(1, &target, nullptr);
   return source && GetRenderSizeTexture(target.Get()) && SplitCommandList(call, std::move(source), std::move(target));
}

// On the immediate context, between the two halves of the split command list
void DrawSR(ID3D11DeviceContext* context, DeviceData& device_data, const SRJob& job)
{
   if (!SrActive())
      return; // Turned off since the split: this frame goes without AA

   Camera camera = job.camera;
#if DEVELOPMENT
   if (Settings::Get(FLIP_JITTER_X))
      camera.jitter_pixels.x *= -1.f;
   if (Settings::Get(FLIP_JITTER_Y))
      camera.jitter_pixels.y *= -1.f;
#endif
   device_data.SetRenderResolution(job.size, &camera, false); // First: a new size drops SR's textures

   // SR works on copies: FidelityFX's D3D11 backend doesn't take the game's B8G8R8A8, and the output has to be a UAV
   ID3D11Device* const device = std::get<ID3D11Device*>(device_data.device);
   const auto input = Db::GetTexture(device, Db::Sr::COLOR, job.size.x, job.size.y, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET);
   const auto output = Db::GetTexture(device, Db::Sr::OUTPUT, job.size.x, job.size.y, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
   Db::TagResource(context, Db::Scene::MOTION_VECTORS, job.motion_vectors.Get());
   Db::TagResource(context, Db::Scene::DEPTH, job.depth.Get());

   Game::GameDeviceData& game = *device_data.game;
   const bool drawn = input && output && Draw::D3D11::Copy(context, job.source.Get(), input->rtv.Get()) &&
      SR::Draw(context, {.output_size = job.size, .render_size = job.size, .reset = game.reset_sr_history}) &&
      Draw::D3D11::DrawFullscreen(context, {
                                              .shaders = {.name = "MGSV SR Output", .vertex_shader = "Copy_VS"_h, .pixel_shader = "Copy_PS"_h},
                                              .source = output->srv.Get(),
                                              .target = job.target.Get(),
                                              .blend = game.color_only_blend_state.Get(),
                                              .state_mask = Draw::FULL_GRAPHICS, // The target can be bound as any of the game's inputs
                                           });
   if (drawn)
      game.sr_drawn = true;
   else
      game.sr_failure = "SR didn't draw";
}

// The game maps thousands of buffers a frame, so the cheap checks come first
void PostMap(ID3D11DeviceContext*, ID3D11Resource* resource, UINT, D3D11_MAP type, UINT, D3D11_MAPPED_SUBRESOURCE& mapped)
{
   bool follow_camera = g_follow_camera;
#if DEVELOPMENT
   follow_camera |= Settings::Get(JITTER_WITHOUT_SR) || Settings::Get(DECODE_WITHOUT_SR);
#endif
   if (!follow_camera || type != D3D11_MAP_WRITE_DISCARD) // How the game uploads its scene constants
      return;
   D3D11_RESOURCE_DIMENSION dimension;
   resource->GetType(&dimension);
   if (dimension != D3D11_RESOURCE_DIMENSION_BUFFER)
      return;
   auto* const buffer = static_cast<ID3D11Buffer*>(resource);
   D3D11_BUFFER_DESC desc;
   buffer->GetDesc(&desc);
   if (desc.ByteWidth == SCENE_CB_SIZE && (desc.BindFlags & D3D11_BIND_CONSTANT_BUFFER) != 0)
      t_pending_scene_cb_map = {buffer, mapped.pData};
}

bool PreUnmap(ID3D11DeviceContext*, ID3D11Resource* resource, UINT)
{
   if (resource == t_pending_scene_cb_map.buffer)
      OnUnmapSceneCB(static_cast<ID3D11Buffer*>(resource), std::exchange(t_pending_scene_cb_map, {}).data);
   return false;
}

// A deferred context recorded a command list: its SR job moves with it
void PostFinishCommandList(ID3D11DeviceContext* context, BOOL, ID3D11CommandList* command_list)
{
   const std::lock_guard lock(g_sr_jobs_mutex);
   g_sr_jobs_by_command_list.erase(command_list); // A new list can get the address of one the game dropped
   if (auto job = g_sr_jobs_by_context.extract(context))
      g_sr_jobs_by_command_list.emplace(command_list, std::move(job.mapped()));
}

bool PreExecuteCommandList(ID3D11DeviceContext* context, ID3D11CommandList* command_list, BOOL)
{
   if (context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE)
      return false;
   std::unique_lock lock(g_sr_jobs_mutex);
   const auto job = g_sr_jobs_by_command_list.extract(command_list);
   lock.unlock();
   if (!job)
      return false;
   // Restoring the state keeps the game's own immediate context state as it was around its call
   context->ExecuteCommandList(job.mapped().first_half.Get(), TRUE);
   ComPtr<ID3D11Device> device;
   context->GetDevice(&device);
   DrawSR(context, *Devices::Find(device.Get()), job.mapped());
   return false;
}

Game::DrawResult OnDrawVelocity(const Game::D3D11::Call& call)
{
   g_velocity_drawn = true;
   bool decode = g_run_sr;
#if DEVELOPMENT
   decode |= Settings::Get(DECODE_WITHOUT_SR);
#endif
   t_decoded_motion_vectors = decode && t_velocity_camera.valid && DecodeMotionVectors(call);
   t_split_before_bloom = false; // A new frame on this thread
   return Game::DrawResult::None;
}

Game::DrawResult OnDrawBloomReduction(const Game::D3D11::Call& call)
{
   g_sr_point_drawn = true;
   if (!g_run_sr || !t_decoded_motion_vectors || t_split_before_bloom)
      return Game::DrawResult::None;
   t_split_before_bloom = SplitBeforeBloom(call);
#if DEVELOPMENT || TEST
   static std::once_flag logged;
   if (t_split_before_bloom)
      std::call_once(logged, [] { Log::Info("MGSV: SR runs before bloom"); });
#endif
   return Game::DrawResult::None;
}

Game::DrawResult OnDrawFXAA(const Game::D3D11::Call& call)
{
   g_sr_point_drawn = true;
#if DEVELOPMENT
   if (Settings::Get(SKIP_FXAA))
      return Game::DrawResult::Skip; // Its target already holds the tonemapped image, FXAA reads a copy
#endif
   const bool decoded = std::exchange(t_decoded_motion_vectors, false);
   if (std::exchange(t_split_before_bloom, false))
      return Game::DrawResult::Skip;
   if (!g_run_sr)
      return Game::DrawResult::None;
   if (decoded && SplitAtFXAA(call))
   {
#if DEVELOPMENT || TEST
      static std::once_flag logged;
      std::call_once(logged, [] { Log::Info("MGSV: SR runs in FXAA's place, this frame couldn't split before bloom (normal for a scene's first frame)"); });
#endif
      return Game::DrawResult::Skip;
   }
   call.device_data->game->sr_failure = "FXAA drew over the jitter";
   return Game::DrawResult::None;
}

// The outlines draw after SR, onto the final image, with this thread's last scene constants: the game's own rows go back into that buffer,
// without our jitter. They stay for the rest of its draws, which all come after SR too. Luma doesn't report its own maps to the mod, so
// this one isn't taken for an upload of the game's.
Game::DrawResult OnDrawOutlines(const Game::D3D11::Call& call)
{
   if (!g_run_sr)
      t_last_jittered_upload.buffer = nullptr; // Uploads aren't followed without SR, so this one could be stale
   if (!t_last_jittered_upload.buffer)
      return Game::DrawResult::None;
   ComPtr<ID3D11Buffer> scene_cb;
   call.context->VSGetConstantBuffers(2, 1, &scene_cb);
   D3D11_MAPPED_SUBRESOURCE mapped;
   if (scene_cb.Get() == t_last_jittered_upload.buffer && SUCCEEDED(call.context->Map(scene_cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
   {
      std::memcpy(mapped.pData, t_last_jittered_upload.game_rows, sizeof(SceneRows));
      call.context->Unmap(scene_cb.Get(), 0);
      t_last_jittered_upload.buffer = nullptr;
   }
   return Game::DrawResult::None;
}

// Only our motion vector decode reads the game data
void UpdateLumaInstanceDataCB(CB::LumaInstanceData& data, const Game::GameDeviceData*, const Resolutions&)
{
   data.GameData = t_velocity_camera.data;
}

void OnCreateDevice(DeviceData& device_data)
{
   ID3D11Device* const device = std::get<ID3D11Device*>(device_data.device);
#if DEVELOPMENT || TEST
   LogWrapperCheck(device);
#endif
   InstallPreExecHook();
   CD3D11_BLEND_DESC blend_desc{CD3D11_DEFAULT()};
   blend_desc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE;
   device->CreateBlendState(&blend_desc, &device_data.game->color_only_blend_state);
}

void OnDestroyDevice(DeviceData&)
{
   const std::lock_guard lock(g_sr_jobs_mutex);
   g_sr_jobs_by_context.clear();
   g_sr_jobs_by_command_list.clear();
}

void OnPresent(DeviceData& device_data, IDXGISwapChain*)
{
   Game::GameDeviceData& game = *device_data.game;
   const uint32_t present = ++g_presents;
   {
      const std::lock_guard lock(g_sr_jobs_mutex);
      const auto is_dropped = [present](const auto& job) { return present - job.second.present > 8; };
      if (std::erase_if(g_sr_jobs_by_context, is_dropped) + std::erase_if(g_sr_jobs_by_command_list, is_dropped) != 0)
         game.sr_failure = "the game never executed a split command list";
   }

   // Another SR type gets a fresh start (e.g. FSR 3 after FSR 4 failed)
   const SR::Type sr_type = SR::GetRuntimeInfo().active_provider;
   if (std::exchange(game.sr_type, sr_type) != sr_type)
   {
      game.sr_failures_in_a_row = 0;
      game.sr_pauses_in_a_row = 0;
      game.sr_pause_presents_left = 0;
   }
   const bool sr_drawn = std::exchange(game.sr_drawn, false);
   const char* const failure = game.sr_failure.exchange(nullptr);
   game.reset_sr_history = !sr_drawn;
   if (sr_drawn)
   {
      game.sr_failures_in_a_row = 0;
      game.sr_pauses_in_a_row = 0;
   }
   else if (game.sr_pause_presents_left != 0)
   {
      game.sr_pause_presents_left--;
   }
   else if (failure && ++game.sr_failures_in_a_row == FAILURES_TO_PAUSE_SR)
   {
      game.sr_failures_in_a_row = 0;
      game.sr_pause_presents_left = PRESENTS_PER_SR_PAUSE << std::min(game.sr_pauses_in_a_row++, MAX_SR_PAUSE_DOUBLINGS);
      Log::Warning("MGSV: SR paused for {} frames, FXAA meanwhile: {}, {} frames in a row", game.sr_pause_presents_left, failure, FAILURES_TO_PAUSE_SR);
   }

   // Players on FXAA, or without an SR point, keep the game's own behaviour and cost. A frame that got SR had both passes: after a slow
   // present they can count for the present before its own, as the game records ahead.
   const bool velocity_drawn = g_velocity_drawn.exchange(false) || sr_drawn;
   const bool sr_point_drawn = g_sr_point_drawn.exchange(false) || sr_drawn;
   g_follow_camera = SrActive() && game.sr_pause_presents_left == 0;
   g_request_velocity = g_follow_camera && sr_point_drawn;
   g_run_sr = g_request_velocity && velocity_drawn;
}

#if DEVELOPMENT || TEST
void PrintImGuiInfo(DeviceData& device_data)
{
   if (!SrActive())
      return;
   if (device_data.game->sr_pause_presents_left != 0)
      UI::Widgets::Text("SR keeps failing and is paused (see the log)");
   else if (!g_request_velocity)
      UI::Widgets::Text("No SR point: SR needs Post-Processing Low or higher");
   else if (!g_run_sr)
      UI::Widgets::Text("No velocity pass: SR is off");
}
#endif

#if DEVELOPMENT
constinit const std::array DEV_SETTINGS = {
   Settings::Setting{.key = SKIP_FXAA.key, .label = "Skip FXAA", .category = "Development", .visibility = Settings::Visibility::Development, .default_value = false},
   Settings::Setting{.key = JITTER_WITHOUT_SR.key, .label = "Jitter without SR (Halton 2,3, 8 phases)", .category = "Development", .visibility = Settings::Visibility::Development, .default_value = false},
   Settings::Setting{.key = DECODE_WITHOUT_SR.key, .label = "Decode motion vectors without SR", .category = "Development", .visibility = Settings::Visibility::Development, .default_value = true},
   Settings::Setting{.key = FLIP_JITTER_X.key, .label = "SR: flip jitter X", .category = "Development", .visibility = Settings::Visibility::Development, .default_value = false},
   Settings::Setting{.key = FLIP_JITTER_Y.key, .label = "SR: flip jitter Y", .category = "Development", .visibility = Settings::Visibility::Development, .default_value = false},
};
#endif

constexpr std::string_view DESCRIPTION =
   "Luma for \"Metal Gear Solid V: The Phantom Pain\" is developed by PetarBadzhakov and is open source and free.\n"
   "It replaces the game's FXAA with FSR 4, FSR 3 or DLSS at native resolution.\n"
   "Thanks to the Luma team and contributors.";
constexpr std::array<std::string_view, 10> CREDITS = {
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
} // namespace

void Luma::Game::Init()
{
   SetInfo({
      .name = "Metal Gear Solid V: The Phantom Pain",
      .version = "2.0.0",
      .description = DESCRIPTION,
      .credits = CREDITS,
      .state = DevelopmentState::Playable,
   });

   // Metal Gear Online shares the game folder, and thus Luma's dxgi.dll. It imports that, so failing to load would stop it from starting:
   // stay loaded without hooking its device, the exports still forward to the system dxgi.dll.
   if (GetModuleHandleW(L"mgsvmgo.exe"))
   {
      SetOptions({.supported_apis = {}});
      return;
   }

#if DEVELOPMENT
   Settings::Register(DEV_SETTINGS);
#endif
   // Only the decode replaces them. If Core dropped them on a resolution change, a frame could lose its own between its decode and its split.
   Db::RegisterRuntimeTexture("mgsv_motion_vectors", Db::Invalidation::None);
   Db::RegisterRuntimeTexture("mgsv_depth", Db::Invalidation::None);

   SetOptions({
      // We replace no shaders. Luma's per pass data cbuffer carries the camera to our own passes (b12, free in the game).
      .cbuffers = {.settings_slot = 13, .data_slot = 12, .update_luma_instance_data = &UpdateLumaInstanceDataCB},
      // AA only: leave HDR / swapchain / texture formats alone, and keep the game's fullscreen behaviour as is
      .swapchain = {.mode = Display::Swapchain::Mode::Native, .borderless = false},
      .sr = {
         .enable = true,
         .hdr = false, // Gamma space LDR (the scene composite tonemaps it)
         .inverted_depth = true, // Reverse Z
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
      .on_destroy_device = &OnDestroyDevice,
      .on_present = &OnPresent,
#if DEVELOPMENT || TEST
      .on_draw_info = &PrintImGuiInfo,
#endif
   });
   SetEvents(D3D11::Events{
      .on_map = &PostMap,
      .on_unmap = &PreUnmap,
      .on_shader_draw = {
         {SHADER_HASHES_VELOCITY, &OnDrawVelocity},
         {SHADER_HASHES_BLOOM_REDUCTION, &OnDrawBloomReduction},
         {SHADER_HASHES_FXAA, &OnDrawFXAA},
         {SHADER_HASHES_OUTLINES, &OnDrawOutlines},
      },
      .on_finish_command_list = &PostFinishCommandList,
      .on_execute_command_list = &PreExecuteCommandList,
   });
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID reserved)
{
   return Luma::DllMain(module, reason, reserved);
}
