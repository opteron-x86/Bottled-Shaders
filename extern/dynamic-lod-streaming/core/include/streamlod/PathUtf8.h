#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

namespace streamlod {

// Exception-free conversion from std::filesystem::path to UTF-8 std::string.
// Avoids MSVC std::filesystem::path::string(), which calls WideCharToMultiByte(CP_ACP)
// and throws std::system_error("No Unicode translation.") on any non-ACP filename in Data/.
[[nodiscard]] inline std::string PathToUtf8(const std::filesystem::path& p)
{
#if defined(_WIN32)
    const std::wstring_view ws = p.native();
    std::string out;
    out.reserve(ws.size());

    auto emitUtf8 = [&out](std::uint32_t cp) {
        if (cp <= 0x7Fu)
        {
            out.push_back(static_cast<char>(cp));
        }
        else if (cp <= 0x7FFu)
        {
            out.push_back(static_cast<char>(0xC0u | (cp >> 6u)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        }
        else if (cp <= 0xFFFFu)
        {
            out.push_back(static_cast<char>(0xE0u | (cp >> 12u)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6u) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        }
        else
        {
            out.push_back(static_cast<char>(0xF0u | (cp >> 18u)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 12u) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6u) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        }
    };

    for (std::size_t i = 0u; i < ws.size(); ++i)
    {
        const std::uint32_t w1 = static_cast<std::uint16_t>(ws[i]);
        if (w1 >= 0xD800u && w1 <= 0xDBFFu)
        {
            if (i + 1u < ws.size())
            {
                const std::uint32_t w2 = static_cast<std::uint16_t>(ws[i + 1u]);
                if (w2 >= 0xDC00u && w2 <= 0xDFFFu)
                {
                    const std::uint32_t cp = 0x10000u + (((w1 - 0xD800u) << 10u) | (w2 - 0xDC00u));
                    emitUtf8(cp);
                    ++i;
                    continue;
                }
            }
            emitUtf8(0xFFFDu);
        }
        else if (w1 >= 0xDC00u && w1 <= 0xDFFFu)
        {
            emitUtf8(0xFFFDu);
        }
        else
        {
            emitUtf8(w1);
        }
    }
    return out;
#else
    return p.native();
#endif
}

// Decodes a UTF-8 or legacy Windows-1252 narrow string (from Skyrim ESP/NIF/TESFile)
// into a std::filesystem::path without ever invoking CP_ACP or throwing No Unicode translation.
[[nodiscard]] inline std::filesystem::path PathFromBytes(std::string_view bytes)
{
#if defined(_WIN32)
    static constexpr std::array<std::uint16_t, 32> kCp1252High = {
        0x20ACu, 0x0081u, 0x201Au, 0x0192u, 0x201Eu, 0x2026u, 0x2020u, 0x2021u,
        0x02C6u, 0x2030u, 0x0160u, 0x2039u, 0x0152u, 0x008Du, 0x017Du, 0x008Fu,
        0x0090u, 0x2018u, 0x2019u, 0x201Cu, 0x201Du, 0x2022u, 0x2013u, 0x2014u,
        0x02DCu, 0x2122u, 0x0161u, 0x203Au, 0x0153u, 0x009Du, 0x017Eu, 0x0178u
    };

    std::wstring out;
    out.reserve(bytes.size());

    auto emitUtf16 = [&out](std::uint32_t cp) {
        if (cp <= 0xFFFFu)
        {
            out.push_back(static_cast<wchar_t>(cp));
        }
        else
        {
            cp -= 0x10000u;
            out.push_back(static_cast<wchar_t>(0xD800u + (cp >> 10u)));
            out.push_back(static_cast<wchar_t>(0xDC00u + (cp & 0x3FFu)));
        }
    };

    auto decodeCp1252Byte = [](std::uint8_t b) -> std::uint32_t {
        if (b >= 0x80u && b <= 0x9Fu)
        {
            return kCp1252High[b - 0x80u];
        }
        return b;
    };

    std::size_t i = 0u;
    const std::size_t n = bytes.size();
    while (i < n)
    {
        const auto b0 = static_cast<std::uint8_t>(bytes[i]);
        if (b0 < 0x80u)
        {
            out.push_back(static_cast<wchar_t>(b0));
            ++i;
            continue;
        }
        // Valid 2-byte UTF-8
        if ((b0 & 0xE0u) == 0xC0u && i + 1u < n)
        {
            const auto b1 = static_cast<std::uint8_t>(bytes[i + 1u]);
            if ((b1 & 0xC0u) == 0x80u)
            {
                const std::uint32_t cp = ((b0 & 0x1Fu) << 6u) | (b1 & 0x3Fu);
                if (cp >= 0x80u)
                {
                    emitUtf16(cp);
                    i += 2u;
                    continue;
                }
            }
        }
        // Valid 3-byte UTF-8
        if ((b0 & 0xF0u) == 0xE0u && i + 2u < n)
        {
            const auto b1 = static_cast<std::uint8_t>(bytes[i + 1u]);
            const auto b2 = static_cast<std::uint8_t>(bytes[i + 2u]);
            if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u)
            {
                const std::uint32_t cp =
                    ((b0 & 0x0Fu) << 12u) | ((b1 & 0x3Fu) << 6u) | (b2 & 0x3Fu);
                if (cp >= 0x800u && !(cp >= 0xD800u && cp <= 0xDFFFu))
                {
                    emitUtf16(cp);
                    i += 3u;
                    continue;
                }
            }
        }
        // Valid 4-byte UTF-8
        if ((b0 & 0xF8u) == 0xF0u && i + 3u < n)
        {
            const auto b1 = static_cast<std::uint8_t>(bytes[i + 1u]);
            const auto b2 = static_cast<std::uint8_t>(bytes[i + 2u]);
            const auto b3 = static_cast<std::uint8_t>(bytes[i + 3u]);
            if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u && (b3 & 0xC0u) == 0x80u)
            {
                const std::uint32_t cp =
                    ((b0 & 0x07u) << 18u) | ((b1 & 0x3Fu) << 12u) | ((b2 & 0x3Fu) << 6u) | (b3 & 0x3Fu);
                if (cp >= 0x10000u && cp <= 0x10FFFFu)
                {
                    emitUtf16(cp);
                    i += 4u;
                    continue;
                }
            }
        }
        // Fallback: legacy Windows-1252 single byte
        emitUtf16(decodeCp1252Byte(b0));
        ++i;
    }
    return std::filesystem::path(std::move(out));
#else
    return std::filesystem::path(bytes);
#endif
}

[[nodiscard]] inline std::filesystem::path AppendPathSuffix(
    const std::filesystem::path& base,
    std::string_view suffix)
{
    std::filesystem::path out = base;
    out += PathFromBytes(suffix);
    return out;
}

} // namespace streamlod
