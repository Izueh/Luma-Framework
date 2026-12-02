#include "UI/Panels/ProfilePanel.hpp"

#if DEVELOPMENT
#include <algorithm>
#include <array>
#include <format>
#include <memory>
#include <string>
#include <vector>

#include <imgui.h>

#include "Profile/HitchRecorder.hpp"
#include "UI/Icons.hpp"
#include "UI/Widgets.hpp"

namespace Luma {
namespace UI {
namespace Panels {
namespace {
using Widgets::PropertyRow;
using Widgets::TableColumn;
using Widgets::TableRow;
using Widgets::Tone;

Profile::HitchRecorder::Config config;
uint32_t selected_report_id = 0;

constexpr std::array FUNCTION_COLUMNS = {
   TableColumn{.name = "Function"},
   TableColumn{.name = "Samples", .width = 70.f},
   TableColumn{.name = "%", .width = 50.f},
};

void DrawFunctions(std::string_view id, const std::vector<Profile::HitchRecorder::FunctionCount>& counts, size_t max)
{
   std::vector<TableRow> rows;
   for (size_t i = 0; i < counts.size() && i < max; i++)
      rows.push_back({{counts[i].function}, {std::to_string(counts[i].samples)}, {std::format("{:.1f}", counts[i].percent)}});
   if (rows.empty())
   {
      Widgets::TextDim("None");
      return;
   }
   Widgets::DataTable(id, FUNCTION_COLUMNS, rows, ImGui::GetTextLineHeightWithSpacing() * 10.f);
}

void DrawRecorder(const Profile::HitchRecorder::Status& status)
{
   if (!Widgets::Section("Hitch Recorder", true, Icons::PERFORMANCE))
      return;
   Widgets::Paragraph("Samples the call stacks of the game's main, presenting and busiest threads, and reports every frame much longer "
                      "than the recent ones: what each thread was busy in, what it waited in and who waited. Functions are module+0xRVA, "
                      "IDA's address with the database rebased to 0.");
   if (!status.recording)
   {
      Widgets::RowLabel("Hitch factor", "A hitch is a frame longer than this times the median of the last 120 frames");
      Widgets::Slider("Factor", config.factor, 1.2f, 6.f, "%.1fx");
      Widgets::RowLabel("Hitch extra ms", "And longer than the median by this much");
      Widgets::Slider("MinExtra", config.min_extra_ms, 0.f, 100.f, "%.0f ms");
      int32_t rate = int32_t(config.rate_hz);
      Widgets::RowLabel("Sample rate", "Samples per second of each thread");
      if (Widgets::Slider("Rate", rate, 100, 4000))
         config.rate_hz = uint32_t(rate);
      int32_t threads = int32_t(config.max_threads);
      Widgets::RowLabel("Threads", "Threads sampled: the main and presenting ones, then the busiest");
      if (Widgets::Slider("Threads", threads, 1, 32))
         config.max_threads = uint32_t(threads);
      if (Widgets::Button(std::format("{} Profile", Icons::CAPTURE), Widgets::ButtonKind::Primary, "Start recording hitches"))
         Profile::HitchRecorder::Start(config);
   }
   else
   {
      if (Widgets::Button(std::format("{} Stop", Icons::STOP), Widgets::ButtonKind::Primary, "Stop recording (the reports stay)"))
         Profile::HitchRecorder::Stop();
      ImGui::SameLine();
      if (Widgets::Button("Mark", Widgets::ButtonKind::Secondary, "Report the last second now, for a slowdown that doesn't hitch"))
         Profile::HitchRecorder::Mark(1.f);
   }

   const std::array<PropertyRow, 5> rows = {{
      {"State", status.recording ? "recording" : "stopped", status.recording ? Tone::Success : Tone::Info},
      {"Frames", std::format("median {:.2f} ms, last {:.2f} ms, worst {:.2f} ms", status.median_ms, status.last_ms, status.worst_ms)},
      {"Reports", std::format("{} hitches, {} marks", status.hitches, status.marks)},
      {"Sampler", std::format("{} threads, {} samples/s, {:.0f}% of a core", status.sampled_threads, status.samples_per_second, status.sampler_load * 100.f),
         status.sampler_load > 0.5f ? Tone::Warning : Tone::Info},
      {"Folder", status.folder},
   }};
   Widgets::PropertyGrid("RecorderStatus", rows);
   if (!status.causes.empty())
   {
      Widgets::SubHeader("Hitches by cause");
      DrawFunctions("Causes", status.causes, 12);
   }
   if (!status.session_events.empty())
   {
      Widgets::SubHeader(std::format("Recorded calls this session ({} distinct details)", status.unique_requests));
      constexpr std::array COLUMNS = {
         TableColumn{.name = "Kind", .width = 160.f},
         TableColumn{.name = "Calls", .width = 80.f},
         TableColumn{.name = "Total ms", .width = 90.f},
         TableColumn{.name = "Max ms", .width = 80.f},
      };
      std::vector<TableRow> session_rows;
      for (const Profile::HitchRecorder::EventSummary& summary : status.session_events)
         session_rows.push_back({{summary.kind}, {std::to_string(summary.count)}, {std::format("{:.1f}", summary.total_ms)}, {std::format("{:.2f}", summary.max_ms)}});
      Widgets::DataTable("SessionEvents", COLUMNS, session_rows, ImGui::GetTextLineHeightWithSpacing() * 8.f);
      if (!status.repeated_requests.empty())
      {
         Widgets::SubHeader("Repeated requests");
         DrawFunctions("Repeated", status.repeated_requests, 40);
      }
   }
   if (!status.culprits.empty() || !status.wait_culprits.empty())
   {
      Widgets::SubHeader("Busy over all hitches");
      DrawFunctions("Culprits", status.culprits, 20);
      Widgets::SubHeader("Waits over all hitches (caller <- wait)");
      DrawFunctions("WaitCulprits", status.wait_culprits, 20);
   }
   Widgets::EndSection();
}

void DrawReport(const Profile::HitchRecorder::Report& report)
{
   const std::array<PropertyRow, 6> rows = {{
      {"Cause", report.cause, report.cause == "luma" ? Tone::Error : Tone::Warning},
      {"Evidence", report.summary},
      {"Frame", std::format("{:.2f} ms (median {:.2f} ms), frame {}", report.frame_ms, report.median_ms, report.frame)},
      {"Window", std::format("{:.1f} ms at {:.2f} s, {} Hz", report.window_ms, report.at_seconds, report.rate_hz)},
      {"Recorded calls", std::to_string(report.events.size())},
      {"File", report.file},
   }};
   Widgets::PropertyGrid("ReportInfo", rows);
   for (const Profile::HitchRecorder::ThreadReport& thread : report.threads)
   {
      const std::string role = thread.role.empty() ? std::string() : std::format(" [{}]", thread.role);
      const float busy = thread.samples ? 100.f * float(thread.busy_samples) / float(thread.samples) : 0.f;
      const float luma = thread.samples ? 100.f * float(thread.luma_samples) / float(thread.samples) : 0.f;
      ImGui::PushID(int(thread.thread_id));
      if (ImGui::TreeNodeEx(std::format("{} {}{}: {} samples, {:.0f}% busy, {:.0f}% in Luma###Thread", thread.thread_id, thread.name, role, thread.samples, busy, luma).c_str(),
             thread.role.empty() ? 0 : ImGuiTreeNodeFlags_DefaultOpen))
      {
         Widgets::SubHeader("Busy in (self)");
         DrawFunctions("Self", thread.self, 15);
         Widgets::SubHeader("Waits (caller <- wait)");
         DrawFunctions("Waits", thread.waits, 10);
         Widgets::SubHeader("On the stack (inclusive)");
         DrawFunctions("Inclusive", thread.inclusive, 20);
         Widgets::SubHeader("Through modules");
         DrawFunctions("Modules", thread.modules, 12);
         for (size_t i = 0; i < thread.stacks.size() && i < 3; i++)
         {
            const Profile::HitchRecorder::StackCount& stack = thread.stacks[i];
            std::string text;
            for (const std::string& frame : stack.frames)
               text += frame + "\n";
            Widgets::SubHeader(std::format("Stack {}: {} samples ({:.0f}%)", i + 1, stack.samples, stack.percent));
            Widgets::Code(text);
         }
         ImGui::TreePop();
      }
      ImGui::PopID();
   }
   if (!report.events.empty())
   {
      Widgets::SubHeader("Recorded calls by kind (window and 2 s before)");
      constexpr std::array SUMMARY_COLUMNS = {
         TableColumn{.name = "Kind", .width = 140.f},
         TableColumn{.name = "Calls", .width = 60.f},
         TableColumn{.name = "In window", .width = 80.f},
         TableColumn{.name = "Total ms", .width = 80.f},
         TableColumn{.name = "Max ms", .width = 80.f},
      };
      std::vector<TableRow> summary_rows;
      for (const Profile::HitchRecorder::EventSummary& summary : report.event_summary)
         summary_rows.push_back({{summary.kind}, {std::to_string(summary.count)}, {std::to_string(summary.in_window)}, {std::format("{:.2f}", summary.total_ms)},
            {std::format("{:.2f}", summary.max_ms)}});
      Widgets::DataTable("EventSummary", SUMMARY_COLUMNS, summary_rows, ImGui::GetTextLineHeightWithSpacing() * 6.f);
      Widgets::SubHeader("Recorded calls (hover for calling stack)");
      constexpr std::array COLUMNS = {
         TableColumn{.name = "At ms", .width = 70.f},
         TableColumn{.name = "ms", .width = 60.f},
         TableColumn{.name = "Kind", .width = 120.f},
         TableColumn{.name = "Detail"},
         TableColumn{.name = "Caller", .width = 260.f},
         TableColumn{.name = "Thread", .width = 60.f},
      };
      std::vector<TableRow> event_rows;
      for (const Profile::HitchRecorder::EventReport& event : report.events)
      {
         std::string stack;
         for (const std::string& frame : event.stack)
            stack += frame + '\n';
         event_rows.push_back({{std::format("{:.1f}", event.at_ms)}, {std::format("{:.2f}", event.ms)}, {event.kind}, {event.detail, Tone::Info, stack}, {event.caller, Tone::Info, stack}, {std::to_string(event.thread_id)}});
      }
      Widgets::DataTable("Events", COLUMNS, event_rows, ImGui::GetTextLineHeightWithSpacing() * 12.f);
   }
}

void DrawReports()
{
   if (!Widgets::Section("Reports"))
      return;
   std::vector<std::shared_ptr<const Profile::HitchRecorder::Report>> reports = Profile::HitchRecorder::GetReports();
   std::ranges::reverse(reports);
   if (reports.empty())
   {
      Widgets::TextDim("No hitch yet.");
   }
   else
   {
      size_t selected = size_t(-1);
      std::vector<Widgets::ListEntry> list;
      list.reserve(reports.size());
      for (size_t i = 0; i < reports.size(); i++)
      {
         const auto& report = reports[i];
         if (report->id == selected_report_id)
            selected = i;
         list.push_back({std::format("{} {} {:.1f} ms at {:.1f} s: {}", report->kind, report->id, report->frame_ms, report->at_seconds, report->cause),
            report->kind == "hitch" ? Tone::Warning : Tone::Info});
      }
      const float height = std::max(ImGui::GetTextLineHeightWithSpacing() * 12.f, ImGui::GetContentRegionAvail().y - ImGui::GetStyle().ItemSpacing.y);
      Widgets::ListDetail("Reports", list, selected, [&](size_t index) { DrawReport(*reports[index]); }, height);
      if (selected < reports.size())
         selected_report_id = reports[selected]->id;
   }
   Widgets::EndSection();
}
} // namespace

void DrawProfile()
{
   const Profile::HitchRecorder::Status status = Profile::HitchRecorder::GetStatus();
   DrawRecorder(status);
   DrawReports();
}
} // namespace Panels
} // namespace UI
} // namespace Luma
#endif
