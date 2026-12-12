#include "UI/OverlayWindow.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cfloat>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <imgui.h>
#include <imgui_internal.h>

#include "Display/DisplayMode.hpp"
#include "Effects/FrameGeneration/FrameGeneration.hpp"
#include "Effects/SuperResolution/SuperResolution.hpp"
#include "Game/GameRegistry.hpp"
#include "Hooks/HookManager.hpp"
#include "Resources/ResourceMirrors.hpp"
#include "Settings/SettingKeys.hpp"
#include "Settings/SettingsRegistry.hpp"
#include "Shaders/ShaderDefines.hpp"
#include "Shaders/ShaderPatching.hpp"
#include "Shaders/Shaders.hpp"
#include "System/JobQueue.hpp"
#include "Trace/Performance.hpp"
#include "Trace/RuntimeStatus.hpp"
#if DEVELOPMENT
#include "Trace/D3D12/D3D12Stats.hpp"
#endif
#include "UI/Icons.hpp"
#include "UI/Overlay.hpp"
#include "UI/OverlayInput.hpp"
#include "UI/Panels/PatchesPanel.hpp"
#include "UI/Panels/ProfilePanel.hpp"
#include "UI/Panels/ResourcesPanel.hpp"
#include "UI/Panels/ShadersPanel.hpp"
#include "UI/Panels/TracePanel.hpp"
#include "UI/Style.hpp"
#include "UI/Widgets.hpp"

