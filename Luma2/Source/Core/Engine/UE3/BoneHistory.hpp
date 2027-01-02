#pragma once

#include "Resources/D3D11/D3D11ResourceDatabase.hpp"
#include "Hooks/HookScope.hpp"
#include "Log/Log.hpp"
#include "System/Paths.hpp"
#include "Shaders/ShaderContainer.hpp"
#include "Utils/Strings.hpp"
#if LUMA_USE_DXP
#include <dxp/sm5/Recipe.hpp>
#endif
#include <fstream>
#include <map>
#include <tuple>

namespace Luma::Engine::UE3 {

#if LUMA_USE_DXP
namespace ReplayShader {

inline auto Load(const wchar_t* relative, const char* name)
{
   const auto path = System::Paths::GetGlobalRecipes() / relative;
   std::ifstream stream(path, std::ios::binary);
   if (!stream)
   {
      Log::Warning("UE3 replay recipe '{}' not found at {}", name, Utils::Strings::ToUtf8(path));
      return decltype(dxp::sm5::Recipe::ParseFromText(std::string{}, name)){};
   }
   std::string text{std::istreambuf_iterator<char>(stream), {}};
   auto recipe = dxp::sm5::Recipe::ParseFromText(text, name);
   if (!recipe)
      Log::Warning("UE3 replay recipe '{}' failed to parse from {}", name, Utils::Strings::ToUtf8(path));
   return recipe;
}

inline unsigned Applied(const dxp::RecipeReport& result, std::string_view name)
{
   for (const auto& step : result.steps)
      if (step.name == name && step.success)
         if (const auto* rule = std::get_if<dxp::ApplyRuleResults>(&step.results))
            return rule->applied_count;
   return 0;
}
} // namespace ReplayShader
#endif

// The RHI reuses its constant buffer across draws. Snapshot the committed
// palette on the GPU, keyed by mesh factory and section, never by CB address.
class BoneHistory
{
   using Buffer = Microsoft::WRL::ComPtr<ID3D11Buffer>;

   struct Entry
   {
      Buffer current, previous;
      uint32_t bytes = 0;
      UINT palette_slot = 0;
      bool seen = false;
   };

   using Key = std::tuple<uint64_t, uint32_t, int32_t, uint32_t>;
   std::map<Key, Entry> sections;
   static constexpr GUID REPLAY_KEY{0xf59161c2, 0x39c8, 0x4a4d, {0x94, 0x8b, 0xff, 0x4f, 0x71, 0x41, 0x56, 0xa3}};
   static constexpr GUID PALETTE_KEY{0x11b68316, 0xcb2b, 0x40e4, {0x89, 0x20, 0x03, 0x4f, 0xe0, 0xcc, 0xb9, 0x17}};

public:
   // A normal recipe variant would replace the native draw too, where b4
   // belongs to the game. Keep this variant on the originating VS instead.
   static void Classify(ID3D11Device* device, std::span<const uint8_t> code, ID3D11DeviceChild* shader)
   {
#if LUMA_USE_DXP
      const auto sig = Shaders::Container::GetSignature(code);
      auto texcoord = [&](unsigned reg, unsigned index, unsigned mask) {
         for (const auto& e : sig.outputs)
            if (e.semantic == "TEXCOORD" && e.index == index && e.reg == reg && (e.mask & mask) == mask)
               return true;
         return false;
      };
      const bool translated = texcoord(11, 6, 15) && texcoord(5, 0, 15);
      if (!translated && (!texcoord(0, 6, 15) || !texcoord(1, 7, 1)))
         return;
      const bool skinned = std::ranges::any_of(sig.inputs, [](const auto& e) { return e.semantic == "BLENDINDICES" && e.used; });
      if (!translated && !skinned)
         return;

      static const auto NATIVE = ReplayShader::Load(L"UE3/SM5/VS/ue3_skin_velocity.recipe.yml", "ue3_skin_velocity");
      static const auto DG = ReplayShader::Load(L"UE3/SM5/VS/ue3_dg_velocity.recipe.yml", "ue3_dg_velocity_vs");
      const auto& recipe = translated ? DG : NATIVE;
      if (!recipe)
         return;
      auto result = recipe->Execute(code);
      if (!result || !result->modified)
         return;
      // A required step can stop after resource insertion. Never publish a partial pose.
      auto applied = [&](std::string_view name) { return ReplayShader::Applied(*result, name); };
      const UINT palette_slot = translated ? (skinned ? 4u : 0u) : 3u;
      if (translated && !applied("trailing_faces"))
         return;
      const auto previous = result->new_bindings.find("previous");
      if (skinned)
      {
         if (previous == result->new_bindings.end() || previous->second.register_index != palette_slot + 1 || !applied("dynamic_palette"))
            return;
         if (translated ? !applied("previous_pose") : (applied("single_previous") != 2 && (!applied("blend_previous") || !applied("weighted_previous"))))
            return;
      }
      else if (previous != result->new_bindings.end())
         return;
      Hooks::Scope::Guard guard;
      Microsoft::WRL::ComPtr<ID3D11VertexShader> replay;
      const auto& bytes = result->output_bytes;
      if (SUCCEEDED(device->CreateVertexShader(bytes.data(), bytes.size(), nullptr, &replay)) &&
         SUCCEEDED(replay->SetPrivateData(PALETTE_KEY, sizeof(palette_slot), &palette_slot)))
         shader->SetPrivateDataInterface(REPLAY_KEY, replay.Get());
#else
      (void)device;
      (void)code;
      (void)shader;
#endif
   }

