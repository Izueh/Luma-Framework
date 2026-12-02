#include "System/SemaphoreRelay.hpp"

#include <mutex>
#include <utility>

namespace Luma {
namespace System {
namespace Semaphores {
namespace {
// DXGI's highest frame latency (DXGI_MAX_SWAP_CHAIN_BUFFERS): a source's semaphore never holds more
constexpr LONG MAX_COUNT = 16;

void CALLBACK OnSignaled(PTP_CALLBACK_INSTANCE, void* context, PTP_WAIT wait, TP_WAIT_RESULT result)
{
   if (result != WAIT_OBJECT_0)
      return;
   Relay& relay = *static_cast<Relay*>(context);
   // The wait took one of the source's counts
   ReleaseSemaphore(relay.relayed, 1, nullptr);
   std::scoped_lock lock(relay.mutex);
   if (relay.source)
      SetThreadpoolWait(wait, relay.source, nullptr);
}
} // namespace

Relay::Relay()
{
   relayed = CreateSemaphoreW(nullptr, 0, MAX_COUNT, nullptr);
   if (relayed)
      wait = CreateThreadpoolWait(&OnSignaled, this, nullptr);
}

Relay::~Relay()
{
   if (wait)
   {
      Rebind(*this, nullptr);
      CloseThreadpoolWait(wait);
   }
   if (relayed)
      CloseHandle(relayed);
}

bool IsValid(const Relay& relay)
{
   return relay.relayed && relay.wait;
}

HANDLE Duplicate(const Relay& relay)
{
   if (!IsValid(relay))
      return nullptr;
   HANDLE handle = nullptr;
   const HANDLE process = GetCurrentProcess();
   if (!DuplicateHandle(process, relay.relayed, process, &handle, 0, FALSE, DUPLICATE_SAME_ACCESS))
      return nullptr;
   return handle;
}

void Rebind(Relay& relay, HANDLE source)
{
   if (!IsValid(relay))
   {
      if (source)
         CloseHandle(source);
      return;
   }
   HANDLE old = nullptr;
   {
      std::scoped_lock lock(relay.mutex);
      old = std::exchange(relay.source, nullptr);
      SetThreadpoolWait(relay.wait, nullptr, nullptr);
   }
   // A callback that already ran sees no source and doesn't wait again
   WaitForThreadpoolWaitCallbacks(relay.wait, TRUE);
   if (old)
      CloseHandle(old);
   while (WaitForSingleObject(relay.relayed, 0) == WAIT_OBJECT_0)
   {
   }
   if (!source)
      return;
   std::scoped_lock lock(relay.mutex);
   relay.source = source;
   SetThreadpoolWait(relay.wait, source, nullptr);
}

bool HasSource(const Relay& relay)
{
   std::scoped_lock lock(relay.mutex);
   return relay.source != nullptr;
}

void Release(Relay& relay)
{
   if (relay.relayed)
      ReleaseSemaphore(relay.relayed, 1, nullptr);
}
} // namespace Semaphores
} // namespace System
} // namespace Luma
