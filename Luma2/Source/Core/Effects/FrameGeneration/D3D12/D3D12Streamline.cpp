#include "Effects/FrameGeneration/D3D12/D3D12Streamline.hpp"

#if defined(LUMA_USE_STREAMLINE) && LUMA_USE_STREAMLINE
#include <array>
#include <mutex>
#include <string_view>

#include <sl_security.h>

#include "Effects/SuperResolution/DlssCommon.hpp"
#include "Hooks/HookScope.hpp"
#include "Log/Log.hpp"
#include "System/Modules.hpp"
#include "System/Paths.hpp"

using Microsoft::WRL::ComPtr;

namespace Luma {
namespace Effects {
namespace FG {
namespace D3D12 {
namespace Streamline {
namespace {

// Taken after the FG session lock. Streamline owns a single process-wide device binding.
std::mutex mutex;
HMODULE interposer = nullptr;
Api api;
// Streamline stays initialized once started: slInit after slShutdown crashes in slSetD3DDevice (and hangs when tried again), and
// slShutdown also shuts NGX down under Luma's DLSS SR. Leaving DLSS-G only turns it and Reflex off.
enum class Status : uint8_t
{
   Unloaded,
   Started,
   Failed,
};
Status status = Status::Unloaded;
const ID3D12Device* bound_device = nullptr; // Only compared
constexpr std::array PLUGIN_NAMES = {L"sl.common.dll", L"sl.dlss_g.dll", L"sl.reflex.dll", L"sl.pcl.dll", L"nvngx_dlssg.dll"};
std::array<HMODULE, PLUGIN_NAMES.size()> plugins = {};

void OnLog(sl::LogType type, const char* message)
{
   if (!message)
      return;
   std::string_view text = message;
   while (!text.empty() && (text.back() == '\n' || text.back() == '\r'))
      text.remove_suffix(1);
   switch (type)
   {
   case sl::LogType::eError: Log::Error("FG Streamline: {}", text); break;
   case sl::LogType::eWarn: Log::Warning("FG Streamline: {}", text); break;
   // Its info is hundreds of lines per launch (NGX's included): dropped. It's where DLSS-G says why it pauses ("window not focused").
   default: break;
   }
}

bool LoadInterposer(const std::filesystem::path& folder)
{
   if (HMODULE loaded = GetModuleHandleW(L"sl.interposer.dll"); loaded && loaded != interposer)
   {
      Log::Info("FG Streamline: using the game's Streamline takes precedence");
      return false;
   }
   if (interposer)
      return api.set_tags != nullptr;

   const std::filesystem::path dll = folder / L"sl.interposer.dll";
   if (!sl::security::verifyEmbeddedSignature(dll.c_str()))
   {
      Log::Warning("FG Streamline: signed sl.interposer.dll unavailable at {}", dll.string());
      return false;
   }
   interposer = LoadLibraryExW(dll.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
   if (!interposer)
      return false;

   const auto find = []<typename T>(T*& target, const char* name) { target = reinterpret_cast<T*>(GetProcAddress(interposer, name)); };
   find(api.init, "slInit");
   find(api.shutdown, "slShutdown");
   find(api.set_device, "slSetD3DDevice");
   find(api.is_supported, "slIsFeatureSupported");
   find(api.upgrade, "slUpgradeInterface");
   find(api.get_feature_function, "slGetFeatureFunction");
   find(api.get_frame_token, "slGetNewFrameToken");
   find(api.set_constants, "slSetConstants");
   find(api.set_tags, "slSetTagForFrame");
   if (!api.init || !api.shutdown || !api.set_device || !api.is_supported || !api.upgrade || !api.get_feature_function || !api.get_frame_token ||
      !api.set_constants || !api.set_tags)
   {
      Log::Warning("FG Streamline: sl.interposer.dll is missing required exports");
      api = {};
      return false;
   }
   Hooks::Scope::AddIgnoredModule(interposer);
   return true;
}

template <typename T>
ComPtr<T> Upgrade(ComPtr<T> object)
{
   void* proxy = object.Detach();
   const sl::Result result = api.upgrade(&proxy);
   object.Attach(static_cast<T*>(proxy));
   return result == sl::Result::eOk ? std::move(object) : nullptr;
}
} // namespace

bool Start(ID3D12Device* device)
{
   std::scoped_lock lock(mutex);
   if (status == Status::Started)
   {
      if (device == bound_device)
         return true;
      Log::Warning("FG Streamline: already bound to another device");
      return false;
   }
   if (status == Status::Failed)
      return false;
   Hooks::Scope::Guard scope;
   const std::filesystem::path module_folder = System::Modules::GetSelfDirectory();
   const auto folder = System::Paths::GetRuntimeDirectory(L"Streamline", L"sl.interposer.dll", L"Streamline");
   const auto dlss = System::Paths::GetRuntimeDirectory(L"DLSS", L"nvngx_dlss.dll");
   if (!LoadInterposer(folder))
      return false;

   // If Streamline initializes NGX first, its search path also needs the DLSS SR runtime shipped next to Luma.
   const wchar_t* paths[] = {folder.c_str(), dlss.c_str(), module_folder.c_str()};
   const sl::Feature features[] = {sl::kFeatureDLSS_G, sl::kFeatureReflex};
   sl::Preferences preferences;
   preferences.flags = sl::PreferenceFlags::eUseManualHooking | sl::PreferenceFlags::eUseDXGIFactoryProxy |
      sl::PreferenceFlags::eUseFrameBasedResourceTagging | sl::PreferenceFlags::eDisableCLStateTracking;
   preferences.pathsToPlugins = paths;
   preferences.numPathsToPlugins = uint32_t(std::size(paths));
   preferences.featuresToLoad = features;
   preferences.numFeaturesToLoad = uint32_t(std::size(features));
   // NGX is the process's: the IDs Luma's DLSS SR starts it with
   preferences.engineVersion = SR::DlssCommon::ENGINE_VERSION;
   preferences.projectId = SR::DlssCommon::PROJECT_ID;
   preferences.logMessageCallback = &OnLog;
   // A failure after slInit leaves it initialized and unused: slShutdown would shut NGX down under DLSS SR
   if (const sl::Result result = api.init(preferences, sl::kSDKVersion); result != sl::Result::eOk)
   {
      Log::Warning("FG Streamline: slInit failed ({})", int(result));
      status = Status::Failed;
      return false;
   }

   LUID luid = device->GetAdapterLuid();
   sl::AdapterInfo adapter;
   adapter.deviceLUID = reinterpret_cast<uint8_t*>(&luid);
   adapter.deviceLUIDSizeInBytes = sizeof(luid);
   for (const sl::Feature feature : {sl::kFeatureDLSS_G, sl::kFeatureReflex, sl::kFeaturePCL})
   {
      if (const sl::Result result = api.is_supported(feature, adapter); result != sl::Result::eOk)
      {
         Log::Info("FG Streamline: feature {} unavailable on this adapter ({})", feature, int(result));
         status = Status::Failed;
         return false;
      }
   }
   if (const sl::Result result = api.set_device(device); result != sl::Result::eOk)
   {
      Log::Warning("FG Streamline: slSetD3DDevice failed ({})", int(result));
      status = Status::Failed;
      return false;
   }
   for (size_t i = 0; i < plugins.size(); ++i)
   {
      plugins[i] = GetModuleHandleW(PLUGIN_NAMES[i]);
      Hooks::Scope::AddIgnoredModule(plugins[i]);
   }
   bound_device = device;
   status = Status::Started;
   return true;
}

const Api& GetApi()
{
   return api;
}

std::expected<ComPtr<IDXGISwapChain1>, HRESULT> CreateSwapchain(const SwapchainRequest& request)
{
   // The factory must see creation. Calling DXGI's original would skip DLSS-G's swapchain allocation.
   ComPtr<IDXGIFactory2> factory = Upgrade(ComPtr<IDXGIFactory2>(request.factory));
   if (!factory)
      return std::unexpected(E_NOINTERFACE);
   ComPtr<IDXGISwapChain1> swapchain;
   const HRESULT result = factory->CreateSwapChainForHwnd(request.queue, request.window, request.desc, request.fullscreen_desc, request.output, &swapchain);
   if (FAILED(result))
      return std::unexpected(result);
   // The upgraded factory returned Streamline's swapchain proxy.
   return swapchain;
}
} // namespace Streamline
} // namespace D3D12
} // namespace FG
} // namespace Effects
} // namespace Luma
#endif
