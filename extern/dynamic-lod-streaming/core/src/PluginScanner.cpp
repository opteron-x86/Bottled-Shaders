#include "streamlod/PluginScanner.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstring>
#include <fstream>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#include "streamlod/BsaArchive.h"
#include "streamlod/Decompress.h"

namespace streamlod
{
namespace
{
constexpr std::uint32_t kRecFlagDeleted = 0x00000020u;
constexpr std::uint32_t kRecFlagEslLight = 0x00000200u;
constexpr std::uint32_t kRecFlagInitiallyDisabled = 0x00000800u;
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

[[nodiscard]] std::string NormalizeTreeModelPath(std::string_view rawModl)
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

// Helper to iterate TES4 subrecords cleanly, handling `XXXX` oversized subrecords.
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
    std::size_t len = data.size();
    while (len > 0u && data[len - 1u] == 0u)
    {
        --len;
    }
    return std::string(reinterpret_cast<const char*>(data.data()), len);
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

struct ParsedTreeRecord
{
    FormId formId = kInvalidFormId;
    std::string modelPath;
    Aabb localBounds{};
    bool hasModel = false;
    bool hasBounds = false;
    bool deleted = false;
};

struct ParsedWorldRecord
{
    WorldspaceId worldspaceId = kInvalidFormId;
    std::string editorId;
};

struct Pass1PluginOutput
{
    bool loaded = false;
    std::vector<const PluginSlot*> masterSlots;
    std::vector<ParsedTreeRecord> trees;
    std::vector<ParsedWorldRecord> worlds;
    // Byte range of top-level WRLD GRUP in this plugin so Pass 2 jumps directly there without re-scanning.
    std::size_t wrldGrupOffset = 0u;
    std::size_t wrldGrupEnd = 0u;
};

struct ParsedRefrOp
{
    WorldspaceId worldspaceId = kInvalidFormId;
    FormId refFormId = kInvalidFormId;
    FormId baseTreeFormId = kInvalidFormId;
    FormId enableParentFormId = kInvalidFormId;
    Vec3 position{};
    Vec3 rotation{};
    float scale = 1.0f;
    std::uint16_t flags = 0u;
    bool hasBaseName = false;
    bool hasData = false;
    bool isDeletedTombstone = false;
};

struct Pass2PluginOutput
{
    std::vector<ParsedRefrOp> ops;
};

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
        if (nextPos > end)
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
                        return false;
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
    bool scanTrees)
{
    Pass1PluginOutput out{};
    const auto fileBytesOpt = ReadWholeFile(selfSlot.fullPath);
    if (!fileBytesOpt || fileBytesOpt->size() < kRecordHeaderSize)
    {
        return out;
    }
    const std::span<const std::uint8_t> fileBytes(*fileBytesOpt);
    out.loaded = true;

    // 1. Parse TES4 header record to resolve MAST master table.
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

    // 2. Walk top-level GRUPs, jumping over everything except TREE and WRLD in O(1).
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

        if (gh.groupType == 0 && gh.label == kTagTREE && scanTrees)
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
                if (nextRPos > grupEnd)
                {
                    break;
                }
                if (rh.type == kTagTREE)
                {
                    ParsedTreeRecord tr{};
                    tr.formId = ResolvePluginFormId(rh.formId, selfSlot, out.masterSlots);
                    tr.deleted = (rh.flags & kRecFlagDeleted) != 0u;
                    if (!tr.deleted)
                    {
                        if (const auto payload = ResolveRecordPayload(
                                rh, fileBytes.subspan(rPos + kRecordHeaderSize, rh.dataSize), scratch))
                        {
                            ForEachSubrecord(*payload, [&](FourCC subTag, std::span<const std::uint8_t> subData) {
                                if (subTag == kTagMODL)
                                {
                                    tr.modelPath = NormalizeTreeModelPath(ReadZString(subData));
                                    tr.hasModel = !tr.modelPath.empty();
                                }
                                else if (subTag == kTagOBND && subData.size() >= 12u)
                                {
                                    std::int16_t b[6]{};
                                    std::memcpy(b, subData.data(), 12u);
                                    tr.localBounds = {};
                                    tr.localBounds.Expand({
                                        static_cast<float>(b[0]),
                                        static_cast<float>(b[1]),
                                        static_cast<float>(b[2])
                                    });
                                    tr.localBounds.Expand({
                                        static_cast<float>(b[3]),
                                        static_cast<float>(b[4]),
                                        static_cast<float>(b[5])
                                    });
                                    tr.hasBounds = true;
                                }
                                return true;
                            });
                        }
                    }
                    if (tr.formId != kInvalidFormId)
                    {
                        out.trees.push_back(std::move(tr));
                    }
                }
                rPos = nextRPos;
            }
        }
        else if (gh.groupType == 0 && gh.label == kTagWRLD)
        {
            out.wrldGrupOffset = grupStart;
            out.wrldGrupEnd = grupEnd;
            ParseWrldTopGrupHeaders(fileBytes, grupStart, grupEnd, selfSlot, out.masterSlots, out.worlds, scratch);
        }

        pos = grupEnd;
    }

    return out;
}

