#include "Resources/SamplerMirrors.hpp"
#include "Resources/ResourceKeys.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <optional>

#include "Common/DeviceTable.hpp"
#include "Game/GameRegistry.hpp"
#include "Hooks/DeviceProxy.hpp"
#include "Settings/Settings.hpp"
#include "Settings/SettingsRegistry.hpp"

namespace Luma {
namespace Resources {
namespace Samplers {
namespace {

Options options;
std::atomic<bool> swapping = true;
std::atomic<bool> custom_bias = false;
std::atomic<float> custom_offset = 0.f;
// Of the custom offset; each device's own adds to it
std::atomic<uint32_t> generation = 0;
std::atomic<float> shown_offset = 0.f;

struct DeviceBias
{
   std::atomic<float> automatic_offset = 0.f;
   std::atomic<std::optional<float>> mod_offset;
   std::atomic<uint32_t> generation = 0;

   float GetOffset() const { return mod_offset.load(std::memory_order_relaxed).value_or(automatic_offset.load(std::memory_order_relaxed)); }
};

DeviceTable<DeviceBias> device_biases;

DeviceBias* FindBias(Device device)
{
   return device_biases.Find(Hooks::DeviceProxy::GetDeviceKey(device));
}

const std::array SETTINGS = {
   Settings::Setting{
      .key = Resources::Keys::SAMPLERS.key,
      .label = "Sampler Upgrades",
      .tooltip = "Luma's 16x anisotropic copies of the game's anisotropic samplers, with a LOD bias for the render resolution, in place of the game's.",
      .section = Settings::Section::Resources,
      .default_value = true,
      .is_visible = [] { return Game::Registry::HasSupportedApi({Api::D3D11, Api::D3D12}) && IsNeeded(); },
   },
};

const std::array DEVELOPMENT_SETTINGS = {
   Settings::Setting{
      .key = Resources::Keys::SAMPLERS_CUSTOM_BIAS.key,
      .label = "Override Sampler LOD Bias",
      .tooltip = "Replaces the automatic LOD bias offset.",
      .section = Settings::Section::Resources,
      .visibility = Settings::Visibility::Development,
      .default_value = false,
      .is_visible = [] { return Game::Registry::HasSupportedApi({Api::D3D11, Api::D3D12}) && IsNeeded(); },
   },
   Settings::Setting{
      .key = Resources::Keys::SAMPLERS_BIAS.key,
      .label = "Sampler LOD Bias",
      .tooltip = "Added to the upgraded samplers' LOD bias while Override Sampler LOD Bias is on. Negative sharpens.",
      .section = Settings::Section::Resources,
      .visibility = Settings::Visibility::Development,
      .default_value = 0.f,
      .range = Settings::Range{-4.f, 4.f},
      .format = "%.2f",
      .is_visible = [] { return Game::Registry::HasSupportedApi({Api::D3D11, Api::D3D12}) && IsNeeded(); },
   },
};

void Bump()
{
   generation.fetch_add(1, std::memory_order_relaxed);
}
} // namespace

void SetOptions(const Options& value)
{
   options = value;
}

const Options& GetOptions()
{
   return options;
}

void Register()
{
   Settings::Register(SETTINGS, Settings::Kind::Luma);
#if DEVELOPMENT
   Settings::Register(DEVELOPMENT_SETTINGS, Settings::Kind::Development);
#endif
   Settings::AddChangeListener([](const Settings::Setting& setting, const Settings::Value& value) {
      if (setting.key == Resources::Keys::SAMPLERS.key)
         swapping = std::get<bool>(value);
      else if (setting.key == Resources::Keys::SAMPLERS_CUSTOM_BIAS.key)
      {
         custom_bias = std::get<bool>(value);
         Bump();
      }
      else if (setting.key == Resources::Keys::SAMPLERS_BIAS.key)
      {
         custom_offset = std::get<float>(value);
         Bump();
      }
   });
}

bool IsNeeded()
{
   return options.upgrade;
}

bool IsSwapping()
{
   return Settings::IsEnabled() && swapping.load(std::memory_order_relaxed);
}

Hooks::D3D11::Functions GetD3D11Functions()
{
   using enum Hooks::D3D11::Function;
   Hooks::D3D11::Functions functions;
   if (!IsNeeded())
      return functions;
   for (const Hooks::D3D11::Function function : {CreateSamplerState, VSSetSamplers, HSSetSamplers, DSSetSamplers, GSSetSamplers, PSSetSamplers, CSSetSamplers})
      functions.set(size_t(function));
   return functions;
}

float GetLodBiasOffset(Device device)
{
   if (custom_bias.load(std::memory_order_relaxed))
      return custom_offset.load(std::memory_order_relaxed);
   const DeviceBias* bias = FindBias(device);
   return bias ? bias->GetOffset() : 0.f;
}

uint32_t GetGeneration(Device device)
{
   const DeviceBias* bias = FindBias(device);
   return generation.load(std::memory_order_relaxed) + (bias ? bias->generation.load(std::memory_order_relaxed) : 0);
}

void SetLodBiasOffset(Device device, float offset)
{
   const void* key = Hooks::DeviceProxy::GetDeviceKey(device);
   DeviceBias* bias = device_biases.Find(key);
   if (!bias && offset != 0.f && key)
      bias = device_biases.FindOrCreate(key);
   if (bias && bias->automatic_offset.exchange(offset) != offset && !bias->mod_offset.load(std::memory_order_relaxed))
      bias->generation.fetch_add(1, std::memory_order_relaxed);
   shown_offset.store(bias ? bias->GetOffset() : offset, std::memory_order_relaxed);
}

void SetLodBias(Device device, std::optional<float> offset)
{
   DeviceBias* bias = device_biases.FindOrCreate(Hooks::DeviceProxy::GetDeviceKey(device));
   if (bias && bias->mod_offset.exchange(offset) != offset)
      bias->generation.fetch_add(1, std::memory_order_relaxed);
}

void DestroyDeviceState(Device device)
{
   device_biases.Erase(Hooks::DeviceProxy::GetDeviceKey(device));
}

float GetShownLodBiasOffset()
{
   return custom_bias.load(std::memory_order_relaxed) ? custom_offset.load(std::memory_order_relaxed) : shown_offset.load(std::memory_order_relaxed);
}
} // namespace Samplers
} // namespace Resources
} // namespace Luma
