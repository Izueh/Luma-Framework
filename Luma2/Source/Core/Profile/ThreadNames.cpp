#include "Profile/ThreadNames.hpp"

#include <Windows.h>

#include <atomic>
#include <cstring>

#include "Utils/Strings.hpp"

namespace Luma {
namespace Profile {
namespace ThreadNames {

#if DEVELOPMENT
namespace {

constexpr DWORD SET_THREAD_NAME_EXCEPTION = 0x406D1388;
constexpr DWORD SET_THREAD_NAME_TYPE = 0x1000;
constexpr size_t MAX_NAME = 128;

// Debugger convention THREADNAME_INFO layout carried in ExceptionInformation
struct NameInfo
{
   DWORD type;
   LPCSTR name;
   DWORD thread_id; // -1 for the calling thread
   DWORD flags;
};

std::atomic<bool> installed = false;

// No C++ objects in SEH frame: the pointer comes from game code
bool CopyName(LPCSTR name, wchar_t (&out)[MAX_NAME])
{
   __try
   {
      return MultiByteToWideChar(CP_ACP, 0, name, int(strnlen(name, MAX_NAME - 1)), out, int(MAX_NAME - 1)) > 0;
   }
   __except (EXCEPTION_EXECUTE_HANDLER)
   {
      return false;
   }
}

LONG CALLBACK OnException(EXCEPTION_POINTERS* exception)
{
   const EXCEPTION_RECORD* record = exception->ExceptionRecord;
   if (record->ExceptionCode != SET_THREAD_NAME_EXCEPTION || record->NumberParameters * sizeof(ULONG_PTR) < sizeof(NameInfo))
      return EXCEPTION_CONTINUE_SEARCH;
   NameInfo info;
   std::memcpy(&info, record->ExceptionInformation, sizeof(info));
   wchar_t name[MAX_NAME] = {};
   if (info.type != SET_THREAD_NAME_TYPE || !info.name || !CopyName(info.name, name))
      return EXCEPTION_CONTINUE_SEARCH;
   if (info.thread_id == DWORD(-1) || info.thread_id == GetCurrentThreadId())
      SetThreadDescription(GetCurrentThread(), name);
   else if (HANDLE thread = OpenThread(THREAD_SET_LIMITED_INFORMATION, FALSE, info.thread_id))
   {
      SetThreadDescription(thread, name);
      CloseHandle(thread);
   }
   return EXCEPTION_CONTINUE_SEARCH;
}
} // namespace

void Install()
{
   if (!installed.exchange(true))
      AddVectoredExceptionHandler(1, &OnException);
}
#else
void Install() {}
#endif

std::string Get(uint32_t thread_id)
{
   HANDLE thread = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, thread_id);
   if (!thread)
      return {};
   std::string name;
   PWSTR description = nullptr;
   if (SUCCEEDED(GetThreadDescription(thread, &description)) && description)
   {
      name = Utils::Strings::ToUtf8(description);
      LocalFree(description);
   }
   CloseHandle(thread);
   return name;
}
} // namespace ThreadNames
} // namespace Profile
} // namespace Luma
