// Luma 2.0 game mod template. Search for "###" to customize.
// Neutral by default: uncomment options in Init(), or set LUMA_EXAMPLES=1 to compile the API reference below.
#include "Luma.hpp"

#include <array>
#include <string_view>

#ifndef LUMA_EXAMPLES
#define LUMA_EXAMPLES 0
#endif

#if LUMA_EXAMPLES
#include <format>
#include <optional>
#include <span>
#include <vector>

#include <wrl/client.h>

struct Luma::Game::GameDeviceData
{
   Luma::Math::float2 upscaled_render_resolution = {1.f, 1.f};
   float resolution_scale = 1.f;
};
#endif

using namespace Luma;

namespace {

// ### Update mod identity ###
constexpr std::string_view DESCRIPTION = "Luma for \"$projectname$\". Describe what the mod does here.";
constexpr std::array<std::string_view, 5> CREDITS = {
   "Main:",
   "Your name",
   "Third Party:",
   "ImGui",
   "Luma Framework",
};
constexpr std::array<Game::Link, 1> LINKS = {{
   {"Contribute on Github", "https://github.com/Filoppi/Luma-Framework"},
}};

// Shader CRC32 hashes (from Trace or Luma/Shaders/Dump); enable this declaration with its uses below.
// constexpr std::array<uint32_t, 1> SHADER_HASHES_TONEMAP = {0x12345678};
} // namespace

