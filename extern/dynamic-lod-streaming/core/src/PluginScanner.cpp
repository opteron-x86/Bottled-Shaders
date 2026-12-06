#include "streamlod/PluginScanner.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstring>
#include <fstream>
#include <limits>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#include "streamlod/BsaArchive.h"
#include "streamlod/Decompress.h"
#include "streamlod/PathUtf8.h"
#include "streamlod/RuleCatalog.h"
#include "streamlod/TerrainBuilder.h"

namespace streamlod
{
namespace
{
constexpr std::uint32_t kRecFlagDeleted = 0x00000020u;
constexpr std::uint32_t kRecFlagEslLight = 0x00000200u;
constexpr std::uint32_t kRecFlagPersistent = 0x00000400u;
constexpr std::uint32_t kRecFlagInitiallyDisabled = 0x00000800u;
constexpr std::uint32_t kRecFlagIgnored = 0x00001000u;
constexpr std::uint32_t kRecFlagHasDistantLod = 0x00008000u;
constexpr std::uint32_t kRecFlagCompressed = 0x00040000u;

constexpr std::size_t kRecordHeaderSize = 24u;

struct RecordHeader
{
    FourCC type = 0u;
    std::uint32_t dataSize = 0u;
    std::uint32_t flags = 0u;
    std::uint32_t formId = 0u;
    std::uint32_t revision = 0u;
    std::uint16_t version = 0u;
    std::uint16_t unknown = 0u;
};
static_assert(sizeof(RecordHeader) == kRecordHeaderSize);

struct GrupHeader
{
    FourCC type = 0u; // 'GRUP'
    std::uint32_t groupSize = 0u;
    std::uint32_t label = 0u;
    std::int32_t groupType = 0;
    std::uint32_t stamp = 0u;
    std::uint32_t unknown = 0u;
};
static_assert(sizeof(GrupHeader) == kRecordHeaderSize);

struct WorldCellKey
{
    WorldspaceId worldspaceId = kInvalidFormId;
    CellCoord cell{};

    [[nodiscard]] constexpr bool operator==(const WorldCellKey&) const noexcept = default;
};

struct WorldCellKeyHash
{
    [[nodiscard]] std::size_t operator()(const WorldCellKey& k) const noexcept
    {
        std::size_t h = CellCoordHash{}(k.cell);
        h ^= static_cast<std::size_t>(k.worldspaceId) + 0x9e3779b9u + (h << 6u) + (h >> 2u);
        return h;
    }
};

[[nodiscard]] std::string_view TrimAscii(std::string_view s) noexcept
{
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front())))
    {
        s.remove_prefix(1u);
    }
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back())))
    {
        s.remove_suffix(1u);
    }
    return s;
}

[[nodiscard]] std::string LowerAscii(std::string_view s)
{
    std::string out(s.size(), '\0');
    for (std::size_t i = 0; i < s.size(); ++i)
    {
        out[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(s[i])));
    }
    return out;
}

[[nodiscard]] bool EndsWithAscii(std::string_view s, std::string_view suffix) noexcept
{
    return s.size() >= suffix.size() && s.substr(s.size() - suffix.size()) == suffix;
}

[[nodiscard]] std::string NormalizeModelPath(std::string_view rawModl)
{
    std::string norm = NormalizeVfsPath(rawModl);
    if (norm.empty())
    {
        return norm;
    }
    constexpr std::string_view kMeshesPrefix = "meshes\\";
    if (norm.size() < kMeshesPrefix.size() ||
        std::string_view(norm).substr(0, kMeshesPrefix.size()) != kMeshesPrefix)
    {
        norm.insert(0, kMeshesPrefix);
    }
    return norm;
}

[[nodiscard]] std::string NormalizeTexturePath(std::string_view rawTex)
{
    std::string norm = NormalizeVfsPath(rawTex);
    if (norm.empty())
    {
        return norm;
    }
    constexpr std::string_view kTexturesPrefix = "textures\\";
    if (norm.size() < kTexturesPrefix.size() ||
        std::string_view(norm).substr(0, kTexturesPrefix.size()) != kTexturesPrefix)
    {
        norm.insert(0, kTexturesPrefix);
    }
    return norm;
}

[[nodiscard]] bool IsValidWaterOrLandHeight(float v) noexcept
{
    return std::isfinite(v) && std::abs(v) < 10000000.0f;
}

[[nodiscard]] std::optional<std::vector<std::uint8_t>> ReadWholeFile(const std::filesystem::path& p)
{
    std::ifstream in(p, std::ios::binary | std::ios::ate);
    if (!in)
    {
        return std::nullopt;
    }
    const auto sz = in.tellg();
    if (sz <= 0)
    {
        return std::nullopt;
    }
    in.seekg(0, std::ios::beg);
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(sz));
    in.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    if (!in.good())
    {
        return std::nullopt;
    }
    return bytes;
}

template <typename Callback>
void ForEachSubrecord(std::span<const std::uint8_t> payload, Callback&& cb)
{
    std::size_t pos = 0u;
    std::uint32_t nextSizeOverride = 0u;
    bool hasSizeOverride = false;

    while (pos + 6u <= payload.size())
    {
        FourCC tag = 0u;
        std::uint16_t rawLen = 0u;
        std::memcpy(&tag, payload.data() + pos, 4u);
        std::memcpy(&rawLen, payload.data() + pos + 4u, 2u);
        pos += 6u;

        const std::uint32_t subLen = hasSizeOverride ? nextSizeOverride : rawLen;
        hasSizeOverride = false;
        nextSizeOverride = 0u;

        if (pos + subLen > payload.size())
        {
            break;
        }

        const std::span<const std::uint8_t> subData = payload.subspan(pos, subLen);
        pos += subLen;

        if (tag == kTagXXXX && subLen == 4u)
        {
            std::memcpy(&nextSizeOverride, subData.data(), 4u);
            hasSizeOverride = true;
            continue;
        }

        if (!cb(tag, subData))
        {
            break;
        }
    }
}

[[nodiscard]] std::string ReadZString(std::span<const std::uint8_t> data)
{
    const char* begin = reinterpret_cast<const char*>(data.data());
    const char* end = begin + data.size();
    const char* nul = std::find(begin, end, '\0');
    return std::string(begin, nul);
}

[[nodiscard]] std::string ReadFixedString260(std::span<const std::uint8_t> data, std::size_t slotIndex)
{
    const std::size_t offset = slotIndex * 260u;
    if (offset >= data.size())
    {
        return {};
    }
    const std::size_t maxLen = std::min<std::size_t>(260u, data.size() - offset);
    return ReadZString(data.subspan(offset, maxLen));
}

[[nodiscard]] std::optional<std::span<const std::uint8_t>> ResolveRecordPayload(
    const RecordHeader& hdr,
    std::span<const std::uint8_t> rawPayload,
    std::vector<std::uint8_t>& scratchDecompressed)
{
    if ((hdr.flags & kRecFlagCompressed) == 0u)
    {
        return rawPayload;
    }
    if (rawPayload.size() < 4u)
    {
        return std::nullopt;
    }
    std::uint32_t uncompressedSize = 0u;
    std::memcpy(&uncompressedSize, rawPayload.data(), 4u);
    auto inflated = DecompressZlib(rawPayload.subspan(4u), uncompressedSize);
    if (!inflated)
    {
        return std::nullopt;
    }
    scratchDecompressed = std::move(*inflated);
    return std::span<const std::uint8_t>(scratchDecompressed);
}

void ParseModsSubrecord(
    std::span<const std::uint8_t> subData,
    const PluginSlot& selfSlot,
    std::span<const PluginSlot* const> masterSlots,
    std::vector<AlternateTextureSlot>& outSlots)
{
    if (subData.size() < 4u)
    {
        return;
    }
    std::uint32_t count = 0u;
    std::memcpy(&count, subData.data(), 4u);
    std::size_t pos = 4u;

    for (std::uint32_t i = 0u; i < count && pos + 4u <= subData.size(); ++i)
    {
        std::uint32_t nameLen = 0u;
        std::memcpy(&nameLen, subData.data() + pos, 4u);
        pos += 4u;
        if (nameLen > subData.size() - pos || (subData.size() - pos - nameLen) < 8u)
        {
            break;
        }

        std::string name(reinterpret_cast<const char*>(subData.data() + pos), nameLen);
        while (!name.empty() && name.back() == '\0')
        {
            name.pop_back();
        }
        pos += nameLen;

        std::uint32_t rawTxst = 0u;
        std::uint32_t shapeIdx = 0u;
        std::memcpy(&rawTxst, subData.data() + pos, 4u);
        std::memcpy(&shapeIdx, subData.data() + pos + 4u, 4u);
        pos += 8u;

        AlternateTextureSlot slot{};
        slot.shapeName = std::move(name);
        slot.shapeIndex = shapeIdx;
        slot.textureSetFormId = ResolvePluginFormId(rawTxst, selfSlot, masterSlots);
        outSlots.push_back(std::move(slot));
    }
}

struct ParsedTreeRecord
{
    FormId formId = kInvalidFormId;
    std::string editorId;
    std::string modelPath;
    Aabb localBounds{};
    bool hasEditorId = false;
    bool hasModel = false;
    bool hasBounds = false;
    bool deleted = false;
};

struct ParsedStaticRecord
{
    FormId formId = kInvalidFormId;
    BaseFormKind kind = BaseFormKind::Static;
    std::string editorId;
    std::string modelPath;
    Aabb localBounds{};
    StaticModelExtra extra{};
    bool hasEditorId = false;
    bool hasModel = false;
    bool hasBounds = false;
    bool hasMnam = false;
    bool hasMods = false;
    bool hasDnam = false;
    bool deleted = false;
};

struct ParsedLightRecord
{
    FormId formId = kInvalidFormId;
    std::string editorId;
    float radius = 0.0f;
    float fade = 1.0f;
    std::uint32_t colorRgba8 = 0x00FFFFFFu;
    std::uint32_t lighFlags = 0u;
    bool hasData = false;
    bool hasFade = false;
    bool deleted = false;
};

struct ParsedTxstRecord
{
    IndexedTextureSet data{};
    bool deleted = false;
};

struct ParsedLtexRecord
{
    IndexedLandTexture data{};
    bool deleted = false;
};

struct ParsedMatoRecord
{
    FormId formId = kInvalidFormId;
    std::string editorIdLower;
    bool deleted = false;
};

struct ParsedGrassRecord
{
    GrassFormRecord data{};
    bool hasEditorId = false;
    bool hasModel = false;
    bool hasData = false;
    bool deleted = false;
};

struct ParsedWorldRecord
{
    WorldspaceId worldspaceId = kInvalidFormId;
    std::string editorId;
    bool hasDefaultHeights = false;
    float defaultLandHeight = -2048.0f;
    float defaultWaterHeight = 0.0f;
    WorldspaceId parentWorldspaceId = kInvalidFormId;
    std::uint16_t parentUseFlags = 0u;
    bool hasParentWorldspace = false;
    bool hasParentUseFlags = false;
    bool hasParentOffset = false;
    float parentMapScale = 1.0f;
    Vec3 parentOffset{ 0.0f, 0.0f, 0.0f };
};

struct Pass1PluginOutput
{
    bool loaded = false;
    std::vector<const PluginSlot*> masterSlots;
    std::vector<ParsedTreeRecord> trees;
    std::vector<ParsedStaticRecord> statics;
    std::vector<ParsedLightRecord> lights;
    std::vector<ParsedTxstRecord> txsts;
    std::vector<ParsedLtexRecord> ltexs;
    std::vector<ParsedMatoRecord> matos;
    std::vector<ParsedGrassRecord> grasses;
    std::vector<ParsedWorldRecord> worlds;
    std::size_t wrldGrupOffset = 0u;
    std::size_t wrldGrupEnd = 0u;
};

