#pragma once

#include "Common/ShaderStage.hpp"
#include "DeviceData/DeviceData.hpp"
#include <array>
#include <cstdint>
#include <d3d11.h>
#include <d3d12.h>
#include <mutex>
#include <optional>
#include <string>

namespace Luma {
namespace Engine {
namespace UE {
namespace ViewBuffer {

struct View
{
   uint2 size{};
   uint2 buffer_size{};
   Math::float4 buffer_size_and_inv_size{};
   Math::float2 view_rect_min{};
   Camera camera;
   Math::float2 jitter{};
   Math::float3 world_camera_origin{};
   Math::float3 view_right{1.f, 0.f, 0.f};
   Math::float3 view_up{0.f, 1.f, 0.f};
   Math::float3 view_forward{0.f, 0.f, 1.f};
   std::array<Math::float4, 4> clip_to_prev{};
   std::array<Math::float4, 4> view_to_clip_no_aa{};
   std::array<Math::float4, 4> world_to_view{};
   float pre_exposure = 0.f;
   float one_over_pre_exposure = 1.f;
   float material_texture_mip_bias = 0.f;
   int clip_index = -1;
};

struct State
{
   mutable std::mutex mutex;
   View current; // The last TAA pass'
   View previous; // The last frame's `current`
};

// Finds where the members of the engine's View uniform buffer are, from its metadata in the game's image. Call at device creation and on
// each present: it searches once. True if found.
bool Install();

// D3D11's on_init_buffer, on_map and on_unmap: a dynamic buffer can't be read back, so these keep the Views written to the game's
// buffers, each with its buffer. The game writes them on the immediate context, in order with its draws.
void OnInitBuffer(ID3D11Device* device, const D3D11_BUFFER_DESC& desc, const D3D11_SUBRESOURCE_DATA* initial_data, ID3D11Buffer* buffer);
void OnMap(ID3D11DeviceContext* context, ID3D11Resource* resource, UINT subresource, D3D11_MAP type, UINT flags, D3D11_MAPPED_SUBRESOURCE& mapped);
bool OnUnmap(ID3D11DeviceContext* context, ID3D11Resource* resource, UINT subresource);

// The View bound to the current TAA draw or dispatch, so always that pass' own. D3D12 needs Bindings::Options::track_cbuffers.
std::optional<View> Resolve(const State& state, ID3D11DeviceContext* context, ShaderStage stage, uint32_t shader_hash, uint2 output);
std::optional<View> Resolve(const State& state, ID3D12GraphicsCommandList* command_list, ShaderStage stage, uint32_t shader_hash, uint2 output);
// Ends the frame.
void Present(State& state);
std::string GetStatus();
} // namespace ViewBuffer
} // namespace UE
} // namespace Engine
} // namespace Luma
