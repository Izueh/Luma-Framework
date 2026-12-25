#pragma once
#include "Engine/UE3/UE3RendererHooks.hpp"

namespace Luma::Game::Arkham {

using Engine::UE3::FrameView;
#ifdef _WIN64
struct Adapter
{
   bool (*detect)();
   bool (*install_hooks)();
   bool (*player_velocity)();
   FrameView (*frame_view)();
   Math::uint2 (*advance_frame)(Math::uint2 output, bool evaluated, float percentage);
   void (*on_upscaled)();
   Shaders::Patching::BytecodePatcher patch_bytecode;
   std::array<uint32_t, 1> camera, exposure, edges, weights, neighborhood, tonemap;
};

extern const Adapter knight;
#else
using Engine::UE3::Overrides;
using Adapter = Overrides;
extern const Adapter origins, city, asylum;
bool ResolvePlayerScene(const FrameView&);
#endif

D3D11::Events Configure(const Adapter& selected, Options& options);
void OnInitDevice(DeviceData& device);
void OnInitSwapchain(DeviceData& device, IDXGISwapChain*, bool);
void OnPresent(DeviceData& device, IDXGISwapChain*);
} // namespace Luma::Game::Arkham
