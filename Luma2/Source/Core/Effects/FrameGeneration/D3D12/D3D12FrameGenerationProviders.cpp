#include "Effects/FrameGeneration/D3D12/D3D12FrameGenerationProviders.hpp"

#include <algorithm>

namespace Luma {
namespace Effects {
namespace FG {
namespace D3D12 {
namespace Providers {
std::optional<Capabilities> Load(NoProvider&, ID3D12Device*)
{
   return std::nullopt;
}

SwapchainResult CreateSwapchain(NoProvider&, const SwapchainRequest&)
{
   return std::unexpected(E_NOINTERFACE);
}

bool BeginFrame(NoProvider&, const FrameRequest&)
{
   return false;
}

PresentResult EndFrame(NoProvider&, uint64_t)
{
   return {};
}

void Suspend(NoProvider&) {}

void Unload(NoProvider&) {}

const Capabilities& GetCapabilities(const NoProvider& provider)
{
   return provider.capabilities;
}

std::optional<Capabilities> Load(DlssProvider& provider, ID3D12Device* device)
{
   const auto capabilities = DlssG::Load(provider.state, device);
   if (!capabilities || !Reflex::Load(provider.reflex))
      return std::nullopt;
   return capabilities;
}

SwapchainResult CreateSwapchain(DlssProvider& provider, const SwapchainRequest& request)
{
   return DlssG::CreateSwapchain(provider.state, request);
}

bool BeginFrame(DlssProvider& provider, const FrameRequest& frame)
{
   const bool reflex_failed = !Reflex::SetMode(provider.reflex, frame.low_latency);
   bool generate = frame.config.generate && !reflex_failed;
   const FrameInputs tags = generate ? frame.inputs : FrameInputs{};
   const bool tagged = DlssG::TagFrame(provider.state, provider.reflex, tags, frame.frame_id);
   // Coordinator policy takes precedence over a tagging error or a latency failure.
   if (frame.idle_reason)
      provider.state.idle_reason = frame.idle_reason;
   else if (reflex_failed)
      provider.state.idle_reason = "Reflex couldn't be turned on";
   generate = tagged && generate;
   Config config = frame.config;
   config.generate = generate;
   if (!DlssG::Configure(provider.state, config))
   {
      DlssG::Suspend(provider.state);
      provider.state.idle_reason = "slDLSSGSetOptions failed";
      generate = false;
   }
   Reflex::MarkPresentStart(provider.reflex, frame.frame_id);
   return generate;
}

PresentResult EndFrame(DlssProvider& provider, uint64_t frame_id)
{
   Reflex::MarkPresentEnd(provider.reflex, frame_id);
   const auto status = DlssG::GetPresentStatus(provider.state);
   DlssG::LogGenerating(provider.state, status);
   PresentResult result;
   // Streamline also pauses when the window loses focus.
   result.generating = status && status->frames > 1 && status->status == 0;
   if (status)
   {
      result.frames = std::max(1u, status->frames);
      result.sdk_frames = status->frames;
      result.sdk_status = status->status;
   }
   Reflex::Sleep(provider.reflex, frame_id + 1);
   return result;
}

void Suspend(DlssProvider& provider)
{
   DlssG::Suspend(provider.state);
}

void Unload(DlssProvider& provider)
{
   DlssG::Unload(provider.state);
   Reflex::Unload(provider.reflex);
}

const Capabilities& GetCapabilities(const DlssProvider& provider)
{
   return provider.state.capabilities;
}

std::optional<Capabilities> Load(XeSSProvider& provider, ID3D12Device* device)
{
   const auto capabilities = XeSSFG::Load(provider.state, device);
   if (!capabilities || !XeLL::Load(provider.xell, device))
      return std::nullopt;
   return capabilities;
}

SwapchainResult CreateSwapchain(XeSSProvider& provider, const SwapchainRequest& request)
{
   return XeSSFG::CreateSwapchain(provider.state, request, provider.xell.context);
}

bool BeginFrame(XeSSProvider& provider, const FrameRequest& frame)
{
   XeLL::SetMode(provider.xell, frame.low_latency);
   XeSSFG::Configure(provider.state, frame.config);
   if (frame.config.generate)
      XeSSFG::TagFrame(provider.state, frame.inputs, frame.frame_id);
   XeLL::MarkPresentStart(provider.xell, frame.frame_id);
   return frame.config.generate;
}

PresentResult EndFrame(XeSSProvider& provider, uint64_t frame_id)
{
   XeLL::MarkPresentEnd(provider.xell, frame_id);
   PresentResult result;
   result.frames = XeSSFG::GetPresentedFrames(provider.state);
   XeLL::Sleep(provider.xell, frame_id + 1);
   return result;
}

void Suspend(XeSSProvider& provider)
{
   XeSSFG::Configure(provider.state, {});
}

void Unload(XeSSProvider& provider)
{
   XeSSFG::Unload(provider.state);
   XeLL::Unload(provider.xell);
}

const Capabilities& GetCapabilities(const XeSSProvider& provider)
{
   return provider.state.capabilities;
}

std::optional<Capabilities> Load(FsrProvider& provider, ID3D12Device* device)
{
   return FfxFg::Load(provider.state, device);
}

SwapchainResult CreateSwapchain(FsrProvider& provider, const SwapchainRequest& request)
{
   return FfxFg::CreateSwapchain(provider.state, request);
}

bool BeginFrame(FsrProvider& provider, const FrameRequest& frame)
{
   return FfxFg::TagFrame(provider.state, frame.config, frame.inputs, frame.frame_id);
}

PresentResult EndFrame(FsrProvider& provider, uint64_t)
{
   PresentResult result;
   result.frames = FfxFg::GetPresentedFrames(provider.state);
   return result;
}

void Suspend(FsrProvider& provider)
{
   FfxFg::Suspend(provider.state);
}

void Unload(FsrProvider& provider)
{
   FfxFg::Unload(provider.state);
}

const Capabilities& GetCapabilities(const FsrProvider& provider)
{
   return provider.state.capabilities;
}
} // namespace Providers
} // namespace D3D12
} // namespace FG
} // namespace Effects
} // namespace Luma
