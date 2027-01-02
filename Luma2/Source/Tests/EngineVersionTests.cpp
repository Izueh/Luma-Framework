#include "Engine/UE/EngineVersion.hpp"
#include "Log/Log.hpp"
#include <cstdio>

namespace Luma::Log {

void Write(Level, std::string_view) {}
} // namespace Luma::Log

int TestViewBuffer();
int TestGameRegistry();
int TestGpuTime();

int main()
{
   using namespace Luma::Engine::UE;
   constexpr Version legacy{3};
   static_assert(legacy.IsValid() && legacy.IsUE3() && legacy.Value() == 300);
   static_assert(!Version{}.IsValid());
   const auto four = ParseVersionString(L"++depot+UE4-Releases+4.27.2-CL");
   const auto five = ParseVersionString(L"++UE5+Release-5.99");
   if (!four.IsUE4() || four.Value() != 427 || four.ToString() != "4.27.2" || four.source != Source::BuildBranch || !five.IsUE5() || five.Value() != 599 || ParseVersionString(L"++UE4+Release-4.0").Value() != 400) return 1;
   for (auto text : {L"", L"++UE5+Release-4.1", L"++UE4+Release-4.28", L"++UE5+Release-5.100", L"++UE5+Release-5.2.", L"++UE5+Release-5.2+ ++UE4+Release-4.8", L"++UE5+Release-5.1.65536"})
      if (ParseVersionString(text).IsValid()) return 2;
   const auto resource = GetStaticVersion();
   if (resource.source != Source::ProductVersionResource || resource.Value() != 504 || resource.patch != 3 || resource != GetVersion())
      return 3;
   std::puts("EngineVersion PE product fallback, helpers, 3 valid branches and 7 rejected inputs passed");
   if (const int result = TestViewBuffer())
      return result;
   if (const int result = TestGameRegistry())
      return result;
   return TestGpuTime();
}
