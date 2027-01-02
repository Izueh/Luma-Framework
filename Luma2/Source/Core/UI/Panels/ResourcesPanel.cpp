#include "UI/Panels/Panels.hpp"

#if DEVELOPMENT
#include <algorithm>
#include <array>
#include <format>
#include <string>
#include <vector>

#include <imgui.h>

#include "Resources/ResourceChains.hpp"
#include "Resources/ResourceDatabase.hpp"
#include "Resources/ResourceMirrors.hpp"
#include "Resources/ResourceAllocator.hpp"
#include "Resources/ResourcePool.hpp"
#include "Resources/ResourceScaling.hpp"
#include "Resources/ResourceUpgrades.hpp"
#include "Resources/SamplerMirrors.hpp"
#include "Trace/DebugDraw.hpp"
#include "Trace/FrameCapture.hpp"
#include "UI/Icons.hpp"
#include "UI/Style.hpp"
#include "UI/UI.hpp"
#include "Utils/Format.hpp"

namespace Luma {
namespace UI {
namespace Panels {
namespace {

using Widgets::PropertyRow;
using Widgets::TableColumn;
using Widgets::TableRow;
using Widgets::Tone;

size_t selected_mirror = SIZE_MAX;

std::string DescribeSize(const Resources::Upgrade::TextureInfo& desc)
{
   switch (desc.dimension)
   {
   case Resources::Upgrade::Dimension::Texture1D: return std::format("{} (1D)", desc.width);
   case Resources::Upgrade::Dimension::Texture3D: return std::format("{}x{}x{} (3D)", desc.width, desc.height, desc.depth_or_layers);
   default:
      return desc.depth_or_layers > 1 ? std::format("{}x{} [{}]{}", desc.width, desc.height, desc.depth_or_layers, desc.cube ? " cube" : "")
                                      : std::format("{}x{}", desc.width, desc.height);
   }
}

std::string DescribeBinds(const Resources::Upgrade::TextureInfo& desc)
{
   std::string binds;
   const auto add = [&](bool bound, std::string_view name) {
      if (bound)
         binds += std::format("{}{}", binds.empty() ? "" : " ", name);
   };
   add(desc.render_target, "RT");
   add(desc.unordered_access, "UA");
   add(desc.depth_stencil, "DS");
   return binds;
}

std::string FormatBytes(uint64_t bytes)
{
   return bytes >= (1ull << 20) ? std::format("{:.1f} MB", double(bytes) / double(1ull << 20)) : std::format("{:.1f} KB", double(bytes) / 1024.0);
}

void DrawMirrors()
{
   const Resources::Mirrors::Stats stats = Resources::Mirrors::GetStats();
   const Resources::Chains::Stats chains = Resources::Chains::GetStats();
   const Resources::Scaling::Stats scaling = Resources::Scaling::GetStats();
   const bool in_place = Resources::Upgrade::GetRules().method == Resources::Upgrade::Method::InPlace;
   const std::array<PropertyRow, 7> rows = {{
      {"Rules", Resources::Upgrade::IsNeeded() ? std::format("{} formats, {}", Resources::Upgrade::GetRules().formats.size(), in_place ? "in place" : "mirrors") : std::string("none"),
         Resources::Upgrade::IsNeeded() ? Tone::Info : Tone::Warning},
      {"In place", std::format("{} ({} resized, saved {})", stats.in_place, stats.in_place_resized, FormatBytes(stats.in_place_saved_bytes))},
      {"Mirrors", std::format("{} ({} scaled, {} pooled)", stats.mirrors, scaling.scaled_mirrors, scaling.pool_size)},
      {"Mirrored views", std::to_string(stats.views)},
      {"Mirror memory", FormatBytes(stats.bytes)},
      {"Chains", std::format("{} ({} seeds, {} direct, {} indirect, {} pending)", Resources::Chains::GetModeName(chains.mode), chains.seeds, chains.direct_propagations, chains.indirect_propagations, chains.deferred_queued)},
      {"Scaling", std::format("{} ({}, {} invalidations, {} vp, {} blits)", Resources::Scaling::GetModeName(scaling.mode), scaling.active ? "active" : "idle", scaling.invalidations, scaling.viewport_rescales, scaling.scaled_blits)},
   }};
   Widgets::PropertyGrid("MirrorTotals", rows);

   std::vector<Resources::Mirrors::Info> infos = Resources::Mirrors::GetInfos();
   std::ranges::sort(infos, std::greater{}, &Resources::Mirrors::Info::frame);

   if (!infos.empty())
   {
      std::vector<Widgets::ListEntry> list;
      list.reserve(infos.size());
      for (const Resources::Mirrors::Info& info : infos)
      {
         const std::string name = info.debug_name.empty() ? info.original : std::format("{} {}", info.original, info.debug_name);
         const std::string scaled_tag = info.is_scaled ? std::format(" [Scaled {}]", DescribeSize(info.mirror_desc)) : std::string();
         list.push_back({std::format("^ {} ({} -> {}) {}{}", name, Utils::Format::GetName(info.original_desc.format), Utils::Format::GetName(info.mirror_desc.format),
                            DescribeSize(info.original_desc), scaled_tag),
            info.is_scaled ? Tone::Injected : Tone::Info});
      }
      const float list_height = Widgets::GetFlexHeight(ImGui::GetTextLineHeightWithSpacing() * 8.f);
      Widgets::ListDetail(
         "MirrorsList", list, selected_mirror,
         [&](size_t index) {
            const Resources::Mirrors::Info& info = infos[index];
            const bool highlighted = Trace::Capture::GetTrackedResource() == info.original;
            const bool debugging = Trace::DebugDraw::GetTarget() == info.original;
            if (Widgets::Button(highlighted ? std::format("{} Unhighlight in Trace", Icons::STOP) : std::format("{} Highlight in Trace", Icons::TRACK),
                   highlighted ? Widgets::ButtonKind::Primary : Widgets::ButtonKind::Secondary, "Highlights draws using this texture in the Trace tab"))
               Trace::Capture::SetTrackedResource(highlighted ? std::string() : info.original);
            ImGui::SameLine();
            if (Widgets::Button(debugging ? std::format("{} Stop Debug Draw", Icons::STOP) : std::format("{} Debug Draw", Icons::DISPLAY),
                   debugging ? Widgets::ButtonKind::Primary : Widgets::ButtonKind::Secondary, "Renders a live preview of this texture through display composition"))
               debugging ? Trace::DebugDraw::Clear() : Trace::DebugDraw::SetTarget(info.original);

            const std::string origin_label = info.origin.shader_hash != 0
               ? std::format("{} 0x{:08X}", Resources::Chains::GetOriginName(info.origin.kind), info.origin.shader_hash)
               : std::string(Resources::Chains::GetOriginName(info.origin.kind));
            std::vector<PropertyRow> detail = {
               {"Original", info.original},
               {"Original format", std::string(Utils::Format::GetName(info.original_desc.format))},
               {"Mirror format", std::string(Utils::Format::GetName(info.mirror_desc.format)), Tone::Injected},
               {"Original size", DescribeSize(info.original_desc)},
               {"Mirror size", DescribeSize(info.mirror_desc), info.is_scaled ? Tone::Injected : Tone::Info},
               {"Origin", origin_label, info.origin.kind == Resources::Chains::OriginKind::Rule ? Tone::Info : Tone::Injected},
               {"Binds", DescribeBinds(info.original_desc)},
               {"Last frame", std::to_string(info.frame)},
            };
            if (!info.debug_name.empty())
               detail.push_back({"Debug name", info.debug_name});
            Widgets::PropertyGrid("MirrorDetail", detail);
         },
         list_height);
   }
}

void DrawDatabase()
{
   constexpr std::array<TableColumn, 4> COLUMNS = {{{"Name", 0.f}, {"Kind", 96.f}, {"Owner", 64.f}, {"File", 0.f}}};
   std::vector<TableRow> table;
   for (uint32_t index = 0; index < Resources::Database::GetCount(); index++)
   {
      const Resources::Database::Entry& entry = Resources::Database::Get(index);
      constexpr std::array<std::string_view, 3> KINDS = {"shader", "cbuffer", "texture"};
      const size_t kind = std::min<size_t>(size_t(entry.kind), KINDS.size() - 1);
      table.push_back({{entry.name}, {std::string(KINDS[kind]), Tone::Info}, {entry.owner == Resources::Database::Owner::Core ? "Core" : "Game"}, {entry.file}});
   }
   const float table_height = Widgets::GetFlexHeight(ImGui::GetTextLineHeightWithSpacing() * 6.f);
   Widgets::DataTable("Database", COLUMNS, table, table_height);
}
} // namespace

void DrawResources()
{
   Widgets::BeginFlexLayout("Resources");

   Widgets::BeginFlexItem(1.f);
   if (Widgets::Section("Texture Mirrors"))
   {
      DrawMirrors();
      Widgets::EndSection();
   }
   Widgets::EndFlexItem();

   Widgets::BeginFlexItem();
   if (Widgets::Section("Samplers"))
   {
      const std::array<PropertyRow, 3> rows = {{
         {"Upgrade", Resources::Samplers::IsNeeded() ? "on (Game::Options::samplers)" : "off", Resources::Samplers::IsNeeded() ? Tone::Info : Tone::Warning},
         {"Swapped", Resources::Samplers::IsSwapping() ? "yes" : "no"},
         {"LOD bias offset", std::format("{:.2f}", Resources::Samplers::GetShownLodBiasOffset())},
      }};
      Widgets::PropertyGrid("Samplers", rows);
      Widgets::EndSection();
   }
   if (Widgets::Section("Resource Pool"))
   {
      const Resources::Pool::Stats pool = Resources::Pool::GetStats();
      const std::array<PropertyRow, 7> rows = {{
         {"Pool", !pool.enabled ? "off (Game::Options::resource_pool)" : (pool.active ? "on (active)" : "paused (setting off)"),
            pool.active ? Tone::Info : Tone::Warning},
         {"Upload buffers", std::format("{} hits / {} misses", pool.upload_hits, pool.upload_misses)},
         {"Readback buffers", std::format("{} hits / {} misses", pool.readback_hits, pool.readback_misses)},
         {"Default buffers", std::format("{} hits / {} misses", pool.default_hits, pool.default_misses)},
         {"Streaming textures", std::format("{} hits / {} misses", pool.texture_hits, pool.texture_misses)},
         {"Resident in pool", std::format("{} resources ({}) | {} retiring", pool.pooled_buffers, FormatBytes(pool.pooled_bytes), pool.retiring_buffers)},
         {"Deferred releases", std::format("{} queued / {} drained (worst {:.2f} ms)", pool.deferred_queued, pool.deferred_drained, pool.worst_drain_ms)},
      }};
      Widgets::PropertyGrid("ResourcePool", rows);
      Widgets::EndSection();
   }
   if (Widgets::Section("Luma's Textures"))
   {
      const Resources::Allocator::Stats allocator = Resources::Allocator::GetStats();
      const std::array<PropertyRow, 3> rows = {{
         {"Kept", std::format("{} textures ({}) | {} created", allocator.textures, FormatBytes(allocator.bytes), allocator.created)},
         {"Temporaries", std::format("{} textures ({})", allocator.transient_textures, FormatBytes(allocator.transient_bytes))},
         {"Temporary reuse", std::format("{} hits / {} misses", allocator.transient_hits, allocator.transient_misses)},
      }};
      Widgets::PropertyGrid("ResourceAllocator", rows);
      Widgets::EndSection();
   }
   Widgets::EndFlexItem();

   Widgets::BeginFlexItem(1.f);
   if (Widgets::Section("Luma's Resources"))
   {
      DrawDatabase();
      Widgets::EndSection();
   }
   Widgets::EndFlexItem();

   Widgets::EndFlexLayout();
}
} // namespace Panels
} // namespace UI
} // namespace Luma
#endif
