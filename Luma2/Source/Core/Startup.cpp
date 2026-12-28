#include "Startup.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <mutex>
#include <optional>
#include <thread>

#include "Effects/Bloom/BloomModule.hpp"
#include "Effects/SMAA/SmaaModule.hpp"
#include "Effects/XeGTAO/XeGTAOModule.hpp"
#include "Compatibility/CompatibilityModule.hpp"
#include "Compatibility/ReShade/ReShade.hpp"
#include "Draw/DrawModule.hpp"
#include "Effects/FrameGeneration/FrameGenerationModule.hpp"
#include "Effects/SuperResolution/SuperResolutionModule.hpp"
#include "Game/GameRegistry.hpp"
#if LUMA_USE_UE
#include "Engine/UE/UnrealEngine.hpp"
#endif
#include "Hooks/ThirdPartyModules.hpp"
#include "Hooks/HookManager.hpp"
#include "Hooks/DepthGuard.hpp"
#include "Hooks/InputHooks.hpp"
#include "Hooks/HookScope.hpp"
#include "Luma.hpp"
#include "Settings/Settings.hpp"
#include "Settings/SettingsRegistry.hpp"
#include "Settings/SettingsStorage.hpp"
#include "Resources/LumaCBuffers.hpp"
#include "Resources/ResourceBindings.hpp"
#include "Resources/ResourceChains.hpp"
#include "Resources/ResourceDatabase.hpp"
#include "Resources/ResourceMirrors.hpp"
#include "Resources/ResourcePool.hpp"
#include "Resources/ResourceScaling.hpp"
#include "Resources/SamplerMirrors.hpp"
#include "Resources/TextureLoader.hpp"
#include "Shaders/ShaderPatching.hpp"
#include "Shaders/ShadersModule.hpp"
#include "Display/DisplayComposition.hpp"
#include "Display/DisplayMode.hpp"
#include "Display/DXGI/DXGISpoofing.hpp"
#include "Display/Swapchain.hpp"
#include "System/JobQueue.hpp"
#include "DllLoader.hpp"
#include "System/Paths.hpp"
#include "Validation/Validation.hpp"
#if DEVELOPMENT
#include "Trace/FrameCapture.hpp"
#include "Trace/D3D12/D3D12Stats.hpp"
#endif
#include "Profile/ThreadNames.hpp"
#include "Trace/RuntimeStatus.hpp"
#include "Mcp/McpServer.hpp"
#include "UI/OverlayInput.hpp"
#include "UI/Overlay.hpp"
#include "Utils/Debug.hpp"
#include "Log/Log.hpp"
#include "Log/LogFile.hpp"
#include "Notifications/NotificationsModule.hpp"
#include "System/Modules.hpp"
#include "Utils/Strings.hpp"