namespace Luma {
namespace UI {
namespace {
using Widgets::Tone;

enum class Tab : uint8_t
{
   Settings,
   Framework,
   Overlay,
#if DEVELOPMENT
   Development,
   Shaders,
   Patches,
   Resources,
   Trace,
   Profile,
#endif
#if DEVELOPMENT || TEST
   Info,
#else
   About,
#endif
};

Tab current_tab = Tab::Settings;
std::atomic<bool> reset_window_layout = false;
bool capturing_enabled_key = false;

// Shared project links appended after each game's donation links in the footer
constexpr std::array<Game::Link, 2> CORE_LINKS = {{
   {"Join our \"HDR Den\" Discord", "https://discord.gg/J9fM3EVuEZ"},
   {"Contribute on Github", "https://github.com/Filoppi/Luma-Framework"},
}};

std::vector<Game::Link> CollectFooterLinks(const Game::Info& info)
{
   std::vector<Game::Link> links(info.links.begin(), info.links.end());
   for (const Game::Link& core_link : CORE_LINKS)
   {
      if (std::ranges::none_of(links, [&](const Game::Link& existing) { return existing.url == core_link.url; }))
         links.push_back(core_link);
   }
   return links;
}

bool IsShown(const Settings::Setting& setting)
{
   return Settings::IsVisibleInBuild(setting.visibility) && (!setting.is_visible || setting.is_visible());
}

void CallPanel(void (*panel)())
{
   if (panel)
      panel();
}

void DrawHeader(const Trace::OverlaySummary& summary)
{
   const Game::Info& info = Game::Registry::GetInfo();

   // Update captured on/off hotkey if the header keybind button requested one
   uint32_t enabled_key_code = Settings::Get(Settings::Core::ENABLED_KEY).code;
   if (capturing_enabled_key && !Input::IsCapturingKey())
   {
      capturing_enabled_key = false;
      if (const uint32_t captured = Input::TakeCapturedKey(); captured && captured != enabled_key_code)
      {
         enabled_key_code = captured;
         Settings::Set(Settings::Core::ENABLED_KEY, Settings::Key{captured});
      }
   }
   const std::string key_name = capturing_enabled_key ? "..." : Input::GetKeyName(enabled_key_code);
   const std::string key_label = std::format("{} {}", Icons::KEYBOARD, key_name);

   // Right aligned: the API, optional detach/reattach button (Development), compact on/off hotkey button, then the global switch
   const std::string_view api = summary.primary_swapchain ? std::string_view(summary.primary_swapchain->api) : std::string_view();
   const float unit = Style::Scale(Style::Sizes::UNIT);
   const ImGuiStyle& style = ImGui::GetStyle();
   const float key_width = ImGui::CalcTextSize(key_label.c_str()).x + style.FramePadding.x * 2.f;
   const float toggle_width = ImGui::GetFrameHeight() * 1.8f + ImGui::CalcTextSize(Icons::POWER).x + style.ItemInnerSpacing.x;
   const float api_width = api.empty() ? 0.f : ImGui::CalcTextSize(api.data(), api.data() + api.size()).x + unit * 2.5f;
#if DEVELOPMENT
   const bool detached = IsDetached();
   const char* detach_icon = detached ? Icons::ATTACH : Icons::DETACH;
   const float detach_width = ImGui::CalcTextSize(detach_icon).x + style.FramePadding.x * 2.f + style.ItemSpacing.x;
#else
   const float detach_width = 0.f;
#endif
   const float right_width = api_width + detach_width + key_width + style.ItemSpacing.x + toggle_width;
   const float version_width = info.version.empty() ? 0.f : ImGui::CalcTextSize(info.version.data(), info.version.data() + info.version.size()).x + style.ItemSpacing.x;
   const float title_max_width = std::max(unit * 8.f, ImGui::GetContentRegionAvail().x - right_width - version_width - unit * 2.f);

   ImGui::AlignTextToFramePadding();
   Widgets::TextEllipsis(info.name.empty() ? std::string_view("Luma") : info.name, title_max_width);
   ImGui::SameLine();
   Widgets::TextDim(info.version);
   ImGui::SameLine(std::max(ImGui::GetCursorPosX() + unit * 2.f, ImGui::GetContentRegionMax().x - right_width));
   if (!api.empty())
   {
      Widgets::TextDim(api);
      ImGui::SameLine(0.f, unit * 2.5f);
   }
#if DEVELOPMENT
   ImGui::PushStyleColor(ImGuiCol_Text, detached ? Style::Colors::ACCENT : Style::Colors::TEXT_DIM);
   if (ImGui::Button(std::format("{}###HeaderDetach", detach_icon).c_str()))
      Settings::Set(Settings::Core::OVERLAY_DETACHED, !detached);
   ImGui::PopStyleColor();
   Widgets::Tooltip(detached ? "Reattach overlay to the game window" : "Detach overlay into a separate OS window");
   ImGui::SameLine();
#endif
   ImGui::PushStyleColor(ImGuiCol_Text, capturing_enabled_key ? Style::Colors::ACCENT : Style::Colors::TEXT_DIM);
   if (ImGui::Button(std::format("{}###HeaderEnabledKey", key_label).c_str()))
   {
      capturing_enabled_key = true;
      Input::CaptureKey();
   }
   ImGui::PopStyleColor();
   Widgets::Tooltip(capturing_enabled_key ? "Press a key for the Luma on/off hotkey (Escape cancels)" : "Luma on/off hotkey (click to rebind)");
   ImGui::SameLine();
   bool enabled = Settings::IsEnabled();
   ImGui::PushStyleColor(ImGuiCol_Text, enabled ? Style::Colors::ACCENT : Style::Colors::ICON_DISABLED);
   ImGui::TextUnformatted(Icons::POWER);
   ImGui::PopStyleColor();
   ImGui::SameLine(0.f, style.ItemInnerSpacing.x);
   if (Widgets::Toggle("Enabled", enabled))
      Settings::Set(Settings::Core::ENABLED, enabled);
   Widgets::Tooltip(std::format("Luma {} ({} switches it)", enabled ? "on" : "off, the game's own image", Input::GetKeyName(enabled_key_code)));
   ImGui::Separator();
}

// Defines changed while Auto Compile is off apply once compiled: one banner says so, the rows are tagged "pending"
void DrawPendingCompile(const SettingsSection& section)
{
   const size_t pending = std::ranges::count_if(section.settings, [](const Settings::Setting* setting) { return Shaders::Defines::IsPending(*setting); });
   if (pending == 0)
      return;
   const std::string text = std::format("{} define{} changed since the shaders were built, applied once they compile", pending, pending == 1 ? "" : "s");
   const bool compiling = Shaders::IsCompiling();
   ImGui::BeginDisabled(compiling);
   if (Widgets::Banner(Tone::Warning, text, "Compile Shaders", compiling ? "Shader compilation is already running" : "Compiles the shaders with the defines as they are now"))
      Shaders::Reload();
   ImGui::EndDisabled();
}

// Super resolution and frame generation status
std::optional<Effects::FG::Type> GetPickedType(Effects::FG::Provider provider)
{
   switch (provider)
   {
   case Effects::FG::Provider::DlssG: return Effects::FG::Type::DlssG;
   case Effects::FG::Provider::XeSSFG: return Effects::FG::Type::XeSSFG;
   case Effects::FG::Provider::FsrFg: return Effects::FG::Type::FsrFg;
   case Effects::FG::Provider::Off:
   case Effects::FG::Provider::Auto:
   case Effects::FG::Provider::Count: break;
   }
   return std::nullopt;
}

std::string GetIdleFgReason(const Effects::FG::RuntimeInfo& fg)
{
   if (!fg.enabled)
      return "Luma is off";
   if (!fg.output_supported)
      return std::format("{} can't present this output mode's format (scRGB): pick HDR10", Effects::FG::GetTypeName(*fg.active_type));
   if (!fg.has_depth || !fg.has_motion_vectors)
      return "This frame had no depth or motion vectors (menus, loading screens)";
   return "The provider skipped this frame";
}

Widgets::Chip GetChip(Effects::SR::Type type)
{
   switch (type)
   {
   case Effects::SR::Type::Dlss: return Widgets::Chip::Nvidia;
   case Effects::SR::Type::Fsr3:
   case Effects::SR::Type::Fsr4: return Widgets::Chip::Amd;
   case Effects::SR::Type::XeSS: return Widgets::Chip::Intel;
   case Effects::SR::Type::None:
   case Effects::SR::Type::Count: break;
   }
   return Widgets::Chip::Idle;
}

Widgets::Chip GetChip(Effects::FG::Type type)
{
   switch (type)
   {
   case Effects::FG::Type::DlssG: return Widgets::Chip::Nvidia;
   case Effects::FG::Type::FsrFg: return Widgets::Chip::Amd;
   case Effects::FG::Type::XeSSFG: return Widgets::Chip::Intel;
   case Effects::FG::Type::Count: break;
   }
   return Widgets::Chip::Idle;
}

// The SR and FG running, each in its vendor's color (grey when selected but not running this frame), and the frame rate
std::vector<Widgets::StatusItem> GetRenderingItems()
{
   std::vector<Widgets::StatusItem> items;
   const Effects::SR::RuntimeInfo sr = Effects::SR::GetRuntimeInfo();
   if (sr.user_type != Effects::SR::UserType::None && sr.active_type != Effects::SR::Type::None)
   {
      const bool running = sr.drew_this_frame;
      items.push_back({.text = std::string(Effects::SR::GetTypeName(sr.active_type)),
         .tooltip = running ? "Super resolution ran on the last frame" : "Super resolution didn't run on the last frame (menus, loading screens)",
         .chip = running ? GetChip(sr.active_type) : Widgets::Chip::Idle});
   }
   const Effects::FG::RuntimeInfo fg = Effects::FG::GetRuntimeInfo();
   // Off hides it at once, though the backend's swapchain stays until the next start
   if (fg.active_type && !fg.deferred_to_native_fg && fg.provider != Effects::FG::Provider::Off)
   {
      const std::string name(Effects::FG::GetTypeName(*fg.active_type));
      items.push_back({.text = fg.generating ? std::format("{} {}x", name, fg.requested_multiplier) : name,
         .tooltip = fg.generating ? std::format("Generating at up to {}x", fg.requested_multiplier) : GetIdleFgReason(fg),
         .chip = fg.generating ? GetChip(*fg.active_type) : Widgets::Chip::Idle});
   }
   const Trace::Performance::FramePacing pacing = Trace::Performance::GetFramePacing();
   if (pacing.native_fps <= 0.f)
      return items;
   // Less than this over the native rate is timing noise, not generated frames
   const bool generated = pacing.output_fps > pacing.native_fps * 1.05f;
   items.push_back({.icon = Icons::PERFORMANCE,
      .text = generated ? std::format("{:.0f} / {:.0f} fps", pacing.native_fps, pacing.output_fps) : std::format("{:.0f} fps", pacing.native_fps),
      .tooltip = generated ? std::format("{:.1f} ms per rendered frame, {:.0f} rendered and {:.0f} on screen per second", pacing.frame_time_ms,
                                pacing.native_fps, pacing.output_fps)
                           : std::format("{:.1f} ms per frame", pacing.frame_time_ms)});
   return items;
}

// One tag: what runs, or what it takes to run what was picked. Nothing while Off.
void DrawFgState(const Effects::FG::RuntimeInfo& fg)
{
   if (fg.deferred_to_native_fg)
   {
      Widgets::Tag(std::format("{} The game's frame generation is running", Icons::INFO), Tone::Info,
         "Luma's frame generation stands down while the game's own is on");
      return;
   }
   if (fg.provider == Effects::FG::Provider::Off)
      return;
   if (fg.switch_waits_for_window)
   {
      Widgets::Tag(std::format("{} Switching after exclusive fullscreen", Icons::INFO), Tone::Info,
         "Exclusive fullscreen keeps its swapchain: the switch applies once the game is in a window or borderless");
      return;
   }
   if (fg.switch_pending)
   {
      Widgets::Tag(std::format("{} Switching frame generation", Icons::INFO), Tone::Info, "Applies at a presentation boundary");
      return;
   }
   if (fg.live_switch_supported && fg.switch_error)
   {
      Widgets::Tag(std::format("{} Provider switch failed", Icons::WARNING), Tone::Warning,
         std::format("Luma could not switch providers (0x{:08X}). See Luma.log.", uint32_t(*fg.switch_error)));
      return;
   }
   // The provider row's own Restart tag decides: only a change since launch that this swapchain can't apply live
   const Settings::Setting* provider_setting = Settings::Find(Settings::Core::FG_TYPE.key);
   const bool restart_pending = provider_setting && Settings::IsRestartPending(*provider_setting);
   if (!fg.active_type)
   {
      if (restart_pending)
         Widgets::Tag(std::format("{} Restart to start it", Icons::WARNING), Tone::Warning,
            "This swapchain can't start frame generation during play. If it doesn't start after a restart, see Luma.log.");
      else
         Widgets::Tag(std::format("{} Provider unavailable", Icons::WARNING), Tone::Warning, "See Luma.log for provider initialization results");
      return;
   }
   const std::string name(Effects::FG::GetTypeName(*fg.active_type));
   if (restart_pending)
   {
      const std::optional<Effects::FG::Type> picked = GetPickedType(fg.provider);
      Widgets::Tag(picked ? std::format("{} Restart to switch to {}", Icons::WARNING, Effects::FG::GetTypeName(*picked))
                          : std::format("{} Restart to switch", Icons::WARNING),
         Tone::Warning, std::format("This swapchain can't switch during play: {} runs until the game restarts", name));
      return;
   }
   const std::string low_latency = fg.active_low_latency ? std::format(" + {}", Effects::FG::GetLowLatencyName(*fg.active_low_latency)) : "";
   if (fg.generating)
      Widgets::Tag(std::format("{} {} {}x{}", Icons::SUCCESS, name, fg.requested_multiplier, low_latency), Tone::Success, "Generating frames");
   else
      Widgets::Tag(std::format("{} {} not generating", Icons::INFO, name), Tone::Info, GetIdleFgReason(fg));
}

void DrawD3D11SettingsRow(const Settings::Setting& setting)
{
   if (setting.key == Settings::Core::SR_TYPE.key)
   {
      using Effects::SR::Type;
      using Effects::SR::UserType;
      const auto sr = Effects::SR::GetRuntimeInfo();
      const auto needs_interop = [&](Type type) { return type == Type::Fsr4 || (type == Type::XeSS && sr.backends[size_t(type)].requires_dx12_interop); };
      std::array<std::string_view, size_t(UserType::Count)> labels;
      std::ranges::copy(setting.enum_labels, labels.begin());
      labels[size_t(UserType::Fsr4)] = "FSR 4 (DX12 Interop)";
      if (needs_interop(Type::XeSS))
         labels[size_t(UserType::XeSS)] = "XeSS (DX12 Interop)";
      if (needs_interop(Effects::SR::GetAutoType(sr.backends)))
         labels[size_t(UserType::Auto)] = "Auto (DX12 Interop)";
      Settings::Setting display = setting;
      display.enum_labels = labels;
      Widgets::SettingRow(display);
   }
   else if (setting.key == Settings::Core::FG_TYPE.key)
   {
      constexpr std::array<std::string_view, size_t(Effects::FG::Provider::Count)> labels = {
         "Off", "Auto (DX12 Interop)", "DLSS-G (DX12 Interop)", "XeSS-FG (DX12 Interop)", "FSR FG (DX12 Interop)"};
      Settings::Setting display = setting;
      display.enum_labels = labels;
      Widgets::SettingRow(display);
   }
   else
      Widgets::SettingRow(setting);
}

void DrawSection(const SettingsSection& section, std::optional<bool> force_open, Api api)
{
   if (section.settings.empty())
      return;
   if (force_open)
      Widgets::SetNextSectionOpen(*force_open);
   if (!Widgets::Section(section.title, section.default_open))
      return;
   if (section.role == SettingsSection::Role::Defines)
      DrawPendingCompile(section);
   if (section.title == "Display" && Display::DisplayMode::IsHdr() &&
      Settings::Get(Settings::Core::PAPER_WHITE) > Settings::Get(Settings::Core::PEAK_WHITE))
   {
      if (Widgets::Banner(Tone::Warning, "Your Paper White setting is greater than your Peak White setting, the image will either look bad or broken.",
             "Reset Paper White", "Resets Paper White to its default value"))
         Settings::Reset(Settings::Core::PAPER_WHITE.key);
   }
   if (section.title == "Upscaling")
   {
      const Effects::SR::RuntimeInfo sr = Effects::SR::GetRuntimeInfo();
      if (sr.user_type != Effects::SR::UserType::None)
      {
         if (sr.drew_this_frame && sr.active_type != Effects::SR::Type::None)
         {
            const std::string res = (sr.last_draw.render_width == sr.settings.output_width && sr.last_draw.render_height == sr.settings.output_height)
               ? std::format("{}x{}", sr.settings.output_width, sr.settings.output_height)
               : std::format("{}x{} -> {}x{}", sr.last_draw.render_width, sr.last_draw.render_height, sr.settings.output_width, sr.settings.output_height);
            Widgets::Tag(std::format("{} {} Active ({})", Icons::SUCCESS, Effects::SR::GetTypeName(sr.active_type), res), Tone::Success,
               "Super Resolution ran on the last frame");
         }
         else if (sr.active_type == Effects::SR::Type::None)
         {
            Widgets::Tag(std::format("{} Selected backend unavailable on this GPU", Icons::WARNING), Tone::Warning,
               "The selected upscaler is not supported on this hardware or its runtime DLL failed to initialize");
         }
         else
         {
            Widgets::Tag(std::format("{} {} Ready (inactive in current scene)", Icons::WARNING, Effects::SR::GetTypeName(sr.active_type)), Tone::Warning,
               "Super Resolution is initialized but did not draw on the last frame (e.g. menu or unsupported pass)");
         }
      }
   }
   if (section.title == "Frame Generation")
      DrawFgState(Effects::FG::GetRuntimeInfo());
   for (const Settings::Setting* setting : section.settings)
   {
      if (api == Api::D3D11)
         DrawD3D11SettingsRow(*setting);
      else
         Widgets::SettingRow(*setting);
   }
   Widgets::EndSection();
}

void DrawSettingsTab(SettingsTab tab, Api api)
{
   const std::vector<SettingsSection> sections = CollectSettingsSections(tab);
   std::optional<bool> force_open;
   if (sections.size() > 1)
   {
      ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(ImGui::GetStyle().FramePadding.x, ImGui::GetStyle().FramePadding.y * 0.65f));
      if (Widgets::Button("Expand All", Widgets::ButtonKind::Secondary, "Expands every section on this tab"))
         force_open = true;
      ImGui::SameLine();
      if (Widgets::Button("Collapse All", Widgets::ButtonKind::Secondary, "Collapses every section on this tab"))
         force_open = false;
      ImGui::PopStyleVar();
   }
   for (const SettingsSection& section : sections)
      DrawSection(section, force_open, api);
   if (tab == SettingsTab::Settings)
      CallPanel(Game::Registry::GetPanels().settings);
   else if (tab == SettingsTab::Overlay)
   {
      if (Widgets::Button("Reset Layout", Widgets::ButtonKind::Secondary, "Resets overlay window size, position, and column widths saved in Luma.toml"))
         ResetLayout();
   }
#if DEVELOPMENT
   else if (tab == SettingsTab::Development && Game::Registry::GetPanels().development)
   {
      if (force_open)
         Widgets::SetNextSectionOpen(*force_open);
      if (Widgets::Section("Game Development", true))
      {
         Game::Registry::GetPanels().development();
         Widgets::EndSection();
      }
   }
#endif
}

// Headings in Info::credits end with ":" ("Main:", "Third Party:"), the rest are the names under them
void DrawCredits(std::span<const std::string_view> credits)
{
   for (const std::string_view line : credits)
   {
      if (line.ends_with(':'))
         Widgets::Caption(line);
      else
         Widgets::ListItem(line);
   }
}

void DrawAbout(bool default_open)
{
   const Game::Info& info = Game::Registry::GetInfo();
   const Game::Panels& panels = Game::Registry::GetPanels();
   if (!Widgets::Section("About", default_open))
      return;
   if (!info.description.empty())
      Widgets::Paragraph(info.description);
   CallPanel(panels.about);
   if (!info.credits.empty())
      DrawCredits(info.credits);
   Widgets::Property("Development State", Game::GetName(info.state));
#if DEVELOPMENT
   Widgets::Property("Build", "Development");
#elif TEST
   Widgets::Property("Build", "Test");
#else
   Widgets::Property("Build", "Publishing");
#endif
   Widgets::EndSection();
}

// Compact single-row link padding so donation/project links stay unobtrusive on every tab
float GetCompactLinkHeight()
{
   return ImGui::GetTextLineHeight() + ImGui::GetStyle().FramePadding.y;
}

int CountLinkRows(std::span<const Game::Link> links, float width)
{
   int rows = 0;
   float used = 0.f;
   const float spacing = ImGui::GetStyle().ItemSpacing.x;
   for (const Game::Link& link : links)
   {
      const float link_width = Widgets::GetLinkWidth(link.label, link.url);
      if (used > 0.f && used + spacing + link_width <= width)
      {
         used += spacing + link_width;
         continue;
      }
      rows++;
      used = link_width;
   }
   return rows;
}

float GetStatusBarHeight()
{
   return ImGui::GetFrameHeight() + Style::Scale(Style::Sizes::UNIT);
}

// The links and the status bar, pinned under the scrolling content across all tabs
float GetFooterHeight(std::span<const Game::Link> links)
{
   const float spacing = ImGui::GetStyle().ItemSpacing.y;
   float height = GetStatusBarHeight() + spacing;
   if (const int rows = CountLinkRows(links, ImGui::GetContentRegionAvail().x); rows > 0)
      height += float(rows) * (GetCompactLinkHeight() + spacing) + spacing;
   return height;
}

void DrawLinks(std::span<const Game::Link> links)
{
   if (links.empty())
      return;
   ImGui::Separator();
   ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(ImGui::GetStyle().FramePadding.x, ImGui::GetStyle().FramePadding.y * 0.5f));
   float line_used = 0.f;
   for (const Game::Link& link : links)
   {
      line_used = Widgets::WrapSameLine(line_used, Widgets::GetLinkWidth(link.label, link.url));
      Widgets::Link(link.label, link.url);
   }
   ImGui::PopStyleVar();
}

#if DEVELOPMENT || TEST
void DrawInfo(const Trace::Status& status)
{
   // What's at each hooked target, read again while this is shown
   static uint64_t last_verify = 0;
   if (const uint64_t now = GetTickCount64(); now - last_verify > 1000)
   {
      last_verify = now;
      Hooks::Verify();
   }
   CallPanel(Game::Registry::GetPanels().info);
   Widgets::BeginFlexLayout("Info");

   Widgets::BeginFlexItem();
   if (Widgets::Section("Status"))
   {
      const auto row = [](std::string_view name, const std::string& value) { Widgets::Property(name, value); };
      row("Process", std::format("{} ({}-bit, pid {})", status.exe_path, status.bits, status.pid));
      row("Luma", status.luma_path);
      row("Frames", std::to_string(status.frame_count));
      row("Devices", std::to_string(status.counts.proxies));
      row("Hooks", std::format("{} installed of {} declared, {} failed", status.counts.hooks_installed, status.counts.hooks_declared, status.counts.hooks_failed));
      row("Hook chains", std::format("{} first, {} under another hooker, {} on top of one, {} unhooked by someone else", status.hooks.intact, status.hooks.chained, status.hooks.detoured_before, status.hooks.restored));
      row("Present", status.hooks.present_overlay.empty() ? status.hooks.present_order : std::format("{} ({})", status.hooks.present_order, status.hooks.present_overlay));
      if (!status.hooks.overlays.empty())
      {
         std::string overlays;
         for (const std::string& overlay : status.hooks.overlays)
            overlays += (overlays.empty() ? "" : ", ") + overlay;
         row("Overlays", overlays);
      }
      row("ReShade load", status.reshade.load);
      row("ReShade bridge", status.reshade.bridge);
      row("ReShade swapchain view", status.reshade.mirror_swapchain_view);
      for (const Trace::SwapchainInfo& swapchain : status.swapchains)
         row("Swapchain", std::format("{} {}x{}, format {}, {} buffers", swapchain.api, swapchain.width, swapchain.height, swapchain.format, swapchain.buffers));
      row("Validation", status.validation.debug_layer ? std::format("{} errors, {} warnings, {} corruptions", status.validation.errors, status.validation.warnings, status.validation.corruptions) : std::string("off"));
      Widgets::EndSection();
   }
   Widgets::EndFlexItem();

   for (const Trace::PropertyGroup& group : status.properties)
   {
      if (group.entries.empty())
         continue;
      const bool has_table_fields = std::ranges::any_of(group.entries, [](const Trace::PropertyEntry& e) { return !e.expected.empty() || !e.status.empty(); });
      Widgets::BeginFlexItem(has_table_fields ? 1.f : 0.f);
      if (Widgets::Section(group.name))
      {
         if (has_table_fields)
         {
            static constexpr std::array columns = {
               Widgets::TableColumn{"Name", 0.f, true},
               Widgets::TableColumn{"Target", 80.f, true},
               Widgets::TableColumn{"Live", 110.f, true},
               Widgets::TableColumn{"Status", 75.f, false},
            };
            std::vector<Widgets::TableRow> rows;
            rows.reserve(group.entries.size());
            for (const Trace::PropertyEntry& e : group.entries)
            {
               Widgets::Tone tone = Widgets::Tone::Info;
               if (e.status == "ok")
                  tone = Widgets::Tone::Success;
               else if (e.status == "drifted" || e.status == "unreadable")
                  tone = Widgets::Tone::Warning;
               rows.push_back({
                  {.text = e.name},
                  {.text = e.expected},
                  {.text = e.value, .tone = tone == Widgets::Tone::Warning ? tone : Widgets::Tone::Info},
                  {.text = e.status, .tone = tone},
               });
            }
            const float table_height = Widgets::GetFlexHeight(ImGui::GetTextLineHeightWithSpacing() * 6.f);
            Widgets::DataTable(std::format("info_props_{}", group.name), columns, rows, table_height);
         }
         else
         {
            std::vector<Widgets::PropertyRow> rows;
            rows.reserve(group.entries.size());
            for (const Trace::PropertyEntry& e : group.entries)
               rows.push_back({.name = e.name, .value = e.value});
            Widgets::PropertyGrid(std::format("info_grid_{}", group.name), rows);
         }
         Widgets::EndSection();
      }
      Widgets::EndFlexItem();
   }

   Widgets::BeginFlexItem();
#if DEVELOPMENT
   if (Trace::Stats::D3D12::HasData() &&
      Widgets::Button("Write D3D12 Stats", Widgets::ButtonKind::Secondary, "Writes Luma/Dump/D3D12Stats.json (also written with each frame capture): what the game does on D3D12, for porting research"))
      Trace::Stats::D3D12::Write();
#endif
   DrawAbout(true);
   Widgets::EndFlexItem();

   Widgets::EndFlexLayout();
}
#endif

// The title bar is drawn by ImGui: a translucent gradient and the top highlight go over it, like the section headers' depth
void DrawTitleBarDepth()
{
   const ImVec2 position = ImGui::GetWindowPos();
   const ImVec2 max(position.x + ImGui::GetWindowWidth(), position.y + ImGui::GetFrameHeight());
   const float rounding = ImGui::GetStyle().WindowRounding;
   ImDrawList* draw_list = ImGui::GetWindowDrawList();
   draw_list->PushClipRect(position, max, false);
   const ImU32 top = ImGui::GetColorU32(Style::Colors::HOVER_OVERLAY);
   const ImU32 bottom = ImGui::GetColorU32(Style::WithAlpha(Style::Colors::HOVER_OVERLAY, 0.f));
   draw_list->AddRectFilledMultiColor(ImVec2(position.x + 1.f, position.y + 1.f), ImVec2(max.x - 1.f, max.y), top, top, bottom, bottom);
   draw_list->AddLine(ImVec2(position.x + rounding, position.y + 1.5f), ImVec2(max.x - rounding, position.y + 1.5f), ImGui::GetColorU32(Style::Colors::HIGHLIGHT));
   draw_list->PopClipRect();
}

std::vector<Widgets::StatusItem> GetStatusItems(const Trace::OverlaySummary& summary)
{
   std::vector<Widgets::StatusItem> items = GetRenderingItems();
   if (summary.primary_swapchain)
   {
      const Trace::SwapchainInfo& swapchain = *summary.primary_swapchain;
      items.push_back({Icons::DISPLAY, std::format("{} {}x{}", swapchain.api, swapchain.width, swapchain.height), Tone::Info, "The game's swapchain"});
   }
   items.push_back({Icons::TOOLS, std::format("{} hooks", summary.hooks_installed), summary.hooks_failed ? Tone::Warning : Tone::Info,
      std::format("{} failed", summary.hooks_failed)});
   if (const System::Jobs::Status job = System::Jobs::GetStatus(); !job.name.empty())
   {
      const std::string others = job.running > 1 || job.queued ? std::format(", {} more running, {} queued", job.running - 1, job.queued) : std::string();
      items.push_back({Icons::RELOAD, std::format("{} {}/{}", job.name, job.done, job.total), Tone::Info, std::format("On Luma's worker threads (up to {}){}", job.threads, others),
         job.total ? float(job.done) / float(job.total) : -1.f});
   }
   if (const Shaders::BuildInfo& build = Shaders::GetLastBuild(); build.failed)
      items.push_back({Icons::ERROR_, std::format("{} shader{} failed", build.failed, build.failed == 1 ? "" : "s"), Tone::Error, build.errors});
   if (summary.broken_recipes)
      items.push_back({Icons::PATCH, std::format("{} recipe{} broken", summary.broken_recipes, summary.broken_recipes == 1 ? "" : "s"), Tone::Error,
         "Didn't parse: their shaders run as the game made them. See the Patches tab."});
   if (summary.failed_patches)
      items.push_back({Icons::PATCH, std::format("{} patch{} failed", summary.failed_patches, summary.failed_patches == 1 ? "" : "es"), Tone::Warning,
         "The shaders run as the game made them: see the Patches tab"});
   if (summary.validation_errors || summary.validation_corruptions)
      items.push_back({Icons::WARNING, std::format("{} validation errors", summary.validation_errors + summary.validation_corruptions), Tone::Error, "See Luma.log"});
   return items;
}

bool IsTabVisible(Tab tab)
{
   switch (tab)
   {
   case Tab::Settings: return !CollectSettingsSections(SettingsTab::Settings).empty() || Game::Registry::GetPanels().settings != nullptr;
   case Tab::Framework: return !CollectSettingsSections(SettingsTab::Framework).empty();
   case Tab::Overlay: return true;
#if DEVELOPMENT
   case Tab::Development: return !CollectSettingsSections(SettingsTab::Development).empty() || Game::Registry::GetPanels().development != nullptr;
   case Tab::Shaders: return Shaders::IsSupported();
   case Tab::Patches: return Shaders::Patching::IsSupported();
   case Tab::Resources: return Resources::Mirrors::IsSupported();
   case Tab::Trace: return Game::Registry::HasSupportedApi({Api::D3D11, Api::D3D12});
   case Tab::Profile: return true;
#endif
#if DEVELOPMENT || TEST
   case Tab::Info: return true;
#else
   case Tab::About: return true;
#endif
   }
   return false;
}

// Wrapping tab bar so narrow windows flow tabs onto a second row instead of squeezing labels to "..."
void DrawTabBar()
{
   struct TabItem
   {
      Tab id;
      std::string_view label;
      const char* icon;
   };

   const std::array all_tabs = {
      TabItem{Tab::Settings, "Settings", Icons::SLIDERS},
#if DEVELOPMENT
      TabItem{Tab::Framework, "Framework", Icons::TOOLS},
#else
      TabItem{Tab::Framework, "Advanced Settings", Icons::TOOLS},
#endif
      TabItem{Tab::Overlay, "Overlay", Icons::OVERLAY},
#if DEVELOPMENT
      TabItem{Tab::Development, "Development", Icons::CONSOLE},
      TabItem{Tab::Shaders, "Shaders", Icons::CODE},
      TabItem{Tab::Patches, "Patches", Icons::PATCH},
      TabItem{Tab::Resources, "Resources", Icons::LAYERS},
      TabItem{Tab::Trace, "Trace", Icons::LIST},
      TabItem{Tab::Profile, "Profile", Icons::PERFORMANCE},
#endif
#if DEVELOPMENT || TEST
      TabItem{Tab::Info, "Info", Icons::INFO},
#else
      TabItem{Tab::About, "About", Icons::INFO},
#endif
   };
   std::vector<TabItem> tabs;
   tabs.reserve(all_tabs.size());
   for (const TabItem& item : all_tabs)
   {
      if (IsTabVisible(item.id))
         tabs.push_back(item);
   }
   if (!tabs.empty() && std::ranges::none_of(tabs, [](const TabItem& item) { return item.id == current_tab; }))
      current_tab = tabs.front().id;
   const ImGuiStyle& style = ImGui::GetStyle();
   const float unit = Style::Scale(Style::Sizes::UNIT);
   const ImVec2 padding(unit * 2.f, style.FramePadding.y);
   ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, padding);
   ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(unit, unit));
   float line_used = 0.f;
   for (const TabItem& item : tabs)
   {
      const bool active = current_tab == item.id;
      const std::string text = std::format("{} {}", item.icon, item.label);
      const float width = ImGui::CalcTextSize(text.c_str()).x + padding.x * 2.f;
      line_used = Widgets::WrapSameLine(line_used, width);
      ImGui::PushStyleColor(ImGuiCol_Button, active ? Style::Colors::CONTROL_ACTIVE : Style::WithAlpha(Style::Colors::PANEL, 0.45f));
      ImGui::PushStyleColor(ImGuiCol_ButtonHovered, active ? Style::Colors::CONTROL_ACTIVE : Style::Colors::CONTROL_HOVERED);
      ImGui::PushStyleColor(ImGuiCol_ButtonActive, Style::Colors::CONTROL_ACTIVE);
      ImGui::PushStyleColor(ImGuiCol_Text, active ? Style::Colors::TEXT : Style::Colors::TEXT_DIM);
      if (ImGui::Button(std::format("{}###Tab_{}", text, item.label).c_str()))
         current_tab = item.id;
      if (active)
      {
         const ImVec2 min = ImGui::GetItemRectMin();
         const ImVec2 max = ImGui::GetItemRectMax();
         const float bar = Style::Scale(Style::Sizes::ACCENT_BAR);
         ImGui::GetWindowDrawList()->AddRectFilled(ImVec2(min.x, max.y - bar), max, ImGui::GetColorU32(Style::Colors::ACCENT));
      }
      ImGui::PopStyleColor(4);
   }
   ImGui::PopStyleVar(2);
   ImGui::Separator();
}

