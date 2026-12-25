#include "Mcp/McpTools.hpp"

#if DEVELOPMENT
#include <algorithm>
#include <charconv>
#include <format>
#include <optional>
#include <string>
#include <vector>

#include "Profile/HitchRecorder.hpp"
#include "Utils/Json.hpp"

namespace Luma {
namespace Mcp {
namespace Tools {

struct ProfileReply
{
   bool ok = true;
   Profile::HitchRecorder::Status hitches;
   std::vector<std::string> ignored_args;
};

struct HitchThreadSummary
{
   uint32_t thread_id = 0;
   std::string name;
   std::string role;
   uint32_t samples = 0;
   float busy_percent = 0.f;
   std::string top_self;
   std::string top_wait;
};

struct HitchReportSummary
{
   uint32_t id = 0;
   std::string kind;
   double at_seconds = 0.0;
   float frame_ms = 0.f;
   float median_ms = 0.f;
   float window_ms = 0.f;
   std::string cause;
   std::string summary;
   std::vector<Profile::HitchRecorder::EventSummary> event_summary;
   uint32_t events = 0;
   float events_ms = 0.f;
   std::vector<HitchThreadSummary> threads;
   std::string file;
};

struct HitchListReply
{
   bool ok = true;
   bool recording = false;
   uint32_t total = 0;
   std::vector<HitchReportSummary> reports;
   std::vector<Profile::HitchRecorder::FunctionCount> culprits;
   std::vector<Profile::HitchRecorder::FunctionCount> wait_culprits;
   std::vector<Profile::HitchRecorder::FunctionCount> causes;
   std::vector<std::string> ignored_args;
};

struct HitchGetReply
{
   bool ok = true;
   Profile::HitchRecorder::Report report;
   std::vector<std::string> ignored_args;
};

namespace {

std::optional<float> GetFloat(const Request& request, std::string_view key)
{
   const auto it = request.args.find(key);
   if (it == request.args.end() || it->second.empty())
      return std::nullopt;
   float value = 0.f;
   const char* const end = it->second.data() + it->second.size();
   const auto [ptr, ec] = std::from_chars(it->second.data(), end, value);
   return ec == std::errc{} && ptr == end ? std::optional(value) : std::nullopt;
}

bool Has(const Request& request, std::string_view key)
{
   return request.args.contains(key);
}

std::string Describe(const Profile::HitchRecorder::FunctionCount& count)
{
   return std::format("{} ({:.0f}%)", count.function, count.percent);
}
} // namespace

std::string Profile(const Request& request)
{
   if (Has(request, "record"))
   {
      if (GetBool(request, "record"))
      {
         Profile::HitchRecorder::Config config = Profile::HitchRecorder::GetStatus().config;
         config.factor = GetFloat(request, "factor").value_or(config.factor);
         config.min_extra_ms = GetFloat(request, "min_extra_ms").value_or(config.min_extra_ms);
         config.rate_hz = GetNumber(request, "rate", config.rate_hz, 50, 4000);
         config.max_threads = GetNumber(request, "threads", config.max_threads, 1, 32);
         Profile::HitchRecorder::Start(config);
      }
      else
         Profile::HitchRecorder::Stop();
   }
   if (Has(request, "mark") && GetBool(request, "mark"))
      Profile::HitchRecorder::Mark(GetFloat(request, "seconds").value_or(1.f));
   ProfileReply reply = {.hitches = Profile::HitchRecorder::GetStatus()};
   reply.ignored_args = GetIgnoredArgs(request, {"record", "factor", "min_extra_ms", "rate", "threads", "mark", "seconds"});
   return Utils::Json::Write(reply);
}

std::string HitchList(const Request& request)
{
   const std::vector<std::shared_ptr<const Profile::HitchRecorder::Report>> reports = Profile::HitchRecorder::GetReports();
   const Profile::HitchRecorder::Status status = Profile::HitchRecorder::GetStatus();
   HitchListReply reply = {.recording = status.recording, .total = uint32_t(reports.size()), .culprits = status.culprits, .wait_culprits = status.wait_culprits, .causes = status.causes};
   const uint32_t limit = GetNumber(request, "limit", 20, 1, 100);
   const uint32_t offset = GetNumber(request, "offset", 0, 0, 100);
   const std::string kind = request.args.contains("kind") ? request.args.find("kind")->second : std::string();
   uint32_t skipped = 0;
   for (auto it = reports.rbegin(); it != reports.rend() && reply.reports.size() < limit; ++it)
   {
      const Profile::HitchRecorder::Report& report = **it;
      if (!kind.empty() && report.kind != kind)
         continue;
      if (skipped++ < offset)
         continue;
      HitchReportSummary summary = {.id = report.id,
         .kind = report.kind,
         .at_seconds = report.at_seconds,
         .frame_ms = report.frame_ms,
         .median_ms = report.median_ms,
         .window_ms = report.window_ms,
         .cause = report.cause,
         .summary = report.summary,
         .event_summary = report.event_summary,
         .events = uint32_t(report.events.size()),
         .file = report.file};
      for (const Profile::HitchRecorder::EventReport& event : report.events)
         summary.events_ms += event.ms;
      for (const Profile::HitchRecorder::ThreadReport& thread : report.threads)
      {
         if (summary.threads.size() >= 6)
            break;
         summary.threads.push_back({.thread_id = thread.thread_id,
            .name = thread.name,
            .role = thread.role,
            .samples = thread.samples,
            .busy_percent = thread.samples ? 100.f * float(thread.busy_samples) / float(thread.samples) : 0.f,
            .top_self = thread.self.empty() ? std::string() : Describe(thread.self.front()),
            .top_wait = thread.waits.empty() ? std::string() : Describe(thread.waits.front())});
      }
      reply.reports.push_back(std::move(summary));
   }
   reply.ignored_args = GetIgnoredArgs(request, {"limit", "offset", "kind"});
   return Utils::Json::Write(reply);
}

std::string HitchGet(const Request& request)
{
   std::shared_ptr<const Profile::HitchRecorder::Report> report;
   if (Has(request, "id"))
      report = Profile::HitchRecorder::GetReport(GetNumber(request, "id", 0, 0, UINT32_MAX));
   else if (const auto reports = Profile::HitchRecorder::GetReports(); !reports.empty())
      report = reports.back();
   if (!report)
      return Error("no such report (luma_hitch_list lists them; reports are kept for the last 100 hitches and marks)");
   HitchGetReply reply = {.report = *report};
   const uint32_t top = GetNumber(request, "top", 12, 1, 100);
   const uint32_t stacks = GetNumber(request, "stacks", 3, 0, 12);
   const uint32_t frames = GetNumber(request, "frames", 40, 1, 96);
   const uint32_t max_threads = GetNumber(request, "max_threads", 4, 1, 32);
   const std::string thread_filter = Has(request, "thread") ? request.args.find("thread")->second : std::string();
   std::erase_if(reply.report.threads, [&](const Profile::HitchRecorder::ThreadReport& thread) {
      return !thread_filter.empty() && std::to_string(thread.thread_id) != thread_filter && thread.role != thread_filter &&
         thread.name.find(thread_filter) == std::string::npos;
   });
   if (reply.report.threads.size() > max_threads)
      reply.report.threads.resize(max_threads);
   for (Profile::HitchRecorder::ThreadReport& thread : reply.report.threads)
   {
      thread.self.resize(std::min<size_t>(thread.self.size(), top));
      thread.inclusive.resize(std::min<size_t>(thread.inclusive.size(), top));
      thread.waits.resize(std::min<size_t>(thread.waits.size(), top));
      thread.modules.resize(std::min<size_t>(thread.modules.size(), top));
      thread.stacks.resize(std::min<size_t>(thread.stacks.size(), stacks));
      for (Profile::HitchRecorder::StackCount& stack : thread.stacks)
         stack.frames.resize(std::min<size_t>(stack.frames.size(), frames));
   }
   const uint32_t max_events = GetNumber(request, "events", 40, 0, 300);
   const std::string event_kind = Has(request, "event_kind") ? request.args.find("event_kind")->second : std::string();
   std::erase_if(reply.report.events, [&](const Profile::HitchRecorder::EventReport& event) { return !event_kind.empty() && event.kind != event_kind; });
   if (reply.report.events.size() > max_events)
      reply.report.events.erase(reply.report.events.begin(), reply.report.events.end() - ptrdiff_t(max_events));
   for (Profile::HitchRecorder::EventReport& event : reply.report.events)
      event.stack.resize(std::min<size_t>(event.stack.size(), frames));
   reply.ignored_args = GetIgnoredArgs(request, {"id", "top", "stacks", "frames", "max_threads", "thread", "events", "event_kind"});
   return Utils::Json::Write(reply);
}
} // namespace Tools
} // namespace Mcp
} // namespace Luma
#endif