namespace Luma {
namespace Startup {
namespace {

enum class Phase
{
   Idle,
   InstallingHooks,
   Ready
};
std::atomic<Phase> phase = Phase::Idle;
std::mutex startup_mutex;
thread_local uint32_t startup_depth = 0;

const std::array SETTINGS = {
   Settings::Setting{
      .key = Settings::Core::ENABLED.key,
      .label = "Enable Luma",
      .tooltip = "Luma's changes to the image. Off shows the game's own image, everything Luma tracks keeps running.",
      .section = Settings::Section::Header,
      .default_value = true,
   },
   Settings::Setting{
      .key = Settings::Core::WORKER_THREADS.key,
      .label = "Worker Thread Count",
      .tooltip = "How many background jobs run at once: compiling shaders, dumping, loading files. Fewer leaves more of the CPU to the game.",
      .section = Settings::Section::System,
      .visibility = Settings::Visibility::Test,
      // Replaced by GetDefaultWorkerThreads
      .default_value = int32_t(1),
      .range = Settings::Range{1, 16},
   },
   Settings::Setting{
      .key = Settings::Core::SILENT_ASSERTS.key,
      .label = "Silent Asserts",
      .tooltip = "Show asserts as toasts instead of a message box that asks to break into the debugger. For games that lose input or crash "
                 "when a window takes the focus.",
      .section = Settings::Section::System,
      .visibility = Settings::Visibility::Test,
      .default_value = false,
   },
};

// A quarter of the CPU's threads, 1 to 4: the game comes first
int32_t GetDefaultWorkerThreads()
{
   return std::clamp(int32_t(std::thread::hardware_concurrency() / 4), 1, 4);
}

Hooks::D3D12::Functions GetCoreD3D12Functions()
{
   Hooks::D3D12::Functions functions = Shaders::GetD3D12Functions();
   functions |= Resources::Mirrors::GetD3D12Functions();
   functions |= Resources::Chains::GetD3D12Functions();
   functions |= Resources::Scaling::GetD3D12Functions();
   functions |= Resources::Bindings::GetD3D12Functions();
   functions |= Resources::Pool::GetD3D12Functions();
   functions |= Draw::GetD3D12Functions();
   functions |= Effects::SR::GetD3D12Functions();
   functions |= Game::Registry::GetRequestedD3D12Functions();
#if DEVELOPMENT
   functions |= Trace::Capture::GetD3D12Functions();
   functions |= Trace::Stats::D3D12::GetD3D12Functions();
#endif
   return functions;
}

// Core always hooks every DXGI function, including those requested by game events.
Hooks::DXGI::Functions GetCoreDXGIFunctions()
{
   return Hooks::DXGI::Functions().set();
}

Hooks::D3D11::Functions GetCoreFunctions()
{
   Hooks::D3D11::Functions functions;
   functions |= Shaders::GetD3D11Functions();
   functions |= Resources::LumaCBuffers::GetD3D11Functions();
   functions |= Resources::Mirrors::GetD3D11Functions();
   functions |= Resources::Chains::GetD3D11Functions();
   functions |= Resources::Scaling::GetD3D11Functions();
   functions |= Resources::Samplers::GetD3D11Functions();
   functions |= Resources::Pool::GetD3D11Functions();
   functions |= Luma::Draw::GetD3D11Functions();
#if DEVELOPMENT
   functions |= Trace::Capture::GetD3D11Functions();
#endif
   return functions;
}

Hooks::Vulkan::Functions GetCoreVulkanFunctions()
{
   return Game::Registry::GetRequestedVulkanFunctions();
}

// Install after Init and settings load, when feature declarations and defaults are known.
void InstallHooks()
{
   const Hooks::D3D11::Functions functions = GetCoreFunctions() | Game::Registry::GetRequestedFunctions();
   Log::Info("Core: {} of {} hookable D3D11 functions requested", functions.count(), functions.size());
   const ApiSet apis = Game::Registry::GetSupportedApis();
   Hooks::InstallDXGI(GetCoreDXGIFunctions() | Game::Registry::GetRequestedDXGIFunctions());
   if (apis.Has(Api::D3D11))
      Hooks::InstallD3D11(functions);
   if (apis.Has(Api::D3D12))
      Hooks::InstallD3D12(GetCoreD3D12Functions());
   if (apis.Has(Api::Vulkan))
      Hooks::InstallVulkan(GetCoreVulkanFunctions());
   Hooks::Input::Install();
}

void InitializeOnce(bool from_loader)
{
   if (IsInitialized())
      return;
   // Startup itself can load a graphics DLL or call back through the proxy.
   Hooks::DepthGuard guard(startup_depth);
   if (!guard.IsOutermost())
      return;
   std::unique_lock lock(startup_mutex, std::defer_lock);
   if (from_loader)
   {
      // The owner may need the loader lock for module lookup. Declare probes already loaded DLLs.
      if (!lock.try_lock())
         return;
   }
   else
      lock.lock();
   if (IsInitialized())
      return;
   System::Modules::Pin();
   System::Paths::Initialize();
   Log::Open(System::Paths::GetLog());
   Log::Info("Luma2 initializing in {}", Utils::Strings::ToUtf8(System::Modules::GetPath(nullptr)));
   // An old one next to the game is loaded in place of the system's: its std::mutex doesn't match the headers Luma was built with
   if (std::error_code error; std::filesystem::is_regular_file(System::Modules::GetSelfDirectory() / L"msvcp140.dll", error))
      Notifications::Post(Notifications::Kind::Warning, "Your game has a custom version of \"msvcp140.dll\" in its path, please remove it and restart the game or Luma "
                                                        "will possibly crash (there are no other side effects).");
   Hooks::ThirdPartyModules::ScanLoadedModules();
   Profile::ThreadNames::Install();

   // Core's settings first: the game's Init changes their defaults (Settings::SetDefault) and adds its own
   Settings::Register(SETTINGS, Settings::Kind::Luma);
   Settings::SetDefault(Settings::Core::WORKER_THREADS, GetDefaultWorkerThreads());
   Shaders::Register();
   Resources::Mirrors::Register();
   Resources::Chains::Register();
   Resources::Scaling::Register();
   Resources::Samplers::Register();
   Resources::Pool::Register();
   Effects::SR::Register();
   Effects::FG::Register();
   Compatibility::Register();
   Display::Swapchain::Register();
   Display::DisplayMode::Register();
   Display::Composition::RegisterSettings();
   Display::Spoofing::DXGI::Register();
   Validation::Register();
   Compatibility::ReShade::Register();
   Game::Init();
#if LUMA_USE_UE
   Engine::UE::Install();
#endif
   Game::Registry::LogDeclarations();
#if !DEVELOPMENT && !TEST
   if (const Game::DevelopmentState state = Game::Registry::GetInfo().state;
      state == Game::DevelopmentState::WorkInProgress || state == Game::DevelopmentState::NonFunctional)
      Notifications::Post(state == Game::DevelopmentState::NonFunctional ? Notifications::Kind::Error : Notifications::Kind::Warning,
         "You are playing a mod that is either non functional or non finished. Proceed at your own risk.\nReporting issues is generally "
         "not necessary unless you were asked for testing.");
#endif
#ifdef LUMA_PROJECT_NAME
   System::Paths::ResolveRoots(LUMA_PROJECT_NAME);
#else
   System::Paths::ResolveRoots(Game::Registry::GetInfo().name);
#endif
   Resources::LumaCBuffers::Register();
   Resources::Database::RegisterRuntimeDefaults();
   {
      // A copy tag of Core's entries is made only while one of their readers runs
      constexpr auto SR = [] { return Effects::SR::IsActive(); };
      constexpr auto FG = [] { return Effects::FG::ShouldGenerate(); };
      constexpr auto BOTH = [] { return Effects::SR::IsActive() || Effects::FG::ShouldGenerate(); };
      for (const uint64_t name_hash : {Resources::Database::Scene::DEPTH, Resources::Database::Scene::MOTION_VECTORS})
         Resources::Database::SetReader(name_hash, BOTH);
      for (const uint64_t name_hash : {Resources::Database::Sr::COLOR, Resources::Database::Sr::OUTPUT, Resources::Database::Sr::EXPOSURE, Resources::Database::Sr::REACTIVE, Resources::Database::Sr::TRANSPARENCY})
         Resources::Database::SetReader(name_hash, SR);
      for (const uint64_t name_hash : {Resources::Database::Fg::HUDLESS, Resources::Database::Fg::UI})
         Resources::Database::SetReader(name_hash, FG);
   }
   Display::Composition::RegisterResources();
   // After Core's cbuffers, whose names a file can't take
   Effects::Bloom::RegisterResources();
   Effects::SMAA::RegisterResources();
   Effects::XeGTAO::RegisterResources();
   Effects::Bloom::RegisterShaders();
   Effects::SMAA::RegisterShaders();
   Effects::XeGTAO::RegisterShaders();
   Resources::Textures::Register();
   // The recipes' settings, before the saved values load
   Shaders::Patching::Register();
   const std::filesystem::path settings_path = System::Paths::GetConfig();
   UI::Input::Initialize();
   UI::Initialize();
   if (!Settings::Storage::Load(settings_path))
      Log::Warning("Core: {} couldn't be read, using default settings", Utils::Strings::ToUtf8(settings_path));
   // Written on first boot, so every setting can be edited by hand
   else if (std::error_code error; !std::filesystem::exists(settings_path, error) && !Settings::Storage::Save(settings_path))
      Log::Warning("Core: {} couldn't be created", Utils::Strings::ToUtf8(settings_path));
   Settings::RecordLaunchValues();
#if LUMA_USE_UE
   Engine::UE::Finalize();
#endif
   Display::Swapchain::ApplyLaunchSettings();
   UI::SaveSettingsTo(settings_path);
   // LumaSettings with what the settings bound to it loaded, for the draws before the first present
   Resources::LumaCBuffers::MarkSettingsDirty();
   System::Jobs::SetThreadCount(uint32_t(Settings::Get(Settings::Core::WORKER_THREADS)));
   Notifications::SetSilentAsserts(Settings::Get(Settings::Core::SILENT_ASSERTS));
   Settings::AddChangeListener([](const Settings::Setting& setting, const Settings::Value& value) {
      if (setting.key == Settings::Core::WORKER_THREADS.key)
         System::Jobs::SetThreadCount(uint32_t(std::get<int32_t>(value)));
      else if (setting.key == Settings::Core::SILENT_ASSERTS.key)
         Notifications::SetSilentAsserts(std::get<bool>(value));
   });

   Shaders::Start();
   // A missing shared composition shader means the installation is broken.
   if (!Resources::Database::Find(Display::Composition::VERTEX_SHADER) || !Resources::Database::Find(Display::Composition::PIXEL_SHADER))
      Notifications::Post(Notifications::Kind::Error, "Some of the shader files are missing from the \"Luma\" folder, or failed to compile for some unknown reason, "
                                                      "please re-install the mod.");
   // From here on, loads can satisfy pending declarations. Earlier loads are found by
   // Declare's initial InstallPending and Compatibility::Start's module scan.
   phase = Phase::InstallingHooks;
   InstallHooks();
   Compatibility::Start();
#if DEVELOPMENT
   Mcp::Start();
#endif
   phase = Phase::Ready;
}
} // namespace

void Initialize()
{
   InitializeOnce(false);
}

void InitializeFromLoader()
{
   InitializeOnce(true);
}

bool CanProcessModuleLoads()
{
   return phase != Phase::Idle;
}

bool IsInitialized()
{
   return phase == Phase::Ready;
}

void Unload()
{
   // Initialize pins Luma's dll: only a Luma that never initialized gets here, with just the creation exports hooked
   Hooks::Scope::SetBypass(true);
   if (Hooks::UninstallAll(false).NeedsModule())
      Log::Error("Core: too late to keep Luma's dll loaded");
   Log::Info("Luma2 unloaded");
   Log::Close();
}
} // namespace Startup

BOOL WINAPI DllMain(HMODULE module, DWORD reason, LPVOID reserved)
{
   switch (reason)
   {
   case DLL_PROCESS_ATTACH: Loader::Attach(module); break;
   case DLL_PROCESS_DETACH: Loader::Detach(reserved != nullptr); break;
   }
   return TRUE;
}
} // namespace Luma
