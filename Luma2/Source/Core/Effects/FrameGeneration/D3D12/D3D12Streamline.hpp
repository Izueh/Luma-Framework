#pragma once

#include "Effects/FrameGeneration/D3D12/D3D12FrameGenerationModule.hpp"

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

// Process lifetime: re-init crashes, re-setting a device is refused, and shutdown tears down DLSS SR's NGX.
// Keeps the device alive; succeeds again for that device, fails for another or after a failed start.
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
