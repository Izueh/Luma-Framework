#include "Trace/D3D12/D3D12Capture.hpp"

#if DEVELOPMENT
#include "Trace/Trace.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <format>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <Windows.h>
#include <wrl/client.h>

#include "Resources/ResourceBindings.hpp"
#include "Resources/D3D12/D3D12Mirrors.hpp"
#include "Resources/D3D12/D3D12ResourceDatabase.hpp"
#include "Resources/ResourceMirrors.hpp"
#include "Resources/ResourceDatabase.hpp"
#include "Utils/Format.hpp"
#include "Hooks/ObjectLifetime.hpp"
#include "Resources/D3D12/D3D12Descriptors.hpp"
#include "Shaders/D3D12/D3D12Database.hpp"
#include "Shaders/D3D12/D3D12Variants.hpp"
#include "Shaders/ShaderDatabase.hpp"
#include "Shaders/ShaderVariants.hpp"
#include "Shaders/ShaderStore.hpp"
#include "Trace/StateNames.hpp"
#include "Trace/CbufferTracker.hpp"
#include "Utils/Strings.hpp"

namespace Luma {
namespace Trace {
namespace Capture {
namespace D3D12 {
namespace {
using Resources::Descriptors::D3D12::Descriptor;
using Resources::Descriptors::D3D12::Kind;
using Resources::Descriptors::D3D12::ResourceInfo;
using Shaders::Database::D3D12::RootLayout;
using Shaders::Database::D3D12::RootParameter;

struct RootArgument
{
   enum class Type : uint8_t
   {
      None,
      Table, // `value` is the GPU descriptor handle
      Descriptor, // `value` is the GPU address
      Constants,
   };
   Type type = Type::None;
   uint64_t value = 0;
   std::vector<uint32_t> constants;
};

struct TrackedReading
{
   Track::Target target;
   Track::Reading reading;
};

constexpr size_t MAX_TRACK_CANDIDATES = 64;

// What the game set on a list. A list is recorded by one thread at a time, and executed only once closed.
struct ListState
{
   std::array<ID3D12RootSignature*, 2> signatures = {}; // Graphics, compute
   std::array<const RootLayout*, 2> layouts = {};
   std::array<std::vector<RootArgument>, 2> arguments;
   std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> render_targets;
   std::optional<D3D12_CPU_DESCRIPTOR_HANDLE> depth_stencil;
   UINT render_target_increment = 0;
   std::vector<D3D12_VIEWPORT> viewports;
   std::vector<D3D12_RECT> scissor_rects;
   D3D12_PRIMITIVE_TOPOLOGY topology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
   std::array<float, 4> blend_factor = {1.f, 1.f, 1.f, 1.f};
   UINT stencil_ref = 0;
   // The state each resource was last moved to on this list by a whole resource (or first subresource) transition: what a readback's
   // barriers start from. A ClearState keeps them.
   std::vector<std::pair<ID3D12Resource*, D3D12_RESOURCE_STATES>> resource_states;
   std::vector<Event> events;
   uint64_t track_generation = 0;
   uint32_t track_match_count = 0;
   std::vector<std::optional<TrackedReading>> track_candidates;
};

// What a capture may copy of cbuffer contents, so a frame of thousands of draws doesn't run out of memory
constexpr uint64_t MAX_COPIED_BYTES = 64ull << 20;
std::atomic<uint64_t> copied_bytes = 0;
// A root CBV has no size: what's copied of one the reflection doesn't size (a cbuffer's most)
constexpr uint32_t MAX_CONSTANT_BUFFER_BYTES = D3D12_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * 16;
// Registers read of a range without the shader's declarations (an unbounded range has UINT_MAX), and with them (bindless arrays)
constexpr uint32_t MAX_UNREFLECTED_REGISTERS = 128;
constexpr uint32_t MAX_DECLARED_REGISTERS = 1024;

// Readings are handed to Track outside this lock.
std::mutex tracked_mutex;
std::optional<TrackedReading> tracked_reading;

ListState* GetState(ID3D12GraphicsCommandList* command_list)
{
   return Hooks::Lifetime::GetOrCreateStateCached<ListState>(command_list);
}

Resource DescribeResource(ID3D12Resource* resource, uint64_t expected_id)
{
   Resource described = {.id = GetObjectId(resource)};
   const std::optional<ResourceInfo> info = Resources::Descriptors::D3D12::FindResource(resource);
   if (!info || (expected_id && info->id != expected_id))
   {
      described.type = info ? "Stale" : "Unknown";
      return described;
   }
   const D3D12_RESOURCE_DESC& desc = info->desc;
   switch (desc.Dimension)
   {
   case D3D12_RESOURCE_DIMENSION_BUFFER:
      described.type = "Buffer";
      described.size = {uint32_t(desc.Width), 1, 1, 1};
      break;
   case D3D12_RESOURCE_DIMENSION_TEXTURE1D:
      described.type = "Texture1D";
      described.size = {uint32_t(desc.Width), 1, desc.DepthOrArraySize, desc.MipLevels};
      break;
   case D3D12_RESOURCE_DIMENSION_TEXTURE2D:
      described.type = desc.SampleDesc.Count > 1 ? std::format("Texture2D ({}x MSAA)", desc.SampleDesc.Count) : std::string("Texture2D");
      described.size = {uint32_t(desc.Width), desc.Height, desc.DepthOrArraySize, desc.MipLevels};
      break;
   case D3D12_RESOURCE_DIMENSION_TEXTURE3D:
      described.type = "Texture3D";
      described.size = {uint32_t(desc.Width), desc.Height, desc.DepthOrArraySize, desc.MipLevels};
      break;
   default: described.type = "Unknown"; break;
   }
   described.format = desc.Format;
   described.debug_name = GetD3DDebugName(resource);
   if (const std::optional<Resources::Upgrade::UpgradeInfo> upgrade = Resources::Mirrors::FindUpgrade(resource); upgrade && upgrade->method == Resources::Upgrade::Method::InPlace)
   {
      const Resources::Upgrade::TextureInfo& game = upgrade->game;
      described.in_place_from = uint32_t(game.format);
      if (upgrade->resized)
         described.in_place_game_size = std::array<uint32_t, 4>{game.width, game.height, game.depth_or_layers, game.levels};
   }
   if (Resources::Mirrors::IsSwapping())
   {
      if (const std::optional<Resources::Mirrors::MirrorSummary> summary = Resources::Mirrors::FindMirrorSummary(resource))
      {
         const auto& mi = summary->mirror_info;
         const auto& oi = summary->original_info;
         described.mirror_info = MirrorInfo{
            .format = uint32_t(mi.format),
            .size = {mi.width, mi.height, mi.depth_or_layers, mi.levels},
            .is_scaled = summary->is_scaled,
            .scale = {float(mi.width) / float(std::max(oi.width, 1u)), float(mi.height) / float(std::max(oi.height, 1u))},
            .origin = summary->origin,
            .pending = summary->pending,
         };
         if (!summary->pending)
         {
            described.mirror = summary->is_scaled
               ? std::format("{} {}x{} ({:.2f}x)", Utils::Format::GetName(mi.format), mi.width, mi.height, described.mirror_info->scale[0])
               : std::format("{} {}x{}", Utils::Format::GetName(mi.format), mi.width, mi.height);
         }
      }
   }
   return described;
}

UINT GetMip(const Descriptor& descriptor)
{
   if (!descriptor.has_desc)
      return 0;
   switch (descriptor.kind)
   {
   case Kind::ShaderResource:
   {
      const D3D12_SHADER_RESOURCE_VIEW_DESC& desc = descriptor.desc.shader_resource;
      switch (desc.ViewDimension)
      {
      case D3D12_SRV_DIMENSION_TEXTURE1D: return desc.Texture1D.MostDetailedMip;
      case D3D12_SRV_DIMENSION_TEXTURE1DARRAY: return desc.Texture1DArray.MostDetailedMip;
      case D3D12_SRV_DIMENSION_TEXTURE2D: return desc.Texture2D.MostDetailedMip;
      case D3D12_SRV_DIMENSION_TEXTURE2DARRAY: return desc.Texture2DArray.MostDetailedMip;
      case D3D12_SRV_DIMENSION_TEXTURE3D: return desc.Texture3D.MostDetailedMip;
      case D3D12_SRV_DIMENSION_TEXTURECUBE: return desc.TextureCube.MostDetailedMip;
      case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY: return desc.TextureCubeArray.MostDetailedMip;
      default: return 0;
      }
   }
   case Kind::UnorderedAccess:
   {
      const D3D12_UNORDERED_ACCESS_VIEW_DESC& desc = descriptor.desc.unordered_access;
      switch (desc.ViewDimension)
      {
      case D3D12_UAV_DIMENSION_TEXTURE1D: return desc.Texture1D.MipSlice;
      case D3D12_UAV_DIMENSION_TEXTURE1DARRAY: return desc.Texture1DArray.MipSlice;
      case D3D12_UAV_DIMENSION_TEXTURE2D: return desc.Texture2D.MipSlice;
      case D3D12_UAV_DIMENSION_TEXTURE2DARRAY: return desc.Texture2DArray.MipSlice;
      case D3D12_UAV_DIMENSION_TEXTURE3D: return desc.Texture3D.MipSlice;
      default: return 0;
      }
   }
   case Kind::RenderTarget:
   {
      const D3D12_RENDER_TARGET_VIEW_DESC& desc = descriptor.desc.render_target;
      switch (desc.ViewDimension)
      {
      case D3D12_RTV_DIMENSION_TEXTURE1D: return desc.Texture1D.MipSlice;
      case D3D12_RTV_DIMENSION_TEXTURE1DARRAY: return desc.Texture1DArray.MipSlice;
      case D3D12_RTV_DIMENSION_TEXTURE2D: return desc.Texture2D.MipSlice;
      case D3D12_RTV_DIMENSION_TEXTURE2DARRAY: return desc.Texture2DArray.MipSlice;
      case D3D12_RTV_DIMENSION_TEXTURE3D: return desc.Texture3D.MipSlice;
      default: return 0;
      }
   }
   case Kind::DepthStencil:
   {
      const D3D12_DEPTH_STENCIL_VIEW_DESC& desc = descriptor.desc.depth_stencil;
      switch (desc.ViewDimension)
      {
      case D3D12_DSV_DIMENSION_TEXTURE1D: return desc.Texture1D.MipSlice;
      case D3D12_DSV_DIMENSION_TEXTURE1DARRAY: return desc.Texture1DArray.MipSlice;
      case D3D12_DSV_DIMENSION_TEXTURE2D: return desc.Texture2D.MipSlice;
      case D3D12_DSV_DIMENSION_TEXTURE2DARRAY: return desc.Texture2DArray.MipSlice;
      default: return 0;
      }
   }
   default: return 0;
   }
}

DXGI_FORMAT GetViewFormat(const Descriptor& descriptor)
{
   if (!descriptor.has_desc)
      return DXGI_FORMAT_UNKNOWN;
   switch (descriptor.kind)
   {
   case Kind::ShaderResource: return descriptor.desc.shader_resource.Format;
   case Kind::UnorderedAccess: return descriptor.desc.unordered_access.Format;
   case Kind::RenderTarget: return descriptor.desc.render_target.Format;
   case Kind::DepthStencil: return descriptor.desc.depth_stencil.Format;
   default: return DXGI_FORMAT_UNKNOWN;
   }
}

View DescribeView(const Descriptor& descriptor, uint32_t slot)
{
   View described = {.slot = slot};
   if (descriptor.resource)
      described.resource = DescribeResource(descriptor.resource, descriptor.resource_id);
   else
      described.resource.type = "Null";
   const DXGI_FORMAT format = GetViewFormat(descriptor);
   described.format = format != DXGI_FORMAT_UNKNOWN ? format : described.resource.format;
   described.mip = GetMip(descriptor);
   const std::array<uint32_t, 4>& size = described.resource.size;
   described.size = {std::max(size[0] >> described.mip, 1u), std::max(size[1] >> described.mip, 1u), size[2]};
   return described;
}

View DescribeBufferView(D3D12_GPU_VIRTUAL_ADDRESS address, uint32_t slot)
{
   View described = {.slot = slot};
   if (const std::optional<ResourceInfo> info = Resources::Descriptors::D3D12::FindBuffer(address))
   {
      described.resource = DescribeResource(info->resource, info->id);
      described.size = {uint32_t(info->desc.Width - (address - info->address)), 1, 1};
   }
   else
      described.resource = {.id = std::format("0x{:X} (GPU address)", address), .type = "Unknown"};
   return described;
}

Sampler DescribeSampler(uint32_t slot, D3D12_FILTER filter, D3D12_TEXTURE_ADDRESS_MODE u, D3D12_TEXTURE_ADDRESS_MODE v, D3D12_TEXTURE_ADDRESS_MODE w,
   float mip_lod_bias)
{
   return {slot, StateNames::GetFilterName(filter), uint32_t(filter), {uint32_t(u), uint32_t(v), uint32_t(w)},
      std::format("{} {} {}", StateNames::GetAddressName(u), StateNames::GetAddressName(v), StateNames::GetAddressName(w)), mip_lod_bias};
}

bool IsVisible(const RootParameter& parameter, bool compute, ShaderStage stage)
{
   if (compute || parameter.visibility == D3D12_SHADER_VISIBILITY_ALL)
      return true;
   // Vertex, hull, domain, geometry, pixel: D3D12_SHADER_VISIBILITY_VERTEX (1) on, in ShaderStage's order
   return uint32_t(parameter.visibility) == uint32_t(stage) + 1;
}

const Shaders::Database::Reflection* GetReflection(const Shaders::Database::Shader* shader)
{
   return shader && shader->reflection.found ? &shader->reflection : nullptr;
}

using Shaders::Container::BindingType;

template <size_t N>
bool IsSet(const std::bitset<N>& slots, uint32_t reg)
{
   return reg < N && slots[reg];
}

// Whether `shader` reads the register: its declarations, in any space (SM5.1 and SM6 too); without them its reflection, which
// only knows space 0; without either, every register of the game's
bool Reads(const Shaders::Database::Shader* shader, BindingType type, uint32_t space, uint32_t reg)
{
   if (shader && shader->bindings.found)
      return Shaders::Container::Declares(shader->bindings, type, space, reg);
   const Shaders::Database::Reflection* reflection = GetReflection(shader);
   if (!reflection)
      return true;
   if (space != 0)
      return false;
   switch (type)
   {
   case BindingType::ConstantBuffer: return IsSet(reflection->constant_buffers, reg);
   case BindingType::ShaderResource: return IsSet(reflection->shader_resources, reg);
   case BindingType::UnorderedAccess: return IsSet(reflection->unordered_access, reg);
   default: return IsSet(reflection->samplers, reg);
   }
}

uint32_t GetReadCount(const D3D12_DESCRIPTOR_RANGE& range, const Shaders::Database::Shader* shader)
{
   return std::min(range.NumDescriptors, shader && shader->bindings.found ? MAX_DECLARED_REGISTERS : MAX_UNREFLECTED_REGISTERS);
}

BindingType GetBindingType(D3D12_DESCRIPTOR_RANGE_TYPE type)
{
   switch (type)
   {
   case D3D12_DESCRIPTOR_RANGE_TYPE_CBV: return BindingType::ConstantBuffer;
   case D3D12_DESCRIPTOR_RANGE_TYPE_SRV: return BindingType::ShaderResource;
   case D3D12_DESCRIPTOR_RANGE_TYPE_UAV: return BindingType::UnorderedAccess;
   default: return BindingType::Sampler;
   }
}

// Luma's own parameters, after the game's in an extended signature: the game's shader doesn't read them
bool IsLumaParameter(const RootLayout& layout, size_t index)
{
   return index >= layout.luma_parameter;
}

// The cbuffer size the shader declares at `(space, slot)` from reflection, else from dcl_constantbuffer bytecode (works on stripped shaders)
uint32_t GetDeclaredSize(const Shaders::Database::Shader* shader, uint32_t space, uint32_t slot)
{
   if (!shader)
      return 0;
   if (space == 0)
   {
      for (const Shaders::Compiler::ConstantBuffer& buffer : shader->reflection.constant_buffer_layouts)
      {
         if (buffer.slot == slot)
            return buffer.size;
      }
   }
   for (const Shaders::Container::Binding& binding : shader->bindings.bindings)
   {
      if (binding.size > 0 && Shaders::Container::Covers(binding, BindingType::ConstantBuffer, space, slot))
         return binding.size;
   }
   return 0;
}

std::vector<std::byte> CopyContents(const std::byte* source, size_t size, bool enforce_limit = true)
{
   if (enforce_limit && copied_bytes.fetch_add(size, std::memory_order_relaxed) + size > MAX_COPIED_BYTES)
      return {};
   return std::vector<std::byte>(source, source + size);
}

std::string GetHeapTypeName(D3D12_HEAP_TYPE type)
{
   switch (type)
   {
   case D3D12_HEAP_TYPE_DEFAULT: return "Default";
   case D3D12_HEAP_TYPE_UPLOAD: return "Upload";
   case D3D12_HEAP_TYPE_READBACK: return "Readback";
   case D3D12_HEAP_TYPE_CUSTOM: return "Custom";
   case D3D12_HEAP_TYPE_GPU_UPLOAD: return "GpuUpload";
   default: return std::to_string(uint32_t(type));
   }
}

// A cbuffer at a GPU address, `size` bytes when the binding says (a CBV), otherwise what the shader declares
ConstantBuffer DescribeConstantBuffer(ShaderStage stage, uint32_t slot, uint32_t space, D3D12_GPU_VIRTUAL_ADDRESS address, uint32_t size, uint32_t declared,
   bool enforce_limit = true)
{
   ConstantBuffer buffer = {.stage = stage, .slot = slot, .contents_ranged = true, .space = space};
   const std::optional<ResourceInfo> info = Resources::Descriptors::D3D12::FindBuffer(address);
   if (!info)
   {
      buffer.id = std::format("0x{:X} (GPU address)", address);
      buffer.size = size;
      buffer.view_size = size;
      return buffer;
   }
   buffer.id = GetObjectId(info->resource);
   buffer.size = uint32_t(info->desc.Width);
   buffer.heap_type = GetHeapTypeName(info->heap_type);
   const uint64_t offset = address - info->address;
   const uint64_t available = info->desc.Width - offset;
   const uint64_t bound = std::min<uint64_t>(size ? size : declared ? declared
                                                                    : MAX_CONSTANT_BUFFER_BYTES,
      available);
   buffer.view_size = uint32_t(bound);
   buffer.first_constant = uint32_t(offset / 16);
   buffer.constant_count = uint32_t((bound + 15) / 16);
   if (info->mapped)
      buffer.contents = CopyContents(info->mapped + offset, size_t(bound), enforce_limit);
   return buffer;
}

// The cbuffers `stage` reads (all its parameters without reflection), or only the tracked register.
void AddConstantBuffers(std::vector<ConstantBuffer>& buffers, const ListState& state, bool compute, ShaderStage stage, const Shaders::Database::Shader* shader,
   const Track::Target* target = nullptr)
{
   const RootLayout* layout = state.layouts[compute];
   if (!layout)
      return;
   const bool enforce_limit = target == nullptr;
   const std::vector<RootArgument>& arguments = state.arguments[compute];
   const auto wanted = [&](uint32_t space, uint32_t reg) {
      return (!target || (target->slot == reg && target->space == space)) && Reads(shader, BindingType::ConstantBuffer, space, reg);
   };
   const auto declared = [&](uint32_t space, uint32_t reg) { return GetDeclaredSize(shader, space, reg); };
   for (size_t index = 0; index < layout->parameters.size() && index < arguments.size(); index++)
   {
      const RootParameter& parameter = layout->parameters[index];
      const RootArgument& argument = arguments[index];
      if (IsLumaParameter(*layout, index) || !IsVisible(parameter, compute, stage) || argument.type == RootArgument::Type::None)
         continue;
      switch (parameter.type)
      {
      case D3D12_ROOT_PARAMETER_TYPE_CBV:
         if (wanted(parameter.space, parameter.shader_register))
            buffers.push_back(DescribeConstantBuffer(stage, parameter.shader_register, parameter.space, argument.value, 0,
               declared(parameter.space, parameter.shader_register), enforce_limit));
         break;
      case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS:
         if (wanted(parameter.space, parameter.shader_register))
         {
            std::vector<uint32_t> values = argument.constants;
            values.resize(parameter.constant_count);
            const auto* bytes = reinterpret_cast<const std::byte*>(values.data());
            buffers.push_back({.stage = stage, .slot = parameter.shader_register, .id = "root constants", .size = parameter.constant_count * 4, .contents = std::vector<std::byte>(bytes, bytes + values.size() * 4), .contents_ranged = true, .space = parameter.space});
         }
         break;
      case D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE:
         for (const D3D12_DESCRIPTOR_RANGE& range : parameter.ranges)
         {
            if (range.RangeType != D3D12_DESCRIPTOR_RANGE_TYPE_CBV)
               continue;
            for (uint32_t i = 0; i < GetReadCount(range, shader); i++)
            {
               const uint32_t reg = range.BaseShaderRegister + i;
               if (!wanted(range.RegisterSpace, reg))
                  continue;
               const std::optional<Descriptor> descriptor = Resources::Descriptors::D3D12::Read(D3D12_GPU_DESCRIPTOR_HANDLE{argument.value}, range.OffsetInDescriptorsFromTableStart + i);
               if (descriptor && descriptor->kind == Kind::ConstantBuffer && descriptor->desc.constant_buffer.BufferLocation)
                  buffers.push_back(DescribeConstantBuffer(stage, reg, range.RegisterSpace, descriptor->desc.constant_buffer.BufferLocation,
                     descriptor->desc.constant_buffer.SizeInBytes, declared(range.RegisterSpace, reg), enforce_limit));
            }
         }
         break;
      default: break;
      }
   }
}

// The views and samplers `stage` reads
void AddViews(Event& event, const ListState& state, bool compute, ShaderStage stage, const Shaders::Database::Shader* shader)
{
   const RootLayout* layout = state.layouts[compute];
   if (!layout)
      return;
   const std::vector<RootArgument>& arguments = state.arguments[compute];
   const auto with_space = [](auto binding, uint32_t space) {
      binding.space = space;
      return binding;
   };
   for (size_t index = 0; index < layout->parameters.size() && index < arguments.size(); index++)
   {
      const RootParameter& parameter = layout->parameters[index];
      const RootArgument& argument = arguments[index];
      if (IsLumaParameter(*layout, index) || !IsVisible(parameter, compute, stage) || argument.type == RootArgument::Type::None)
         continue;
      if (parameter.type == D3D12_ROOT_PARAMETER_TYPE_SRV && Reads(shader, BindingType::ShaderResource, parameter.space, parameter.shader_register))
         event.shader_resources.push_back(with_space(DescribeBufferView(argument.value, parameter.shader_register), parameter.space));
      else if (parameter.type == D3D12_ROOT_PARAMETER_TYPE_UAV && Reads(shader, BindingType::UnorderedAccess, parameter.space, parameter.shader_register))
         event.unordered_access.push_back(with_space(DescribeBufferView(argument.value, parameter.shader_register), parameter.space));
      if (parameter.type != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE)
         continue;
      for (const D3D12_DESCRIPTOR_RANGE& range : parameter.ranges)
      {
         if (range.RangeType == D3D12_DESCRIPTOR_RANGE_TYPE_CBV)
            continue;
         for (uint32_t i = 0; i < GetReadCount(range, shader); i++)
         {
            const uint32_t reg = range.BaseShaderRegister + i;
            if (!Reads(shader, GetBindingType(range.RangeType), range.RegisterSpace, reg))
               continue;
            const std::optional<Descriptor> descriptor = Resources::Descriptors::D3D12::Read(D3D12_GPU_DESCRIPTOR_HANDLE{argument.value}, range.OffsetInDescriptorsFromTableStart + i);
            if (!descriptor || descriptor->kind == Kind::None)
               continue;
            if (descriptor->kind == Kind::ShaderResource)
               event.shader_resources.push_back(with_space(DescribeView(*descriptor, reg), range.RegisterSpace));
            else if (descriptor->kind == Kind::UnorderedAccess)
               event.unordered_access.push_back(with_space(DescribeView(*descriptor, reg), range.RegisterSpace));
            else if (descriptor->kind == Kind::Sampler)
            {
               const D3D12_SAMPLER_DESC& desc = descriptor->desc.sampler;
               event.samplers.push_back(with_space(DescribeSampler(reg, desc.Filter, desc.AddressU, desc.AddressV, desc.AddressW, desc.MipLODBias), range.RegisterSpace));
            }
         }
      }
   }
   for (const D3D12_STATIC_SAMPLER_DESC& sampler : layout->static_sampler_descs)
   {
      const bool visible = compute || sampler.ShaderVisibility == D3D12_SHADER_VISIBILITY_ALL || uint32_t(sampler.ShaderVisibility) == uint32_t(stage) + 1;
      if (visible && Reads(shader, BindingType::Sampler, sampler.RegisterSpace, sampler.ShaderRegister))
         event.samplers.push_back(
            with_space(DescribeSampler(sampler.ShaderRegister, sampler.Filter, sampler.AddressU, sampler.AddressV, sampler.AddressW, sampler.MipLODBias), sampler.RegisterSpace));
   }
   const auto by_register = [](const auto& binding) { return std::pair(binding.space, binding.slot); };
   std::ranges::sort(event.shader_resources, {}, by_register);
   std::ranges::sort(event.unordered_access, {}, by_register);
   std::ranges::sort(event.samplers, {}, by_register);
}

// Render targets, blend, depth, rasterizer from the pipeline's desc; viewports, topology from the list
void AddOutputState(Event& event, ID3D12GraphicsCommandList* command_list, ListState& state, const Shaders::Database::D3D12::Pipeline* pipeline)
{
   std::optional<Shaders::Database::D3D12::GraphicsState> graphics;
   if (pipeline && pipeline->desc)
      graphics = Shaders::Database::D3D12::GetGraphicsState(*pipeline->desc);
   for (uint32_t slot = 0; slot < state.render_targets.size(); slot++)
   {
      const std::optional<Descriptor> descriptor = Resources::Descriptors::D3D12::Read(state.render_targets[slot]);
      if (!descriptor || descriptor->kind != Kind::RenderTarget)
         continue;
      View& view = event.render_targets.emplace_back(DescribeView(*descriptor, slot));
      if (graphics)
      {
         const D3D12_RENDER_TARGET_BLEND_DESC& blend = graphics->blend.RenderTarget[graphics->blend.IndependentBlendEnable ? slot : 0];
         view.blend = StateNames::DescribeBlend(blend);
         view.write_mask = blend.RenderTargetWriteMask;
      }
   }
   if (state.depth_stencil)
   {
      if (const std::optional<Descriptor> descriptor = Resources::Descriptors::D3D12::Read(*state.depth_stencil); descriptor && descriptor->kind == Kind::DepthStencil)
         event.depth_stencil_view = DescribeView(*descriptor, 0);
   }
   event.blend_factor = state.blend_factor;
   event.depth_stencil.stencil_ref = state.stencil_ref;
   if (graphics)
   {
      event.alpha_to_coverage = graphics->blend.AlphaToCoverageEnable;
      const D3D12_DEPTH_STENCIL_DESC& depth = graphics->depth_stencil;
      event.depth_stencil.state_bound = true;
      event.depth_stencil.depth_enable = depth.DepthEnable;
      event.depth_stencil.depth_write = depth.DepthWriteMask == D3D12_DEPTH_WRITE_MASK_ALL;
      event.depth_stencil.depth_func = StateNames::GetComparisonName(depth.DepthFunc);
      event.depth_stencil.stencil_enable = depth.StencilEnable;
      event.depth_stencil.read_mask = depth.StencilReadMask;
      event.depth_stencil.write_mask = depth.StencilWriteMask;
      event.depth_stencil.front = StateNames::DescribeStencilFace(depth.FrontFace);
      event.depth_stencil.back = StateNames::DescribeStencilFace(depth.BackFace);
      const D3D12_RASTERIZER_DESC& rasterizer = graphics->rasterizer;
      event.rasterizer = {true, StateNames::GetCullName(rasterizer.CullMode), StateNames::GetFillName(rasterizer.FillMode), bool(rasterizer.FrontCounterClockwise),
         int32_t(graphics->depth_bias), rasterizer.SlopeScaledDepthBias, bool(rasterizer.DepthClipEnable), true, bool(rasterizer.MultisampleEnable)};
   }
   for (const D3D12_VIEWPORT& viewport : state.viewports)
      event.viewports.push_back({viewport.TopLeftX, viewport.TopLeftY, viewport.Width, viewport.Height, viewport.MinDepth, viewport.MaxDepth});
   for (const D3D12_RECT& rect : state.scissor_rects)
      event.scissor_rects.push_back({rect.left, rect.top, rect.right, rect.bottom});
   if (const std::optional<Resources::Mirrors::D3D12::ListScalingSnapshot> scaling = Resources::Mirrors::D3D12::GetListScalingSnapshot(command_list))
   {
      event.viewports_scaled = scaling->viewports_scaled;
      if (scaling->viewports_scaled)
      {
         for (UINT i = 0; i < scaling->game_viewport_count; i++)
         {
            const D3D12_VIEWPORT& vp = scaling->game_viewports[i];
            event.original_viewports.push_back({vp.TopLeftX, vp.TopLeftY, vp.Width, vp.Height, vp.MinDepth, vp.MaxDepth});
         }
      }
      event.scissors_scaled = scaling->scissors_scaled;
      if (scaling->scissors_scaled)
      {
         for (UINT i = 0; i < scaling->game_scissor_count; i++)
         {
            const D3D12_RECT& rc = scaling->game_scissors[i];
            event.original_scissor_rects.push_back({rc.left, rc.top, rc.right, rc.bottom});
         }
      }
      event.chain_seed = scaling->chain_seed;
      event.chain_propagated = scaling->chain_propagated;
      event.cross_thread_scaling_overlap = scaling->cross_thread_overlap;
   }
   event.topology = uint32_t(state.topology);
}

// Record variant bindings after the game's state, using Luma's register space.
void AddLumaBindings(Event& event, ShaderStage stage, const Shaders::CompiledShader& shader)
{
   const uint32_t space = Resources::Bindings::GetOptions().d3d12_space;
   for (const Shaders::Request& request : shader.requests)
   {
      const Resources::Database::Entry& entry = Resources::Database::Get(request.entry);
      if (entry.kind == Resources::Database::Kind::ConstantBuffer)
         event.constant_buffers.push_back({.stage = stage, .slot = request.slot, .id = entry.name, .size = entry.size, .space = space, .luma_name = entry.name});
      else if (Resources::Database::IsTexture(entry.kind))
         event.shader_resources.push_back({.slot = request.slot,
            .resource = {.id = entry.name, .type = entry.kind == Resources::Database::Kind::Texture ? "Luma texture" : "Luma runtime texture", .debug_name = entry.name},
            .space = space});
   }
}

Recording BeginGameCall(ID3D12GraphicsCommandList* command_list, EventType type, Shaders::StageSet stages)
{
   Recording recording = {.event = {.type = type}, .command_list = command_list};
   Event& event = recording.event;
   event.thread = GetCurrentThreadId();
   ListState* state = GetState(command_list);
   if (!state)
      return recording;
   const bool compute = type == EventType::Dispatch;
   const Shaders::Variants::D3D12::BoundPipeline bound = Shaders::Variants::D3D12::GetBoundPipeline(command_list);
   Microsoft::WRL::ComPtr<ID3D12Device> device;
   command_list->GetDevice(IID_PPV_ARGS(&device));
   const std::shared_ptr<Shaders::Store> store = Shaders::GetStore(device.Get());
   ShaderStage main_stage = compute ? ShaderStage::Compute : ShaderStage::Vertex;
   for (uint32_t index = 0; index <= uint32_t(ShaderStage::Compute); index++)
   {
      const ShaderStage stage = ShaderStage(index);
      const Shaders::Database::Shader* shader = bound.tracked ? bound.tracked->shaders[index] : nullptr;
      if (!stages.Has(stage) || !shader)
         continue;
      Shader& recorded = event.shaders.emplace_back(Shader{.stage = stage, .hash = shader->hash, .name = Shaders::Database::GetDisplayName(shader->hash)});
      for (const Shaders::Variants::Variant& variant : store ? Shaders::Variants::GetVariants(*store, shader->hash) : std::vector<Shaders::Variants::Variant>())
      {
         if (variant.compiled)
            recorded.variants.push_back(variant.source);
      }
      recorded.forced = shader->forced_variant.load(std::memory_order_relaxed);
      if (bound.built && bound.built->variant_stages.Has(stage))
         recorded.variant = bound.built->sources[index];
      AddConstantBuffers(event.constant_buffers, *state, compute, stage, shader);
      if (stage == ShaderStage::Pixel)
         main_stage = stage;
   }
   event.pipeline_hash = bound.tracked ? bound.tracked->pipeline_hash : 0;
   event.native_object = reinterpret_cast<uintptr_t>(bound.game);
   const Shaders::Database::Shader* main_shader = bound.tracked ? bound.tracked->shaders[size_t(main_stage)] : nullptr;
   AddViews(event, *state, compute, main_stage, main_shader);
   if (!compute)
      AddOutputState(event, command_list, *state, bound.tracked);
   if (bound.built)
   {
      for (size_t stage = 0; stage < bound.built->compiled.size(); stage++)
      {
         if (bound.built->compiled[stage])
            AddLumaBindings(event, ShaderStage(stage), *bound.built->compiled[stage]);
      }
   }
   return recording;
}

void SetIndirect(Event& event, const Game::D3D12::IndirectArguments& indirect)
{
   event.indirect = true;
   event.instance_count = indirect.max_count; // The most it runs: the arguments are on the GPU
}

std::vector<RootArgument>& GetArguments(ListState& state, bool compute, UINT index)
{
   std::vector<RootArgument>& arguments = state.arguments[compute];
   if (index >= arguments.size())
      arguments.resize(index + 1);
   return arguments;
}

void AddResourceEvent(ID3D12GraphicsCommandList* command_list, Event event)
{
   if (ListState* state = GetState(command_list))
   {
      event.thread = GetCurrentThreadId();
      state->events.push_back(std::move(event));
   }
}
} // namespace

// ---- Command-list state recording ----

void RecordReset(ID3D12GraphicsCommandList* command_list)
{
   if (ListState* state = GetState(command_list))
      *state = {};
}

void RecordClearState(ID3D12GraphicsCommandList* command_list)
{
   if (ListState* state = GetState(command_list))
   {
      std::vector<Event> events = std::move(state->events);
      std::vector<std::pair<ID3D12Resource*, D3D12_RESOURCE_STATES>> resource_states = std::move(state->resource_states);
      *state = {};
      state->events = std::move(events);
      state->resource_states = std::move(resource_states);
   }
}

void RecordRootSignature(ID3D12GraphicsCommandList* command_list, bool compute, ID3D12RootSignature* root_signature)
{
   ListState* state = GetState(command_list);
   if (!state || state->signatures[compute] == root_signature)
      return;
   // Another signature: the arguments set before are gone
   state->signatures[compute] = root_signature;
   state->layouts[compute] = root_signature ? Shaders::Database::D3D12::FindRootLayout(root_signature) : nullptr;
   state->arguments[compute].assign(state->layouts[compute] ? state->layouts[compute]->parameters.size() : 0, {});
}

void RecordRenderTargets(ID3D12GraphicsCommandList* command_list, UINT count, const D3D12_CPU_DESCRIPTOR_HANDLE* render_targets, BOOL single_range,
   const D3D12_CPU_DESCRIPTOR_HANDLE* depth_stencil)
{
   ListState* state = GetState(command_list);
   if (!state)
      return;
   state->render_targets.clear();
   if (render_targets && count)
   {
      if (single_range && !state->render_target_increment)
      {
         Microsoft::WRL::ComPtr<ID3D12Device> device;
         if (SUCCEEDED(command_list->GetDevice(IID_PPV_ARGS(&device))))
            state->render_target_increment = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
      }
      for (UINT i = 0; i < count; i++)
         state->render_targets.push_back(single_range ? D3D12_CPU_DESCRIPTOR_HANDLE{render_targets[0].ptr + size_t(i) * state->render_target_increment} : render_targets[i]);
   }
   state->depth_stencil = depth_stencil ? std::optional(*depth_stencil) : std::nullopt;
}

void RecordRootTable(ID3D12GraphicsCommandList* command_list, bool compute, UINT index, D3D12_GPU_DESCRIPTOR_HANDLE table)
{
   if (ListState* state = GetState(command_list))
      GetArguments(*state, compute, index)[index] = {RootArgument::Type::Table, table.ptr};
}

void RecordRootDescriptor(ID3D12GraphicsCommandList* command_list, bool compute, UINT index, D3D12_GPU_VIRTUAL_ADDRESS address)
{
   if (ListState* state = GetState(command_list))
      GetArguments(*state, compute, index)[index] = {RootArgument::Type::Descriptor, address};
}

void RecordRootConstants(ID3D12GraphicsCommandList* command_list, bool compute, UINT index, UINT count, const void* values, UINT offset)
{
   ListState* state = GetState(command_list);
   if (!state || !values)
      return;
   RootArgument& argument = GetArguments(*state, compute, index)[index];
   argument.type = RootArgument::Type::Constants;
   if (argument.constants.size() < size_t(offset) + count)
      argument.constants.resize(size_t(offset) + count);
   std::memcpy(argument.constants.data() + offset, values, size_t(count) * 4);
}

void RecordViewports(ID3D12GraphicsCommandList* command_list, UINT count, const D3D12_VIEWPORT* viewports)
{
   if (ListState* state = GetState(command_list))
      state->viewports.assign(viewports, viewports + (viewports ? count : 0));
}

void RecordScissorRects(ID3D12GraphicsCommandList* command_list, UINT count, const D3D12_RECT* rects)
{
   if (ListState* state = GetState(command_list))
      state->scissor_rects.assign(rects, rects + (rects ? count : 0));
}

void RecordTopology(ID3D12GraphicsCommandList* command_list, D3D12_PRIMITIVE_TOPOLOGY topology)
{
   if (ListState* state = GetState(command_list))
      state->topology = topology;
}

void RecordBlendFactor(ID3D12GraphicsCommandList* command_list, const FLOAT factor[4])
{
   if (ListState* state = GetState(command_list))
      state->blend_factor = factor ? std::array<float, 4>{factor[0], factor[1], factor[2], factor[3]} : std::array<float, 4>{1.f, 1.f, 1.f, 1.f};
}

void RecordStencilRef(ID3D12GraphicsCommandList* command_list, UINT stencil_ref)
{
   if (ListState* state = GetState(command_list))
      state->stencil_ref = stencil_ref;
}

void RecordBarrier(ID3D12GraphicsCommandList* command_list, UINT count, const D3D12_RESOURCE_BARRIER* barriers)
{
   ListState* state = GetState(command_list);
   if (!state || !barriers)
      return;
   for (UINT i = 0; i < count; i++)
   {
      const D3D12_RESOURCE_BARRIER& barrier = barriers[i];
      if (barrier.Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION || barrier.Flags == D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY ||
         (barrier.Transition.Subresource != D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES && barrier.Transition.Subresource != 0))
         continue;
      const auto it = std::ranges::find(state->resource_states, barrier.Transition.pResource, &std::pair<ID3D12Resource*, D3D12_RESOURCE_STATES>::first);
      if (it != state->resource_states.end())
         it->second = barrier.Transition.StateAfter;
      else
         state->resource_states.emplace_back(barrier.Transition.pResource, barrier.Transition.StateAfter);
   }
}

// ---- Event capture ----

namespace {
void SetDrawArguments(Event& event, const Game::D3D12::DrawCall& draw)
{
   using Game::D3D12::DrawFunction;
   event.vertex_or_index_count = draw.vertex_or_index_count;
   event.instance_count = draw.instance_count;
   event.start_vertex_or_index = draw.start_vertex_or_index;
   event.base_vertex = draw.base_vertex;
   event.start_instance = draw.start_instance;
   event.indexed = draw.function == DrawFunction::DrawIndexedInstanced;
   if (draw.function == DrawFunction::DispatchMesh)
      event.dispatch = {draw.mesh_groups[0], draw.mesh_groups[1], draw.mesh_groups[2]};
   if (draw.function == DrawFunction::ExecuteIndirect)
      SetIndirect(event, draw.indirect);
}
} // namespace

Recording BeginDraw(ID3D12GraphicsCommandList* command_list, const Game::D3D12::DrawCall& draw)
{
   Recording recording = BeginGameCall(command_list, EventType::Draw, Shaders::GRAPHICS_STAGES);
   Event& event = recording.event;
   constexpr std::array<std::string_view, 4> NAMES = {"DrawInstanced", "DrawIndexedInstanced", "DispatchMesh", "ExecuteIndirect"};
   event.name = NAMES[size_t(draw.function)];
   SetDrawArguments(event, draw);
   return recording;
}

Recording BeginDispatch(ID3D12GraphicsCommandList* command_list, const Game::D3D12::DispatchCall& dispatch)
{
   Recording recording = BeginGameCall(command_list, EventType::Dispatch, Shaders::COMPUTE_STAGES);
   recording.event.name = dispatch.indirect_call ? "ExecuteIndirect" : "Dispatch";
   recording.event.dispatch = {dispatch.x, dispatch.y, dispatch.z};
   if (dispatch.indirect_call)
      SetIndirect(recording.event, dispatch.indirect);
   return recording;
}

void End(Recording recording, Outcome outcome)
{
   recording.event.outcome = outcome;
   if (ListState* state = GetState(recording.command_list))
      state->events.push_back(std::move(recording.event));
}

void RecordFullscreenPass(ID3D12GraphicsCommandList* command_list, std::string_view name, uint32_t vertex_entry, const Shaders::CompiledShader& vertex_shader, uint32_t pixel_entry,
   const Shaders::CompiledShader& pixel_shader, ID3D12Resource* target, DXGI_FORMAT format, const D3D12_VIEWPORT& viewport, const D3D12_RECT& scissor,
   ID3D12Resource* second_target, DXGI_FORMAT second_format)
{
   ListState* state = IsCapturing() ? GetState(command_list) : nullptr;
   if (!state)
      return;
   Event event = {.type = EventType::LumaPass,
      .thread = GetCurrentThreadId(),
      .name = std::string(name),
      .vertex_or_index_count = 4,
      .instance_count = 1,
      .topology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP};
   event.viewports.push_back({viewport.TopLeftX, viewport.TopLeftY, viewport.Width, viewport.Height, viewport.MinDepth, viewport.MaxDepth});
   event.scissor_rects.push_back({scissor.left, scissor.top, scissor.right, scissor.bottom});

   const auto add_target = [&](uint32_t slot, ID3D12Resource* resource, DXGI_FORMAT view_format) {
      const D3D12_RESOURCE_DESC desc = resource->GetDesc();
      Resource output = DescribeResource(resource, 0);
      if (output.type == "Unknown")
      {
         output.type = "Texture2D";
         output.format = desc.Format;
         output.size = {uint32_t(desc.Width), desc.Height, desc.DepthOrArraySize, desc.MipLevels};
      }
      event.render_targets.push_back({.slot = slot, .resource = std::move(output), .format = uint32_t(view_format), .size = {uint32_t(desc.Width), desc.Height, desc.DepthOrArraySize}, .write_mask = 0xF});
   };
   add_target(0, target, format);
   if (second_target)
      add_target(1, second_target, second_format);

   const auto add_shader = [&](ShaderStage stage, uint32_t entry, const Shaders::CompiledShader& compiled) {
      event.shaders.push_back({.stage = stage, .luma_shader = Resources::Database::Get(entry).name});
      Shaders::Database::Shader shader;
      shader.bindings = Shaders::Container::GetBindings(compiled.bytecode);
      AddConstantBuffers(event.constant_buffers, *state, false, stage, &shader);
      if (stage == ShaderStage::Pixel)
         AddViews(event, *state, false, stage, &shader);
      AddLumaBindings(event, stage, compiled);
      // What the pass's Luma cbuffers hold (its LumaData custom values): bound just before its draw
      for (ConstantBuffer& buffer : event.constant_buffers)
      {
         if (buffer.stage != stage || buffer.luma_name.empty() || !buffer.contents.empty())
            continue;
         if (const std::optional<uint32_t> buffer_entry = Resources::Database::Find(Utils::Hash::Name(buffer.luma_name)))
         {
            const std::span<const std::byte> bytes = Resources::Database::D3D12::GetBoundCbuffer(command_list, stage, *buffer_entry);
            buffer.contents.assign(bytes.begin(), bytes.end());
         }
      }
   };
   add_shader(ShaderStage::Vertex, vertex_entry, vertex_shader);
   add_shader(ShaderStage::Pixel, pixel_entry, pixel_shader);
   End({.event = std::move(event), .command_list = command_list});
}

void AddCopy(ID3D12GraphicsCommandList* command_list, std::string_view name, ID3D12Resource* destination, ID3D12Resource* source, const Copy& copy)
{
   Event event = {.type = EventType::Copy, .name = std::string(name)};
   if (source)
      event.source = DescribeResource(source, 0);
   if (destination)
      event.target = DescribeResource(destination, 0);
   event.copy = copy;
   AddResourceEvent(command_list, std::move(event));
}

void AddClear(ID3D12GraphicsCommandList* command_list, std::string_view name, ID3D12Resource* resource, const std::array<float, 4>& values)
{
   Event event = {.type = EventType::Clear, .name = std::string(name)};
   if (resource)
      event.target = DescribeResource(resource, 0);
   event.clear_values = values;
   AddResourceEvent(command_list, std::move(event));
}

void AddClear(ID3D12GraphicsCommandList* command_list, std::string_view name, D3D12_CPU_DESCRIPTOR_HANDLE view, const std::array<float, 4>& values)
{
   const std::optional<Descriptor> descriptor = Resources::Descriptors::D3D12::Read(view);
   Event event = {.type = EventType::Clear, .name = std::string(name)};
   if (descriptor && descriptor->resource)
      event.target = DescribeResource(descriptor->resource, descriptor->resource_id);
   event.clear_values = values;
   AddResourceEvent(command_list, std::move(event));
}

void AddSrPass(ID3D12GraphicsCommandList* command_list, const SrInfo& info, ID3D12Resource* color, ID3D12Resource* depth, ID3D12Resource* motion_vectors,
   ID3D12Resource* exposure, ID3D12Resource* reactive, ID3D12Resource* transparency, ID3D12Resource* output)
{
   ListState* state = GetState(command_list);
   if (!state)
      return;
   Event event = {.type = EventType::LumaPass, .thread = GetCurrentThreadId(), .name = std::format("Super Resolution ({})", info.backend)};
   event.outcome = info.succeeded ? Outcome::Ran : Outcome::Skipped;
   event.sr = info;
   const auto describe_sr_resource = [](ID3D12Resource* resource) {
      Resource res = DescribeResource(resource, 0);
      if (res.type == "Unknown" && resource)
      {
         const D3D12_RESOURCE_DESC desc = resource->GetDesc();
         res.format = uint32_t(desc.Format);
         res.type = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D ? "Texture2D" : "Resource";
         res.size = {uint32_t(desc.Width), desc.Height, desc.DepthOrArraySize, desc.MipLevels};
      }
      return res;
   };
   const auto add_input = [&](uint32_t slot, std::string_view role, ID3D12Resource* resource) {
      if (!resource)
         return;
      Resource res = describe_sr_resource(resource);
      View view = {.slot = slot, .resource = std::move(res), .format = 0, .role = std::string(role)};
      view.format = view.resource.format;
      view.size = {view.resource.size[0], view.resource.size[1], view.resource.size[2]};
      event.shader_resources.push_back(std::move(view));
   };
   add_input(0, "Color", color);
   add_input(1, "Depth", depth);
   add_input(2, "Motion Vectors", motion_vectors);
   add_input(3, "Exposure", exposure);
   add_input(4, "Reactive", reactive);
   add_input(5, "Transparency", transparency);
   if (output)
   {
      Resource res = describe_sr_resource(output);
      View view = {.slot = 0, .resource = std::move(res), .format = 0, .write_mask = 0xF, .role = "Output"};
      view.format = view.resource.format;
      view.size = {view.resource.size[0], view.resource.size[1], view.resource.size[2]};
      event.render_targets.push_back(std::move(view));
   }
   state->events.push_back(std::move(event));
}

void RecordExecuteBundle(ID3D12GraphicsCommandList* command_list, ID3D12GraphicsCommandList* bundle)
{
   ListState* to = GetState(command_list);
   const ListState* from = bundle ? GetState(bundle) : nullptr;
   if (to && from)
      to->events.insert(to->events.end(), from->events.begin(), from->events.end());
}

void RecordExecute(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* command_lists)
{
   const bool capturing = IsCapturing();
   const bool tracking = Track::IsActive();
   if (!capturing && !tracking)
      return;
   const std::string queue_id = capturing ? GetObjectId(queue) : std::string();
   const uint64_t track_gen = tracking ? Track::GetGeneration() : 0;
   const std::optional<Track::Target> track_target = tracking ? Track::GetTarget() : std::nullopt;
   for (UINT i = 0; i < count; i++)
   {
      Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> command_list;
      if (!command_lists[i] || FAILED(command_lists[i]->QueryInterface(IID_PPV_ARGS(&command_list))))
         continue;
      const ListState* state = Hooks::Lifetime::GetState<ListState>(command_list.Get());
      if (!state)
         continue;
      if (tracking && track_target && state->track_generation == track_gen && state->track_match_count > 0)
      {
         const uint32_t start = Track::AdvanceCalls(state->track_match_count);
         if (track_target->instance >= start && track_target->instance < start + state->track_match_count)
         {
            const size_t offset = size_t(track_target->instance - start);
            if (offset < state->track_candidates.size() && state->track_candidates[offset])
            {
               std::scoped_lock lock(tracked_mutex);
               tracked_reading = *state->track_candidates[offset];
            }
         }
      }
      if (!capturing)
         continue;
      const std::string command_list_id = GetObjectId(command_list.Get());
      // A list can be executed again: its events are copied
      for (Event event : state->events)
      {
         event.queue = queue_id;
         event.command_list_id = command_list_id;
         Add(std::move(event));
      }
   }
}

// ---- Readback view queries ----

std::optional<D3D12_RESOURCE_STATES> FindListState(ID3D12GraphicsCommandList* command_list, ID3D12Resource* resource)
{
   const ListState* state = GetState(command_list);
   if (!state)
      return std::nullopt;
   const auto it = std::ranges::find(state->resource_states, resource, &std::pair<ID3D12Resource*, D3D12_RESOURCE_STATES>::first);
   return it != state->resource_states.end() ? std::optional(it->second) : std::nullopt;
}

std::optional<BoundView> FindBoundView(ID3D12GraphicsCommandList* command_list, Readback::ViewKind view, ShaderStage stage, uint32_t slot)
{
   const ListState* state = GetState(command_list);
   if (!state)
      return std::nullopt;
   const auto found = [&](const Descriptor& descriptor, std::optional<D3D12_RESOURCE_STATES> required) -> std::optional<BoundView> {
      if (!descriptor.resource)
         return std::nullopt;
      // A resource destroyed since the view was written, or another at its address, is never touched
      const std::optional<ResourceInfo> info = Resources::Descriptors::D3D12::FindResource(descriptor.resource);
      if (!info || (descriptor.resource_id && info->id != descriptor.resource_id))
         return std::nullopt;
      BoundView bound = {.resource = descriptor.resource, .format = GetViewFormat(descriptor), .state = required};
      if (!bound.state)
      {
         const auto it = std::ranges::find(state->resource_states, descriptor.resource, &std::pair<ID3D12Resource*, D3D12_RESOURCE_STATES>::first);
         if (it != state->resource_states.end())
            bound.state = it->second;
      }
      return bound;
   };
   switch (view)
   {
   case Readback::ViewKind::RenderTarget:
   {
      if (slot >= state->render_targets.size())
         return std::nullopt;
      const std::optional<Descriptor> descriptor = Resources::Descriptors::D3D12::Read(state->render_targets[slot]);
      // A render target being drawn to is in that state alone
      return descriptor && descriptor->kind == Kind::RenderTarget ? found(*descriptor, D3D12_RESOURCE_STATE_RENDER_TARGET) : std::nullopt;
   }
   case Readback::ViewKind::Depth:
   case Readback::ViewKind::Stencil:
   {
      if (!state->depth_stencil)
         return std::nullopt;
      const std::optional<Descriptor> descriptor = Resources::Descriptors::D3D12::Read(*state->depth_stencil);
      return descriptor && descriptor->kind == Kind::DepthStencil ? found(*descriptor, std::nullopt) : std::nullopt;
   }
   case Readback::ViewKind::ShaderResource:
   case Readback::ViewKind::UnorderedAccess:
   {
      const bool compute = stage == ShaderStage::Compute;
      const bool uav = view == Readback::ViewKind::UnorderedAccess;
      const RootLayout* layout = state->layouts[compute];
      if (!layout)
         return std::nullopt;
      const std::vector<RootArgument>& arguments = state->arguments[compute];
      for (size_t index = 0; index < layout->parameters.size() && index < arguments.size(); index++)
      {
         const RootParameter& parameter = layout->parameters[index];
         const RootArgument& argument = arguments[index];
         if (IsLumaParameter(*layout, index) || !IsVisible(parameter, compute, stage) || parameter.type != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE ||
            argument.type != RootArgument::Type::Table)
            continue;
         for (const D3D12_DESCRIPTOR_RANGE& range : parameter.ranges)
         {
            if (range.RegisterSpace != 0 || range.RangeType != (uav ? D3D12_DESCRIPTOR_RANGE_TYPE_UAV : D3D12_DESCRIPTOR_RANGE_TYPE_SRV) || slot < range.BaseShaderRegister ||
               slot - range.BaseShaderRegister >= range.NumDescriptors)
               continue;
            const std::optional<Descriptor> descriptor = Resources::Descriptors::D3D12::Read(D3D12_GPU_DESCRIPTOR_HANDLE{argument.value}, range.OffsetInDescriptorsFromTableStart + (slot - range.BaseShaderRegister));
            if (!descriptor || descriptor->kind != (uav ? Kind::UnorderedAccess : Kind::ShaderResource))
               return std::nullopt;
            // A UAV being written is in that state alone
            return found(*descriptor, uav ? std::optional(D3D12_RESOURCE_STATE_UNORDERED_ACCESS) : std::nullopt);
         }
      }
      return std::nullopt;
   }
   default: return std::nullopt;
   }
}

// ---- Cbuffer tracking and shader skipping ----

bool IsSkipped(ID3D12GraphicsCommandList* command_list, Shaders::StageSet stages)
{
   const Shaders::Variants::D3D12::BoundPipeline bound = Shaders::Variants::D3D12::GetBoundPipeline(command_list);
   return bound.tracked && IsAnyStageSkipped(bound.tracked->shaders, stages);
}

std::optional<Track::Target> TrackCall(ID3D12GraphicsCommandList* command_list, Shaders::StageSet stages)
{
   const Shaders::Variants::D3D12::BoundPipeline bound = Shaders::Variants::D3D12::GetBoundPipeline(command_list);
   const std::optional<Track::MatchedCall> matched = bound.tracked ? Track::MatchPass(bound.tracked->shaders, stages, bound.tracked->pipeline_hash) : std::nullopt;
   if (!matched)
      return std::nullopt;
   ListState* state = GetState(command_list);
   if (!state)
      return std::nullopt;
   const uint64_t generation = Track::GetGeneration();
   if (state->track_generation != generation)
   {
      state->track_generation = generation;
      state->track_match_count = 0;
      state->track_candidates.clear();
   }
   const uint32_t local_index = state->track_match_count++;
   if (local_index > matched->target.instance || size_t(local_index) >= MAX_TRACK_CANDIDATES)
      return std::nullopt;
   if (!matched->target.luma_name.empty())
   {
      if (state->track_candidates.size() <= size_t(local_index))
         state->track_candidates.resize(size_t(local_index) + 1);
      return matched->target;
   }
   std::vector<ConstantBuffer> buffers;
   AddConstantBuffers(buffers, *state, matched->target.stage == ShaderStage::Compute, matched->target.stage, matched->shader, &matched->target);
   if (buffers.empty() || buffers.front().contents.empty())
      return std::nullopt;
   ConstantBuffer& buffer = buffers.front();
   Track::Reading reading = {.buffer = std::move(buffer.id), .first_constant = buffer.first_constant, .constant_count = buffer.constant_count, .contents = std::move(buffer.contents)};
   if (state->track_candidates.size() <= size_t(local_index))
      state->track_candidates.resize(size_t(local_index) + 1);
   state->track_candidates[size_t(local_index)] = TrackedReading{matched->target, std::move(reading)};
   return std::nullopt;
}

void ReadLumaCbuffers(ID3D12GraphicsCommandList* command_list, Recording* recording, const std::optional<Track::Target>& target)
{
   const Shaders::Variants::D3D12::Built* bound = Shaders::Variants::D3D12::GetBound(command_list);
   if (!bound)
      return;
   const auto read = [command_list, bound](ShaderStage stage, uint32_t slot, std::string_view name) -> std::span<const std::byte> {
      const std::optional<uint32_t> entry = Resources::Database::Find(Utils::Hash::Name(name));
      const auto& shader = bound->compiled[size_t(stage)];
      if (!entry || !shader || !std::ranges::any_of(shader->requests, [&](const Shaders::Request& request) { return request.entry == *entry && request.slot == slot; }))
         return {};
      return Resources::Database::D3D12::GetBoundCbuffer(command_list, stage, *entry);
   };
   if (recording)
      for (ConstantBuffer& buffer : recording->event.constant_buffers)
         if (!buffer.luma_name.empty())
         {
            const std::span<const std::byte> bytes = read(buffer.stage, buffer.slot, buffer.luma_name);
            if (!bytes.empty())
               buffer.contents.assign(bytes.begin(), bytes.end());
         }
   if (target && target->space == Resources::Bindings::GetOptions().d3d12_space)
   {
      const std::span<const std::byte> bytes = read(target->stage, target->slot, target->luma_name);
      if (bytes.empty())
         return;
      if (ListState* state = GetState(command_list); state && !state->track_candidates.empty())
      {
         Track::Reading reading = {.buffer = target->luma_name, .contents = {bytes.begin(), bytes.end()}};
         state->track_candidates.back() = TrackedReading{*target, std::move(reading)};
      }
   }
}

void ReadBackTracked()
{
   copied_bytes = 0;
   std::optional<TrackedReading> reading;
   {
      std::scoped_lock lock(tracked_mutex);
      reading = std::exchange(tracked_reading, std::nullopt);
   }
   if (reading)
      Track::SetReading(std::move(reading->reading), &reading->target);
   else if (Track::IsActive())
      Track::SetReading(std::nullopt);
}
} // namespace D3D12

void RecordLumaPass(ID3D12GraphicsCommandList* command_list, std::string_view name, ShaderStage stage)
{
   if (!IsCapturing())
      return;
   Event event = {.type = EventType::LumaPass, .thread = GetCurrentThreadId(), .name = std::string(name)};
   if (stage != ShaderStage::Compute)
   {
      event.vertex_or_index_count = 4;
      event.instance_count = 1;
   }
   D3D12::End({.event = std::move(event), .command_list = command_list});
}
} // namespace Capture
} // namespace Trace
} // namespace Luma
#endif
