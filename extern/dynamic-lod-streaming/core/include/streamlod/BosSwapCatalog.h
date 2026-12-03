#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "streamlod/PluginScanner.h"
#include "streamlod/Types.h"
#include "streamlod/WorldIndex.h"

namespace streamlod
{
class VirtualFileSystem;

// Identifies a form referenced inside a Base Object Swapper (`*_SWAP.ini`) rule:
// either a resolved runtime FormID (`0xHEX~Plugin.esp` or bare `0xHEX`), an EditorID
// to be resolved against the host form table, or explicit removal (`NONE` / `NULL`).
struct BosFormSpec
{
    enum class Kind : std::uint8_t
    {
        Invalid = 0,
        FormId = 1,
        EditorId = 2,
        None = 3,
    };

    Kind kind = Kind::Invalid;
    streamlod::FormId formId = kInvalidFormId;
    std::string editorId; // Original case preserved for host LookupByEditorID; compare lowercased
    std::string editorIdLower;
};

struct BosRange
{
    float minVal = 0.0f;
    float maxVal = 0.0f;
};

// Parsed transform / flag / probability directives from a BOS rule.
struct BosTransformSpec
{
    bool hasPosAbs = false;
    std::array<BosRange, 3> posAbs{};

    bool hasPosRel = false;
    std::array<BosRange, 3> posRel{};

    bool hasRotAbs = false;
    std::array<BosRange, 3> rotAbsDeg{}; // Degrees (converted to radians on apply)

    bool hasRotRel = false;
    std::array<BosRange, 3> rotRelDeg{}; // Degrees (converted to radians on apply)

    bool hasScale = false;
    BosRange scale{ 1.0f, 1.0f };

    std::uint32_t setRecordFlags = 0u;   // TES4 record flags to set (0x800 InitiallyDisabled, 0x20 Deleted)
    std::uint32_t clearRecordFlags = 0u; // TES4 record flags to clear via negative flag(-0x800)

    float chancePercent = 100.0f; // 0..100
};

enum class BosSectionKind : std::uint8_t
{
    None = 0,
    Forms = 1,
    References = 2,
    Transforms = 3,
};

struct BosRule
{
    BosSectionKind section = BosSectionKind::None;
    BosFormSpec source{};
    std::vector<BosFormSpec> targets; // Empty for [Transforms]
    BosTransformSpec transform{};
    std::vector<std::string> locationFilters; // Empty = unconditional; entries lowercased (leading '-' = exclude)
    std::uint32_t order = 0u;
};

struct BosApplyStats
{
    std::uint32_t removedCount = 0u;
    std::uint32_t swappedModelCount = 0u;
    std::uint32_t transformedCount = 0u;
};

enum class BosPlacementOutcome : std::uint8_t
{
    Unchanged = 0,
    Modified = 1,
    Removed = 2,
};

// Pre-indexed per-worldspace BOS evaluator built once during worldspace activation.
// Evaluates placements in O(1) average time with zero allocations.
class BosWorldspaceEvaluator
{
public:
    BosWorldspaceEvaluator() = default;

    // Applies matching [Forms], [References], and [Transforms] rules to `placement` in-place.
    // `origBaseFormId` is the placement's pre-BOS base FormID (`models[placement.modelIndex].baseFormId`).
    // Ensures trees stay in the tree pipeline and statics stay in the static pipeline when swapping.
    [[nodiscard]] BosPlacementOutcome Apply(
        WorldPlacement& placement,
        FormId origBaseFormId,
        BosApplyStats* stats = nullptr) const noexcept;

    // Applies BOS rules in-place across a vector of static placements (erasing removed entries
    // when `eraseRemoved` is true, otherwise marking them with PlacementFlags::Deleted).
    void ApplyToStaticPlacements(
        std::vector<WorldPlacement>& placements,
        std::span<const IndexedBaseModel> models,
        BosApplyStats* stats = nullptr,
        bool eraseRemoved = false) const;

    [[nodiscard]] bool Empty() const noexcept
    {
        return formRules_.empty() && refRules_.empty() && transformRules_.empty();
    }

private:
    friend class BosSwapCatalog;

    struct CompiledRule
    {
        std::vector<FormId> resolvedTargets; // kInvalidFormId when target is NONE / explicit removal
        bool hasExplicitNoneTarget = false;
        bool hasAnyTarget = false;
        BosTransformSpec transform{};
        std::uint32_t order = 0u;
    };

    struct IndexedModelRef
    {
        std::uint32_t modelIndex = 0u;
        BaseFormKind kind = BaseFormKind::Tree;
    };

    std::unordered_map<FormId, std::vector<CompiledRule>> formRules_;
    std::unordered_map<FormId, std::vector<CompiledRule>> refRules_;
    std::unordered_map<FormId, std::vector<CompiledRule>> transformRules_;
    std::unordered_map<FormId, IndexedModelRef> baseFormIdToModel_;
};

// Zero-dependency Base Object Swapper (`Data\*_SWAP.ini`) parser and catalog.
// Parses [References], [Forms], and [Transforms] rules once in the background and compiles
// fast per-worldspace evaluators once EditorIDs are resolved on the main thread.
class BosSwapCatalog
{
public:
    // Enumerates and parses all top-level `*_SWAP.ini` files from `vfs` in alphabetical order.
    [[nodiscard]] static BosSwapCatalog LoadFromVfs(
        const VirtualFileSystem& vfs,
        std::span<const PluginSlot> loadOrder);

    // Parses a single `*_SWAP.ini` document against `loadOrder` and appends rules.
    void ParseIniDocument(
        std::string_view iniText,
        std::span<const PluginSlot> loadOrder);

    // Returns the deduplicated list of EditorIDs referenced across all parsed rules so the host
    // can resolve them once on the main thread via `RE::TESForm::LookupByEditorID`.
    [[nodiscard]] std::vector<std::string> CollectReferencedEditorIds() const;

    // Compiles an O(1) evaluator for a specific worldspace using host-resolved EditorIDs
    // (keyed by lowercase EditorID -> runtime FormId) and the WorldIndex's indexed models.
    [[nodiscard]] BosWorldspaceEvaluator BuildWorldspaceEvaluator(
        WorldspaceId worldspaceId,
        std::string_view worldspaceEditorId,
        const std::unordered_map<std::string, FormId>& editorIdToFormIdLower,
        std::span<const IndexedBaseModel> models) const;

    [[nodiscard]] std::size_t FilesParsed() const noexcept { return filesParsed_; }
    [[nodiscard]] std::size_t RuleCount() const noexcept { return rules_.size(); }

    // Normalizes an ASCII string to lowercase (utility for building editorIdToFormIdLower).
    [[nodiscard]] static std::string ToLowerAscii(std::string_view s);

private:
    std::vector<BosRule> rules_;
    std::size_t filesParsed_ = 0u;
};

} // namespace streamlod
