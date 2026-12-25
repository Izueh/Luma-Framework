#pragma once
#include "Engine/UE/ViewBuffer.hpp"
#include "Game/Game.hpp"

namespace Luma::Engine::UE::SuperResolution {

struct TAAShaderInfo
{
   size_t declared_cbuffer_size = 0;
   size_t max_texture_register = 16;
   int32_t global_buffer_register_index = -1;
   int32_t clip_to_prev_clip_start_index = -1;
   bool has_multiple_render_targets = false;
};

struct State
{
   std::mutex mutex;
   std::unordered_map<uint32_t, TAAShaderInfo> candidates;
   Microsoft::WRL::ComPtr<ID3D11Texture2D> source, result;
   Microsoft::WRL::ComPtr<ID3D12Resource> source_d3d12, result_d3d12;
   uint2 size{};
};

void Register();
void Track(State& state, uint32_t hash, std::span<const uint8_t> code);
Game::DrawResult DrawPass(State& state, ViewBuffer::State& views, const Game::D3D11::Call& call);
Game::DrawResult DrawPass(State& state, ViewBuffer::State& views, const Game::D3D12::Call& call);
void Present(State& state, DeviceData& device);
void TagHudless(const Game::D3D11::Call& call);
void TagHudless(const Game::D3D12::Call& call);
std::string GetStatus();
} // namespace Luma::Engine::UE::SuperResolution
