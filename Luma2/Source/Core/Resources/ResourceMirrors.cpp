#include "Resources/ResourceMirrors.hpp"
#include "Resources/ResourceKeys.hpp"

#include <array>
#include <atomic>
#include <mutex>
#include <unordered_map>

#include "Display/Swapchain.hpp"
#include "Game/GameRegistry.hpp"
#include "Resources/SamplerMirrors.hpp"
#include "Settings/Settings.hpp"
#include "Settings/SettingsRegistry.hpp"
#include "Log/Log.hpp"
#include "Utils/DXGI/DXGIFormat.hpp"

namespace Luma {
namespace Resources {
namespace Mirrors {
namespace {

std::atomic<bool> upgrades = true;
std::atomic<uint32_t> mirrors = 0;
std::atomic<int64_t> bytes = 0;
std::atomic<uint32_t> views = 0;
std::atomic<uint32_t> in_place = 0;
std::atomic<int64_t> in_place_saved_bytes = 0;
std::atomic<uint32_t> in_place_resized = 0;

const std::array SETTINGS = {
   Settings::Setting{
      .key = Resources::Keys::UPGRADES.key,
      .label = "Texture Upgrades",
      .tooltip = "Luma's higher precision copies of the game's textures (mirrors) in place of the game's. Off shows the game's own formats; the mirrors are "
                 "kept, so switching back is immediate. Textures upgraded in place (a game's rules may ask for it) stay upgraded.",
      .section = Settings::Section::Resources,
      .visibility = Settings::Visibility::Development,
      .default_value = true,
      // Only textures upgraded in place wait for the next launch
      .requires_restart = [](const Settings::Setting& setting) { return in_place.load(std::memory_order_relaxed) > 0 && Settings::ChangedSinceLaunch(setting); },
      .is_visible = [] { return IsSupported() && IsNeeded(); },
   },
};

#if DEVELOPMENT
// Never held with another lock
std::mutex infos_mutex;
std::unordered_map<const void*, Info> infos;
#endif

bool UsesD3D11Swapchain(Display::Swapchain::Mode mode)
{
   return Game::Registry::GetSupportedApis().Has(Api::D3D11) && Display::Swapchain::GetMode() == mode;
}
} // namespace

bool IsSupported()
{
   return Game::Registry::HasSupportedApi({Api::D3D11, Api::D3D12});
}

void Register()
{
   Settings::Register(SETTINGS, Settings::Kind::Luma);
   Settings::AddChangeListener([](const Settings::Setting& setting, const Settings::Value& value) {
      if (setting.key == Resources::Keys::UPGRADES.key)
         upgrades = std::get<bool>(value);
   });
}

bool IsNeeded()
{
   return Upgrade::IsNeeded() || Chains::IsNeeded() || Scaling::IsNeeded() || UsesD3D11Swapchain(Display::Swapchain::Mode::InPlace);
}

bool IsSwapping()
{
   return Settings::IsEnabled() && upgrades.load(std::memory_order_relaxed);
}

bool HasAnyMirrors()
{
   return mirrors.load(std::memory_order_relaxed) != 0;
}

Hooks::D3D11::Functions GetD3D11Functions()
{
   using enum Hooks::D3D11::Function;
   Hooks::D3D11::Functions functions;
   if (UsesD3D11Swapchain(Display::Swapchain::Mode::Mirror))
   {
      for (const Hooks::D3D11::Function function : {CreateShaderResourceView, CreateRenderTargetView, CreateUnorderedAccessView, GetTextureDesc})
         functions.set(size_t(function));
   }
   if (!IsNeeded())
      return functions;
   // Made with the textures and their views, swapped at every bind of a view, followed by writes, copies and clears
   for (const Hooks::D3D11::Function function :
      {CreateTexture1D, CreateTexture2D, CreateTexture3D, CreateShaderResourceView, CreateRenderTargetView, CreateUnorderedAccessView, CreateDepthStencilView,
         VSSetShaderResources, HSSetShaderResources, DSSetShaderResources, GSSetShaderResources, PSSetShaderResources, CSSetShaderResources,
         CSSetUnorderedAccessViews, OMSetRenderTargets, OMSetRenderTargetsAndUnorderedAccessViews, Map, Unmap, UpdateSubresource, CopyResource, CopySubresourceRegion,
         ResolveSubresource, ClearRenderTargetView, ClearDepthStencilView, ClearUnorderedAccessViewUint, ClearUnorderedAccessViewFloat, ClearView})
      functions.set(size_t(function));
   // Textures upgraded in place report the game's format
   const Upgrade::Rules& rules = Upgrade::GetRules();
   if (rules.method == Upgrade::Method::InPlace && rules.spoof_description)
      functions.set(size_t(GetTextureDesc));
   return functions;
}

Hooks::D3D12::Functions GetD3D12Functions()
{
   using enum Hooks::D3D12::Function;
   Hooks::D3D12::Functions functions;
   // Made with the resources, their views by descriptor, swapped at copies into shader-visible heaps, render target binds, copies and
   // clears; barriers given to the mirrors too; pipelines drawing into them get a format variant at the draw. A converting copy binds
   // back the root signature's, the targets' and the fixed state the game set.
   if (IsNeeded())
   {
      for (const Hooks::D3D12::Function function : {CreateResource, CreateDescriptorHeap, CreateView, CopyDescriptors, ResourceBarrier, OMSetRenderTargets, Copy,
              Clear, Reset, ClearState, SetPipelineState, Draw, ExecuteIndirect, SetRootSignature, SetDescriptorHeaps, SetFixedState})
         functions.set(size_t(function));
      // In place: the game's heaps sized for the upgraded textures, and their desc spoofed
      const Upgrade::Rules& rules = Upgrade::GetRules();
      if (rules.method == Upgrade::Method::InPlace)
      {
         functions.set(size_t(GetResourceAllocationInfo));
         if (rules.spoof_description)
            functions.set(size_t(GetResourceDesc));
      }
   }
   // Sampler mirrors the same way as views
   if (Samplers::IsNeeded())
   {
      for (const Hooks::D3D12::Function function : {CreateDescriptorHeap, CreateView, CopyDescriptors})
         functions.set(size_t(function));
   }
   return functions;
}

Stats GetStats()
{
   return {mirrors.load(), uint64_t(std::max<int64_t>(bytes.load(), 0)), views.load(), in_place.load(), uint64_t(std::max<int64_t>(in_place_saved_bytes.load(), 0)),
      in_place_resized.load()};
}

void CountInPlace(int32_t count, int64_t saved_bytes, bool resized)
{
   in_place += uint32_t(count);
   in_place_saved_bytes += saved_bytes;
   if (resized)
      in_place_resized += uint32_t(count);
}

bool HasAnyResizedInPlace()
{
   return in_place_resized.load(std::memory_order_relaxed) != 0;
}

bool HasAnyInPlace()
{
   return in_place.load(std::memory_order_relaxed) != 0;
}

void CountMirror(int32_t count, int64_t size)
{
   mirrors += uint32_t(count);
   bytes += size;
}

void CountView(int32_t count)
{
   views += uint32_t(count);
}

void LogCreationFailure(std::string_view what, HRESULT result)
{
   static std::atomic<uint32_t> failures = 0;
   if (failures++ < 8)
      Log::Warning("Mirrors: {} failed (0x{:08X}), the game's texture is used as it is", what, uint32_t(result));
}

uint64_t EstimateBytes(const Upgrade::TextureInfo& info)
{
   const uint64_t bits = Utils::Format::DXGI::GetBitsPerPixel(info.format);
   uint64_t total = 0;
   const bool volume = info.dimension == Upgrade::Dimension::Texture3D;
   for (uint32_t level = 0; level < std::max(info.levels, 1u); level++)
   {
      const uint64_t width = std::max(info.width >> level, 1u);
      const uint64_t height = std::max(info.height >> level, 1u);
      const uint64_t depth = volume ? std::max(info.depth_or_layers >> level, 1u) : info.depth_or_layers;
      total += width * height * depth * bits / 8;
   }
   return total * std::max(info.samples, 1u);
}

bool ShouldScaleToOutput(const Upgrade::TextureInfo& info, const Upgrade::FrameState& frame_state)
{
   return Scaling::ShouldScaleTexture(info, frame_state,
      {.active = true, .from_output_sized_source = true, .aspect_ratio_pixel_threshold = Upgrade::GetRules().aspect_ratio_pixel_threshold});
}

Upgrade::TextureInfo ScaleToOutput(Upgrade::TextureInfo info, const Upgrade::FrameState& frame_state)
{
   const Math::uint2 size = Scaling::ComputeScaledSize({info.width, info.height}, frame_state.render, frame_state.output);
   info.width = size.x;
   info.height = size.y;
   return info;
}

std::optional<Upgrade::TextureInfo> PlanMirror(const Upgrade::TextureInfo& info, const Upgrade::TextureInfo* existing, const Upgrade::TextureInfo* source, bool can_scale,
   const Upgrade::FrameState& frame_state)
{
   // Resized at any time
   if (existing && (existing->width != info.width || existing->height != info.height))
      return std::nullopt;
   Upgrade::TextureInfo planned = existing ? *existing : info;
   const bool scalable = can_scale && info.gpu_only && info.depth_or_layers == 1 && !info.cube && info.samples == 1 && ShouldScaleToOutput(info, frame_state);
   if (source)
   {
      // A target of the same format is only chained to be scaled
      if (!(scalable && info.format == source->format) && !Chains::CanPropagate(*source, info, Upgrade::GetRules().aspect_ratio_pixel_threshold))
         return std::nullopt;
      if (!existing)
         planned.format = Chains::GetPropagatedFormat(source->format, info.format);
   }
   else if (!existing)
   {
      const std::optional<Upgrade::UpgradeInfo> upgrade =
         Upgrade::GetUpgradeInfo(info, frame_state, {.allow_writable_sr = true, .force_format = true, .mirror = true});
      if (!upgrade && !scalable)
         return std::nullopt;
      if (upgrade)
         planned = upgrade->upgraded;
   }
   if (can_scale && ShouldScaleToOutput(planned, frame_state))
      planned = ScaleToOutput(planned, frame_state);
   if (existing && planned.width == info.width && planned.height == info.height)
      return std::nullopt;
   return planned;
}

DXGI_FORMAT GetResolveFormat(DXGI_FORMAT game_format, DXGI_FORMAT original_format, DXGI_FORMAT mirror_format)
{
   using namespace Utils::Format::DXGI;
   if (GetTypeless(game_format) == GetTypeless(mirror_format) && game_format != DXGI_FORMAT_UNKNOWN)
      return game_format;
   const DXGI_FORMAT mapped = Upgrade::GetBestViewFormat(game_format, Upgrade::ViewKind::ShaderResource, original_format, mirror_format);
   if (mapped != DXGI_FORMAT_UNKNOWN)
      return mapped;
   return IsTypeless(mirror_format) ? GetDefaultTyped(mirror_format) : mirror_format;
}

#if DEVELOPMENT
void AddInfo(const void* mirror, Info info)
{
   std::scoped_lock lock(infos_mutex);
   infos[mirror] = std::move(info);
}

void RemoveInfo(const void* mirror)
{
   std::scoped_lock lock(infos_mutex);
   infos.erase(mirror);
}

std::vector<Info> GetInfos()
{
   std::scoped_lock lock(infos_mutex);
   std::vector<Info> list;
   list.reserve(infos.size());
   for (const auto& [mirror, info] : infos)
      list.push_back(info);
   return list;
}
#endif
} // namespace Mirrors
} // namespace Resources
} // namespace Luma