enum class RefrTargetKind : std::uint8_t
{
    None = 0,
    Tree = 1,
    Static = 2,
    Vfx = 3,
    Light = 4,
};

struct ParsedRefrOp
{
    WorldspaceId worldspaceId = kInvalidFormId;
    FormId refFormId = kInvalidFormId;
    FormId baseFormId = kInvalidFormId;
    FormId enableParentFormId = kInvalidFormId;
    Vec3 position{};
    Vec3 rotation{};
    float scale = 1.0f;
    std::uint16_t flags = 0u;
    RefrTargetKind targetKind = RefrTargetKind::None;
    bool isDeletedTombstone = false;
};

struct ParsedCellInfo
{
    WorldspaceId worldspaceId = kInvalidFormId;
    FormId cellFormId = kInvalidFormId;
    CellCoord grid{};
    float waterHeight = std::numeric_limits<float>::quiet_NaN();
    bool hasGrid = false;
    bool sawXclw = false;
    bool hasWaterHeight = false;
    bool isPersistentCell = false;
};

struct ParsedLandRecord
{
    WorldspaceId worldspaceId = kInvalidFormId;
    FormId parentCellFormId = kInvalidFormId;
    bool hasInlineGrid = false;
    CellCoord inlineGrid{};
    LandCellData data{};
};

struct Pass2PluginOutput
{
    std::vector<ParsedRefrOp> ops;
    std::vector<ParsedCellInfo> cells;
    std::vector<ParsedLandRecord> lands;
};

template <typename RecordFn>
void WalkTopLevelGrupRecords(
    std::span<const std::uint8_t> fileBytes,
    std::size_t grupStart,
    std::size_t grupEnd,
    FourCC expectedType,
    RecordFn&& fn)
{
    std::size_t rPos = grupStart;
    while (rPos + kRecordHeaderSize <= grupEnd)
    {
        RecordHeader rh{};
        std::memcpy(&rh, fileBytes.data() + rPos, sizeof(rh));
        if (rh.type == kTagGRUP)
        {
            GrupHeader subGh{};
            std::memcpy(&subGh, fileBytes.data() + rPos, sizeof(subGh));
            if (subGh.groupSize < kRecordHeaderSize || rPos + subGh.groupSize > grupEnd)
            {
                break;
            }
            rPos += subGh.groupSize;
            continue;
        }
        const std::size_t nextRPos = rPos + kRecordHeaderSize + rh.dataSize;
        if (nextRPos <= rPos || nextRPos > grupEnd)
        {
            break;
        }
        if (rh.type == expectedType)
        {
            fn(rh, fileBytes.subspan(rPos + kRecordHeaderSize, rh.dataSize));
        }
        rPos = nextRPos;
    }
}

void ParseWrldTopGrupHeaders(
    std::span<const std::uint8_t> fileBytes,
    std::size_t begin,
    std::size_t end,
    const PluginSlot& selfSlot,
    std::span<const PluginSlot* const> masterSlots,
    std::vector<ParsedWorldRecord>& outWorlds,
    std::vector<std::uint8_t>& scratch)
{
    std::size_t pos = begin;
    while (pos + kRecordHeaderSize <= end)
    {
        FourCC tag = 0u;
        std::memcpy(&tag, fileBytes.data() + pos, 4u);
        if (tag == kTagGRUP)
        {
            GrupHeader gh{};
            std::memcpy(&gh, fileBytes.data() + pos, sizeof(gh));
            if (gh.groupSize < kRecordHeaderSize || pos + gh.groupSize > end)
            {
                break;
            }
            pos += gh.groupSize;
            continue;
        }

        RecordHeader rh{};
        std::memcpy(&rh, fileBytes.data() + pos, sizeof(rh));
        const std::size_t nextPos = pos + kRecordHeaderSize + rh.dataSize;
        if (nextPos <= pos || nextPos > end)
        {
            break;
        }

        if (rh.type == kTagWRLD && (rh.flags & kRecFlagDeleted) == 0u)
        {
            const auto payload = ResolveRecordPayload(
                rh, fileBytes.subspan(pos + kRecordHeaderSize, rh.dataSize), scratch);
            if (payload)
            {
                ParsedWorldRecord wr{};
                wr.worldspaceId = ResolvePluginFormId(rh.formId, selfSlot, masterSlots);
                ForEachSubrecord(*payload, [&](FourCC subTag, std::span<const std::uint8_t> subData) {
                    if (subTag == kTagEDID)
                    {
                        wr.editorId = ReadZString(subData);
                    }
                    else if (subTag == kTagDNAM && subData.size() >= 8u)
                    {
                        float landH = -2048.0f;
                        float waterH = 0.0f;
                        std::memcpy(&landH, subData.data(), 4u);
                        std::memcpy(&waterH, subData.data() + 4u, 4u);
                        if (IsValidWaterOrLandHeight(landH)) wr.defaultLandHeight = landH;
                        if (IsValidWaterOrLandHeight(waterH)) wr.defaultWaterHeight = waterH;
                        wr.hasDefaultHeights = true;
                    }
                    else if (subTag == kTagWNAM && subData.size() >= 4u)
                    {
                        std::uint32_t rawParent = 0u;
                        std::memcpy(&rawParent, subData.data(), 4u);
                        wr.parentWorldspaceId = ResolvePluginFormId(rawParent, selfSlot, masterSlots);
                        wr.hasParentWorldspace = true;
                    }
                    else if (subTag == kTagPNAM && subData.size() >= 2u)
                    {
                        std::memcpy(&wr.parentUseFlags, subData.data(), 2u);
                        wr.hasParentUseFlags = true;
                    }
                    else if (subTag == kTagONAM && subData.size() >= 16u)
                    {
                        float mapScale = 1.0f;
                        float ox = 0.0f;
                        float oy = 0.0f;
                        float oz = 0.0f;
                        std::memcpy(&mapScale, subData.data() + 0u, 4u);
                        std::memcpy(&ox, subData.data() + 4u, 4u);
                        std::memcpy(&oy, subData.data() + 8u, 4u);
                        std::memcpy(&oz, subData.data() + 12u, 4u);
                        if (std::isfinite(mapScale) && mapScale > 0.0f)
                        {
                            wr.parentMapScale = mapScale;
                        }
                        if (std::isfinite(ox) && std::isfinite(oy) && std::isfinite(oz))
                        {
                            wr.parentOffset = { ox, oy, oz };
                            wr.hasParentOffset = true;
                        }
                    }
                    return true;
                });
                if (wr.worldspaceId != kInvalidFormId)
                {
                    outWorlds.push_back(std::move(wr));
                }
            }
        }
        pos = nextPos;
    }
}

