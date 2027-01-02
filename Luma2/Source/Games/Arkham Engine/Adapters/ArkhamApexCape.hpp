#pragma once
#ifndef _WIN64
#include "Engine/UE3/UE3RendererHooks.hpp"
#include <map>
#include <tuple>
#include <wrl/client.h>

namespace Luma::Engine::UE3 {

struct ObjectVelocity;
}

namespace Luma::Game::Arkham::ApexCape {

bool Install(const Engine::UE3::UE3Discovery&, uintptr_t draw_mesh);
uint64_t PaletteKey(uintptr_t factory);
void Observe(const D3D11::Call&);

class History
{
   template <class T>
   using Ptr = Microsoft::WRL::ComPtr<T>;

   struct Positions
   {
      Ptr<ID3D11Buffer> buffer;
      Ptr<ID3D11ShaderResourceView> view;
   };

   struct Section
   {
      Positions current, previous;
      Ptr<ID3D11RasterizerState> rasterizer;
      bool seen = false;
   };

   using Key = std::tuple<uint64_t, uint32_t, uint32_t, int32_t, uint32_t, uint32_t>;
   std::map<Key, Section> sections;

public:
   void Advance();
   void Capture(const D3D11::Call&, ID3D11Resource* depth);
   Ptr<ID3D11ShaderResourceView> Replay(ID3D11Device*, ID3D11DeviceContext*, Engine::UE3::ObjectVelocity&, Math::uint2 output, Math::uint2 size);
};
} // namespace Luma::Game::Arkham::ApexCape
#endif
