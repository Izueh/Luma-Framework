#pragma once

#include "Effects/SMAA/Smaa.hpp"
#include "Resources/Resources.hpp"

namespace Luma {
namespace Effects {
namespace SMAA {

void SetEnabled(bool enabled);
bool IsEnabled();
void RegisterResources();
void RegisterShaders();
Resources::Database::CustomData Parameters(UINT width, UINT height, const Options& options, bool predication);
} // namespace SMAA
} // namespace Effects
} // namespace Luma