Pass1PluginOutput RunPass1OnPlugin(
    const PluginSlot& selfSlot,
    const std::unordered_map<std::string, const PluginSlot*>& slotByLowerName,
    const PluginScanOptions& options)
{
    Pass1PluginOutput out{};
    const auto fileBytesOpt = ReadWholeFile(selfSlot.fullPath);
    if (!fileBytesOpt || fileBytesOpt->size() < kRecordHeaderSize)
    {
        return out;
    }
    const std::span<const std::uint8_t> fileBytes(*fileBytesOpt);
    out.loaded = true;

    RecordHeader tes4{};
    std::memcpy(&tes4, fileBytes.data(), sizeof(tes4));
    if (tes4.type != kTagTES4 || kRecordHeaderSize + tes4.dataSize > fileBytes.size())
    {
        return out;
    }

    std::vector<std::uint8_t> scratch;
    if (const auto tes4Payload = ResolveRecordPayload(
            tes4, fileBytes.subspan(kRecordHeaderSize, tes4.dataSize), scratch))
    {
        ForEachSubrecord(*tes4Payload, [&](FourCC tag, std::span<const std::uint8_t> data) {
            if (tag == kTagMAST)
            {
                const std::string masterLower = LowerAscii(ReadZString(data));
                const auto it = slotByLowerName.find(masterLower);
                out.masterSlots.push_back(it != slotByLowerName.end() ? it->second : nullptr);
            }
            return true;
        });
    }

    const bool wantTxst = options.scanLandscape || options.scanStatics;

    std::size_t pos = kRecordHeaderSize + tes4.dataSize;
    while (pos + kRecordHeaderSize <= fileBytes.size())
    {
        FourCC tag = 0u;
        std::memcpy(&tag, fileBytes.data() + pos, 4u);
        if (tag != kTagGRUP)
        {
            RecordHeader rh{};
            std::memcpy(&rh, fileBytes.data() + pos, sizeof(rh));
            const std::size_t nextPos = pos + kRecordHeaderSize + rh.dataSize;
            if (nextPos <= pos || nextPos > fileBytes.size())
            {
                break;
            }
            pos = nextPos;
            continue;
        }

        GrupHeader gh{};
        std::memcpy(&gh, fileBytes.data() + pos, sizeof(gh));
        if (gh.groupSize < kRecordHeaderSize || pos + gh.groupSize > fileBytes.size())
        {
            break;
        }

        const std::size_t grupStart = pos + kRecordHeaderSize;
        const std::size_t grupEnd = pos + gh.groupSize;

        if (gh.groupType == 0)
        {
            if (gh.label == kTagTREE && options.scanTrees)
            {
                WalkTopLevelGrupRecords(fileBytes, grupStart, grupEnd, kTagTREE,
                    [&](const RecordHeader& rh, std::span<const std::uint8_t> rawBody) {
                        ParsedTreeRecord tr{};
                        tr.formId = ResolvePluginFormId(rh.formId, selfSlot, out.masterSlots);
                        tr.deleted = (rh.flags & kRecFlagDeleted) != 0u;
                        if (!tr.deleted && (rh.flags & kRecFlagIgnored) == 0u)
                        {
                            if (const auto payload = ResolveRecordPayload(rh, rawBody, scratch))
                            {
                                ForEachSubrecord(*payload, [&](FourCC subTag, std::span<const std::uint8_t> subData) {
                                    if (subTag == kTagEDID)
                                    {
                                        tr.editorId = ReadZString(subData);
                                        tr.hasEditorId = !tr.editorId.empty();
                                    }
                                    else if (subTag == kTagMODL)
                                    {
                                        tr.modelPath = NormalizeModelPath(ReadZString(subData));
                                        tr.hasModel = !tr.modelPath.empty();
                                    }
                                    else if (subTag == kTagOBND && subData.size() >= 12u)
                                    {
                                        std::int16_t b[6]{};
                                        std::memcpy(b, subData.data(), 12u);
                                        tr.localBounds = {};
                                        tr.localBounds.Expand({ static_cast<float>(b[0]), static_cast<float>(b[1]), static_cast<float>(b[2]) });
                                        tr.localBounds.Expand({ static_cast<float>(b[3]), static_cast<float>(b[4]), static_cast<float>(b[5]) });
                                        tr.hasBounds = true;
                                    }
                                    return true;
                                });
                            }
                        }
                        if (tr.formId != kInvalidFormId && (rh.flags & kRecFlagIgnored) == 0u)
                        {
                            out.trees.push_back(std::move(tr));
                        }
                    });
            }
            else if (((gh.label == kTagSTAT || gh.label == kTagMSTT || gh.label == kTagACTI) &&
                      (options.scanStatics || options.scanVfx)) ||
                     (gh.label == kTagDOOR && options.scanStatics && options.scanDoors))
            {
                const BaseFormKind kind = (gh.label == kTagSTAT)
                    ? BaseFormKind::Static
                    : (gh.label == kTagMSTT
                        ? BaseFormKind::MovableStatic
                        : (gh.label == kTagDOOR ? BaseFormKind::Door : BaseFormKind::Activator));

                WalkTopLevelGrupRecords(fileBytes, grupStart, grupEnd, gh.label,
                    [&](const RecordHeader& rh, std::span<const std::uint8_t> rawBody) {
                        if ((rh.flags & kRecFlagIgnored) != 0u) return;
                        ParsedStaticRecord sr{};
                        sr.formId = ResolvePluginFormId(rh.formId, selfSlot, out.masterSlots);
                        sr.kind = kind;
                        sr.deleted = (rh.flags & kRecFlagDeleted) != 0u;
                        sr.extra.hasDistantLodFlag = (rh.flags & kRecFlagHasDistantLod) != 0u;

                        if (!sr.deleted)
                        {
                            if (const auto payload = ResolveRecordPayload(rh, rawBody, scratch))
                            {
                                ForEachSubrecord(*payload, [&](FourCC subTag, std::span<const std::uint8_t> subData) {
                                    if (subTag == kTagEDID)
                                    {
                                        sr.editorId = ReadZString(subData);
                                        sr.hasEditorId = !sr.editorId.empty();
                                    }
                                    else if (subTag == kTagMODL)
                                    {
                                        sr.modelPath = NormalizeModelPath(ReadZString(subData));
                                        sr.hasModel = !sr.modelPath.empty();
                                    }
                                    else if (subTag == kTagOBND && subData.size() >= 12u)
                                    {
                                        std::int16_t b[6]{};
                                        std::memcpy(b, subData.data(), 12u);
                                        sr.localBounds = {};
                                        sr.localBounds.Expand({ static_cast<float>(b[0]), static_cast<float>(b[1]), static_cast<float>(b[2]) });
                                        sr.localBounds.Expand({ static_cast<float>(b[3]), static_cast<float>(b[4]), static_cast<float>(b[5]) });
                                        sr.hasBounds = true;
                                    }
                                    else if (subTag == kTagMODS)
                                    {
                                        sr.extra.alternateTextures.clear();
                                        ParseModsSubrecord(subData, selfSlot, out.masterSlots, sr.extra.alternateTextures);
                                        sr.hasMods = true;
                                    }
                                    else if (gh.label == kTagSTAT && subTag == kTagMNAM)
                                    {
                                        const std::string lod0 = NormalizeModelPath(ReadFixedString260(subData, 0u));
                                        if (!lod0.empty())
                                        {
                                            sr.extra.lodMeshPath = lod0;
                                            sr.hasMnam = true;
                                        }
                                    }
                                    else if (gh.label == kTagSTAT && subTag == kTagDNAM && subData.size() >= 8u)
                                    {
                                        float maxAng = 0.0f;
                                        std::uint32_t rawMato = 0u;
                                        std::memcpy(&maxAng, subData.data(), 4u);
                                        std::memcpy(&rawMato, subData.data() + 4u, 4u);
                                        sr.extra.directionalMaxAngle = std::isfinite(maxAng) ? maxAng : 0.0f;
                                        sr.extra.directionalMaterialId = ResolvePluginFormId(rawMato, selfSlot, out.masterSlots);
                                        sr.hasDnam = true;
                                    }
                                    return true;
                                });
                            }
                        }

                        if (sr.formId != kInvalidFormId)
                        {
                            out.statics.push_back(std::move(sr));
                        }
                    });
            }
            else if (gh.label == kTagLIGH && options.scanLights)
            {
                WalkTopLevelGrupRecords(fileBytes, grupStart, grupEnd, kTagLIGH,
                    [&](const RecordHeader& rh, std::span<const std::uint8_t> rawBody) {
                        if ((rh.flags & kRecFlagIgnored) != 0u) return;
                        ParsedLightRecord lr{};
                        lr.formId = ResolvePluginFormId(rh.formId, selfSlot, out.masterSlots);
                        lr.deleted = (rh.flags & kRecFlagDeleted) != 0u;
                        if (!lr.deleted)
                        {
                            if (const auto payload = ResolveRecordPayload(rh, rawBody, scratch))
                            {
                                ForEachSubrecord(*payload, [&](FourCC subTag, std::span<const std::uint8_t> subData) {
                                    if (subTag == kTagEDID)
                                    {
                                        lr.editorId = ReadZString(subData);
                                    }
                                    else if (subTag == kTagDATA && subData.size() >= 16u)
                                    {
                                        std::uint32_t rawRadius = 0u;
                                        std::memcpy(&rawRadius, subData.data() + 4u, 4u);
                                        std::memcpy(&lr.colorRgba8, subData.data() + 8u, 4u);
                                        std::memcpy(&lr.lighFlags, subData.data() + 12u, 4u);
                                        lr.radius = static_cast<float>(rawRadius);
                                        lr.hasData = true;
                                    }
                                    else if (subTag == kTagFNAM && subData.size() >= 4u)
                                    {
                                        float f = 1.0f;
                                        std::memcpy(&f, subData.data(), 4u);
                                        if (std::isfinite(f) && f >= 0.0f)
                                        {
                                            lr.fade = std::clamp(f, 0.05f, 8.0f);
                                            lr.hasFade = true;
                                        }
                                    }
                                    return true;
                                });
                            }
                        }
                        if (lr.formId != kInvalidFormId)
                        {
                            out.lights.push_back(std::move(lr));
                        }
                    });
            }
            else if (gh.label == kTagTXST && wantTxst)
            {
                WalkTopLevelGrupRecords(fileBytes, grupStart, grupEnd, kTagTXST,
                    [&](const RecordHeader& rh, std::span<const std::uint8_t> rawBody) {
                        if ((rh.flags & kRecFlagIgnored) != 0u) return;
                        ParsedTxstRecord tr{};
                        tr.data.formId = ResolvePluginFormId(rh.formId, selfSlot, out.masterSlots);
                        tr.deleted = (rh.flags & kRecFlagDeleted) != 0u;
                        if (!tr.deleted)
                        {
                            if (const auto payload = ResolveRecordPayload(rh, rawBody, scratch))
                            {
                                std::array<std::string, 8> slots{};
                                ForEachSubrecord(*payload, [&](FourCC subTag, std::span<const std::uint8_t> subData) {
                                    if (subTag == kTagTX00) slots[0] = NormalizeTexturePath(ReadZString(subData));
                                    else if (subTag == kTagTX01) slots[1] = NormalizeTexturePath(ReadZString(subData));
                                    else if (subTag == kTagTX02) slots[2] = NormalizeTexturePath(ReadZString(subData));
                                    else if (subTag == kTagTX03) slots[3] = NormalizeTexturePath(ReadZString(subData));
                                    else if (subTag == kTagTX04) slots[4] = NormalizeTexturePath(ReadZString(subData));
                                    else if (subTag == kTagTX05) slots[5] = NormalizeTexturePath(ReadZString(subData));
                                    else if (subTag == kTagTX06) slots[6] = NormalizeTexturePath(ReadZString(subData));
                                    else if (subTag == kTagTX07) slots[7] = NormalizeTexturePath(ReadZString(subData));
                                    else if (subTag == kTagDNAM && subData.size() >= 2u)
                                    {
                                        std::memcpy(&tr.data.flags, subData.data(), 2u);
                                    }
                                    return true;
                                });

                                tr.data.diffusePath = std::move(slots[0]);
                                tr.data.normalPath = std::move(slots[1]);
                                tr.data.glowOrEnvPath = std::move(slots[3]);

                                // Prefer an explicit *_rmaos.dds path across TX05 / TX02 / TX06 / TX07,
                                // else TX05, else TX02.
                                const std::size_t rmaosCandidates[4] = { 5u, 2u, 6u, 7u };
                                for (const std::size_t c : rmaosCandidates)
                                {
                                    if (!slots[c].empty() && EndsWithAscii(slots[c], "_rmaos.dds"))
                                    {
                                        tr.data.rmaosOrSpecPath = slots[c];
                                        break;
                                    }
                                }
                                if (tr.data.rmaosOrSpecPath.empty())
                                {
                                    if (!slots[5].empty()) tr.data.rmaosOrSpecPath = std::move(slots[5]);
                                    else if (!slots[2].empty()) tr.data.rmaosOrSpecPath = std::move(slots[2]);
                                }
                            }
                        }
                        if (tr.data.formId != kInvalidFormId)
                        {
                            out.txsts.push_back(std::move(tr));
                        }
                    });
            }
            else if (gh.label == kTagLTEX && (options.scanLandscape || options.scanGrass))
            {
                WalkTopLevelGrupRecords(fileBytes, grupStart, grupEnd, kTagLTEX,
                    [&](const RecordHeader& rh, std::span<const std::uint8_t> rawBody) {
                        if ((rh.flags & kRecFlagIgnored) != 0u) return;
                        ParsedLtexRecord lr{};
                        lr.data.formId = ResolvePluginFormId(rh.formId, selfSlot, out.masterSlots);
                        lr.deleted = (rh.flags & kRecFlagDeleted) != 0u;
                        if (!lr.deleted)
                        {
                            if (const auto payload = ResolveRecordPayload(rh, rawBody, scratch))
                            {
                                ForEachSubrecord(*payload, [&](FourCC subTag, std::span<const std::uint8_t> subData) {
                                    if (subTag == kTagEDID)
                                    {
                                        lr.data.editorId = ReadZString(subData);
                                    }
                                    else if (subTag == kTagTNAM && subData.size() >= 4u)
                                    {
                                        std::uint32_t rawTxst = 0u;
                                        std::memcpy(&rawTxst, subData.data(), 4u);
                                        lr.data.textureSetFormId = ResolvePluginFormId(rawTxst, selfSlot, out.masterSlots);
                                    }
                                    else if (subTag == kTagHNAM && subData.size() >= 2u)
                                    {
                                        if (subData.size() >= 3u)
                                        {
                                            lr.data.friction = subData[1];
                                            lr.data.restitution = subData[2];
                                        }
                                        else
                                        {
                                            lr.data.friction = subData[0];
                                            lr.data.restitution = subData[1];
                                        }
                                    }
                                    else if (subTag == kTagSNAM && subData.size() >= 1u)
                                    {
                                        lr.data.specularExponent = subData[0];
                                    }
                                    else if (subTag == kTagGNAM && subData.size() >= 4u)
                                    {
                                        std::uint32_t rawGrass = 0u;
                                        std::memcpy(&rawGrass, subData.data(), 4u);
                                        const FormId grassId = ResolvePluginFormId(rawGrass, selfSlot, out.masterSlots);
                                        if (grassId != kInvalidFormId)
                                        {
                                            lr.data.grassFormIds.push_back(grassId);
                                        }
                                    }
                                    return true;
                                });
                            }
                        }
                        if (lr.data.formId != kInvalidFormId)
                        {
                            out.ltexs.push_back(std::move(lr));
                        }
                    });
            }
            else if (gh.label == kTagGRAS && options.scanGrass)
            {
                WalkTopLevelGrupRecords(fileBytes, grupStart, grupEnd, kTagGRAS,
                    [&](const RecordHeader& rh, std::span<const std::uint8_t> rawBody) {
                        if ((rh.flags & kRecFlagIgnored) != 0u) return;
                        ParsedGrassRecord gr{};
                        gr.data.formId = ResolvePluginFormId(rh.formId, selfSlot, out.masterSlots);
                        gr.deleted = (rh.flags & kRecFlagDeleted) != 0u;
                        if (!gr.deleted)
                        {
                            if (const auto payload = ResolveRecordPayload(rh, rawBody, scratch))
                            {
                                ForEachSubrecord(*payload, [&](FourCC subTag, std::span<const std::uint8_t> subData) {
                                    if (subTag == kTagEDID)
                                    {
                                        gr.data.editorId = ReadZString(subData);
                                        gr.hasEditorId = !gr.data.editorId.empty();
                                    }
                                    else if (subTag == kTagMODL)
                                    {
                                        gr.data.modelPath = NormalizeModelPath(ReadZString(subData));
                                        gr.hasModel = !gr.data.modelPath.empty();
                                    }
                                    else if (subTag == kTagDATA && subData.size() >= 29u)
                                    {
                                        gr.data.density = subData[0];
                                        gr.data.minSlope = subData[1];
                                        gr.data.maxSlope = subData[2];
                                        std::memcpy(&gr.data.unitsFromWater, subData.data() + 4u, 2u);
                                        std::memcpy(&gr.data.unitsFromWaterType, subData.data() + 8u, 4u);
                                        float posRange = 0.0f;
                                        float heightRange = 0.0f;
                                        float colorRange = 0.0f;
                                        float wavePeriod = 0.0f;
                                        std::memcpy(&posRange, subData.data() + 12u, 4u);
                                        std::memcpy(&heightRange, subData.data() + 16u, 4u);
                                        std::memcpy(&colorRange, subData.data() + 20u, 4u);
                                        std::memcpy(&wavePeriod, subData.data() + 24u, 4u);
                                        if (std::isfinite(posRange)) gr.data.posRange = posRange;
                                        if (std::isfinite(heightRange)) gr.data.heightRange = heightRange;
                                        if (std::isfinite(colorRange)) gr.data.colorRange = colorRange;
                                        if (std::isfinite(wavePeriod)) gr.data.wavePeriod = wavePeriod;
                                        gr.data.flags = subData[28];
                                        gr.hasData = true;
                                    }
                                    return true;
                                });
                            }
                        }
                        if (gr.data.formId != kInvalidFormId)
                        {
                            out.grasses.push_back(std::move(gr));
                        }
                    });
            }
            else if (gh.label == kTagMATO && options.scanStatics)
            {
                WalkTopLevelGrupRecords(fileBytes, grupStart, grupEnd, kTagMATO,
                    [&](const RecordHeader& rh, std::span<const std::uint8_t> rawBody) {
                        if ((rh.flags & kRecFlagIgnored) != 0u) return;
                        ParsedMatoRecord mr{};
                        mr.formId = ResolvePluginFormId(rh.formId, selfSlot, out.masterSlots);
                        mr.deleted = (rh.flags & kRecFlagDeleted) != 0u;
                        if (!mr.deleted)
                        {
                            if (const auto payload = ResolveRecordPayload(rh, rawBody, scratch))
                            {
                                ForEachSubrecord(*payload, [&](FourCC subTag, std::span<const std::uint8_t> subData) {
                                    if (subTag == kTagEDID)
                                    {
                                        mr.editorIdLower = LowerAscii(ReadZString(subData));
                                        return false;
                                    }
                                    return true;
                                });
                            }
                        }
                        if (mr.formId != kInvalidFormId)
                        {
                            out.matos.push_back(std::move(mr));
                        }
                    });
            }
            else if (gh.label == kTagWRLD)
            {
                out.wrldGrupOffset = grupStart;
                out.wrldGrupEnd = grupEnd;
                ParseWrldTopGrupHeaders(fileBytes, grupStart, grupEnd, selfSlot, out.masterSlots, out.worlds, scratch);
            }
        }

        pos = grupEnd;
    }

    return out;
}

