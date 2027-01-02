#if defined(LUMA_USE_SR_BRIDGE) && LUMA_USE_SR_BRIDGE

#include "Effects/SuperResolution/D3D11/D3D11SRBridge.hpp"
#include "Effects/SuperResolution/D3D11/SRBridgeProtocol.hpp"

#include <d3d11_4.h>
#include <dxgi1_2.h>
#include <format>
#include <wrl/client.h>
#include <wrl/wrappers/corewrappers.h>

#include "Log/Log.hpp"
#include "Resources/D3D11/D3D11ResourceDatabase.hpp"
#include "System/Modules.hpp"
#include "Utils/DXGI/DXGIFormat.hpp"
#include "Utils/Hash.hpp"

namespace Luma::Effects::SR::Bridge {
namespace {

using Microsoft::WRL::ComPtr;
namespace Wrappers = Microsoft::WRL::Wrappers;
using Handle = Wrappers::HandleT<Wrappers::HandleTraits::HANDLETraits>;
namespace Format = Utils::Format::DXGI;
constexpr uint64_t COPY_DEPTH_CS_HASH = "CopyDepth_CS"_h;
constexpr auto& BINDINGS = INPUT_BINDINGS<ID3D11Resource>;
static_assert(BINDINGS.size() == TEXTURES && TYPE_COUNT == PROVIDERS);

struct Surface
{
   ComPtr<ID3D11Texture2D> shared;
   Handle handle;
   ComPtr<ID3D11Texture2D> readable_depth;
   ComPtr<ID3D11ShaderResourceView> srv;
   ComPtr<ID3D11UnorderedAccessView> uav;
   UINT width = 0, height = 0;
   DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;

   bool Create(ID3D11Device* device, D3D11_TEXTURE2D_DESC desc, bool depth, bool output)
   {
      width = desc.Width;
      height = desc.Height;
      format = desc.Format;
      desc.MipLevels = 1;
      desc.Usage = D3D11_USAGE_DEFAULT;
      desc.CPUAccessFlags = 0;
      desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
      auto fail = [&](const char* step, HRESULT hr, DXGI_FORMAT fmt) {
         Log::Warning("SR bridge: {} failed (hr=0x{:08X}, {}x{}, fmt={})", step, uint32_t(hr), width, height, int(fmt));
         return false;
      };
      // A typed DSV (or depth without SRV binding) cannot be sampled directly.
      // Copy the bits into its typeless family before reading only the depth plane.
      if (depth && format != DXGI_FORMAT_R32_FLOAT)
      {
         desc.MiscFlags = 0;
         desc.Format = Format::GetTypeless(format);
         D3D11_SHADER_RESOURCE_VIEW_DESC view = {};
         view.Format = Format::GetDepthReadFormat(format, false);
         view.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
         view.Texture2D.MipLevels = 1;
         if (HRESULT hr = device->CreateTexture2D(&desc, nullptr, &readable_depth); FAILED(hr))
            return fail("CreateTexture2D(readable_depth)", hr, desc.Format);
         if (HRESULT hr = device->CreateShaderResourceView(readable_depth.Get(), &view, &srv); FAILED(hr))
            return fail("CreateShaderResourceView(depth)", hr, view.Format);
      }
      desc.Format = depth ? DXGI_FORMAT_R32_FLOAT : Format::GetDefaultTyped(format);
      if (output || srv)
         desc.BindFlags |= D3D11_BIND_UNORDERED_ACCESS;
      desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED;
      if (HRESULT hr = device->CreateTexture2D(&desc, nullptr, &shared); FAILED(hr))
         return fail("CreateTexture2D(shared)", hr, desc.Format);
      ComPtr<IDXGIResource1> resource;
      if (HRESULT hr = shared.As(&resource); FAILED(hr))
         return fail("QueryInterface(IDXGIResource1)", hr, desc.Format);
      if (HRESULT hr = resource->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, handle.GetAddressOf()); FAILED(hr))
         return fail("CreateSharedHandle", hr, desc.Format);
      if (srv)
         if (HRESULT hr = device->CreateUnorderedAccessView(shared.Get(), nullptr, &uav); FAILED(hr))
            return fail("CreateUnorderedAccessView(depth)", hr, desc.Format);
      return true;
   }

