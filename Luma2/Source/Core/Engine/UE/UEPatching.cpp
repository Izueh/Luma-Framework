#include "Engine/UE/Patching.hpp"

#include "Engine/UE/ShaderHelpers.hpp"
#include "Engine/UE/SuperResolution.hpp"
#include "Log/Log.hpp"
#include "Resources/D3D11/D3D11ResourceDatabase.hpp"
#include "Resources/ResourceBindings.hpp"
#include "Settings/Settings.hpp"
#include "Shaders/D3D11/D3D11Database.hpp"
#include "Shaders/ShaderContainer.hpp"
#include "Shaders/ShaderStore.hpp"
#include "System/Paths.hpp"
#include "Utils/Hash.hpp"

#include <algorithm>
#include <expected>
#include <format>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#if LUMA_USE_DXP
#include <dxp/sm5/Recipe.hpp>
#endif

namespace Luma {
namespace Engine {
namespace UE {

uint64_t RegisterShader(uint32_t key, std::string_view file, std::string_view entry, bool compute, ShaderDefines defines, std::string_view game_define)
{
   auto name = std::format("Unreal_{:08X}", key);
   if (!game_define.empty())
      defines.emplace_back(game_define, "1");
   std::vector<std::pair<std::string_view, std::string_view>> views(defines.begin(), defines.end());
   Shaders::Files::AddCustom({.name = name, .file = file, .target = compute ? "cs_5_0" : "ps_5_0", .entry = entry, .defines = views});
   return Utils::Hash::Name(name);
}

bool BindShader(const Game::D3D11::Call& call, uint64_t hash, ShaderStage stage)
{
   const auto* live = Resources::Database::D3D11::GetShader(call.device, hash);
   if (!live || !live->compiled)
      return false;
   Shaders::D3D11::Bind(call.context, stage, live->object.Get());
   Resources::Database::D3D11::BindRequested(call.context, stage, *live->compiled, {});
   return true;
}

Game::DrawResult ReplacePixelShader(const Game::D3D11::Call& call, uint64_t hash)
{
   Draw::D3D11::StateStack saved;
   Draw::D3D11::Save(call.context, saved);
   if (!BindShader(call, hash, ShaderStage::Pixel))
      return Game::DrawResult::None;
   Draw::RunOriginal(call);
   Draw::D3D11::Restore(call.context, saved);
   return Game::DrawResult::Replaced;
}

namespace Patching {
namespace {

#if LUMA_USE_DXP
// Tonemappers are patched at creation, which leaves them out of the recipe chain. `output` is what they were patched into so far.
void ApplyPositionScale(Api api, uint32_t hash, std::span<const uint8_t> container, std::optional<Shaders::Patching::PatchOutput>& output)
{
   const std::string setting = std::format("Recipes.{}", SuperResolution::POSITION_SCALE_RECIPE);
   static const auto recipe = LoadRecipe(System::Paths::GetRecipes() / SuperResolution::POSITION_SCALE_RECIPE);
   if (!recipe || (Settings::Find(setting) && !Settings::Get<bool>(setting)))
      return;
   std::vector<uint8_t> input(container.begin(), container.end());
   if (output)
      input = output->full_container ? output->bytecode : Shaders::Container::ReplaceProgramCode(container, output->bytecode);
   if (input.empty())
      return;
   dxp::PatchOptions patch_options;
   patch_options.SetEnv(std::string(Shaders::Patching::LUMA_SPACE), dxp::PrimitiveValue(int64_t(api == Api::D3D12 ? Resources::Bindings::GetOptions().d3d12_space : 0)));
   for (const auto& [variable, handle] : Shaders::Patching::ADDED_CBUFFERS)
      patch_options.SetEnv(std::string(variable), output && std::ranges::contains(output->bindings, handle, &Shaders::Patching::PatchBinding::handle));
   std::expected<dxp::RecipeReport, std::string> report;
   try
   {
      report = recipe->Execute(input, patch_options);
   }
   catch (const std::exception& ex)
   {
      report = std::unexpected(std::string(ex.what()));
   }
   if (!report)
   {
      Log::Warning("UE::Patching: {} failed on 0x{:08X}: {}", SuperResolution::POSITION_SCALE_RECIPE, hash, report.error());
      return;
   }
   if (!report->modified || report->output_bytes.empty())
      return;
   if (!output)
      output.emplace();
   output->bytecode = std::move(report->output_bytes);
   output->full_container = true;
   for (const auto& [handle, binding] : report->new_bindings)
   {
      if (binding.binding_class == dxp::BindingClass::CBuffer)
         output->bindings.push_back({handle, "cbuffer", binding.register_index, binding.space});
   }
}
#endif
} // namespace

#if LUMA_USE_DXP
std::shared_ptr<const dxp::sm5::Recipe> LoadRecipe(const std::filesystem::path& path)
{
   const std::string name = path.filename().string();
   std::ifstream file(path, std::ios::binary);
   if (!file)
   {
      Log::Warning("UE: missing {}", name);
      return {};
   }
   std::string text((std::istreambuf_iterator<char>(file)), {});
   auto recipe = dxp::sm5::Recipe::ParseFromText(text, name);
   if (!recipe)
   {
      Log::Warning("UE: {} failed to parse: {}", name, recipe.error());
      return {};
   }
   return std::make_shared<dxp::sm5::Recipe>(std::move(*recipe));
}
#endif

std::optional<Shaders::Patching::PatchOutput> PatchForApi(const Tonemap::Options& options, Api api, ShaderStage stage, uint32_t hash, std::span<const uint8_t> code, std::span<const uint8_t> container)
{
   std::optional<std::vector<uint8_t>> patched = Tonemap::Patch(options, stage, hash, code, container);
   std::optional<Shaders::Patching::PatchOutput> output;
#if LUMA_USE_DXP
   const auto program = Shaders::Container::GetProgram(container);
   const bool tone = options.lut.version >= 408 && (stage == ShaderStage::Pixel || stage == ShaderStage::Compute) &&
      program && !program->dxil && program->major == 5 && program->minor == 0 && Tonemap::IsTonemapperShader(options.lut.version, code);
   if (tone && api == Api::D3D12 && options.enabled && options.lut.enabled)
      output = Tonemap::UpgradeToSM51(container, patched ? std::span<const uint8_t>(*patched) : code, hash);
#else
   (void)api;
#endif
   if (!output && patched)
      output = Shaders::Patching::PatchOutput{.bytecode = std::move(*patched), .full_container = false};
#if LUMA_USE_DXP
   if (tone && stage == ShaderStage::Pixel && options.lut.version >= 411)
      ApplyPositionScale(api, hash, container, output);
#endif
   return output;
}
} // namespace Patching
} // namespace UE
} // namespace Engine
} // namespace Luma
