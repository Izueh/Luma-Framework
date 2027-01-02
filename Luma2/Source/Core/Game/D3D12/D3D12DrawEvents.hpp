#pragma once

#include <d3d12.h>

#include "Game/Game.hpp"

namespace Luma {
namespace Game {
namespace DrawEvents {
namespace D3D12 {

// Inside a Luma scope, before the game call and request binding. None while disabled or without an event.
// Variant first; on None, first hash callback (pixel, vertex, mesh, amplification, geometry, hull, domain, compute), else generic.
DrawResult Run(ID3D12GraphicsCommandList* command_list, const Game::D3D12::DrawCall& draw);
DrawResult Run(ID3D12GraphicsCommandList* command_list, const Game::D3D12::DispatchCall& dispatch);
} // namespace D3D12
} // namespace DrawEvents
} // namespace Game
} // namespace Luma