void ParseLandRecordPayload(
    std::span<const std::uint8_t> payload,
    const PluginSlot& selfSlot,
    std::span<const PluginSlot* const> masterSlots,
    LandCellData& out)
{
    out.colors.fill(255u);
    out.baseTextures.fill(kInvalidFormId);

    std::size_t currentAlphaLayerIdx = std::string::npos;

    ForEachSubrecord(payload, [&](FourCC subTag, std::span<const std::uint8_t> subData) {
        if (subTag == kTagVHGT)
        {
            if (TerrainBuilder::DecodeVhgtHeights(subData, out.heights))
            {
                out.hasHeights = true;
            }
        }
        else if (subTag == kTagVNML && subData.size() >= kLandVertCount * 3u)
        {
            std::memcpy(out.normals.data(), subData.data(), kLandVertCount * 3u);
            out.hasNormals = true;
        }
        else if (subTag == kTagVCLR && subData.size() >= kLandVertCount * 3u)
        {
            std::memcpy(out.colors.data(), subData.data(), kLandVertCount * 3u);
            out.hasColors = true;
        }
        else if (subTag == kTagBTXT && subData.size() >= 8u)
        {
            std::uint32_t rawLtex = 0u;
            std::memcpy(&rawLtex, subData.data(), 4u);
            const std::uint8_t quad = subData[4];
            if (quad < 4u)
            {
                FormId resolved = ResolvePluginFormId(rawLtex, selfSlot, masterSlots);
                if (resolved == kInvalidFormId)
                {
                    resolved = kSkyrimDefaultLandTextureFormId;
                }
                out.baseTextures[quad] = resolved;
            }
            currentAlphaLayerIdx = std::string::npos;
        }
        else if (subTag == kTagATXT && subData.size() >= 8u)
        {
            std::uint32_t rawLtex = 0u;
            std::uint16_t layerIndex = 0u;
            std::memcpy(&rawLtex, subData.data(), 4u);
            const std::uint8_t quad = subData[4];
            std::memcpy(&layerIndex, subData.data() + 6u, 2u);
            if (quad < 4u)
            {
                FormId resolved = ResolvePluginFormId(rawLtex, selfSlot, masterSlots);
                if (resolved == kInvalidFormId)
                {
                    resolved = kSkyrimDefaultLandTextureFormId;
                }
                LandQuadLayer layer{};
                layer.landTextureFormId = resolved;
                layer.quadrant = quad;
                layer.layerIndex = layerIndex;
                currentAlphaLayerIdx = out.alphaLayers.size();
                out.alphaLayers.push_back(layer);
            }
            else
            {
                currentAlphaLayerIdx = std::string::npos;
            }
        }
        else if (subTag == kTagVTXT && currentAlphaLayerIdx < out.alphaLayers.size())
        {
            LandQuadLayer& layer = out.alphaLayers[currentAlphaLayerIdx];
            for (std::size_t off = 0u; off + 8u <= subData.size(); off += 8u)
            {
                std::uint16_t vPos = 0u;
                float opacity = 0.0f;
                std::memcpy(&vPos, subData.data() + off, 2u);
                std::memcpy(&opacity, subData.data() + off + 4u, 4u);
                if (vPos < kLandQuadVertCount && std::isfinite(opacity))
                {
                    const float clamped = std::clamp(opacity, 0.0f, 1.0f);
                    layer.weights[vPos] = static_cast<std::uint8_t>(std::lround(clamped * 255.0f));
                }
            }
        }
        return true;
    });
}

struct Pass2WalkContext
{
    const PluginSlot& selfSlot;
    std::span<const PluginSlot* const> masterSlots;
    const std::unordered_set<FormId>& knownTreeIds;
    const std::unordered_set<FormId>& knownStaticIds;
    const std::unordered_set<FormId>& knownVfxIds;
    const std::unordered_set<FormId>& knownLightIds;
    bool scanRefrs = true;
    bool scanLandscape = true;
    Pass2PluginOutput& out;
    std::vector<std::uint8_t>& scratch;
};

