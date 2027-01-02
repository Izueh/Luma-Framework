#pragma once

namespace Luma {

template <typename... Fs>
struct Overloaded : Fs...
{
   using Fs::operator()...;
};
} // namespace Luma
