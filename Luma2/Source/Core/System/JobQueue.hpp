#pragma once

#include <cstdint>
#include <functional>
#include <string>

namespace Luma {
namespace System {
namespace Jobs {

struct Outcome
{
   bool failed = false;
   // Posted as a notification (a toast). Empty for a job that has nothing to report (a dump).
   std::string message;
};

// Low runs only when no Normal job waits
enum class Priority : uint8_t
{
   Normal,
   Low,
};

enum class Concurrency : uint8_t
{
   Background, // Respects WorkerThreads (SetThreadCount) and runs pool workers at below-normal priority
   Burst, // Temporarily raises the pool cap to max(WorkerThreads, hardware_concurrency) at normal priority (for synchronous startup)
};

struct Status
{
   std::string name; // Of the oldest running job, empty when idle
   uint32_t done = 0;
   uint32_t total = 0;
   uint32_t running = 0;
   uint32_t queued = 0;
   uint32_t threads = 0;
};

struct Report
{
   uint64_t id = 0; // Counts the reports
   Outcome outcome;
};

// `work` runs on a worker, `done` on the presenting thread at the first present after the work finished. Any thread. A job that
// calls the graphics API opens a Hooks::Scope::Guard in `work`.
void Queue(std::string name, std::function<void()> work, std::function<Outcome()> done, Priority priority = Priority::Normal);
// Runs `body(0..count-1)` across the pool and the calling thread, returning once all items finish.
// Safe to call from inside a Queue() job even when WorkerThreads == 1 (the calling thread participates).
void ParallelFor(size_t count, const std::function<void(size_t)>& body, Concurrency concurrency = Concurrency::Background);
// Inside a job's work, for that job; a call outside a job does nothing.
void SetProgress(uint32_t done, uint32_t total);
// Presenting thread: the `done` of the jobs whose work finished
void RunFinished();
// Presenting thread: at most this many jobs run at once (at least 1)
void SetThreadCount(uint32_t count);

// Any thread
Status GetStatus();

// Any thread: the last outcome with a message
Report GetLastReport();
} // namespace Jobs
} // namespace System
} // namespace Luma
