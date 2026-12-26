#pragma once

#include <cstdint>
#include <filesystem>
#include <string>

namespace org::hair {

// A path for an error text, as UTF-8. path::string() throws for a name the ANSI code page does not hold; this does not throw
// for any name (what is not valid UTF-16 becomes U+FFFD).
inline std::string PathText(const std::filesystem::path& path)
{
#if defined(_WIN32)
    const std::wstring& name = path.native();
    std::string text;
    text.reserve(name.size());
    for (std::size_t i = 0; i < name.size(); ++i) {
        std::uint32_t code = static_cast<std::uint16_t>(name[i]);
        if (code >= 0xD800u && code < 0xE000u) {
            const std::uint32_t low = i + 1u < name.size() ? static_cast<std::uint16_t>(name[i + 1u]) : 0u;
            if (code < 0xDC00u && low >= 0xDC00u && low < 0xE000u) {
                code = 0x10000u + ((code - 0xD800u) << 10u) + (low - 0xDC00u);
                ++i;
            } else {
                code = 0xFFFDu;
            }
        }
        if (code < 0x80u) {
            text.push_back(static_cast<char>(code));
        } else if (code < 0x800u) {
            text.push_back(static_cast<char>(0xC0u | (code >> 6u)));
            text.push_back(static_cast<char>(0x80u | (code & 0x3Fu)));
        } else if (code < 0x10000u) {
            text.push_back(static_cast<char>(0xE0u | (code >> 12u)));
            text.push_back(static_cast<char>(0x80u | ((code >> 6u) & 0x3Fu)));
            text.push_back(static_cast<char>(0x80u | (code & 0x3Fu)));
        } else {
            text.push_back(static_cast<char>(0xF0u | (code >> 18u)));
            text.push_back(static_cast<char>(0x80u | ((code >> 12u) & 0x3Fu)));
            text.push_back(static_cast<char>(0x80u | ((code >> 6u) & 0x3Fu)));
            text.push_back(static_cast<char>(0x80u | (code & 0x3Fu)));
        }
    }
    return text;
#else
    return path.string();
#endif
}

} // namespace org::hair