   void Advance()
   {
      std::erase_if(sections, [](const auto& pair) { return !pair.second.seen; });
      for (auto& [key, entry] : sections)
      {
         entry.current.Swap(entry.previous);
         entry.seen = false;
      }
   }

   void Bind(const Game::D3D11::Call& call, uint64_t factory)
   {
      auto* context = call.context;
      Microsoft::WRL::ComPtr<ID3D11VertexShader> original, replay;
      context->VSGetShader(&original, nullptr, nullptr);
      UINT size = sizeof(ID3D11VertexShader*);
      if (!original || FAILED(original->GetPrivateData(REPLAY_KEY, &size, replay.GetAddressOf())) || !replay)
         return;
      UINT slot = 0;
      size = sizeof(slot);
      if (FAILED(replay->GetPrivateData(PALETTE_KEY, &size, &slot)))
         return;
      if (slot)
      {
         Buffer palette;
         context->VSGetConstantBuffers(slot, 1, &palette);
         if (!palette)
            return;
         auto* previous = Snapshot(call, factory, slot, palette.Get());
         if (!previous)
            return;
         context->VSSetConstantBuffers(slot + 1, 1, &previous);
      }
      context->VSSetShader(replay.Get(), nullptr, 0);
   }

private:
   ID3D11Buffer* Snapshot(const Game::D3D11::Call& call, uint64_t factory, UINT slot, ID3D11Buffer* palette)
   {
      // Without a unique section, retain the translated face fix with the live pose.
      if (!factory || call.draw->instance_count > 1 || call.hashes[size_t(ShaderStage::Domain)] || call.hashes[size_t(ShaderStage::Geometry)])
         return slot == 4 ? palette : nullptr;
      D3D11_BUFFER_DESC source{};
      palette->GetDesc(&source);
      if (!source.ByteWidth || source.ByteWidth > D3D11_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * 16)
         return nullptr;
      auto& entry = sections[{factory, call.draw->start_vertex_or_index, call.draw->base_vertex, call.draw->vertex_or_index_count}];
      if (entry.bytes != source.ByteWidth || entry.palette_slot != slot)
         entry = {.bytes = source.ByteWidth, .palette_slot = slot};
      if (!entry.seen)
      {
         D3D11_BUFFER_DESC desc{source.ByteWidth, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER};
         if (!entry.current && FAILED(call.device->CreateBuffer(&desc, nullptr, &entry.current)))
            return nullptr;
         call.context->CopyResource(entry.current.Get(), palette);
         entry.seen = true;
      }
      return entry.previous ? entry.previous.Get() : entry.current.Get();
   }
};
} // namespace Luma::Engine::UE3
