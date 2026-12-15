#pragma once

#include <Windows.h>

#include "Common/Api.hpp"
#include "Common/Math.hpp"
#include "Draw/Draw.hpp"
#include "Game/Game.hpp"
#include "Compatibility/CompatibilityKeys.hpp"
#include "Compatibility/ReShade/ReShadeKeys.hpp"
#include "Display/DisplayKeys.hpp"
#include "Effects/SMAA/D3D11/D3D11Smaa.hpp"
#include "Effects/SMAA/D3D12/D3D12Smaa.hpp"
#include "Effects/Bloom/D3D11/D3D11Bloom.hpp"
#include "Effects/Bloom/D3D12/D3D12Bloom.hpp"
#include "Effects/XeGTAO/D3D11/D3D11XeGTAO.hpp"
#include "Effects/XeGTAO/D3D12/D3D12XeGTAO.hpp"
#include "Effects/FrameGeneration/FrameGenerationKeys.hpp"
#include "Effects/SuperResolution/SuperResolutionKeys.hpp"
#include "Engine/UE/ResolutionKeys.hpp"
#include "Resources/ResourceKeys.hpp"
#include "Resources/ResourceUtilities.hpp"
#include "Shaders/ShaderKeys.hpp"
#include "UI/UIKeys.hpp"
#include "Validation/ValidationKeys.hpp"
#include "Settings/Settings.hpp"
#include "Trace/Trace.hpp"
#include "UI/UI.hpp"
#include "Log/Log.hpp"

namespace Luma {
// The game's DllMain calls it. Only registers a loader notification: Luma initializes when a graphics dll loads, still
// under the loader lock (no dll loads, no waiting on other threads).
BOOL WINAPI DllMain(HMODULE module, DWORD reason, LPVOID reserved);
} // namespace Luma
