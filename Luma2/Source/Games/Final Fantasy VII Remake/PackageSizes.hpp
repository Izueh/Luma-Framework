#pragma once

#include <cstdint>
#include <string>
#include <string_view>

// Whether a level group's package exists in the game's own file system (its mounted pak index): a load request for a
// group without one never completes, so the preloader leaves those out. File sizes only, no header reads.
// Memory budgets don't come from here: they are precomputed from the paks (AreaHeadroom.inl).
//
// Not thread-safe: one thread owns the cache (LevelStreaming's measurement worker).
namespace FF7R {
namespace PackageSizes {

bool Init(uintptr_t base);
bool IsReady();

// SE's resolver for a level/CharaSpec group name ("080-SLU5B_Layout_382-..." -> "/Game/GameContents/Level/...").
std::wstring LevelPackageName(std::string_view group);

// Whether the package exists on disk (cached).
bool OnDisk(const std::wstring& long_name);
} // namespace PackageSizes
} // namespace FF7R
