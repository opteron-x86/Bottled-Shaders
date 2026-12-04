#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "streamlod/GrassTypes.h"
#include "streamlod/SeasonSwapCatalog.h"

namespace streamlod
{
class VirtualFileSystem;

// Clean IEEE-754 binary16 <-> binary32 conversions (handles normals, subnormals, +/-0, +/-Inf, NaN).
[[nodiscard]] float HalfToFloat(std::uint16_t halfBits) noexcept;
[[nodiscard]] std::uint16_t FloatToHalf(float value) noexcept;

// Reader for NGIO ("No Grass In Objects") `.cgid` pre-cached exterior cell grass files.
class GrassCacheReader
{
public:
    // Builds the canonical NGIO `.cgid` filename with zero-padded 4-character signed cell coordinates:
    // e.g. "Tamrielx0000y0000.cgid", "Tamrielx-009y-096.cgid", "Tamrielx0034y-096.cgid",
    // or with seasonal suffix ".SPR"/".SUM"/".AUT"/".WIN" before ".cgid".
    [[nodiscard]] static std::string BuildCgidFilename(
        std::string_view worldspaceEdid,
        std::int32_t cellX,
        std::int32_t cellY,
        Season season = Season::Default);

    // Builds the Skyrim Data-relative VFS path ("grass\\<filename>").
    [[nodiscard]] static std::string BuildCgidVfsPath(
        std::string_view worldspaceEdid,
        std::int32_t cellX,
        std::int32_t cellY,
        Season season = Season::Default);

    // Parses raw binary `.cgid` bytes into a decoded CachedCellGrass.
    // Returns std::nullopt on malformed/truncated data or unexpected trailing bytes.
    [[nodiscard]] static std::optional<CachedCellGrass> ParseCgidBytes(
        std::span<const std::uint8_t> bytes);

    // Serializes a CachedCellGrass back to exact NGIO binary `.cgid` format (16 halves/instance).
    [[nodiscard]] static std::vector<std::uint8_t> SerializeCgidBytes(
        const CachedCellGrass& cell);

    // Loads and parses a cell's `.cgid` from `vfs` under `grass\`.
    // When `season != Season::Default`, tries the seasonal file first and falls back to Default.
    [[nodiscard]] static std::optional<CachedCellGrass> LoadCellFromVfs(
        const VirtualFileSystem& vfs,
        std::string_view worldspaceEdid,
        std::int32_t cellX,
        std::int32_t cellY,
        Season season = Season::Default);

    // Loads and parses a `.cgid` file directly from disk.
    [[nodiscard]] static std::optional<CachedCellGrass> LoadCellFromFile(
        const std::filesystem::path& path);
};

} // namespace streamlod
