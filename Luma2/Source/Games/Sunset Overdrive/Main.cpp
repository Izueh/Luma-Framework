#include "Luma.hpp"
#include "Display/DXGI/DXGISwapchain.hpp"
#include "Effects/RCAS/D3D11/D3D11Rcas.hpp"
#include "Effects/SuperResolution/D3D11/D3D11SuperResolution.hpp"
#include "Resources/D3D11/D3D11Mirrors.hpp"
#include "System/MemoryScan.hpp"
#include "Shaders/D3D11/D3D11Variants.hpp"

#include <safetyhook.hpp>
#include <atomic>
#include <cmath>
#include <mutex>
#include <shared_mutex>
#include <wrl/client.h>

using namespace Luma;
using Microsoft::WRL::ComPtr;

struct Luma::Game::GameDeviceData
{
   // Borrowed identity only, refreshed on resize. Never hold up ResizeBuffers.
   ID3D11Resource* back_buffer = nullptr;
   bool swapchain_target = false;
   bool sr_active = false;
   bool sr_tried = false;
   bool reset_sr = true;
   bool smaa = false;
   bool t2x = false;
   bool resolved = false;
   bool history = false;
   unsigned current = 0;
   bool skipped_compute = false;
   bool sharpen = false;
   bool hide_ui = false;

   // Game-owned inputs. The exposure downsample identifies next frame's PS_Tex.
   ComPtr<ID3D11Resource> downsample;
   ComPtr<ID3D11ShaderResourceView> exposure;
   ComPtr<ID3D11ShaderResourceView> depth;
   ComPtr<ID3D11SamplerState> linear_clamp;
   Math::uint2 velocity_size = {};
   bool opaque_copied = false;
   bool split_bloom = false;
   Camera camera;
};

