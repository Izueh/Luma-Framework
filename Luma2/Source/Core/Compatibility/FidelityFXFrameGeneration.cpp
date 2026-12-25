#include "Compatibility/FidelityFXInternal.hpp"

#include "../../../../Source/External/FidelityFX/FG/Kits/FidelityFX/framegeneration/include/ffx_framegeneration.h"

#include "Compatibility/CompatibilityInternal.hpp"

namespace Luma {
namespace Compatibility {
namespace FidelityFX {

bool IsFrameGenerationCreate(const ffxApiHeader& header)
{
   return header.type == FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
}

uint32_t ConfigureFrameGeneration(ffxContext* context, const ffxApiHeader* desc, DescriptorCall configure)
{
   if (desc->type != FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION)
      return configure(context, desc);

   const auto& options = *reinterpret_cast<const ffxConfigureDescFrameGeneration*>(desc);
   RecordFgCall();
   auto local = options;
   if (ShouldMirrorResources() && UseMirror(local.HUDLessColor.resource))
   {
      RecordMirroredResource();
      desc = &local.header;
   }
   const auto result = configure(context, desc);
   if (result == FFX_API_RETURN_OK && options.frameGenerationEnabled)
      RecordNativeFgActive("FSR FG (ffx_api)");
   return result;
}

uint32_t DispatchFrameGeneration(ffxContext* context, const ffxApiHeader* desc, DescriptorCall dispatch)
{
   if (desc->type != FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE)
      return dispatch(context, desc);
   RecordFgCall();
   if (!ShouldMirrorResources())
      return dispatch(context, desc);

   // Only this legacy descriptor has the matching type ID. V2 and other dispatches pass through.
#pragma warning(push)
#pragma warning(disable : 4996)
   auto local = *reinterpret_cast<const ffxDispatchDescFrameGenerationPrepare*>(desc);
   uint32_t changed = UseMirror(local.depth.resource);
   changed += UseMirror(local.motionVectors.resource);
   if (changed)
      RecordMirroredResource(changed);
   return dispatch(context, changed ? &local.header : desc);
#pragma warning(pop)
}
} // namespace FidelityFX
} // namespace Compatibility
} // namespace Luma
