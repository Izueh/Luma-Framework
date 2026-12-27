#pragma once

#include "Engine/UE/CameraHook.hpp"
#include "Engine/UE/Resolution.hpp"
#include "Engine/UE/SuperResolution.hpp"
#include "Engine/UE/Tonemap.hpp"
#include "Engine/UE/ViewBuffer.hpp"

#include <dxgi.h>

namespace Luma {
namespace Engine {
namespace UE {

// What a mod uses of Luma's Unreal Engine support. Each part still checks at runtime what the game's engine version supports; UE3 only
// has the tonemap and camera ones.
struct Options
{
   bool tonemap = true; // Tonemap and CombineLUT. Off for a game with its own HDR
   bool resolution = true; // Resolution scale, dynamic resolution, DiaphragmDof and ConsoleTweaks
   bool super_resolution = true; // SuperResolution and ViewBuffer
   bool camera_hook = true;
   bool high_dpi = true;
   bool game_speed_hook = true;
   CameraHook::Profile camera_profile = CameraHook::Profile::Generic;
   ResolutionConfig resolution_config{};
   SuperResolution::PassHooks sr_hooks{};
   void (*register_hdr_settings)() = nullptr; // Runs right after Resolution so Resolution and HDR stay at the top
};

struct State
{
   SuperResolution::State sr;
   ViewBuffer::State views;
   ConsoleTweaks tweaks;
   CombineLUT::State lut;
   Tonemap::State tone;
};

// Called from the game events of the same names, always with the same options. A game's Tonemap::Options also give the engine version, for
// games whose post process isn't their engine version's.

// From Game::Init, where the settings a game reads for its options aren't loaded yet: the camera profile and the hooks can be left out.
void Register(const Options& options = {});
// Before SetEvents. A game with its own on_init_buffer, on_map or on_unmap has to call ViewBuffer's from it instead.
void AttachD3D11Events(Game::D3D11::Events& events, const Options& options = {});
void OnInitDevice(State& state, const Options& options, const Tonemap::Options* tonemap = nullptr);
// Once, for the first swapchain
void OnInitSwapchain(IDXGISwapChain* swapchain, const Options& options);
void OnPresent(State& state, DeviceData& device_data, const Options& options, const Tonemap::Options* tonemap = nullptr);
void OnDestroy(State& state, DeviceData& device_data, const Options& options);
void OnDrawDevelopment();
} // namespace UE
} // namespace Engine
} // namespace Luma