namespace {
using Game::DrawResult;
using Game::D3D11::Call;
using Math::uint2;
namespace DB = Resources::Database;
namespace SR = Effects::SR;

// Sunset Overdrive (PC, 2018) is an x64 D3D11 game on Insomniac's engine. Its engine shaders are embedded in "Sunset.exe" along with
// their name tables, and the post passes below were confirmed in game.
// The 16 "PS_ToneMap*" permutations (bloom, 3D LUT, film grain and vignette, each on or off) apply the exposure, a per-channel 1D tone
// curve, the bloom, the sRGB encoding and the LUT (see "Includes/ToneMap.hlsl").
constexpr uint32_t TONEMAP[] = {
   0x92D51420,
   0x7880CCF1,
   0x86EE37B6,
   0xC291251A,
   0xE4EAD75E,
   0x6619803F,
   0x2A6A872A,
   0xEE7FB6CC,
   0x58E6385C,
   0x633A5894,
   0xD6B7231C,
   0xE3E7DD84,
   0x980ACE18,
   0x2F20FD47,
   0x902D30F9,
   0xB2BBC089,
};
// "PS_CopyBuffer" is a generic copy. One of its uses draws the post-AA scene onto the swapchain, scaled to the window, before the UI.
constexpr uint32_t COPY_BUFFER = 0xF7085ACD;
// The only two velocity writers, replaced to also write the motion vectors for SR and SMAA T2x (see their shaders). The object pass
// only runs on frames with motion blur on or with a jitter stamp in view+0x120C (see "JitterDetour").
constexpr uint32_t CAMERA_VELOCITY = 0x524BC7C4;
constexpr uint32_t OBJECT_VELOCITY = 0x928DFB65;
// SR runs on the scene (R11G11B10F, t5) at the post chain's entry, once every scene draw is in. That's the motion blur's color
// downsample with motion blur on, else the exposure downsample "PS_Tex". That one is a generic copy that also runs mid-forward, so we
// recognize it by its target, the t5 of the exposure CS "CS_AverageLumAccum" on the previous frame. The tonemap (scene at t6) is the
// last resort.
constexpr uint32_t MOTION_BLUR_DOWNSAMPLE_COLOR = 0x665173C0;
constexpr uint32_t TEX = 0x6CDD786E;
// "PS_OcclCoverDropouts" draws into the scene once a frame, after the fog and before the transparents. It's the reactive mask's copy
// point because it also runs with the game's Bloom off, which drops the mid-forward "PS_Tex" copy.
constexpr uint32_t OCCL_COVER_DROPOUTS = 0x7B7BCCF2;
constexpr uint32_t AVERAGE_LUM_ACCUM = 0x0DEE3EB1;
// The bright passes that split the bloom into an opaque part, min(t5, t6), and an alpha part, t5 - min(t5, t6). t5 is the scene's
// exposure downsample and t6 the mid-forward copy (jittered, before SR).
constexpr uint32_t BRIGHT_PASS_OPAQUE = 0x8EACA7B7;
constexpr uint32_t BRIGHT_PASS_ALPHA = 0x6EB0D51C;
// The Bink video shaders, replaced for AutoHDR (see "Includes/Video.hlsl"). Full-screen movies draw into the swapchain, other uses
// into UI textures.
constexpr uint32_t VIDEO[] = {0x80649033, 0x0FA626B3, 0x11DDCB3A};
// The game's SMAA runs on the tonemap's output: an edges CS, a weights CS dispatched indirectly over the edge pixels, then the blend
// PS. With SMAA 1x the blend reads a copy of the tonemap's output
// at t5 and writes the tonemap's target. With T2x it reads the tonemap's output at t5 and writes a temp.
constexpr uint32_t SMAA_FIND_EDGES = 0x8948AF03;
constexpr uint32_t SMAA_COMPUTE_WEIGHTS = 0x0CC29EC5;
constexpr uint32_t SMAA_APPLY_BLEND = 0xD8DB5270;
// The game's T2x temporal resolve into the tonemap's target. Without a history, "PS_Tex" copies the blend's temp there instead.
constexpr uint32_t SMAA_RESOLVE_REPROJ = 0xFF745C34;
// The reactive mask for FSR (see "Luma_SO_ReactiveMask.cs_5_0.hlsl")
constexpr float SR_REACTIVE_SCALE = 1.f;
constexpr float SR_REACTIVE_THRESHOLD = 0.2f;

// The "Sunset.exe" code and data that SR and our SMAA use, as RVAs of the Steam build (TimeDateStamp 0x5C096926). The code is
// encrypted on disk and unpacked at startup, so we check it against the live bytes.
struct GameAddresses
{
   uint8_t* jitter = nullptr; // void(View*, float* jx, float* jy): the camera view's projection jitter, NDC
   uint8_t* frame_params = nullptr; // void(packet*): render command 49, copies the frame packet for the render thread
   const int32_t* game_frame = nullptr; // The frame counter the jitter stamps into view+0x120C
   const int32_t* render_frame = nullptr; // The render thread's copy of it, for the frame it draws
   int32_t* render_aa_option = nullptr; // The render thread's copy of the "Anti-Aliasing" option (from the frame packet), which the SMAA and motion blur passes read
   const int32_t* debug_render_mode = nullptr; // The game's jitter needs it under 2
   const uint8_t* skip_smaa = nullptr; // A settings flag that skips SMAA and the game's jitter
   const uint8_t* shared_render_buffers = nullptr; // The "RenderBuffers" of the game's camera views (view+0x1160)
   uint8_t* save_entry_is_file = nullptr; // bool(entry*): the save scans' "the found file isn't a directory" (see "SaveEntryIsFileDetour")
};

// The "Anti-Aliasing" option's values (game global 0x42AED00)
constexpr int32_t AA_OPTION_OFF = 0;
constexpr int32_t AA_OPTION_SMAA = 1;
constexpr int32_t AA_OPTION_SMAA_T2X = 2;

GameAddresses game_addresses; // Set right before the hooks are installed (the detours read it)

// The jitter the hook produced for a game frame, with the camera values FSR needs. The render thread looks up the frame it draws.
struct JitterRecord
{
   int32_t frame = -1;
   float x = 0.f; // Pixels, +x right
   float y = 0.f; // Pixels, +y down
   float near_plane = 0.f;
   float far_plane = 0.f;
   float tan_half_fov_y = 0.f;
};

// The game thread can run a frame or two ahead of the render thread
struct JitterHistory
{
   std::shared_mutex mutex;
   std::array<JitterRecord, 4> records;
} jitter_history;

// Set at present. "VANILLA_JITTER" keeps the game's own jitter (with "SMAA Enable" off). "NO_JITTER" gives no jitter and no stamp,
// for our SMAA 1x: the game's own jitter would stamp the frame, which turns its T2x resolve on whatever the option.
// "STAMP_ONLY_JITTER" stamps without an offset (SR before its first drawn frame) and "SMAA_T2X_JITTER" gives SMAA T2x's two phases.
// A positive value is the Halton phase count.
constexpr int VANILLA_JITTER = -1;
constexpr int NO_JITTER = -3;
constexpr int STAMP_ONLY_JITTER = 0;
constexpr int SMAA_T2X_JITTER = -2;
std::atomic<int> g_jitter_phases = VANILLA_JITTER;
// The "Anti-Aliasing" option the game's SMAA (and the motion blur's T2x mask) see in place of the game's: off under SR, SMAA or T2x
// with our SMAA, and the game's own ("RENDER_AA_GAME") otherwise. We write it into the render thread's copy after each frame packet
// copy, so the game's option, its menu and the screens that force SMAA keep their own value.
constexpr int32_t RENDER_AA_GAME = -1;
std::atomic<int32_t> g_render_aa_option = RENDER_AA_GAME;

using JitterFunc = void (*)(uint8_t* view, float* jx, float* jy);
JitterFunc jitter_original = nullptr;
safetyhook::InlineHook jitter_hook, frame_params_hook, save_entry_is_file_hook; // Removed at unload
using FrameParamsFunc = void (*)(int64_t packet);
FrameParamsFunc frame_params_original = nullptr;
using SaveEntryFunc = bool (*)(const uint8_t* entry);
SaveEntryFunc save_entry_is_file_original = nullptr;

// The save scans (0x1880F70 and 0x18815A3) load every file of the save folder as a slot, but the two settings files. Steam Cloud's
// "steam_autocloud.vdf" then becomes a slot that fails to load, the "corrupted save" warning at every start. Only the ".save" files the
// game writes count as slots here.
bool SaveEntryIsFileDetour(const uint8_t* entry)
{
   if (!save_entry_is_file_original(entry))
      return false;
   if (!Settings::IsEnabled() || !Settings::Get<bool>("FixCorruptedSaveWarning"))
      return true;
   const std::wstring_view name = reinterpret_cast<const wchar_t*>(entry + 0x34); // WIN32_FIND_DATAW::cFileName
   constexpr std::wstring_view save_extension = L".save";
   return name.size() >= save_extension.size() && _wcsicmp(name.data() + name.size() - save_extension.size(), save_extension.data()) == 0;
}

void FrameParamsDetour(int64_t packet)
{
   frame_params_original(packet);
   if (const int32_t aa_option = g_render_aa_option.load(std::memory_order_relaxed); aa_option != RENDER_AA_GAME)
   {
      *game_addresses.render_aa_option = aa_option;
   }
}

// With SR or our SMAA T2x, the main scene view gets our jitter and the frame stamp in view+0x120C, which the object velocity pass needs
// with motion blur off. Only game camera views call it (not shadow, reflection or UI views).
void JitterDetour(uint8_t* view, float* jx, float* jy)
{
   const int phases = g_jitter_phases.load(std::memory_order_relaxed);
   // Our SMAA T2x keeps the game's jitter conditions (debug render mode, skip flag), but not its fade out in motion (view+0x1210)
   if (phases == VANILLA_JITTER || (phases == SMAA_T2X_JITTER && (*game_addresses.debug_render_mode >= 2 || *game_addresses.skip_smaa != 0)))
   {
      jitter_original(view, jx, jy);
      return;
   }
   // Only the main scene view gets our jitter: the one with the shared render buffers and a perspective projection (flag bit 1 =
   // orthographic). The others get none, since the game's own would follow the game's option, which Luma never writes.
   const bool is_main_view = *reinterpret_cast<const uint8_t* const*>(view + 0x1160) == game_addresses.shared_render_buffers;
   const bool is_orthographic = (*reinterpret_cast<const uint32_t*>(view + 0x364) & 2) != 0;
   if (phases == NO_JITTER || !is_main_view || is_orthographic)
   {
      *jx = 0.f;
      *jy = 0.f;
      return;
   }
   const int32_t frame = *game_addresses.game_frame;
   *reinterpret_cast<int32_t*>(view + 0x120C) = frame;
   // SMAA T2x moves the projection by (-0.25, -0.25) then (0.25, 0.25) pixels (y down), for "SMAA.hlsl"'s subsample indices 1 and 2.
   // That is its table read with y up, which measured better.
   std::array<float, 2> offset = {};
   if (phases > 0)
   {
      const unsigned int phase = unsigned(frame) % unsigned(phases);
      offset = {SR::HaltonSequence(phase, 2), SR::HaltonSequence(phase, 3)};
   }
   else if (phases == SMAA_T2X_JITTER)
   {
      const float smaa_t2x_offset = ((frame & 1) == 0 ? -0.25f : 0.25f);
      offset = {smaa_t2x_offset, smaa_t2x_offset};
   }
   const JitterRecord record = {
      .frame = frame,
      .x = offset[0],
      .y = offset[1],
      // The camera block still holds the previous frame's projection here: close enough for FSR's near, far and FOV
      .near_plane = *reinterpret_cast<const float*>(view + 0x330),
      .far_plane = *reinterpret_cast<const float*>(view + 0x334),
      .tan_half_fov_y = *reinterpret_cast<const float*>(view + 0x35C),
   };
   // Over the view rect (the render size), NDC y up
   *jx = 2.f * record.x / *reinterpret_cast<const float*>(view + 0x388);
   *jy = -2.f * record.y / *reinterpret_cast<const float*>(view + 0x38C);
   const std::unique_lock lock(jitter_history.mutex);
   jitter_history.records[unsigned(frame) % jitter_history.records.size()] = record;
}

// The jitter the hook produced for the frame the render thread draws, if it ran for it
std::optional<JitterRecord> FindRenderFrameJitter()
{
   const int32_t render_frame = *game_addresses.render_frame;
   const std::shared_lock lock(jitter_history.mutex);
   const JitterRecord& record = jitter_history.records[unsigned(render_frame) % jitter_history.records.size()];
   if (record.frame != render_frame)
      return std::nullopt;
   return record;
}

// The engine hooks and code patches SR and our SMAA need, checked against this build's live code (the exe is unpacked at startup)
static void InstallEngineHooks()
{
   auto* const base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
   // All null for another build, or before the code is unpacked
   const auto find_game_addresses = [base]() -> GameAddresses {
      const auto* const nt_headers = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
      using System::Memory::ANY;
      // cmp [rip+?], 2; mov rax, [rcx+0x1160]
      constexpr std::array<System::Memory::BytePattern, 14> jitter_prologue = {{0x83, 0x3D, ANY, ANY, ANY, ANY, 0x02,
         0x48, 0x8B, 0x81, 0x60, 0x11, 0x00, 0x00}};
      uint8_t* const jitter = base + 0x1886EC0;
      // sub rsp, 0x48; movaps xmm0, [rip+?]; mov edx, 5; mov rax, [rcx+8]
      constexpr std::array<System::Memory::BytePattern, 20> frame_params_prologue = {{0x48, 0x83, 0xEC, 0x48, 0x0F, 0x28, 0x05, ANY, ANY, ANY,
         ANY, 0xBA, 0x05, 0x00, 0x00, 0x00, 0x48, 0x8B, 0x41, 0x08}};
      uint8_t* const frame_params = base + 0x1895020;
      // mov eax, [rcx+8]; shr eax, 4; not eax; and eax, 1; ret (FILE_ATTRIBUTE_DIRECTORY clear)
      constexpr std::array<System::Memory::BytePattern, 12> save_entry_is_file_code = {{0x8B, 0x41, 0x08, 0xC1, 0xE8, 0x04,
         0xF7, 0xD0, 0x83, 0xE0, 0x01, 0xC3}};
      uint8_t* const save_entry_is_file = base + 0x1E68240;
      const auto matches = [](const uint8_t* code, std::span<const System::Memory::BytePattern> prologue) { return !System::Memory::ScanForPattern({reinterpret_cast<const std::byte*>(code), prologue.size()}, prologue, true).empty(); };
      const bool is_steam_build = nt_headers->FileHeader.TimeDateStamp == 0x5C096926;
      if (!is_steam_build || !matches(jitter, jitter_prologue) || !matches(frame_params, frame_params_prologue) ||
         !matches(save_entry_is_file, save_entry_is_file_code))
         return {};
      return {
         .jitter = jitter,
         .frame_params = frame_params,
         .game_frame = reinterpret_cast<const int32_t*>(base + 0x427CEB0),
         .render_frame = reinterpret_cast<const int32_t*>(base + 0x42AF3A4),
         .render_aa_option = reinterpret_cast<int32_t*>(base + 0x42AF340),
         .debug_render_mode = reinterpret_cast<const int32_t*>(base + 0x42AEB64),
         .skip_smaa = base + 0x42AEC60,
         .shared_render_buffers = base + 0x42AFFC0,
         .save_entry_is_file = save_entry_is_file,
      };
   };
   if (const GameAddresses addresses = find_game_addresses(); addresses.jitter)
   {
      game_addresses = addresses;
      // Created disabled, so the original is known before the detour can run. A hook that doesn't activate leaves its original null.
      const auto install = [](safetyhook::InlineHook& hook, uint8_t* target, void* detour, void** original) {
         auto created = safetyhook::InlineHook::create(target, detour, safetyhook::InlineHook::StartDisabled);
         if (created)
         {
            hook = std::move(*created);
            *original = hook.original<void*>();
            if (hook.enable())
               return;
            hook.reset();
         }
         *original = nullptr;
      };
      install(jitter_hook, addresses.jitter, reinterpret_cast<void*>(&JitterDetour), reinterpret_cast<void**>(&jitter_original));
      install(frame_params_hook, addresses.frame_params, reinterpret_cast<void*>(&FrameParamsDetour), reinterpret_cast<void**>(&frame_params_original));
      install(save_entry_is_file_hook, addresses.save_entry_is_file, reinterpret_cast<void*>(&SaveEntryIsFileDetour), reinterpret_cast<void**>(&save_entry_is_file_original));

      // The object velocity pass skips far, small or slow objects (its per object score, 0x190AD20, fades them out for the motion
      // blur), so they have no motion vectors: zero the two distance terms of the score (mulss xmm1, 0.004 and mulss xmm0, 0.1
      // -> xorps, nop), which keeps every moving object at full weight. Only over the exact vanilla bytes (rip-relative operands
      // included), so another build or an addon reload (already patched) leaves the code alone.
      const auto patch = [](uint8_t* code, std::span<const uint8_t, 8> vanilla, std::span<const uint8_t, 8> patched) {
         if (std::memcmp(code, vanilla.data(), vanilla.size()) == 0)
         {
            System::Memory::PatchMemory(code, patched.data(), patched.size());
         }
      };
      constexpr uint8_t mulss_xmm1_distance[] = {0xF3, 0x0F, 0x59, 0x0D, 0x74, 0x80, 0xFE, 0x00}; // mulss xmm1, [0.004]
      constexpr uint8_t mulss_xmm0_size[] = {0xF3, 0x0F, 0x59, 0x05, 0xE5, 0x98, 0xB3, 0x00}; // mulss xmm0, [0.1]
      constexpr uint8_t zero_xmm1[] = {0x0F, 0x57, 0xC9, 0x0F, 0x1F, 0x44, 0x00, 0x00};
      constexpr uint8_t zero_xmm0[] = {0x0F, 0x57, 0xC0, 0x0F, 0x1F, 0x44, 0x00, 0x00};
      patch(base + 0x190BA30, mulss_xmm1_distance, zero_xmm1);
      patch(base + 0x190BA63, mulss_xmm0_size, zero_xmm0);
   }
}

void OnInitDevice(DeviceData&)
{
   // The Steam executable has unpacked by device creation. Never hook from DllMain.
   static std::once_flag installed;
   std::call_once(installed, InstallEngineHooks);
}

void OnInitSwapchain(DeviceData& data, IDXGISwapChain* swapchain, bool)
{
   auto& game = *data.game;
   const auto buffer = Display::Swapchain::DXGI::GetGameBuffer(swapchain);
   ComPtr<ID3D11Resource> texture;
   game.back_buffer = buffer && SUCCEEDED(buffer.As(&texture)) ? texture.Get() : nullptr;
   game.downsample.Reset();
   game.exposure.Reset();
   game.resolved = false;
   game.history = false;
   game.reset_sr = true;
}

void OnPresent(DeviceData& data, IDXGISwapChain*)
{
   auto& game = *data.game;
   const auto device = std::get<ID3D11Device*>(data.device);
   const bool enabled = Settings::IsEnabled();
   const bool hooks = jitter_original && frame_params_original;
   game.sr_active = enabled && hooks && SR::IsActive();
   game.smaa = enabled && !game.sr_active && Settings::Get<bool>("SMAAEnable");
   game.t2x = game.smaa && hooks && Settings::Get<bool>("SMAAT2x");
   game.hide_ui = Settings::Get<bool>("HideGameplayUI");
   game.reset_sr = !data.HasPass(PassMarker::Sr);
   game.history = game.t2x && game.resolved;
   game.current ^= 1;
   game.resolved = game.sr_tried = game.skipped_compute = game.sharpen = false;
   game.opaque_copied = game.split_bloom = false;
   game.depth.Reset();
   game.velocity_size = {};
   // Begin with a stamp only. Don't jitter menus or frames where SR couldn't find its inputs.
   int phases = VANILLA_JITTER;
   int aa = RENDER_AA_GAME;
   if (game.sr_active)
   {
      aa = AA_OPTION_OFF;
      phases = game.reset_sr ? STAMP_ONLY_JITTER : std::max(1, SR::GetJitterPhases(device));
   }
   else if (game.smaa && hooks)
   {
      aa = game.t2x ? AA_OPTION_SMAA_T2X : AA_OPTION_SMAA;
      phases = game.t2x ? SMAA_T2X_JITTER : NO_JITTER;
   }
   g_render_aa_option = aa;
   g_jitter_phases = phases;
}

ComPtr<ID3D11ShaderResourceView> Input(const Call& call, UINT slot)
{
   ComPtr<ID3D11ShaderResourceView> view;
   call.context->PSGetShaderResources(slot, 1, &view);
   return view;
}

ComPtr<ID3D11RenderTargetView> Target(const Call& call)
{
   ComPtr<ID3D11RenderTargetView> view;
   call.context->OMGetRenderTargets(1, &view, nullptr);
   return view;
}

ComPtr<ID3D11Resource> Resource(ID3D11View* view)
{
   ComPtr<ID3D11Resource> resource;
   if (view) view->GetResource(&resource);
   return resource;
}

D3D11_TEXTURE2D_DESC Describe(ID3D11Resource* resource)
{
   D3D11_TEXTURE2D_DESC desc{};
   ComPtr<ID3D11Texture2D> texture;
   if (resource && SUCCEEDED(resource->QueryInterface(IID_PPV_ARGS(&texture)))) texture->GetDesc(&desc);
   return desc;
}

uint2 Size(ID3D11View* view)
{
   const auto desc = Describe(Resource(view).Get());
   return {desc.Width, desc.Height};
}

auto Texture(const Call& call, uint64_t key, uint2 size, DXGI_FORMAT format, UINT bind = D3D11_BIND_RENDER_TARGET)
{
   return DB::GetTexture(call.device, key, size.x, size.y, format, D3D11_BIND_SHADER_RESOURCE | bind);
}

// Keep the game's velocity intact and append SR motion vectors at RT2 (camera) or RT1 (objects).
DrawResult Velocity(const Call& call)
{
   if (call.context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE)
      return DrawResult::None;
   auto& game = *call.device_data->game;
   const bool camera = call.hashes[size_t(ShaderStage::Pixel)] == CAMERA_VELOCITY;
   if (camera)
   {
      game.depth = Input(call, 0);
      game.velocity_size = {};
   }
   if ((!game.sr_active && !game.t2x) || !call.variant_stages.Has(ShaderStage::Pixel))
      return DrawResult::None;
   const UINT slot = camera ? 2 : 1;
   Draw::D3D11::StateStack state{.mask = {.targets = true}};
   Draw::D3D11::Save(call.context, state);
   const auto size = Size(state.render_targets[slot - 1].Get());
   if (!size.x || (!camera && size != game.velocity_size))
      return DrawResult::None;
   const auto mv = Texture(call, "so_velocity"_h, size, DXGI_FORMAT_R16G16_FLOAT);
   if (!mv)
      return DrawResult::None;
   if (camera)
   {
      // Stencil-rejected pixels stay still.
      constexpr float zero[4] = {};
      call.context->ClearRenderTargetView(mv->rtv.Get(), zero);
      game.velocity_size = size;
      DB::TagBoundSRV(call.context, ShaderStage::Pixel, 0, DB::Scene::DEPTH);
      DB::TagResource(call.context, DB::Scene::MOTION_VECTORS, mv->resource.Get());
   }
   ID3D11RenderTargetView* targets[] = {state.render_targets[0].Get(), state.render_targets[1].Get(), nullptr};
   targets[slot] = mv->rtv.Get();
   call.context->OMSetRenderTargets(slot + 1, targets, state.depth_stencil.Get());
   Draw::RunOriginal(call);
   Draw::D3D11::Restore(call.context, state);
   return DrawResult::Replaced;
}

bool Dispatch(const Call& call, uint64_t shader, const DB::D3D11::Texture& output, uint2 size, std::initializer_list<ID3D11ShaderResourceView*> inputs, DB::CustomData custom = {})
{
   if (!DB::HasShader(call.device, shader))
      return false;
   Draw::D3D11::StateStack stack{.mask = Draw::COMPUTE};
   // An attached DSV would silently null the depth SRV during predication.
   stack.mask.targets = true;
   Draw::D3D11::Save(call.context, stack);
   call.context->OMSetRenderTargets(0, nullptr, nullptr);
   DB::BindShader(call.context, shader, custom);
   call.context->CSSetUnorderedAccessViews(0, 1, output.uav.GetAddressOf(), nullptr);
   call.context->CSSetShaderResources(0, UINT(inputs.size()), inputs.begin());
   call.context->Dispatch((size.x + 7) / 8, (size.y + 7) / 8, 1);
   Draw::D3D11::Restore(call.context, stack);
   return true;
}

bool UsesMask(const Call& call)
{
   const auto provider = SR::GetActiveType(call.device);
   return provider == SR::Type::Fsr3 || provider == SR::Type::Fsr4;
}

bool IsScene(const Call& call, ID3D11Resource* resource)
{
   const auto desc = Describe(resource);
   return desc.Format == DXGI_FORMAT_R11G11B10_FLOAT && desc.SampleDesc.Count == 1 && desc.ArraySize == 1 && desc.MipLevels == 1 && uint2{desc.Width, desc.Height} == call.device_data->game->velocity_size;
}

void CopyOpaque(const Call& call, ID3D11Resource* scene)
{
   auto& game = *call.device_data->game;
   if (!IsScene(call, scene))
      return;
   if (const auto copy = Texture(call, "so_opaque"_h, game.velocity_size, DXGI_FORMAT_R11G11B10_FLOAT, 0))
   {
      call.context->CopyResource(copy->resource.Get(), scene);
      game.opaque_copied = true;
   }
}

// FSR's auto exposure clips highlights here. Give it the adapted luminance multiplier used by the game's tonemap.
bool PrepareFsr(const Call& call, ID3D11ShaderResourceView* scene)
{
   auto& game = *call.device_data->game;
   const auto size = game.velocity_size;
   if (game.opaque_copied)
   {
      const auto opaque = DB::FindTexture(call.device, "so_opaque"_h);
      const auto mask = Texture(call, "so_reactive"_h, size, DXGI_FORMAT_R8_UNORM, D3D11_BIND_UNORDERED_ACCESS);
      if (opaque && mask && Size(opaque->srv.Get()) == size && Dispatch(call, "SO_ReactiveMask"_h, *mask, size, {opaque->srv.Get(), scene, game.exposure.Get()}, {0, 0, SR_REACTIVE_SCALE, SR_REACTIVE_THRESHOLD}))
         DB::TagResource(call.context, DB::Sr::REACTIVE, mask->resource.Get());
   }
   if (!game.exposure)
      return false;
   const auto exposure = Texture(call, "so_exposure"_h, {1, 1}, DXGI_FORMAT_R32_FLOAT, D3D11_BIND_UNORDERED_ACCESS);
   if (!exposure || !Dispatch(call, "SO_SRExposure"_h, *exposure, {1, 1}, {game.exposure.Get()}))
      return false;
   DB::TagResource(call.context, DB::Sr::EXPOSURE, exposure->resource.Get());
   return true;
}

void DrawSR(const Call& call, bool tonemap)
{
   auto& game = *call.device_data->game;
   const auto scene = Input(call, tonemap ? 6 : 5);
   const auto source = Resource(scene.Get());
   if (!game.depth || !IsScene(call, source.Get()))
      return;
   const auto size = game.velocity_size;
   const auto output = Texture(call, "so_output"_h, size, DXGI_FORMAT_R11G11B10_FLOAT, D3D11_BIND_UNORDERED_ACCESS);
   if (!output)
      return;

   // FSR needs a FOV even if this frame's jitter hook didn't run.
   auto& camera = game.camera;
   camera.jitter_pixels = {};
   if (const auto jitter = FindRenderFrameJitter())
   {
      camera.jitter_pixels = {jitter->x, jitter->y};
      if (jitter->tan_half_fov_y > 0)
         camera.vert_fov = 2.f * std::atan(jitter->tan_half_fov_y);
      if (jitter->near_plane > 0 && jitter->far_plane > jitter->near_plane)
      {
         camera.near_plane = jitter->near_plane;
         camera.far_plane = jitter->far_plane;
      }
   }
   if (camera.vert_fov <= 0)
      camera.vert_fov = 1.04719755f;
   call.device_data->SetCamera(camera);
   call.device_data->MarkPass(PassMarker::Taa);
   DB::TagResource(call.context, DB::Sr::COLOR, source.Get());
   DB::TagResource(call.context, DB::Sr::OUTPUT, output->resource.Get());
   const bool exposure = UsesMask(call) && PrepareFsr(call, scene.Get());
   // The game sets the render size independently of the window. Resolve at native size before its own scaler.
   const SR::DrawOverrides overrides{.output_size = size, .render_size = size, .reset = game.reset_sr || output->created, .auto_exposure = !exposure};
   game.sr_tried = true;
   if (!Effects::SR::Draw(call.context, overrides))
      return;
   // The bright passes compare against the jittered mid-forward copy. Feeding them the resolved
   // scene leaks edges into alpha bloom and shimmers, so downsample the scene before copying SR back.
   if (!tonemap && game.downsample)
   {
      const auto desc = Describe(game.downsample.Get());
      if (const auto split = Texture(call, "so_bloom"_h, {desc.Width, desc.Height}, DXGI_FORMAT_R11G11B10_FLOAT))
         game.split_bloom = Draw::D3D11::Scale(call.context, scene.Get(), split->rtv.Get());
   }
   call.context->CopyResource(source.Get(), output->resource.Get());
   game.sharpen = true;
}

DrawResult Post(const Call& call)
{
   if (call.context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE)
      return DrawResult::None;
   auto& game = *call.device_data->game;
   const auto hash = call.hashes[size_t(ShaderStage::Pixel)];
   const bool tonemap = std::ranges::find(TONEMAP, hash) != std::end(TONEMAP);
   if (tonemap)
   {
      game.exposure = Input(call, 7);
      call.device_data->MarkPass(PassMarker::MainPostProcessing);
   }
   if (!game.sr_active || game.sr_tried || !game.velocity_size.x)
      return DrawResult::None;
   if (hash == OCCL_COVER_DROPOUTS)
   {
      if (!game.opaque_copied && UsesMask(call))
      {
         // Capture AFTER the fog and occlusion dropouts, before transparents, even with Bloom off.
         Draw::RunOriginal(call);
         CopyOpaque(call, Resource(Target(call).Get()).Get());
         return DrawResult::Replaced;
      }
   }
   else if (hash == TEX && (!game.downsample || Resource(Target(call).Get()) != game.downsample))
   {
      // Mid-forward copy, the fallback when the dropout pass didn't run.
      if (!game.opaque_copied && UsesMask(call))
         CopyOpaque(call, Resource(Input(call, 5).Get()).Get());
   }
   else
   {
      DrawSR(call, tonemap);
      // BindShader in the FSR dispatch records a Luma stage, so Core won't automatically
      // fulfill the tonemap variant's own cbuffer requests after the callback.
      if (tonemap && game.sr_tried)
         Shaders::Variants::D3D11::BindRequestedResources(call.context, call.variant_stages);
   }
   return DrawResult::None;
}

DrawResult TrackExposure(const Call& call)
{
   ComPtr<ID3D11ShaderResourceView> source;
   call.context->CSGetShaderResources(5, 1, &source);
   call.device_data->game->downsample = Resource(source.Get());
   return DrawResult::None;
}

DrawResult DrawWithSource(const Call& call, UINT slot, ID3D11ShaderResourceView* source, ID3D11ShaderResourceView* original)
{
   call.context->PSSetShaderResources(slot, 1, &source);
   Shaders::Variants::D3D11::BindRequestedResources(call.context, call.variant_stages);
   Draw::RunOriginal(call);
   call.context->PSSetShaderResources(slot, 1, &original);
   return DrawResult::Replaced;
}

DrawResult Bloom(const Call& call)
{
   if (!call.device_data->game->split_bloom)
      return DrawResult::None;
   const auto source = Input(call, 5);
   const auto split = DB::FindTexture(call.device, "so_bloom"_h);
   if (split && Size(source.Get()) == Size(split->srv.Get()))
      return DrawWithSource(call, 5, split->srv.Get(), source.Get());
   return DrawResult::None;
}

DrawResult SkipCompute(const Call& call)
{
   auto& game = *call.device_data->game;
   if (!game.smaa || !DB::HasShader(call.device, "SMAA_Blend_PS"_h))
      return DrawResult::None;
   game.skipped_compute = true;
   return DrawResult::Skip;
}

// Core writes gamma-decoded RGB and velocity length into this frame's target. The previous
// target is history only if the resolve ran last frame and neither texture was recreated.
bool DrawTemporal(const Call& call, ID3D11ShaderResourceView* source, ID3D11RenderTargetView* target, ID3D11ShaderResourceView* predication)
{
   auto& game = *call.device_data->game;
   const auto size = game.velocity_size;
   if (!game.t2x || !size.x || Size(source) != size)
      return false;
   const auto velocity = DB::FindTexture(call.device, "so_velocity"_h);
   constexpr uint64_t HISTORY[] = {"so_history_a"_h, "so_history_b"_h};
   const auto current = Texture(call, HISTORY[game.current], size, DXGI_FORMAT_R16G16B16A16_FLOAT);
   const auto previous = Texture(call, HISTORY[game.current ^ 1], size, DXGI_FORMAT_R16G16B16A16_FLOAT);
   if (!velocity || !current || !previous)
      return false;
   const auto jitter = FindRenderFrameJitter();
   float subsample = 0.f;
   if (jitter && jitter->x != 0.f)
      subsample = jitter->x < 0.f ? 1.f : 2.f;
   if (!Effects::SMAA::D3D11::Draw(call.context, source, current->rtv.Get(), {.area_texture = Effects::SMAA::AreaTexture::SharpU, .gamma_encoded = true}, nullptr, predication,
          {"SO_Weights"_h, "SO_Blend"_h, velocity->srv.Get(), subsample})) return false;

   if (!game.linear_clamp)
   {
      D3D11_SAMPLER_DESC desc{};
      desc.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
      desc.AddressU = desc.AddressV = desc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
      desc.ComparisonFunc = D3D11_COMPARISON_NEVER;
      desc.MaxAnisotropy = 1;
      if (FAILED(call.device->CreateSamplerState(&desc, &game.linear_clamp)))
         return false;
   }
   const bool valid = game.history && !previous->created && !current->created;
   ID3D11ShaderResourceView* inputs[] = {valid ? previous->srv.Get() : current->srv.Get(), velocity->srv.Get()};
   ComPtr<ID3D11ShaderResourceView> saved[2];
   call.context->PSGetShaderResources(1, 2, &saved[0]);
   call.context->PSSetShaderResources(1, 2, inputs);
   game.resolved = Draw::D3D11::DrawFullscreen(call.context, {
                                                                .shaders = {.name = "SMAA T2x Resolve", .vertex_shader = "Copy_VS"_h, .pixel_shader = "SO_Resolve"_h, .custom = {size.x, size.y}},
                                                                .source = current->srv.Get(),
                                                                .target = target,
                                                                .sampler = game.linear_clamp.Get(),
                                                             });
   ID3D11ShaderResourceView* original[] = {saved[0].Get(), saved[1].Get()};
   call.context->PSSetShaderResources(1, 2, original);
   return game.resolved;
}

DrawResult Smaa(const Call& call)
{
   auto& game = *call.device_data->game;
   if (!game.smaa)
      return DrawResult::None;
   const bool resolve = call.hashes[size_t(ShaderStage::Pixel)] == SMAA_RESOLVE_REPROJ;
   if (resolve && !game.resolved)
      return DrawResult::None;
   const auto source = Input(call, 5);
   const auto target = Target(call);
   const auto size = Size(source.Get());
   if (!size.x || size != Size(target.Get()))
      return DrawResult::None;
   if (!resolve)
   {
      ComPtr<ID3D11ShaderResourceView> predication;
      if (Size(game.depth.Get()) == size)
      {
         const auto edges = Texture(call, "so_predication"_h, size, DXGI_FORMAT_R16_FLOAT, D3D11_BIND_UNORDERED_ACCESS);
         if (edges && Dispatch(call, "SO_SMAAPredication"_h, *edges, size, {game.depth.Get()}))
            predication = edges->srv;
      }
      // SharpU keeps the triangular areas for patterns 3 and 12. Sharper text and grills, slightly softer subpixel moire.
      if (DrawTemporal(call, source.Get(), target.Get(), predication.Get()) ||
         Effects::SMAA::D3D11::Draw(call.context, source.Get(), target.Get(), {.area_texture = Effects::SMAA::AreaTexture::SharpU, .gamma_encoded = true}, nullptr, predication.Get()))
      {
         game.sharpen = true;
         return DrawResult::Replaced;
      }
   }
   // Don't resolve twice, or read stale weights if Core's blend failed after skipping the game's compute passes.
   if ((resolve || game.skipped_compute) && Draw::D3D11::Copy(call.context, source.Get(), target.Get()))
      return DrawResult::Replaced;
   return DrawResult::None;
}

bool OnBackBuffer(const Call& call)
{
   const auto buffer = call.device_data->game->back_buffer;
   return buffer && Resource(Target(call).Get()).Get() == Resources::Mirrors::GetEffectiveResource(buffer);
}

DrawResult Composite(const Call& call)
{
   auto& game = *call.device_data->game;
   const bool copy = call.hashes[size_t(ShaderStage::Pixel)] == COPY_BUFFER;
   // Never AutoHDR a video drawn into a UI texture. Hide Gameplay UI also leaves full-screen movies alone.
   game.swapchain_target = (!copy || call.device_data->HasPass(PassMarker::MainPostProcessing)) && OnBackBuffer(call);
   if (!copy || !game.swapchain_target || !game.sharpen)
      return DrawResult::None;
   const float sharpness = Settings::Get<float>("RCASSharpness");
   if (sharpness <= 0.f)
      return DrawResult::None;
   const auto source = Input(call, 6);
   if (!source)
      return DrawResult::None;
   D3D11_SHADER_RESOURCE_VIEW_DESC desc;
   source->GetDesc(&desc);
   if (desc.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D)
      return DrawResult::None;
   const auto result = Texture(call, "so_rcas"_h, Size(source.Get()), desc.Format);
   if (result && Effects::RCAS::D3D11::Draw(call.context, source.Get(), result->rtv.Get(), sharpness))
      return DrawWithSource(call, 6, result->srv.Get(), source.Get());
   return DrawResult::None;
}

DrawResult HideUI(const Call& call)
{
   if (call.draw && call.device_data->game->hide_ui && call.device_data->HasPass(PassMarker::MainPostProcessing) && OnBackBuffer(call))
      return DrawResult::Skip;
   return DrawResult::None;
}

using Resources::LumaCBuffers::cb_luma_global_settings;
using Settings::Range;
using Settings::Setting;
using Settings::Sources::Binding;

const Setting SETTINGS[] = {
   {
      .key = "SMAAEnable",
      .label = "SMAA Enable",
      .tooltip = "Replaces the game's SMAA with Luma's (sharper, more complete edges; works with the game's Anti-Aliasing setting on or off; not used with DLSS/FSR).",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .default_value = true,
      .live = true,
   },
   {
      .key = "SMAAT2x",
      .label = "SMAA T2x",
      .tooltip = "Smoother edges and less shimmering, by blending each frame with the previous one.\nCan look slightly softer in motion. Not used with DLSS/FSR.",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .default_value = false,
      .live = true,
   },
   {
      .key = "RCASSharpness",
      .label = "RCAS Sharpness",
      .tooltip = "Sharpening applied on top of anti-aliasing (0 = off).",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .default_value = 0.f,
      .range = Range{0.f, 1.f},
      .live = true,
   },
   {
      .key = "HDRTonemap",
      .label = "HDR Tonemap",
      .tooltip = "Disable to compare with the vanilla SDR curve.",
      .category = "Grade",
      .game_table = "Grade",
      .default_value = true,
      .source = Binding{&cb_luma_global_settings.GameSettings.HDRTonemap},
      .live = true,
   },
   {
      .key = "Exposure",
      .label = "Exposure",
      .tooltip = "Overall image brightness (1 = vanilla).",
      .category = "Grade",
      .game_table = "Grade",
      .default_value = 1.f,
      .range = Range{0.f, 2.f},
      .source = Binding{&cb_luma_global_settings.GameSettings.Exposure},
      .live = true,
   },
   {
      .key = "Contrast",
      .label = "Contrast",
      .tooltip = "Overall image contrast, HDR only (1 = vanilla).",
      .category = "Grade",
      .game_table = "Grade",
      .default_value = 1.f,
      .range = Range{0.f, 2.f},
      .source = Binding{&cb_luma_global_settings.GameSettings.Contrast},
      .live = true,
   },
   {
      .key = "Saturation",
      .label = "Saturation",
      .tooltip = "Color saturation, HDR only (1 = vanilla).",
      .category = "Grade",
      .game_table = "Grade",
      .default_value = 1.f,
      .range = Range{0.f, 2.f},
      .source = Binding{&cb_luma_global_settings.GameSettings.Saturation},
      .live = true,
   },
   {
      .key = "ColorGradingIntensity",
      .label = "Color Grading Intensity",
      .tooltip = "Strength of the game's own color grading (1 = vanilla, 0 = neutral).",
      .category = "Grade",
      .game_table = "Grade",
      .default_value = 1.f,
      .range = Range{0.f, 1.f},
      .source = Binding{&cb_luma_global_settings.GameSettings.ColorGradingIntensity},
      .live = true,
   },
   {
      .key = "BloomIntensity",
      .label = "Bloom Intensity",
      .tooltip = "Bloom strength (1 = vanilla, 0 = none).",
      .category = "Bloom",
      .game_table = "Bloom",
      .default_value = 1.f,
      .range = Range{0.f, 2.f},
      .source = Binding{&cb_luma_global_settings.GameSettings.BloomIntensity},
      .live = true,
   },
   {
      .key = "FilmGrainIntensity",
      .label = "Film Grain Intensity",
      .tooltip = "Scales the game's film grain (1 = vanilla, 0 = off).",
      .category = "Effects",
      .game_table = "Effects",
      .default_value = 1.f,
      .range = Range{0.f, 2.f},
      .source = Binding{&cb_luma_global_settings.GameSettings.FilmGrainIntensity},
      .live = true,
   },
   {
      .key = "VideoAutoHDREnable",
      .label = "Video AutoHDR",
      .tooltip = "Adds HDR highlights to pre-rendered videos (HDR only).",
      .category = "Effects",
      .game_table = "Effects",
      .default_value = true,
      .source = Binding{&cb_luma_global_settings.GameSettings.VideoAutoHDREnable},
      .live = true,
   },
   {
      .key = "VideoAutoHDRBoost",
      .label = "Video HDR Boost",
      .tooltip = "Video highlight strength (0 = off).",
      .category = "Effects",
      .game_table = "Effects",
      .default_value = 0.5f,
      .range = Range{0.f, 1.f},
      .source = Binding{&cb_luma_global_settings.GameSettings.VideoAutoHDRBoost},
      .live = true,
   },
   {
      .key = "Dithering",
      .label = "Dithering",
      .tooltip = "Reduces gradient banding.",
      .category = "Effects",
      .game_table = "Effects",
      .default_value = true,
      .source = Binding{&cb_luma_global_settings.GameSettings.Dithering},
      .live = true,
   },
   {
      .key = "HideGameplayUI",
      .label = "Hide Gameplay UI",
      .tooltip = "Hide Scaleform menus, prompts and HUD until restart.",
      .category = "UI",
      .game_table = "UI",
      .default_value = false,
      .live = true,
      .save_value = [](const Setting&, const Settings::Value&) -> Settings::Value { return false; },
   },
   {
      .key = "FixCorruptedSaveWarning",
      .label = "Fix Corrupted Save Warning",
      .tooltip = "Stops the \"corrupted save\" warning at every start (caused by Steam Cloud's sync file in the save folder).",
      .category = "Fixes",
      .game_table = "Fixes",
      .default_value = true,
      .live = true,
   },
};

bool CanOverrideAA()
{
   return jitter_original && frame_params_original;
}

bool ReplacesSmaa()
{
   return CanOverrideAA() && SR::IsActive();
}

std::optional<std::string> SmaaDisabled()
{
   if (ReplacesSmaa())
      return "Super Resolution replaces SMAA.";
   return {};
}

std::optional<std::string> RequiresHooks()
{
   if (!CanOverrideAA())
      return "Requires the supported Steam executable.";
   return {};
}

std::optional<std::string> T2xDisabled()
{
   if (!Settings::Get<bool>("SMAAEnable"))
      return "Enable SMAA first.";
   if (auto reason = RequiresHooks())
      return reason;
   return SmaaDisabled();
}

std::optional<std::string> RcasDisabled()
{
   if (!Settings::Get<bool>("SMAAEnable") && !ReplacesSmaa())
      return "Enable SMAA or Super Resolution first.";
   return {};
}

std::optional<std::string> VideoBoostDisabled()
{
   if (!Settings::Get<bool>("VideoAutoHDREnable"))
      return "Enable Video AutoHDR first.";
   return {};
}

const Settings::Compatibility::Rule RULES[] = {
   {.id = "so_smaa", .setting = "SMAAEnable", .check = SmaaDisabled},
   {.id = "so_t2x", .setting = "SMAAT2x", .check = T2xDisabled},
   {.id = "so_rcas", .setting = "RCASSharpness", .check = RcasDisabled},
   {.id = "so_video", .setting = "VideoAutoHDRBoost", .check = VideoBoostDisabled},
   {.id = "so_sr", .setting = SR::Keys::SR_PROVIDER.key, .check = RequiresHooks},
};

void UpdateInstanceData(CB::LumaInstanceData& data, const Game::GameDeviceData* game, const Resolutions&)
{
   data.GameData.SwapchainTarget = game && game->swapchain_target ? 1.f : 0.f;
}

constexpr uint32_t VELOCITY[] = {CAMERA_VELOCITY, OBJECT_VELOCITY};
constexpr uint32_t POST[] = {MOTION_BLUR_DOWNSAMPLE_COLOR, TEX, OCCL_COVER_DROPOUTS};
constexpr uint32_t EXPOSURE[] = {AVERAGE_LUM_ACCUM};
constexpr uint32_t BLOOM[] = {BRIGHT_PASS_OPAQUE, BRIGHT_PASS_ALPHA};
constexpr uint32_t SMAA_COMPUTE[] = {SMAA_FIND_EDGES, SMAA_COMPUTE_WEIGHTS};
constexpr uint32_t SMAA_BLEND[] = {SMAA_APPLY_BLEND, SMAA_RESOLVE_REPROJ};
constexpr uint32_t COPY[] = {COPY_BUFFER};
constexpr std::string_view CREDITS[] = {"DristoforColumb", "RenoDX (HDR tonemap method)", "SMAA (Iryoku)", "AMD FidelityFX", "NVIDIA NGX", "Intel XeSS"};
constexpr Game::Link LINKS[] = {{"Support DristoforColumb", "https://ko-fi.com/dristoforcolumb"}, {"HDR Den Discord", "https://discord.gg/J9fM3EVuEZ"}, {"GitHub", "https://github.com/Filoppi/Luma-Framework"}};
} // namespace