   void CopyInput(ID3D11DeviceContext* context, ID3D11Resource* source, ID3D11ComputeShader* shader)
   {
      context->CopySubresourceRegion(srv ? readable_depth.Get() : shared.Get(), 0, 0, 0, 0, source, 0, nullptr);
      if (!srv)
         return;
      // D3D11SuperResolution saves and restores both graphics and compute state.
      context->OMSetRenderTargets(0, nullptr, nullptr);
      context->CSSetShader(shader, nullptr, 0);
      context->CSSetShaderResources(0, 1, srv.GetAddressOf());
      context->CSSetUnorderedAccessViews(0, 1, uav.GetAddressOf(), nullptr);
      context->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
      ID3D11ShaderResourceView* no_srv = nullptr;
      ID3D11UnorderedAccessView* no_uav = nullptr;
      context->CSSetShaderResources(0, 1, &no_srv);
      context->CSSetUnorderedAccessViews(0, 1, &no_uav, nullptr);
   }
};

struct Connection
{
   Handle mapping, request, reply, process, shared_fence;
   Message* message = nullptr;
   ComPtr<ID3D11Fence> fence;
   Surface surfaces[TEXTURES];
   bool pending = false;
   uint32_t last_provider = UINT32_MAX;

   ~Connection()
   {
      if (process.IsValid())
      {
         if (!pending)
         {
            message->command = Command::Shutdown;
            SetEvent(request.Get());
         }
         if (WaitForSingleObject(process.Get(), 1000) == WAIT_TIMEOUT)
            TerminateProcess(process.Get(), ERROR_TIMEOUT);
      }
      if (message)
         UnmapViewOfFile(message);
   }

   bool Wait(HANDLE event, DWORD timeout)
   {
      const HANDLE events[] = {process.Get(), event};
      return WaitForMultipleObjects(2, events, FALSE, timeout) == WAIT_OBJECT_0 + 1;
   }

