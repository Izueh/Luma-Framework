#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <utility>
#include <vector>

// Symbol-free x64 call-stack walker for the hitch recorder: suspends a thread, walks its stack via loaded module unwind tables
// (no locks or allocations while suspended), and resumes it. Functions are formatted as "module+0xRVA" (IDA address at base 0)
// or "module!Export" for exported symbols.
namespace Luma {
namespace Profile {
namespace StackWalk {
constexpr size_t MAX_FRAMES = 96;

struct Module
{
   uint64_t base = 0;
   uint64_t size = 0;
   std::string name;
   // Module's exception directory (RUNTIME_FUNCTION entries, sorted by BeginAddress)
   const void* functions = nullptr;
   uint32_t function_count = 0;
   // OS system DLL: frames in it represent how a wait or syscall occurred, not the game caller
   bool system = false;
   // Exported functions by start (rva, name), read lazily on first use
   bool exports_read = false;
   std::vector<std::pair<uint32_t, std::string>> exports;
};

struct ModuleTable
{
   std::vector<Module> modules;
   uint64_t generation = 0;
};

// Refreshes the loaded module table (never while a thread is suspended). Returns true if the table changed.
bool Refresh(ModuleTable& table);

// Returns the thread's TEB for stack bounds, or nullptr. Requires THREAD_QUERY_INFORMATION.
const void* GetThreadBlock(void* thread);

// Suspends `thread`, walks its stack into `frames` (RIP first, then return addresses), and resumes it.
// Performs no locks or heap allocations while suspended. Returns frame count (0 on failure).
uint32_t Capture(void* thread, const void* thread_block, std::span<uint64_t> frames, const ModuleTable& table);

struct Function
{
   int32_t module = -1;
   uint32_t start = 0; // RVA
   uint64_t address = 0; // Outside any module
   bool known = false; // Start came from unwind table (not a leaf address)

   uint64_t GetKey() const { return module >= 0 ? (uint64_t(uint32_t(module)) << 32) | start : address | (1ull << 63); }
};

Function Resolve(const ModuleTable& table, uint64_t address, bool return_address);
std::string Describe(ModuleTable& table, const Function& function);
std::string DescribeAddress(ModuleTable& table, uint64_t address, bool return_address);
bool IsWait(ModuleTable& table, const Function& function);
} // namespace StackWalk
} // namespace Profile
} // namespace Luma