void WalkWorldChildrenForTreeRefrs(
    std::span<const std::uint8_t> fileBytes,
    std::size_t begin,
    std::size_t end,
    WorldspaceId currentWorld,
    const PluginSlot& selfSlot,
    std::span<const PluginSlot* const> masterSlots,
    const std::unordered_set<FormId>& knownTreeIds,
    std::vector<ParsedRefrOp>& outOps,
    std::vector<std::uint8_t>& scratch,
    int depth)
{
    if (depth > 12)
    {
        return;
    }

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

            // Recurse into WorldChildren(1), ExteriorCellBlock(4), ExteriorCellSubBlock(5),
            // CellChildren(6), CellPersistentChildren(8), CellTemporaryChildren(9).
            if (gh.groupType == 1)
            {
                const WorldspaceId ws = ResolvePluginFormId(gh.label, selfSlot, masterSlots);
                if (ws != kInvalidFormId)
                {
                    WalkWorldChildrenForTreeRefrs(
                        fileBytes, childStart, childEnd, ws, selfSlot, masterSlots,
                        knownTreeIds, outOps, scratch, depth + 1);
                }
            }
            else if (gh.groupType == 4 || gh.groupType == 5 ||
                     gh.groupType == 6 || gh.groupType == 8 || gh.groupType == 9)
            {
                WalkWorldChildrenForTreeRefrs(
                    fileBytes, childStart, childEnd, currentWorld, selfSlot, masterSlots,
                    knownTreeIds, outOps, scratch, depth + 1);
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

        if (rh.type == kTagREFR && currentWorld != kInvalidFormId)
        {
            const FormId refId = ResolvePluginFormId(rh.formId, selfSlot, masterSlots);
            const bool isDeleted = (rh.flags & kRecFlagDeleted) != 0u;

            if (refId != kInvalidFormId)
            {
                if (isDeleted)
                {
                    // Deleted REFRs frequently omit NAME/DATA; record tombstone so merge removes
                    // any previously placed tree with this FormID cleanly!
                    ParsedRefrOp op{};
                    op.worldspaceId = currentWorld;
                    op.refFormId = refId;
                    op.flags = static_cast<std::uint16_t>(PlacementFlags::Deleted);
                    op.isDeletedTombstone = true;
                    outOps.push_back(op);
                }
                else
                {
                    const auto payload = ResolveRecordPayload(
                        rh, fileBytes.subspan(pos + kRecordHeaderSize, rh.dataSize), scratch);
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

                        bool isKnownTree = false;
                        ForEachSubrecord(*payload, [&](FourCC subTag, std::span<const std::uint8_t> subData) {
                            if (subTag == kTagNAME && subData.size() >= 4u)
                            {
                                std::uint32_t rawName = 0u;
                                std::memcpy(&rawName, subData.data(), 4u);
                                op.baseTreeFormId = ResolvePluginFormId(rawName, selfSlot, masterSlots);
                                op.hasBaseName = true;
                                isKnownTree = knownTreeIds.contains(op.baseTreeFormId);
                                if (!isKnownTree)
                                {
                                    // Non-tree REFR: stop scanning subrecords immediately!
                                    return false;
                                }
                            }
                            else if (subTag == kTagDATA && subData.size() >= 24u)
                            {
                                float d[6]{};
                                std::memcpy(d, subData.data(), 24u);
                                op.position = { d[0], d[1], d[2] };
                                op.rotation = { d[3], d[4], d[5] };
                                op.hasData = true;
                            }
                            else if (subTag == kTagXSCL && subData.size() >= 4u)
                            {
                                std::memcpy(&op.scale, subData.data(), 4u);
                            }
                            else if (subTag == kTagXESP && subData.size() >= 5u)
                            {
                                std::uint32_t rawParent = 0u;
                                std::memcpy(&rawParent, subData.data(), 4u);
                                op.enableParentFormId = ResolvePluginFormId(rawParent, selfSlot, masterSlots);
                                if ((subData[4] & 0x01u) != 0u)
                                {
                                    op.flags |= static_cast<std::uint16_t>(PlacementFlags::EnableParentOpposite);
                                }
                            }
                            return true;
                        });

                        if (isKnownTree && op.hasData)
                        {
                            outOps.push_back(op);
                        }
                        else if (op.hasBaseName && !isKnownTree)
                        {
                            // A later plugin swapped a former tree REFR's base object to a non-tree;
                            // emit tombstone so we don't draw a tree over the replacement object.
                            ParsedRefrOp tomb{};
                            tomb.worldspaceId = currentWorld;
                            tomb.refFormId = refId;
                            tomb.flags = static_cast<std::uint16_t>(PlacementFlags::Deleted);
                            tomb.isDeletedTombstone = true;
                            outOps.push_back(tomb);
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
    const std::unordered_set<FormId>& knownTreeIds)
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

    WalkWorldChildrenForTreeRefrs(
        fileBytes,
        p1.wrldGrupOffset,
        p1.wrldGrupEnd,
        kInvalidFormId,
        selfSlot,
        p1.masterSlots,
        knownTreeIds,
        out.ops,
        scratch,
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
        // High byte >= master count references a new form defined in this plugin itself.
        target = &selfSlot;
    }

    if (!target)
    {
        return kInvalidFormId;
    }

    if (target->isLight)
    {
        // Light ESL runtime FormIDs occupy 0xFE_XXX_YYY (12-bit light slot + 12-bit local ID).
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
        for (const auto& entry : std::filesystem::directory_iterator(dataDir, ec))
        {
            if (ec)
            {
                break;
            }
            if (!entry.is_regular_file(ec))
            {
                continue;
            }
            const std::string lower = LowerAscii(entry.path().filename().string());
            if (EndsWithAscii(lower, ".esm") || EndsWithAscii(lower, ".esp") || EndsWithAscii(lower, ".esl"))
            {
                filesByLowerName.emplace(lower, entry.path());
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
    // Pass 1 (parallel): TES4 MAST tables, TREE definitions, and WRLD headers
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
                    pass1[i] = RunPass1OnPlugin(loadOrder[i], slotByLowerName, options.scanTrees);
                }
            });
        }
    }

    // Merge Pass 1 in exact load order (later plugins override earlier TREE models & WRLD EDIDs).
    std::unordered_map<FormId, IndexedBaseModel> mergedTrees;
    std::unordered_map<WorldspaceId, std::string> mergedWorldNames;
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
            auto& name = mergedWorldNames[wr.worldspaceId];
            if (!wr.editorId.empty() || name.empty())
            {
                name = wr.editorId;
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
            if (tr.hasModel)
            {
                model.modelPath = tr.modelPath;
            }
            if (tr.hasBounds)
            {
                model.localBounds = tr.localBounds;
            }
        }
    }

    // Assign compact dense modelIndex [0..M-1] for valid TREE base forms with non-empty model paths.
    std::unordered_map<FormId, std::uint32_t> treeFormToModelIndex;
    std::unordered_set<FormId> knownTreeIds;
    treeFormToModelIndex.reserve(mergedTrees.size());
    knownTreeIds.reserve(mergedTrees.size());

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

    result.index.models.reserve(sortedTreeIds.size());
    for (const FormId fid : sortedTreeIds)
    {
        const std::uint32_t idx = static_cast<std::uint32_t>(result.index.models.size());
        treeFormToModelIndex.emplace(fid, idx);
        knownTreeIds.insert(fid);
        result.index.models.push_back(std::move(mergedTrees[fid]));
    }
    result.stats.treeModelsFound = result.index.models.size();

    // -----------------------------------------------------------------------
    // Pass 2 (parallel): Exterior WRLD REFR placements + Deleted tombstones
    // -----------------------------------------------------------------------
    std::vector<Pass2PluginOutput> pass2(loadOrder.size());
    if (options.scanTrees && !knownTreeIds.empty())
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
                    pass2[i] = RunPass2OnPlugin(loadOrder[i], pass1[i], knownTreeIds);
                }
            });
        }
    }

    // Deterministic load-order override merge across all plugins.
    struct ResolvedRef
    {
        WorldspaceId worldspaceId = kInvalidFormId;
        WorldPlacement placement{};
    };
    std::unordered_map<FormId, ResolvedRef> winningRefs;
    winningRefs.reserve(65536u);

    for (const Pass2PluginOutput& p2 : pass2)
    {
        for (const ParsedRefrOp& op : p2.ops)
        {
            if (op.isDeletedTombstone)
            {
                if (winningRefs.erase(op.refFormId) > 0u)
                {
                    ++result.stats.deletedOverridesApplied;
                }
                continue;
            }

            const auto mIt = treeFormToModelIndex.find(op.baseTreeFormId);
            if (mIt == treeFormToModelIndex.end())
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

            winningRefs[op.refFormId] = ResolvedRef{ op.worldspaceId, pl };
        }
    }

    // Group surviving placements into per-worldspace sections.
    std::unordered_map<WorldspaceId, std::size_t> wsIndexById;
    for (auto& [refId, entry] : winningRefs)
    {
        (void)refId;
        auto [it, inserted] = wsIndexById.emplace(entry.worldspaceId, result.index.worldspaces.size());
        if (inserted)
        {
            WorldspaceSection sec{};
            sec.worldspaceId = entry.worldspaceId;
            const auto nameIt = mergedWorldNames.find(entry.worldspaceId);
            if (nameIt != mergedWorldNames.end())
            {
                sec.editorId = nameIt->second;
            }
            result.index.worldspaces.push_back(std::move(sec));
        }
        result.index.worldspaces[it->second].placements.push_back(entry.placement);
    }

    std::sort(
        result.index.worldspaces.begin(),
        result.index.worldspaces.end(),
        [](const WorldspaceSection& a, const WorldspaceSection& b) {
            return a.worldspaceId < b.worldspaceId;
        });

    result.index.FinalizeSpatialBuckets();
    result.stats.worldspacesFound = static_cast<std::uint32_t>(result.index.worldspaces.size());
    result.stats.placementsResolved = winningRefs.size();

    const auto t1 = std::chrono::steady_clock::now();
    result.stats.elapsedMilliseconds =
        std::chrono::duration<double, std::milli>(t1 - t0).count();
    result.ok = true;
    return result;
}

} // namespace streamlod
