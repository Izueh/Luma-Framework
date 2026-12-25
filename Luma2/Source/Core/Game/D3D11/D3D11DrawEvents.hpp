#pragma once

#include <d3d11.h>

#include "Game/Game.hpp"
#include "Shaders/ShaderStages.hpp"

namespace Luma {
namespace Game {
namespace DrawEvents {
namespace D3D11 {

struct Result
{
   DrawResult result = DrawResult::None;
   // The stages where an event bound one of Luma's shaders with its requests (Resources::Database::BindShader): it took care of Luma's cbuffers for the call.
   Shaders::StageSet luma_stages;
};

// Inside a Luma scope, before the game call and request binding. None while disabled or without an event.
// Variant callback first; on None, first hash callback (pixel, vertex, geometry, hull, domain, compute), else generic.
Result Run(ID3D11DeviceContext* context, const Game::D3D11::DrawCall& draw);
Result Run(ID3D11DeviceContext* context, const Game::D3D11::DispatchCall& dispatch);
// One of Luma's shaders was bound with its requests: Result::luma_stages of the event running on the context, if any
void RecordLumaStage(ID3D11DeviceContext* context, ShaderStage stage);
} // namespace D3D11
} // namespace DrawEvents
} // namespace Game
} // namespace Luma
