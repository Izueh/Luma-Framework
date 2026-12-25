#pragma once
#include "Common/ShaderStage.hpp"
#include "DeviceData/DeviceData.hpp"
#include <array>
#include <d3d11.h>
#include <d3d12.h>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace Luma::Engine::UE::ViewBuffer {

// All indices are in float4 registers. A game with a known layout can supply them at construction.
struct Layout
{
   UINT bytes = 0;
   int view_size = -1;
   int view_to_clip = -1;
   int clip_to_prev = -1;
   int jitter = -1;
};

struct View
{
   uint2 size{};
   Camera camera;
   Math::float2 jitter{};
   std::array<Math::float4, 4> clip_to_prev{};
   int clip_index = -1;
};

struct State
{
   mutable std::mutex mutex;
   Layout layout;
   std::unordered_map<ID3D11Resource*, const void*> mapped;
   std::unordered_map<ID3D11Resource*, View> views;
   std::vector<std::byte> scratch;
   View current;
};

void PostMap(State& state, ID3D11Resource* buffer, D3D11_MAP type, const void* data);
void PreUnmap(State& state, ID3D11Resource* buffer);
std::optional<View> Resolve(State& state, ID3D11Buffer* buffer, int clip_index, uint2 output);
std::optional<View> Resolve(State& state, ID3D12GraphicsCommandList* command_list, ShaderStage stage, uint32_t slot, uint32_t declared_bytes, int clip_index, uint2 output);
void Present(State& state);
std::string GetStatus();
} // namespace Luma::Engine::UE::ViewBuffer
