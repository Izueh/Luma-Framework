#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <format>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "Common/Device.hpp"
#include "Common/Math.hpp"
#include "Hooks/HookFunctions.hpp"
#include "Hooks/ObjectLifetime.hpp"
#include "Resources/ResourceChains.hpp"
#include "Resources/ResourceScaling.hpp"
#include "Resources/ResourceUpgrades.hpp"
#include "Shaders/ShadersModule.hpp"
#include "Utils/DXGI/DXGIFormat.hpp"

namespace Luma {
namespace Resources {
namespace Mirrors {

struct Stats
{
   uint32_t mirrors = 0;
   uint64_t bytes = 0;
   uint32_t views = 0;
   // Upgrade::Method::InPlace textures, and the bytes the mirrors they don't have would have taken
   uint32_t in_place = 0;
   uint64_t in_place_saved_bytes = 0;
   // Of those, the ones whose size was upgraded too (custom dimensions)
   uint32_t in_place_resized = 0;
};

struct MirrorSummary
{
   Upgrade::TextureInfo original_info;
   Upgrade::TextureInfo mirror_info;
   Chains::Origin origin = {};
   bool is_scaled = false;
   bool pending = false;
};

#if DEVELOPMENT
struct Info
{
   std::string original;
   std::string debug_name;
   Upgrade::TextureInfo original_desc;
   Upgrade::TextureInfo mirror_desc;
   Chains::Origin origin = {};
   bool is_scaled = false;
   uint64_t frame = 0;
};
#endif

template <typename Resource>
struct OriginalState
{
   Resource* original = nullptr;
};

enum class CopyAction : uint8_t
{
   Original,
   DirectMirrorCopy,
   NeedsConvertingCopy,
};

template <typename Resource>
struct CopyPlan
{
   CopyAction action = CopyAction::Original;
   Resource* destination = nullptr;
   Resource* source = nullptr;
   bool destination_mirrored = false;
   bool source_mirrored = false;
};

void Register();
bool IsSupported();
bool IsNeeded();
bool IsSwapping();
bool HasAnyMirrors();
Hooks::D3D11::Functions GetD3D11Functions();
Hooks::D3D12::Functions GetD3D12Functions();

Stats GetStats();
void CountMirror(int32_t count, int64_t bytes);
void CountInPlace(int32_t count, int64_t saved_bytes, bool resized);
bool HasAnyInPlace();
bool HasAnyResizedInPlace();
void CountView(int32_t count);
void LogCreationFailure(std::string_view what, HRESULT result);
uint64_t EstimateBytes(const Upgrade::TextureInfo& info);
bool ShouldScaleToOutput(const Upgrade::TextureInfo& info, const Upgrade::FrameState& frame_state);
Upgrade::TextureInfo ScaleToOutput(Upgrade::TextureInfo info, const Upgrade::FrameState& frame_state);
// The mirror a target chained from the mirror `source`, or a seed without one, is written in: none when it stays in what it has
// (`existing`, the mirror bound at any time)
std::optional<Upgrade::TextureInfo> PlanMirror(const Upgrade::TextureInfo& info, const Upgrade::TextureInfo* existing, const Upgrade::TextureInfo* source, bool can_scale,
   const Upgrade::FrameState& frame_state);
DXGI_FORMAT GetResolveFormat(DXGI_FORMAT game_format, DXGI_FORMAT original_format, DXGI_FORMAT mirror_format);

#if DEVELOPMENT
void AddInfo(const void* mirror, Info info);
void RemoveInfo(const void* mirror);
std::vector<Info> GetInfos();
#endif

// The mirror bound in place of its original at any time: in another format, or resized by custom dimensions
template <typename Resource, typename OwnedResource>
struct MirrorState
{
   OwnedResource mirror;
   Upgrade::TextureInfo original_info;
   Upgrade::TextureInfo info;
   Chains::Origin origin = {};
   int64_t bytes = 0;
   bool is_scaled = false;

