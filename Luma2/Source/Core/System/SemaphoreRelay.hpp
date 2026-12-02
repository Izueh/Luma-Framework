#pragma once

#include <mutex>

#include <Windows.h>

// A semaphore Luma owns, released each time a source semaphore is (a swapchain's frame-latency handle): its waiter keeps its
// handle while the source is replaced. A thread pool wait takes the source's counts and hands them over.
namespace Luma {
namespace System {
namespace Semaphores {
// Creates the semaphore and its wait, and closes them (and the source) when destroyed
struct Relay
{
   Relay();
   ~Relay();
   Relay(const Relay&) = delete;
   Relay& operator=(const Relay&) = delete;

   HANDLE relayed = nullptr;
   PTP_WAIT wait = nullptr;
   // Lock order: never held with another lock, only across SetThreadpoolWait
   mutable std::mutex mutex;
   HANDLE source = nullptr; // Owned
};

// Whether the semaphore and its wait were created
bool IsValid(const Relay& relay);
// A new handle to the relayed semaphore, closed by the caller. Null if the relay isn't valid.
HANDLE Duplicate(const Relay& relay);
// Relays `source` from now on (owned: closed at the next Rebind), null stops relaying. The counts the old source relayed and
// nobody took are dropped: the new source starts with its own. Never from the relay's callback.
void Rebind(Relay& relay, HANDLE source);
bool HasSource(const Relay& relay);
// One count without a source (a replacement that has none), up to DXGI's highest frame latency
void Release(Relay& relay);
} // namespace Semaphores
} // namespace System
} // namespace Luma