void WalkWorldChildren(
    std::span<const std::uint8_t> fileBytes,
    std::size_t begin,
    std::size_t end,
    WorldspaceId currentWorld,
    FormId currentCellFormId,
    bool hasCurrentCellGrid,
    CellCoord currentCellGrid,
    Pass2WalkContext& ctx,
    int depth)
{
    if (depth > 12)
    {
        return;
    }

    // Track last CELL seen at this GRUP level so the immediately following GRUP(6) knows its grid.
    FormId lastCellFormId = currentCellFormId;
    bool lastCellHasGrid = hasCurrentCellGrid;
    CellCoord lastCellGrid = currentCellGrid;

    std::size_t pos = begin;
    while (pos + kRecordHeaderSize <= end)
    {
        FourCC tag = 0u;
        std::memcpy(&tag, fileBytes.data() + pos, 4u);

        if (tag == kTagGRUP)
        {
            GrupHeader gh{};
            std::memcpy(&gh, fileBytes.data() + pos, sizeof(gh));
            if (gh.groupSize < kRecordHeaderSize || pos + gh.groupSize > end)
            {
                break;
            }
            const std::size_t childStart = pos + kRecordHeaderSize;
            const std::size_t childEnd = pos + gh.groupSize;

            if (gh.groupType == 1)
            {
                const WorldspaceId ws = ResolvePluginFormId(gh.label, ctx.selfSlot, ctx.masterSlots);
                if (ws != kInvalidFormId)
                {
                    WalkWorldChildren(
                        fileBytes, childStart, childEnd, ws,
                        kInvalidFormId, false, {}, ctx, depth + 1);
                }
            }
            else if (gh.groupType == 4 || gh.groupType == 5)
            {
                WalkWorldChildren(
                    fileBytes, childStart, childEnd, currentWorld,
                    kInvalidFormId, false, {}, ctx, depth + 1);
            }
            else if (gh.groupType == 6 || gh.groupType == 8 || gh.groupType == 9)
            {
                const FormId groupCellId = ResolvePluginFormId(gh.label, ctx.selfSlot, ctx.masterSlots);
                const bool gridMatches = lastCellHasGrid && (groupCellId == lastCellFormId);
                WalkWorldChildren(
                    fileBytes, childStart, childEnd, currentWorld,
                    groupCellId != kInvalidFormId ? groupCellId : lastCellFormId,
                    gridMatches,
                    gridMatches ? lastCellGrid : CellCoord{},
                    ctx,
                    depth + 1);
            }

            pos = childEnd;
            continue;
        }

        RecordHeader rh{};
        std::memcpy(&rh, fileBytes.data() + pos, sizeof(rh));
        const std::size_t nextPos = pos + kRecordHeaderSize + rh.dataSize;
        if (nextPos <= pos || nextPos > end)
        {
            break;
        }

        if (rh.type == kTagCELL && currentWorld != kInvalidFormId && ctx.scanLandscape)
        {
            const FormId cellId = ResolvePluginFormId(rh.formId, ctx.selfSlot, ctx.masterSlots);
            lastCellFormId = cellId;
            lastCellHasGrid = false;
            lastCellGrid = {};

            if (cellId != kInvalidFormId &&
                (rh.flags & (kRecFlagDeleted | kRecFlagIgnored)) == 0u)
            {
                if (const auto payload = ResolveRecordPayload(
                        rh, fileBytes.subspan(pos + kRecordHeaderSize, rh.dataSize), ctx.scratch))
                {
                    ParsedCellInfo ci{};
                    ci.worldspaceId = currentWorld;
                    ci.cellFormId = cellId;
                    ci.isPersistentCell = (rh.flags & kRecFlagPersistent) != 0u;

                    ForEachSubrecord(*payload, [&](FourCC subTag, std::span<const std::uint8_t> subData) {
                        if (subTag == kTagXCLC && subData.size() >= 8u)
                        {
                            std::memcpy(&ci.grid.x, subData.data(), 4u);
                            std::memcpy(&ci.grid.y, subData.data() + 4u, 4u);
                            ci.hasGrid = true;
                        }
                        else if (subTag == kTagXCLW && subData.size() >= 4u)
                        {
                            ci.sawXclw = true;
                            float wh = 0.0f;
                            std::memcpy(&wh, subData.data(), 4u);
                            if (IsValidWaterOrLandHeight(wh))
                            {
                                ci.waterHeight = wh;
                                ci.hasWaterHeight = true;
                            }
                        }
                        return true;
                    });

                    if (ci.hasGrid && !ci.isPersistentCell)
                    {
                        lastCellHasGrid = true;
                        lastCellGrid = ci.grid;
                    }
                    if (ci.hasGrid || ci.sawXclw)
                    {
                        ctx.out.cells.push_back(ci);
                    }
                }
            }
        }
        else if (rh.type == kTagLAND && currentWorld != kInvalidFormId && ctx.scanLandscape)
        {
            if ((rh.flags & (kRecFlagDeleted | kRecFlagIgnored)) == 0u)
            {
                if (const auto payload = ResolveRecordPayload(
                        rh, fileBytes.subspan(pos + kRecordHeaderSize, rh.dataSize), ctx.scratch))
                {
                    ParsedLandRecord lr{};
                    lr.worldspaceId = currentWorld;
                    lr.parentCellFormId = currentCellFormId;
                    lr.hasInlineGrid = hasCurrentCellGrid;
                    lr.inlineGrid = currentCellGrid;
                    ParseLandRecordPayload(*payload, ctx.selfSlot, ctx.masterSlots, lr.data);
                    if (lr.data.hasHeights || lr.data.hasNormals || lr.data.hasColors ||
                        !lr.data.alphaLayers.empty() ||
                        lr.data.baseTextures[0] != kInvalidFormId ||
                        lr.data.baseTextures[1] != kInvalidFormId ||
                        lr.data.baseTextures[2] != kInvalidFormId ||
                        lr.data.baseTextures[3] != kInvalidFormId)
                    {
                        ctx.out.lands.push_back(std::move(lr));
                    }
                }
            }
        }
        else if (rh.type == kTagREFR && currentWorld != kInvalidFormId && ctx.scanRefrs)
        {
            const FormId refId = ResolvePluginFormId(rh.formId, ctx.selfSlot, ctx.masterSlots);
            const bool isDeleted = (rh.flags & kRecFlagDeleted) != 0u;
            const bool isMasterOverride = ((rh.formId >> 24u) & 0xFFu) < ctx.masterSlots.size();

            if (refId != kInvalidFormId && (rh.flags & kRecFlagIgnored) == 0u)
            {
                if (isDeleted)
                {
                    if (isMasterOverride)
                    {
                        ParsedRefrOp op{};
                        op.worldspaceId = currentWorld;
                        op.refFormId = refId;
                        op.flags = static_cast<std::uint16_t>(PlacementFlags::Deleted);
                        op.isDeletedTombstone = true;
                        ctx.out.ops.push_back(op);
                    }
                }
                else
                {
                    const auto payload = ResolveRecordPayload(
                        rh, fileBytes.subspan(pos + kRecordHeaderSize, rh.dataSize), ctx.scratch);
                    if (payload)
                    {
                        ParsedRefrOp op{};
                        op.worldspaceId = currentWorld;
                        op.refFormId = refId;
                        op.scale = 1.0f;
                        if ((rh.flags & kRecFlagInitiallyDisabled) != 0u)
                        {
                            op.flags |= static_cast<std::uint16_t>(PlacementFlags::InitiallyDisabled);
                        }
                        if ((rh.flags & kRecFlagPersistent) != 0u)
                        {
                            op.flags |= static_cast<std::uint16_t>(PlacementFlags::Persistent);
                        }

                        bool hasBaseName = false;
                        bool hasData = false;
                        ForEachSubrecord(*payload, [&](FourCC subTag, std::span<const std::uint8_t> subData) {
                            if (subTag == kTagNAME && subData.size() >= 4u)
                            {
                                std::uint32_t rawName = 0u;
                                std::memcpy(&rawName, subData.data(), 4u);
                                op.baseFormId = ResolvePluginFormId(rawName, ctx.selfSlot, ctx.masterSlots);
                                hasBaseName = true;
                                if (ctx.knownTreeIds.contains(op.baseFormId))
                                {
                                    op.targetKind = RefrTargetKind::Tree;
                                }
                                else if (ctx.knownStaticIds.contains(op.baseFormId))
                                {
                                    op.targetKind = RefrTargetKind::Static;
                                }
                                else if (ctx.knownVfxIds.contains(op.baseFormId))
                                {
                                    op.targetKind = RefrTargetKind::Vfx;
                                }
                                else if (ctx.knownLightIds.contains(op.baseFormId))
                                {
                                    op.targetKind = RefrTargetKind::Light;
                                }
                                else
                                {
                                    return false; // Not a tracked tree, static, door, VFX, or light -> stop immediately
                                }
                            }
                            else if (subTag == kTagDATA && subData.size() >= 24u)
                            {
                                float d[6]{};
                                std::memcpy(d, subData.data(), 24u);
                                op.position = { d[0], d[1], d[2] };
                                op.rotation = { d[3], d[4], d[5] };
                                hasData = true;
                            }
                            else if (subTag == kTagXSCL && subData.size() >= 4u)
                            {
                                std::memcpy(&op.scale, subData.data(), 4u);
                            }
                            else if (subTag == kTagXESP && subData.size() >= 5u)
                            {
                                std::uint32_t rawParent = 0u;
                                std::memcpy(&rawParent, subData.data(), 4u);
                                op.enableParentFormId = ResolvePluginFormId(rawParent, ctx.selfSlot, ctx.masterSlots);
                                if ((subData[4] & 0x01u) != 0u)
                                {
                                    op.flags |= static_cast<std::uint16_t>(PlacementFlags::EnableParentOpposite);
                                }
                            }
                            return true;
                        });

                        if (op.targetKind != RefrTargetKind::None && hasData)
                        {
                            ctx.out.ops.push_back(op);
                        }
                        else if (hasBaseName && op.targetKind == RefrTargetKind::None && isMasterOverride)
                        {
                            ParsedRefrOp tomb{};
                            tomb.worldspaceId = currentWorld;
                            tomb.refFormId = refId;
                            tomb.flags = static_cast<std::uint16_t>(PlacementFlags::Deleted);
                            tomb.isDeletedTombstone = true;
                            ctx.out.ops.push_back(tomb);
                        }
                    }
                }
            }
        }

        pos = nextPos;
    }
}

Pass2PluginOutput RunPass2OnPlugin(
    const PluginSlot& selfSlot,
    const Pass1PluginOutput& p1,
    const std::unordered_set<FormId>& knownTreeIds,
    const std::unordered_set<FormId>& knownStaticIds,
    const std::unordered_set<FormId>& knownVfxIds,
    const std::unordered_set<FormId>& knownLightIds,
    bool scanRefrs,
    bool scanLandscape)
{
    Pass2PluginOutput out{};
    if (!p1.loaded || p1.wrldGrupEnd <= p1.wrldGrupOffset)
    {
        return out;
    }

    const auto fileBytesOpt = ReadWholeFile(selfSlot.fullPath);
    if (!fileBytesOpt || p1.wrldGrupEnd > fileBytesOpt->size())
    {
        return out;
    }
    const std::span<const std::uint8_t> fileBytes(*fileBytesOpt);
    std::vector<std::uint8_t> scratch;

    Pass2WalkContext ctx{
        selfSlot,
        p1.masterSlots,
        knownTreeIds,
        knownStaticIds,
        knownVfxIds,
        knownLightIds,
        scanRefrs,
        scanLandscape,
        out,
        scratch
    };

    WalkWorldChildren(
        fileBytes,
        p1.wrldGrupOffset,
        p1.wrldGrupEnd,
        kInvalidFormId,
        kInvalidFormId,
        false,
        {},
        ctx,
        0);

    return out;
}

[[nodiscard]] bool PeekPluginIsLightFlag(const std::filesystem::path& path, std::string_view lowerName)
{
    if (EndsWithAscii(lowerName, ".esl"))
    {
        return true;
    }
    std::ifstream in(path, std::ios::binary);
    if (!in)
    {
        return false;
    }
    RecordHeader hdr{};
    in.read(reinterpret_cast<char*>(&hdr), sizeof(hdr));
    if (!in.good() || hdr.type != kTagTES4)
    {
        return false;
    }
    return (hdr.flags & kRecFlagEslLight) != 0u;
}
} // namespace

FormId ResolvePluginFormId(
    std::uint32_t rawFormId,
    const PluginSlot& selfSlot,
    std::span<const PluginSlot* const> masterSlots) noexcept
{
    if (rawFormId == kInvalidFormId)
    {
        return kInvalidFormId;
    }

    const std::uint32_t modIndex = (rawFormId >> 24u) & 0xFFu;
    const std::uint32_t localId = rawFormId & 0x00FFFFFFu;

    const PluginSlot* target = nullptr;
    if (modIndex < masterSlots.size())
    {
        target = masterSlots[modIndex];
    }
    else
    {
        target = &selfSlot;
    }

    if (!target)
    {
        return kInvalidFormId;
    }

    if (target->isLight)
    {
        const std::uint32_t lightSlot = static_cast<std::uint32_t>(target->slotIndex) & 0xFFFu;
        return 0xFE000000u | (lightSlot << 12u) | (localId & 0x0FFFu);
    }

    const std::uint32_t normalSlot = static_cast<std::uint32_t>(target->slotIndex) & 0xFFu;
    return (normalSlot << 24u) | localId;
}

std::vector<std::string> PluginScanner::ParsePluginsTxt(std::string_view contents)
{
    std::vector<std::string> active;

    if (contents.size() >= 3u &&
        static_cast<unsigned char>(contents[0]) == 0xEFu &&
        static_cast<unsigned char>(contents[1]) == 0xBBu &&
        static_cast<unsigned char>(contents[2]) == 0xBFu)
    {
        contents.remove_prefix(3u);
    }

    std::size_t pos = 0u;
    while (pos < contents.size())
    {
        const std::size_t nextNl = contents.find('\n', pos);
        const std::string_view rawLine =
            nextNl == std::string_view::npos ? contents.substr(pos) : contents.substr(pos, nextNl - pos);
        pos = nextNl == std::string_view::npos ? contents.size() : nextNl + 1u;

        const std::string_view line = TrimAscii(rawLine);
        if (line.empty() || line.front() == '#')
        {
            continue;
        }
        if (line.front() == '*')
        {
            const std::string_view name = TrimAscii(line.substr(1u));
            if (!name.empty())
            {
                active.emplace_back(name);
            }
        }
    }

    return active;
}

std::vector<std::string> PluginScanner::ParseLoadOrderTxt(std::string_view contents)
{
    std::vector<std::string> ordered;

    if (contents.size() >= 3u &&
        static_cast<unsigned char>(contents[0]) == 0xEFu &&
        static_cast<unsigned char>(contents[1]) == 0xBBu &&
        static_cast<unsigned char>(contents[2]) == 0xBFu)
    {
        contents.remove_prefix(3u);
    }

    std::size_t pos = 0u;
    while (pos < contents.size())
    {
        const std::size_t nextNl = contents.find('\n', pos);
        const std::string_view rawLine =
            nextNl == std::string_view::npos ? contents.substr(pos) : contents.substr(pos, nextNl - pos);
        pos = nextNl == std::string_view::npos ? contents.size() : nextNl + 1u;

        std::string_view line = TrimAscii(rawLine);
        if (line.empty() || line.front() == '#')
        {
            continue;
        }
        if (line.front() == '*')
        {
            line = TrimAscii(line.substr(1u));
        }
        if (!line.empty())
        {
            ordered.emplace_back(line);
        }
    }

    return ordered;
}

