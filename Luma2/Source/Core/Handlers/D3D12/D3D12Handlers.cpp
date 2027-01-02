#include "Handlers/D3D12/D3D12Handlers.hpp"

#include <array>
#include <atomic>
#include <optional>
#include <span>
#include <type_traits>

#include "DeviceData/DeviceData.hpp"
#include "Draw/D3D12/D3D12Draw.hpp"
#include "Draw/DrawModule.hpp"
#include "Effects/Bloom/D3D12/D3D12Bloom.hpp"
#include "Effects/XeGTAO/D3D12/D3D12XeGTAO.hpp"
#include "Effects/FrameGeneration/D3D12/D3D12FrameGenerationModule.hpp"
#include "Effects/FrameGeneration/FrameGenerationModule.hpp"
#include "Effects/SuperResolution/D3D12/D3D12SuperResolution.hpp"
#include "Effects/SuperResolution/SuperResolutionModule.hpp"
#include "Game/GameRegistry.hpp"
#include "Handlers/Handlers.hpp"
#include "Hooks/D3D12/D3D12Lifetime.hpp"
#include "Profile/D3D12GpuTime.hpp"
#include "Resources/D3D12/D3D12HeapTail.hpp"
#include "Resources/ResourceBindings.hpp"
#include "Resources/D3D12/D3D12Mirrors.hpp"
#include "Resources/D3D12/D3D12ResourcePool.hpp"
#include "Resources/ResourceMirrors.hpp"
#include "Resources/ResourcePool.hpp"
#include "Resources/SamplerMirrors.hpp"
#include "Resources/ResourceUpgrades.hpp"
#include "Resources/D3D12/D3D12ResourceAllocator.hpp"
#include "Resources/D3D12/D3D12ResourceDatabase.hpp"
#include "Shaders/D3D12/D3D12Database.hpp"
#include "Shaders/D3D12/D3D12PipelineLibrary.hpp"
#include "Shaders/D3D12/D3D12RootSignatures.hpp"
#include "Shaders/D3D12/D3D12Variants.hpp"
#include "Shaders/ShadersModule.hpp"
#include "Game/D3D12/D3D12DrawEvents.hpp"
#include "Resources/D3D12/D3D12Descriptors.hpp"
#if DEVELOPMENT
#include "Trace/DebugDraw.hpp"
#include "Trace/FrameCapture.hpp"
#include "Trace/D3D12/D3D12Capture.hpp"
#include "Trace/D3D12/D3D12Readback.hpp"
#include "Trace/D3D12/D3D12Stats.hpp"
#include "Trace/ResourceReadback.hpp"
#include "Trace/CbufferTracker.hpp"
#endif
#include "UI/Overlay.hpp"
#include "Utils/Debug.hpp"
#include "Utils/Strings.hpp"
#include "Log/Log.hpp"
#include "Validation/D3D12/D3D12Validation.hpp"

