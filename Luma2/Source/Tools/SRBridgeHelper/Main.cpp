#include <cstdlib>
#include <cstring>
#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <wrl/wrappers/corewrappers.h>

#include "Effects/SuperResolution/D3D11/D3D11Providers.hpp"
#include "Effects/SuperResolution/D3D11/SRBridgeProtocol.hpp"
#include "Log/LogFile.hpp"
#include "Resources/D3D11/D3D11ResourceAllocator.hpp"
#include "System/Modules.hpp"
#include "System/Paths.hpp"

// Core's game registration entry point. The helper never starts the game hooks.
namespace Luma::Game {

void Init() {}
} // namespace Luma::Game

namespace {

using namespace Luma::Effects::SR;
using namespace Luma::Effects::SR::Bridge;
using Microsoft::WRL::ComPtr;
namespace Wrappers = Microsoft::WRL::Wrappers;
using Handle = Wrappers::HandleT<Wrappers::HandleTraits::HANDLETraits>;
namespace Interop = Luma::Display::D3D11::D3D12Interop;
namespace Allocator = Luma::Resources::Allocator::D3D11;
static_assert(TYPE_COUNT == PROVIDERS && INPUT_BINDINGS<ID3D11Resource>.size() == TEXTURES);

Handle Duplicate(HANDLE parent, uint64_t value)
{
   HANDLE result = nullptr;
   DuplicateHandle(parent, reinterpret_cast<HANDLE>(value), GetCurrentProcess(), &result, 0, FALSE, DUPLICATE_SAME_ACCESS);
   return Handle(result);
}

struct Renderer
{
   ComPtr<ID3D11Device5> device;
   ComPtr<ID3D11DeviceContext4> context;
   ComPtr<ID3D11Fence> fence;
   Native::Backends backends;
   ComPtr<ID3D11Texture2D> textures[TEXTURES];
   uint32_t generation = 0;

   ~Renderer()
   {
      if (!device)
         return;
      context->ClearState();
      Providers::ForEach(backends, [](auto& provider) { Deinit(provider.state); });
      Interop::Release(device.Get());
      Allocator::ReleaseDeviceObjects(device.Get());
   }

   bool Start(HANDLE parent, Message& message)
   {
      ComPtr<IDXGIFactory4> factory;
      ComPtr<IDXGIAdapter1> adapter;
      const LUID luid = {message.luid_low, message.luid_high};
      if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || FAILED(factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(&adapter))))
         return false;
      const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
      ComPtr<ID3D11Device> base;
      ComPtr<ID3D11DeviceContext> immediate;
      const Handle shared = Duplicate(parent, message.fence);
      if (!shared.IsValid() || FAILED(D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, levels, UINT(std::size(levels)), D3D11_SDK_VERSION, &base, nullptr, &immediate)) || FAILED(immediate.As(&context)) || FAILED(base.As(&device)) ||
         FAILED(device->OpenSharedFence(shared.Get(), IID_PPV_ARGS(&fence))))
         return false;

      Allocator::CreateDeviceObjects(device.Get());
      Providers::ForEach(backends, [&](auto& provider) {
         Providers::Init(provider, device.Get());
         const auto& cap = provider.state.capabilities;
         auto& info = message.providers[size_t(provider.type)];
         info = {cap.initialized, cap.supported, cap.auto_selectable, cap.min_resolution, cap.fsr4_supported_models};
         strncpy_s(info.version, cap.provider_version.c_str(), _TRUNCATE);
      });
      if (auto* interop = Interop::GetOrCreate(device.Get()))
         interop->depth_already_converted = true;
      return true;
   }

   bool DrawFrame(HANDLE parent, Message& message)
   {
      if (message.provider >= TYPE_COUNT || !message.generation)
         return false;
      DrawInputs<ID3D11Resource> inputs;
      for (size_t i = 0; i < TEXTURES; ++i)
      {
         if (generation != message.generation)
         {
            textures[i].Reset();
            if (message.textures[i])
            {
               const Handle shared = Duplicate(parent, message.textures[i]);
               if (!shared.IsValid() || FAILED(device->OpenSharedResource1(shared.Get(), IID_PPV_ARGS(&textures[i]))))
                  return false;
            }
         }
         inputs.*INPUT_BINDINGS<ID3D11Resource>[i].field = textures[i].Get();
      }
      if (!HasRequiredInputs(inputs) || FAILED(context->Wait(fence.Get(), message.input_value)))
         return false;
      const auto& s = message.settings;
      const SettingsData settings = {s.output_width, s.output_height, s.render_width, s.render_height, s.dynamic != 0,
         s.hdr != 0, s.inverted != 0, s.jittered != 0, s.auto_exposure != 0, s.preset,
         s.firefly != 0, ::FidelityFX::Fsr4Model(s.model)};
      const auto& f = message.frame;
      const DrawParams params = {f.width, f.height, f.jitter_x, f.jitter_y, {f.scale_x, f.scale_y}, f.fov, f.near_plane, f.far_plane, f.exposure,
         f.delta, message.frame_index, f.reset != 0 || generation != message.generation, f.sharpness, f.velocity, f.debug != 0};
      generation = message.generation;
      message.success = Providers::Visit(backends, Type(message.provider), [&](auto& provider) {
         auto& state = provider.state;
         const bool ok = UpdateSettings(state, context.Get(), settings) && Evaluate(state, context.Get(), inputs, params);
         message.phases = uint32_t(GetJitterPhases(state));
         message.providers[message.provider].supported = state.capabilities.supported;
         return ok;
      });
      context->ClearState();
      if (FAILED(context->Signal(fence.Get(), message.input_value + 1)))
         return false;
      context->Flush();
      return true;
   }
};

int Run(HANDLE parent, HANDLE request, HANDLE reply, Message& message)
{
   if (message.version != VERSION || message.command != Command::Initialize)
      return 2;
   Renderer renderer;
   if (!renderer.Start(parent, message))
      return 3;
   message.success = 1;
   const HANDLE wait[] = {parent, request};
   while (SetEvent(reply))
   {
      const DWORD result = WaitForMultipleObjects(2, wait, FALSE, INFINITE);
      if (result == WAIT_OBJECT_0 || message.command == Command::Shutdown)
         return 0;
      if (result != WAIT_OBJECT_0 + 1 || message.command != Command::Draw || !renderer.DrawFrame(parent, message))
         return 4;
   }
   return 5;
}
} // namespace

int wmain(int argc, wchar_t** argv)
{
   SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
   if (argc != 5)
      return 1;
   const Handle parent(OpenProcess(PROCESS_DUP_HANDLE | SYNCHRONIZE, FALSE, wcstoul(argv[1], nullptr, 10)));
   if (!parent.IsValid())
      return 1;
   const Handle mapping = Duplicate(parent.Get(), wcstoull(argv[2], nullptr, 10));
   const Handle request = Duplicate(parent.Get(), wcstoull(argv[3], nullptr, 10));
   const Handle reply = Duplicate(parent.Get(), wcstoull(argv[4], nullptr, 10));
   if (!mapping.IsValid() || !request.IsValid() || !reply.IsValid())
      return 1;
   auto* message = static_cast<Message*>(MapViewOfFile(mapping.Get(), FILE_MAP_WRITE, 0, 0, sizeof(Message)));
   if (!message)
      return 1;
   Luma::System::Paths::Initialize();
   Luma::Log::Open(Luma::System::Modules::GetSelfDirectory() / L"Luma-Upscaler.log");
   const int result = Run(parent.Get(), request.Get(), reply.Get(), *message);
   Luma::Log::Close();
   UnmapViewOfFile(message);
   return result;
}
