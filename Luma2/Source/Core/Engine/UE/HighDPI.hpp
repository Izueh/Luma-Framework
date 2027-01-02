#pragma once

#include <Windows.h>
#include <cstdint>
#include <string_view>

namespace Luma {
namespace Engine {
namespace UE {
namespace HighDPI {

void Register();
// Before UE reads its Slate config. Returns whether Slate needs a display refresh.
bool Prepare(uint32_t version);
void Refresh(HWND window);
std::string_view GetStatus();
} // namespace HighDPI
} // namespace UE
} // namespace Engine
} // namespace Luma
