#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "streamlod/DiskCache.h"
#include "streamlod/Types.h"
#include "streamlod/WorldIndex.h"

namespace streamlod
{
// Wildcard glob matcher supporting '*' (zero or more chars) and '?' (single char), ASCII case-insensitive.
[[nodiscard]] bool MatchGlobIgnoreCase(std::string_view pattern, std::string_view text) noexcept;

// Single rule loaded from `Data/SKSE/Plugins/StreamLOD/rules/*.json` (or built-in defaults).
struct StreamLodRule
{
    std::string sourceFile;
    std::int32_t priority = 0;
    std::uint32_t orderIndex = 0u;

    // Match predicates (empty / unset = match all). All specified predicates must match.
    std::string modelPathGlob;   // Normalized lowercase VFS glob (e.g. "*windmill*fan*.nif")
    std::string editorIdGlob;    // Case-insensitive EditorID glob (e.g. "whiterun*")
    std::string worldspaceGlob;  // Case-insensitive worldspace EditorID glob (e.g. "tamriel")
    std::optional<FormId> formId;
    std::optional<BaseFormKind> kind;

    // Actions (unset = inherit from lower-priority rules / defaults).
    std::optional<bool> forceInclude;
    std::optional<bool> exclude;
    std::optional<bool> isOccluder;
    std::optional<float> minPixelSize;
    std::optional<float> maxDistance;
    std::optional<float> emissiveScale;
    std::optional<bool> disableAnimation;
    std::optional<float> spinSpeedRadPerSec;
    std::optional<Vec3> spinAxis;
    std::optional<Vec3> spinPivot;
    std::optional<float> uvScrollU;
    std::optional<float> uvScrollV;
};

// Query descriptor passed to RuleCatalog::Evaluate.
struct RuleQuery
{
    std::string_view modelPath;   // Normalized or raw meshes\... path
    std::string_view editorId;    // Form EDID (may be empty)
    std::string_view worldspace;  // Worldspace EDID (may be empty)
    FormId formId = kInvalidFormId;
    std::optional<BaseFormKind> kind;
};

// Effective merged rule result after evaluating all matching rules in priority order.
struct ResolvedRule
{
    std::uint32_t matchedRuleCount = 0u;
    std::optional<bool> forceInclude;
    std::optional<bool> exclude;
    std::optional<bool> isOccluder;
    std::optional<float> minPixelSize;
    std::optional<float> maxDistance;
    std::optional<float> emissiveScale;
    std::optional<bool> disableAnimation;
    std::optional<float> spinSpeedRadPerSec;
    std::optional<Vec3> spinAxis;
    std::optional<Vec3> spinPivot;
    std::optional<float> uvScrollU;
    std::optional<float> uvScrollV;
};

struct RuleLoadStats
{
    std::uint32_t filesLoaded = 0u;
    std::uint32_t filesFailed = 0u;
    std::uint32_t rulesLoaded = 0u;
};

// Zero-dependency layered JSON rule catalog for per-mod / per-user StreamLOD overrides.
// Supports `Data/SKSE/Plugins/StreamLOD/rules/*.json` with priority ordering:
//   built-in defaults (-100) < 00_default.json (0) < 50_mod_*.json < 99_user*.json.
class RuleCatalog
{
public:
    void Clear() noexcept;

    // Adds built-in safe default rules at priority -100 (overridable by any JSON rule).
    void AddBuiltInDefaults();

    // Parses a single JSON rule document into this catalog. Returns number of rules parsed (0 on error).
    std::uint32_t LoadFromJsonString(
        std::string_view jsonText,
        std::string_view sourceLabel = {},
        std::int32_t defaultPriority = 0);

    // Loads all `*.json` files in `rulesDir` in deterministic sorted filename order.
    RuleLoadStats LoadDirectory(const std::filesystem::path& rulesDir);

    // Evaluates all rules matching `query` in ascending `(priority, orderIndex)` order.
    [[nodiscard]] ResolvedRule Evaluate(const RuleQuery& query) const noexcept;

    // Deterministic content hash over all loaded rules (for cache/world invalidation).
    [[nodiscard]] ContentHash ComputeFingerprint() const;

    [[nodiscard]] bool Empty() const noexcept { return rules_.empty(); }
    [[nodiscard]] std::size_t RuleCount() const noexcept { return rules_.size(); }
    [[nodiscard]] const std::vector<StreamLodRule>& Rules() const noexcept { return rules_; }

private:
    void SortRules();

    std::vector<StreamLodRule> rules_;
    std::uint32_t nextOrderIndex_ = 0u;
};

} // namespace streamlod