std::vector<PluginSlot> PluginScanner::BuildLoadOrder(
    const std::filesystem::path& dataDir,
    std::span<const std::string> orderedPluginNames,
    bool prependImplicitBaseMasters)
{
    std::unordered_map<std::string, std::filesystem::path> filesByLowerName;
    std::error_code ec;
    if (std::filesystem::is_directory(dataDir, ec))
    {
        std::filesystem::directory_iterator dirIt(
            dataDir, std::filesystem::directory_options::skip_permission_denied, ec);
        const std::filesystem::directory_iterator dirEnd;
        for (; !ec && dirIt != dirEnd; dirIt.increment(ec))
        {
            std::error_code fileEc;
            if (!dirIt->is_regular_file(fileEc) || fileEc)
            {
                continue;
            }
            const std::string lower = LowerAscii(PathToUtf8(dirIt->path().filename()));
            if (EndsWithAscii(lower, ".esm") || EndsWithAscii(lower, ".esp") || EndsWithAscii(lower, ".esl"))
            {
                filesByLowerName.emplace(lower, dirIt->path());
            }
        }
    }

    std::vector<std::string> combinedNames;
    combinedNames.reserve(orderedPluginNames.size() + 10u);
    std::unordered_set<std::string> seen;

    if (prependImplicitBaseMasters)
    {
        static constexpr const char* kBaseMasters[] = {
            "skyrim.esm",
            "update.esm",
            "dawnguard.esm",
            "hearthfires.esm",
            "dragonborn.esm",
            "ccbgssse001-fish.esm",
            "ccqdrsse001-survivalmode.esl",
            "ccbgssse037-curios.esl",
            "ccbgssse025-advdsgs.esm",
            "_resourcepack.esl"
        };
        for (const char* base : kBaseMasters)
        {
            if (filesByLowerName.contains(base) && seen.insert(base).second)
            {
                combinedNames.emplace_back(base);
            }
        }
    }

    for (const std::string& rawName : orderedPluginNames)
    {
        const std::string lower = LowerAscii(TrimAscii(rawName));
        if (!lower.empty() && seen.insert(lower).second)
        {
            combinedNames.push_back(lower);
        }
    }

    std::vector<PluginSlot> slots;
    slots.reserve(combinedNames.size());
    std::uint16_t nextNormal = 0u;
    std::uint16_t nextLight = 0u;

    for (const std::string& lowerName : combinedNames)
    {
        const auto it = filesByLowerName.find(lowerName);
        if (it == filesByLowerName.end())
        {
            continue;
        }
        const bool isLight = PeekPluginIsLightFlag(it->second, lowerName);
        PluginSlot slot{};
        slot.name = lowerName;
        slot.fullPath = it->second;
        slot.isLight = isLight;
        slot.slotIndex = isLight ? nextLight++ : nextNormal++;
        slots.push_back(std::move(slot));
    }

    return slots;
}

std::vector<LoadOrderPluginStamp> PluginScanner::CollectPluginStamps(std::span<const PluginSlot> loadOrder)
{
    std::vector<LoadOrderPluginStamp> stamps;
    stamps.reserve(loadOrder.size());
    std::error_code ec;

    for (const PluginSlot& slot : loadOrder)
    {
        LoadOrderPluginStamp st{};
        st.filename = slot.name;
        st.slotIndex = slot.slotIndex;
        st.isLight = slot.isLight;
        const auto fsize = std::filesystem::file_size(slot.fullPath, ec);
        if (!ec)
        {
            st.fileSize = fsize;
        }
        ec.clear();
        const auto mtime = std::filesystem::last_write_time(slot.fullPath, ec);
        if (!ec)
        {
            st.mtimeSeconds = std::chrono::duration_cast<std::chrono::seconds>(
                mtime.time_since_epoch()).count();
        }
        ec.clear();
        stamps.push_back(std::move(st));
    }

    return stamps;
}

