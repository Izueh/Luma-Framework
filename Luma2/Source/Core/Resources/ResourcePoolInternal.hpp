#pragma once

#include "Resources/ResourcePool.hpp"

namespace Luma {
namespace Resources {
namespace Pool {
namespace D3D11 {

Stats GetBackendStats();
} // namespace D3D11

namespace D3D12 {

Stats GetBackendStats();
} // namespace D3D12
} // namespace Pool
} // namespace Resources
} // namespace Luma
