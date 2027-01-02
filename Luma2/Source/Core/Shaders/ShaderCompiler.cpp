#include "Shaders/ShaderCompiler.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <format>
#include <fstream>
#include <iterator>
#include <mutex>
#include <unordered_map>
#include <vector>

#include <Windows.h>
#include <d3d12shader.h>
#include <d3dcompiler.h>
#include <dxcapi.h>
#include <wrl/client.h>

#include "Log/Log.hpp"
#include "Notifications/NotificationsModule.hpp"
#include "Shaders/ShaderContainer.hpp"
#include "System/Modules.hpp"
#include "System/Paths.hpp"
#include "Utils/Strings.hpp"

using Microsoft::WRL::ComPtr;

namespace Luma {
namespace Shaders {
namespace Compiler {
namespace {

struct Library
{
   pD3DPreprocess preprocess = nullptr;
   pD3DCompile compile = nullptr;
   decltype(&D3DReflect) reflect = nullptr;
   pD3DDisassemble disassemble = nullptr;
};

struct DxcLibrary
{
   DxcCreateInstanceProc create_instance = nullptr;
   DxcCreateInstanceProc create_validator_instance = nullptr;
   DxcStatus status;
};

Library library;
std::once_flag load_once;
DxcLibrary dxc_library;
std::once_flag dxc_load_once;

std::optional<std::string> ReadPath(const std::filesystem::path& path);
std::optional<std::string> ReadFile(std::span<const std::filesystem::path> roots, std::string_view name, std::filesystem::path* resolved);
bool IsInRoots(std::span<const std::filesystem::path> roots, const std::filesystem::path& path);

struct Include final : ID3DInclude
{
   std::span<const std::filesystem::path> roots;
   std::vector<std::filesystem::path> dependencies;
   // Where each open buffer came from: a quoted include is first looked up next to the file that includes it
   std::unordered_map<LPCVOID, std::filesystem::path> opened;

   explicit Include(std::span<const std::filesystem::path> roots) : roots(roots) {}

   HRESULT STDMETHODCALLTYPE Open(D3D_INCLUDE_TYPE type, LPCSTR name, LPCVOID parent_data, LPCVOID* data, UINT* size) override
   {
      std::filesystem::path resolved;
      std::optional<std::string> text;
      if (const auto parent = type == D3D_INCLUDE_LOCAL ? opened.find(parent_data) : opened.end(); parent != opened.end())
      {
         const std::filesystem::path sibling = (parent->second.parent_path() / std::filesystem::path(std::u8string(name, name + std::strlen(name)))).lexically_normal();
         if (IsInRoots(roots, sibling) && (text = ReadPath(sibling)))
            resolved = sibling;
      }
      if (!text)
         text = ReadFile(roots, name, &resolved);
      if (!text)
         return E_FAIL;
      char* copy = static_cast<char*>(std::malloc(text->size() + 1));
      std::memcpy(copy, text->c_str(), text->size() + 1);
      *data = copy;
      *size = UINT(text->size());
      if (!resolved.empty())
      {
         if (!std::ranges::contains(dependencies, resolved))
            dependencies.push_back(resolved);
         opened[copy] = std::move(resolved);
      }
      return S_OK;
   }

   HRESULT STDMETHODCALLTYPE Close(LPCVOID data) override
   {
      opened.erase(data);
      std::free(const_cast<void*>(data));
      return S_OK;
   }
};

struct WritableDxcBlob final : IDxcBlob
{
   Bytecode* bytes = nullptr;

   explicit WritableDxcBlob(Bytecode& bytes) : bytes(&bytes) {}

   HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** object) override
   {
      if (riid == __uuidof(IDxcBlob) || riid == __uuidof(IUnknown))
      {
         *object = this;
         return S_OK;
      }
      *object = nullptr;
      return E_NOINTERFACE;
   }

   ULONG STDMETHODCALLTYPE AddRef() override { return 1; }

   ULONG STDMETHODCALLTYPE Release() override { return 1; }

   LPVOID STDMETHODCALLTYPE GetBufferPointer() override { return bytes->data(); }

   SIZE_T STDMETHODCALLTYPE GetBufferSize() override { return bytes->size(); }
};

struct DxcInclude final : IDxcIncludeHandler
{
   IDxcUtils* utils = nullptr;
   std::span<const std::filesystem::path> roots;
   std::vector<std::filesystem::path> dependencies;

   DxcInclude(IDxcUtils* utils, std::span<const std::filesystem::path> roots) : utils(utils), roots(roots) {}

   HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** object) override
   {
      if (riid == __uuidof(IDxcIncludeHandler) || riid == __uuidof(IUnknown))
      {
         *object = this;
         return S_OK;
      }
      *object = nullptr;
      return E_NOINTERFACE;
   }

   ULONG STDMETHODCALLTYPE AddRef() override { return 1; }

   ULONG STDMETHODCALLTYPE Release() override { return 1; }