PluginScanResult PluginScanner::ScanLoadOrder(
    const std::filesystem::path& /*dataDir*/,
    std::span<const PluginSlot> loadOrder,
    const PluginScanOptions& options) const
{
    const auto t0 = std::chrono::steady_clock::now();

    PluginScanResult result{};
    if (loadOrder.empty())
    {
        result.ok = false;
        result.error = "Empty load order.";
        return result;
    }

    const auto stamps = CollectPluginStamps(loadOrder);
    result.index.loadOrderFingerprint = ComputeLoadOrderFingerprint(stamps);

    std::unordered_map<std::string, const PluginSlot*> slotByLowerName;
    slotByLowerName.reserve(loadOrder.size());
    for (const PluginSlot& slot : loadOrder)
    {
        slotByLowerName.emplace(LowerAscii(slot.name), &slot);
    }

    const std::uint32_t hwThreads = std::max(1u, std::thread::hardware_concurrency());
    const std::uint32_t workerCount =
        options.workerThreads == 0u ? std::min(hwThreads, 16u) : std::min(options.workerThreads, 32u);
    const std::uint32_t numThreads = std::min<std::uint32_t>(
        workerCount, static_cast<std::uint32_t>(loadOrder.size()));

    // -----------------------------------------------------------------------
    // Pass 1 (parallel): TES4 MAST, TREE, STAT/MSTT/ACTI, TXST, LTEX, MATO, WRLD
    // -----------------------------------------------------------------------
    std::vector<Pass1PluginOutput> pass1(loadOrder.size());
    {
        std::atomic<std::size_t> nextIdx{ 0u };
        std::vector<std::jthread> workers;
        workers.reserve(numThreads);
        for (std::uint32_t w = 0u; w < numThreads; ++w)
        {
            workers.emplace_back([&]() {
                while (true)
                {
                    const std::size_t i = nextIdx.fetch_add(1u, std::memory_order_relaxed);
                    if (i >= loadOrder.size())
                    {
                        break;
                    }
                    pass1[i] = RunPass1OnPlugin(loadOrder[i], slotByLowerName, options);
                }
            });
        }
    }

    // Merge Pass 1 in exact load order.
    struct MergedWorldMeta
    {
        std::string editorId;
        bool hasDefaultHeights = false;
        float defaultLandHeight = -2048.0f;
        float defaultWaterHeight = 0.0f;
        WorldspaceId parentWorldspaceId = kInvalidFormId;
        std::uint16_t parentUseFlags = 0u;
        float parentMapScale = 1.0f;
        Vec3 parentOffset{ 0.0f, 0.0f, 0.0f };
    };

    struct MergedStaticEntry
    {
        IndexedBaseModel model{};
        StaticModelExtra extra{};
    };

    std::unordered_map<FormId, IndexedBaseModel> mergedTrees;
    struct MergedLightEntry
    {
        FormId formId = kInvalidFormId;
        std::string editorId;
        float radius = 0.0f;
        float fade = 1.0f;
        std::uint32_t colorRgba8 = 0x00FFFFFFu;
        std::uint32_t lighFlags = 0u;
        bool hasData = false;
    };
    std::unordered_map<FormId, MergedLightEntry> mergedLights;
    std::unordered_map<FormId, MergedStaticEntry> mergedStatics;
    std::unordered_map<FormId, std::string> mergedMatoEdids;
    std::unordered_map<FormId, GrassFormRecord> mergedGrasses;
    std::unordered_map<WorldspaceId, MergedWorldMeta> mergedWorlds;

    for (std::size_t i = 0; i < loadOrder.size(); ++i)
    {
        if (!pass1[i].loaded)
        {
            ++result.stats.pluginsMissing;
            continue;
        }
        ++result.stats.pluginsScanned;

        for (const ParsedWorldRecord& wr : pass1[i].worlds)
        {
            MergedWorldMeta& wm = mergedWorlds[wr.worldspaceId];
            if (!wr.editorId.empty() || wm.editorId.empty())
            {
                wm.editorId = wr.editorId;
            }
            if (wr.hasDefaultHeights)
            {
                wm.defaultLandHeight = wr.defaultLandHeight;
                wm.defaultWaterHeight = wr.defaultWaterHeight;
                wm.hasDefaultHeights = true;
            }
            if (wr.hasParentWorldspace && wr.parentWorldspaceId != kInvalidFormId)
            {
                wm.parentWorldspaceId = wr.parentWorldspaceId;
            }
            if (wr.hasParentUseFlags)
            {
                wm.parentUseFlags = wr.parentUseFlags;
            }
            if (wr.hasParentOffset)
            {
                wm.parentMapScale = wr.parentMapScale;
                wm.parentOffset = wr.parentOffset;
            }
        }

        for (const ParsedTxstRecord& tr : pass1[i].txsts)
        {
            if (tr.deleted)
            {
                result.index.textureSets.erase(tr.data.formId);
            }
            else
            {
                result.index.textureSets[tr.data.formId] = tr.data;
            }
        }

        for (const ParsedLtexRecord& lr : pass1[i].ltexs)
        {
            if (lr.deleted)
            {
                result.index.landTextures.erase(lr.data.formId);
            }
            else
            {
                result.index.landTextures[lr.data.formId] = lr.data;
            }
        }

        for (const ParsedMatoRecord& mr : pass1[i].matos)
        {
            if (mr.deleted)
            {
                mergedMatoEdids.erase(mr.formId);
            }
            else if (!mr.editorIdLower.empty())
            {
                mergedMatoEdids[mr.formId] = mr.editorIdLower;
            }
        }

        for (const ParsedGrassRecord& gr : pass1[i].grasses)
        {
            if (gr.deleted)
            {
                mergedGrasses.erase(gr.data.formId);
                continue;
            }
            GrassFormRecord& dst = mergedGrasses[gr.data.formId];
            dst.formId = gr.data.formId;
            if (gr.hasEditorId)
            {
                dst.editorId = gr.data.editorId;
            }
            if (gr.hasModel)
            {
                dst.modelPath = gr.data.modelPath;
            }
            if (gr.hasData)
            {
                dst.density = gr.data.density;
                dst.minSlope = gr.data.minSlope;
                dst.maxSlope = gr.data.maxSlope;
                dst.unitsFromWater = gr.data.unitsFromWater;
                dst.unitsFromWaterType = gr.data.unitsFromWaterType;
                dst.posRange = gr.data.posRange;
                dst.heightRange = gr.data.heightRange;
                dst.colorRange = gr.data.colorRange;
                dst.wavePeriod = gr.data.wavePeriod;
                dst.flags = gr.data.flags;
            }
        }

        for (const ParsedTreeRecord& tr : pass1[i].trees)
        {
            if (tr.deleted)
            {
                mergedTrees.erase(tr.formId);
                continue;
            }
            IndexedBaseModel& model = mergedTrees[tr.formId];
            model.baseFormId = tr.formId;
            model.kind = BaseFormKind::Tree;
            if (tr.hasEditorId)
            {
                model.editorId = tr.editorId;
            }
            if (tr.hasModel)
            {
                model.modelPath = tr.modelPath;
            }
            if (tr.hasBounds)
            {
                model.localBounds = tr.localBounds;
            }
        }

        for (const ParsedStaticRecord& sr : pass1[i].statics)
        {
            if (sr.deleted)
            {
                mergedStatics.erase(sr.formId);
                continue;
            }
            MergedStaticEntry& entry = mergedStatics[sr.formId];
            entry.model.baseFormId = sr.formId;
            entry.model.kind = sr.kind;
            if (sr.hasEditorId)
            {
                entry.model.editorId = sr.editorId;
            }
            if (sr.hasModel)
            {
                entry.model.modelPath = sr.modelPath;
            }
            if (sr.hasBounds)
            {
                entry.model.localBounds = sr.localBounds;
            }
            entry.extra.hasDistantLodFlag = sr.extra.hasDistantLodFlag;
            if (sr.hasMnam)
            {
                entry.extra.lodMeshPath = sr.extra.lodMeshPath;
            }
            if (sr.hasMods)
            {
                entry.extra.alternateTextures = sr.extra.alternateTextures;
            }
            if (sr.hasDnam)
            {
                entry.extra.directionalMaterialId = sr.extra.directionalMaterialId;
                entry.extra.directionalMaxAngle = sr.extra.directionalMaxAngle;
            }
        }

        for (const ParsedLightRecord& lr : pass1[i].lights)
        {
            if (lr.deleted)
            {
                mergedLights.erase(lr.formId);
                continue;
            }
            MergedLightEntry& le = mergedLights[lr.formId];
            le.formId = lr.formId;
            if (!lr.editorId.empty()) le.editorId = lr.editorId;
            if (lr.hasData)
            {
                le.radius = lr.radius;
                le.colorRgba8 = lr.colorRgba8;
                le.lighFlags = lr.lighFlags;
                le.hasData = true;
            }
            if (lr.hasFade)
            {
                le.fade = lr.fade;
            }
        }
    }

    // Populate sorted M7 GRAS base forms on WorldIndex.
    result.index.grassForms.reserve(mergedGrasses.size());
    for (auto& [fid, gr] : mergedGrasses)
    {
        (void)fid;
        result.index.grassForms.push_back(std::move(gr));
    }
    std::sort(
        result.index.grassForms.begin(),
        result.index.grassForms.end(),
        [](const GrassFormRecord& a, const GrassFormRecord& b) {
            return a.formId < b.formId;
        });
    result.stats.grassFormsFound = result.index.grassForms.size();

    // Resolve parent worldspace default heights when UseLandData/UseWaterData is set or child DNAM was absent.
    for (auto& [wsId, wm] : mergedWorlds)
    {
        if (wm.parentWorldspaceId == kInvalidFormId)
        {
            continue;
        }
        const bool inheritLand = !wm.hasDefaultHeights ||
                                 (wm.parentUseFlags & ParentUseFlags::UseLandData) != 0u;
        const bool inheritWater = !wm.hasDefaultHeights ||
                                  (wm.parentUseFlags & ParentUseFlags::UseWaterData) != 0u;
        if (!inheritLand && !inheritWater)
        {
            continue;
        }
        // Walk parent chain safely with cycle guard.
        WorldspaceId curParent = wm.parentWorldspaceId;
        float accumZ = wm.parentOffset.z;
        std::array<WorldspaceId, 16> visited{};
        std::size_t visitedCount = 0u;
        visited[visitedCount++] = wsId;
        const MergedWorldMeta* resolvedParent = nullptr;
        while (curParent != kInvalidFormId && visitedCount < visited.size())
        {
            bool cycle = false;
            for (std::size_t k = 0u; k < visitedCount; ++k)
            {
                if (visited[k] == curParent)
                {
                    cycle = true;
                    break;
                }
            }
            if (cycle)
            {
                resolvedParent = nullptr;
                break;
            }
            const auto pIt = mergedWorlds.find(curParent);
            if (pIt == mergedWorlds.end())
            {
                break;
            }
            visited[visitedCount++] = curParent;
            resolvedParent = &pIt->second;
            if (pIt->second.hasDefaultHeights ||
                pIt->second.parentWorldspaceId == kInvalidFormId ||
                (pIt->second.parentUseFlags & (ParentUseFlags::UseLandData | ParentUseFlags::UseLodData)) == 0u)
            {
                break;
            }
            accumZ += pIt->second.parentOffset.z;
            curParent = pIt->second.parentWorldspaceId;
        }
        if (resolvedParent)
        {
            if (inheritLand) wm.defaultLandHeight = resolvedParent->defaultLandHeight - accumZ;
            if (inheritWater) wm.defaultWaterHeight = resolvedParent->defaultWaterHeight - accumZ;
        }
    }

    // Resolve directional snow flag from MATO EditorIDs for STAT records.
    for (auto& [fid, entry] : mergedStatics)
    {
        (void)fid;
        if (entry.extra.directionalMaterialId != kInvalidFormId)
        {
            const auto mIt = mergedMatoEdids.find(entry.extra.directionalMaterialId);
            if (mIt != mergedMatoEdids.end() && mIt->second.find("snow") != std::string::npos)
            {
                entry.extra.isDirectionalSnow = true;
            }
        }
    }

    // Assign compact dense modelIndex [0..M-1]: TREE models, then qualifying STAT/MSTT/ACTI/DOOR models,
    // then qualifying M5B VFX models. Parallel `staticExtras` matches `models` 1-to-1.
    std::unordered_map<FormId, std::uint32_t> formToModelIndex;
    std::unordered_set<FormId> knownTreeIds;
    std::unordered_set<FormId> knownStaticIds;
    std::unordered_set<FormId> knownVfxIds;
    std::unordered_set<FormId> knownLightIds;

    std::vector<FormId> sortedTreeIds;
    sortedTreeIds.reserve(mergedTrees.size());
    for (const auto& [fid, m] : mergedTrees)
    {
        if (!m.modelPath.empty())
        {
            sortedTreeIds.push_back(fid);
        }
    }
    std::sort(sortedTreeIds.begin(), sortedTreeIds.end());

    std::vector<FormId> sortedStaticIds;
    std::vector<FormId> sortedVfxIds;
    sortedStaticIds.reserve(mergedStatics.size());
    std::uint64_t doorModelsCount = 0u;
    for (const auto& [fid, entry] : mergedStatics)
    {
        ResolvedRule resolvedRule{};
        const ResolvedRule* rulePtr = nullptr;
        if (options.rules && !options.rules->Empty())
        {
            RuleQuery q{};
            q.modelPath = entry.model.modelPath;
            q.editorId = entry.model.editorId;
            q.formId = entry.model.baseFormId;
            q.kind = entry.model.kind;
            resolvedRule = options.rules->Evaluate(q);
            if (resolvedRule.matchedRuleCount > 0u)
            {
                rulePtr = &resolvedRule;
            }
        }

        const float effectiveMinSpan = (entry.model.kind == BaseFormKind::Door)
            ? options.doorMinSpan
            : options.staticMinSpan;

        if (options.scanStatics &&
            (entry.model.kind != BaseFormKind::Door || options.scanDoors) &&
            IsQualifyingStaticModel(entry.model, entry.extra, effectiveMinSpan, rulePtr))
        {
            sortedStaticIds.push_back(fid);
            if (entry.model.kind == BaseFormKind::Door)
            {
                ++doorModelsCount;
            }
        }
        else if (options.scanVfx && IsQualifyingVfxModel(entry.model, entry.extra, rulePtr))
        {
            sortedVfxIds.push_back(fid);
        }
    }
    std::sort(sortedStaticIds.begin(), sortedStaticIds.end());
    std::sort(sortedVfxIds.begin(), sortedVfxIds.end());

    // Filter qualifying exterior LIGH base forms (exclude carryable torches, negative lights,
    // off-by-default lights, tiny radii, and pitch-black lights).
    constexpr std::uint32_t kLighFlagCanBeCarried = 0x0002u;
    constexpr std::uint32_t kLighFlagNegative = 0x0004u;
    constexpr std::uint32_t kLighFlagOffByDefault = 0x0020u;
    constexpr std::uint32_t kLighFlagFlicker = 0x0008u;
    constexpr std::uint32_t kLighFlagFlickerSlow = 0x0040u;
    constexpr std::uint32_t kLighFlagPulse = 0x0080u;
    constexpr std::uint32_t kLighFlagPulseSlow = 0x0100u;

    std::unordered_map<FormId, MergedLightEntry> qualifyingLights;
    if (options.scanLights)
    {
        qualifyingLights.reserve(mergedLights.size());
        for (const auto& [fid, le] : mergedLights)
        {
            if (!le.hasData) continue;
            if ((le.lighFlags & (kLighFlagCanBeCarried | kLighFlagNegative | kLighFlagOffByDefault)) != 0u) continue;
            if (le.radius < options.lightMinRadius) continue;
            const std::uint32_t r = le.colorRgba8 & 0xFFu;
            const std::uint32_t g = (le.colorRgba8 >> 8u) & 0xFFu;
            const std::uint32_t b = (le.colorRgba8 >> 16u) & 0xFFu;
            if ((r + g + b) < 24u) continue;
            qualifyingLights.emplace(fid, le);
            knownLightIds.insert(fid);
        }
    }

    const std::size_t totalModels = sortedTreeIds.size() + sortedStaticIds.size() + sortedVfxIds.size();
    result.index.models.reserve(totalModels);
    result.index.staticExtras.reserve(totalModels);
    formToModelIndex.reserve(totalModels);
    knownTreeIds.reserve(sortedTreeIds.size());
    knownStaticIds.reserve(sortedStaticIds.size());
    knownVfxIds.reserve(sortedVfxIds.size());

    for (const FormId fid : sortedTreeIds)
    {
        const std::uint32_t idx = static_cast<std::uint32_t>(result.index.models.size());
        formToModelIndex.emplace(fid, idx);
        knownTreeIds.insert(fid);
        result.index.models.push_back(std::move(mergedTrees[fid]));
        result.index.staticExtras.emplace_back();
    }

    for (const FormId fid : sortedStaticIds)
    {
        if (formToModelIndex.contains(fid))
        {
            continue;
        }
        const std::uint32_t idx = static_cast<std::uint32_t>(result.index.models.size());
        formToModelIndex.emplace(fid, idx);
        knownStaticIds.insert(fid);
        auto& entry = mergedStatics[fid];
        result.index.models.push_back(std::move(entry.model));
        result.index.staticExtras.push_back(std::move(entry.extra));
    }

    for (const FormId fid : sortedVfxIds)
    {
        if (formToModelIndex.contains(fid))
        {
            continue;
        }
        const std::uint32_t idx = static_cast<std::uint32_t>(result.index.models.size());
        formToModelIndex.emplace(fid, idx);
        knownVfxIds.insert(fid);
        auto& entry = mergedStatics[fid];
        entry.model.kind = BaseFormKind::Vfx;
        result.index.models.push_back(std::move(entry.model));
        result.index.staticExtras.push_back(std::move(entry.extra));
    }

    result.stats.treeModelsFound = knownTreeIds.size();
    result.stats.staticModelsFound = knownStaticIds.size();
    result.stats.doorModelsFound = doorModelsCount;
    result.stats.vfxModelsFound = knownVfxIds.size();
    result.stats.lightFormsFound = knownLightIds.size();
    result.stats.textureSetsFound = result.index.textureSets.size();
    result.stats.landTexturesFound = result.index.landTextures.size();

    // -----------------------------------------------------------------------
    // Pass 2 (parallel): Exterior WRLD CELL/LAND + REFR placements & tombstones
    // -----------------------------------------------------------------------
    const bool wantRefrs = !knownTreeIds.empty() || !knownStaticIds.empty() ||
                           !knownVfxIds.empty() || !knownLightIds.empty();
    const bool needPass2 = wantRefrs || options.scanLandscape;

    std::vector<Pass2PluginOutput> pass2(loadOrder.size());
    if (needPass2)
    {
        std::atomic<std::size_t> nextIdx{ 0u };
        std::vector<std::jthread> workers;
        workers.reserve(numThreads);
        for (std::uint32_t w = 0u; w < numThreads; ++w)
        {
            workers.emplace_back([&]() {
                while (true)
                {
                    const std::size_t i = nextIdx.fetch_add(1u, std::memory_order_relaxed);
                    if (i >= loadOrder.size())
                    {
                        break;
                    }
                    pass2[i] = RunPass2OnPlugin(
                        loadOrder[i],
                        pass1[i],
                        knownTreeIds,
                        knownStaticIds,
                        knownVfxIds,
                        knownLightIds,
                        wantRefrs,
                        options.scanLandscape);
                }
            });
        }
    }

    // Deterministic load-order override merge for REFRs (trees, statics/doors, VFX, and exterior lights).
    struct ResolvedRef
    {
        WorldspaceId worldspaceId = kInvalidFormId;
        WorldPlacement placement{};
    };
    struct ResolvedLightRef
    {
        WorldspaceId worldspaceId = kInvalidFormId;
        WorldLightPlacement light{};
    };
    std::unordered_map<FormId, ResolvedRef> winningTreeRefs;
    std::unordered_map<FormId, ResolvedRef> winningStaticRefs;
    std::unordered_map<FormId, ResolvedRef> winningVfxRefs;
    std::unordered_map<FormId, ResolvedLightRef> winningLightRefs;
    winningTreeRefs.reserve(65536u);
    if (!knownStaticIds.empty())
    {
        winningStaticRefs.reserve(131072u);
    }
    if (!knownVfxIds.empty())
    {
        winningVfxRefs.reserve(8192u);
    }
    if (!knownLightIds.empty())
    {
        winningLightRefs.reserve(8192u);
    }

    // Deterministic load-order merge for CELL metadata (grid + XCLW water height) and LAND records.
    struct MergedCellMeta
    {
        WorldspaceId worldspaceId = kInvalidFormId;
        CellCoord grid{};
        float waterHeight = std::numeric_limits<float>::quiet_NaN();
        bool hasGrid = false;
        bool hasWaterHeight = false;
    };
    std::unordered_map<FormId, MergedCellMeta> cellMetaByFormId;
    std::unordered_map<WorldCellKey, float, WorldCellKeyHash> cellWaterByCoord;
    std::unordered_map<WorldCellKey, LandCellData, WorldCellKeyHash> winningLands;

    for (const Pass2PluginOutput& p2 : pass2)
    {
        for (const ParsedCellInfo& ci : p2.cells)
        {
            MergedCellMeta& cm = cellMetaByFormId[ci.cellFormId];
            cm.worldspaceId = ci.worldspaceId;
            if (ci.hasGrid && !ci.isPersistentCell)
            {
                cm.grid = ci.grid;
                cm.hasGrid = true;
            }
            if (ci.sawXclw)
            {
                if (ci.hasWaterHeight)
                {
                    cm.waterHeight = ci.waterHeight;
                    cm.hasWaterHeight = true;
                }
                else
                {
                    cm.waterHeight = std::numeric_limits<float>::quiet_NaN();
                    cm.hasWaterHeight = false;
                }
            }
            if (cm.hasGrid)
            {
                const WorldCellKey key{ cm.worldspaceId, cm.grid };
                if (cm.hasWaterHeight)
                {
                    cellWaterByCoord[key] = cm.waterHeight;
                }
                else if (ci.sawXclw)
                {
                    cellWaterByCoord.erase(key);
                }
            }
        }
    }

    for (Pass2PluginOutput& p2 : pass2)
    {
        for (const ParsedRefrOp& op : p2.ops)
        {
            if (op.isDeletedTombstone)
            {
                const std::size_t removed =
                    winningTreeRefs.erase(op.refFormId) +
                    winningStaticRefs.erase(op.refFormId) +
                    winningVfxRefs.erase(op.refFormId) +
                    winningLightRefs.erase(op.refFormId);
                if (removed > 0u)
                {
                    ++result.stats.deletedOverridesApplied;
                }
                continue;
            }

            if (op.targetKind == RefrTargetKind::Light)
            {
                const auto lIt = qualifyingLights.find(op.baseFormId);
                if (lIt == qualifyingLights.end())
                {
                    continue;
                }
                const MergedLightEntry& le = lIt->second;
                WorldLightPlacement lp{};
                lp.refFormId = op.refFormId;
                lp.baseFormId = op.baseFormId;
                lp.enableParentFormId = op.enableParentFormId;
                lp.cell = WorldToCell(op.position);
                lp.position = op.position;
                lp.radius = std::clamp(le.radius * std::clamp(op.scale, 0.25f, 4.0f), 96.0f, 4096.0f);
                lp.fade = le.fade;
                lp.colorRgba8 = le.colorRgba8;
                lp.flags = op.flags;
                std::uint16_t lf = WorldLightFlags::None;
                if ((le.lighFlags & (kLighFlagFlicker | kLighFlagFlickerSlow)) != 0u) lf |= WorldLightFlags::Flicker;
                if ((le.lighFlags & (kLighFlagPulse | kLighFlagPulseSlow)) != 0u) lf |= WorldLightFlags::Pulse;
                const std::uint32_t r = le.colorRgba8 & 0xFFu;
                const std::uint32_t b = (le.colorRgba8 >> 16u) & 0xFFu;
                if (r > b + 40u) lf |= WorldLightFlags::WarmFire;
                lp.lightFlags = lf;

                winningTreeRefs.erase(op.refFormId);
                winningStaticRefs.erase(op.refFormId);
                winningVfxRefs.erase(op.refFormId);
                winningLightRefs[op.refFormId] = ResolvedLightRef{ op.worldspaceId, lp };
                continue;
            }

            const auto mIt = formToModelIndex.find(op.baseFormId);
            if (mIt == formToModelIndex.end())
            {
                continue;
            }

            WorldPlacement pl{};
            pl.refFormId = op.refFormId;
            pl.enableParentFormId = op.enableParentFormId;
            pl.modelIndex = mIt->second;
            pl.cell = WorldToCell(op.position);
            pl.position = op.position;
            pl.rotation = op.rotation;
            pl.scale = std::clamp(op.scale, 0.05f, 20.0f);
            pl.flags = op.flags;
            if (pl.modelIndex < result.index.models.size() &&
                result.index.models[pl.modelIndex].kind == BaseFormKind::Door)
            {
                pl.flags |= static_cast<std::uint16_t>(PlacementFlags::IsDoor);
            }

            if (op.targetKind == RefrTargetKind::Tree)
            {
                winningStaticRefs.erase(op.refFormId);
                winningVfxRefs.erase(op.refFormId);
                winningLightRefs.erase(op.refFormId);
                winningTreeRefs[op.refFormId] = ResolvedRef{ op.worldspaceId, pl };
            }
            else if (op.targetKind == RefrTargetKind::Static)
            {
                winningTreeRefs.erase(op.refFormId);
                winningVfxRefs.erase(op.refFormId);
                winningLightRefs.erase(op.refFormId);
                winningStaticRefs[op.refFormId] = ResolvedRef{ op.worldspaceId, pl };
            }
            else if (op.targetKind == RefrTargetKind::Vfx)
            {
                winningTreeRefs.erase(op.refFormId);
                winningStaticRefs.erase(op.refFormId);
                winningLightRefs.erase(op.refFormId);
                winningVfxRefs[op.refFormId] = ResolvedRef{ op.worldspaceId, pl };
            }
        }

        for (ParsedLandRecord& lr : p2.lands)
        {
            bool hasCoord = lr.hasInlineGrid;
            CellCoord coord = lr.inlineGrid;
            if (!hasCoord && lr.parentCellFormId != kInvalidFormId)
            {
                if (const auto cIt = cellMetaByFormId.find(lr.parentCellFormId);
                    cIt != cellMetaByFormId.end() && cIt->second.hasGrid)
                {
                    coord = cIt->second.grid;
                    hasCoord = true;
                }
            }
            if (!hasCoord)
            {
                continue;
            }

            lr.data.cell = coord;
            const WorldCellKey key{ lr.worldspaceId, coord };
            if (!lr.data.hasHeights)
            {
                if (auto prevIt = winningLands.find(key); prevIt != winningLands.end() && prevIt->second.hasHeights)
                {
                    // Paint-only LAND override: preserve prior heights (and normals if omitted).
                    LandCellData& dst = prevIt->second;
                    if (lr.data.hasNormals)
                    {
                        dst.normals = lr.data.normals;
                        dst.hasNormals = true;
                    }
                    if (lr.data.hasColors)
                    {
                        dst.colors = lr.data.colors;
                        dst.hasColors = true;
                    }
                    for (std::size_t q = 0u; q < 4u; ++q)
                    {
                        if (lr.data.baseTextures[q] != kInvalidFormId)
                        {
                            dst.baseTextures[q] = lr.data.baseTextures[q];
                        }
                    }
                    if (!lr.data.alphaLayers.empty())
                    {
                        dst.alphaLayers = std::move(lr.data.alphaLayers);
                    }
                    continue;
                }
            }
            winningLands[key] = std::move(lr.data);
        }
    }

    // Apply winning cell XCLW water heights onto winning LAND cells.
    for (auto& [key, lc] : winningLands)
    {
        if (const auto wIt = cellWaterByCoord.find(key); wIt != cellWaterByCoord.end())
        {
            lc.waterHeight = wIt->second;
        }
        else
        {
            lc.waterHeight = std::numeric_limits<float>::quiet_NaN();
        }
    }

    // Group surviving trees, statics, and LAND cells into per-worldspace sections.
    std::unordered_map<WorldspaceId, std::size_t> wsIndexById;
    auto getOrCreateWs = [&](WorldspaceId wsId) -> WorldspaceSection& {
        auto [it, inserted] = wsIndexById.emplace(wsId, result.index.worldspaces.size());
        if (inserted)
        {
            WorldspaceSection sec{};
            sec.worldspaceId = wsId;
            if (const auto mIt = mergedWorlds.find(wsId); mIt != mergedWorlds.end())
            {
                sec.editorId = mIt->second.editorId;
                sec.defaultLandHeight = mIt->second.defaultLandHeight;
                sec.defaultWaterHeight = mIt->second.defaultWaterHeight;
                sec.parentWorldspaceId = mIt->second.parentWorldspaceId;
                sec.parentUseFlags = mIt->second.parentUseFlags;
                sec.hasDefaultHeights = mIt->second.hasDefaultHeights;
                sec.parentMapScale = mIt->second.parentMapScale;
                sec.parentOffset = mIt->second.parentOffset;
            }
            result.index.worldspaces.push_back(std::move(sec));
        }
        return result.index.worldspaces[it->second];
    };

    for (auto& [refId, entry] : winningTreeRefs)
    {
        (void)refId;
        getOrCreateWs(entry.worldspaceId).placements.push_back(entry.placement);
    }

    for (auto& [refId, entry] : winningStaticRefs)
    {
        (void)refId;
        getOrCreateWs(entry.worldspaceId).staticPlacements.push_back(entry.placement);
    }

    for (auto& [refId, entry] : winningVfxRefs)
    {
        (void)refId;
        getOrCreateWs(entry.worldspaceId).vfxPlacements.push_back(entry.placement);
    }

    for (auto& [refId, entry] : winningLightRefs)
    {
        (void)refId;
        getOrCreateWs(entry.worldspaceId).lightPlacements.push_back(entry.light);
    }

    for (auto& [key, lc] : winningLands)
    {
        getOrCreateWs(key.worldspaceId).landCells.push_back(std::move(lc));
    }

    // Ensure child worldspaces that defer to a parent via UseLandData/UseLodData are always
    // represented in `worldspaces` (even if they carry zero child-only cells/placements),
    // along with their referenced parent chain.
    for (const auto& [wsId, wm] : mergedWorlds)
    {
        if (wm.parentWorldspaceId != kInvalidFormId &&
            (wm.parentUseFlags & (ParentUseFlags::UseLandData | ParentUseFlags::UseLodData)) != 0u)
        {
            (void)getOrCreateWs(wsId);
            if (mergedWorlds.contains(wm.parentWorldspaceId))
            {
                (void)getOrCreateWs(wm.parentWorldspaceId);
            }
        }
    }

    std::sort(
        result.index.worldspaces.begin(),
        result.index.worldspaces.end(),
        [](const WorldspaceSection& a, const WorldspaceSection& b) {
            return a.worldspaceId < b.worldspaceId;
        });

    result.index.FinalizeSpatialBuckets();
    result.stats.worldspacesFound = static_cast<std::uint32_t>(result.index.worldspaces.size());
    result.stats.placementsResolved = winningTreeRefs.size();
    result.stats.staticPlacementsResolved = winningStaticRefs.size();
    result.stats.vfxPlacementsResolved = winningVfxRefs.size();
    result.stats.lightPlacementsResolved = winningLightRefs.size();
    result.stats.landCellsResolved = winningLands.size();

    const auto t1 = std::chrono::steady_clock::now();
    result.stats.elapsedMilliseconds =
        std::chrono::duration<double, std::milli>(t1 - t0).count();
    result.ok = true;
    return result;
}

} // namespace streamlod
