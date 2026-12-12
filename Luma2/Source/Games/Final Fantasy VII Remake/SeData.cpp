#include "SeData.hpp"

#include <Windows.h>

#include <algorithm>
#include <array>
#include <cfloat>
#include <cmath>
#include <cstring>
#include <format>
#include <functional>
#include <unordered_map>
#include <unordered_set>

#include "Log/Log.hpp"

namespace FF7R {
namespace SeData {
namespace {
// Verified FF7R Steam (ff7remake_.exe) RVAs
constexpr uintptr_t RVA_FNAME_GET_ENTRY = 0x1CE88E0;    // FName::GetDisplayNameEntry(const uint32_t*)
constexpr uintptr_t RVA_FNAME_PARSE_NUMBER = 0x1CEFDB0; // strips a trailing "_N" from an ANSI name view, returns N+1 (0 = none)
constexpr uintptr_t RVA_FNAME_INIT = 0x1CE8460;         // FName::Init(FName* out, view*, EFindName, number)
constexpr uintptr_t RVA_FMEMORY_FREE = 0x16C0370;       // FMemory::Free(void*)
constexpr uintptr_t RVA_DT_GET_ROW_KEYS = 0x0B61F40;    // collect all row keys of a UEndDataTable*[3]
constexpr uintptr_t RVA_GAME_MANAGER = 0x57E99D0;       // SE game manager singleton (qword)
constexpr uintptr_t RVA_PARTY_MANAGER = 0x0657AC0;      // returns the party manager singleton
constexpr uintptr_t RVA_PARTY_GET_ACTOR = 0x15F1CE0;    // (party_mgr, 0) -> controlled player character
constexpr uintptr_t RVA_OBJECT_ID = 0x113E030;          // (object_world, FName*, 0) -> object id
constexpr uintptr_t RVA_OBJECT_TRANSFORM = 0x1142900;   // (object_world, FTransform* out, id, 0, bool* found)
constexpr uintptr_t RVA_IS_STORY_FLAG = 0xB05060;       // bool(const FName*): the StoryFlag row's bit in the save (BP IsStoryFlag)

constexpr uintptr_t OFF_GM_LOCATION = 0x78;         // FName of the active Location (story step)
constexpr uintptr_t OFF_GM_OBJECT_WORLD = 0x138;    // object world (also used by the object-world tick 0x1411563C0)
constexpr uintptr_t OFF_UOBJECT_OUTER = 0x20;
constexpr uintptr_t OFF_ACTOR_ROOT_COMPONENT = 0x160;
constexpr uintptr_t OFF_SCENE_COMPONENT_LOCATION = 0x1B0; // ComponentToWorld translation
constexpr uintptr_t OFF_ULEVEL_ACTORS = 0xA0;             // actor array offset inside ULevel
constexpr uintptr_t OFF_DT_FIND_ROW_VTABLE = 592;         // UEndDataTable::FindRow(FName)
// EnvironmentSetWrapper registry array; 0x141662800 resolves a requested set name through it (row +8 =
// EnvironmentSetId) before EnvironmentSet. Its keys ("SLU5A_EnvSet_..._Day") don't share a prefix to find it by.
constexpr uintptr_t RVA_ENVSET_WRAPPER_ARRAY = 0x5840A70;
constexpr int32_t OFF_WRAPPER_ENVSET_ID = 0x8;
constexpr int32_t MAX_FSTRING_LEN = 512;

constexpr uint32_t TABLE_ARRAYS[] = {
#include "SeDataTableArrays.inl"
};

struct FNameView
{
   const char* data = nullptr;
   int32_t len = 0;
   uint8_t is_wide = 0;
   uint8_t pad[3] = {};
};

using GetDisplayNameEntryFn = const uint16_t*(__fastcall*)(const uint32_t*);
using FNameParseNumberFn = uint32_t(__fastcall*)(const char*, int32_t*);
using FNameInitFn = void*(__fastcall*)(FNameKey*, FNameView*, int32_t, uint32_t);
using FMemoryFreeFn = void(__fastcall*)(void*);
using GetRowKeysFn = void(__fastcall*)(void*, void*);
using FindRowFn = uintptr_t(__fastcall*)(uintptr_t, FNameKey);
using PartyManagerFn = uintptr_t(__fastcall*)();
using PartyGetActorFn = uintptr_t(__fastcall*)(uintptr_t, uint64_t, uint64_t, uint64_t);
using ObjectIdFn = uint32_t(__fastcall*)(uintptr_t, const FNameKey*, int32_t);
using ObjectTransformFn = uint64_t(__fastcall*)(uintptr_t, void*, uint32_t, uint64_t, uint8_t*);
using IsStoryFlagFn = uint8_t(__fastcall*)(const FNameKey*);

struct RawArray
{
   uintptr_t data = 0;
   int32_t num = 0;
   int32_t max = 0;
};

uintptr_t g_base = 0;
uintptr_t g_image_size = 0;
GetDisplayNameEntryFn g_get_name_entry = nullptr;
FNameParseNumberFn g_parse_number = nullptr;
FNameInitFn g_name_init = nullptr;
FMemoryFreeFn g_free = nullptr;
GetRowKeysFn g_get_row_keys = nullptr;

struct TableState
{
   uintptr_t array = 0; // UEndDataTable*[3]
   std::vector<FNameKey> keys;
   std::unordered_set<FNameKey> key_set;
};
std::array<TableState, size_t(Table::Count)> g_tables;
std::array<int32_t, size_t(Field::Count)> g_offsets;
std::array<size_t, size_t(Table::Count)> g_candidate_counts = {};
std::array<bool, size_t(Field::Count)> g_string_field = {}; // FString in the row (SE stores some row references as text)
std::unordered_map<std::string, FNameKey> g_find_cache;      // FString -> existing FName (game thread)
bool g_level_bounds_broken = false;

constexpr const char* TABLE_NAMES[] = {
   "EnvironmentSet", "EnvironmentSetWrapper", "PlannerLevelSet", "ObjectEnvironmentSet", "StateChange", "Location", "ObjectActor", "CharaPopPack",
   "CharaPopAsset", "StateCondition",
};
constexpr const char* FIELD_NAMES[] = {
   "EnvAdditional", "EnvUnvisible", "EnvLevels", "WrapEnvironmentSet", "PlvLevels", "OesPlacement", "OesStart", "OesPlvStart", "ScSwapCondNot", "ScSwapCond", "ScSwap", "ScNext", "ScStatus",
   "LocEntries", "LocChildren", "LocNext", "ActorCharaSpec", "PopPackAssets", "PopAssetPhysBytes", "CondStartBracket", "CondTargetType",
   "CondTarget", "CondOperator", "CondRightType", "CondValue", "CondEndBracket", "CondLogic",
};
static_assert(std::size(TABLE_NAMES) == size_t(Table::Count));
static_assert(std::size(FIELD_NAMES) == size_t(Field::Count));

// ---- SEH-safe primitives ----

// No objects with destructors inside __try.

bool CopySafe(void* dst, uintptr_t src, size_t size)
{
   if (src < 0x10000)
      return false;
   __try
   {
      std::memcpy(dst, reinterpret_cast<const void*>(src), size);
      return true;
   }
   __except (EXCEPTION_EXECUTE_HANDLER)
   {
      return false;
   }
}

template <typename T>
T Read(uintptr_t addr)
{
   T value{};
   if (!CopySafe(&value, addr, sizeof(T)))
      return T{};
   return value;
}

bool ReadArray(uintptr_t addr, RawArray& out)
{
   return CopySafe(&out, addr, sizeof(RawArray));
}

bool IsImagePointer(uintptr_t p)
{
   return p >= g_base && p < g_base + g_image_size;
}

size_t CopyNameRaw(uint32_t index, char* out, size_t cap)
{
   if (!g_get_name_entry || index == 0 || cap < 2)
      return 0;
   __try
   {
      const uint16_t* entry = g_get_name_entry(&index);
      if (!entry)
         return 0;
      const uint16_t header = *entry;
      uint32_t len = header >> 6;
      if (len == 0)
         return 0;
      len = std::min<uint32_t>(len, uint32_t(cap - 1));
      if ((header & 1u) == 0)
      {
         std::memcpy(out, entry + 1, len);
      }
      else
      {
         const wchar_t* wide = reinterpret_cast<const wchar_t*>(entry + 1);
         for (uint32_t i = 0; i < len; ++i)
            out[i] = (wide[i] >= 0x20 && wide[i] < 0x7F) ? char(wide[i]) : '?';
      }
      out[len] = '\0';
      return len;
   }
   __except (EXCEPTION_EXECUTE_HANDLER)
   {
      return 0;
   }
}

FNameKey FindNameRaw(const char* text, int32_t len, int32_t find_type = 0 /*FNAME_Find*/)
{
   if (!g_parse_number || !g_name_init || len <= 0 || len >= 1024)
      return 0;
   __try
   {
      FNameView view{text, len, 0};
      const uint32_t number = g_parse_number(text, &view.len);
      if (view.len <= 0)
         return 0;
      FNameKey out = 0;
      g_name_init(&out, &view, find_type, number);
      return out;
   }
   __except (EXCEPTION_EXECUTE_HANDLER)
   {
      return 0;
   }
}

bool GetRowKeysRaw(uintptr_t array, RawArray& out)
{
   out = {};
   if (!g_get_row_keys)
      return false;
   __try
   {
      g_get_row_keys(reinterpret_cast<void*>(array), &out);
      return out.data != 0 && out.num > 0;
   }
   __except (EXCEPTION_EXECUTE_HANDLER)
   {
      out = {};
      return false;
   }
}

void FreeRaw(uintptr_t p)
{
   if (!g_free || p == 0)
      return;
   __try
   {
      g_free(reinterpret_cast<void*>(p));
   }
   __except (EXCEPTION_EXECUTE_HANDLER)
   {
   }
}

uintptr_t FindRowRaw(uintptr_t table_object, FNameKey key)
{
   __try
   {
      const uintptr_t vtable = *reinterpret_cast<const uintptr_t*>(table_object);
      const auto fn = *reinterpret_cast<const FindRowFn*>(vtable + OFF_DT_FIND_ROW_VTABLE);
      return fn ? fn(table_object, key) : 0;
   }
   __except (EXCEPTION_EXECUTE_HANDLER)
   {
      return 0;
   }
}

bool PlayerPositionRaw(float* out)
{
   __try
   {
      const uintptr_t party = reinterpret_cast<PartyManagerFn>(g_base + RVA_PARTY_MANAGER)();
      if (party < 0x10000)
         return false;
      const uintptr_t actor = reinterpret_cast<PartyGetActorFn>(g_base + RVA_PARTY_GET_ACTOR)(party, 0, 0, 0);
      if (actor < 0x10000)
         return false;
      const uintptr_t root = *reinterpret_cast<const uintptr_t*>(actor + OFF_ACTOR_ROOT_COMPONENT);
      if (root < 0x10000)
         return false;
      std::memcpy(out, reinterpret_cast<const void*>(root + OFF_SCENE_COMPONENT_LOCATION), sizeof(float) * 3);
      return true;
   }
   __except (EXCEPTION_EXECUTE_HANDLER)
   {
      return false;
   }
}

// 0 / 1, or -1 when the call faults.
int32_t IsStoryFlagRaw(FNameKey flag)
{
   __try
   {
      return reinterpret_cast<IsStoryFlagFn>(g_base + RVA_IS_STORY_FLAG)(&flag) ? 1 : 0;
   }
   __except (EXCEPTION_EXECUTE_HANDLER)
   {
      return -1;
   }
}

bool ObjectPositionRaw(uintptr_t world, FNameKey object, float* out)
{
   __try
   {
      const uint32_t id = reinterpret_cast<ObjectIdFn>(g_base + RVA_OBJECT_ID)(world, &object, 0);
      if (id == 0)
         return false;
      alignas(16) uint8_t transform[0x60] = {};
      uint8_t found = 0;
      reinterpret_cast<ObjectTransformFn>(g_base + RVA_OBJECT_TRANSFORM)(world, transform, id, 0, &found);
      if (!found)
         return false;
      std::memcpy(out, transform + 0x10, sizeof(float) * 3);
      return true;
   }
   __except (EXCEPTION_EXECUTE_HANDLER)
   {
      return false;
   }
}

// ---- Name helpers ----


std::unordered_map<FNameKey, std::string> g_name_cache; // only used during Refresh()

const std::string& CachedString(FNameKey key)
{
   auto [it, inserted] = g_name_cache.try_emplace(key);
   if (inserted)
      it->second = ToString(key);
   return it->second;
}

bool StartsWith(std::string_view s, std::string_view prefix)
{
   return s.size() >= prefix.size() && s.substr(0, prefix.size()) == prefix;
}

bool IsDigit(char c)
{
   return c >= '0' && c <= '9';
}
bool IsUpper(char c)
{
   return c >= 'A' && c <= 'Z';
}

// "080-SLU5B", "080-SLU5B_20"
bool LooksLikeLocation(std::string_view s)
{
   if (s.size() < 9 || !IsDigit(s[0]) || !IsDigit(s[1]) || !IsDigit(s[2]) || s[3] != '-')
      return false;
   for (size_t i = 4; i < 9; ++i)
   {
      if (!IsUpper(s[i]) && !IsDigit(s[i]))
         return false;
   }
   return s.size() == 9 || s[9] == '_';
}

// "NP0002_00_Jessie_Standard", "EB0000_00_GuardScorpion_Standard"
bool LooksLikeCharaSpecId(std::string_view s)
{
   if (s.size() < 10 || !IsUpper(s[0]) || !IsUpper(s[1]))
      return false;
   for (size_t i = 2; i < 6; ++i)
   {
      if (!IsDigit(s[i]))
         return false;
   }
   return s[6] == '_' && IsDigit(s[7]) && IsDigit(s[8]) && s[9] == '_';
}

bool LooksLikePopAsset(std::string_view s)
{
   return StartsWith(s, "Character_") || StartsWith(s, "Motion_") || StartsWith(s, "Sound_") || StartsWith(s, "Effect_") ||
          StartsWith(s, "Weapon_");
}

// ---- Layout discovery ----


using KeyPred = std::function<bool(FNameKey)>;

std::vector<uintptr_t> SampleRows(Table table, size_t max_rows)
{
   std::vector<uintptr_t> rows;
   const auto& keys = g_tables[size_t(table)].keys;
   const size_t step = std::max<size_t>(1, keys.size() / std::max<size_t>(1, max_rows));
   for (size_t i = 0; i < keys.size() && rows.size() < max_rows; i += step)
   {
      if (const uintptr_t row = FindRow(table, keys[i]))
         rows.push_back(row);
   }
   return rows;
}

// Finds the lowest offset in [lo, hi) holding a well-formed TArray<FName> in every sampled row whose elements
// satisfy `pred` (fraction `min_frac`, at least `min_rows` non-empty rows). Returns -1 when none qualifies.
int32_t DiscoverNameArray(const std::vector<uintptr_t>& rows, int32_t lo, int32_t hi, const KeyPred& pred, double min_frac, int32_t min_rows,
   int32_t skip_offset = -1)
{
   for (int32_t off = lo; off + int32_t(sizeof(RawArray)) <= hi; off += 8)
   {
      if (off == skip_offset)
         continue;
      int32_t non_empty = 0;
      int32_t total = 0;
      int32_t ok = 0;
      bool malformed = false;
      for (uintptr_t row : rows)
      {
         RawArray arr;
         if (!ReadArray(row + off, arr) || arr.num < 0 || arr.num > 8192 || arr.max < arr.num || arr.max > (1 << 20) ||
             (arr.num > 0 && arr.data < 0x10000))
         {
            malformed = true;
            break;
         }
         if (arr.num == 0)
            continue;
         ++non_empty;
         const int32_t sample = std::min(arr.num, 4);
         for (int32_t i = 0; i < sample; ++i)
         {
            const FNameKey key = Read<FNameKey>(arr.data + uintptr_t(i) * sizeof(FNameKey));
            ++total;
            if (key != 0 && pred(key))
               ++ok;
         }
      }
      if (!malformed && non_empty >= min_rows && total > 0 && double(ok) >= min_frac * double(total))
         return off;
   }
   return -1;
}

// Finds the lowest 4-byte aligned offset in [lo, hi) holding an FName that satisfies `pred` in at least
// `min_frac` of the rows where it is not None (and in at least `min_hits` rows).
int32_t DiscoverName(const std::vector<uintptr_t>& rows, int32_t lo, int32_t hi, const KeyPred& pred, double min_frac, int32_t min_hits)
{
   for (int32_t off = lo; off + 8 <= hi; off += 4)
   {
      int32_t set = 0;
      int32_t ok = 0;
      for (uintptr_t row : rows)
      {
         const FNameKey key = Read<FNameKey>(row + off);
         if (key == 0)
            continue;
         ++set;
         if (pred(key))
            ++ok;
      }
      if (ok >= min_hits && double(ok) >= min_frac * double(set))
         return off;
   }
   return -1;
}

int32_t DiscoverPositiveInt(const std::vector<uintptr_t>& rows, int32_t lo, int32_t hi)
{
   for (int32_t off = lo; off + 4 <= hi; off += 4)
   {
      int32_t non_zero = 0;
      bool bad = false;
      for (uintptr_t row : rows)
      {
         const int32_t v = Read<int32_t>(row + off);
         if (v < 0 || v > (1 << 30))
         {
            bad = true;
            break;
         }
         non_zero += v != 0;
      }
      if (!bad && non_zero * 2 >= int32_t(rows.size()) && !rows.empty())
         return off;
   }
   return -1;
}

// Reads an FString (TArray<TCHAR>, null-terminated) as ASCII. False when the memory isn't a plausible FString.
bool ReadFString(uintptr_t addr, std::string& out)
{
   out.clear();
   RawArray arr;
   if (!ReadArray(addr, arr))
      return false;
   if (arr.num == 0)
      return arr.max >= 0 && arr.max <= MAX_FSTRING_LEN * 4;
   if (arr.num < 0 || arr.num > MAX_FSTRING_LEN || arr.max < arr.num || arr.data < 0x10000)
      return false;
   wchar_t buf[MAX_FSTRING_LEN];
   if (!CopySafe(buf, arr.data, size_t(arr.num) * sizeof(wchar_t)) || buf[arr.num - 1] != 0)
      return false;
   out.reserve(size_t(arr.num - 1));
   for (int32_t i = 0; i < arr.num - 1; ++i)
   {
      if (buf[i] < 0x20 || buf[i] >= 0x7F)
         return false;
      out.push_back(char(buf[i]));
   }
   return true;
}

FNameKey FindCached(const std::string& s)
{
   if (s.empty())
      return 0;
   auto [it, inserted] = g_find_cache.try_emplace(s, 0);
   if (inserted)
      it->second = Find(s);
   return it->second;
}

using StringPredFn = std::function<bool(std::string_view)>;

// Like DiscoverName, for FString fields (8-byte aligned).
int32_t DiscoverString(const std::vector<uintptr_t>& rows, int32_t lo, int32_t hi, const StringPredFn& pred, double min_frac, int32_t min_hits)
{
   std::string s;
   for (int32_t off = (lo + 7) & ~7; off + int32_t(sizeof(RawArray)) <= hi; off += 8)
   {
      int32_t set = 0;
      int32_t ok = 0;
      bool malformed = false;
      for (uintptr_t row : rows)
      {
         if (!ReadFString(row + off, s))
         {
            malformed = true;
            break;
         }
         if (s.empty() || s == "None")
            continue;
         ++set;
         ok += pred(s) ? 1 : 0;
      }
      if (!malformed && ok >= min_hits && double(ok) >= min_frac * double(set))
         return off;
   }
   return -1;
}

constexpr int32_t MAX_FSTRING_ARRAY = 256;

// TArray<FString>: every element must be a well-formed FString.
bool ReadFStringArray(uintptr_t addr, std::vector<std::string>& out)
{
   out.clear();
   RawArray arr;
   if (!ReadArray(addr, arr) || arr.num < 0 || arr.num > MAX_FSTRING_ARRAY || arr.max < arr.num)
      return false;
   if (arr.num == 0)
      return true;
   if (arr.data < 0x10000)
      return false;
   out.resize(size_t(arr.num));
   for (int32_t i = 0; i < arr.num; ++i)
   {
      if (!ReadFString(arr.data + uintptr_t(i) * sizeof(RawArray), out[size_t(i)]))
         return false;
   }
   return true;
}

// Like DiscoverNameArray, for TArray<FString> fields: every sampled row must hold a well-formed array, and at least
// `min_frac` of the non-empty elements (and `min_hits` in total) must satisfy `pred`.
int32_t DiscoverStringArray(const std::vector<uintptr_t>& rows, int32_t lo, int32_t hi, const StringPredFn& pred, double min_frac, int32_t min_hits)
{
   std::vector<std::string> strings;
   for (int32_t off = (lo + 7) & ~7; off + int32_t(sizeof(RawArray)) <= hi; off += 8)
   {
      int32_t set = 0;
      int32_t ok = 0;
      bool malformed = false;
      for (uintptr_t row : rows)
      {
         if (!ReadFStringArray(row + off, strings))
         {
            malformed = true;
            break;
         }
         for (const auto& str : strings)
         {
            ++set;
            ok += pred(str) ? 1 : 0;
         }
      }
      if (!malformed && ok >= min_hits && double(ok) >= min_frac * double(set))
         return off;
   }
   return -1;
}

void SetStringOffset(Field field, int32_t off)
{
   g_offsets[size_t(field)] = off;
   g_string_field[size_t(field)] = off >= 0;
}

KeyPred KeyIn(Table table)
{
   return [table](FNameKey key) { return g_tables[size_t(table)].key_set.contains(key); };
}

template <typename F>
KeyPred StringPred(F&& f)
{
   return [f = std::forward<F>(f)](FNameKey key) { return f(std::string_view(CachedString(key))); };
}

double PrefixFraction(const std::vector<FNameKey>& keys, const std::function<bool(std::string_view)>& pred)
{
   const size_t sample = std::min<size_t>(keys.size(), 24);
   if (sample == 0)
      return 0.0;
   size_t ok = 0;
   for (size_t i = 0; i < sample; ++i)
      ok += pred(CachedString(keys[(i * keys.size()) / sample])) ? 1 : 0;
   return double(ok) / double(sample);
}

void SetOffset(Field field, int32_t off)
{
   g_offsets[size_t(field)] = off;
}

bool AdoptTable(Table table, uintptr_t array, std::vector<FNameKey>&& keys)
{
   auto& t = g_tables[size_t(table)];
   if (t.array != 0 && t.keys.size() >= keys.size())
      return false;
   t.array = array;
   t.keys = std::move(keys);
   t.key_set = std::unordered_set<FNameKey>(t.keys.begin(), t.keys.end());
   return true;
}

void ClearTable(Table table)
{
   g_tables[size_t(table)] = TableState{};
}

struct Candidate
{
   uintptr_t array = 0;
   std::vector<FNameKey> keys;
};
using Candidates = std::array<std::vector<Candidate>, size_t(Table::Count)>;

// Adopts the first candidate (largest first) for which `discover` finds the table's fields. Offsets a failed
// attempt set are rolled back. Returns false (table cleared) when none qualifies.
template <typename F>
bool SelectTable(Table table, Candidates& candidates, F&& discover)
{
   auto& list = candidates[size_t(table)];
   std::stable_sort(list.begin(), list.end(), [](const Candidate& a, const Candidate& b) { return a.keys.size() > b.keys.size(); });
   g_candidate_counts[size_t(table)] = list.size();
   const auto saved_offsets = g_offsets;
   const auto saved_string = g_string_field;
   for (const Candidate& c : list)
   {
      ClearTable(table);
      g_offsets = saved_offsets;
      g_string_field = saved_string;
      AdoptTable(table, c.array, std::vector<FNameKey>(c.keys));
      if (discover())
         return true;
   }
   ClearTable(table);
   g_offsets = saved_offsets;
   g_string_field = saved_string;
   return false;
}
} // namespace

bool Init(uintptr_t image_base, uintptr_t image_size)
{
   g_base = image_base;
   g_image_size = image_size;
   g_get_name_entry = reinterpret_cast<GetDisplayNameEntryFn>(g_base + RVA_FNAME_GET_ENTRY);
   g_parse_number = reinterpret_cast<FNameParseNumberFn>(g_base + RVA_FNAME_PARSE_NUMBER);
   g_name_init = reinterpret_cast<FNameInitFn>(g_base + RVA_FNAME_INIT);
   g_free = reinterpret_cast<FMemoryFreeFn>(g_base + RVA_FMEMORY_FREE);
   g_get_row_keys = reinterpret_cast<GetRowKeysFn>(g_base + RVA_DT_GET_ROW_KEYS);
   g_offsets.fill(-1);
   for (uint32_t rva : TABLE_ARRAYS)
   {
      if (rva + 0x18 > image_size)
         return false;
   }
   return true;
}

std::string ToString(FNameKey name)
{
   char buf[1024];
   const size_t n = CopyNameRaw(uint32_t(name & 0xFFFFFFFFu), buf, sizeof(buf));
   if (n == 0)
      return {};
   std::string s(buf, n);
   const uint32_t number = uint32_t(name >> 32);
   if (number != 0)
      s += std::format("_{}", number - 1);
   return s;
}

FNameKey Find(std::string_view name)
{
   char buf[1024];
   if (name.empty() || name.size() >= sizeof(buf))
      return 0;
   std::memcpy(buf, name.data(), name.size());
   buf[name.size()] = '\0';
   return FindNameRaw(buf, int32_t(name.size()));
}

FNameKey FindOrAdd(std::string_view name)
{
   char buf[1024];
   if (name.empty() || name.size() >= sizeof(buf))
      return 0;
   std::memcpy(buf, name.data(), name.size());
   buf[name.size()] = '\0';
   return FindNameRaw(buf, int32_t(name.size()), 1 /*FNAME_Add*/);
}

bool Refresh()
{
   if (!g_base)
      return false;

   for (size_t i = 0; i < size_t(Table::Count); ++i)
      ClearTable(Table(i));
   g_offsets.fill(-1);
   g_string_field.fill(false);
   g_find_cache.clear();
   g_candidate_counts.fill(0);
   g_name_cache.clear();

   // Several registry arrays share a row-name prefix (SE keeps parallel tables keyed by the same rows), so
   // every table is chosen by its row layout, not by its size: the first candidate (largest first) whose
   // fields can be discovered wins.
   std::array<std::vector<Candidate>, size_t(Table::Count)> candidates;
   std::vector<Candidate> envset_family; // "EnvSet_": EnvironmentSet, EnvironmentSetWrapper, Placement

   for (uint32_t rva : TABLE_ARRAYS)
   {
      const uintptr_t array = g_base + rva;
      uintptr_t slots[3] = {};
      if (!CopySafe(slots, array, sizeof(slots)))
         continue;
      bool any = false;
      bool valid = true;
      for (uintptr_t obj : slots)
      {
         if (obj == 0)
            continue;
         if (obj < 0x10000 || !IsImagePointer(Read<uintptr_t>(obj)))
         {
            valid = false;
            break;
         }
         any = true;
      }
      if (!any || !valid)
         continue;

      RawArray raw;
      if (!GetRowKeysRaw(array, raw))
         continue;
      std::vector<FNameKey> keys(size_t(std::clamp(raw.num, 0, 1 << 18)));
      const bool copied = CopySafe(keys.data(), raw.data, keys.size() * sizeof(FNameKey));
      FreeRaw(raw.data);
      if (!copied || keys.empty())
         continue;

      auto starts = [](std::string_view prefix) { return [prefix](std::string_view s) { return StartsWith(s, prefix); }; };
      Candidate c{array, std::move(keys)};
      if (PrefixFraction(c.keys, starts("EnvSet_")) >= 0.8)
         envset_family.push_back(std::move(c));
      else if (PrefixFraction(c.keys, starts("plvSet")) >= 0.8)
         candidates[size_t(Table::PlannerLevelSet)].push_back(std::move(c));
      else if (PrefixFraction(c.keys, starts("obe")) >= 0.8)
         candidates[size_t(Table::ObjectEnvironmentSet)].push_back(std::move(c));
      else if (PrefixFraction(c.keys, starts("scg")) >= 0.8)
         candidates[size_t(Table::StateChange)].push_back(std::move(c));
      else if (PrefixFraction(c.keys, [](std::string_view s) { return StartsWith(s, "sct") || StartsWith(s, "scn"); }) >= 0.8)
         candidates[size_t(Table::StateCondition)].push_back(std::move(c));
      else if (PrefixFraction(c.keys, starts("oba")) >= 0.8)
         candidates[size_t(Table::ObjectActor)].push_back(std::move(c));
      else if (PrefixFraction(c.keys, LooksLikeLocation) >= 0.8)
         candidates[size_t(Table::Location)].push_back(std::move(c));
      else if (PrefixFraction(c.keys, LooksLikePopAsset) >= 0.8)
         candidates[size_t(Table::CharaPopAsset)].push_back(std::move(c));
      else if (PrefixFraction(c.keys, LooksLikeCharaSpecId) >= 0.8)
         candidates[size_t(Table::CharaPopPack)].push_back(std::move(c));
   }
   candidates[size_t(Table::EnvironmentSet)] = std::move(envset_family);
   {
      RawArray raw;
      if (GetRowKeysRaw(g_base + RVA_ENVSET_WRAPPER_ARRAY, raw))
      {
         std::vector<FNameKey> keys(size_t(std::clamp(raw.num, 0, 1 << 18)));
         const bool copied = CopySafe(keys.data(), raw.data, keys.size() * sizeof(FNameKey));
         FreeRaw(raw.data);
         if (copied && !keys.empty())
            candidates[size_t(Table::EnvironmentSetWrapper)].push_back(Candidate{g_base + RVA_ENVSET_WRAPPER_ARRAY, std::move(keys)});
      }
   }

   // EnvironmentSet: rows hold a TArray<FName> of Layout splits, with UnvisibleList (TArray<uint8>) right before it.
   SelectTable(Table::EnvironmentSet, candidates, [] {
      const auto rows = SampleRows(Table::EnvironmentSet, 64);
      const int32_t levels =
         DiscoverNameArray(rows, 8, 0x100, StringPred([](std::string_view s) { return s.find("_Layout_") != std::string_view::npos; }), 0.6, 3);
      if (levels < 0x10)
         return false;
      const int32_t unvisible = levels - 0x10;
      for (uintptr_t row : rows)
      {
         RawArray arr;
         if (!ReadArray(row + unvisible, arr) || arr.num < 0 || arr.num > 64 || arr.max < arr.num || (arr.num > 0 && arr.data < 0x10000))
            return false;
      }
      SetOffset(Field::EnvLevels, levels);
      SetOffset(Field::EnvUnvisible, unvisible);
      SetOffset(Field::EnvAdditional, DiscoverName(rows, 8, unvisible, KeyIn(Table::EnvironmentSet), 0.9, 1));
      return true;
   });

   // EnvironmentSetWrapper: what SE's environment streamer resolves first (row -> EnvironmentSetId).
   if (HasTable(Table::EnvironmentSet))
   {
      SelectTable(Table::EnvironmentSetWrapper, candidates, [] {
         // Validate SE's fixed layout: EnvironmentSetId must name EnvironmentSet rows.
         const auto rows = SampleRows(Table::EnvironmentSetWrapper, 64);
         const KeyPred envset = KeyIn(Table::EnvironmentSet);
         int32_t set = 0;
         int32_t ok = 0;
         for (uintptr_t row : rows)
         {
            const FNameKey k = Read<FNameKey>(row + OFF_WRAPPER_ENVSET_ID);
            set += k != 0;
            ok += (k != 0 && envset(k)) ? 1 : 0;
         }
         if (ok < 3 || double(ok) < 0.9 * double(set))
            return false;
         SetOffset(Field::WrapEnvironmentSet, OFF_WRAPPER_ENVSET_ID);
         return true;
      });
   }

   // PlannerLevelSet.LevelList: State levels plus "EV_" and "CharaSpec_" groups.
   SelectTable(Table::PlannerLevelSet, candidates, [] {
      const auto rows = SampleRows(Table::PlannerLevelSet, 64);
      const int32_t levels = DiscoverNameArray(rows, 8, 0x80, StringPred([](std::string_view s) {
         return LooksLikeLocation(s) || StartsWith(s, "EV_") || StartsWith(s, "CharaSpec_");
      }), 0.9, 3);
      SetOffset(Field::PlvLevels, levels);
      return levels >= 0;
   });

   SelectTable(Table::ObjectEnvironmentSet, candidates, [] {
      const auto rows = SampleRows(Table::ObjectEnvironmentSet, 64);
      const int32_t placement = HasTable(Table::EnvironmentSet) ? DiscoverName(rows, 8, 0x80, KeyIn(Table::EnvironmentSet), 0.8, 3) : -1;
      // StartStateChange / PlannerLevelSetStartStateChange are FStrings (importer 0x140CE4C40).
      const int32_t plv_start = DiscoverString(rows, 8, 0x80, [](std::string_view s) {
         return StartsWith(s, "scg") && s.find("plvSet") != std::string_view::npos;
      }, 0.8, 3);
      const int32_t start = DiscoverString(rows, 8, 0x80, [](std::string_view s) {
         return StartsWith(s, "scg") && s.find("plvSet") == std::string_view::npos;
      }, 0.8, 3);
      SetOffset(Field::OesPlacement, placement);
      SetStringOffset(Field::OesStart, start);
      SetStringOffset(Field::OesPlvStart, plv_start);
      return placement >= 0 && plv_start >= 0;
   });

   // StateChange.Status (PlannerLevelSet row) is discovered on the rows the ObjectEnvironmentSets start from;
   // SwapStateChange (TArray<FName> of StateChange rows) sits before it.
   if (HasField(Field::OesPlvStart) && HasTable(Table::PlannerLevelSet))
   {
      std::vector<FNameKey> starts;
      for (FNameKey key : g_tables[size_t(Table::ObjectEnvironmentSet)].keys)
      {
         if (const FNameKey start = ReadName(FindRow(Table::ObjectEnvironmentSet, key), Field::OesPlvStart))
            starts.push_back(start);
         if (starts.size() >= 64)
            break;
      }
      SelectTable(Table::StateChange, candidates, [&starts] {
         std::vector<uintptr_t> rows;
         for (FNameKey start : starts)
         {
            if (const uintptr_t row = FindRow(Table::StateChange, start))
               rows.push_back(row);
         }
         // Status is an FString, SwapStateChange a TArray<FName> before it (importer 0x140D18280).
         const KeyPred plv = KeyIn(Table::PlannerLevelSet);
         const int32_t status = DiscoverString(rows, 8, 0x100, [&plv](std::string_view s) { return plv(FindCached(std::string(s))); }, 0.8, 3);
         if (status < 0)
            return false;
         SetStringOffset(Field::ScStatus, status);
         if (status > 8)
         {
            // Importer order: SwapStateConditionNot (TArray<FString> of "!" flags, parallel to the conditions),
            // SwapStateCondition (TArray<FName>: "sct"/"scn" StateCondition rows), SwapStateChange (TArray<FName>),
            // EnterActionList, Status (FString), ... NextStateChange (TArray<FString> of StateChange rows).
            const auto sample = SampleRows(Table::StateChange, 1024);
            const KeyPred sc = KeyIn(Table::StateChange);
            const int32_t swap = DiscoverNameArray(sample, 8, status, sc, 0.9, 1);
            SetOffset(Field::ScSwap, swap);
            if (swap >= 0x28)
            {
               const auto cond = StringPred([](std::string_view s) { return StartsWith(s, "sct") || StartsWith(s, "scn"); });
               SetOffset(Field::ScSwapCond, DiscoverNameArray(sample, swap - 0x10, swap, cond, 0.9, 1));
               SetStringOffset(Field::ScSwapCondNot,
                  DiscoverStringArray(sample, swap - 0x20, swap - 0x10, [](std::string_view s) { return s.empty() || s == "!"; }, 1.0, 1));
            }
            SetStringOffset(Field::ScNext, DiscoverStringArray(sample, status + 0x10, status + 0x80,
                                              [&sc](std::string_view s) { return sc(FindCached(std::string(s))); }, 0.9, 3));
         }
         return true;
      });
   }

   // StateCondition: arrays in the importer's order, 16 bytes apart from +0x08 (row deserializer 0x140D21A40):
   // StartBracket, TargetType, TargetStringArgument, ComparisonOperator, RightType, ComparisonStringValue,
   // ComparisonValue, EndBracket, LogicalOperator. ComparisonOperator anchors it: every element an operator or empty
   // (grouping terms have "" and a None target), with real operators in many rows. Its neighbours are checked by
   // their contents.
   SelectTable(Table::StateCondition, candidates, [] {
      const auto rows = SampleRows(Table::StateCondition, 256);
      auto is_op = [](std::string_view s) { return s.empty() || s == "==" || s == "!=" || s == ">=" || s == "<=" || s == ">" || s == "<"; };
      auto operators_at = [&rows](int32_t off) {
         size_t real = 0;
         std::vector<std::string> strings;
         for (uintptr_t row : rows)
         {
            if (ReadFStringArray(row + off, strings))
               real += size_t(std::count_if(strings.begin(), strings.end(), [](const std::string& s) { return !s.empty(); }));
         }
         return real;
      };
      int32_t op = -1;
      for (int32_t lo = 0x20; lo < 0x100;)
      {
         const int32_t off = DiscoverStringArray(rows, lo, 0x100, is_op, 1.0, 0);
         if (off < 0)
            break;
         if (operators_at(off) >= 16)
         {
            op = off;
            break;
         }
         lo = off + 8;
      }
      if (op < 0x38)
         return false;
      auto brackets = [](std::string_view s) { return s.find_first_not_of("() ") == std::string_view::npos; };
      if (DiscoverNameArray(rows, op - 0x10, op, [](FNameKey) { return true; }, 0.3, 16) != op - 0x10 ||
          DiscoverStringArray(rows, op - 0x30, op - 0x20, brackets, 1.0, 0) != op - 0x30 ||
          DiscoverStringArray(rows, op + 0x40, op + 0x50, brackets, 1.0, 0) != op + 0x40 ||
          DiscoverStringArray(rows, op + 0x50, op + 0x60, [](std::string_view s) { return s.empty() || s == "&&" || s == "||"; }, 1.0, 1) != op + 0x50)
         return false;
      SetStringOffset(Field::CondStartBracket, op - 0x30);
      SetOffset(Field::CondTargetType, op - 0x20);
      SetOffset(Field::CondTarget, op - 0x10);
      SetStringOffset(Field::CondOperator, op);
      SetOffset(Field::CondRightType, op + 0x10);
      SetOffset(Field::CondValue, op + 0x30);
      SetStringOffset(Field::CondEndBracket, op + 0x40);
      SetStringOffset(Field::CondLogic, op + 0x50);
      return true;
   });

   SelectTable(Table::Location, candidates, [] {
      const auto rows = SampleRows(Table::Location, 64);
      const int32_t entries = DiscoverNameArray(rows, 8, 0x100, StringPred([](std::string_view s) { return StartsWith(s, "ob"); }), 0.7, 3);
      if (entries < 0)
         return false;
      SetOffset(Field::LocEntries, entries);
      SetOffset(Field::LocChildren, DiscoverNameArray(rows, 8, 0x100, KeyIn(Table::Location), 0.9, 1, entries));
      SetOffset(Field::LocNext, DiscoverName(rows, 8, 0x100, KeyIn(Table::Location), 0.9, 2));
      return true;
   });

   SelectTable(Table::ObjectActor, candidates, [] {
      const auto rows = SampleRows(Table::ObjectActor, 96);
      // ActorName / CharaSpecId are FStrings (importer 0x140CE0950).
      const int32_t spec = DiscoverString(rows, 8, 0x80, LooksLikeCharaSpecId, 0.8, 3);
      SetStringOffset(Field::ActorCharaSpec, spec);
      return spec >= 0;
   });

   SelectTable(Table::CharaPopAsset, candidates, [] {
      const int32_t bytes = DiscoverPositiveInt(SampleRows(Table::CharaPopAsset, 64), 8, 0x20);
      SetOffset(Field::PopAssetPhysBytes, bytes);
      return bytes >= 0;
   });
   if (HasTable(Table::CharaPopAsset))
   {
      SelectTable(Table::CharaPopPack, candidates, [] {
         const int32_t assets = DiscoverNameArray(SampleRows(Table::CharaPopPack, 48), 8, 0x40, KeyIn(Table::CharaPopAsset), 0.9, 3);
         SetOffset(Field::PopPackAssets, assets);
         return assets >= 0;
      });
   }

   g_name_cache.clear();
   return HasField(Field::EnvLevels) && HasField(Field::EnvUnvisible);
}

FNameKey ResolveEnvironmentSet(FNameKey key)
{
   if (key == 0 || !HasTable(Table::EnvironmentSet))
      return 0;
   const auto& envsets = g_tables[size_t(Table::EnvironmentSet)].key_set;
   // SE (0x141662800) looks the name up in EnvironmentSetWrapper first and follows its EnvironmentSetId.
   if (const uintptr_t wrapper = FindRow(Table::EnvironmentSetWrapper, key))
   {
      const FNameKey target = ReadName(wrapper, Field::WrapEnvironmentSet);
      if (envsets.contains(target))
         return target;
   }
   return envsets.contains(key) ? key : 0;
}

bool HasTable(Table table)
{
   return g_tables[size_t(table)].array != 0;
}

bool HasField(Field field)
{
   return g_offsets[size_t(field)] >= 0;
}

std::string DescribeLayout()
{
   std::string s;
   for (size_t i = 0; i < size_t(Table::Count); ++i)
   {
      const auto& t = g_tables[i];
      const size_t n = g_candidate_counts[i];
      s += std::format("{}{}={}", s.empty() ? "" : ", ", TABLE_NAMES[i],
         t.array ? std::format("+0x{:X}({} rows{})", t.array - g_base, t.keys.size(), n > 1 ? std::format(", {} candidates", n) : "")
                 : std::format("missing({} candidates)", n));
   }
   s += " | fields:";
   for (size_t i = 0; i < size_t(Field::Count); ++i)
      s += g_offsets[i] >= 0 ? std::format(" {}=+0x{:X}{}", FIELD_NAMES[i], g_offsets[i], g_string_field[i] ? "(str)" : "") : std::format(" {}=missing", FIELD_NAMES[i]);
   return s;
}

uintptr_t FindRow(Table table, FNameKey row)
{
   const uintptr_t array = g_tables[size_t(table)].array;
   if (array == 0 || row == 0)
      return 0;
   for (int i = 0; i < 3; ++i)
   {
      const uintptr_t obj = Read<uintptr_t>(array + uintptr_t(i) * 8);
      if (obj < 0x10000)
         continue;
      if (const uintptr_t r = FindRowRaw(obj, row))
         return r;
   }
   return 0;
}

std::vector<FNameKey> RowKeys(Table table)
{
   return g_tables[size_t(table)].keys;
}

FNameKey ReadName(uintptr_t row, Field field)
{
   const int32_t off = g_offsets[size_t(field)];
   if (row < 0x10000 || off < 0)
      return 0;
   if (g_string_field[size_t(field)])
   {
      std::string s;
      return ReadFString(row + off, s) ? FindCached(s) : 0;
   }
   return Read<FNameKey>(row + off);
}

std::string ReadString(uintptr_t row, Field field)
{
   std::string out;
   const int32_t off = g_offsets[size_t(field)];
   if (row < 0x10000 || off < 0 || !g_string_field[size_t(field)] || !ReadFString(row + off, out))
      out.clear();
   return out;
}

std::vector<std::string> ReadStrings(uintptr_t row, Field field)
{
   std::vector<std::string> out;
   const int32_t off = g_offsets[size_t(field)];
   if (row < 0x10000 || off < 0 || !g_string_field[size_t(field)] || !ReadFStringArray(row + off, out))
      out.clear();
   return out;
}

std::vector<FNameKey> ReadNames(uintptr_t row, Field field)
{
   std::vector<FNameKey> out;
   const int32_t off = g_offsets[size_t(field)];
   if (g_string_field[size_t(field)])
   {
      for (const auto& str : ReadStrings(row, field))
         out.push_back(FindCached(str));
      return out;
   }
   RawArray arr;
   if (row < 0x10000 || off < 0 || !ReadArray(row + off, arr) || arr.num <= 0 || arr.num > 8192 || arr.data < 0x10000)
      return out;
   out.resize(size_t(arr.num));
   if (!CopySafe(out.data(), arr.data, out.size() * sizeof(FNameKey)))
      out.clear();
   return out;
}

std::vector<uint8_t> ReadBytes(uintptr_t row, Field field)
{
   std::vector<uint8_t> out;
   const int32_t off = g_offsets[size_t(field)];
   RawArray arr;
   if (row < 0x10000 || off < 0 || !ReadArray(row + off, arr) || arr.num <= 0 || arr.num > 4096 || arr.data < 0x10000)
      return out;
   out.resize(size_t(arr.num));
   if (!CopySafe(out.data(), arr.data, out.size()))
      out.clear();
   return out;
}

std::vector<int32_t> ReadInts(uintptr_t row, Field field)
{
   std::vector<int32_t> out;
   const int32_t off = g_offsets[size_t(field)];
   RawArray arr;
   if (row < 0x10000 || off < 0 || !ReadArray(row + off, arr) || arr.num <= 0 || arr.num > 4096 || arr.data < 0x10000)
      return out;
   out.resize(size_t(arr.num));
   if (!CopySafe(out.data(), arr.data, out.size() * sizeof(int32_t)))
      out.clear();
   return out;
}

std::optional<bool> EvaluateCondition(FNameKey condition)
{
   if (!g_base || !HasTable(Table::StateCondition))
      return std::nullopt;
   const uintptr_t row = FindRow(Table::StateCondition, condition);
   if (!row)
      return std::nullopt;
   const auto types = ReadBytes(row, Field::CondTargetType);
   const auto targets = ReadNames(row, Field::CondTarget);
   const auto ops = ReadStrings(row, Field::CondOperator);
   const auto values = ReadInts(row, Field::CondValue);
   const auto right_types = ReadBytes(row, Field::CondRightType);
   const size_t n = types.size();
   if (n == 0 || targets.size() != n || ops.size() != n || values.size() != n ||
       std::any_of(right_types.begin(), right_types.end(), [](uint8_t r) { return r != 0; }))
      return std::nullopt;
   for (Field brackets : {Field::CondStartBracket, Field::CondEndBracket})
   {
      for (const auto& b : ReadStrings(row, brackets))
      {
         if (!b.empty())
            return std::nullopt;
      }
   }
   std::string join;
   for (const auto& l : ReadStrings(row, Field::CondLogic))
   {
      if (l.empty())
         continue;
      if (!join.empty() && l != join)
         return std::nullopt; // mixed && / ||: precedence unknown
      join = l;
   }
   std::optional<bool> result;
   for (size_t i = 0; i < n; ++i)
   {
      if (types[i] != 1 || targets[i] == 0)
         return std::nullopt;
      const int32_t flag = IsStoryFlagRaw(targets[i]);
      if (flag < 0)
         return std::nullopt;
      bool term;
      const std::string& op = ops[i];
      const int32_t v = values[i];
      if (op == "==")
         term = flag == v;
      else if (op == "!=")
         term = flag != v;
      else if (op == ">=")
         term = flag >= v;
      else if (op == "<=")
         term = flag <= v;
      else if (op == ">")
         term = flag > v;
      else if (op == "<")
         term = flag < v;
      else
         return std::nullopt;
      result = !result ? term : (join == "||" ? (*result || term) : (*result && term));
   }
   return result;
}

int32_t ReadInt(uintptr_t row, Field field)
{
   const int32_t off = g_offsets[size_t(field)];
   if (row < 0x10000 || off < 0)
      return 0;
   return Read<int32_t>(row + off);
}

FNameKey CurrentLocation()
{
   const uintptr_t gm = Read<uintptr_t>(g_base + RVA_GAME_MANAGER);
   return gm >= 0x10000 ? Read<FNameKey>(gm + OFF_GM_LOCATION) : 0;
}

bool PlayerPosition(Vec3& out)
{
   float xyz[3] = {};
   if (!g_base || !PlayerPositionRaw(xyz))
      return false;
   out = {xyz[0], xyz[1], xyz[2]};
   return true;
}

bool ObjectPosition(FNameKey object, Vec3& out)
{
   const uintptr_t gm = Read<uintptr_t>(g_base + RVA_GAME_MANAGER);
   const uintptr_t world = gm >= 0x10000 ? Read<uintptr_t>(gm + OFF_GM_OBJECT_WORLD) : 0;
   float xyz[3] = {};
   if (world < 0x10000 || object == 0 || !ObjectPositionRaw(world, object, xyz))
      return false;
   out = {xyz[0], xyz[1], xyz[2]};
   return true;
}

bool LevelBounds(uintptr_t ulevel, Vec3& min, Vec3& max)
{
   if (g_level_bounds_broken || ulevel < 0x10000)
      return false;
   RawArray actors;
   if (!ReadArray(ulevel + OFF_ULEVEL_ACTORS, actors) || actors.num <= 0 || actors.num > 200000 || actors.data < 0x10000)
      return false;

   int32_t owned = 0;
   int32_t foreign = 0;
   int32_t points = 0;
   min = {FLT_MAX, FLT_MAX, FLT_MAX};
   max = {-FLT_MAX, -FLT_MAX, -FLT_MAX};
   const int32_t count = std::min(actors.num, 8192);
   for (int32_t i = 0; i < count; ++i)
   {
      const uintptr_t actor = Read<uintptr_t>(actors.data + uintptr_t(i) * 8);
      if (actor < 0x10000)
         continue;
      if (Read<uintptr_t>(actor + OFF_UOBJECT_OUTER) != ulevel)
      {
         ++foreign;
         continue;
      }
      ++owned;
      const uintptr_t root = Read<uintptr_t>(actor + OFF_ACTOR_ROOT_COMPONENT);
      float p[3] = {};
      if (root < 0x10000 || !CopySafe(p, root + OFF_SCENE_COMPONENT_LOCATION, sizeof(p)))
         continue;
      if ((p[0] == 0.f && p[1] == 0.f && p[2] == 0.f) || std::abs(p[0]) > 1e7f || std::abs(p[1]) > 1e7f || std::abs(p[2]) > 1e7f)
         continue;
      min = {std::min(min.x, p[0]), std::min(min.y, p[1]), std::min(min.z, p[2])};
      max = {std::max(max.x, p[0]), std::max(max.y, p[1]), std::max(max.z, p[2])};
      ++points;
   }
   if (owned + foreign >= 8 && foreign > owned)
   {
      // ULevel::Actors / AActor layout does not match this build: stop trying.
      g_level_bounds_broken = true;
      Luma::Log::Warning("[SeData] ULevel actor layout mismatch ({} owned, {} foreign); zone distance ranking disabled", owned, foreign);
      return false;
   }
   return points > 0;
}
} // namespace SeData
} // namespace FF7R
