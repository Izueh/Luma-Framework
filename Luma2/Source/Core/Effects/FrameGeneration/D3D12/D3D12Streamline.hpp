#pragma once

#include "Effects/FrameGeneration/D3D12/D3D12FrameGeneration.hpp"

#if defined(LUMA_USE_STREAMLINE) && LUMA_USE_STREAMLINE
#include <sl.h>

namespace Luma {
namespace Effects {
namespace FG {
namespace D3D12 {
namespace Streamline {
struct Api
{
   PFun_slInit* init = nullptr;
   PFun_slShutdown* shutdown = nullptr;
   PFun_slSetD3DDevice* set_device = nullptr;
   PFun_slIsFeatureSupported* is_supported = nullptr;
   PFun_slUpgradeInterface* upgrade = nullptr;
   PFun_slGetFeatureFunction* get_feature_function = nullptr;
   PFun_slGetNewFrameToken* get_frame_token = nullptr;
   PFun_slSetConstants* set_constants = nullptr;
   PFun_slSetTagForFrame* set_tags = nullptr;
};

// Initializes Streamline on `device` the first time, and stays initialized for the process: slInit after slShutdown crashes in
// slSetD3DDevice, a second slSetD3DDevice is refused, and slShutdown shuts NGX down under Luma's DLSS SR. Streamline keeps the device
// alive meanwhile, so a game that recreates it on the same adapter gets the same device back (Guidelines, Streamline lifetime).
// True again for the same device; false for another, or once it failed.
bool Start(ID3D12Device* device);
const Api& GetApi();
std::expected<Microsoft::WRL::ComPtr<IDXGISwapChain1>, HRESULT> CreateSwapchain(const SwapchainRequest& request);

template <typename T>
T* GetFeatureFunction(sl::Feature feature, const char* name)
{
   void* function = nullptr;
   return GetApi().get_feature_function(feature, name, function) == sl::Result::eOk ? reinterpret_cast<T*>(function) : nullptr;
}
} // namespace Streamline
} // namespace D3D12
} // namespace FG
} // namespace Effects
} // namespace Luma
#endif
