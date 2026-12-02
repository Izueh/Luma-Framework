#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

// Development hitch recorder: samples call stacks of the game's main, presenting, and busiest threads (~1 kHz) into a ring buffer.
// Frames exceeding `factor * median` and `median + min_extra_ms` produce structured reports (self/inclusive/waits/stacks/modules,
// classified cause, and timed Luma events) kept for the overlay's Profile tab, MCP, and Luma/Dump/Hitches/<session>/.
namespace Luma {
namespace Profile {
namespace HitchRecorder {
struct Config
{
   float factor = 2.f;
   float min_extra_ms = 8.f;
   uint32_t rate_hz = 1000;
   uint32_t max_threads = 16;
};

struct FunctionCount
{
   std::string function;
   uint32_t samples = 0;
   float percent = 0.f;
};

struct StackCount
{
   uint32_t samples = 0;
   float percent = 0.f;
   std::vector<std::string> frames; // Innermost first
};

struct ThreadReport
{
   uint32_t thread_id = 0;
   std::string name;
   std::string role; // "main", "present", or empty
   uint32_t samples = 0;
   uint32_t busy_samples = 0;
   uint32_t luma_samples = 0;
   std::vector<FunctionCount> self;
   std::vector<FunctionCount> inclusive;
   std::vector<FunctionCount> waits;
   std::vector<StackCount> stacks;
   std::vector<FunctionCount> modules;
};

struct EventReport
{
   std::string kind;
   std::string caller;
   std::string detail;
   std::vector<std::string> stack;
   uint32_t thread_id = 0;
   float at_ms = 0.f; // Relative to window start (negative = lookback before window)
   float ms = 0.f;
};

struct EventSummary
{
   std::string kind;
   uint32_t count = 0;
   uint32_t in_window = 0;
   float total_ms = 0.f;
   float max_ms = 0.f;
};

struct Report
{
   uint32_t id = 0;
   std::string kind; // "hitch", "mark"
   uint64_t frame = 0;
   double at_seconds = 0.0;
   float frame_ms = 0.f;
   float median_ms = 0.f;
   float window_ms = 0.f;
   uint32_t rate_hz = 0;
   std::vector<ThreadReport> threads;
   std::vector<EventReport> events;
   std::vector<EventSummary> event_summary;
   std::string cause;
   std::string summary;
   std::string file;
};

struct Status
{
   bool available = false;
   bool recording = false;
   Config config;
   uint64_t frames = 0;
   float median_ms = 0.f;
   float last_ms = 0.f;
   float worst_ms = 0.f;
   uint32_t hitches = 0;
   uint32_t marks = 0;
   uint32_t sampled_threads = 0;
   uint32_t samples_per_second = 0;
   float sampler_load = 0.f;
   std::string folder;
   std::vector<FunctionCount> culprits;
   std::vector<FunctionCount> wait_culprits;
   std::vector<FunctionCount> causes;
   std::vector<EventSummary> session_events;
   std::vector<FunctionCount> repeated_requests;
   uint32_t unique_requests = 0;
};

void Start(const Config& config, const std::filesystem::path& folder = {});
void Stop();
bool IsRecording();
void OnPresent();
void Mark(float seconds = 1.f);
int64_t GetTicks();
// `kind` must be a string literal.
void RecordEvent(const char* kind, const void* caller, int64_t start_ticks, int64_t end_ticks, std::string_view detail = {}, bool capture_stack = false);
Status GetStatus();
std::vector<std::shared_ptr<const Report>> GetReports();
std::shared_ptr<const Report> GetReport(uint32_t id);
} // namespace HitchRecorder
} // namespace Profile
} // namespace Luma