void DrawContent(Api api)
{
   switch (current_tab)
   {
   case Tab::Settings: DrawSettingsTab(SettingsTab::Settings, api); break;
   case Tab::Framework: DrawSettingsTab(SettingsTab::Framework, api); break;
   case Tab::Overlay: DrawSettingsTab(SettingsTab::Overlay, api); break;
#if DEVELOPMENT
   case Tab::Development: DrawSettingsTab(SettingsTab::Development, api); break;
   case Tab::Shaders: Panels::DrawShaders(); break;
   case Tab::Patches: Panels::DrawPatches(); break;
   case Tab::Resources: Panels::DrawResources(); break;
   case Tab::Trace: Panels::DrawTrace(); break;
   case Tab::Profile: Panels::DrawProfile(); break;
#endif
#if DEVELOPMENT || TEST
   case Tab::Info: DrawInfo(Trace::GetStatus()); break;
#else
   case Tab::About:
      if (Game::Registry::GetPanels().info && Widgets::Section("Info", true))
      {
         Game::Registry::GetPanels().info();
         Widgets::EndSection();
      }
      DrawAbout(true);
      break;
#endif
   }
}
} // namespace

std::vector<SettingsSection> CollectSettingsSections(SettingsTab tab)
{
   using Role = SettingsSection::Role;
   std::vector<SettingsSection> sections;
   const auto add = [](std::vector<SettingsSection>& list, std::string_view title, Role role, bool default_open, const Settings::Setting* setting) {
      auto it = std::ranges::find(list, title, &SettingsSection::title);
      if (it == list.end())
         it = list.insert(it, {title, {}, role, default_open});
      it->settings.push_back(setting);
   };
   const auto append = [&](SettingsSection& section) {
      if (!section.settings.empty())
         sections.push_back(std::move(section));
   };

   if (tab == SettingsTab::Overlay)
   {
      SettingsSection overlay = {"Overlay", {}, Role::Settings, true};
      Settings::ForEach([&](const Settings::Setting& setting, const Settings::Value&) {
         if (IsShown(setting) && setting.kind == Settings::Kind::Luma && Settings::GetCategory(setting) == "Overlay")
            overlay.settings.push_back(&setting);
      });
      append(overlay);
      return sections;
   }

   const auto is_framework_dev_category = [](std::string_view category) {
      return category == "Resources" || category == "Display Composition";
   };

   if (tab == SettingsTab::Development)
   {
      std::vector<SettingsSection> dev;
      Settings::ForEach([&](const Settings::Setting& setting, const Settings::Value&) {
         if (!IsShown(setting) || setting.kind != Settings::Kind::Development)
            return;
         const std::string_view category = Settings::GetCategory(setting);
         if (is_framework_dev_category(category))
            return;
         add(dev, category, Role::Development, category == "Dev Sliders", &setting);
      });
      for (SettingsSection& section : dev)
         append(section);
      return sections;
   }

   if (tab == SettingsTab::Framework)
   {
      std::vector<SettingsSection> framework;
      SettingsSection defines = {"Shader Defines", {}, Role::Defines, false};
#if DEVELOPMENT
      SettingsSection recipes = {"Recipes", {}, Role::Settings, false};
#endif
      Settings::ForEach([&](const Settings::Setting& setting, const Settings::Value&) {
#if DEVELOPMENT
         // Recipes remain toggleable in Framework even when not exposed as user/game settings
         if (setting.kind == Settings::Kind::Recipe)
         {
            recipes.settings.push_back(&setting);
            return;
         }
#endif
         if (!IsShown(setting))
            return;
         const std::string_view category = Settings::GetCategory(setting);
         if (setting.kind == Settings::Kind::Define)
            defines.settings.push_back(&setting);
         else if (setting.kind == Settings::Kind::Luma)
         {
            if (setting.key == Settings::Core::AUTO_COMPILE.key)
               defines.settings.insert(defines.settings.begin(), &setting);
            else if (category != "Luma" && category != "Display" && category != "Overlay" && category != "Upscaling" && category != "Frame Generation" && category != "Resolution")
               add(framework, category, Role::Settings, false, &setting);
         }
         else if (setting.kind == Settings::Kind::Development && is_framework_dev_category(category))
         {
            add(framework, category, Role::Settings, false, &setting);
         }
      });
      if (std::ranges::none_of(defines.settings, [](const Settings::Setting* setting) { return setting->kind == Settings::Kind::Define; }))
         defines.settings.clear();
      for (SettingsSection& section : framework)
         append(section);
      append(defines);
#if DEVELOPMENT
      append(recipes);
#endif
      return sections;
   }

   // SettingsTab::Settings: Upscaling + Frame Generation + Display + Resolution + Game categories + user/game-exposed Recipes (expanded).
   // Luma.Enabled and Luma.EnabledKey live in the header bar, so no General category is needed.
   SettingsSection upscaling = {"Upscaling", {}, Role::Settings, true};
   SettingsSection frame_generation = {"Frame Generation", {}, Role::Settings, true};
   SettingsSection display = {"Display", {}, Role::Settings, true};
   SettingsSection resolution = {"Resolution", {}, Role::Settings, true};
   std::vector<SettingsSection> game;
   SettingsSection recipes = {"Recipes", {}, Role::Game, true};
   Settings::ForEach([&](const Settings::Setting& setting, const Settings::Value&) {
      if (!IsShown(setting))
         return;
      const std::string_view category = Settings::GetCategory(setting);
      if (setting.kind == Settings::Kind::Game)
      {
         add(game, category, Role::Game, true, &setting);
      }
      else if (setting.kind == Settings::Kind::Recipe)
      {
         if (setting.visibility != Settings::Visibility::Development)
            recipes.settings.push_back(&setting);
      }
      else if (setting.kind == Settings::Kind::Luma)
      {
         if (category == "Upscaling")
            upscaling.settings.push_back(&setting);
         else if (category == "Frame Generation")
            frame_generation.settings.push_back(&setting);
         else if (category == "Display")
            display.settings.push_back(&setting);
         else if (category == "Resolution")
            resolution.settings.push_back(&setting);
      }
   });
   append(upscaling);
   append(frame_generation);
   append(display);
   append(resolution);
   for (SettingsSection& section : game)
      append(section);
   append(recipes);
   return sections;
}

