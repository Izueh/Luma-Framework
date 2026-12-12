#pragma once

#include "Fsr4Models.hpp"

#include <Windows.h>
#include <d3d12.h>
#include <dxgi.h>
#include <ffx_api/ffx_upscale.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <mutex>
#include <span>
#include <unordered_map>
#include <vector>

namespace FidelityFX
{
namespace Fsr4Provider
{
   namespace Detail
   {
      using CheckSupport = bool (*)(void* provider, void* device);

      struct Provider
      {
         Fsr4Model model;
         CheckSupport original;
      };

      struct CompleteObjectLocator
      {
         uint32_t signature, offset, constructor_offset, type, hierarchy, self;
      };

      inline constexpr std::array<const char*, FSR4_MODEL_LABELS.size() - 1> PROVIDER_TYPES = {
         ".?AVffxProvider_FSR4@@", ".?AVffxProvider_FSR4_Int8@@", ".?AVffxProvider_FSR4_Int8_Navi2@@", ".?AVffxProvider_FSR4Lite_Int8@@"};
      inline constexpr size_t SUPPORT_SLOT = 2;

      inline std::mutex scope_mutex;
      inline std::mutex providers_mutex;
      inline std::unordered_map<void**, Provider> providers;

      inline bool HasMultipleModels(const Fsr4ModelSupport& support)
      {
         return std::ranges::count_if(support.provider_slots, [](void** slot)
                   { return slot != nullptr; }) >= 2;
      }

      // Called with scope_mutex held so another thread can't scan a patched vtable.
      inline void DiscoverProviders(Fsr4ModelSupport& support, HMODULE module)
      {
         support.scanned_providers = true;
         if (!module)
            return;

         auto* image = reinterpret_cast<uint8_t*>(module);
         const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(image);
         const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(image + dos->e_lfanew);
         if (nt->FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64)
            return;

         std::span<uint8_t> text, rdata, data;
         const auto* sections = IMAGE_FIRST_SECTION(nt);
         for (size_t i = 0; i < nt->FileHeader.NumberOfSections; ++i)
         {
            const auto& section = sections[i];
            const std::span bytes(image + section.VirtualAddress, section.Misc.VirtualSize);
            const auto* section_name = reinterpret_cast<const char*>(section.Name);
            const std::string_view name(section_name, strnlen(section_name, IMAGE_SIZEOF_SHORT_NAME));
            if (name == ".text")
               text = bytes;
            else if (name == ".rdata")
               rdata = bytes;
            else if (name == ".data")
               data = bytes;
         }
         if (text.empty() || rdata.empty() || data.empty())
            return;

         std::array<uint32_t, PROVIDER_TYPES.size()> types = {};
         for (size_t i = 0; i < types.size(); ++i)
         {
            const char* name = PROVIDER_TYPES[i];
            const auto match = std::search(data.begin(), data.end(), name, name + std::strlen(name) + 1);
            // MSVC's x64 type descriptor stores its name after two pointers.
            constexpr ptrdiff_t name_offset = 2 * sizeof(uint64_t);
            if (match != data.end() && match - data.begin() >= name_offset)
               types[i] = uint32_t(&*match - image - name_offset);
         }

         std::array<const void*, PROVIDER_TYPES.size()> locators = {};
         for (size_t offset = 0; offset + sizeof(CompleteObjectLocator) <= rdata.size(); offset += sizeof(uint32_t))
         {
            const auto* locator = reinterpret_cast<const CompleteObjectLocator*>(rdata.data() + offset);
            if (locator->signature != 1 || locator->offset != 0 || locator->self != uint32_t(rdata.data() + offset - image))
               continue;
            const auto type = std::ranges::find(types, locator->type);
            if (type != types.end() && *type != 0)
               locators[size_t(type - types.begin())] = locator;
         }

         // In the loaded image, a pointer to the locator precedes the provider's vtable.
         const auto code_begin = reinterpret_cast<uintptr_t>(text.data());
         for (size_t offset = 0; offset + (SUPPORT_SLOT + 2) * sizeof(void*) <= rdata.size(); offset += sizeof(void*))
         {
            auto** entry = reinterpret_cast<void**>(rdata.data() + offset);
            auto** support_slot = &entry[SUPPORT_SLOT + 1];
            if (reinterpret_cast<uintptr_t>(*support_slot) - code_begin >= text.size())
               continue;
            const auto locator = std::ranges::find(locators, entry[0]);
            if (locator != locators.end() && *locator)
               support.provider_slots[size_t(locator - locators.begin())] = support_slot;
         }
      }

