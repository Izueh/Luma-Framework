#include "Trace/DebugDraw.hpp"
#include "Trace/DebugDrawInternal.hpp"

#if DEVELOPMENT
#include <algorithm>
#include <charconv>
#include <format>

#include "Utils/DXGI/DXGIFormat.hpp"

namespace Luma {
namespace Trace {
namespace DebugDraw {
namespace Detail {
std::atomic<bool> active = false;
std::atomic<bool> pass_active = false;
std::atomic<uintptr_t> target_address = 0;
std::atomic<uint64_t> target_generation = 1;
std::atomic<int32_t> frame_instance_counter = 0;
std::atomic<int32_t> expected_local_offset = 0;
std::mutex mutex;
std::string target_id;
std::optional<PassTarget> pass_target;
ViewMode last_view_mode = ViewMode::RenderTarget;
uint32_t last_view_slot = 0;
Options current_options;
SnapshotInfo snapshot_info;
bool captured_this_frame = false;
bool captured_prev_frame = false;

bool MatchesPassIdentity(const PassTarget& target, const Options& options, uint64_t pipeline_hash, uint32_t shader_hash, uintptr_t native_object,
   uint32_t current_thread_id)
{
   if (options.filter_by_thread && target.thread_id != 0 && target.thread_id != current_thread_id)
      return false;
   if (options.match_native_object && target.native_object != 0 && target.native_object != native_object)
      return false;
   if (target.hash != 0)
      return pipeline_hash == target.hash;
   if (target.shader_hash != 0)
      return shader_hash == target.shader_hash;
   return false;
}

bool IsDisplayCompositionTargetLocked()
{
   return pass_target && pass_target->luma_pass == "Luma Display Composition";
}

bool HasFreshSnapshotLocked()
{
   if (!current_options.auto_clear_texture)
      return snapshot_info.valid;
   return captured_this_frame || (captured_prev_frame && IsDisplayCompositionTargetLocked());
}

bool IsFloatFormat(DXGI_FORMAT format)
{
   const Utils::Format::DXGI::Encoding encoding = Utils::Format::DXGI::GetEncoding(format);
   return encoding == Utils::Format::DXGI::Encoding::SFloat || encoding == Utils::Format::DXGI::Encoding::UFloat;
}

bool IsLinearFormat(DXGI_FORMAT format)
{
   return Utils::Format::DXGI::GetEncoding(format) != Utils::Format::DXGI::Encoding::UnormSrgb;
}

DXGI_FORMAT GetReadableSrvFormat(DXGI_FORMAT format, bool stencil, DXGI_FORMAT* forced_resource_format)
{
   if (forced_resource_format)
      *forced_resource_format = DXGI_FORMAT_UNKNOWN;
   switch (format)
   {
   case DXGI_FORMAT_D16_UNORM:
   case DXGI_FORMAT_R16_TYPELESS:
      return stencil ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_R16_UNORM;
   case DXGI_FORMAT_D24_UNORM_S8_UINT:
   case DXGI_FORMAT_R24G8_TYPELESS:
   case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
      if (forced_resource_format)
         *forced_resource_format = DXGI_FORMAT_R24G8_TYPELESS;
      return stencil ? DXGI_FORMAT_X24_TYPELESS_G8_UINT : DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
   case DXGI_FORMAT_D32_FLOAT:
   case DXGI_FORMAT_R32_TYPELESS:
      return stencil ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_R32_FLOAT;
   case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
   case DXGI_FORMAT_R32G8X24_TYPELESS:
   case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
      if (forced_resource_format)
         *forced_resource_format = DXGI_FORMAT_R32G8X24_TYPELESS;
      return stencil ? DXGI_FORMAT_X32_TYPELESS_G8X24_UINT : DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
   default: break;
   }
   const DXGI_FORMAT typeless = Utils::Format::DXGI::GetTypeless(format);
   if (typeless == format && typeless != DXGI_FORMAT_UNKNOWN)
      return Utils::Format::DXGI::GetDefaultTyped(typeless);
   return format;
}

uintptr_t ParseAddress(std::string_view text)
{
   if (text.starts_with("0x") || text.starts_with("0X"))
      text.remove_prefix(2);
   uintptr_t value = 0;
   const auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), value, 16);
   return ec == std::errc() && ptr == text.data() + text.size() ? value : 0;
}
} // namespace Detail

namespace {
std::string_view GetStageName(ShaderStage stage)
{
   constexpr std::string_view NAMES[] = {"VS", "HS", "DS", "GS", "PS", "CS", "AS", "MS"};
   return NAMES[size_t(stage)];
}

std::string_view GetModeName(ViewMode mode)
{
   switch (mode)
   {
   case ViewMode::RenderTarget: return "RTV";
   case ViewMode::ShaderResource: return "SRV";
   case ViewMode::UnorderedAccess: return "UAV";
   case ViewMode::Depth: return "DSV";
   case ViewMode::Stencil: return "Stencil";
   default: return "Resource";
   }
}

bool IsDepthOrStencilMode(ViewMode mode)
{
   return mode == ViewMode::Depth || mode == ViewMode::Stencil;
}
} // namespace

// Targeting and lifecycle
bool IsActive()
{
   return Detail::active.load(std::memory_order_relaxed);
}

void SetTarget(std::string resource_id)
{
   const uintptr_t address = Detail::ParseAddress(resource_id);
   std::scoped_lock lock(Detail::mutex);
   if (Detail::pass_target && IsDepthOrStencilMode(Detail::pass_target->mode))
      Detail::current_options.red_only = false;
   Detail::current_options.freeze_inputs = false;
   Detail::pass_target.reset();
   Detail::pass_active.store(false, std::memory_order_release);
   Detail::frame_instance_counter.store(0, std::memory_order_relaxed);
   Detail::target_generation.fetch_add(1, std::memory_order_release);
   Detail::target_id = address ? std::move(resource_id) : std::string();
   Detail::target_address.store(address, std::memory_order_release);
   Detail::active.store(address != 0, std::memory_order_release);
   Detail::ClearD3D11StateLocked(true);
   Detail::ClearD3D12StateLocked();
   Detail::snapshot_info = {};
   Detail::captured_this_frame = false;
   Detail::captured_prev_frame = false;
}

std::string GetTarget()
{
   std::scoped_lock lock(Detail::mutex);
   return Detail::target_id;
}

void SetPassTarget(PassTarget target)
{
   std::scoped_lock lock(Detail::mutex);
   const bool prev_depth_stencil = Detail::pass_target && IsDepthOrStencilMode(Detail::pass_target->mode);
   const bool next_depth_stencil = IsDepthOrStencilMode(target.mode);
   if (next_depth_stencil)
   {
      Detail::current_options.red_only = true;
      Detail::current_options.mip_level = 0;
      target.slot = 0;
      target.mip = 0;
   }
   else
   {
      if (prev_depth_stencil)
         Detail::current_options.red_only = false;
      Detail::current_options.mip_level = int32_t(target.mip);
   }
   // Unfreeze inputs automatically every time we swap the target pass (matching Luma 1.0)
   Detail::current_options.freeze_inputs = false;
   Detail::last_view_mode = target.mode;
   Detail::last_view_slot = target.slot;
   Detail::target_id.clear();
   Detail::target_address.store(0, std::memory_order_release);
   Detail::pass_target = std::move(target);
   Detail::frame_instance_counter.store(0, std::memory_order_relaxed);
   Detail::expected_local_offset.store(Detail::pass_target->instance, std::memory_order_relaxed);
   Detail::target_generation.fetch_add(1, std::memory_order_release);
   Detail::pass_active.store(true, std::memory_order_release);
   Detail::active.store(true, std::memory_order_release);
   Detail::ClearD3D11StateLocked(true);
   Detail::ClearD3D12StateLocked();
   Detail::snapshot_info = {};
   Detail::captured_this_frame = false;
   Detail::captured_prev_frame = false;
}

void SetShaderHashTarget(uint32_t shader_hash, ShaderStage stage)
{
   if (shader_hash == 0)
   {
      Clear();
      return;
   }
   PassTarget target;
   // Manual shader-hash entry clears pipeline_hash & native_object so it matches any PSO/object with that shader hash (matching 1.0)
   target.hash = 0;
   target.shader_hash = shader_hash;
   target.native_object = 0;
   target.stage = stage;
   target.instance = -1;
   target.mode = stage == ShaderStage::Compute ? ViewMode::UnorderedAccess : (stage == ShaderStage::Pixel ? ViewMode::RenderTarget : ViewMode::ShaderResource);
   SetPassTarget(std::move(target));
}

std::optional<PassTarget> GetPassTarget()
{
   std::scoped_lock lock(Detail::mutex);
   return Detail::pass_target;
}

bool IsPassTarget(const PassTarget& target)
{
   if (!Detail::pass_active.load(std::memory_order_relaxed))
      return false;
   std::scoped_lock lock(Detail::mutex);
   return Detail::pass_target && *Detail::pass_target == target;
}

bool IsSamePass(const PassTarget& target)
{
   if (!Detail::pass_active.load(std::memory_order_relaxed))
      return false;
   std::scoped_lock lock(Detail::mutex);
   return Detail::pass_target && Detail::pass_target->SamePass(target);
}

ViewMode GetLastViewMode()
{
   std::scoped_lock lock(Detail::mutex);
   return Detail::last_view_mode;
}

uint32_t GetLastViewSlot()
{
   std::scoped_lock lock(Detail::mutex);
   return Detail::last_view_slot;
}

std::string DescribeTarget()
{
   std::scoped_lock lock(Detail::mutex);
   if (Detail::pass_target)
   {
      const PassTarget& t = *Detail::pass_target;
      const std::string view = IsDepthOrStencilMode(t.mode) ? std::string(GetModeName(t.mode)) : std::format("{}{}", GetModeName(t.mode), t.slot);
      const std::string inst = t.instance < 0 ? "last" : std::format("#{}", t.instance);
      if (!t.luma_pass.empty())
         return std::format("{} {} ({})", t.luma_pass, inst, view);
      if (t.shader_hash != 0 && t.hash != 0 && t.hash != uint64_t(t.shader_hash))
         return std::format("{} 0x{:08X} [PSO 0x{:016X}] {} ({})", GetStageName(t.stage), t.shader_hash, t.hash, inst, view);
      const uint64_t id = t.shader_hash != 0 ? uint64_t(t.shader_hash) : t.hash;
      return std::format("{} 0x{:08X} {} ({})", GetStageName(t.stage), id, inst, view);
   }
   if (!Detail::target_id.empty())
      return std::format("texture {}", Detail::target_id);
   return {};
}

SnapshotInfo GetSnapshotInfo()
{
   std::scoped_lock lock(Detail::mutex);
   return Detail::snapshot_info;
}

void Clear()
{
   std::scoped_lock lock(Detail::mutex);
   if (Detail::pass_target && IsDepthOrStencilMode(Detail::pass_target->mode))
      Detail::current_options.red_only = false;
   Detail::current_options.freeze_inputs = false;
   Detail::target_id.clear();
   Detail::target_address.store(0, std::memory_order_release);
   Detail::pass_target.reset();
   Detail::pass_active.store(false, std::memory_order_release);
   Detail::frame_instance_counter.store(0, std::memory_order_relaxed);
   Detail::target_generation.fetch_add(1, std::memory_order_release);
   Detail::active.store(false, std::memory_order_release);
   Detail::ClearD3D11StateLocked(true);
   Detail::ClearD3D12StateLocked();
   Detail::snapshot_info = {};
   Detail::captured_this_frame = false;
   Detail::captured_prev_frame = false;
}

void ResetFrame()
{
   Detail::frame_instance_counter.store(0, std::memory_order_relaxed);
   if (!IsActive())
      return;
   std::scoped_lock lock(Detail::mutex);
   Detail::captured_prev_frame = Detail::captured_this_frame;
   // Clear at the end of every frame if auto_clear_texture is enabled and re-capture it in the next frame if it's still available (matching 1.0)
   if (Detail::current_options.auto_clear_texture && !Detail::captured_this_frame)
   {
      Detail::ClearD3D11StateLocked(false);
      Detail::ClearD3D12StateLocked();
      Detail::snapshot_info.valid = false;
   }
   Detail::captured_this_frame = false;
}

// Display options
Options GetOptions()
{
   std::scoped_lock lock(Detail::mutex);
   return Detail::current_options;
}

void SetOptions(const Options& options)
{
   std::scoped_lock lock(Detail::mutex);
   const bool freeze_changed = Detail::current_options.freeze_inputs != options.freeze_inputs;
   if (Detail::current_options.auto_clear_texture != options.auto_clear_texture && !options.auto_clear_texture)
   {
      // Keep snapshot_info if valid
   }
   Detail::current_options = options;
   if (freeze_changed)
      Detail::ResetD3D11FrozenInputsLocked();
}

uint32_t PackFlags(const Options& options, uint32_t dimension_bits)
{
   uint32_t flags = dimension_bits;
   if (options.fullscreen) flags |= (1u << 0);
   if (options.render_resolution_scale) flags |= (1u << 1);
   if (options.show_alpha) flags |= (1u << 2);
   if (options.premultiply_alpha) flags |= (1u << 3);
   if (options.invert_colors) flags |= (1u << 4);
   if (options.linear_to_gamma) flags |= (1u << 5);
   if (options.gamma_to_linear) flags |= (1u << 6);
   if (options.flip_y) flags |= (1u << 7);
   if (options.do_saturate) flags |= (1u << 8);
   if (options.red_only) flags |= (1u << 9);
   if (options.background_passthrough) flags |= (1u << 10);
   if (options.do_abs) flags |= (1u << 15);
   if (options.zoom_4x) flags |= (1u << 16);
   if (options.bilinear) flags |= (1u << 17);
   if (options.tonemap) flags |= (1u << 18);
   if (options.srgb) flags |= (1u << 19);
   if (options.uv_to_pixel_space) flags |= (1u << 20);
   if (options.denormalize) flags |= (1u << 21);
   return flags;
}

Options ResolveBindOptions(const Options& options, DXGI_FORMAT view_format)
{
   Options effective = options;
   // Match Luma 1.0 auto_gamma logic (applied non-destructively so user settings aren't overwritten)
   if (effective.auto_gamma && view_format != DXGI_FORMAT_UNKNOWN)
   {
      if (!Detail::IsLinearFormat(view_format))
      {
         effective.gamma_to_linear = true;
         effective.linear_to_gamma = false;
      }
      else
      {
         effective.linear_to_gamma = false;
         effective.gamma_to_linear = false;
      }
   }
   // Match Luma 1.0: disable tonemapping when saturating or viewing non-float formats
   if (effective.do_saturate || !Detail::IsFloatFormat(view_format))
      effective.tonemap = false;
   return effective;
}
} // namespace DebugDraw
} // namespace Trace
} // namespace Luma
#endif
