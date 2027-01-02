#pragma once

#include "Hooks/HookFunctions.hpp"
#include "Draw/Draw.hpp"

namespace Luma {
namespace Draw {

// Init only (Game::SetOptions)
void SetOptions(const Options& options);
// What the game declared, everything in Development (trace reads it)
Options GetRecorded();
// The native functions to hook: the binds of the recorded groups, and what resets a context's state
Hooks::D3D11::Functions GetD3D11Functions();
Hooks::D3D12::Functions GetD3D12Functions();
} // namespace Draw
} // namespace Luma
