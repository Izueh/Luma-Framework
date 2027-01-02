#include "Resources/ResourceBindings.hpp"

namespace Luma {
namespace Resources {
namespace Bindings {
namespace {

Options options;
} // namespace

void SetOptions(const Options& set)
{
   options = set;
}

const Options& GetOptions()
{
   return options;
}

Hooks::D3D12::Functions GetD3D12Functions()
{
   Hooks::D3D12::Functions functions;
   if (!options.track_cbuffers)
      return functions;
   using enum Hooks::D3D12::Function;
   for (const Hooks::D3D12::Function fn : {CreateResource, CreateDescriptorHeap, CreateView, CopyDescriptors, SetRootSignature, SetRootArguments, ReleaseResource})
      functions.set(size_t(fn));
   return functions;
}
} // namespace Bindings
} // namespace Resources
} // namespace Luma