// API reference (compiled only when LUMA_EXAMPLES=1; delete once you know what you need).
namespace Examples {

#if LUMA_EXAMPLES
namespace {

using Game::GameDeviceData;
using Resources::LumaCBuffers::cb_luma_global_settings;
using Settings::Key;
using Settings::Range;
using Settings::Setting;
using Settings::Visibility;
using Settings::Sources::Binding;

constexpr std::array<uint32_t, 1> EXAMPLE_HASHES = {0xDEADBEEF};

// ---- Cbuffers and per-frame events ----

// Called at every draw with a Luma shader: fills the game's part of LumaData ("Resources/<Game>/Shaders/Includes/GameCBuffers.hlsl").
// LumaData is uploaded only when its bytes change. Any thread.
void UpdateLumaInstanceData(CB::LumaInstanceData& data, const GameDeviceData* game_data, const Resolutions& resolutions)
{
   if (game_data)
      data.GameData.dummy = float(resolutions.render.x) * game_data->resolution_scale;
}

void OnInitDevice(DeviceData& /*device_data*/) {}

void OnDestroyDevice(DeviceData& /*device_data*/) {}

void OnCreateSwapchain(Game::SwapchainDesc& /*desc*/) {}

void OnPresent(DeviceData& /*device_data*/, IDXGISwapChain* /*swapchain*/) {}

void OnInitSwapchain(DeviceData& device_data, IDXGISwapChain* /*swapchain*/, bool /*resize*/)
{
   if (!device_data.game)
      return;
   const uint2 output = device_data.GetResolutions().output;
   device_data.game->upscaled_render_resolution = {float(output.x), float(output.y)};
   device_data.SetRenderResolution(output);
   // Only a change made outside Present needs this so draws see it before the next Present
   Resources::LumaCBuffers::MarkSettingsDirty();
}

// Settings (saved in "Luma/Luma.toml" by category; keys are unique and don't start with "Luma." or "Defines.")

constexpr std::array<std::string_view, 3> EXAMPLE_MODES = {"Off", "Low", "High"};

bool IsExampleToggleOn()
{
   return Settings::Get<bool>("ExampleToggle");
}

// A dependent setting states why it cannot be changed.
const std::array RULES = {
   Settings::Compatibility::Rule{.id = "example.count-toggle",
      .setting = "ExampleCount",
      .check = []() -> std::optional<std::string> {
         if (IsExampleToggleOn())
            return std::nullopt;
         return "Turn on Example Toggle first";
      }},
};

std::string FormatExampleScale(const Settings::Value& value)
{
   const float scale = std::get<float>(value);
   return scale < 1.f ? std::format("Quality ({:.0f}%)", scale * 100.f) : std::format("{:.2f}x", scale);
}

// Const, not constexpr: a setting with a string default can't be constexpr
const std::array SETTINGS = {
   // Float slider bound to LumaSettings cbuffer through `parse` (0-100 on screen, 0-1 in the shader)
   Setting{
      .key = "ExampleSlider",
      .label = "Example Slider",
      .tooltip = "A float slider bound to a field of the game's LumaSettings cbuffer. Default is 50.",
      .category = "Example",
      .game_table = "Example",
      .default_value = 50.f,
      .range = Range{0.f, 100.f},
      .format = "%.0f",
      .source = Binding{&cb_luma_global_settings.GameSettings.dummy, [](float value) { return value * 0.01f; }},
      .live = true,
   },
   Setting{
      .key = "ExampleScale",
      .label = "Example Scale",
      .tooltip = "Its text is Quality (67%) below 1 and 1.57x above.",
      .category = "Example",
      .game_table = "Example",
      .default_value = 1.f,
      .range = Range{0.5f, 2.f},
      .format = &FormatExampleScale,
   },
   // Bool toggle (0 or 1 in the cbuffer)
   Setting{
      .key = "ExampleToggle",
      .label = "Example Toggle",
      .tooltip = "A bool, 0 or 1 in the shader.",
      .category = "Example",
      .game_table = "Example",
      .default_value = true,
      .source = Binding{&cb_luma_global_settings.GameSettings.dummy},
   },
   // Enum (index of its label)
   Setting{
      .key = "ExampleMode",
      .label = "Example Mode",
      .tooltip = "An enum, shown as a combo or as segments. The shader gets the index.",
      .category = "Example",
      .game_table = "Example",
      .default_value = 1,
      .enum_labels = EXAMPLE_MODES,
      .source = Binding{&cb_luma_global_settings.GameSettings.dummy},
   },
   // Int with no cbuffer source: read with Settings::Get<int32_t>("ExampleCount") or a change listener
   Setting{
      .key = "ExampleCount",
      .label = "Example Count",
      .category = "Example",
      .game_table = "Example",
      .default_value = 3,
      .range = Range{0, 10},
   },
   // Key (Windows virtual key code)
   Setting{
      .key = "ExampleKey",
      .label = "Example Key",
      .tooltip = "A keyboard key, as a Windows virtual key code.",
      .category = "Example",
      .game_table = "Example",
      .default_value = Key{VK_F8},
   },
   // String
   Setting{
      .key = "ExampleText",
      .label = "Example Text",
      .category = "Example",
      .game_table = "Example",
      .default_value = std::string("text"),
      .is_visible = &IsExampleToggleOn,
   },
   // Shown in Test and Development builds only (Release is the default)
   Setting{
      .key = "ExampleTest",
      .label = "Example Test Setting",
      .category = "Example",
      .game_table = "Example",
      .visibility = Visibility::Test,
      .default_value = false,
   },
   // Shown in Development builds only (for quick experiments, prefer DevSetting01..10 in Core/CBuffers.hlsl)
   Setting{
      .key = "ExampleDevelopment",
      .label = "Example Development Setting",
      .category = "Example",
      .game_table = "Example",
      .visibility = Visibility::Development,
      .default_value = false,
   },
};

void OnSettingChanged(const Setting& setting, const Settings::Value& /*value*/)
{
   if (setting.key == "ExampleCount")
   {
      // React to it here, or read it where it's used
   }
}

// Custom overlay content (plain settings go through the registry above)

void DrawSettings(DeviceData& /*device_data*/)
{
   UI::Widgets::Caption("A custom settings panel, drawn below the registry's settings.");
   if (UI::Widgets::Button("Example Button", UI::Widgets::ButtonKind::Secondary, "Shows a toast"))
      Notifications::Post(Notifications::Kind::Info, "Example Button clicked");
}

void DrawInfo(DeviceData& /*device_data*/)
{
   UI::Widgets::Property("Example Property", std::format("{}", Settings::Get<int32_t>("ExampleCount")));
}

void DrawAbout(DeviceData& /*device_data*/)
{
   UI::Widgets::Paragraph("Extra about text for the mod.");
}

void DrawDevelopment(DeviceData& /*device_data*/)
{
   UI::Widgets::Caption("Development tools of the mod.");
}

// Draw callbacks (return None to run the game's call, Skip to drop it, Replaced if the callback drew instead)

constexpr bool RUN_EXAMPLE = false;

Game::DrawResult OnExampleDrawD3D11(const Game::D3D11::Call& call)
{
   if (!RUN_EXAMPLE || call.draw == nullptr)
      return Game::DrawResult::None;
   const uint32_t pixel_hash = call.hashes[size_t(ShaderStage::Pixel)];
   if (pixel_hash == EXAMPLE_HASHES[0])
   {
      // Custom textures loaded from Resources/<Game>/Textures/ are looked up by filename hash:
      if (call.device)
      {
         if (const auto noise = Resources::Database::FindTexture(call.device, "fast_noise"_h))
         {
            [[maybe_unused]] ID3D11ShaderResourceView* noise_srv = noise->srv.Get(); // Held by "noise".
         }
      }
      if (call.device && call.device_data && !Resources::Scaling::IsActive(call.device))
      {
         Resources::Scaling::SetTargetResolution(call.device, call.device_data->GetResolutions().output);
         Resources::Scaling::Begin(call.device);
      }
      Resources::Database::BindShader(call.context, "Example_PS"_h, {.custom_data_3 = 1.f});
      Draw::RunOriginal(call);
      if (call.device)
         Resources::Scaling::End(call.device);
      return Game::DrawResult::Replaced;
   }
   Shaders::Variants::UseOriginal(call.context, ShaderStage::Pixel);
   Display::DisplayMode::SetGameHdr(true);
   return Game::DrawResult::None;
}

Game::DrawResult OnExampleDrawD3D12(const Game::D3D12::Call& call)
{
   if (!RUN_EXAMPLE || call.draw == nullptr)
      return Game::DrawResult::None;
   (void)Resources::Scaling::GetViewport(call.command_list);
   Shaders::Variants::UseOriginal(call.command_list);
   return Game::DrawResult::None;
}

template <typename Call>
Game::DrawResult OnVariantDraw(const Call&)
{
   return Game::DrawResult::None;
}

template <typename Call>
Game::DrawResult OnDrawOrDispatch(const Call&)
{
   return Game::DrawResult::None;
}

// ---- D3D11 events ----

namespace D3D11Events {

void OnCreateShader(ID3D11Device* /*device*/, ShaderStage /*stage*/, uint32_t /*hash*/, std::span<const uint8_t> /*bytecode*/, ID3D11DeviceChild* /*shader*/) {}

void OnCreateBuffer(ID3D11Device*, D3D11_BUFFER_DESC& /*desc*/, const D3D11_SUBRESOURCE_DATA*& /*initial_data*/) {}

void OnInitBuffer(ID3D11Device*, const D3D11_BUFFER_DESC& /*desc*/, const D3D11_SUBRESOURCE_DATA* /*initial_data*/, ID3D11Buffer* /*buffer*/) {}

void OnCreateTexture2D(ID3D11Device*, D3D11_TEXTURE2D_DESC1& /*desc*/, const D3D11_SUBRESOURCE_DATA*& /*initial_data*/) {}

void OnInitTexture2D(ID3D11Device*, const D3D11_TEXTURE2D_DESC1& /*desc*/, const D3D11_SUBRESOURCE_DATA* /*initial_data*/, ID3D11Texture2D* /*texture*/) {}

void OnResourceDestroyed(ID3D11Device*, const ID3D11Resource* /*resource*/) {}

void OnInitShaderResourceView(ID3D11Device*, ID3D11Resource* /*resource*/, const D3D11_SHADER_RESOURCE_VIEW_DESC1* /*desc*/, ID3D11ShaderResourceView* /*view*/) {}

void OnInitRenderTargetView(ID3D11Device*, ID3D11Resource* /*resource*/, const D3D11_RENDER_TARGET_VIEW_DESC1* /*desc*/, ID3D11RenderTargetView* /*view*/) {}

void OnInitUnorderedAccessView(ID3D11Device*, ID3D11Resource* /*resource*/, const D3D11_UNORDERED_ACCESS_VIEW_DESC1* /*desc*/, ID3D11UnorderedAccessView* /*view*/) {}

void OnInitDepthStencilView(ID3D11Device*, ID3D11Resource* /*resource*/, const D3D11_DEPTH_STENCIL_VIEW_DESC* /*desc*/, ID3D11DepthStencilView* /*view*/) {}

void OnViewDestroyed(ID3D11Device*, const ID3D11View* /*view*/) {}

void OnCreateSamplerState(ID3D11Device*, D3D11_SAMPLER_DESC& /*desc*/) {}

bool OnBindRenderTargets(ID3D11DeviceContext*, UINT /*count*/, ID3D11RenderTargetView** /*views*/, ID3D11DepthStencilView*& /*depth_stencil*/) { return false; }

bool OnBindRenderTargetsAndUnorderedAccessViews(ID3D11DeviceContext*, UINT /*count*/, ID3D11RenderTargetView** /*views*/, ID3D11DepthStencilView*& /*depth_stencil*/,
   UINT /*uav_start*/, UINT /*uav_count*/, ID3D11UnorderedAccessView** /*uavs*/, const UINT* /*initial_counts*/) { return false; }

void OnMap(ID3D11DeviceContext*, ID3D11Resource* /*resource*/, UINT /*subresource*/, D3D11_MAP /*type*/, UINT /*flags*/, D3D11_MAPPED_SUBRESOURCE& /*mapped*/) {}

bool OnUnmap(ID3D11DeviceContext*, ID3D11Resource* /*resource*/, UINT /*subresource*/) { return false; }

void OnUnmapped(ID3D11DeviceContext*, ID3D11Resource* /*resource*/, UINT /*subresource*/) {}

bool OnUpdateSubresource(ID3D11DeviceContext*, ID3D11Resource* /*resource*/, UINT /*subresource*/, const D3D11_BOX* /*box*/, const void* /*data*/, UINT /*row_pitch*/,
   UINT /*depth_pitch*/, UINT /*copy_flags*/) { return false; }

bool OnCopyResource(ID3D11DeviceContext*, ID3D11Resource* /*destination*/, ID3D11Resource* /*source*/) { return false; }

bool OnCopySubresourceRegion(ID3D11DeviceContext*, ID3D11Resource* /*destination*/, UINT /*destination_subresource*/, UINT /*x*/, UINT /*y*/, UINT /*z*/,
   ID3D11Resource* /*source*/, UINT /*source_subresource*/, const D3D11_BOX* /*box*/, UINT /*copy_flags*/) { return false; }

bool OnResolveSubresource(ID3D11DeviceContext*, ID3D11Resource* /*destination*/, UINT /*destination_subresource*/, ID3D11Resource* /*source*/, UINT /*source_subresource*/,
   DXGI_FORMAT /*format*/) { return false; }

bool OnClearRenderTargetView(ID3D11DeviceContext*, ID3D11RenderTargetView* /*view*/, const FLOAT /*color*/[4]) { return false; }

bool OnClearView(ID3D11DeviceContext*, ID3D11View* /*view*/, const FLOAT /*color*/[4], const D3D11_RECT* /*rects*/, UINT /*rect_count*/) { return false; }

void OnBindConstantBuffers(ID3D11DeviceContext*, ShaderStage /*stage*/, UINT /*start*/, UINT /*count*/, ID3D11Buffer** /*buffers*/, UINT* /*first_constant*/,
   UINT* /*num_constants*/)
{
}

void OnBindViewports(ID3D11DeviceContext*, UINT /*count*/, const D3D11_VIEWPORT* /*viewports*/) {}

void OnBindScissorRects(ID3D11DeviceContext*, UINT /*count*/, const D3D11_RECT* /*rects*/) {}

void OnBindBlendState(ID3D11DeviceContext*, ID3D11BlendState* /*state*/, const FLOAT /*blend_factor*/[4], UINT /*sample_mask*/) {}

void OnBindDepthStencilState(ID3D11DeviceContext*, ID3D11DepthStencilState* /*state*/, UINT /*stencil_ref*/) {}

void OnClearState(ID3D11DeviceContext*) {}

void OnFinishCommandList(ID3D11DeviceContext*, BOOL /*restore*/, ID3D11CommandList* /*command_list*/) {}

bool OnExecuteCommandList(ID3D11DeviceContext*, ID3D11CommandList* /*command_list*/, BOOL /*restore*/) { return false; }
} // namespace D3D11Events

// ---- D3D12 events ----

namespace D3D12Events {

void OnPresent(IDXGISwapChain* /*swapchain*/, ID3D12CommandQueue* /*queue*/) {}
} // namespace D3D12Events

// ---- Optional D3D11 events ----

namespace D3D11Events {

void OnCreateBlendState(ID3D11Device*, D3D11_BLEND_DESC1& /*desc*/) {}

void OnBindVertexBuffers(ID3D11DeviceContext*, UINT /*start*/, UINT /*count*/, ID3D11Buffer* const* /*buffers*/, const UINT* /*strides*/, const UINT* /*offsets*/) {}

void OnBindIndexBuffer(ID3D11DeviceContext*, ID3D11Buffer* /*buffer*/, DXGI_FORMAT /*format*/, UINT /*offset*/) {}

bool OnCopyStructureCount(ID3D11DeviceContext*, ID3D11Buffer* /*destination*/, UINT /*destination_offset*/, ID3D11UnorderedAccessView* /*source*/) { return false; }

void OnInitDeferredContext(ID3D11Device*, ID3D11DeviceContext* /*context*/) {}

void OnDeferredContextDestroyed(ID3D11Device*, const ID3D11DeviceContext* /*context*/) {}
} // namespace D3D11Events

// ---- Bytecode patching ----

std::optional<std::vector<uint8_t>> PatchShader(ShaderStage /*stage*/, uint32_t /*hash*/, std::span<const uint8_t> /*code*/, std::span<const uint8_t> /*container*/)
{
   return std::nullopt;
}
} // namespace

void Register(Game::Options& options)
{
   Shaders::Database::SetDebugName("Example", EXAMPLE_HASHES);
   Shaders::Files::AddRedirect("Example", EXAMPLE_HASHES);
   Shaders::Defines::Add({
      .name = "EXAMPLE_DEFINE",
      .label = "Example Define",
      .tooltip = "A shader define of the game.\n0 - Off\n1 - On",
      .default_value = 1,
      .range = Range{0, 1},
      .visibility = Visibility::Release,
   });

   Settings::Register(SETTINGS);
   Settings::Compatibility::Register(RULES);
   Settings::AddChangeListener(&OnSettingChanged);

   options.cbuffers.update_luma_instance_data = &UpdateLumaInstanceData;
   options.device_data = Game::GameDeviceDataType::Of<GameDeviceData>();
   options.patching.patch_sync = nullptr;
   options.patching.patch_async = &PatchShader;

   Game::SetEvents(Game::Events{
      .on_init_device = &OnInitDevice,
      .on_destroy_device = &OnDestroyDevice,
      .on_create_swapchain = &OnCreateSwapchain,
      .on_init_swapchain = &OnInitSwapchain,
      .on_present = &OnPresent,
      .on_draw_settings = &DrawSettings,
      .on_draw_info = &DrawInfo,
      .on_draw_about = &DrawAbout,
      .on_draw_development = &DrawDevelopment,
   });
   Game::SetEvents(Game::D3D11::Events{
      .on_create_shader = &D3D11Events::OnCreateShader,
      .on_create_buffer = &D3D11Events::OnCreateBuffer,
      .on_init_buffer = &D3D11Events::OnInitBuffer,
      .on_create_texture_2d = &D3D11Events::OnCreateTexture2D,
      .on_init_texture_2d = &D3D11Events::OnInitTexture2D,
      .on_resource_destroyed = &D3D11Events::OnResourceDestroyed,
      .on_init_shader_resource_view = &D3D11Events::OnInitShaderResourceView,
      .on_init_render_target_view = &D3D11Events::OnInitRenderTargetView,
      .on_init_unordered_access_view = &D3D11Events::OnInitUnorderedAccessView,
      .on_init_depth_stencil_view = &D3D11Events::OnInitDepthStencilView,
      .on_view_destroyed = &D3D11Events::OnViewDestroyed,
      .on_create_sampler_state = &D3D11Events::OnCreateSamplerState,
      .on_create_blend_state = &D3D11Events::OnCreateBlendState,
      .on_bind_render_targets = &D3D11Events::OnBindRenderTargets,
      .on_bind_render_targets_and_unordered_access_views = &D3D11Events::OnBindRenderTargetsAndUnorderedAccessViews,
      .on_bind_constant_buffers = &D3D11Events::OnBindConstantBuffers,
      .on_bind_viewports = &D3D11Events::OnBindViewports,
      .on_bind_scissor_rects = &D3D11Events::OnBindScissorRects,
      .on_bind_blend_state = &D3D11Events::OnBindBlendState,
      .on_bind_depth_stencil_state = &D3D11Events::OnBindDepthStencilState,
      .on_bind_vertex_buffers = &D3D11Events::OnBindVertexBuffers,
      .on_bind_index_buffer = &D3D11Events::OnBindIndexBuffer,
      .on_clear_state = &D3D11Events::OnClearState,
      .on_map = &D3D11Events::OnMap,
      .on_unmap = &D3D11Events::OnUnmap,
      .on_unmapped = &D3D11Events::OnUnmapped,
      .on_update_subresource = &D3D11Events::OnUpdateSubresource,
      .on_copy_resource = &D3D11Events::OnCopyResource,
      .on_copy_subresource_region = &D3D11Events::OnCopySubresourceRegion,
      .on_copy_structure_count = &D3D11Events::OnCopyStructureCount,
      .on_resolve_subresource = &D3D11Events::OnResolveSubresource,
      .on_clear_render_target_view = &D3D11Events::OnClearRenderTargetView,
      .on_clear_view = &D3D11Events::OnClearView,
      .on_variant_draw = &OnVariantDraw<Game::D3D11::Call>,
      .on_shader_draw = {{EXAMPLE_HASHES, &OnExampleDrawD3D11}},
      .on_draw_or_dispatch = &OnDrawOrDispatch<Game::D3D11::Call>,
      .on_init_deferred_context = &D3D11Events::OnInitDeferredContext,
      .on_deferred_context_destroyed = &D3D11Events::OnDeferredContextDestroyed,
      .on_finish_command_list = &D3D11Events::OnFinishCommandList,
      .on_execute_command_list = &D3D11Events::OnExecuteCommandList,
   });
   Game::SetEvents(Game::D3D12::Events{
      .on_present = &D3D12Events::OnPresent,
      .on_variant_draw = &OnVariantDraw<Game::D3D12::Call>,
      .on_shader_draw = {{EXAMPLE_HASHES, &OnExampleDrawD3D12}},
      .on_draw_or_dispatch = &OnDrawOrDispatch<Game::D3D12::Call>,
   });
}
#else
void Register(Game::Options&) {}
#endif
} // namespace Examples

