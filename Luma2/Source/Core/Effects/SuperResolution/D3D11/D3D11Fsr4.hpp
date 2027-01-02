#pragma once

#include <cstdint>

#include <Windows.h>
#include <d3d11.h>
#include <wrl/client.h>

#include "Effects/SuperResolution/SuperResolutionModule.hpp"

namespace Luma {
namespace Display {
namespace D3D11 {
namespace D3D12Interop {

struct Context;
} // namespace D3D12Interop
} // namespace D3D11
} // namespace Display

namespace Effects {
namespace SR {
namespace D3D11 {
namespace Fsr4 {

struct State
{
   Capabilities capabilities;
   SettingsData settings;
   Display::D3D11::D3D12Interop::Context* interop = nullptr;
   HMODULE loader_module = nullptr;
   HMODULE upscaler_module = nullptr;
   void* fn_create_context = nullptr;
   void* fn_destroy_context = nullptr;
   void* fn_query = nullptr;
   void* fn_dispatch = nullptr;
   void* context = nullptr;
   int phase_count = 16;
   bool spoof_amd = false;
   ::FidelityFX::Fsr4ModelSupport model_support;
   uint32_t logged_errors = 0;
};

bool Init(State& state, ID3D11Device* device, Display::D3D11::D3D12Interop::Context* interop);
void Deinit(State& state);
void ReleaseResources(State& state);
bool UpdateSettings(State& state, ID3D11DeviceContext* context, const SettingsData& settings);
bool Evaluate(State& state, ID3D11DeviceContext* context, const DrawInputs<ID3D11Resource>& inputs, const DrawParams& params);
int GetJitterPhases(const State& state);

static_assert(SrBackend<State, ID3D11DeviceContext, ID3D11Resource>);
} // namespace Fsr4
} // namespace D3D11
} // namespace SR
} // namespace Effects
} // namespace Luma
