#include "Luma.hpp"
#include "Display/DXGI/DXGISwapchain.hpp"
#include "Effects/RCAS/D3D11/D3D11Rcas.hpp"
#include "Effects/SuperResolution/D3D11/D3D11SuperResolution.hpp"
#include "Effects/SMAA/D3D11/D3D11Smaa.hpp"
#include "Effects/XeGTAO/D3D11/D3D11XeGTAO.hpp"
#include "System/MemoryScan.hpp"
#include "Shaders/D3D11/D3D11Variants.hpp"

#include <safetyhook.hpp>
#include <cmath>
#include <mutex>
#include <wrl/client.h>

using namespace Luma;
using Microsoft::WRL::ComPtr;

struct Luma::Game::GameDeviceData
{
   ComPtr<ID3D11ShaderResourceView> depth;
   bool swapchain_target = false;
   bool ssao = false;
   bool temporal = false;
   bool resolved = false;
   bool reset = true;
   uint32_t frame = 0;
};

namespace {
using Game::DrawResult;
using Game::D3D11::Call;
using Math::uint2;
namespace DB = Resources::Database;
namespace SR = Effects::SR;

// SRTTR.exe code and data the jitter patches and SR use. The Steam (PE TimeDateStamp 0x60EE85F4), GOG (0x608DDEF7) and Epic (0x617A5EF9) builds
// have the same camera projection build function (see "CameraBuildDetour()") at different addresses, so it's found by signature and everything else
// is an offset into it or the target of one of its RIP relative operands. "0x14..." addresses in comments are from the Steam build.
struct GameAddresses
{
   uint8_t* camera_build = nullptr;
   uint8_t* jitter_pattern_8x = nullptr;
   uint8_t* jitter_index_mask_high_bytes[2] = {};
   int32_t* jitter_mode = nullptr;
};

// The head of the Halton lookup that replaces the 8x jitter pattern code (see "InstallHaltonJitterPattern()"): mov eax, [rsi+0x59C];
// and eax, 15; lea rdx, [rip+0x10]
constexpr uint8_t halton_stub_prefix[] = {0x8B, 0x86, 0x9C, 0x05, 0x00, 0x00, 0x83, 0xE0, 0x0F, 0x48, 0x8D, 0x15, 0x10, 0x00, 0x00, 0x00};

// All null for an unknown build; only scanned once
const GameAddresses& GetGameAddresses()
{
   static const GameAddresses addresses = []() {
      GameAddresses result;
      // mov rax, rsp; push rbx; push rbp; push rsi; push rdi; sub rsp, 0xA8; mov edx, [rip+?]; lea rdi, [rip+?];
      // movaps [rax-0x38], xmm6; mov rsi, rcx; movaps [rax-0x48], xmm7; movaps [rax-0x58], xmm8
      // clang-format off
         constexpr std::array<System::Memory::BytePattern, 43> camera_build_pattern = {{
            0x48, 0x8B, 0xC4, 0x53, 0x55, 0x56, 0x57, 0x48, 0x81, 0xEC, 0xA8, 0x00, 0x00, 0x00, 0x8B, 0x15, System::Memory::ANY, System::Memory::ANY, System::Memory::ANY, System::Memory::ANY, 0x48, 0x8D,
            0x3D, System::Memory::ANY, System::Memory::ANY, System::Memory::ANY, System::Memory::ANY, 0x0F, 0x29, 0x70, 0xC8, 0x48, 0x8B, 0xF1, 0x0F, 0x29, 0x78, 0xB8, 0x44, 0x0F, 0x29, 0x40, 0xA8
         }};
      // clang-format on
      const std::vector<std::byte*> matches = System::Memory::ScanModuleForPattern(camera_build_pattern);
      if (matches.size() != 1)
         return result;
      uint8_t* function = reinterpret_cast<uint8_t*>(matches[0]);
      if (function[0x11B] != 0xE8 || function[0x128] != 0x83 || function[0x129] != 0x3D || function[0x12E] != 0xFF || function[0x146] != 0x8B || function[0x147] != 0x0D)
         return result;
      // The 8x pattern block: mov eax, [rsi+0x59C]; and eax, 0x80000007 ... ja (+0x17) to the shared scaling code, or the Halton lookup a
      // previous load of the addon in this process installed there
      constexpr uint8_t jitter_pattern_8x_start[] = {0x8B, 0x86, 0x9C, 0x05, 0x00, 0x00, 0x25, 0x07, 0x00, 0x00, 0x80};
      uint8_t* jitter_pattern_8x = function + 0x175;
      const bool jitter_pattern_8x_original = std::memcmp(jitter_pattern_8x, jitter_pattern_8x_start, sizeof(jitter_pattern_8x_start)) == 0 && jitter_pattern_8x[0x17] == 0x0F && jitter_pattern_8x[0x18] == 0x87;
      if (!jitter_pattern_8x_original && std::memcmp(jitter_pattern_8x, halton_stub_prefix, sizeof(halton_stub_prefix)) != 0)
         return result;
      // The 2x and 4x mask high bytes, 0x00 if a previous load of the addon already patched them
      uint8_t* jitter_index_mask_high_bytes[] = {function + 0x2C6, function + 0x252};
      for (const uint8_t* byte : jitter_index_mask_high_bytes)
      {
         if (*byte != 0x80 && *byte != 0x00)
            return result;
      }
      // Target of the rel32 at "offset", in an instruction that has "trailing_bytes" after it
      const auto rip_target = [function](size_t offset, size_t trailing_bytes) { return function + offset + sizeof(int32_t) + trailing_bytes + *reinterpret_cast<const int32_t*>(function + offset); };
      result.camera_build = function;
      result.jitter_pattern_8x = jitter_pattern_8x;
      std::copy(std::begin(jitter_index_mask_high_bytes), std::end(jitter_index_mask_high_bytes), result.jitter_index_mask_high_bytes);
      result.jitter_mode = reinterpret_cast<int32_t*>(rip_target(0x148, 0));
      return result;
   }();
   return addresses;
}

// TAA jitter pattern (int, .data, static 1): 0 none, 1 D3D 2x MSAA, 2 4x, 3 8x (switch at 0x14089B886, indexed by the camera's +0x59C counter).
// The counter starts near -2^24, and the pattern index is taken with a signed modulo ("and reg, 0x8000000N" + sign fixup), so the index is 0 or
// negative and only entry 0 of each pattern is ever used, once per pattern length (every other frame for the vanilla 2x pattern).
constexpr int32_t vanilla_jitter_mode = 1;
constexpr int32_t halton_jitter_mode = 3; // SR, see "InstallHaltonJitterPattern()"

// "Fix Native TAA Jitter": clearing the sign bit of the 2x and 4x masks (their high bytes, 0x14089BA06 and 0x14089B992) makes the index "counter & N",
// so every offset of the pattern cycles. The game's TAA is tuned for its 2x pattern: the 8x Halton one of SR makes it flicker.
// Cheap when the bytes already match, so it can run every frame
void SetJitterIndexFix(bool enable)
{
   const uint8_t mask_high_byte = (enable ? 0x00 : 0x80);
   for (uint8_t* byte : GetGameAddresses().jitter_index_mask_high_bytes)
   {
      if (byte && *byte != mask_high_byte)
      {
         System::Memory::PatchMemory(byte, &mask_high_byte, 1);
      }
   }
}

// The 8x pattern code (only reached in jitter mode 3, from 0x14089B8B5 up to the 4x one at 0x14089B987) is replaced with a Halton (2, 3) table lookup,
// indexed by the camera counter (& 15, which is fine for its negative values), then jumps to the shared code that scales the offset by 0.125 / resolution.
// Offsets are in 1/16 pixels like the game's patterns (x right, y up). SR reads the resulting projection jitter back from the camera.
constexpr size_t jitter_pattern_8x_size = 0xD2;

// Installed once, while the game still uses the 2x pattern, as the other camera thread might run the 8x one
bool InstallHaltonJitterPattern()
{
   uint8_t* block = GetGameAddresses().jitter_pattern_8x;
   // Already installed by a previous load of the addon in this process: the "ja" operand read below is table data by now
   if (!block) return false;
   if (std::memcmp(block, halton_stub_prefix, sizeof(halton_stub_prefix)) == 0) return true;
   std::array<uint8_t, jitter_pattern_8x_size> bytes;
   std::memcpy(bytes.data(), block, jitter_pattern_8x_size); // The rest of the block stays original
   // clang-format off
      constexpr uint8_t code[] = {
         0x8B, 0x86, 0x9C, 0x05, 0x00, 0x00, // mov eax, [rsi+0x59C]
         0x83, 0xE0, 0x0F,                   // and eax, 15
         0x48, 0x8D, 0x15, 0x10, 0x00, 0x00, 0x00, // lea rdx, [rip+0x10] (the table, right after this code)
         0xF3, 0x0F, 0x10, 0x0C, 0xC2,       // movss xmm1, [rdx+rax*8] (x)
         0xF3, 0x0F, 0x10, 0x74, 0xC2, 0x04, // movss xmm6, [rdx+rax*8+4] (y)
         0xE9, 0x00, 0x00, 0x00, 0x00,       // jmp to the block's "ja" target (0x14089BA3B), set below
      };
   // clang-format on
   static_assert(std::equal(std::begin(halton_stub_prefix), std::end(halton_stub_prefix), std::begin(code)));
   std::memcpy(bytes.data(), code, sizeof(code));
   const uint8_t* ja_target = block + 0x1D + *reinterpret_cast<const int32_t*>(block + 0x19);
   const int32_t jmp_offset = static_cast<int32_t>(ja_target - (block + sizeof(code)));
   std::memcpy(bytes.data() + sizeof(code) - sizeof(jmp_offset), &jmp_offset, sizeof(jmp_offset));
   for (unsigned int i = 0; i < 16; i++)
   {
      const unsigned int phase = i % SR::GetDefaultJitterPhases();
      const float offset[2] = {SR::HaltonSequence(phase, 2) * 16.f, SR::HaltonSequence(phase, 3) * -16.f};
      std::memcpy(bytes.data() + sizeof(code) + i * sizeof(offset), offset, sizeof(offset));
   }
   return System::Memory::PatchMemory(block, bytes.data(), jitter_pattern_8x_size);
}

// Camera projection build (camera in rcx), called many times per frame on the thread that also issues the frame's draws.
// It writes the projection at camera+0xE0 (row major): row 1 y scale (cot(fov_y/2)) at +0xF4, row 2 jitter (NDC) at +0x100/+0x104.
// Near and far are at +0x530/+0x534. The jitter pattern index is the camera's +0x59C counter.
// Only jitters if TAA passes the gate (0x140908A90) and [0x1411DCF40] == -1.
using CameraBuildFunc = uint64_t (*)(uint8_t* camera, void* rdx, void* r8, void* r9);
CameraBuildFunc camera_build_original = nullptr;

// The values of the last camera built on this thread, copied right after the build so the camera can't be read after being freed
struct CameraData
{
   float jitter_x = 0.f; // NDC
   float jitter_y = 0.f; // NDC
   float projection_x_scale = 0.f;
   float projection_y_scale = 0.f;
   float near_plane = 0.f;
   float far_plane = 0.f;
   bool valid = false;
};

thread_local CameraData last_built_camera;

uint64_t CameraBuildDetour(uint8_t* camera, void* rdx, void* r8, void* r9)
{
   const uint64_t result = camera_build_original(camera, rdx, r8, r9);
   last_built_camera.jitter_x = *reinterpret_cast<const float*>(camera + 0x100);
   last_built_camera.jitter_y = *reinterpret_cast<const float*>(camera + 0x104);
   last_built_camera.projection_x_scale = *reinterpret_cast<const float*>(camera + 0xE0);
   last_built_camera.projection_y_scale = *reinterpret_cast<const float*>(camera + 0xF4);
   last_built_camera.near_plane = *reinterpret_cast<const float*>(camera + 0x530);
   last_built_camera.far_plane = *reinterpret_cast<const float*>(camera + 0x534);
   last_built_camera.valid = true;

   return result;
}

safetyhook::InlineHook camera_hook;
bool halton_installed = false;

void OnInitDevice(DeviceData&)
{
   static std::once_flag once;
   std::call_once(once, [] {
      const auto& addresses = GetGameAddresses();
      if (!addresses.camera_build) return;
      auto hook = safetyhook::InlineHook::create(addresses.camera_build, &CameraBuildDetour, safetyhook::InlineHook::StartDisabled);
      if (!hook) return;
      camera_hook = std::move(*hook);
      camera_build_original = camera_hook.original<CameraBuildFunc>();
      if (!camera_hook.enable())
      {
         camera_hook.reset();
         camera_build_original = nullptr;
         return;
      }
      halton_installed = InstallHaltonJitterPattern();
   });
}

void OnDestroyDevice(DeviceData&)
{
   if (auto mode = GetGameAddresses().jitter_mode)
      *mode = vanilla_jitter_mode;
   SetJitterIndexFix(false);
}

void OnPresent(DeviceData& data, IDXGISwapChain*)
{
   const bool enabled = Settings::IsEnabled();
   SetJitterIndexFix(enabled && Settings::Get<bool>("FixNativeTAAJitter"));
   if (auto mode = GetGameAddresses().jitter_mode; mode && halton_installed)
      *mode = enabled && SR::IsActive() ? halton_jitter_mode : vanilla_jitter_mode;
   auto& game = *data.game;
   game.reset = !std::exchange(game.resolved, false);
   game.temporal = data.HasPass(PassMarker::Taa);
   game.depth.Reset();
   game.ssao = false;
   ++game.frame;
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
   call.context->CSSetUnorderedAccessViews(0, 1, &output.uav, nullptr);
   call.context->CSSetShaderResources(0, UINT(inputs.size()), inputs.begin());
   call.context->Dispatch((size.x + 7) / 8, (size.y + 7) / 8, 1);
   Draw::D3D11::Restore(call.context, stack);
   return true;
}

DrawResult DrawWithSource(const Call& call, UINT slot, ID3D11ShaderResourceView* source, ID3D11ShaderResourceView* original)
{
   call.context->PSSetShaderResources(slot, 1, &source);
   Shaders::Variants::D3D11::BindRequestedResources(call.context, call.variant_stages);
   Draw::RunOriginal(call);
   call.context->PSSetShaderResources(slot, 1, &original);
   return DrawResult::Replaced;
}

DrawResult Ambient(const Call& call)
{
   auto& game = *call.device_data->game;
   game.depth = Input(call, 0);
   const auto& camera = last_built_camera;
   if (call.context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE || !game.ssao || !Settings::Get<bool>("XeGTAOEnable") || !game.depth || !camera.valid || camera.projection_y_scale <= 0 || camera.projection_x_scale <= 0)
      return DrawResult::None;

   const auto normals = Input(call, 1);
   const auto ssao = Input(call, 2);
   const auto size = Size(game.depth.Get());
   if (!normals || !ssao || size.x < 16 || size.y < 16 || size != Size(normals.Get()) || size != Size(ssao.Get()))
      return DrawResult::None;
   const auto decoded = Texture(call, "sr3_normals"_h, size, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_UNORDERED_ACCESS);
   const auto ao = Texture(call, "sr3_ao"_h, size, DXGI_FORMAT_R8_UNORM, D3D11_BIND_UNORDERED_ACCESS);
   if (!decoded || !ao || !Dispatch(call, "Luma_SRTTR_Normals"_h, *decoded, size, {normals.Get()}))
      return DrawResult::None;

   // Ambient reconstructs view.xy = (ndc - projection jitter) * viewZ / (P._11, P._22).
   // Keep vanilla SSAO available if a shader reload or a missing camera prevents replacement.
   const float x = camera.projection_x_scale, y = camera.projection_y_scale;
   const Effects::XeGTAO::Params params{
      .width = size.x,
      .height = size.y,
      .ndc_to_view_mul = {2.f / x, -2.f / y},
      .ndc_to_view_add = {(-1.f - camera.jitter_x) / x, (1.f - camera.jitter_y) / y},
      .clip_near = camera.near_plane,
      .clip_far = camera.far_plane,
      .effect_radius = 0.4f,
      .final_value_power = 1.4f,
      .quality = static_cast<Effects::XeGTAO::Quality>(Settings::Get<Settings::EnumIndex>("XeGTAOQuality").value),
      .noise_index = game.temporal ? game.frame : 0,
   };
   if (Effects::XeGTAO::D3D11::Draw(call.context, game.depth.Get(), ao->uav, params, decoded->srv))
      return DrawWithSource(call, 2, ao->srv, ssao.Get());
   return DrawResult::None;
}

DrawResult Fxaa(const Call& call)
{
   if (!Settings::Get<bool>("SMAAEnable")) return DrawResult::None;
   const auto source = Input(call, 0);
   const auto target = Target(call);
   const auto size = Size(source.Get());
   if (!source || !target || !size.x || !size.y || size != Size(target.Get())) return DrawResult::None;
   ID3D11ShaderResourceView* edges = nullptr;
   const auto& depth = call.device_data->game->depth;
   if (depth && Size(depth.Get()) == size)
   {
      const auto mask = Texture(call, "sr3_edges"_h, size, DXGI_FORMAT_R8_UNORM, D3D11_BIND_UNORDERED_ACCESS);
      if (mask && Dispatch(call, "Luma_SRTTR_SMAAPredication"_h, *mask, size, {depth.Get()}))
         edges = mask->srv;
   }
   // Edge detection operates on gamma code, neighborhood blending filters in linear light.
   const Effects::SMAA::Options options{.area_texture = Effects::SMAA::AreaTexture::SharpU, .gamma_encoded = true};
   return Effects::SMAA::D3D11::Draw(call.context, source.Get(), target.Get(), options, nullptr, edges) ? DrawResult::Replaced : DrawResult::None;
}

DrawResult Compose(const Call& call)
{
   const float sharpness = Settings::Get<float>("RCASSharpness");
   if (sharpness <= 0.f)
      return DrawResult::None;
   const auto source = Input(call, 0);
   if (!source)
      return DrawResult::None;
   D3D11_SHADER_RESOURCE_VIEW_DESC desc;
   source->GetDesc(&desc);
   if (desc.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D)
      return DrawResult::None;
   const auto result = Texture(call, "sr3_rcas"_h, Size(source.Get()), desc.Format);
   if (result && Effects::RCAS::D3D11::Draw(call.context, source.Get(), result->rtv, sharpness))
      return DrawWithSource(call, 0, result->srv, source.Get());
   return DrawResult::None;
}

DrawResult Taa(const Call& call)
{
   call.device_data->MarkPass(PassMarker::Taa);
   const auto& c = last_built_camera;
   const auto mode = GetGameAddresses().jitter_mode;
   if (!SR::IsActive() || !c.valid || !mode || *mode != halton_jitter_mode || call.context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE || !DB::HasShader(call.device, "Luma_SRTTR_SRInputs"_h))
      return DrawResult::None;

   ComPtr<ID3D11ShaderResourceView> color, depth, motion;
   ComPtr<ID3D11UnorderedAccessView> target;
   call.context->CSGetShaderResources(0, 1, &color);
   call.context->CSGetShaderResources(1, 1, &depth);
   call.context->CSGetShaderResources(3, 1, &motion);
   call.context->CSGetUnorderedAccessViews(0, 1, &target);
   const auto size = Size(target.Get());
   if (!target || !size.x || !size.y || Size(color.Get()) != size || Size(depth.Get()) != size || Size(motion.Get()) != size)
      return DrawResult::None;

   const auto provider = SR::GetActiveType(call.device);
   // RT3 is R16G16_UNORM (1/257 pixel steps). fp16 preserves that precision up to eight pixels of motion.
   const auto vectors = Texture(call, "sr3_velocity"_h, size, DXGI_FORMAT_R16G16_FLOAT, D3D11_BIND_UNORDERED_ACCESS);
   // FSR 3 has no D24S8 input. FSR 4 handles the conversion in Core.
   const bool copy_depth = provider == SR::Type::Fsr3;
   const auto depth_copy = copy_depth ? Texture(call, "sr3_depth"_h, size, DXGI_FORMAT_R32_FLOAT, D3D11_BIND_UNORDERED_ACCESS) : std::nullopt;
   const auto exposure = provider == SR::Type::Fsr4 ? Texture(call, "sr3_exposure"_h, {1, 1}, DXGI_FORMAT_R32_FLOAT, D3D11_BIND_UNORDERED_ACCESS) : std::nullopt;
   D3D11_UNORDERED_ACCESS_VIEW_DESC desc;
   target->GetDesc(&desc);
   // Use a stable output even when the game alternates its TAA targets (DLSS Best Practices OUT-4).
   const auto output = Texture(call, "sr3_output"_h, size, desc.Format, D3D11_BIND_UNORDERED_ACCESS);
   if (!vectors || (copy_depth && !depth_copy) || (provider == SR::Type::Fsr4 && !exposure) || !output) return DrawResult::None;

   // TAA_PARAMS stays at b10, including its original D3D11.1 constant buffer range.
   Draw::D3D11::StateStack stack{.mask = Draw::COMPUTE};
   Draw::D3D11::Save(call.context, stack);
   DB::BindShader(call.context, "Luma_SRTTR_SRInputs"_h);
   ID3D11UnorderedAccessView* uavs[] = {vectors->uav, depth_copy ? depth_copy->uav : nullptr};
   call.context->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
   call.context->Dispatch((size.x + 7) / 8, (size.y + 7) / 8, 1);
   ID3D11UnorderedAccessView* empty[2]{};
   call.context->CSSetUnorderedAccessViews(0, 2, empty, nullptr);

   DB::TagResource(call.context, DB::Scene::DEPTH, depth_copy ? depth_copy->resource : Resource(depth.Get()).Get());
   DB::TagResource(call.context, DB::Scene::MOTION_VECTORS, vectors->resource);
   DB::TagResource(call.context, DB::Sr::COLOR, Resource(color.Get()).Get());
   DB::TagResource(call.context, DB::Sr::OUTPUT, output->resource);
   // FSR 4 requires exposure when auto exposure is off. Adaptive exposure is applied later by the tonemap.
   if (exposure)
   {
      constexpr float one[4] = {1, 1, 1, 1};
      if (exposure->created) call.context->ClearUnorderedAccessViewFloat(exposure->uav, one);
      DB::TagResource(call.context, DB::Sr::EXPOSURE, exposure->resource);
   }
   Camera camera{};
   // Projection jitter (NDC, y up) to the sample offset in pixels (y down).
   camera.jitter_pixels = {-0.5f * c.jitter_x * size.x, 0.5f * c.jitter_y * size.y};
   camera.vert_fov = c.projection_y_scale > 0 ? 2.f * std::atan(1.f / c.projection_y_scale) : 1.04719755f;
   if (c.near_plane > 0 && c.far_plane > c.near_plane)
   {
      camera.near_plane = c.near_plane;
      camera.far_plane = c.far_plane;
   }
   call.device_data->SetCamera(camera);
   auto& game = *call.device_data->game;
   game.resolved = Effects::SR::Draw(call.context, {.output_size = size, .render_size = size, .reset = game.reset || output->created, .auto_exposure = provider != SR::Type::Fsr3 && provider != SR::Type::Fsr4});
   if (game.resolved)
      call.context->CopyResource(Resource(target.Get()).Get(), output->resource);
   Draw::D3D11::Restore(call.context, stack);
   return game.resolved ? DrawResult::Replaced : DrawResult::None;
}

DrawResult Video(const Call& call)
{
   // Menu backgrounds draw Bink into the RGBA8 GUI layer, which cannot hold AutoHDR highlights.
   const auto target = Target(call);
   D3D11_RENDER_TARGET_VIEW_DESC desc{};
   if (target) target->GetDesc(&desc);
   call.device_data->game->swapchain_target = desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT;
   return DrawResult::None;
}

constexpr std::array<std::string_view, 5> QUALITY = {"Low", "Medium", "High", "Very High", "Ultra"};
using Resources::LumaCBuffers::cb_luma_global_settings;
using Settings::Range;
using Settings::Setting;
using Settings::Sources::Binding;

const Setting SETTINGS[] = {
   {
      .key = "SMAAEnable",
      .label = "SMAA Enable",
      .tooltip = "Replaces FXAA when Anti-Aliasing is set to FXAA in the game.",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .default_value = true,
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
      .source = Binding{&cb_luma_global_settings.GameSettings.RCASSharpness},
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
      .key = "VignetteIntensity",
      .label = "Vignette Intensity",
      .tooltip = "Vignette darkening (1 = vanilla, 0 = none).",
      .category = "Effects",
      .game_table = "Effects",
      .default_value = 1.f,
      .range = Range{0.f, 1.f},
      .source = Binding{&cb_luma_global_settings.GameSettings.VignetteIntensity},
      .live = true,
   },
   {
      .key = "FilmGrainIntensity",
      .label = "Film Grain Intensity",
      .tooltip = "Scales the game's film grain (1 = vanilla, 0 = off).",
      .category = "Effects",
      .game_table = "Effects",
      .default_value = 1.f,
      .range = Range{0.f, 1.f},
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
      .tooltip = "Hide the gameplay HUD until restart. Menus remain visible.",
      .category = "UI",
      .game_table = "UI",
      .default_value = false,
      .source = Binding{&cb_luma_global_settings.GameSettings.HideGameplayUI},
      .live = true,
      .save_value = [](const Setting&, const Settings::Value&) -> Settings::Value { return false; },
   },
   {
      .key = "FixNativeTAAJitter",
      .label = "Fix Native TAA Jitter",
      .tooltip = "Cycle through every sample of the native TAA jitter pattern. Super Resolution uses its own sequence.",
      .category = "Fixes",
      .game_table = "Fixes",
      .default_value = true,
      .live = true,
   },
   {
      .key = "XeGTAOEnable",
      .label = "XeGTAO Enable",
      .tooltip = "Enable Ambient Occlusion in the game to use XeGTAO.",
      .category = "Ambient Occlusion",
      .game_table = "AmbientOcclusion",
      .default_value = true,
      .live = true,
   },
   {
      .key = "XeGTAOQuality",
      .label = "XeGTAO Quality",
      .category = "Ambient Occlusion",
      .game_table = "AmbientOcclusion",
      .default_value = Settings::EnumIndex{3},
      .enum_labels = QUALITY,
      .live = true,
   },
};

std::optional<std::string> RequiresHooks()
{
   if (!camera_build_original) return "Camera hook unavailable for this executable.";
   return {};
}

std::optional<std::string> VideoBoostDisabled()
{
   if (!Settings::Get<bool>("VideoAutoHDREnable"))
      return "Enable Video AutoHDR first.";
   return {};
}

std::optional<std::string> RequiresHalton()
{
   if (!halton_installed) return "Super Resolution requires the Halton jitter patch.";
   return {};
}

std::optional<std::string> QualityDisabled()
{
   if (!Settings::Get<bool>("XeGTAOEnable")) return "Enable XeGTAO first.";
   return RequiresHooks();
}

std::optional<std::string> JitterDisabled()
{
   if (SR::IsActive()) return "Super Resolution controls camera jitter.";
   return {};
}

const Settings::Compatibility::Rule RULES[] = {
   {.id = "sr3_video", .setting = "VideoAutoHDRBoost", .check = VideoBoostDisabled},
   {.id = "sr3_sr", .setting = SR::Keys::SR_PROVIDER.key, .check = RequiresHalton},
   {.id = "sr3_ao", .setting = "XeGTAOEnable", .check = RequiresHooks},
   {.id = "sr3_quality", .setting = "XeGTAOQuality", .check = QualityDisabled},
   {.id = "sr3_jitter", .setting = "FixNativeTAAJitter", .check = JitterDisabled},
};

void UpdateInstanceData(CB::LumaInstanceData& data, const Game::GameDeviceData* game, const Resolutions&)
{
   data.GameData.SwapchainTarget = game && game->swapchain_target ? 1.f : 0.f;
}

DrawResult PrepareSsao(const Call& call)
{
   call.device_data->game->ssao = true;
   return DrawResult::None;
}

DrawResult Tonemap(const Call& call)
{
   call.device_data->MarkPass(PassMarker::MainPostProcessing);
   return DrawResult::None;
}

constexpr uint32_t TAA[] = {0xAB470526, 0x629C161F, 0x8E309763, 0x7D190953};
constexpr uint32_t COMPOSE[] = {0xFCCD77CD, 0xADB2056B, 0xEB9D7036, 0x50DC2D70, 0x7083C926, 0xCE7FF710, 0xA11A22A3, 0x681958CA, 0x3D126636};
constexpr uint32_t TONEMAP[] = {0x941A9154, 0x835784B0, 0xAB466B4A, 0xFEDD50B7};

constexpr uint32_t FXAA[] = {0xD928AE8D};
constexpr uint32_t AMBIENT[] = {0xFD45DCA7};
constexpr uint32_t VIDEO[] = {0xE85564EB};
// MiniEngine prepare 1 runs first at any level but Off, which only linearizes and clears SSAO to 1.
constexpr uint32_t SSAO[] = {0x2F4B251B};
constexpr std::string_view CREDITS[] = {"DristoforColumb", "RenoDX (HDR tonemap method)", "SMAA (Iryoku)", "AMD FidelityFX", "NVIDIA NGX", "Intel XeSS"};
constexpr Game::Link LINKS[] = {{"Support DristoforColumb", "https://ko-fi.com/dristoforcolumb"}, {"HDR Den Discord", "https://discord.gg/J9fM3EVuEZ"}, {"GitHub", "https://github.com/Filoppi/Luma-Framework"}};
} // namespace