   bool Start(ID3D11Device* device)
   {
      ComPtr<IDXGIDevice> dxgi;
      ComPtr<IDXGIAdapter> adapter;
      DXGI_ADAPTER_DESC desc = {};
      ComPtr<ID3D11Device5> device5;
      if (FAILED(device->QueryInterface(IID_PPV_ARGS(&dxgi))) || FAILED(dxgi->GetAdapter(&adapter)) ||
         FAILED(adapter->GetDesc(&desc)) || FAILED(device->QueryInterface(IID_PPV_ARGS(&device5))) ||
         FAILED(device5->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence))) ||
         FAILED(fence->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, shared_fence.GetAddressOf())))
         return false;
      mapping.Attach(CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(Message), nullptr));
      request.Attach(CreateEventW(nullptr, FALSE, FALSE, nullptr));
      reply.Attach(CreateEventW(nullptr, FALSE, FALSE, nullptr));
      if (!mapping.IsValid() || !request.IsValid() || !reply.IsValid())
         return false;
      message = static_cast<Message*>(MapViewOfFile(mapping.Get(), FILE_MAP_WRITE, 0, 0, sizeof(Message)));
      if (!message)
         return false;
      *message = {.version = VERSION, .command = Command::Initialize, .luid_low = desc.AdapterLuid.LowPart, .luid_high = desc.AdapterLuid.HighPart, .fence = uintptr_t(shared_fence.Get())};

      const auto path = System::Modules::GetSelfDirectory() / L"Luma-Upscaler.exe";
      auto args = std::format(L"\"{}\" {} {} {} {}", path.native(), GetCurrentProcessId(), uintptr_t(mapping.Get()),
         uintptr_t(request.Get()), uintptr_t(reply.Get()));
      STARTUPINFOW startup = {.cb = sizeof(STARTUPINFOW)};
      PROCESS_INFORMATION info = {};
      if (!CreateProcessW(path.c_str(), args.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, path.parent_path().c_str(), &startup, &info))
         return false;
      process.Attach(info.hProcess);
      CloseHandle(info.hThread);
      pending = !Wait(reply.Get(), 30000);
      return !pending && message->success;
   }

   bool Prepare(ID3D11Device* device, ID3D11DeviceContext* context, const DrawInputs<ID3D11Resource>& inputs)
   {
      struct GenerationGuard
      {
         Message* message;
         bool changed = false;

         ~GenerationGuard()
         {
            if (changed)
               ++message->generation;
         }
      } guard{message};

      for (size_t i = 0; i < TEXTURES; ++i)
      {
         auto& surface = surfaces[i];
         const auto& binding = BINDINGS[i];
         ID3D11Resource* source = inputs.*binding.field;
         if (!source)
         {
            if (surface.shared)
            {
               surface = Surface();
               message->textures[i] = 0;
               guard.changed = true;
            }
            continue;
         }
         ComPtr<ID3D11Texture2D> texture;
         if (HRESULT hr = source->QueryInterface(IID_PPV_ARGS(&texture)); FAILED(hr))
         {
            Log::Warning("SR bridge: slot {} QueryInterface(ID3D11Texture2D) failed (hr=0x{:08X})", i, uint32_t(hr));
            return false;
         }
         D3D11_TEXTURE2D_DESC desc;
         texture->GetDesc(&desc);
         if (desc.ArraySize != 1 || desc.SampleDesc.Count != 1)
         {
            Log::Warning("SR bridge: slot {} incompatible texture (array={}, samples={})", i, desc.ArraySize, desc.SampleDesc.Count);
            return false;
         }
         const bool output = binding.usage == InputUsage::Output;
         if (!surface.shared || surface.width != desc.Width || surface.height != desc.Height || surface.format != desc.Format)
         {
            Surface replacement;
            if (!replacement.Create(device, desc, binding.field == &DrawInputs<ID3D11Resource>::depth_buffer, output))
            {
               Log::Warning("SR bridge: slot {} Surface::Create failed", i);
               return false;
            }
            surface = std::move(replacement);
            message->textures[i] = uintptr_t(surface.handle.Get());
            guard.changed = true;
         }
         ID3D11ComputeShader* depth_copy_cs = nullptr;
         if (surface.srv)
         {
            const auto* live_cs = Resources::Database::D3D11::GetShader(device, COPY_DEPTH_CS_HASH);
            if (!live_cs || !live_cs->object)
            {
               Log::Warning("SR bridge: CopyDepth_CS is not ready (slot={})", i);
               return false;
            }
            depth_copy_cs = static_cast<ID3D11ComputeShader*>(live_cs->object.Get());
         }
         if (!output)
            surface.CopyInput(context, source, depth_copy_cs);
      }
      return true;
   }

   bool Submit(ID3D11DeviceContext* context, const DrawInputs<ID3D11Resource>& inputs)
   {
      ComPtr<ID3D11DeviceContext4> immediate;
      if (context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE)
      {
         Log::Warning("SR bridge: non-immediate context ({})", int(context->GetType()));
         return false;
      }
      if (HRESULT hr = context->QueryInterface(IID_PPV_ARGS(&immediate)); FAILED(hr))
      {
         Log::Warning("SR bridge: QueryInterface(ID3D11DeviceContext4) failed (hr=0x{:08X})", uint32_t(hr));
         return false;
      }
      ComPtr<ID3D11Device> device;
      context->GetDevice(&device);
      if (!Prepare(device.Get(), context, inputs))
         return false;
      // Odd values publish the inputs, even values publish the output. The helper only
      // signals reply after queuing and flushing fence (value + 1) on its D3D11 device
      // (exiting without setting reply on failure), so a GPU-side wait afterwards is safe.
      const uint64_t value = message->input_value ? message->input_value + 2 : 1;
      message->input_value = value;
      message->command = Command::Draw;
      message->success = 0;
      if (HRESULT hr = immediate->Signal(fence.Get(), value); FAILED(hr))
      {
         Log::Warning("SR bridge: immediate->Signal failed (hr=0x{:08X})", uint32_t(hr));
         return false;
      }
      context->Flush();
      pending = true;
      // Each provider may compile pipelines on its first dispatch, including after a switch.
      const DWORD timeout = last_provider != message->provider || message->frame.reset ? 30000 : 5000;
      last_provider = message->provider;
      if (!SetEvent(request.Get()) || !Wait(reply.Get(), timeout))
      {
         DWORD code = 0;
         GetExitCodeProcess(process.Get(), &code);
         Log::Warning("SR bridge: no reply from helper for provider {} (process status {:#x})", last_provider, code);
         return false;
      }
      pending = false;
      if (HRESULT hr = immediate->Wait(fence.Get(), value + 1); FAILED(hr))
      {
         Log::Warning("SR bridge: immediate->Wait failed (hr=0x{:08X})", uint32_t(hr));
         return false;
      }
      if (message->success)
         for (size_t i = 0; i < TEXTURES; ++i)
            if (BINDINGS[i].usage == InputUsage::Output)
               context->CopySubresourceRegion(inputs.output_color, 0, 0, 0, 0, surfaces[i].shared.Get(), 0, nullptr);
      return true;
   }
};
} // namespace