   MirrorState(Resource* original, OwnedResource&& resource, const Upgrade::TextureInfo& original_info, const Upgrade::TextureInfo& info, Chains::Origin origin) : mirror(std::move(resource)), original_info(original_info), info(info), origin(origin), bytes(int64_t(EstimateBytes(info))),
                                                                                                                                                                   is_scaled(info.width != original_info.width || info.height != original_info.height)
   {
      Hooks::Lifetime::SetState<OriginalState<Resource>>(mirror.Get(), original);
      CountMirror(1, bytes);
      if (is_scaled)
         Scaling::CountScaledMirror(1);
#if DEVELOPMENT
      AddInfo(mirror.Get(), {.original = std::format("0x{:X}", reinterpret_cast<uintptr_t>(original)), .original_desc = original_info, .mirror_desc = info, .origin = origin, .is_scaled = is_scaled, .frame = Shaders::GetFrame()});
#endif
   }

   MirrorState(const MirrorState&) = delete;
   MirrorState& operator=(const MirrorState&) = delete;

   ~MirrorState()
   {
      Hooks::Lifetime::RemoveState<OriginalState<Resource>>(mirror.Get());
      CountMirror(-1, -bytes);
      if (is_scaled)
         Scaling::CountScaledMirror(-1);
#if DEVELOPMENT
      RemoveInfo(mirror.Get());
#endif
   }
};

// The scaling window a scaled mirror was last written in: outside it, and in any later one, its content is out of date
struct ScaledContent
{
   const Device device;
   std::atomic<uint64_t> window = 0;

   explicit ScaledContent(Device device) : device(device) {}

   bool IsLive() const
   {
      const uint64_t written = window.load(std::memory_order_relaxed);
      return written != 0 && written == Scaling::GetActiveWindow(device);
   }

   void MarkWritten() { window.store(Scaling::GetActiveWindow(device), std::memory_order_relaxed); }

   void Invalidate() { window.store(0, std::memory_order_relaxed); }
};

// Beside the mirror above, at the output resolution and bound only within the scaling window that wrote it. Kept for the next ones.
template <typename Resource, typename OwnedResource>
struct ScaledMirrorState : MirrorState<Resource, OwnedResource>
{
   std::shared_ptr<ScaledContent> content;

   ScaledMirrorState(Device device, Resource* original, OwnedResource&& resource, const Upgrade::TextureInfo& original_info, const Upgrade::TextureInfo& info,
      Chains::Origin origin) : MirrorState<Resource, OwnedResource>(original, std::move(resource), original_info, info, origin), content(std::make_shared<ScaledContent>(device))
   {
   }
};

// A texture upgraded in place: its own desc is `info`, the game asked for `original_info` (another format, and with custom dimensions
// another width, height and mip count)
struct InPlaceState
{
   Upgrade::TextureInfo original_info;
   Upgrade::TextureInfo info;
   int64_t saved_bytes = 0;
   bool resized = false;

