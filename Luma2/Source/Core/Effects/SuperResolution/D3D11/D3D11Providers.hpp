#pragma once

#include "Effects/SuperResolution/SuperResolutionProviders.hpp"

#if defined(LUMA_USE_SR_BRIDGE) && LUMA_USE_SR_BRIDGE
#include "Effects/SuperResolution/D3D11/D3D11SRBridge.hpp"

namespace Luma::Effects::SR::Providers {

template <Type Kind>
using BridgeProvider = Provider<Kind, Bridge::State, &Bridge::Init<Kind>>;
using BridgeBackends = Set<BridgeProvider<Type::Dlss>, BridgeProvider<Type::Fsr3>, BridgeProvider<Type::Fsr4>, BridgeProvider<Type::XeSS>>;
} // namespace Luma::Effects::SR::Providers
#else
#include "Display/D3D11/D3D12Interop.hpp"
#include "Effects/SuperResolution/D3D11/D3D11Dlss.hpp"
#include "Effects/SuperResolution/D3D11/D3D11Fsr3.hpp"
#include "Effects/SuperResolution/D3D11/D3D11Fsr4.hpp"
#include "Effects/SuperResolution/D3D11/D3D11XeSS.hpp"

namespace Luma::Effects::SR::Native {

using DlssProvider = Providers::Provider<Type::Dlss, D3D11::Dlss::State, &D3D11::Dlss::Init>;
using Fsr3Provider = Providers::Provider<Type::Fsr3, D3D11::Fsr3::State, &D3D11::Fsr3::Init>;
using Fsr4Provider = Providers::Provider<Type::Fsr4, D3D11::Fsr4::State, [](D3D11::Fsr4::State& state, ID3D11Device* device) {
   return D3D11::Fsr4::Init(state, device, Display::D3D11::D3D12Interop::GetOrCreate(device));
}>;
using XeSSProvider = Providers::Provider<Type::XeSS, D3D11::XeSS::State, [](D3D11::XeSS::State& state, ID3D11Device* device) {
   return D3D11::XeSS::Init(state, device, Display::D3D11::D3D12Interop::GetOrCreate(device));
}>;
using Backends = Providers::Set<DlssProvider, Fsr3Provider, Fsr4Provider, XeSSProvider>;
} // namespace Luma::Effects::SR::Native
#endif
