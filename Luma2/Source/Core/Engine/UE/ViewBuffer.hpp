#pragma once
#include "DeviceData/DeviceData.hpp"
#include <array>
#include <d3d11.h>
#include <mutex>
#include <unordered_map>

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
   View current;
};

void PostMap(State& state, ID3D11Resource* buffer, D3D11_MAP type, const void* data);
void PreUnmap(State& state, ID3D11Resource* buffer);
std::optional<View> Resolve(State& state, ID3D11Buffer* buffer, int clip_index, uint2 output);
void Present(State& state);
std::string GetStatus();
} // namespace Luma::Engine::UE::ViewBuffer
