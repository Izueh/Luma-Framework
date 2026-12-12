#pragma once

#include <mutex>

#include <Windows.h>

namespace Luma {
namespace System {
namespace Semaphores {
// The relayed semaphore stays valid while its source is replaced.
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
