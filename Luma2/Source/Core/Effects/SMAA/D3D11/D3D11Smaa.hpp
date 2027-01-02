#pragma once

#include <d3d11.h>

#include "Effects/SMAA/Smaa.hpp"

namespace Luma {
namespace Effects {
namespace SMAA {
namespace D3D11 {

// Optional T2x passes. The game provides the phase-dependent weights and velocity-aware blend shaders,
// keeps the two color targets and resolves them after Draw. The velocity is bound at t2 in the blend.
struct TemporalInputs
{
   uint64_t weights_shader = 0;
   uint64_t blend_shader = 0;
   ID3D11ShaderResourceView* velocity = nullptr;
   float subsample = 0.f;
};

// Enable Game::Options::smaa. Full-size, single-sample views, source distinct from target.
// Edge detection wants perceptual color. For linear/HDR blending supply a gamma copy as edge_source.
// Predication optionally raises the threshold away from depth discontinuities.
bool Draw(ID3D11DeviceContext* context, ID3D11ShaderResourceView* source, ID3D11RenderTargetView* target, const Options& options = {},
   ID3D11ShaderResourceView* edge_source = nullptr, ID3D11ShaderResourceView* predication = nullptr, const TemporalInputs& temporal = {});
void ReleaseDeviceObjects(ID3D11Device* device);
} // namespace D3D11
} // namespace SMAA
} // namespace Effects
} // namespace Luma