void Luma::Game::Init()
{
   SetInfo({.version = "2.0.0", .description = "Sunset Overdrive HDR, native-resolution anti-aliasing and post-processing controls.", .credits = CREDITS, .links = LINKS});
   Settings::Register(SETTINGS);
   Settings::Compatibility::Register(RULES);
   Settings::SetDefault(Display::Keys::LINK_OS_WHITE_LEVEL, false);
   // Preset K for DLAA. L and M crush hues here.
   Settings::SetDefault(Effects::SR::Keys::SR_DLSS_PRESET, Settings::EnumIndex{4});
   Shaders::Files::AddCustom({.name = "SO_Weights", .file = "Luma_SO_T2x.hlsl", .target = "ps_5_0", .entry = "smaa_blending_weight_calculation_ps"});
   Shaders::Files::AddCustom({.name = "SO_Blend", .file = "Luma_SO_T2x.hlsl", .target = "ps_5_0", .entry = "smaa_neighborhood_blending_ps"});
   Shaders::Files::AddCustom({.name = "SO_Resolve", .file = "Luma_SO_T2x.hlsl", .target = "ps_5_0", .entry = "resolve"});
   SetOptions({
      .cbuffers = {.settings_slot = 13, .data_slot = 12, .update_luma_instance_data = UpdateInstanceData},
      .smaa = true,
      .samplers = {.upgrade = true},
      .swapchain = {.mode = Display::Swapchain::Mode::Mirror, .hdr_output = Display::Swapchain::OutputMode::ScRgb, .borderless = true},
      .composition = {.post_process_space = 0, .early_display_encoding = false, .vanilla_encoding = 0, .gamma_correction = 1, .ui_draw_type = 2},
      .sr = {.enable = true, .hdr = true, .inverted_depth = true, .mvs_jittered = false, .auto_exposure = true},
      .device_data = GameDeviceDataType::Of<GameDeviceData>(),
      .supported_apis = {Api::D3D11},
   });
   // Scene and bloom are already float. The tonemap writes R10G10B10A2 and the scene copy
   // lands on the RGBA8 swapchain. Render resolution is independent of the window.
   using Resources::Upgrade::SizeFilters;
   Resources::Upgrade::SetRules({.formats = {DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_FORMAT_R10G10B10A2_TYPELESS, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_TYPELESS},
      .size_filters = SizeFilters::SwapchainResolution | SizeFilters::CustomAspectRatio});
   for (const auto name : {"so_velocity", "so_opaque", "so_reactive", "so_exposure", "so_output", "so_bloom", "so_predication", "so_rcas", "so_history_a", "so_history_b"})
      Resources::Database::RegisterRuntimeTexture(name);
   SetEvents(Events{.on_init_device = OnInitDevice, .on_init_swapchain = OnInitSwapchain, .on_present = OnPresent});
   SetEvents(D3D11::Events{
      .on_shader_draw = {
         {VELOCITY, Velocity},
         {TONEMAP, Post},
         {POST, Post},
         {EXPOSURE, TrackExposure},
         {BLOOM, Bloom},
         {SMAA_COMPUTE, SkipCompute},
         {SMAA_BLEND, Smaa},
         {VIDEO, Composite},
         {COPY, Composite},
      },
      .on_draw_or_dispatch = HideUI,
   });
#if DEVELOPMENT
   // Offline map of the exe-embedded engine shaders, for traces and the DevKit
   static constexpr std::pair<uint32_t, std::string_view> NAMES[] = {
      {0x92D51420, "ToneMap"},
      {0x7880CCF1, "ToneMap (Bloom)"},
      {0x86EE37B6, "ToneMap (LUT)"},
      {0xC291251A, "ToneMap (Bloom LUT)"},
      {0xE4EAD75E, "ToneMap (Grain)"},
      {0x6619803F, "ToneMap (Bloom Grain)"},
      {0x2A6A872A, "ToneMap (LUT Grain)"},
      {0xEE7FB6CC, "ToneMap (Bloom LUT Grain)"},
      {0x58E6385C, "ToneMap (Vignette)"},
      {0x633A5894, "ToneMap (Bloom Vignette)"},
      {0xD6B7231C, "ToneMap (LUT Vignette)"},
      {0xE3E7DD84, "ToneMap (Bloom LUT Vignette)"},
      {0x980ACE18, "ToneMap (Grain Vignette)"},
      {0x2F20FD47, "ToneMap (Bloom Grain Vignette)"},
      {0x902D30F9, "ToneMap (LUT Grain Vignette)"},
      {0xB2BBC089, "ToneMap (Bloom LUT Grain Vignette)"},
      {COPY_BUFFER, "Copy Buffer (post tonemap)"},
      {0x2EB348CF, "Bright Pass"},
      {BRIGHT_PASS_OPAQUE, "Bright Pass Opaque"},
      {BRIGHT_PASS_ALPHA, "Bright Pass Alpha"},
      {0xE2230CBF, "Bloom Blur Down"},
      {0x52300544, "Bloom Blur Up"},
      {AVERAGE_LUM_ACCUM, "Average Lum Accumulate"},
      {0x33A2F37D, "Average Lum Finalize"},
      {SMAA_FIND_EDGES, "SMAA Find Edges"},
      {SMAA_COMPUTE_WEIGHTS, "SMAA Compute Weights"},
      {SMAA_APPLY_BLEND, "SMAA Neighborhood Blend"},
      {SMAA_RESOLVE_REPROJ, "SMAA T2x Resolve Reproject"},
      {CAMERA_VELOCITY, "Linear Depth + Camera Velocity"},
      {OBJECT_VELOCITY, "Object Velocity"},
      {0xD665B34D, "Motion Blur Pack Velocity"},
      {0xFCE207A5, "Motion Blur Apply"},
      {MOTION_BLUR_DOWNSAMPLE_COLOR, "Motion Blur Downsample Color"},
      {TEX, "Tex (copy)"},
      {0xA5ADD0FE, "Apply Light Linked List (deferred lighting)"},
      {0x172FF9A3, "SSAO Depth Downsample"},
      {0x7770B550, "SSAO Generate"},
      {0xA1CCFEC8, "SSAO Generate Interleaved"},
      {0xF70ADA39, "SSAO Blur Combine"},
      {0x4750F817, "SSAO Upsample"},
      {0x6854DB47, "SSAO Upsample Combine"},
      {0xFEB8BC17, "DoF Downsample Far"},
      {0x575FE7DF, "DoF Downsample Near"},
      {0x1C679396, "DoF Downsample Neighborhood Near"},
      {0x2D574464, "DoF Gather Neighborhood Near"},
      {0xBA698E9E, "DoF Generate Far"},
      {0x81F5F129, "DoF Generate Near"},
      {0x80649033, "Video YCbCr"},
      {0x0FA626B3, "Video NV12"},
      {0x11DDCB3A, "Video YCbCrA"},
      {0x26F1A4C4, "Quantize Color Buffer"},
   };
   for (const auto& [hash, name] : NAMES)
   {
      Shaders::Database::SetDebugName(name, {&hash, 1});
   }
#endif
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID reserved)
{
   return Luma::DllMain(module, reason, reserved);
}