// Runs under the loader lock: only declare options/hooks here (no DLL loads, threads, or D3D objects).
void Luma::Game::Init()
{
   SetInfo({
      // Defaults to the Visual Studio project name (LUMA_PROJECT_NAME) when left empty
      // .name = "$projectname$",
      .version = "1.0.0",
      .description = DESCRIPTION,
      .credits = CREDITS,
      .links = LINKS,
      // Shown in About. Publishing builds warn users at start for WorkInProgress and NonFunctional.
      .state = DevelopmentState::WorkInProgress,
   });

   // Shaders::Database::SetDebugName("Tonemap", SHADER_HASHES_TONEMAP);
   // Shaders::Files::AddRedirect("Tonemap", SHADER_HASHES_TONEMAP);

   // Shaders::Defines::Add({.name = "TONEMAP_TYPE", .label = "Tonemap Type", .tooltip = "0 - Vanilla SDR\n1 - Luma HDR", .default_value = 1, .range = Settings::Range{0, 1}});
   // With LUMA_EXAMPLES=1, these declarations are available as Examples::SETTINGS and Examples::OnSettingChanged.
   // Settings::Register(Examples::SETTINGS);
   // Settings::AddChangeListener(&Examples::OnSettingChanged);

   // Override Core defaults when the game needs non-default behavior:
   // Settings::SetDefault(Display::Keys::PAPER_WHITE, 250.f);
   // Settings::SetDefault(Display::Keys::UI_PAPER_WHITE, 250.f);
   // Settings::SetDefault(Display::Keys::HDR_METADATA, true);
   // Settings::SetDefault(Display::Keys::OUTPUT_MODE, 1); // 0 Auto, 1 HDR10, 2 scRGB, 3 SDR
   // Settings::SetDefault(Display::Keys::SWAPCHAIN_FLIP_MODEL, true);
   // Settings::SetDefault(Display::Keys::SWAPCHAIN_TEARING, true);
   // Settings::SetDefault(Display::Keys::SUPPRESS_FOCUS_LOSS, false);
   // Settings::SetDefault(Compatibility::ReShade::Keys::LOAD_RESHADE, true);

   Options options = {
      .cbuffers = {
         .settings_slot = 13,
         .data_slot = 12,
         // .update_luma_instance_data = &Examples::UpdateLumaInstanceData, // Requires LUMA_EXAMPLES=1
         // .restore_after_draw = false,
      },
      // .draw = {.viewports = false, .blend = false, .depth = false},
      // .bindings = {.d3d12_space = 100, .static_samplers = false},
      // .textures = {.load = false},
      // .samplers = {.upgrade = false, .upgrade_comparison = false, .force_upgrade_linear = false},
      // .chains = {.mode = Resources::Chains::Mode::None, .seeds = {}},
      // .scaling = {.mode = Resources::Scaling::Mode::None}, // ResourcesAndViewports or ViewportsOnly to enable
      // .patching = {.patch_sync = nullptr, .patch_async = nullptr},
      .swapchain = {
         .mode = Display::Swapchain::Mode::Mirror, // Mirror, InPlace, or Native
         .hdr_output = Display::Swapchain::OutputMode::Hdr10, // Sdr, Hdr10, or ScRgb
         // .borderless = true,
      },
      // ### Update display composition defaults for the game ###
      .composition = {
         .post_process_space = 0, // 0 Gamma, 1 Linear, 2 Linear until UI, 3 PQ
         .early_display_encoding = false,
         .vanilla_encoding = 0, // 0 sRGB, 1 Gamma 2.2
         .gamma_correction = 1, // 0 sRGB, 1 Gamma 2.2, 2..4 hybrid
         .gamut_mapping = 0, // 0 None, 1 Auto, 2 SDR BT.709, 3 HDR BT.2020
         .ui_draw_type = 0, // 0 Raw, 1 Direct Custom, 2 Direct Inverse, 3 Separate
      },
      // .sr = {.enable = false, .hdr = true, .inverted_depth = false}, // Luma's own SR
      // .fg = {.enable = false}, // Luma's own frame generation (reads Scene::DEPTH and Scene::MOTION_VECTORS, as SR does; optional Fg::HUDLESS and Fg::UI)
      // .compatibility = {.sr = {.force_hdr = true}, .mirror_resources = true}, // Game-shipped SR/FG compatibility
      // .device_data = GameDeviceDataType::Of<GameDeviceData>(), // Requires LUMA_EXAMPLES=1
      // .notifications = {.silent_asserts = true}, // Asserts as toasts, for a game that loses input when a message box shows
      // .supported_apis = {Api::D3D11}, // Only the APIs the game uses (both by default)
   };

   Examples::Register(options);
   SetOptions(options);

   // Texture format upgrades (16-bit float mirrors):
   // Resources::Upgrade::SetRules({
   //    // Mirror (default): Luma's copies swapped in, the game's textures untouched. InPlace: the game's textures themselves
   //    // upgraded, no copies; their GetDesc reports the game's desc unless spoof_description is false.
   //    // .method = Resources::Upgrade::Method::InPlace,
   //    .formats = {
   //       DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_FORMAT_R10G10B10A2_TYPELESS,
   //       DXGI_FORMAT_R11G11B10_FLOAT,
   //       // DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, DXGI_FORMAT_R8G8B8A8_TYPELESS,
   //       // DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, DXGI_FORMAT_B8G8R8A8_TYPELESS,
   //    },
   //    // .depth_formats = {},
   //    .size_filters = Resources::Upgrade::SizeFilters::SwapchainResolution | Resources::Upgrade::SizeFilters::SwapchainAspectRatio,
   //    // Also available: RenderResolution, RenderAspectRatio, CustomAspectRatio, CustomSize, All
   //    // .custom_aspect_ratios = {16.f / 9.f},
   //    // .aspect_ratio_pixel_threshold = 1,
   //    // .lut = {.size = UINT32_MAX, .dimensions = Resources::Upgrade::LutDimensions::_2D},
   //    // .custom_dimensions = {{.filter = {1920, 1080}, .size = {3840, 2160}}}, // Resize matching 1920x1080 textures
   // });

   // With LUMA_EXAMPLES=1 (replace Examples::Register rather than registering twice):
   // SetEvents(Events{.on_init_swapchain = &Examples::OnInitSwapchain, .on_present = &Examples::OnPresent, .on_draw_settings = &Examples::DrawSettings});
   // SetEvents(D3D11::Events{.on_shader_draw = {{Examples::EXAMPLE_HASHES, &Examples::OnExampleDrawD3D11}}});
   // SetEvents(D3D12::Events{.on_shader_draw = {{Examples::EXAMPLE_HASHES, &Examples::OnExampleDrawD3D12}}});
   // Settings::Compatibility::Register(Examples::RULES); // Why a setting cannot be changed
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID reserved)
{
   return Luma::DllMain(module, reason, reserved);
}