void RequestResetWindowLayout()
{
   reset_window_layout.store(true, std::memory_order_relaxed);
}

void DrawWindow(Api api)
{
   const Game::Info& info = Game::Registry::GetInfo();
   const std::vector<Game::Link> footer_links = CollectFooterLinks(info);
   const Trace::OverlaySummary summary = Trace::GetOverlaySummary();
   const ImGuiViewport* viewport = ImGui::GetMainViewport();
   const bool reset = reset_window_layout.exchange(false, std::memory_order_relaxed);
   const bool detached = IsDetached();

   if (!detached)
   {
      // Passthrough dockspace across the viewport, docked left 1/3 by default (persisted in Luma.toml)
      const ImGuiID root_space_id = ImGui::GetID("LumaViewportDockspace");
      if (reset || !ImGui::DockBuilderGetNode(root_space_id))
      {
         ImGui::DockBuilderRemoveNode(root_space_id);
         ImGui::DockBuilderAddNode(root_space_id, ImGuiDockNodeFlags_DockSpace);
         ImGui::DockBuilderSetNodeSize(root_space_id, viewport->Size);
         ImGuiID main_space_id = 0;
         ImGuiID right_space_id = 0;
         ImGui::DockBuilderSplitNode(root_space_id, ImGuiDir_Left, 1.f / 3.f, &main_space_id, &right_space_id);
         ImGui::DockBuilderDockWindow("###Luma", main_space_id);
         ImGui::DockBuilderFinish(root_space_id);
      }
      ImGui::SetNextWindowPos(viewport->Pos);
      ImGui::SetNextWindowSize(viewport->Size);
      ImGui::SetNextWindowViewport(viewport->ID);
      ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.f, 0.f));
      ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.f);
      ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.f);
      ImGui::Begin("LumaViewport", nullptr,
         ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoFocusOnAppearing |
            ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoBackground);
      ImGui::PopStyleVar(3);
      ImGui::DockSpace(root_space_id, ImVec2(0.f, 0.f), ImGuiDockNodeFlags_PassthruCentralNode);
      ImGui::End();
   }
   else
   {
      ImGui::SetNextWindowSize(ImVec2(Style::Scale(560.f), Style::Scale(760.f)), reset ? ImGuiCond_Always : ImGuiCond_FirstUseEver);
      if (reset)
         ImGui::SetNextWindowPos(ImVec2(viewport->Pos.x + Style::Scale(48.f), viewport->Pos.y + Style::Scale(48.f)), ImGuiCond_Always);
   }

   ImGui::SetNextWindowSizeConstraints(ImVec2(Style::Scale(420.f), Style::Scale(360.f)), ImVec2(FLT_MAX, FLT_MAX));
   // Detached mode uses the native Windows title bar (no FontAwesome glyph, no duplicate inner title bar)
   const std::string title = detached
      ? std::format("Luma{}###Luma", info.name.empty() ? "" : std::format(": {}", info.name))
      : std::format("{} Luma{}###Luma", Icons::SETTINGS, info.name.empty() ? "" : std::format(": {}", info.name));
   ImGuiWindowFlags window_flags = ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse;
   if (detached)
      window_flags |= ImGuiWindowFlags_NoTitleBar;
   bool window_open = true;
   // Only the content between the header and the footer scrolls
   if (ImGui::Begin(title.c_str(), detached ? &window_open : nullptr, window_flags))
   {
      if (!detached)
         DrawTitleBarDepth();
      DrawHeader(summary);
      DrawTabBar();
      if (ImGui::BeginChild("Content", ImVec2(0.f, -GetFooterHeight(footer_links))))
         DrawContent(api);
      ImGui::EndChild();
      DrawLinks(footer_links);
      const std::vector<Widgets::StatusItem> items = GetStatusItems(summary);
      Widgets::StatusBar(items);
   }
   ImGui::End();
   if (detached && !window_open)
      SetOpen(false);
}
} // namespace UI
} // namespace Luma
