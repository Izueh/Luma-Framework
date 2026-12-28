#pragma once

#include "Engine/UE/CameraHook.hpp"
#include "Engine/UE/Resolution.hpp"
#include "Engine/UE/SuperResolution.hpp"
#include "Engine/UE/Tonemap.hpp"
#include "Engine/UE/ViewBuffer.hpp"
#include "Engine/UE3/UE3HDR.hpp"
#include "Engine/UE3/UE3RendererHooks.hpp"
#ifndef _WIN64
#include "Engine/UE3/ObjectVelocity.hpp"
#endif

#include <atomic>
#include <cstdint>
#include <dxgi.h>
#include <mutex>
#include <span>
#include <unordered_set>

namespace Luma {
namespace Engine {
namespace UE {

// What a mod uses of Luma's Unreal Engine support. Each part still checks at runtime what the game's engine version supports; UE3 only
// has the tonemap, camera and (on Win32) UE3 adapter ones.
struct Options
{
   bool tonemap = true; // Tonemap and CombineLUT. Off for a game with its own HDR
   bool resolution = true; // Resolution scale, dynamic resolution, DiaphragmDof and ConsoleTweaks
   bool super_resolution = true; // SuperResolution and ViewBuffer
   bool camera_hook = true;
   bool high_dpi = true;
   bool game_speed_hook = true;
   bool ue3_mode = false; // Explicit UE3 adapter mode (e.g. Arkham), bypassing GetStaticVersion() checks
   bool ue3_renderer_hooks = false; // Install UE3RendererHooks with retry on present (Win32 only)
   bool ue3_scene_motion = false; // Register UE3 SceneMotion shaders and ObjectVelocity classification
   CameraHook::Profile camera_profile = CameraHook::Profile::Generic;
   ResolutionConfig resolution_config{};
   SuperResolution::PassHooks sr_hooks{};
   std::span<const uint32_t> known_taa_hashes{}; // When non-empty, disables bytecode detection and registers draw callbacks for these hashes only
   SuperResolution::TAAShaderInfo known_taa_info{};
   // Runs once after saved settings load and before first use (including shader patching on any thread).
   void (*configure_after_load)(Options& options, Tonemap::Options& tonemap) = nullptr;
   // Called once on the first swapchain per device.
   void (*on_first_swapchain)(DeviceData& device_data, IDXGISwapChain* swapchain) = nullptr;
   // Optional UE3 adapter hooks (Win32).
#ifndef _WIN64
   const UE3::Overrides* ue3_overrides = nullptr;
#endif
};

struct State
{
   SuperResolution::State sr;
   ViewBuffer::State views;
   ConsoleTweaks tweaks;
   CombineLUT::State lut;
   Tonemap::State tone;
   UE3::HDR::State ue3_hdr;
   std::mutex seen_d3d12_mutex;
   std::unordered_set<uint32_t> seen_d3d12_shaders;
   bool swapchain_initialized = false;
   bool ue3_hooks_installed = false;
   bool ue3_evaluated = false;
#ifndef _WIN64
   UE3::ObjectVelocity ue3_velocity;
#endif
};

struct ResolvedConfig
{
   Options options;
   Tonemap::Options tonemap;
};

// From Game::Init. Core calls Install() right after Game::Init returns, only if Configure was called.
void Configure(const Options& options = {});
bool IsConfigured();
void Install();
// After saved settings load, before shader workers start. Safe to call from any thread (runs once).
void Finalize();
const ResolvedConfig& GetResolvedConfig();

void CreateDeviceState(DeviceData& device_data);
void DestroyDeviceState(DeviceData& device_data);
void WriteInstanceData(CB::UnrealData& destination, const State& state);
} // namespace UE
} // namespace Engine
} // namespace Luma