   ~InPlaceState() { CountInPlace(-1, -saved_bytes, resized); }
};

template <typename Resource>
void AttachInPlace(Resource* texture, const Upgrade::TextureInfo& original_info, const Upgrade::TextureInfo& info)
{
   const int64_t saved = int64_t(EstimateBytes(info));
   const bool resized = info.width != original_info.width || info.height != original_info.height || info.levels != original_info.levels;
   // Counted before SetState so a failed attach uncounts on destruction
   CountInPlace(1, saved, resized);
   Hooks::Lifetime::SetState<InPlaceState>(texture, original_info, info, saved, resized);
}

template <typename Resource>
const InPlaceState* FindInPlace(Resource* resource)
{
   if (!resource || !HasAnyInPlace())
      return nullptr;
   return Hooks::Lifetime::GetState<InPlaceState>(resource);
}

inline Math::float2 GetInPlaceScale(const InPlaceState* state)
{
   if (!state || !state->resized)
      return {1.f, 1.f};
   return {float(state->info.width) / float(std::max(state->original_info.width, 1u)),
      float(state->info.height) / float(std::max(state->original_info.height, 1u))};
}

template <typename Resource>
const Upgrade::TextureInfo* FindSpoofedDesc(Resource* resource)
{
   if (!Upgrade::GetRules().spoof_description)
      return nullptr;
   const InPlaceState* state = FindInPlace(resource);
   return state ? &state->original_info : nullptr;
}

template <typename OwnedResource, typename Resource>
const MirrorState<Resource, OwnedResource>* FindMirrorState(Resource* resource)
{
   if (!resource || !HasAnyMirrors())
      return nullptr;
   return Hooks::Lifetime::GetState<MirrorState<Resource, OwnedResource>>(resource);
}

// Whether or not its content is live
template <typename OwnedResource, typename Resource>
const ScaledMirrorState<Resource, OwnedResource>* FindScaledMirrorState(Resource* resource)
{
   if (!resource || !Scaling::HasScaledMirrors())
      return nullptr;
   return Hooks::Lifetime::GetState<ScaledMirrorState<Resource, OwnedResource>>(resource);
}

template <typename OwnedResource, typename Resource>
bool HasScaledMirror(Resource* resource, const Upgrade::TextureInfo& info)
{
   const auto* state = FindScaledMirrorState<OwnedResource>(resource);
   return state && state->info.width == info.width && state->info.height == info.height && state->info.format == info.format;
}

template <typename OwnedResource, typename Resource>
const ScaledMirrorState<Resource, OwnedResource>* FindLiveScaledMirrorState(Resource* resource)
{
   if (!Scaling::IsAnyActive())
      return nullptr;
   const auto* state = FindScaledMirrorState<OwnedResource>(resource);
   return state && state->content->IsLive() ? state : nullptr;
}

// The mirror to use for the resource now: the scaled one while live, else the one bound at any time
template <typename OwnedResource, typename Resource>
const MirrorState<Resource, OwnedResource>* FindActiveMirrorState(Resource* resource)
{
   if (const auto* scaled = FindLiveScaledMirrorState<OwnedResource>(resource))
      return scaled;
   return FindMirrorState<OwnedResource>(resource);
}

template <typename OwnedResource, typename Resource>
Resource* FindMirror(Resource* resource)
{
   const auto* state = FindActiveMirrorState<OwnedResource>(resource);
   return state ? state->mirror.Get() : nullptr;
}

template <typename Resource, typename OwnedResource>
Math::float2 GetMirrorScale(const MirrorState<Resource, OwnedResource>* state)
{
   if (!state || !state->is_scaled)
      return {1.f, 1.f};
   return {float(state->info.width) / float(std::max(state->original_info.width, 1u)),
      float(state->info.height) / float(std::max(state->original_info.height, 1u))};
}

template <typename Resource>
Resource* FindOriginal(Resource* mirror)
{
   if (!mirror || !HasAnyMirrors())
      return nullptr;
   const auto* state = Hooks::Lifetime::GetState<OriginalState<Resource>>(mirror);
   return state ? state->original : nullptr;
}

// Of a mirror, not of its original
template <typename OwnedResource, typename Resource>
const MirrorState<Resource, OwnedResource>* FindStateOfMirror(Resource* mirror)
{
   Resource* original = FindOriginal(mirror);
   if (!original)
      return nullptr;
   if (const auto* state = FindMirrorState<OwnedResource>(original); state && state->mirror.Get() == mirror)
      return state;
   const auto* scaled = FindScaledMirrorState<OwnedResource>(original);
   return scaled && scaled->mirror.Get() == mirror ? scaled : nullptr;
}

template <typename Resource, typename GetFormatFn>
CopyPlan<Resource> PlanCopy(Resource* destination, Resource* source, Resource* (*get_mirror)(Resource*), GetFormatFn&& get_format)
{
   if (!HasAnyMirrors())
      return {};
   Resource* mirror_dst = destination ? get_mirror(destination) : nullptr;
   Resource* mirror_src = source ? get_mirror(source) : nullptr;
   if (!mirror_dst && !mirror_src)
      return {};
   Resource* final_dst = mirror_dst ? mirror_dst : destination;
   Resource* final_src = mirror_src ? mirror_src : source;
   const bool compatible = final_dst && final_src && Utils::Format::DXGI::AreCopyCompatible(get_format(final_dst), get_format(final_src));
   return {
      .action = compatible ? CopyAction::DirectMirrorCopy : CopyAction::NeedsConvertingCopy,
      .destination = final_dst,
      .source = final_src,
      .destination_mirrored = mirror_dst != nullptr,
      .source_mirrored = mirror_src != nullptr,
   };
}
} // namespace Mirrors
} // namespace Resources
} // namespace Luma
