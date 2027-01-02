#pragma once
#include "Effects/SuperResolution/SuperResolution.hpp"
#include "Engine/UE/ViewBuffer.hpp"
#include "Game/Game.hpp"

#include <string_view>

namespace Luma {
namespace Engine {
namespace UE {
namespace SuperResolution {

inline constexpr std::string_view POSITION_SCALE_RECIPE = "SM5/PS/UE_PositionScale.recipe.yml";
inline constexpr std::string_view TSR_DETECT_RECIPE = "SM5/CS/UE_DetectTSR.recipe.yml";
inline constexpr std::string_view TAA_DETECT_RECIPE = "SM5/UE_DetectTAA.recipe.yml";

enum class PassKind : uint8_t
{
   Taa,
   Tsr,
};

struct TAAShaderInfo
{
   PassKind kind = PassKind::Taa;
   uint32_t output_slot = 0; // UAV slot (CS) or RTV slot (PS)
   int32_t velocity_srv = -1; // -1 = heuristic format scan (TrackKnown fallback)
   int32_t stencil_srv = -1; // -1 = none
   int32_t view_cb = -1; // -1 = unknown
   size_t declared_cbuffer_size = 0;
   size_t max_texture_register = 16;
   int32_t global_buffer_register_index = -1;
   int32_t clip_to_prev_clip_start_index = -1;
   bool has_multiple_render_targets = false;
   bool has_bytecode_info = false;
   bool is_known = false; // From TrackKnown
};

struct PassD3D11
{
   uint2 render_size{};
   uint2 output_size{};
   ID3D11Texture2D* color = nullptr; // Tagged as Sr::COLOR
   ID3D11Texture2D* output = nullptr; // Managed Sr::OUTPUT
};

struct PassD3D12
{
   uint2 render_size{};
   uint2 output_size{};
   ID3D12Resource* color = nullptr;
   D3D12_RESOURCE_STATES color_state = D3D12_RESOURCE_STATE_COMMON;
   ID3D12Resource* output = nullptr;
};

// Optional, called around Effects::SR::Draw only while SR is active, with the TAA's bindings in place and State::mutex held.
struct PassHooks
{
   // May draw into the managed Sr::COLOR (re-tag `color` if that fails). Sizes left out of the overrides are the pass's.
   std::optional<Effects::SR::DrawOverrides> (*pre_sr)(const Game::D3D11::Call& call, const PassD3D11& pass) = nullptr;
   std::optional<Effects::SR::DrawOverrides> (*pre_sr_d3d12)(const Game::D3D12::Call& call, const PassD3D12& pass) = nullptr;
   // The managed texture (of the output's size and format) to copy to the TAA target instead of Sr::OUTPUT, 0 for none
   uint64_t (*post_sr)(const Game::D3D11::Call& call, const PassD3D11& pass) = nullptr;
   uint64_t (*post_sr_d3d12)(const Game::D3D12::Call& call, const PassD3D12& pass) = nullptr;
};

struct State
{
   std::mutex mutex;
   PassHooks hooks; // Set at device init
   std::unordered_map<uint32_t, TAAShaderInfo> candidates;
   uint64_t patch_generation = UINT64_MAX;
   Microsoft::WRL::ComPtr<ID3D11Texture2D> source, result;
   Microsoft::WRL::ComPtr<ID3D12Resource> source_d3d12, result_d3d12;
   uint64_t result_entry = 0;
   uint2 size{}; // Render size
   uint2 output_size{}; // SR output size
   uint2 out_origin{}; // Unscaled target viewport origin
   uint2 out_size{}; // Unscaled target viewport size
   float material_texture_mip_bias = 0.f;
   bool early_scaling_active = false;
   bool bypassed_upscale = false;
};

void Register();
// A TAA shader of known bindings, tracked without detection. A frame without history (camera cuts) still runs SR.
void TrackKnown(State& state, uint32_t hash, TAAShaderInfo info);
Game::DrawResult DrawPass(State& state, ViewBuffer::State& views, const Game::D3D11::Call& call);
Game::DrawResult DrawPass(State& state, ViewBuffer::State& views, const Game::D3D12::Call& call);
Game::DrawResult TryBypassUpscale(State& state, const Game::D3D11::Call& call);
Game::DrawResult TryBypassUpscale(State& state, const Game::D3D12::Call& call);
// Post-process pixel shaders that read SV_Position in render pixels: materials, motion blur
bool ReadsRenderPosition(uint16_t version, ShaderStage stage, std::span<const uint8_t> container);
void Present(State& state, DeviceData& device);
void TagHudless(const Game::D3D11::Call& call);
void TagHudless(const Game::D3D12::Call& call);
std::string GetStatus();
} // namespace SuperResolution
} // namespace UE
} // namespace Engine
} // namespace Luma
