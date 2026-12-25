#include "Luma.hpp"
#include "Rain.hpp"
#include "Temporal.hpp"
#include "Resources/D3D11/D3D11Mirrors.hpp"
#include "Shaders/D3D11/D3D11Variants.hpp"

using namespace Luma;
using Microsoft::WRL::ComPtr;

struct Luma::Game::GameDeviceData
{
   Temporal temporal;
   RainLayer rain;
};

namespace {

using Game::DrawResult;
using Game::D3D11::Call;
using Math::uint2;
namespace DB = Resources::Database;
namespace Scaling = Resources::Scaling;
namespace Mirrors = Resources::Mirrors;
namespace SR = Effects::SR;

constexpr uint32_t TAA[] = {0x0DF0A97D};
constexpr uint32_t RAIN[] = {0x047D130B};
constexpr uint32_t LINEAR_DEPTH[] = {0x2A2468D3};
constexpr uint32_t AO[] = {0xC86DCBDA};
constexpr uint32_t LIGHTS[] = {0x2100CE9B, 0xA315F1E7, 0x4B8E0FF8};
constexpr uint32_t BLUR[] = {0x4F4B7B50, 0xDF1C6BD2};
constexpr uint32_t POST[] = {0x982A3A44, 0x8D509D86, 0x37FAF8C5, 0x91A3307D, 0xFF665135, 0x75DFE4B0, 0x18EF8C72, 0x1B6C8C68};
constexpr uint32_t OUTPUT[] = {0xDD4C5B74, 0xD92625B9};

Game::Temporal* GetTemporal(ID3D11DeviceContext* context)
{
   if (context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) return nullptr;
   ComPtr<ID3D11Device> device;
   context->GetDevice(&device);
   auto* data = Devices::Find(device.Get());
   return data && data->game ? &data->game->temporal : nullptr;
}

UINT BufferSize(ID3D11Resource* resource)
{
   D3D11_RESOURCE_DIMENSION dimension;
   resource->GetType(&dimension);
   if (dimension != D3D11_RESOURCE_DIMENSION_BUFFER) return 0;
   D3D11_BUFFER_DESC desc;
   static_cast<ID3D11Buffer*>(resource)->GetDesc(&desc);
   return desc.BindFlags & D3D11_BIND_CONSTANT_BUFFER ? desc.ByteWidth : 0;
}

void OnMap(ID3D11DeviceContext* context, ID3D11Resource* resource, UINT, D3D11_MAP type, UINT, D3D11_MAPPED_SUBRESOURCE& mapped)
{
   if (BufferSize(resource) != 256) return;
   if (auto* t = GetTemporal(context)) t->buffers.OnMap(context, resource, type, mapped);
}

bool OnUnmap(ID3D11DeviceContext* context, ID3D11Resource* resource, UINT)
{
   if (BufferSize(resource) != 256) return false;
   if (auto* t = GetTemporal(context)) t->buffers.OnUnmap(context, resource);
   return false;
}

void OnDestroyed(ID3D11Device* device, const ID3D11Resource* resource)
{
   if (auto* data = Devices::Find(device); data && data->game) data->game->temporal.buffers.OnResourceDestroyed(resource);
}

bool OnUpdate(ID3D11DeviceContext* context, ID3D11Resource* resource, UINT, const D3D11_BOX* box, const void* bytes, UINT, UINT, UINT flags)
{
   const auto size = BufferSize(resource);
   if (!bytes || (size != 256 && size != 768)) return false;
   if (auto* t = GetTemporal(context))
   {
      if (size == 256)
         t->buffers.OnUpdateSubresource(resource, box, bytes, flags);
      else if (!box && !t->viewport.x)
         t->ReadView(bytes);
   }
   return false;
}

ComPtr<ID3D11ShaderResourceView> Input(const Call& call, UINT slot)
{
   ComPtr<ID3D11ShaderResourceView> view;
   call.context->PSGetShaderResources(slot, 1, &view);
   return view;
}

ComPtr<ID3D11RenderTargetView> Target(const Call& call)
{
   ComPtr<ID3D11RenderTargetView> view;
   call.context->OMGetRenderTargets(1, &view, nullptr);
   return view;
}

ComPtr<ID3D11Resource> Resource(ID3D11View* view)
{
   ComPtr<ID3D11Resource> resource;
   if (view) view->GetResource(&resource);
   return resource;
}

D3D11_TEXTURE2D_DESC Describe(ID3D11Resource* resource)
{
   D3D11_TEXTURE2D_DESC desc{};
   ComPtr<ID3D11Texture2D> texture;
   if (resource && SUCCEEDED(resource->QueryInterface(IID_PPV_ARGS(&texture)))) texture->GetDesc(&desc);
   return desc;
}

uint2 Size(ID3D11View* view)
{
   const auto desc = Describe(Resource(view).Get());
   return {desc.Width, desc.Height};
}

auto Texture(const Call& call, uint64_t key, uint2 size, DXGI_FORMAT format, UINT bind = D3D11_BIND_RENDER_TARGET)
{
   return DB::GetTexture(call.device, key, size.x, size.y, format, D3D11_BIND_SHADER_RESOURCE | bind);
}

bool Dispatch(const Call& call, uint64_t shader, const DB::D3D11::Texture& output, uint2 size, std::initializer_list<ID3D11ShaderResourceView*> inputs, ID3D11Buffer* cb = nullptr)
{
   if (!DB::HasShader(call.device, shader)) return false;
   Draw::D3D11::StateStack stack{.mask = Draw::COMPUTE};
   stack.mask.targets = true;
   Draw::D3D11::Save(call.context, stack);
   call.context->OMSetRenderTargets(0, nullptr, nullptr);
   DB::BindShader(call.context, shader);
   if (cb) call.context->CSSetConstantBuffers(0, 1, &cb);
   call.context->CSSetUnorderedAccessViews(0, 1, output.uav.GetAddressOf(), nullptr);
   call.context->CSSetShaderResources(0, UINT(inputs.size()), inputs.begin());
   call.context->Dispatch((size.x + 7) / 8, (size.y + 7) / 8, 1);
   Draw::D3D11::Restore(call.context, stack);
   return true;
}

DrawResult LinearDepth(const Call& call)
{
   DB::TagBoundSRV(call.context, ShaderStage::Pixel, 0, "ffxv_gbuffer"_h);
   return DrawResult::None;
}

// The G-buffer's high stencil nibble marks vegetation. The AO shader reads
// zero from an unbound t7 when the mask is disabled or unavailable.
ComPtr<ID3D11ShaderResourceView> Foliage(const Call& call)
{
   auto depth = DB::FindResource(call.device, "ffxv_gbuffer"_h);
   if (!depth.tagged || !Settings::Get<bool>("EnableVBAO") || !Settings::Get<bool>("EnableVBAOFoliageMask")) return nullptr;
   const auto desc = Describe(depth.resource.Get());
   if (desc.Format != DXGI_FORMAT_R32G8X24_TYPELESS || desc.SampleDesc.Count != 1) return nullptr;
   D3D11_SHADER_RESOURCE_VIEW_DESC view{};
   view.Format = DXGI_FORMAT_X32_TYPELESS_G8X24_UINT;
   view.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
   view.Texture2D.MipLevels = 1;
   ComPtr<ID3D11ShaderResourceView> stencil;
   if (FAILED(call.device->CreateShaderResourceView(depth.resource.Get(), &view, stencil.GetAddressOf()))) return nullptr;
   const auto size = Size(Target(call).Get());
   const auto mask = Texture(call, "ffxv_foliage"_h, size, DXGI_FORMAT_R8_UINT, D3D11_BIND_UNORDERED_ACCESS);
   return mask && Dispatch(call, "FFXV_FoliageMask"_h, *mask, size, {stencil.Get()}) ? mask->srv : nullptr;
}

DrawResult Lighting(const Call& call)
{
   const auto hash = call.hashes[size_t(ShaderStage::Pixel)];
   const bool ao = hash == AO[0];
   if (!Settings::IsEnabled() || (ao ? !call.variant_stages.Has(ShaderStage::Pixel) : !Settings::Get<bool>("DirectionalShadows"))) return DrawResult::None;
   const auto noise = DB::FindTexture(call.device, "fast_noise"_h);
   if (!noise) return DrawResult::None;
   const auto shader = hash == LIGHTS[0] ? "Directional_Light"_h : hash == LIGHTS[1] ? "Directional_Light_CSM"_h
                                                                                     : "Directional_Light_CSM_AO"_h;
   if (!ao && !DB::HasShader(call.device, shader)) return DrawResult::None;
   Draw::D3D11::StateStack stack{.mask = Draw::FULL_GRAPHICS};
   Draw::D3D11::Save(call.context, stack);
   if (ao)
   {
      const auto mask = Foliage(call);
      Shaders::Variants::D3D11::BindRequestedResources(call.context, call.variant_stages);
      call.context->PSSetShaderResources(7, 1, mask.GetAddressOf());
   }
   else
      DB::BindShader(call.context, shader);
   call.context->PSSetShaderResources(ao ? 6 : 42, 1, noise->srv.GetAddressOf());
   Draw::RunOriginal(call);
   Draw::D3D11::Restore(call.context, stack);
   return DrawResult::Replaced;
}

DrawResult CaptureRain(const Call& call)
{
   return Settings::IsEnabled() && SR::IsActive() && call.device_data->game->rain.Capture(call, Settings::Get<bool>("RainAfterDoF") ? Game::RainComposition::AfterDoF : Game::RainComposition::AfterAA) ? DrawResult::Replaced : DrawResult::None;
}

void EndScaling(DeviceData& data)
{
   auto device = std::get<ID3D11Device*>(data.device);
   if (Scaling::IsActive(device)) Scaling::End(device);
   // The engine recycles the same scene textures before AA on the next frame.
   Mirrors::InvalidateScaledMirrors(device, false);
   data.game->temporal.scaling = false;
}

bool Resolve(const Call& call, ID3D11RenderTargetView* target, bool sr)
{
   auto& data = *call.device_data;
   auto& t = data.game->temporal;
   auto& rain = data.game->rain;
   ComPtr<ID3D11Buffer> cb;
   call.context->PSGetConstantBuffers(0, 1, &cb);
   if (!cb) return false;
   auto aa = t.buffers.Read<Game::TemporalAA>(cb.Get());
   if (!aa) aa = Resources::CBufferReadback::D3D11::Read<Game::TemporalAA>(call.context, ShaderStage::Pixel, 0, 0);
   if (!aa) return false;
   rain.jitter_x = aa->jitter.x;
   rain.jitter_y = aa->jitter.y;
   const auto size = Size(target);
   if (!size.x || size.x != aa->screen.x || size.y != aa->screen.y || size.x != t.viewport.x || size.y != t.viewport.y) return false;
   auto depth = Input(call, 3), velocity = Input(call, 6);
   if (!depth || !velocity || !Input(call, 0)) return false;
   t.camera.jitter_pixels = {rain.jitter_x * size.x, rain.jitter_y * size.y};
   data.SetRenderResolution(size, &t.camera);
   const auto mv = Texture(call, "ffxv_velocity"_h, size, DXGI_FORMAT_R32G32_FLOAT, D3D11_BIND_UNORDERED_ACCESS);
   if (!mv || !Dispatch(call, "FFXV_MotionVec_Decode"_h, *mv, size, {velocity.Get(), depth.Get()}, cb.Get())) return false;
   DB::TagBoundSRV(call.context, ShaderStage::Pixel, 3, DB::Scene::DEPTH);
   DB::TagResource(call.context, DB::Scene::MOTION_VECTORS, mv->resource.Get());
   // Frame generation alone keeps the game's TAA.
   if (!sr) return false;
   const auto output = data.GetResolutions().output;
   // Supersampling and DLAA both resolve on the game's grid.
   const bool upscale = size.x < output.x && size.y < output.y && Scaling::IsEnabled();
   const auto dest = upscale ? output : size;
   const auto color = Texture(call, "ffxv_resolved"_h, dest, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_UNORDERED_ACCESS);
   if (!color) return false;
   DB::TagBoundSRV(call.context, ShaderStage::Pixel, 0, DB::Sr::COLOR);
   DB::TagResource(call.context, DB::Sr::OUTPUT, color->resource.Get());
   if (!Effects::SR::Draw(call.context, {.output_size = dest, .render_size = size, .reset = t.reset || color->created})) return false;
   // SSR reads the original TAA result next frame, even when post passes
   // consume a larger mirror. Never resize the integer history MRT.
   if (!(upscale ? Draw::D3D11::Scale(call.context, color->srv.Get(), target) : Draw::D3D11::Copy(call.context, color->srv.Get(), target)))
      return false;
   t.jitter_uv = {rain.jitter_x, rain.jitter_y};
   if (upscale)
   {
      Scaling::SetTargetResolution(call.device, output);
      Scaling::Begin(call.device);
      auto* scaled = Mirrors::SeedScaledTarget(call.device, target, TAA[0]);
      if (scaled && Draw::D3D11::Copy(call.context, color->srv.Get(), scaled))
      {
         t.scaling = true;
         data.MarkPass(PassMarker::Upscaling);
      }
      else
         EndScaling(data);
   }
   return true;
}

DrawResult Taa(const Call& call)
{
   auto& data = *call.device_data;
   auto& rain = data.game->rain;
   data.MarkPass(PassMarker::Taa);
   rain.capture_closed = true;
   const auto target = Target(call);
   if (!target || data.HasPass(PassMarker::Sr)) return DrawResult::None;
   const bool sr = SR::IsActive();
   const bool resolved = Settings::IsEnabled() && (sr || Effects::FG::ShouldGenerate()) && Resolve(call, target.Get(), sr);
   if (!resolved)
   {
      if (!rain.pending) return DrawResult::None;
      Draw::RunOriginal(call);
   }
   rain.resolved = true;
   if (rain.WantsComposition(Game::RainComposition::AfterAA))
   {
      auto* effective = Mirrors::D3D11::GetEffectiveView(target.Get());
      rain.Composite(call, effective, Size(effective));
   }
   return DrawResult::Replaced;
}

DrawResult Post(const Call& call)
{
   auto& data = *call.device_data;
   auto& t = data.game->temporal;
   auto& rain = data.game->rain;
   const auto hash = call.hashes[size_t(ShaderStage::Pixel)];
   if (hash == 0x75DFE4B0 || hash == 0x18EF8C72 || hash == 0xDD4C5B74)
   {
      t.tonemapped = true;
      data.MarkPass(PassMarker::MainPostProcessing);
   }
   if (hash == 0x1B6C8C68)
   {
      // Output Scaled also copies intermediate render-sized textures before the final output.
      if (t.scaling && t.tonemapped)
      {
         const auto target = Target(call);
         auto* original = Mirrors::D3D11::FindOriginalView(target.Get());
         const auto size = Size(original ? original : target.Get());
         const auto output = data.GetResolutions().output;
         if (size.x >= output.x && size.y >= output.y)
         {
            Shaders::Variants::D3D11::BindRequestedResources(call.context, call.variant_stages);
            Draw::RunOriginal(call);
            EndScaling(data);
            return DrawResult::Replaced;
         }
      }
      return DrawResult::None;
   }
   if (!rain.WantsComposition(Game::RainComposition::AfterDoF)) return DrawResult::None;
   if (hash == 0x982A3A44)
   {
      auto target = Target(call);
      Shaders::Variants::D3D11::BindRequestedResources(call.context, call.variant_stages);
      Draw::RunOriginal(call);
      rain.Composite(call, target.Get(), Size(target.Get()));
      return DrawResult::Replaced;
   }
   // DoF may be omitted. Blend only into the full scene at t0, never into a bloom mip.
   const auto scene = Input(call, 0);
   const auto size = Size(scene.Get());
   const auto dims = data.GetResolutions();
   const auto expected = t.scaling ? dims.output : dims.render;
   if (scene && size.x == expected.x && size.y == expected.y)
   {
      D3D11_SHADER_RESOURCE_VIEW_DESC desc;
      scene->GetDesc(&desc);
      D3D11_RENDER_TARGET_VIEW_DESC view{};
      view.Format = desc.Format;
      view.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
      ComPtr<ID3D11RenderTargetView> target;
      if (desc.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2D && !desc.Texture2D.MostDetailedMip && SUCCEEDED(call.device->CreateRenderTargetView(Resource(scene.Get()).Get(), &view, &target)))
         rain.Composite(call, target.Get(), size);
   }
   return DrawResult::None;
}

// The scene before the UI, which the game draws over the output.
DrawResult Output(const Call& call)
{
   if (call.hashes[size_t(ShaderStage::Pixel)] == 0xDD4C5B74) Post(call);
   Shaders::Variants::D3D11::BindRequestedResources(call.context, call.variant_stages);
   Draw::RunOriginal(call);
   DB::TagBoundRTV(call.context, 0, DB::Fg::HUDLESS, DB::Tag::Copy);
   return DrawResult::Replaced;
}

DrawResult ScreenBlur(const Call& call)
{
   if (!call.dispatch || call.dispatch->arguments || !call.variant_stages.Has(ShaderStage::Compute)) return DrawResult::None;
   const bool horizontal = call.hashes[size_t(ShaderStage::Compute)] == BLUR[0];
   const auto dims = call.device_data->GetResolutions();
   const bool scaled = call.device_data->game->temporal.scaling;
   const double x = scaled ? double(dims.output.x) / dims.render.x : 1.;
   const double y = scaled ? double(dims.output.y) / dims.render.y : 1.;
   // Game groups have borders for the Gaussian taps, leaving 96 or 48
   // outputs. The replacement writes 64 texels along either axis.
   Shaders::Variants::D3D11::BindRequestedResources(call.context, call.variant_stages);
   call.context->Dispatch(UINT(std::ceil(call.dispatch->x * x * (horizontal ? 1.5 : 1.) - 1e-4)), UINT(std::ceil(call.dispatch->y * y * (horizontal ? 1. : 0.75) - 1e-4)), 1);
   return DrawResult::Replaced;
}

void OnPresent(DeviceData& data, IDXGISwapChain*)
{
   auto& t = data.game->temporal;
   if (t.scaling) EndScaling(data);
   t.reset = !data.HasPass(PassMarker::Sr);
   t.viewport = {};
   t.tonemapped = false;
   t.jitter_uv = {};
   data.game->rain.ResetFrame();
}

void UpdateInstance(CB::LumaInstanceData& cb, const Game::GameDeviceData* game, const Resolutions&)
{
   cb.GameData.IsUpscaling = game && game->temporal.scaling;
   cb.GameData.TemporalJitterUV = game ? game->temporal.jitter_uv : Math::float2{};
}

using Resources::LumaCBuffers::cb_luma_global_settings;
using Settings::Range;
using Settings::Sources::Binding;
const Settings::Setting SETTINGS[] = {
   {.key = "BloomStrength", .label = "Bloom Strength", .category = "Rendering", .default_value = 1.f, .range = Range{0.f, 2.f}, .source = Binding{&cb_luma_global_settings.GameSettings.BloomStrength}, .live = true},
   {.key = "VignetteStrength", .label = "Vignette Strength", .category = "Rendering", .default_value = 1.f, .range = Range{0.f, 2.f}, .source = Binding{&cb_luma_global_settings.GameSettings.VignetteStrength}, .live = true},
   {.key = "Sharpness", .label = "Sharpness", .category = "Rendering", .default_value = 0.3f, .range = Range{0.f, 1.f}, .source = Binding{&cb_luma_global_settings.GameSettings.Sharpness}, .live = true},
   {.key = "EnableDoF", .label = "Depth of Field", .category = "Rendering", .default_value = true, .source = Binding{&cb_luma_global_settings.GameSettings.EnableDoF}, .live = true},
   {.key = "EnableVBAO", .label = "Visibility Bitmask Ambient Occlusion", .category = "Rendering", .default_value = true, .source = Binding{&cb_luma_global_settings.GameSettings.EnableVBAO}, .live = true},
   {.key = "EnableVBAOFoliageMask", .label = "VBAO Foliage Mask", .category = "Rendering", .visibility = Settings::Visibility::Test, .default_value = true, .source = Binding{&cb_luma_global_settings.GameSettings.EnableVBAOFoliageMask}, .live = true},
   {.key = "VBAOFoliageBlend", .label = "VBAO Foliage Blend", .category = "Rendering", .visibility = Settings::Visibility::Test, .default_value = 0.75f, .range = Range{0.f, 1.f}, .source = Binding{&cb_luma_global_settings.GameSettings.VBAOFoliageBlend}, .live = true},
   {.key = "VBAOThicknessScale", .label = "VBAO Thickness Scale", .category = "Rendering", .visibility = Settings::Visibility::Test, .default_value = 0.15f, .range = Range{0.f, 1.f}, .source = Binding{&cb_luma_global_settings.GameSettings.VBAOThicknessScale}, .live = true},
   {.key = "DirectionalShadows", .label = "Directional Shadows", .category = "Rendering", .default_value = false, .live = true},
   {.key = "RainAfterDoF", .label = "Composite Rain After Depth of Field", .category = "Rendering", .default_value = false, .live = true},
};

std::optional<std::string> RequiresVbao()
{
   if (!Settings::Get<bool>("EnableVBAO")) return "Requires visibility bitmask ambient occlusion.";
   return {};
}

std::optional<std::string> RequiresSR()
{
   if (!SR::IsActive()) return "Rain is separated only with Super Resolution active.";
   return {};
}

const Settings::Compatibility::Rule RULES[] = {
   {.id = "ffxv_rain", .setting = "RainAfterDoF", .check = RequiresSR},
   {.id = "ffxv_mask", .setting = "EnableVBAOFoliageMask", .check = RequiresVbao},
   {.id = "ffxv_blend", .setting = "VBAOFoliageBlend", .check = RequiresVbao},
   {.id = "ffxv_thickness", .setting = "VBAOThicknessScale", .check = RequiresVbao},
};
static_assert(offsetof(CB::LumaGlobalSettings, FrameIndex) == 3 * 16 + 4);
} // namespace