   HRESULT STDMETHODCALLTYPE LoadSource(LPCWSTR filename, IDxcBlob** include_source) override
   {
      if (!filename || !include_source || !utils)
         return E_INVALIDARG;
      std::string normalized = Utils::Strings::ToUtf8(std::wstring_view(filename));
      std::ranges::replace(normalized, '\\', '/');
      while (normalized.starts_with("./"))
         normalized.erase(0, 2);
      std::filesystem::path resolved;
      const std::optional<std::string> text = ReadFile(roots, normalized, &resolved);
      if (!text)
         return HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
      if (!resolved.empty() && !std::ranges::contains(dependencies, resolved))
         dependencies.push_back(std::move(resolved));
      ComPtr<IDxcBlobEncoding> blob;
      const HRESULT hr = utils->CreateBlob(text->data(), UINT32(text->size()), DXC_CP_UTF8, &blob);
      if (FAILED(hr))
         return hr;
      *include_source = blob.Detach();
      return S_OK;
   }
};

uint64_t GetProductVersion(const std::filesystem::path& path)
{
   HMODULE version = System::Modules::FindSystemModule(L"version.dll");
   if (!version)
      version = LoadLibraryW(System::Modules::GetSystemPath(L"version.dll").c_str());
   if (!version)
      return 0;
   const auto get_size = reinterpret_cast<decltype(&GetFileVersionInfoSizeW)>(GetProcAddress(version, "GetFileVersionInfoSizeW"));
   const auto get_info = reinterpret_cast<decltype(&GetFileVersionInfoW)>(GetProcAddress(version, "GetFileVersionInfoW"));
   const auto query_value = reinterpret_cast<decltype(&VerQueryValueW)>(GetProcAddress(version, "VerQueryValueW"));
   if (!get_size || !get_info || !query_value)
      return 0;
   DWORD handle = 0;
   const DWORD size = get_size(path.c_str(), &handle);
   if (size == 0)
      return 0;
   std::vector<uint8_t> info(size);
   VS_FIXEDFILEINFO* fixed = nullptr;
   UINT fixed_size = 0;
   if (!get_info(path.c_str(), 0, size, info.data()) || !query_value(info.data(), L"\\", reinterpret_cast<void**>(&fixed), &fixed_size) || !fixed)
      return 0;
   return (uint64_t(fixed->dwProductVersionMS) << 32) | fixed->dwProductVersionLS;
}

// Prefer a paired dxcompiler/dxil directory so DXIL is validated and signed, then the newest product version.
// If explicit loading fails, fall back to the normal DLL search path, including the game's directory.
void LoadDxc()
{
   std::vector<std::filesystem::path> directories = {
      System::Paths::GetRoot() / L"Bin" / L"DXC",
      System::Modules::GetSystemPath(L"dxcompiler.dll").parent_path(),
      System::Paths::GetRoot(),
      System::Modules::GetSelfDirectory(),
   };
#ifdef LUMA_RESOURCES_DIR
   std::filesystem::path resources_dir = std::filesystem::path(LUMA_RESOURCES_DIR).lexically_normal();
   if (resources_dir.filename().empty())
      resources_dir = resources_dir.parent_path();
   const std::filesystem::path external = resources_dir.parent_path() / L"External";
   directories.push_back(external / L"DXC");
   directories.push_back(external / L"Decompilers");
#endif
   std::filesystem::path best_dir;
   uint64_t best_version = 0;
   bool best_paired = false;
   for (const std::filesystem::path& dir : directories)
   {
      if (dir.empty())
         continue;
      std::error_code error;
      const std::filesystem::path compiler_path = dir / L"dxcompiler.dll";
      if (!std::filesystem::is_regular_file(compiler_path, error))
         continue;
      const bool paired = std::filesystem::is_regular_file(dir / L"dxil.dll", error);
      const uint64_t version = GetProductVersion(compiler_path);
      if (best_dir.empty() || (paired && !best_paired) || (paired == best_paired && version > best_version))
      {
         best_dir = dir;
         best_version = version;
         best_paired = paired;
      }
   }
   HMODULE compiler_module = nullptr;
   HMODULE signer_module = nullptr;
   std::filesystem::path loaded_path;
   if (!best_dir.empty())
   {
      if (best_paired)
         signer_module = LoadLibraryExW((best_dir / L"dxil.dll").c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
      loaded_path = best_dir / L"dxcompiler.dll";
      compiler_module = LoadLibraryExW(loaded_path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
      if (!compiler_module)
         compiler_module = LoadLibraryW(loaded_path.c_str());
   }
   if (!compiler_module)
   {
      compiler_module = LoadLibraryW(L"dxcompiler.dll");
      if (compiler_module)
      {
         wchar_t buffer[MAX_PATH] = {};
         if (GetModuleFileNameW(compiler_module, buffer, MAX_PATH) != 0)
         {
            loaded_path = buffer;
            best_version = GetProductVersion(loaded_path);
         }
      }
   }
   if (!signer_module)
      signer_module = LoadLibraryW(L"dxil.dll");
   if (compiler_module)
      dxc_library.create_instance = reinterpret_cast<DxcCreateInstanceProc>(GetProcAddress(compiler_module, "DxcCreateInstance"));
   if (signer_module)
      dxc_library.create_validator_instance = reinterpret_cast<DxcCreateInstanceProc>(GetProcAddress(signer_module, "DxcCreateInstance"));
   dxc_library.status = {
      .loaded = dxc_library.create_instance != nullptr,
      .signer_loaded = dxc_library.create_validator_instance != nullptr,
      .path = Utils::Strings::ToUtf8(loaded_path),
      .version = best_version,
   };
   if (dxc_library.status.loaded)
      Log::Info("Shaders: loaded DXC from {} (dxil.dll {})", dxc_library.status.path, dxc_library.status.signer_loaded ? "loaded" : "missing");
   else
      Log::Warning("Shaders: dxcompiler.dll couldn't be loaded, SM6 (DXIL) shaders can't be compiled");
}

const DxcLibrary& GetDxc()
{
   std::call_once(dxc_load_once, &LoadDxc);
   return dxc_library;
}

// Compare product versions because System32 uses a different file version scheme.
// Prefer the system compiler on ties, as it may already be loaded by the game.
void Load()
{
   const std::filesystem::path system = System::Modules::GetSystemPath(L"D3DCompiler_47.dll");
   const wchar_t* filename = sizeof(void*) == 8 ? L"d3dcompiler_47.dll" : L"d3dcompiler_47_x32.dll";
   const std::filesystem::path shipped = System::Paths::GetRoot() / L"Bin" / filename;
   std::error_code error;
   const uint64_t shipped_version = std::filesystem::is_regular_file(shipped, error) ? GetProductVersion(shipped) : 0;
   const std::filesystem::path& path = shipped_version > GetProductVersion(system) ? shipped : system;
   const HMODULE module = LoadLibraryW(path.c_str());
   if (!module)
   {
      Log::Error("Shaders: {} couldn't be loaded ({}), no shader can be compiled", Utils::Strings::ToUtf8(path), GetLastError());
      return;
   }
   library.preprocess = reinterpret_cast<pD3DPreprocess>(GetProcAddress(module, "D3DPreprocess"));
   library.compile = reinterpret_cast<pD3DCompile>(GetProcAddress(module, "D3DCompile"));
   library.reflect = reinterpret_cast<decltype(&D3DReflect)>(GetProcAddress(module, "D3DReflect"));
   library.disassemble = reinterpret_cast<pD3DDisassemble>(GetProcAddress(module, "D3DDisassemble"));
   Log::Info("Shaders: compiling with {}", Utils::Strings::ToUtf8(path));
}

const Library& GetLibrary()
{
   std::call_once(load_once, &Load);
   return library;
}

std::optional<std::string> ReadPath(const std::filesystem::path& path)
{
   std::ifstream stream(path, std::ios::binary);
   if (!stream)
      return std::nullopt;
   return std::string(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
}

std::optional<std::string> ReadRelative(std::span<const std::filesystem::path> roots, const std::filesystem::path& relative, std::filesystem::path* resolved = nullptr)
{
   const std::filesystem::path path = System::Paths::Find(roots, relative);
   if (path.empty())
      return std::nullopt;
   std::optional<std::string> text = ReadPath(path);
   if (text && resolved)
      *resolved = path;
   return text;
}

std::optional<std::string> ReadFile(std::span<const std::filesystem::path> roots, std::string_view file, std::filesystem::path* resolved = nullptr)
{
   return ReadRelative(roots, std::filesystem::path(std::u8string(file.begin(), file.end())), resolved);
}

bool IsInRoots(std::span<const std::filesystem::path> roots, const std::filesystem::path& path)
{
   return std::ranges::any_of(roots, [&](const std::filesystem::path& root) {
      const std::filesystem::path relative = path.lexically_relative(root.lexically_normal());
      return !relative.empty() && *relative.begin() != "..";
   });
}

// FXC makes the source's name absolute with the current directory. The file is included by a one line source instead, so
// every #line and message names it from the Shaders root: only that line's #line carries a machine's path.
std::string GetSource(std::string_view file)
{
   return std::format("#include \"{}\"\n", file);
}

// Defines with an empty name or value are skipped
std::vector<D3D_SHADER_MACRO> GetMacros(std::span<const Define> defines)
{
   std::vector<D3D_SHADER_MACRO> macros;
   for (const Define& define : defines)
   {
      if (!define.name.empty() && !define.value.empty())
         macros.push_back({define.name.c_str(), define.value.c_str()});
   }
   macros.push_back({nullptr, nullptr});
   return macros;
}

std::string GetText(ID3DBlob* blob)
{
   return blob ? std::string(static_cast<const char*>(blob->GetBufferPointer()), strnlen(static_cast<const char*>(blob->GetBufferPointer()), blob->GetBufferSize())) : std::string();
}

std::string GetDxcText(IDxcResult* result, DXC_OUT_KIND kind)
{
   ComPtr<IDxcBlobUtf8> text;
   if (!result || FAILED(result->GetOutput(kind, IID_PPV_ARGS(&text), nullptr)) || !text || !text->GetStringPointer())
      return {};
   return std::string(text->GetStringPointer(), text->GetStringLength());
}

std::wstring ToWide(std::string_view text)
{
   if (text.empty())
      return {};
   const int length = MultiByteToWideChar(CP_UTF8, 0, text.data(), int(text.size()), nullptr, 0);
   if (length <= 0)
      return std::wstring(text.begin(), text.end());
   std::wstring wide(size_t(length), L'\0');
   MultiByteToWideChar(CP_UTF8, 0, text.data(), int(text.size()), wide.data(), length);
   return wide;
}

std::vector<std::wstring> BuildDxcDefineArgs(std::span<const Define> defines)
{
   std::vector<std::wstring> args;
   args.reserve(defines.size() * 2);
   for (const Define& define : defines)
   {
      if (define.name.empty() || define.value.empty())
         continue;
      args.emplace_back(L"-D");
      args.push_back(ToWide(std::format("{}={}", define.name, define.value)));
   }
   return args;
}

Preprocessed PreprocessDxc(std::span<const std::filesystem::path> roots, std::string_view file, std::span<const Define> defines)
{
   const DxcLibrary& dxc = GetDxc();
   if (!dxc.create_instance)
      return {{}, "dxcompiler.dll isn't loaded", true};
   ComPtr<IDxcUtils> utils;
   ComPtr<IDxcCompiler3> compiler;
   if (FAILED(dxc.create_instance(CLSID_DxcUtils, IID_PPV_ARGS(&utils))) || FAILED(dxc.create_instance(CLSID_DxcCompiler, IID_PPV_ARGS(&compiler))))
      return {{}, "DXC interfaces couldn't be created", true};
   const std::string source = GetSource(file);
   const DxcBuffer buffer = {.Ptr = source.data(), .Size = source.size(), .Encoding = DXC_CP_UTF8};
   std::vector<std::wstring> storage = BuildDxcDefineArgs(defines);
   storage.emplace_back(L"-P");
   storage.emplace_back(L"-HV");
   storage.emplace_back(L"2018");
   std::vector<LPCWSTR> args;
   args.reserve(storage.size());
   for (const std::wstring& arg : storage)
      args.push_back(arg.c_str());
   DxcInclude include(utils.Get(), roots);
   ComPtr<IDxcResult> result;
   const HRESULT call_hr = compiler->Compile(&buffer, args.data(), UINT32(args.size()), &include, IID_PPV_ARGS(&result));
   if (FAILED(call_hr) || !result)
      return {{}, std::format("DXC preprocess failed (0x{:08X})", uint32_t(call_hr)), true};
   HRESULT status = E_FAIL;
   result->GetStatus(&status);
   return {GetDxcText(result.Get(), DXC_OUT_HLSL), GetDxcText(result.Get(), DXC_OUT_ERRORS), FAILED(status), std::move(include.dependencies)};
}

Compiled CompileDxc(std::span<const std::filesystem::path> roots, std::string_view file, std::span<const Define> defines, std::string_view target,
   std::string_view entry)
{
   const DxcLibrary& dxc = GetDxc();
   if (!dxc.create_instance)
      return {{}, "dxcompiler.dll isn't loaded", true};
   ComPtr<IDxcUtils> utils;
   ComPtr<IDxcCompiler3> compiler;
   if (FAILED(dxc.create_instance(CLSID_DxcUtils, IID_PPV_ARGS(&utils))) || FAILED(dxc.create_instance(CLSID_DxcCompiler, IID_PPV_ARGS(&compiler))))
      return {{}, "DXC interfaces couldn't be created", true};
   const std::string source = GetSource(file);
   const DxcBuffer buffer = {.Ptr = source.data(), .Size = source.size(), .Encoding = DXC_CP_UTF8};
   std::vector<std::wstring> storage = BuildDxcDefineArgs(defines);
   storage.emplace_back(L"-T");
   storage.push_back(ToWide(target));
   if (!target.starts_with("lib_") && !entry.empty())
   {
      storage.emplace_back(L"-E");
      storage.push_back(ToWide(entry));
   }
   storage.emplace_back(L"-HV");
   storage.emplace_back(L"2018");
   storage.emplace_back(L"-O3");
   storage.emplace_back(L"-Qstrip_debug");
   std::vector<LPCWSTR> args;
   args.reserve(storage.size());
   for (const std::wstring& arg : storage)
      args.push_back(arg.c_str());
   DxcInclude include(utils.Get(), roots);
   ComPtr<IDxcResult> result;
   const HRESULT call_hr = compiler->Compile(&buffer, args.data(), UINT32(args.size()), &include, IID_PPV_ARGS(&result));
   if (FAILED(call_hr) || !result)
      return {{}, std::format("DXC compile failed (0x{:08X})", uint32_t(call_hr)), true};
   HRESULT status = E_FAIL;
   result->GetStatus(&status);
   Compiled compiled = {{}, GetDxcText(result.Get(), DXC_OUT_ERRORS), FAILED(status)};
   if (!compiled.failed)
   {
      ComPtr<IDxcBlob> object;
      if (SUCCEEDED(result->GetOutput(DXC_OUT_OBJECT, IID_PPV_ARGS(&object), nullptr)) && object && object->GetBufferPointer() && object->GetBufferSize() != 0)
      {
         const auto* bytes = static_cast<const uint8_t*>(object->GetBufferPointer());
         compiled.bytecode.assign(bytes, bytes + object->GetBufferSize());
      }
      else
         compiled.failed = true;
   }
   if (!compiled.failed && !IsSignedDxil(compiled.bytecode))
   {
      if (std::expected<Bytecode, std::string> signed_dxil = SignDxil(compiled.bytecode))
      {
         compiled.bytecode = std::move(*signed_dxil);
      }
      else
      {
         compiled.failed = true;
         compiled.bytecode.clear();
         if (!compiled.messages.empty() && !compiled.messages.ends_with('\n'))
            compiled.messages += '\n';
         compiled.messages += signed_dxil.error();
         static std::once_flag warned_unsigned;
         std::call_once(warned_unsigned, [] {
            Notifications::Post(Notifications::Kind::Warning, "Shaders: DXIL compilation requires dxil.dll beside dxcompiler.dll to sign shaders.");
         });
      }
   }
   if (compiled.failed && compiled.messages.empty())
      compiled.messages = std::format("DXC compile failed (0x{:08X})", uint32_t(status));
   return compiled;
}

#if DEVELOPMENT
Variable::Kind GetKind(D3D_SHADER_VARIABLE_TYPE type)
{
   switch (type)
   {
   case D3D_SVT_FLOAT: return Variable::Kind::Float;
   case D3D_SVT_INT: return Variable::Kind::Int;
   case D3D_SVT_UINT: return Variable::Kind::Uint;
   case D3D_SVT_BOOL: return Variable::Kind::Bool;
   default: return Variable::Kind::Other;
   }
}

// A variable of `type` at `offset`, or its members for a struct (an array of structs stays one raw variable)
template <typename TypeDesc, typename ReflectionType>
void AddVariables(ReflectionType* type, const std::string& name, uint32_t offset, uint32_t size, std::vector<Variable>& variables)
{
   TypeDesc desc = {};
   if (!type || FAILED(type->GetDesc(&desc)))
      return;
   if (desc.Class == D3D_SVC_STRUCT && desc.Elements == 0)
   {
      for (UINT i = 0; i < desc.Members; i++)
      {
         ReflectionType* member = type->GetMemberTypeByIndex(i);
         TypeDesc member_desc = {};
         if (!member || FAILED(member->GetDesc(&member_desc)))
            continue;
         // The member's size isn't given: until the next member, or the struct's end
         uint32_t member_size = size - member_desc.Offset;
         if (i + 1 < desc.Members)
         {
            TypeDesc next_desc = {};
            if (ReflectionType* next = type->GetMemberTypeByIndex(i + 1); next && SUCCEEDED(next->GetDesc(&next_desc)))
               member_size = next_desc.Offset - member_desc.Offset;
         }
         AddVariables<TypeDesc>(member, std::format("{}.{}", name, type->GetMemberTypeName(i)), offset + member_desc.Offset, member_size, variables);
      }
      return;
   }
   const bool numeric = desc.Class == D3D_SVC_SCALAR || desc.Class == D3D_SVC_VECTOR || desc.Class == D3D_SVC_MATRIX_ROWS || desc.Class == D3D_SVC_MATRIX_COLUMNS;
   variables.push_back({
      .name = name,
      .type = desc.Name ? desc.Name : "",
      .offset = offset,
      .size = size,
      .kind = numeric ? GetKind(desc.Type) : Variable::Kind::Other,
      .rows = desc.Rows,
      .columns = desc.Columns,
      .elements = desc.Elements,
      .column_major = desc.Class == D3D_SVC_MATRIX_COLUMNS,
   });
}

std::vector<ConstantBuffer> ReflectDxilConstantBuffers(std::span<const uint8_t> bytecode)
{
   std::vector<ConstantBuffer> buffers;
   const DxcLibrary& dxc = GetDxc();
   if (!dxc.create_instance)
      return buffers;
   ComPtr<IDxcUtils> utils;
   if (FAILED(dxc.create_instance(CLSID_DxcUtils, IID_PPV_ARGS(&utils))))
      return buffers;
   const DxcBuffer container = {.Ptr = bytecode.data(), .Size = bytecode.size(), .Encoding = 0};
   ComPtr<ID3D12ShaderReflection> reflector;
   if (FAILED(utils->CreateReflection(&container, IID_PPV_ARGS(&reflector))))
      return buffers;
   D3D12_SHADER_DESC desc = {};
   if (FAILED(reflector->GetDesc(&desc)))
      return buffers;
   for (UINT i = 0; i < desc.ConstantBuffers; i++)
   {
      ID3D12ShaderReflectionConstantBuffer* buffer = reflector->GetConstantBufferByIndex(i);
      D3D12_SHADER_BUFFER_DESC buffer_desc = {};
      D3D12_SHADER_INPUT_BIND_DESC binding = {};
      if (!buffer || FAILED(buffer->GetDesc(&buffer_desc)) || buffer_desc.Type != D3D_CT_CBUFFER ||
         FAILED(reflector->GetResourceBindingDescByName(buffer_desc.Name, &binding)))
         continue;
      ConstantBuffer& reflected = buffers.emplace_back(buffer_desc.Name, binding.BindPoint, buffer_desc.Size);
      for (UINT j = 0; j < buffer_desc.Variables; j++)
      {
         ID3D12ShaderReflectionVariable* variable = buffer->GetVariableByIndex(j);
         D3D12_SHADER_VARIABLE_DESC variable_desc = {};
         if (variable && SUCCEEDED(variable->GetDesc(&variable_desc)))
            AddVariables<D3D12_SHADER_TYPE_DESC>(variable->GetType(), variable_desc.Name, variable_desc.StartOffset, variable_desc.Size, reflected.variables);
      }
   }
   return buffers;
}
#endif

} // namespace

bool IsDxilTarget(std::string_view target)
{
   const size_t separator = target.find('_');
   return separator != std::string_view::npos && target.substr(separator + 1).starts_with('6');
}

bool IsSignedDxil(std::span<const uint8_t> bytecode)
{
   if (bytecode.size() < 20 || std::memcmp(bytecode.data(), "DXBC", 4) != 0)
      return false;
   for (size_t i = 4; i < 20; i++)
   {
      if (bytecode[i] != 0)
         return true;
   }
   return false;
}

std::expected<Bytecode, std::string> SignDxil(std::span<const uint8_t> bytecode)
{
   if (bytecode.empty())
      return std::unexpected("DXIL bytecode is empty");
   if (IsSignedDxil(bytecode))
      return Bytecode(bytecode.begin(), bytecode.end());
   const DxcLibrary& dxc = GetDxc();
   if (!dxc.create_validator_instance)
      return std::unexpected("DXIL output is unsigned because dxil.dll was not found beside dxcompiler.dll");
   ComPtr<IDxcValidator> validator;
   if (FAILED(dxc.create_validator_instance(CLSID_DxcValidator, IID_PPV_ARGS(&validator))) || !validator)
      return std::unexpected("dxil.dll failed to create IDxcValidator");
   Bytecode signed_bytes(bytecode.begin(), bytecode.end());
   WritableDxcBlob blob(signed_bytes);
   ComPtr<IDxcOperationResult> result;
   const HRESULT call_hr = validator->Validate(&blob, DxcValidatorFlags_InPlaceEdit, &result);
   if (FAILED(call_hr) || !result)
      return std::unexpected(std::format("DXIL validation failed (0x{:08X})", uint32_t(call_hr)));
   HRESULT status = E_FAIL;
   result->GetStatus(&status);
   if (FAILED(status))
   {
      ComPtr<IDxcBlobEncoding> error_blob;
      std::string message;
      if (SUCCEEDED(result->GetErrorBuffer(&error_blob)) && error_blob && error_blob->GetBufferPointer())
         message.assign(static_cast<const char*>(error_blob->GetBufferPointer()),
            strnlen(static_cast<const char*>(error_blob->GetBufferPointer()), error_blob->GetBufferSize()));
      return std::unexpected(message.empty() ? std::format("DXIL validation failed (0x{:08X})", uint32_t(status)) : message);
   }
   if (!IsSignedDxil(signed_bytes))
      return std::unexpected("DXIL validation succeeded without writing a container hash");
   return signed_bytes;
}

DxcStatus GetDxcStatus()
{
   return GetDxc().status;
}

Preprocessed Preprocess(std::span<const std::filesystem::path> roots, std::string_view file, std::span<const Define> defines, std::string_view target)
{
   if (IsDxilTarget(target))
      return PreprocessDxc(roots, file, defines);
   const Library& fxc = GetLibrary();
   if (!fxc.preprocess)
      return {{}, "D3DCompiler_47.dll isn't loaded", true};
   const std::string source = GetSource(file);
   const std::string name(file);
   const std::vector<D3D_SHADER_MACRO> macros = GetMacros(defines);
   Include include(roots);
   ComPtr<ID3DBlob> text;
   ComPtr<ID3DBlob> messages;
   const HRESULT result = fxc.preprocess(source.data(), source.size(), name.c_str(), macros.data(), &include, &text, &messages);
   return {GetText(text.Get()), GetText(messages.Get()), FAILED(result), std::move(include.dependencies)};
}

Compiled Compile(std::span<const std::filesystem::path> roots, std::string_view file, std::span<const Define> defines, std::string_view target,
   std::string_view entry)
{
   if (IsDxilTarget(target))
      return CompileDxc(roots, file, defines, target, entry);
   const Library& fxc = GetLibrary();
   if (!fxc.compile)
      return {{}, "D3DCompiler_47.dll isn't loaded", true};
   // Optimization level 0 on purpose (another level changes every shader's bytecode), and backwards compatibility for shader model 3 and older
   UINT flags = D3DCOMPILE_OPTIMIZATION_LEVEL0;
   if (target.size() > 3 && target[3] <= '3')
      flags |= D3DCOMPILE_ENABLE_BACKWARDS_COMPATIBILITY;
   const std::string source = GetSource(file);
   const std::string name(file);
   const std::string entry_name(entry);
   const std::string target_name(target);
   const std::vector<D3D_SHADER_MACRO> macros = GetMacros(defines);
   Include include(roots);
   ComPtr<ID3DBlob> code;
   ComPtr<ID3DBlob> messages;
   const HRESULT result =
      fxc.compile(source.data(), source.size(), name.c_str(), macros.data(), &include, entry_name.c_str(), target_name.c_str(), flags, 0, &code, &messages);
   Compiled compiled = {{}, GetText(messages.Get()), FAILED(result) || !code};
   if (!compiled.failed)
   {
      const auto* bytes = static_cast<const uint8_t*>(code->GetBufferPointer());
      compiled.bytecode.assign(bytes, bytes + code->GetBufferSize());
   }
   else if (compiled.messages.empty())
   {
      compiled.messages = std::format("D3DCompile failed (0x{:08X})", uint32_t(result));
   }
   return compiled;
}

bool Reflect(std::span<const uint8_t> bytecode, REFIID iid, void** reflector)
{
   const Library& fxc = GetLibrary();
   return fxc.reflect && SUCCEEDED(fxc.reflect(bytecode.data(), bytecode.size(), iid, reflector));
}

bool ReflectDxil(std::span<const uint8_t> bytecode, REFIID iid, void** reflector)
{
   const DxcLibrary& dxc = GetDxc();
   if (!dxc.create_instance || bytecode.empty())
      return false;
   ComPtr<IDxcUtils> utils;
   if (FAILED(dxc.create_instance(CLSID_DxcUtils, IID_PPV_ARGS(&utils))) || !utils)
      return false;
   const DxcBuffer container = {.Ptr = bytecode.data(), .Size = bytecode.size(), .Encoding = 0};
   return SUCCEEDED(utils->CreateReflection(&container, iid, reflector));
}

std::optional<std::string> Disassemble(std::span<const uint8_t> bytecode)
{
   if (bytecode.empty())
      return std::nullopt;
   if (Container::HasChunk(bytecode, "DXIL"))
   {
      const DxcLibrary& dxc = GetDxc();
      if (!dxc.create_instance)
         return std::nullopt;
      ComPtr<IDxcCompiler3> compiler;
      if (FAILED(dxc.create_instance(CLSID_DxcCompiler, IID_PPV_ARGS(&compiler))))
         return std::nullopt;
      const DxcBuffer buffer = {.Ptr = bytecode.data(), .Size = bytecode.size(), .Encoding = 0};
      ComPtr<IDxcResult> result;
      if (FAILED(compiler->Disassemble(&buffer, IID_PPV_ARGS(&result))) || !result)
         return std::nullopt;
      ComPtr<IDxcBlobUtf8> text;
      if (FAILED(result->GetOutput(DXC_OUT_DISASSEMBLY, IID_PPV_ARGS(&text), nullptr)) || !text || !text->GetStringPointer())
         return std::nullopt;
      return std::string(text->GetStringPointer(), text->GetStringLength());
   }
   const Library& fxc = GetLibrary();
   ComPtr<ID3DBlob> text;
   if (!fxc.disassemble ||
      FAILED(fxc.disassemble(bytecode.data(), bytecode.size(),
         D3D_DISASM_ENABLE_DEFAULT_VALUE_PRINTS | D3D_DISASM_ENABLE_INSTRUCTION_NUMBERING | D3D_DISASM_ENABLE_INSTRUCTION_OFFSET, nullptr, &text)))
      return std::nullopt;
   return GetText(text.Get());
}

std::vector<Binding> ReflectConstantBufferBindings(std::span<const uint8_t> bytecode)
{
   std::vector<Binding> bindings;
   if (Container::HasChunk(bytecode, "DXIL"))
   {
      ComPtr<ID3D12ShaderReflection> reflector;
      D3D12_SHADER_DESC desc = {};
      if (!ReflectDxil(bytecode, IID_PPV_ARGS(&reflector)) || FAILED(reflector->GetDesc(&desc)))
         return bindings;
      for (UINT i = 0; i < desc.BoundResources; i++)
      {
         D3D12_SHADER_INPUT_BIND_DESC binding = {};
         if (SUCCEEDED(reflector->GetResourceBindingDesc(i, &binding)) && binding.Type == D3D_SIT_CBUFFER && binding.Name)
            bindings.push_back({binding.Name, binding.BindPoint, binding.Space});
      }
      return bindings;
   }
   ComPtr<ID3D11ShaderReflection> reflector;
   D3D11_SHADER_DESC desc = {};
   if (!Reflect(bytecode, __uuidof(ID3D11ShaderReflection), &reflector) || FAILED(reflector->GetDesc(&desc)))
      return bindings;
   for (UINT i = 0; i < desc.BoundResources; i++)
   {
      D3D11_SHADER_INPUT_BIND_DESC binding = {};
      if (SUCCEEDED(reflector->GetResourceBindingDesc(i, &binding)) && binding.Type == D3D_SIT_CBUFFER && binding.Name)
         bindings.push_back({binding.Name, binding.BindPoint, 0});
   }
   return bindings;
}

std::vector<Binding> ReflectTextureBindings(std::span<const uint8_t> bytecode)
{
   std::vector<Binding> bindings;
   if (Container::HasChunk(bytecode, "DXIL"))
   {
      ComPtr<ID3D12ShaderReflection> reflector;
      D3D12_SHADER_DESC desc = {};
      if (!ReflectDxil(bytecode, IID_PPV_ARGS(&reflector)) || FAILED(reflector->GetDesc(&desc)))
         return bindings;
      for (UINT i = 0; i < desc.BoundResources; i++)
      {
         D3D12_SHADER_INPUT_BIND_DESC binding = {};
         if (SUCCEEDED(reflector->GetResourceBindingDesc(i, &binding)) && binding.Type == D3D_SIT_TEXTURE && binding.Name)
            bindings.push_back({binding.Name, binding.BindPoint, binding.Space});
      }
      return bindings;
   }
   ComPtr<ID3D11ShaderReflection> reflector;
   D3D11_SHADER_DESC desc = {};
   if (!Reflect(bytecode, __uuidof(ID3D11ShaderReflection), &reflector) || FAILED(reflector->GetDesc(&desc)))
      return bindings;
   for (UINT i = 0; i < desc.BoundResources; i++)
   {
      D3D11_SHADER_INPUT_BIND_DESC binding = {};
      if (SUCCEEDED(reflector->GetResourceBindingDesc(i, &binding)) && binding.Type == D3D_SIT_TEXTURE && binding.Name)
         bindings.push_back({binding.Name, binding.BindPoint, 0});
   }
   return bindings;
}

#if DEVELOPMENT
std::vector<ConstantBuffer> ReflectConstantBuffers(std::span<const uint8_t> bytecode)
{
   if (Container::HasChunk(bytecode, "DXIL"))
      return ReflectDxilConstantBuffers(bytecode);
   std::vector<ConstantBuffer> buffers;
   ComPtr<ID3D11ShaderReflection> reflector;
   D3D11_SHADER_DESC desc = {};
   if (!Reflect(bytecode, __uuidof(ID3D11ShaderReflection), &reflector) || FAILED(reflector->GetDesc(&desc)))
      return buffers;
   for (UINT i = 0; i < desc.ConstantBuffers; i++)
   {
      ID3D11ShaderReflectionConstantBuffer* buffer = reflector->GetConstantBufferByIndex(i);
      D3D11_SHADER_BUFFER_DESC buffer_desc = {};
      D3D11_SHADER_INPUT_BIND_DESC binding = {};
      if (!buffer || FAILED(buffer->GetDesc(&buffer_desc)) || buffer_desc.Type != D3D_CT_CBUFFER ||
         FAILED(reflector->GetResourceBindingDescByName(buffer_desc.Name, &binding)))
         continue;
      ConstantBuffer& reflected = buffers.emplace_back(buffer_desc.Name, binding.BindPoint, buffer_desc.Size);
      for (UINT j = 0; j < buffer_desc.Variables; j++)
      {
         ID3D11ShaderReflectionVariable* variable = buffer->GetVariableByIndex(j);
         D3D11_SHADER_VARIABLE_DESC variable_desc = {};
         if (variable && SUCCEEDED(variable->GetDesc(&variable_desc)))
            AddVariables<D3D11_SHADER_TYPE_DESC>(variable->GetType(), variable_desc.Name, variable_desc.StartOffset, variable_desc.Size, reflected.variables);
      }
   }
   return buffers;
}
#endif
} // namespace Compiler
} // namespace Shaders
} // namespace Luma