namespace Luma {
namespace Handlers {
namespace {

using Shaders::Database::D3D12::PipelineKind;

Shaders::Database::D3D12::PipelineDesc Describe(PipelineKind kind, const void* desc)
{
   switch (kind)
   {
   case PipelineKind::Graphics: return Shaders::Database::D3D12::DescribePipeline(*static_cast<const D3D12_GRAPHICS_PIPELINE_STATE_DESC*>(desc));
   case PipelineKind::Compute: return Shaders::Database::D3D12::DescribePipeline(*static_cast<const D3D12_COMPUTE_PIPELINE_STATE_DESC*>(desc));
   default: return Shaders::Database::D3D12::DescribePipeline(*static_cast<const D3D12_PIPELINE_STATE_STREAM_DESC*>(desc));
   }
}

// Before a draw, dispatch or indirect execution: the variant bound requests its resources. One it can't have (Luma's textures
// with a heap without a tail) runs the game's pipeline for the call, as D3D11's UseOriginal.
void BindVariantRequests(ID3D12GraphicsCommandList* command_list)
{
   if (const Shaders::Variants::D3D12::Built* bound = Shaders::Variants::D3D12::GetBound(command_list))
   {
      if ((bound->textures && bound->table == Resources::Database::D3D12::NO_TABLE) ||
         !Resources::Database::D3D12::BindRequested(command_list, bound->compute, bound->entries, {}, bound->table))
         Shaders::Variants::UseOriginal(command_list);
   }
}

template <typename Call>
bool RunCall(ID3D12GraphicsCommandList* command_list, const Call& call)
{
   constexpr bool DISPATCH = std::is_same_v<Call, Game::D3D12::DispatchCall>;
#if DEVELOPMENT
   Trace::Stats::D3D12::RecordDraw(command_list, DISPATCH);
#endif
#if DEVELOPMENT
   Game::D3D12::Call original = {.command_list = command_list};
   if constexpr (DISPATCH)
      original.dispatch = &call;
   else
      original.draw = &call;
#endif
#if DEVELOPMENT
   const auto run_draw = [&](Shaders::StageSet stages, Game::DrawResult& result, bool& skipped, Trace::Capture::D3D12::Recording* recording,
                            const std::optional<Trace::Track::Target>& tracked_luma) {
#else
   const auto run_draw = [&](Shaders::StageSet stages, Game::DrawResult& result, bool& skipped) {
#endif
      if (Resources::Mirrors::IsNeeded())
         Resources::Mirrors::PrepareDrawOrDispatch(command_list, DISPATCH);
      result = Game::Registry::HasDrawCallbacks<Api::D3D12>() ? Game::DrawEvents::D3D12::Run(command_list, call) : Game::DrawResult::None;
#if DEVELOPMENT
      skipped = result == Game::DrawResult::None && Trace::Capture::D3D12::IsSkipped(command_list, stages);
#else
      (void)stages;
#endif
      if (result == Game::DrawResult::None && !skipped)
      {
         BindVariantRequests(command_list);
         if constexpr (!DISPATCH)
            Shaders::Variants::D3D12::BindFormatVariant(command_list);
#if DEVELOPMENT
         if (recording || tracked_luma)
            Trace::Capture::D3D12::ReadLumaCbuffers(command_list, recording, tracked_luma);
#endif
      }
      bool handled = result != Game::DrawResult::None || skipped;
#if DEVELOPMENT
      if (Trace::DebugDraw::IsActive())
         handled = Trace::DebugDraw::CaptureCallD3D12(original, stages, handled);
#endif
      return handled;
   };
#if DEVELOPMENT
   return HandleDrawOrDispatch<DISPATCH>(
      [&] {
         if constexpr (DISPATCH)
            return Trace::Capture::D3D12::BeginDispatch(command_list, call);
         else
            return Trace::Capture::D3D12::BeginDraw(command_list, call);
      },
      [&](Shaders::StageSet stages) { return Trace::Capture::D3D12::TrackCall(command_list, stages); },
      [&](Shaders::StageSet stages, bool handled) { return Trace::Readback::D3D12::ReadAfterCall(original, stages, handled); },
      [](Trace::Capture::D3D12::Recording recording, Trace::Capture::Outcome outcome) { Trace::Capture::D3D12::End(std::move(recording), outcome); },
      run_draw);
#else
   Game::DrawResult result = Game::DrawResult::None;
   bool skipped = false;
   return run_draw(DISPATCH ? Shaders::COMPUTE_STAGES : Shaders::GRAPHICS_STAGES, result, skipped);
#endif
}
} // namespace

void PreCreateDevice()
{
   Validation::D3D12::EnableDebugLayer();
}

void PostCreateDevice(ID3D12Device* device)
{
   const Draw::Options options = Draw::GetRecorded();
   if (options.pipeline_state_readback)
      LUMA_UNIMPLEMENTED("Pipeline state readback (D3D12)");
   if (options.preserve_class_instances)
      LUMA_UNIMPLEMENTED("Shader class instances (D3D12)");
   HandlePostCreateDevice<Api::D3D12>(
      device, {},
      [&] { Validation::D3D12::WatchDeviceMessages(device); },
      [&] {
         Resources::Allocator::D3D12::CreateDeviceObjects(device);
         if (Shaders::IsNeeded() || Effects::SR::IsNeeded())
            Resources::Database::CreateDeviceObjects(device);
         if (Effects::SR::IsNeeded())
            Effects::SR::CreateDeviceObjects(device);
         if (Effects::FG::IsNeeded())
            Effects::FG::CreateDeviceObjects(device);
#if DEVELOPMENT
         Trace::Stats::D3D12::RecordDevice(device);
#endif
      });
}

void OnDeviceDestroyed(ID3D12Device* device)
{
   HandleOnDeviceDestroyed<Api::D3D12>(
      device,
      [&] {
#if DEVELOPMENT
         Trace::DebugDraw::ReleaseD3D12(device);
#endif
         Draw::D3D12::ReleaseDeviceObjects(device);
         Profile::GpuTime::D3D12::ReleaseDeviceObjects(device);
         Effects::Bloom::D3D12::ReleaseDeviceObjects(device);
         Effects::XeGTAO::D3D12::ReleaseDeviceObjects(device);
         Effects::SR::ReleaseDeviceObjects(device);
         Effects::FG::ReleaseDeviceObjects(device);
         Resources::Database::ReleaseDeviceObjects(device);
         Resources::Mirrors::ReleaseDeviceObjects(device);
         Resources::Pool::D3D12::ReleaseDeviceObjects(device);
         Resources::Allocator::D3D12::ReleaseDeviceObjects(device);
         Shaders::RootSignatures::D3D12::ReleaseDeviceObjects(device);
         Shaders::PipelineLibrary::D3D12::ReleaseDeviceObjects(device);
      },
      [&] { Validation::D3D12::StopWatchingDevice(device); });
}

void PreExecuteCommandLists(UINT count, ID3D12CommandList* const* command_lists, const void* caller)
{
   Validation::D3D12::NameSubmitted(count, command_lists, caller);
}

void PostExecuteCommandLists(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* command_lists)
{
   if (Resources::Mirrors::IsNeeded())
      Resources::Mirrors::D3D12::CommitExecutedBarriers(count, command_lists);
   if (Resources::Pool::IsNeeded())
      Resources::Pool::D3D12::OnExecuteCommandLists(queue, count, command_lists);
   Hooks::Lifetime::D3D12::MoveReferencesToQueue(queue, count, command_lists);
#if DEVELOPMENT
   Trace::Capture::D3D12::RecordExecute(queue, count, command_lists);
   Trace::Readback::D3D12::CommitExecuted(queue, count, command_lists);
   Trace::Stats::D3D12::RecordExecute(count);
   if (Trace::DebugDraw::IsActive())
      Trace::DebugDraw::ExecuteCommandListsD3D12(queue, count, command_lists);
#endif
}

namespace {

template <typename T>
Microsoft::WRL::ComPtr<T> GetCreatedObject(HRESULT result, void** object)
{
   Microsoft::WRL::ComPtr<T> created;
   if (SUCCEEDED(result) && object && *object)
      static_cast<IUnknown*>(*object)->QueryInterface(IID_PPV_ARGS(&created));
   return created;
}

template <typename Desc>
HRESULT CreatePipeline(ID3D12Device* device, PipelineKind kind, const Desc* desc, bool from_library, void** pipeline,
   const std::function<HRESULT(const Desc*)>& call_original)
{
   std::optional<Shaders::RootSignatures::D3D12::RewrittenDesc> rewritten;
   if (Shaders::IsNeeded() && device)
      rewritten = Shaders::RootSignatures::D3D12::RewritePipelineDesc(device, kind, desc);
   const Desc* final_desc = rewritten ? reinterpret_cast<const Desc*>(rewritten->bytes.data()) : desc;
   const HRESULT result = call_original(final_desc);
#if DEVELOPMENT
   if (from_library)
      Trace::Stats::D3D12::RecordLibraryLoad(result);
#endif
   if (!Shaders::IsNeeded())
      return result;
   if (const Microsoft::WRL::ComPtr<ID3D12PipelineState> created = GetCreatedObject<ID3D12PipelineState>(result, pipeline))
   {
      const Shaders::Database::D3D12::PipelineDesc described = Describe(kind, final_desc);
      std::shared_ptr<const Shaders::Database::D3D12::DescCopy> copy;
      if (Shaders::Variants::D3D12::NeedsDescCopy(described))
         copy = Shaders::Database::D3D12::CopyDesc(kind, final_desc);
      if (const Shaders::Database::D3D12::Pipeline* tracked =
             Shaders::Database::D3D12::TrackPipeline(device, described, std::move(copy), from_library, created.Get()))
      {
         Shaders::Variants::D3D12::AttachVariants(created.Get(), *tracked);
#if DEVELOPMENT
         Trace::Stats::D3D12::RecordPipeline(device, *tracked, described);
#endif
      }
   }
   return result;
}
} // namespace

// ---- Pipelines and root signatures ----

HRESULT CreateGraphicsPipelineState(ID3D12Device* device, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc, bool from_library, void** pipeline,
   const std::function<HRESULT(const D3D12_GRAPHICS_PIPELINE_STATE_DESC*)>& call_original)
{
   return CreatePipeline(device, PipelineKind::Graphics, desc, from_library, pipeline, call_original);
}

HRESULT CreateComputePipelineState(ID3D12Device* device, const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc, bool from_library, void** pipeline,
   const std::function<HRESULT(const D3D12_COMPUTE_PIPELINE_STATE_DESC*)>& call_original)
{
   return CreatePipeline(device, PipelineKind::Compute, desc, from_library, pipeline, call_original);
}

HRESULT CreatePipelineState(ID3D12Device* device, const D3D12_PIPELINE_STATE_STREAM_DESC* desc, bool from_library, void** pipeline,
   const std::function<HRESULT(const D3D12_PIPELINE_STATE_STREAM_DESC*)>& call_original)
{
   return CreatePipeline(device, PipelineKind::Stream, desc, from_library, pipeline, call_original);
}

void PostCreatePipelineLibrary([[maybe_unused]] size_t blob_size, [[maybe_unused]] HRESULT result)
{
#if DEVELOPMENT
   Trace::Stats::D3D12::RecordPipelineLibrary(blob_size, result);
#endif
}

HRESULT CreateRootSignature(std::span<const uint8_t> game_blob, void** root_signature, const std::function<HRESULT(std::span<const uint8_t>)>& call_original)
{
   const Shaders::RootSignatures::D3D12::Extended extended = Shaders::IsNeeded() ? Shaders::RootSignatures::D3D12::Extend(game_blob) : Shaders::RootSignatures::D3D12::Extended{};
   uint32_t luma_parameter = UINT32_MAX;
   bool luma_table = false;
   bool luma_samplers = false;
   HRESULT result = E_FAIL;
   if (!extended.blob.empty())
   {
      result = call_original(extended.blob);
      if (SUCCEEDED(result))
      {
         luma_parameter = extended.luma_parameter;
         luma_table = extended.table;
         luma_samplers = extended.static_samplers;
      }
      else
      {
         ASSERT_ONCE_MSG(false, "The device refused an extended root signature");
         Log::Error("D3D12: the device refused an extended root signature (0x{:08X}), the game's is used and its pipelines get no variants", uint32_t(result));
      }
   }
   if (FAILED(result))
      result = call_original(game_blob);
   if (Shaders::IsNeeded())
   {
      if (const Microsoft::WRL::ComPtr<ID3D12RootSignature> created = GetCreatedObject<ID3D12RootSignature>(result, root_signature))
      {
         [[maybe_unused]] const Shaders::Database::D3D12::RootLayout* layout =
            Shaders::Database::D3D12::TrackRootSignature(game_blob, created.Get(), luma_parameter, luma_table, luma_samplers);
#if DEVELOPMENT
         if (layout)
            Trace::Stats::D3D12::RecordRootSignature(*layout);
#endif
      }
   }
   return result;
}

HRESULT CreateRootSignatureFromSubobjectInLibrary(std::span<const uint8_t> library, std::wstring_view subobject_name, void** root_signature,
   const std::function<HRESULT(std::span<const uint8_t>)>& create_from_blob, const std::function<HRESULT()>& call_original)
{
   if (Shaders::IsNeeded())
   {
      if (const std::span<const uint8_t> embedded = Shaders::Container::GetRootSignature(library); !embedded.empty())
      {
         const Shaders::RootSignatures::D3D12::Extended extended = Shaders::RootSignatures::D3D12::Extend(embedded);
         if (!extended.blob.empty())
         {
            const HRESULT result = create_from_blob(extended.blob);
            if (SUCCEEDED(result))
            {
               if (const Microsoft::WRL::ComPtr<ID3D12RootSignature> created = GetCreatedObject<ID3D12RootSignature>(result, root_signature))
               {
                  [[maybe_unused]] const Shaders::Database::D3D12::RootLayout* layout =
                     Shaders::Database::D3D12::TrackRootSignature(embedded, created.Get(), extended.luma_parameter, extended.table, extended.static_samplers);
#if DEVELOPMENT
                  if (layout)
                     Trace::Stats::D3D12::RecordRootSignature(*layout);
#endif
               }
               return result;
            }
         }
      }
      else
      {
         static std::once_flag logged_rdat;
         std::call_once(logged_rdat, [&] {
            Log::Warning("D3D12: CreateRootSignatureFromSubobjectInLibrary (\"{}\") uses an RDAT subobject without RTS0; leaving unextended",
               Utils::Strings::ToUtf8(subobject_name));
         });
      }
   }
   return call_original();
}

void PostCreateStateObject(ID3D12Device* device, const D3D12_STATE_OBJECT_DESC* desc, void* state_object)
{
   if (!Shaders::IsNeeded() || !state_object)
      return;
   Microsoft::WRL::ComPtr<ID3D12StateObject> object;
   if (SUCCEEDED(static_cast<IUnknown*>(state_object)->QueryInterface(IID_PPV_ARGS(&object))))
      Shaders::Database::D3D12::TrackStateObject(device, desc, object.Get());
}

// ---- Descriptor heaps and views ----

HRESULT CreateDescriptorHeap(ID3D12Device* device, const D3D12_DESCRIPTOR_HEAP_DESC& game_desc, void** heap,
   const std::function<HRESULT(const D3D12_DESCRIPTOR_HEAP_DESC&)>& call_original)
{
   std::optional<D3D12_DESCRIPTOR_HEAP_DESC> extended = Shaders::IsNeeded() ? Resources::HeapTail::D3D12::Extend(game_desc) : std::nullopt;
   HRESULT result = E_FAIL;
   uint32_t tail_size = 0;
   while (extended && FAILED(result))
   {
      result = call_original(*extended);
      tail_size = extended->NumDescriptors - game_desc.NumDescriptors;
      extended = Resources::HeapTail::D3D12::RecordExtension(device, game_desc, *extended, result);
   }
   if (FAILED(result))
   {
      tail_size = 0;
      result = call_original(game_desc);
   }
   if (const Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> created = GetCreatedObject<ID3D12DescriptorHeap>(result, heap))
   {
      if (tail_size)
         Resources::HeapTail::D3D12::Track(device, created.Get(), game_desc, tail_size);
      if (Resources::Mirrors::IsNeeded() || Resources::Samplers::IsNeeded())
         Resources::Mirrors::D3D12::TrackHeap(device, created.Get(), game_desc);
#if DEVELOPMENT
      Resources::Descriptors::D3D12::TrackHeap(device, created.Get(), game_desc);
      Trace::Stats::D3D12::RecordHeap(game_desc, created.Get());
#else
      if (Effects::SR::IsNeeded() || Resources::Bindings::GetOptions().track_cbuffers || Resources::Chains::TracksIndirect())
         Resources::Descriptors::D3D12::TrackHeap(device, created.Get(), game_desc);
#endif
   }
   return result;
}

void PostGetDesc(ID3D12DescriptorHeap* heap, D3D12_DESCRIPTOR_HEAP_DESC& desc)
{
   if (const std::optional<uint32_t> game_size = Resources::HeapTail::D3D12::GetGameSize(heap))
      desc.NumDescriptors = *game_size;
}

DXGI_FORMAT PreCreateView(ID3D12Device* device, D3D12_CPU_DESCRIPTOR_HANDLE destination, Resources::Descriptors::D3D12::Kind kind, ID3D12Resource* resource,
   DXGI_FORMAT format, bool has_desc)
{
   using Kind = Resources::Descriptors::D3D12::Kind;
   using ViewKind = Resources::Mirrors::D3D12::ViewKind;
   if (!Resources::Mirrors::IsNeeded())
      return DXGI_FORMAT_UNKNOWN;
   ViewKind view = ViewKind::ConstantBuffer;
   switch (kind)
   {
   case Kind::ShaderResource: view = ViewKind::ShaderResource; break;
   case Kind::UnorderedAccess: view = ViewKind::UnorderedAccess; break;
   case Kind::RenderTarget: view = ViewKind::RenderTarget; break;
   case Kind::DepthStencil: view = ViewKind::DepthStencil; break;
   default: return DXGI_FORMAT_UNKNOWN;
   }
   return Resources::Mirrors::D3D12::PrepareView(device, destination, view, resource, format, has_desc);
}

void PostCreateView(ID3D12Device* device, D3D12_CPU_DESCRIPTOR_HANDLE destination, const Resources::Descriptors::D3D12::Descriptor& descriptor)
{
   using Kind = Resources::Descriptors::D3D12::Kind;
   using ViewKind = Resources::Mirrors::D3D12::ViewKind;
   if (descriptor.kind == Kind::Sampler)
   {
      if (Resources::Samplers::IsNeeded() && descriptor.has_desc)
         Resources::Mirrors::D3D12::TrackSampler(device, destination, descriptor.desc.sampler, Resources::Samplers::IsSwapping());
   }
   else if (Resources::Mirrors::IsNeeded())
   {
      ViewKind kind = ViewKind::ConstantBuffer;
      switch (descriptor.kind)
      {
      case Kind::ShaderResource: kind = ViewKind::ShaderResource; break;
      case Kind::UnorderedAccess: kind = ViewKind::UnorderedAccess; break;
      case Kind::RenderTarget: kind = ViewKind::RenderTarget; break;
      case Kind::DepthStencil: kind = ViewKind::DepthStencil; break;
      default: break;
      }
      Resources::Mirrors::D3D12::TrackView(device, destination, kind, descriptor.resource, descriptor.has_desc ? &descriptor.desc : nullptr,
         Resources::Mirrors::IsSwapping());
   }
#if DEVELOPMENT
   Resources::Descriptors::D3D12::Write(destination, descriptor);
   Trace::Stats::D3D12::RecordViewWrite(destination);
#else
   if (Effects::SR::IsNeeded() || Resources::Bindings::GetOptions().track_cbuffers || Resources::Chains::TracksIndirect())
      Resources::Descriptors::D3D12::Write(destination, descriptor);
#endif
}

void PostCopyDescriptors(ID3D12Device* device, D3D12_CPU_DESCRIPTOR_HANDLE destination, D3D12_CPU_DESCRIPTOR_HANDLE source, UINT count, D3D12_DESCRIPTOR_HEAP_TYPE type)
{
   if (Resources::Mirrors::IsNeeded() || Resources::Samplers::IsNeeded())
      Resources::Mirrors::D3D12::TrackCopiedDescriptors(device, destination, source, count, type,
         Resources::Mirrors::IsSwapping(), Resources::Samplers::IsSwapping());
#if DEVELOPMENT
   Resources::Descriptors::D3D12::Copy(destination, source, count);
   Trace::Stats::D3D12::RecordCopy(destination, count);
#else
   if (Effects::SR::IsNeeded() || Resources::Bindings::GetOptions().track_cbuffers || Resources::Chains::TracksIndirect())
      Resources::Descriptors::D3D12::Copy(destination, source, count);
#endif
}

// ---- Resources and GetDesc ----

bool PreCreateCommittedResource(ID3D12Device* device, D3D12_RESOURCE_DESC& desc, D3D12_CLEAR_VALUE* clear, const D3D12_HEAP_PROPERTIES* heap, D3D12_HEAP_FLAGS flags)
{
   using namespace Resources::Mirrors::D3D12;
   return Resources::Mirrors::IsNeeded() &&
      PrepareResource(device, desc, clear, {.placement = Placement::Committed, .heap_type = heap ? heap->Type : D3D12_HEAP_TYPE_DEFAULT, .heap_flags = flags});
}

bool PreCreatePlacedResource(ID3D12Device* device, D3D12_RESOURCE_DESC& desc, D3D12_CLEAR_VALUE* clear, ID3D12Heap* heap, UINT64 offset)
{
   using namespace Resources::Mirrors::D3D12;
   return Resources::Mirrors::IsNeeded() && PrepareResource(device, desc, clear, {.placement = Placement::Placed, .heap = heap, .offset = offset});
}

bool PreGetResourceAllocationInfo(ID3D12Device* device, D3D12_RESOURCE_DESC& desc)
{
   return Resources::Mirrors::IsNeeded() && Resources::Mirrors::D3D12::UpgradeForAllocation(device, desc);
}

void PostCreateResource(ID3D12Device* device, ID3D12Resource* resource, std::optional<D3D12_RESOURCE_STATES> state, const D3D12_CLEAR_VALUE* clear, bool reserved)
{
   if (Resources::Mirrors::IsNeeded())
      Resources::Mirrors::D3D12::UpgradeResource(device, resource, state, clear, reserved);
   if (!resource)
      return;
#if DEVELOPMENT
   Resources::Descriptors::D3D12::TrackResource(resource);
#else
   if (Effects::SR::IsNeeded() || Resources::Bindings::GetOptions().track_cbuffers || Resources::Chains::TracksIndirect())
      Resources::Descriptors::D3D12::TrackResource(resource);
#endif
}

void PostGetDesc(ID3D12Resource* resource, D3D12_RESOURCE_DESC& desc)
{
   Resources::Mirrors::SpoofDesc(resource, desc);
   if (Resources::Pool::IsNeeded())
      Resources::Pool::D3D12::SpoofDesc(resource, desc);
}

void PostGetDesc(ID3D12Resource* resource, D3D12_RESOURCE_DESC1& desc)
{
   Resources::Mirrors::SpoofDesc(resource, desc);
   if (Resources::Pool::IsNeeded())
      Resources::Pool::D3D12::SpoofDesc(resource, desc);
}

// ---- Command list lifecycle and pipeline binds ----

void PreReset(ID3D12GraphicsCommandList* command_list, ID3D12PipelineState*& pipeline)
{
   // No targets bound any more
   Draw::D3D12::ForgetList(command_list);
   if (Resources::Mirrors::IsNeeded())
   {
      Shaders::Variants::D3D12::SetTargetFormats(command_list, {});
      Resources::Mirrors::D3D12::ForgetListState(command_list);
   }
   if (Resources::Pool::IsNeeded())
      Resources::Pool::D3D12::ForgetCommandList(command_list);
   // What the list recorded before is the queues' to release now, and it starts with nothing of Luma's
   Hooks::Lifetime::D3D12::ForgetReferences(command_list);
   Resources::HeapTail::D3D12::ForgetList(command_list);
   Resources::Database::D3D12::ForgetList(command_list);
   Shaders::Variants::D3D12::SwapInVariant(command_list, pipeline);
#if DEVELOPMENT
   Trace::Capture::D3D12::RecordReset(command_list);
   Trace::Stats::D3D12::RecordReset(command_list);
   Trace::DebugDraw::ResetCommandListD3D12(command_list);
   if (pipeline)
      Trace::Stats::D3D12::RecordBind(command_list, Trace::Stats::D3D12::Bind::PipelineState);
#endif
}

void PreClearState(ID3D12GraphicsCommandList* command_list, ID3D12PipelineState*& pipeline)
{
   Draw::D3D12::ForgetList(command_list);
   if (Resources::Mirrors::IsNeeded())
   {
      Shaders::Variants::D3D12::SetTargetFormats(command_list, {});
      Resources::Mirrors::D3D12::ForgetListState(command_list);
   }
   Resources::Database::D3D12::ForgetList(command_list);
   Shaders::Variants::D3D12::SwapInVariant(command_list, pipeline);
#if DEVELOPMENT
   Trace::Capture::D3D12::RecordClearState(command_list);
#endif
}

void PreSetPipelineState(ID3D12GraphicsCommandList* command_list, ID3D12PipelineState*& pipeline)
{
   Shaders::Variants::D3D12::SwapInVariant(command_list, pipeline);
   if (Effects::SR::IsNeeded() || Resources::Bindings::GetOptions().track_cbuffers || Resources::Bindings::GetOptions().track_compute || Resources::Chains::TracksIndirect())
      Resources::Database::D3D12::SetPipelineState(command_list, pipeline);
#if DEVELOPMENT
   Trace::Stats::D3D12::RecordBind(command_list, Trace::Stats::D3D12::Bind::PipelineState);
#endif
}

void PreSetStateObject(ID3D12GraphicsCommandList* command_list)
{
   Shaders::Variants::D3D12::ForgetBound(command_list);
}

void PreSetRootSignature(ID3D12GraphicsCommandList* command_list, bool compute, ID3D12RootSignature* root_signature)
{
   Resources::Database::D3D12::SetRootSignature(command_list, compute, root_signature);
   if (!compute)
      Draw::D3D12::RecordRootSignature(command_list, root_signature);
#if DEVELOPMENT
   Trace::Capture::D3D12::RecordRootSignature(command_list, compute, root_signature);
   Trace::Stats::D3D12::RecordBind(command_list, Trace::Stats::D3D12::Bind::RootSignature);
#endif
}

// Trace reads descriptor tables through the heaps' GPU ranges; Luma's table is in the bound heap's tail
void PreSetDescriptorHeaps(ID3D12GraphicsCommandList* command_list, UINT count, ID3D12DescriptorHeap* const* heaps)
{
   Resources::Database::D3D12::SetDescriptorHeaps(command_list, count, heaps);
}

void PreSetRootTable(ID3D12GraphicsCommandList* command_list, bool compute, UINT index, D3D12_GPU_DESCRIPTOR_HANDLE table)
{
   Game::Registry::CallBoth(Game::Registry::GetEngineD3D12Events().on_set_root_descriptor_table, Game::Registry::GetD3D12Events().on_set_root_descriptor_table, command_list, compute, index, table);
   if (Effects::SR::IsNeeded() || Resources::Bindings::GetOptions().track_cbuffers || Resources::Bindings::GetOptions().track_compute || Resources::Chains::TracksIndirect())
      Resources::Database::D3D12::SetRootTable(command_list, compute, index, table);
#if DEVELOPMENT
   Trace::Capture::D3D12::RecordRootTable(command_list, compute, index, table);
#endif
}

void PreSetRootDescriptor(ID3D12GraphicsCommandList* command_list, bool compute, UINT index, D3D12_GPU_VIRTUAL_ADDRESS address, RootDescriptorKind kind)
{
   const auto& events = Game::Registry::GetD3D12Events();
   const auto& engine = Game::Registry::GetEngineD3D12Events();
   switch (kind)
   {
   case RootDescriptorKind::ConstantBuffer:
      Game::Registry::CallBoth(engine.on_set_root_cbv, events.on_set_root_cbv, command_list, compute, index, address);
      break;
   case RootDescriptorKind::ShaderResource:
      Game::Registry::CallBoth(engine.on_set_root_srv, events.on_set_root_srv, command_list, compute, index, address);
      break;
   case RootDescriptorKind::UnorderedAccess:
      Game::Registry::CallBoth(engine.on_set_root_uav, events.on_set_root_uav, command_list, compute, index, address);
      break;
   }
   if (Effects::SR::IsNeeded() || Resources::Bindings::GetOptions().track_cbuffers || Resources::Bindings::GetOptions().track_compute || Resources::Chains::TracksIndirect())
      Resources::Database::D3D12::SetRootDescriptor(command_list, compute, index, address);
#if DEVELOPMENT
   Trace::Capture::D3D12::RecordRootDescriptor(command_list, compute, index, address);
#endif
}

void PreSetRootConstants(ID3D12GraphicsCommandList* command_list, bool compute, UINT index, UINT count, const void* values, UINT offset)
{
   if (compute && Resources::Bindings::GetOptions().track_compute)
      Resources::Database::D3D12::SetComputeConstants(command_list, index, count, values, offset);
   Game::Registry::CallBoth(Game::Registry::GetEngineD3D12Events().on_set_root_constants, Game::Registry::GetD3D12Events().on_set_root_constants, command_list, compute, index, count, values, offset);
#if DEVELOPMENT
   Trace::Capture::D3D12::RecordRootConstants(command_list, compute, index, count, values, offset);
#endif
}

// ---- Render targets and rasterizer/OM state ----

void PreOMSetRenderTargets(ID3D12GraphicsCommandList* command_list, UINT count, const D3D12_CPU_DESCRIPTOR_HANDLE*& render_targets, BOOL& single_range,
   const D3D12_CPU_DESCRIPTOR_HANDLE*& depth_stencil)
{
#if DEVELOPMENT
   Trace::Capture::D3D12::RecordRenderTargets(command_list, count, render_targets, single_range, depth_stencil);
   Trace::Stats::D3D12::RecordBind(command_list, Trace::Stats::D3D12::Bind::RenderTargets);
#endif
   if (Resources::Mirrors::IsNeeded())
   {
      const Shaders::Database::D3D12::TargetFormats formats =
         Resources::Mirrors::D3D12::BindRenderTargets(command_list, count, render_targets, single_range, depth_stencil, Resources::Mirrors::IsSwapping());
      Shaders::Variants::D3D12::SetTargetFormats(command_list, formats);
   }
   Draw::D3D12::RecordRenderTargets(command_list, count, render_targets, single_range, depth_stencil);
   if (Effects::SR::IsNeeded() || Resources::Bindings::GetOptions().track_cbuffers || Resources::Chains::TracksIndirect())
      Resources::Database::D3D12::SetRenderTargets(command_list, count, render_targets, single_range, depth_stencil);
}

void PreSetViewports(ID3D12GraphicsCommandList* command_list, UINT& count, const D3D12_VIEWPORT*& viewports)
{
   if (Resources::Mirrors::IsNeeded())
      Resources::Mirrors::BindViewports(command_list, count, viewports);
   Draw::D3D12::RecordViewports(command_list, count, viewports);
#if DEVELOPMENT
   Trace::Capture::D3D12::RecordViewports(command_list, count, viewports);
#endif
}

void PreSetScissorRects(ID3D12GraphicsCommandList* command_list, UINT& count, const D3D12_RECT*& rects)
{
   if (Resources::Mirrors::IsNeeded())
      Resources::Mirrors::BindScissorRects(command_list, count, rects);
   Draw::D3D12::RecordScissorRects(command_list, count, rects);
#if DEVELOPMENT
   Trace::Capture::D3D12::RecordScissorRects(command_list, count, rects);
#endif
}

void PreSetTopology(ID3D12GraphicsCommandList* command_list, D3D12_PRIMITIVE_TOPOLOGY topology)
{
#if DEVELOPMENT
   Trace::Capture::D3D12::RecordTopology(command_list, topology);
#endif
   Draw::D3D12::RecordTopology(command_list, topology);
}

void PreSetBlendFactor([[maybe_unused]] ID3D12GraphicsCommandList* command_list, [[maybe_unused]] const FLOAT factor[4])
{
#if DEVELOPMENT
   Trace::Capture::D3D12::RecordBlendFactor(command_list, factor);
#endif
}

void PreSetStencilRef([[maybe_unused]] ID3D12GraphicsCommandList* command_list, [[maybe_unused]] UINT stencil_ref)
{
#if DEVELOPMENT
   Trace::Capture::D3D12::RecordStencilRef(command_list, stencil_ref);
#endif
}

// ---- Barriers, copies and clears ----

std::span<const D3D12_RESOURCE_BARRIER> PreResourceBarrier(ID3D12GraphicsCommandList* command_list, std::span<const D3D12_RESOURCE_BARRIER> barriers)
{
   Game::Registry::CallBoth(Game::Registry::GetEngineD3D12Events().on_resource_barrier, Game::Registry::GetD3D12Events().on_resource_barrier, command_list, UINT(barriers.size()), barriers.data());
#if DEVELOPMENT
   Trace::Capture::D3D12::RecordBarrier(command_list, UINT(barriers.size()), barriers.data());
   if (Trace::DebugDraw::IsActive())
   {
      for (const D3D12_RESOURCE_BARRIER& barrier : barriers)
      {
         if (barrier.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION && barrier.Transition.pResource && barrier.Flags != D3D12_RESOURCE_BARRIER_FLAG_END_ONLY)
            Trace::DebugDraw::CaptureD3D12(command_list, barrier.Transition.pResource, barrier.Transition.StateBefore);
      }
   }
#endif
   if (Resources::Pool::IsNeeded())
      barriers = Resources::Pool::D3D12::PreResourceBarrier(command_list, barriers);
   return Resources::Mirrors::IsNeeded() ? Resources::Mirrors::D3D12::AddMirrorBarriers(command_list, barriers) : barriers;
}

void PostMapResource(ID3D12Resource* resource, UINT subresource, const D3D12_RANGE* read_range, void* data)
{
   Game::Registry::CallBoth(Game::Registry::GetEngineD3D12Events().on_map, Game::Registry::GetD3D12Events().on_map, resource, subresource, read_range, data);
}

void PreUnmapResource(ID3D12Resource* resource, UINT subresource, const D3D12_RANGE* written_range)
{
   Game::Registry::CallBoth(Game::Registry::GetEngineD3D12Events().on_unmap, Game::Registry::GetD3D12Events().on_unmap, resource, subresource, written_range);
}

// Engine's copy, then game's copy before any of Core's handling: true skips it
bool ReportCopy(ID3D12GraphicsCommandList* command_list, const Game::D3D12::CopyCall& call)
{
   return Game::Registry::CallBoth(Game::Registry::GetEngineD3D12Events().on_copy, Game::Registry::GetD3D12Events().on_copy, command_list, call);
}

bool PreCopyResource(ID3D12GraphicsCommandList* command_list, ID3D12Resource*& destination, ID3D12Resource*& source)
{
   if (ReportCopy(command_list, {.function = Game::D3D12::CopyFunction::CopyResource, .destination = destination, .source = source}))
      return true;
#if DEVELOPMENT
   if (Trace::Capture::IsCapturing())
      Trace::Capture::D3D12::AddCopy(command_list, "CopyResource", destination, source, {});
#endif
   if (Resources::Pool::IsNeeded())
   {
      Resources::Pool::D3D12::PrepareCopyResource(command_list, destination);
      Resources::Pool::D3D12::PrepareCopyResource(command_list, source);
   }
   Resources::Mirrors::D3D12::CopyRegion region = {.convertible = true, .whole_resource = true};
   return Resources::Mirrors::IsNeeded() && Resources::Mirrors::D3D12::Copy(command_list, destination, source, region, Resources::Mirrors::IsSwapping());
}

bool PreCopyTextureRegion([[maybe_unused]] ID3D12GraphicsCommandList* command_list, [[maybe_unused]] D3D12_TEXTURE_COPY_LOCATION& destination, [[maybe_unused]] UINT& x,
   [[maybe_unused]] UINT& y, [[maybe_unused]] UINT& z, [[maybe_unused]] D3D12_TEXTURE_COPY_LOCATION& source, [[maybe_unused]] const D3D12_BOX*& box)
{
   if (ReportCopy(command_list, {.function = Game::D3D12::CopyFunction::CopyTextureRegion, .destination = destination.pResource, .source = source.pResource, .destination_location = &destination, .source_location = &source, .x = x, .y = y, .z = z, .box = box}))
      return true;
#if DEVELOPMENT
   if (Trace::Capture::IsCapturing())
   {
      // A footprint (an upload or a readback) has no subresource
      const auto subresource = [](const D3D12_TEXTURE_COPY_LOCATION& location) {
         return location.Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX ? location.SubresourceIndex : 0u;
      };
      Trace::Capture::Copy copy = {.kind = Trace::Capture::CopyKind::Region,
         .source_subresource = subresource(source),
         .destination_subresource = subresource(destination),
         .destination_offset = {x, y, z}};
      if (box)
         copy.source_box = std::array<uint64_t, 6>{box->left, box->top, box->front, box->right, box->bottom, box->back};
      Trace::Capture::D3D12::AddCopy(command_list, "CopyTextureRegion", destination.pResource, source.pResource, copy);
   }
#endif
   if (Resources::Pool::IsNeeded())
   {
      const UINT dst_sub = destination.Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX ? destination.SubresourceIndex : D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
      const UINT src_sub = source.Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX ? source.SubresourceIndex : D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
      Resources::Pool::D3D12::PrepareCopyResource(command_list, destination.pResource, dst_sub);
      Resources::Pool::D3D12::PrepareCopyResource(command_list, source.pResource, src_sub);
   }
   // A footprint side is a buffer: never mirrored, never converted
   const bool subresources = destination.Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX && source.Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
   Resources::Mirrors::D3D12::CopyRegion region = {.convertible = subresources,
      .destination_subresource = subresources ? destination.SubresourceIndex : 0,
      .source_subresource = subresources ? source.SubresourceIndex : 0,
      .offset = {x, y, z},
      .box = box};
   if (!Resources::Mirrors::IsNeeded())
      return false;
   const bool swapping = Resources::Mirrors::IsSwapping();
   if (subresources ? Resources::Mirrors::D3D12::Copy(command_list, destination.pResource, source.pResource, region, swapping)
                    : Resources::Mirrors::D3D12::CopyFootprint(command_list, destination, source, region, swapping))
      return true;
   x = region.offset[0];
   y = region.offset[1];
   z = region.offset[2];
   box = region.box;
   return false;
}

bool PreCopyBufferRegion([[maybe_unused]] ID3D12GraphicsCommandList* command_list, [[maybe_unused]] ID3D12Resource* destination, [[maybe_unused]] UINT64 destination_offset,
   [[maybe_unused]] ID3D12Resource* source, [[maybe_unused]] UINT64 source_offset, [[maybe_unused]] UINT64 size)
{
   if (ReportCopy(command_list, {.function = Game::D3D12::CopyFunction::CopyBufferRegion, .destination = destination, .source = source, .destination_offset = destination_offset, .source_offset = source_offset, .size = size}))
      return true;
#if DEVELOPMENT
   if (Trace::Capture::IsCapturing())
      Trace::Capture::D3D12::AddCopy(command_list, "CopyBufferRegion", destination, source,
         {.kind = Trace::Capture::CopyKind::BufferRegion,
            .destination_offset = {destination_offset, 0, 0},
            .source_box = std::array<uint64_t, 6>{source_offset, 0, 0, source_offset + size, 1, 1}});
#endif
   if (Resources::Pool::IsNeeded())
   {
      Resources::Pool::D3D12::PrepareCopyResource(command_list, destination);
      Resources::Pool::D3D12::PrepareCopyResource(command_list, source);
   }
   return false;
}

bool PreResolveSubresource(ID3D12GraphicsCommandList* command_list, ID3D12Resource*& destination, UINT destination_subresource, ID3D12Resource*& source,
   UINT source_subresource, DXGI_FORMAT& format)
{
   if (ReportCopy(command_list, {.function = Game::D3D12::CopyFunction::ResolveSubresource, .destination = destination, .source = source, .destination_subresource = destination_subresource, .source_subresource = source_subresource, .format = format}))
      return true;
#if DEVELOPMENT
   if (Trace::Capture::IsCapturing())
      Trace::Capture::D3D12::AddCopy(command_list, "ResolveSubresource", destination, source,
         {.kind = Trace::Capture::CopyKind::Resolve, .source_subresource = source_subresource, .destination_subresource = destination_subresource, .resolve_format = uint32_t(format)});
#endif
   return Resources::Mirrors::IsNeeded() &&
      Resources::Mirrors::D3D12::Resolve(command_list, destination, destination_subresource, source, source_subresource, format, Resources::Mirrors::IsSwapping());
}

bool PreClearRenderTargetView([[maybe_unused]] ID3D12GraphicsCommandList* command_list, [[maybe_unused]] D3D12_CPU_DESCRIPTOR_HANDLE& view, [[maybe_unused]] const FLOAT color[4],
   [[maybe_unused]] UINT rect_count, [[maybe_unused]] const D3D12_RECT*& rects)
{
#if DEVELOPMENT
   if (Trace::Capture::IsCapturing())
      Trace::Capture::D3D12::AddClear(command_list, "ClearRenderTargetView", view, {color[0], color[1], color[2], color[3]});
#endif
   if (Resources::Mirrors::IsNeeded())
      Resources::Mirrors::D3D12::PrepareClear(view, rect_count, rects, Resources::Mirrors::IsSwapping());
   return false;
}

bool PreClearDepthStencilView([[maybe_unused]] ID3D12GraphicsCommandList* command_list, [[maybe_unused]] D3D12_CPU_DESCRIPTOR_HANDLE& view, [[maybe_unused]] D3D12_CLEAR_FLAGS flags,
   [[maybe_unused]] FLOAT depth, [[maybe_unused]] UINT8 stencil, [[maybe_unused]] UINT rect_count, [[maybe_unused]] const D3D12_RECT*& rects)
{
#if DEVELOPMENT
   if (Trace::Capture::IsCapturing())
      Trace::Capture::D3D12::AddClear(command_list, "ClearDepthStencilView", view,
         {(flags & D3D12_CLEAR_FLAG_DEPTH) ? depth : 0.f, (flags & D3D12_CLEAR_FLAG_STENCIL) ? float(stencil) : 0.f, 0.f, 0.f});
#endif
   if (Resources::Mirrors::IsNeeded())
      Resources::Mirrors::D3D12::PrepareClear(view, rect_count, rects, Resources::Mirrors::IsSwapping());
   return false;
}

bool PreClearUnorderedAccessView([[maybe_unused]] ID3D12GraphicsCommandList* command_list, [[maybe_unused]] D3D12_GPU_DESCRIPTOR_HANDLE& gpu, [[maybe_unused]] D3D12_CPU_DESCRIPTOR_HANDLE& cpu,
   [[maybe_unused]] ID3D12Resource*& resource, [[maybe_unused]] ClearValues values, [[maybe_unused]] UINT rect_count, [[maybe_unused]] const D3D12_RECT* rects)
{
#if DEVELOPMENT
   if (Trace::Capture::IsCapturing())
   {
      const std::array<float, 4> cleared = values.float_values
         ? std::array<float, 4>{values.float_values[0], values.float_values[1], values.float_values[2], values.float_values[3]}
         : std::array<float, 4>{float(values.uint_values[0]), float(values.uint_values[1]), float(values.uint_values[2]), float(values.uint_values[3])};
      Trace::Capture::D3D12::AddClear(command_list, values.float_values ? "ClearUnorderedAccessViewFloat" : "ClearUnorderedAccessViewUint", resource, cleared);
   }
#endif
   if (Resources::Mirrors::IsNeeded())
      Resources::Mirrors::D3D12::PrepareClearUnorderedAccess(command_list, gpu, cpu, resource, rect_count, Resources::Mirrors::IsSwapping());
   return false;
}

// ---- Draws, dispatches and bundles ----

bool PreDraw(ID3D12GraphicsCommandList* command_list, const Game::D3D12::DrawCall& draw)
{
   return RunCall(command_list, draw);
}

void PostDraw(ID3D12GraphicsCommandList* command_list)
{
   if (Resources::Mirrors::IsNeeded())
      Resources::Mirrors::FinishDrawOrDispatch(command_list, false);
}

bool PreDispatch(ID3D12GraphicsCommandList* command_list, const Game::D3D12::DispatchCall& dispatch)
{
   if (RunCall(command_list, dispatch))
      return true;
   if (!Validation::D3D12::IsDredOn())
      return false;
   const Shaders::Variants::D3D12::BoundPipeline bound = Shaders::Variants::D3D12::GetBoundPipeline(command_list);
   if (const Shaders::Database::Shader* compute = bound.tracked ? bound.tracked->shaders[size_t(ShaderStage::Compute)] : nullptr)
      Validation::D3D12::MarkDispatch(command_list, compute->hash, bound.built != nullptr);
   return false;
}

void PostDispatch(ID3D12GraphicsCommandList* command_list)
{
   if (Resources::Mirrors::IsNeeded())
      Resources::Mirrors::FinishDrawOrDispatch(command_list, true);
}

// Its draws or dispatches use the pipeline bound: a draw or a dispatch by the pipeline's kind. A command signature changes only the
// game's root arguments.
bool PreExecuteIndirect(ID3D12GraphicsCommandList* command_list, const Game::D3D12::IndirectArguments& arguments)
{
#if DEVELOPMENT
   Trace::Stats::D3D12::RecordExecuteIndirect();
#endif
   const Shaders::Variants::D3D12::BoundPipeline bound = Shaders::Variants::D3D12::GetBoundPipeline(command_list);
   if (bound.tracked && bound.tracked->shaders[size_t(ShaderStage::Compute)])
      return RunCall(command_list, Game::D3D12::DispatchCall{.indirect_call = true, .indirect = arguments});
   return RunCall(command_list, Game::D3D12::DrawCall{.function = Game::D3D12::DrawFunction::ExecuteIndirect, .indirect = arguments});
}

void PostExecuteIndirect(ID3D12GraphicsCommandList* command_list)
{
   if (!Resources::Mirrors::IsNeeded())
      return;
   const Shaders::Variants::D3D12::BoundPipeline bound = Shaders::Variants::D3D12::GetBoundPipeline(command_list);
   const bool is_dispatch = bound.tracked && bound.tracked->shaders[size_t(ShaderStage::Compute)];
   Resources::Mirrors::FinishDrawOrDispatch(command_list, is_dispatch);
}

// A bundle inherits the list's root arguments: Luma's cbuffers are bound for the variants it may bind
void PreExecuteBundle(ID3D12GraphicsCommandList* command_list, [[maybe_unused]] ID3D12GraphicsCommandList* bundle)
{
#if DEVELOPMENT
   Trace::Stats::D3D12::RecordExecuteBundle();
   if (Trace::Capture::IsCapturing())
      Trace::Capture::D3D12::RecordExecuteBundle(command_list, bundle);
#endif
   Resources::Database::D3D12::BindForBundle(command_list);
}

// ---- Present ----

void PresentD3D12(ID3D12CommandQueue* queue, IDXGISwapChain* swapchain)
{
   if (queue)
   {
      Microsoft::WRL::ComPtr<ID3D12Device> device;
      if (SUCCEEDED(queue->GetDevice(IID_PPV_ARGS(&device))))
      {
         if (Resources::Mirrors::IsNeeded())
            Resources::Mirrors::FlushFrame(device.Get());
         if (Resources::Pool::IsNeeded())
            Resources::Pool::D3D12::OnPresent(device.Get());
         if (Effects::SR::IsNeeded())
            Effects::SR::UpdateAtPresent(device.Get());
         if (Effects::FG::IsNeeded())
            Effects::FG::UpdateAtPresent(queue, swapchain);
         if (DeviceData* data = Devices::Find(device.Get()))
            data->AdvanceFrame();
      }
   }
   if (!Shaders::IsNeeded())
      return;
   Shaders::Variants::D3D12::UpdateVariants();
   Shaders::PipelineLibrary::D3D12::Save();
}
} // namespace Handlers
} // namespace Luma