void Luma::Game::Init()
{
   SetInfo({.version = "2.0.0", .description = "Saints Row: The Third Remastered HDR. Set Anti-Aliasing to TAA for Super Resolution or FXAA for SMAA. Enable Ambient Occlusion for XeGTAO.", .credits = CREDITS, .links = LINKS});
   Settings::Register(SETTINGS);
   Settings::Compatibility::Register(RULES);
   // The tonemap writes gamma 2.2 code and compose blends the GUI in gamma. The whole canvas uses UI paper white.
   SetOptions({
      .cbuffers = {.settings_slot = 13, .data_slot = 12, .update_luma_instance_data = UpdateInstanceData},
      .smaa = true,
      .xegtao = true,
      .samplers = {.upgrade = true},
      .swapchain = {.mode = Display::Swapchain::Mode::Mirror, .hdr_output = Display::Swapchain::OutputMode::ScRgb, .borderless = true},
      .composition = {.post_process_space = 0, .early_display_encoding = false, .vanilla_encoding = 1, .gamma_correction = 1, .ui_draw_type = 2},
      .sr = {.enable = true, .hdr = true, .inverted_depth = false, .mvs_jittered = false, .auto_exposure = true},
      .device_data = GameDeviceDataType::Of<GameDeviceData>(),
      .supported_apis = {Api::D3D11},
   });

   // Only the scene, TAA and tonemap outputs need fp16. Keep the RGBA8 GUI layer's UNORM clamp for Bink.
   Resources::Upgrade::SetRules({.formats = {DXGI_FORMAT_R11G11B10_FLOAT}, .size_filters = Resources::Upgrade::SizeFilters::SwapchainResolution});
   for (const auto name : {"sr3_normals", "sr3_ao", "sr3_edges", "sr3_rcas", "sr3_velocity", "sr3_depth", "sr3_exposure", "sr3_output"})
      Resources::Database::RegisterRuntimeTexture(name);
   SetEvents(Events{.on_init_device = OnInitDevice, .on_destroy_device = OnDestroyDevice, .on_present = OnPresent});
   SetEvents(D3D11::Events{
      .on_shader_draw = {
         {SSAO, PrepareSsao},
         {AMBIENT, Ambient},
         {FXAA, Fxaa},
         {VIDEO, Video},
         {COMPOSE, Compose},
         {TAA, Taa},
         {TONEMAP, Tonemap},
      },
   });
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID reserved)
{
   return Luma::DllMain(module, reason, reserved);
}
