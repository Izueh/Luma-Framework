#pragma once

// Live access to Square Enix's EndDataObject tables (ff7remake_.exe) and the few engine/game calls the
// streaming planner needs. Tables are found by their row names and row layouts are discovered and
// validated at runtime, so nothing extracted from the game's paks ships with Luma.
// Everything here must run on the game thread: SE swaps area tables and mutates the object world there.

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace FF7R {
namespace SeData {
using FNameKey = uint64_t; // comparison index (low 32 bits) | number (high 32 bits); 0 = None

struct Vec3
{
   float x = 0.f;
   float y = 0.f;
   float z = 0.f;
};

enum class Table : uint8_t
{
   EnvironmentSet,
   EnvironmentSetWrapper,
   PlannerLevelSet,
   ObjectEnvironmentSet,
   StateChange,
   Location,
   ObjectActor,
   CharaPopPack,
   CharaPopAsset,
   StateCondition,
   Count,
};

enum class Field : uint8_t
{
   EnvAdditional,       // EnvironmentSet.AdditionalEnvironmentSetId (FName)
   EnvUnvisible,        // EnvironmentSet.UnvisibleList (TArray<uint8>, one entry per 16-slot zone group)
   EnvLevels,           // EnvironmentSet.LevelList (TArray<FName>)
   WrapEnvironmentSet,  // EnvironmentSetWrapper.EnvironmentSetId (FName = EnvironmentSet row)
   PlvLevels,           // PlannerLevelSet.LevelList (TArray<FName>)
   OesPlacement,        // ObjectEnvironmentSet.PlacementName (FName = EnvironmentSet row)
   OesStart,            // ObjectEnvironmentSet.StartStateChange (FString = StateChange row)
   OesPlvStart,         // ObjectEnvironmentSet.PlannerLevelSetStartStateChange (FString = StateChange row)
   ScSwapCondNot,       // StateChange.SwapStateConditionNot (TArray<FString>: "!" negates the condition at that index)
   ScSwapCond,          // StateChange.SwapStateCondition (TArray<FName> of StateCondition rows, parallel to ScSwap)
   ScSwap,              // StateChange.SwapStateChange (TArray<FName>)
   ScNext,              // StateChange.NextStateChange (TArray<FString> of StateChange rows)
   ScStatus,            // StateChange.Status (FString: EnvironmentSet(Wrapper) / PlannerLevelSet row)
   LocEntries,          // Location.EntryObjectList (TArray<FName>)
   LocChildren,         // Location.LocationList (TArray<FName>)
   LocNext,             // Location.NextLocation (FName)
   ActorCharaSpec,      // ObjectActor.CharaSpecId (FName)
   PopPackAssets,       // CharaPopPack.AssetName (TArray<FName>)
   PopAssetPhysBytes,   // CharaPopAsset.UsedPhysMemory (int32)
   // StateCondition: one expression term per index of the parallel arrays (importer 0x140D213A0 order).
   CondStartBracket,    // StartBracket_Array (TArray<FString>)
   CondTargetType,      // TargetType_Array (TArray<uint8>: 1 = story flag)
   CondTarget,          // TargetStringArgument_Array (TArray<FName>: the flag / variable)
   CondOperator,        // ComparisonOperator_Array (TArray<FString>: "==", "!=", ...)
   CondRightType,       // RightType_Array (TArray<uint8>: non-empty = compared against another variable)
   CondValue,           // ComparisonValue_Array (TArray<int32>)
   CondEndBracket,      // EndBracket_Array (TArray<FString>)
   CondLogic,           // LogicalOperator_Array (TArray<FString>: "&&" / "||" joining the terms)
   Count,
};

bool Init(uintptr_t image_base, uintptr_t image_size);

std::string ToString(FNameKey name); // empty for None or unreadable names
FNameKey Find(std::string_view name); // existing names only (never adds to the name table); 0 when unknown
FNameKey FindOrAdd(std::string_view name); // adds the name when missing, as SE does when it first requests a group

// Re-scans SE's table registry and re-discovers row layouts. Call after an area change.
// Returns true when EnvironmentSet (the minimum the planner needs) is usable.
bool Refresh();
bool HasTable(Table table);
bool HasField(Field field);
std::string DescribeLayout();

uintptr_t FindRow(Table table, FNameKey row);
// The EnvironmentSet row SE streams for an EnvironmentSetWrapper or EnvironmentSet name (0 when neither).
FNameKey ResolveEnvironmentSet(FNameKey key);
std::vector<FNameKey> RowKeys(Table table);

FNameKey ReadName(uintptr_t row, Field field); // FString fields are converted to their (existing) FName
std::string ReadString(uintptr_t row, Field field); // single FString fields without requiring an existing FName
std::vector<FNameKey> ReadNames(uintptr_t row, Field field); // TArray<FString> fields are converted like ReadName
std::vector<std::string> ReadStrings(uintptr_t row, Field field); // TArray<FString> fields only
std::vector<uint8_t> ReadBytes(uintptr_t row, Field field);
std::vector<int32_t> ReadInts(uintptr_t row, Field field);
int32_t ReadInt(uintptr_t row, Field field);

// A StateCondition row evaluated with SE's own story-flag lookup (IsStoryFlag, 0x140B05060): terms that compare a
// story flag ("stf...") against a value, joined all by && or all by ||, without brackets. Anything else (quest,
// item, local variables, mixed operators) is nullopt: unknown, never guessed.
std::optional<bool> EvaluateCondition(FNameKey condition);

// ---- Game state ----

FNameKey CurrentLocation();
bool PlayerPosition(Vec3& out);
bool ObjectPosition(FNameKey object, Vec3& out);
bool LevelBounds(uintptr_t ulevel, Vec3& min, Vec3& max);
} // namespace SeData
} // namespace FF7R