      inline bool WriteSupportSlot(void** slot, CheckSupport function)
      {
         DWORD protection;
         if (!VirtualProtect(slot, sizeof(*slot), PAGE_READWRITE, &protection))
            return false;
         std::atomic_ref(*slot).store(reinterpret_cast<void*>(function), std::memory_order_release);
         VirtualProtect(slot, sizeof(*slot), protection, &protection);
         return true;
      }
   } // namespace Detail

   inline void SetAdapter(Fsr4ModelSupport& support, HMODULE module, ID3D12Device* device, const DXGI_ADAPTER_DESC& adapter)
   {
      support.vendor_id = adapter.VendorId;
      const uint32_t models = GetFsr4ModelOverrides(support.vendor_id, adapter.DeviceId, adapter.Description);
      if (models == 0)
         return;

      if (support.vendor_id == VENDOR_NVIDIA)
      {
         // FFX's RTX path requires Shader Model 6.6 from the active D3D12 device.
         D3D12_FEATURE_DATA_SHADER_MODEL shader_model = {D3D_SHADER_MODEL_6_6};
         if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &shader_model, sizeof(shader_model))) ||
             shader_model.HighestShaderModel < D3D_SHADER_MODEL_6_6)
            return;
      }

      const std::scoped_lock lock(Detail::scope_mutex);
      Detail::DiscoverProviders(support, module);
      if (!Detail::HasMultipleModels(support))
         return;
      for (size_t i = 0; i < support.provider_slots.size(); ++i)
         if (support.provider_slots[i])
            support.forced_models |= models & Fsr4ModelBit(static_cast<Fsr4Model>(i + 1));
   }

   // FFX exposes an effect version through its API. Model selection happens in its providers.
   // The override only applies on the calling thread and restores the SDK's vtables on exit.
   struct ScopedModel
   {
      ScopedModel(Fsr4ModelSupport& model_support, HMODULE module, Fsr4Model model) : support(model_support), requested(model)
      {
         if ((model == Fsr4Model::Auto && model_support.forced_models == 0) || active)
            return;

         lock = std::unique_lock(Detail::scope_mutex);
         if (!model_support.scanned_providers)
            Detail::DiscoverProviders(model_support, module);
         const auto& slots = model_support.provider_slots;
         if (!Detail::HasMultipleModels(model_support) || (model != Fsr4Model::Auto && !slots[size_t(model) - 1]))
            return;

         {
            const std::scoped_lock guard(Detail::providers_mutex);
            for (size_t i = 0; i < slots.size(); ++i)
               if (auto** slot = slots[i]; slot && *slot != reinterpret_cast<void*>(&CheckSupport))
                  Detail::providers.insert_or_assign(slot, Detail::Provider{Fsr4Model(i + 1), reinterpret_cast<Detail::CheckSupport>(*slot)});
         }
         for (size_t i = 0; i < slots.size(); ++i)
         {
            auto** slot = slots[i];
            if (!slot)
               continue;
            if (!Detail::WriteSupportSlot(slot, &CheckSupport))
            {
               Restore();
               return;
            }
            patched[i] = slot;
         }
         active = this;
      }

      ~ScopedModel()
      {
         if (active == this)
         {
            active = nullptr;
            Restore();
         }
      }

      bool IsActive() const
      {
         return active == this;
      }

      bool HasSupportedModel() const
      {
         return supported;
      }

   private:
      const Fsr4ModelSupport& support;
      const Fsr4Model requested;
      std::unique_lock<std::mutex> lock;
      std::array<void**, Detail::PROVIDER_TYPES.size()> patched = {};
      bool supported = false;
      static inline thread_local ScopedModel* active = nullptr;

      static bool CheckSupport(void* provider, void* device)
      {
         auto** slot = *static_cast<void***>(provider) + Detail::SUPPORT_SLOT;
         Detail::Provider entry;
         {
            const std::scoped_lock guard(Detail::providers_mutex);
            entry = Detail::providers.at(slot);
         }
         if (!active || !std::ranges::contains(active->patched, slot))
            return entry.original(provider, device);
         if (active->requested != Fsr4Model::Auto && entry.model != active->requested)
            return false;
         if (entry.model == Fsr4Model::FP8 && active->support.vendor_id != VENDOR_AMD)
            return false;

         const bool forced = (active->support.forced_models & Fsr4ModelBit(entry.model)) != 0;
         const bool is_supported = forced || entry.original(provider, device);
         if (device && is_supported)
            active->supported = true;
         return is_supported;
      }

      void Restore()
      {
         const std::scoped_lock guard(Detail::providers_mutex);
         for (auto*& slot : patched)
         {
            if (slot)
            {
               Detail::WriteSupportSlot(slot, Detail::providers.at(slot).original);
               slot = nullptr;
            }
         }
      }
   };

   struct Versions
   {
      std::vector<uint64_t> ids;
      std::vector<const char*> names;
   };

   inline Versions QueryVersions(PfnFfxQuery query, ID3D12Device* device)
   {
      uint64_t count = 0;
      ffxQueryDescGetVersions desc = {};
      desc.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
      desc.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
      desc.device = device;
      desc.outputCount = &count;
      if (query(nullptr, &desc.header) != FFX_API_RETURN_OK || count == 0)
         return {};
      Versions versions = {std::vector<uint64_t>(count), std::vector<const char*>(count)};
      desc.versionIds = versions.ids.data();
      desc.versionNames = versions.names.data();
      if (query(nullptr, &desc.header) != FFX_API_RETURN_OK || count > versions.names.size())
         return {};
      versions.ids.resize(count);
      versions.names.resize(count);
      return versions;
   }

   inline uint64_t FindBundledVersion(Fsr4ModelSupport& support, HMODULE module, PfnFfxQuery query, ID3D12Device* device, Fsr4Model model)
   {
      const ScopedModel scope(support, module, model);
      if (!scope.IsActive())
         return 0;
      const Versions versions = QueryVersions(query, device);
      if (!scope.HasSupportedModel())
         return 0;
      for (size_t i = 0; i < versions.names.size(); ++i)
      {
         const std::string_view name = versions.names[i] ? versions.names[i] : "";
         if (name.starts_with("4.") && !name.ends_with('*'))
            return versions.ids[i];
      }
      return 0;
   }

   inline uint32_t ProbeModels(Fsr4ModelSupport& support, HMODULE module, PfnFfxQuery query, ID3D12Device* device)
   {
      uint32_t models = 0;
      for (size_t i = 1; i < support.version_ids.size(); ++i)
      {
         const auto model = static_cast<Fsr4Model>(i);
         if (model == Fsr4Model::FP8 && support.vendor_id != VENDOR_AMD)
            continue;
         support.version_ids[i] = FindBundledVersion(support, module, query, device, model);
         if (support.version_ids[i] != 0)
         {
            models |= Fsr4ModelBit(model);
            if (support.vendor_id != VENDOR_AMD && support.auto_model == Fsr4Model::Auto)
               support.auto_model = model;
         }
      }
      if (support.vendor_id == VENDOR_AMD && support.forced_models != 0)
         support.version_ids[0] = FindBundledVersion(support, module, query, device, Fsr4Model::Auto);
      return models;
   }

   struct Selection
   {
      Fsr4Model model;
      uint64_t version_id;
   };

   inline Selection ResolveModel(const Fsr4ModelSupport& support, Fsr4Model model)
   {
      const size_t index = size_t(model);
      if (model == Fsr4Model::Auto || index >= support.version_ids.size() || support.version_ids[index] == 0)
         model = support.auto_model;
      return {model, support.version_ids[size_t(model)]};
   }
} // namespace Fsr4Provider
} // namespace FidelityFX
