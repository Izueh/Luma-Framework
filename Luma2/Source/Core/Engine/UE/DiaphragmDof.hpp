#pragma once
#include <string>

namespace Luma {
namespace Engine {
namespace UE {
namespace DiaphragmDof {

// UE 4.20-4.27 drop DOF's slight out of focus blur with TAAU. Hides TAAU from DiaphragmDOF::AddPasses, to keep it.
// Presenting thread, every frame. Only the first call after console variables initialize does anything.
void Install();
std::string GetStatus();
} // namespace DiaphragmDof
} // namespace UE
} // namespace Engine
} // namespace Luma
