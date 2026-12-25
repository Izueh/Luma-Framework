#pragma once

#include <d3d11.h>
#include <memory>

#include "Effects/SuperResolution/SuperResolutionModule.hpp"

namespace Luma::Effects::SR::Bridge {

struct Session;

struct State
{
   std::shared_ptr<Session> session;
   Type type = Type::None;
   Capabilities capabilities;
   SettingsData settings;
   int phases = GetDefaultJitterPhases();
};

std::shared_ptr<Session> CreateSession(ID3D11Device* device);
bool Connected(const Session& session);
bool Reconnect(Session& session, ID3D11Device* device);
bool Initialize(State& state, Type type);

template <Type Kind>
bool Init(State& state, ID3D11Device*)
{
   return Initialize(state, Kind);
}

void Deinit(State& state);
void ReleaseResources(State& state);
bool UpdateSettings(State& state, ID3D11DeviceContext* context, const SettingsData& settings);
bool Evaluate(State& state, ID3D11DeviceContext* context, const DrawInputs<ID3D11Resource>& inputs, const DrawParams& params);
int GetJitterPhases(const State& state);

static_assert(SrBackend<State, ID3D11DeviceContext, ID3D11Resource>);
} // namespace Luma::Effects::SR::Bridge