void Luma::Game::Init()
{
   SetInfo({.version = "2.0.0", .description = "Final Fantasy XV HDR, Super Resolution and post-processing controls. Enable TAA in the game for Super Resolution."});
   Settings::Register(SETTINGS);
   Settings::Compatibility::Register(RULES);
   Settings::SetDefault(Display::Keys::LINK_OS_WHITE_LEVEL, false);
   Settings::SetDefault(Display::Keys::SPOOF_SDR_DISPLAY, true);
#if DEVELOPMENT
   Settings::SetDefault(Display::Keys::COMPOSITION_SPLIT_VIEW_NATIVE, true);
#endif
   Shaders::Defines::Add({.name = "FFXV_TONEMAP_PRECISION", .label = "HDR Tonemap Precision", .tooltip = "0 fixed pivot, 1 inflection, 2 maximum curvature.", .default_value = 0, .range = Range{0, 2}});
   Shaders::Defines::Add({.name = "FFXV_AO_TEMPORAL", .label = "Temporal Ambient Occlusion", .default_value = true});
   Shaders::Patching::SetRecipeDefaultEnabled("SM5/PS/FFXV_Dithering_Fixes.recipe.yml", true);
   SetOptions({
      .cbuffers = {.settings_slot = 13, .data_slot = 12, .update_luma_instance_data = UpdateInstance},
      .draw = {.pipeline_state_readback = true},
      .textures = {.load = true},
      .samplers = {.upgrade = true},
      // CoC is generated from jittered depth on the render grid. An empty seed
      // excludes it from indirect propagation. Both tonemappers need float
      // output even without SR, as the game uses R10G10B10A2 on its SDR path.
      .chains = {.mode = Resources::Chains::Mode::DirectAndIndirect,
         .seeds = {{0xF6FD9C57, {}}, {0x75DFE4B0, {.rtv_slots = {0}, .scale = true}}, {0x18EF8C72, {.rtv_slots = {0}, .scale = true}}}},
      .scaling = {.mode = Resources::Scaling::Mode::ResourcesAndViewports},
      .swapchain = {.mode = Display::Swapchain::Mode::Mirror, .hdr_output = Display::Swapchain::OutputMode::ScRgb, .borderless = true},
      .composition = {.post_process_space = 1, .early_display_encoding = false, .vanilla_encoding = 0, .gamma_correction = 0, .gamut_mapping = 1, .ui_draw_type = 2},
      .sr = {.enable = true, .hdr = true, .inverted_depth = false, .mvs_jittered = false, .auto_exposure = true},
      .fg = {.enable = true},
      .device_data = GameDeviceDataType::Of<GameDeviceData>(),
      .supported_apis = {Api::D3D11},
   });
   Resources::Upgrade::SetRules({.formats = {DXGI_FORMAT_R10G10B10A2_UNORM}, .size_filters = Resources::Upgrade::SizeFilters::All});
   for (auto name : {"ffxv_gbuffer", "ffxv_foliage", "ffxv_rain", "ffxv_velocity", "ffxv_resolved"})
      Resources::Database::RegisterRuntimeTexture(name);
   SetEvents(Events{.on_present = OnPresent});
   SetEvents(D3D11::Events{.on_resource_destroyed = OnDestroyed, .on_map = OnMap, .on_unmap = OnUnmap, .on_update_subresource = OnUpdate, .on_shader_draw = {{TAA, Taa}, {RAIN, CaptureRain}, {LINEAR_DEPTH, LinearDepth}, {AO, Lighting}, {LIGHTS, Lighting}, {BLUR, ScreenBlur}, {POST, Post}, {OUTPUT, Output}}});
#if DEVELOPMENT
   Shaders::Database::SetDebugName("TAA", TAA);
   static constexpr std::pair<uint32_t, std::string_view> NAMES[] = {
      {0x75DFE4B0, "Tonemap"},
      {0x18EF8C72, "Tonemap_TitleScreen"},
      {0x1040DAB1, "MotionVectorDecode"},
      {0x1B6C8C68, "Output Scaled"},
      {0x850830F0, "Dirt"},
      {0xFF665135, "Bloom Highpass"},
      {0xD1F0305E, "Bloom Blur3Tap"},
      {0xDB66D833, "Bloom Blur5Tap"},
      {0x2558DE2F, "Bloom Blur9Tap"},
      {0x6150AEF2, "Bloom Blur17Tap"},
      {0x1B5AC203, "Bloom Blur33Tap"},
      {0x635313E0, "Bloom Blur65Tap"},
      {0xA6FC2BA8, "Bloom Copy"},
      {0x22F93AE1, "Bloom ConstantColor"},
      {0xDDF4077E, "Bloom Composite"},
      {0xBBC1036C, "Bloom GlareVignette"},
      {0xB6934A17, "Bloom GlareVignette Spark"},
   };
   for (const auto& [hash, name] : NAMES)
      Shaders::Database::SetDebugName(name, {&hash, 1});
#endif
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID reserved)
{
   return Luma::DllMain(module, reason, reserved);
}