// One process per game device, serialized by D3D11SuperResolution's DeviceState mutex.
struct Session
{
   std::unique_ptr<Connection> connection;
   ULONGLONG retry_after = 0;
   uint32_t consecutive_failures = 0;

   bool Connect(ID3D11Device* device)
   {
      if (!device)
         return false;
      if (GetTickCount64() < retry_after)
         return false;
      auto next = std::make_unique<Connection>();
      if (!next->Start(device))
      {
         Log::Warning("SR bridge: failed to initialize Luma-Upscaler.exe");
         retry_after = GetTickCount64() + 5000;
         return false;
      }
      connection = std::move(next);
      return true;
   }
};

std::shared_ptr<Session> CreateSession(ID3D11Device* device)
{
   auto session = std::make_shared<Session>();
   session->Connect(device);
   return session;
}

bool Connected(const Session& session)
{
   return session.connection && WaitForSingleObject(session.connection->process.Get(), 0) == WAIT_TIMEOUT;
}

bool Reconnect(Session& session, ID3D11Device* device)
{
   session.connection.reset();
   return session.Connect(device);
}

bool Initialize(State& state, Type type)
{
   state.type = type;
   state.capabilities = {};
   if (!state.session || !state.session->connection)
      return false;
   const auto& cap = state.session->connection->message->providers[size_t(type)];
   // Interop runs entirely in the helper, never on the game's D3D11 device.
   state.capabilities = {cap.initialized != 0, cap.supported != 0, cap.automatic != 0, cap.minimum, cap.version, cap.models, false};
   return state.capabilities.supported;
}

void Deinit(State& state)
{
   state = {};
}

void ReleaseResources(State& state)
{
   if (state.session)
      state.session->connection.reset();
}

bool UpdateSettings(State& state, ID3D11DeviceContext* context, const SettingsData& settings)
{
   if (!context || !state.session || !state.capabilities.supported)
      return false;
   ComPtr<ID3D11Device> device;
   context->GetDevice(&device);
   state.settings = settings;
   if (Connected(*state.session))
      return true;
   return Reconnect(*state.session, device.Get()) && Initialize(state, state.type);
}

bool Evaluate(State& state, ID3D11DeviceContext* context, const DrawInputs<ID3D11Resource>& inputs, const DrawParams& params)
{
   if (!context || !HasRequiredInputs(inputs) || !state.session || !state.session->connection)
      return false;
   auto& connection = *state.session->connection;
   auto& message = *connection.message;
   const auto& s = state.settings;
   message.provider = uint32_t(state.type);
   message.settings = {s.output_width, s.output_height, s.render_width, s.render_height, s.dynamic_resolution, s.hdr,
      s.inverted_depth, s.mvs_jittered, s.auto_exposure, s.render_preset, s.firefly_swatter, uint32_t(s.fsr4_model)};
   message.frame_index = params.frame_index;
   message.frame = {params.render_width, params.render_height, params.jitter_x, params.jitter_y, params.mvs_scale.x, params.mvs_scale.y,
      params.vert_fov, params.near_plane, params.far_plane, params.pre_exposure, params.time_delta, params.reset, params.user_sharpness, params.fsr_velocity_factor, params.debug_view};
   if (!connection.Submit(context, inputs))
   {
      const ULONGLONG backoff = (std::min<ULONGLONG>)(15000, 1000ULL << (std::min<uint32_t>)(state.session->consecutive_failures, 4));
      ++state.session->consecutive_failures;
      Log::Warning("SR bridge: frame failed, retrying helper in {} ms", backoff);
      ReleaseResources(state);
      state.session->retry_after = GetTickCount64() + backoff;
      return false;
   }
   state.phases = int(message.phases);
   state.capabilities.supported = message.providers[message.provider].supported != 0;
   if (message.success != 0)
   {
      state.session->consecutive_failures = 0;
      return true;
   }
   return false;
}

int GetJitterPhases(const State& state)
{
   return state.phases;
}
} // namespace Luma::Effects::SR::Bridge
#endif
