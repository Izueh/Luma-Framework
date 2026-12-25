#pragma once

#include <variant>

#include "Common/Api.hpp"
#include "Utils/Overloaded.hpp"

struct ID3D11Device;
struct ID3D12Device;
struct VkDevice_T;

namespace Luma {

// Empty means no device. A game's proxy of a device maps to the device it wraps.
using Device = std::variant<std::monostate, ID3D11Device*, ID3D12Device*, VkDevice_T*>;

// Pointer identity without unwrapping a proxy; null for empty.
inline const void* GetRawDeviceKey(Device device)
{
   return std::visit(
      Overloaded{
         [](std::monostate) -> const void* { return nullptr; },
         [](auto* ptr) -> const void* { return ptr; },
      },
      device);
}
} // namespace Luma
