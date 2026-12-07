#pragma once

#include <array>
#include <cstdint>
#include <string_view>

namespace FidelityFX
{
   enum class Fsr4Model : uint32_t
   {
      Auto,
      FP8,
      Int8,
      Int8Rdna2,
      Int8Lite,
   };

   inline constexpr std::array<std::string_view, 5> FSR4_MODEL_LABELS = {"Auto", "FP8", "INT8", "INT8 RDNA 2", "INT8 Lite"};
   inline constexpr uint32_t VENDOR_AMD = 0x1002;
   inline constexpr uint32_t VENDOR_NVIDIA = 0x10de;

   constexpr Fsr4Model GetFsr4Model(uint32_t index)
   {
      return index < FSR4_MODEL_LABELS.size() ? static_cast<Fsr4Model>(index) : Fsr4Model::Auto;
   }

   constexpr bool IsSteamDeckGpu(uint32_t vendor_id, uint32_t device_id)
   {
      return vendor_id == VENDOR_AMD && (device_id == 0x163f || device_id == 0x1435);
   }

   constexpr uint32_t Fsr4ModelBit(Fsr4Model model)
   {
      return 1u << static_cast<uint32_t>(model);
   }

   constexpr bool SupportsFsr4Model(uint32_t models, Fsr4Model model)
   {
      return model == Fsr4Model::Auto || (models & Fsr4ModelBit(model)) != 0;
   }

   constexpr uint32_t GetFsr4ModelOverrides(uint32_t vendor_id, uint32_t device_id, std::wstring_view description)
   {
      if (IsSteamDeckGpu(vendor_id, device_id))
         return Fsr4ModelBit(Fsr4Model::Int8Lite);

      // Match the RTX model name on the physical NVIDIA adapter. This also covers Quadro, TITAN and workstation RTX models.
      if (vendor_id == VENDOR_NVIDIA && (description.find(L" RTX ") != std::wstring_view::npos || description.ends_with(L" RTX") || description.starts_with(L"RTX ")))
         return Fsr4ModelBit(Fsr4Model::Int8) | Fsr4ModelBit(Fsr4Model::Int8Rdna2) | Fsr4ModelBit(Fsr4Model::Int8Lite);

      return 0;
   }

   struct Fsr4ModelSupport
   {
      std::array<void**, FSR4_MODEL_LABELS.size() - 1> provider_slots = {};
      std::array<uint64_t, FSR4_MODEL_LABELS.size()> version_ids = {};
      Fsr4Model auto_model = Fsr4Model::Auto;
      uint32_t vendor_id = 0;
      uint32_t forced_models = 0;
      bool scanned_providers = false;
   };
} // namespace FidelityFX
