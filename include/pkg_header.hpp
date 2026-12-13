/* OribusDM - PS4 download manager
 * pkg_header.hpp - PS4 PKG header / param.sfo metadata parsing.
 *
 * The browser drag-and-drop installer uploads only the first 4 KiB of the
 * package: enough for the 0xA4-byte FreeBSD PKG header (big-endian) and, when
 * the image happens to keep it that early, an embedded param.sfo. BGFT needs
 * the exact content id and size to register the title, so this header is the
 * single source of truth for both.
 *
 * Header-only and free of console dependencies so tools/host_test.cpp can
 * exercise the parser with synthetic packages.
 */
#ifndef ORIBUS_PKG_HEADER_HPP
#define ORIBUS_PKG_HEADER_HPP

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace oribus {

constexpr uint32_t kPkgMagic = 0x7F434E54u;   // "\x7fCNT"
constexpr size_t kPkgHeaderWindow = 4096;     // first 4 KiB uploaded by the browser

// PS4 PKG header (big-endian), verified against LibOrbisPkg / orbis-pkg:
//   0x020 body offset, 0x028 body size, 0x030 content offset, 0x038 content size,
//   0x040 content id (36 bytes), 0x070 drm type, 0x074 content type,
//   0x078 content flags, 0x080 version date, 0x084 version hash,
//   0x430 total package size.
constexpr size_t kPkgContentIdOffset = 0x40;
constexpr size_t kPkgContentIdLength = 0x24;
constexpr size_t kPkgBodyOffset = 0x20;
constexpr size_t kPkgBodySize = 0x28;
constexpr size_t kPkgContentOffset = 0x30;
constexpr size_t kPkgContentSize = 0x38;
constexpr size_t kPkgContentTypeOffset = 0x74;
constexpr size_t kPkgContentFlagsOffset = 0x78;
constexpr size_t kPkgVersionDateOffset = 0x80;
constexpr size_t kPkgVersionHashOffset = 0x84;
constexpr size_t kPkgSizeOffset = 0x430;
constexpr size_t kPkgSfoMagic = 0x00505346u;  // "\0PSF"

inline uint16_t pkg_be16(const uint8_t *data)
{
    return static_cast<uint16_t>((static_cast<uint16_t>(data[0]) << 8) | data[1]);
}

inline uint32_t pkg_be32(const uint8_t *data)
{
    return (static_cast<uint32_t>(data[0]) << 24) | (static_cast<uint32_t>(data[1]) << 16) |
           (static_cast<uint32_t>(data[2]) << 8) | static_cast<uint32_t>(data[3]);
}

inline uint64_t pkg_be64(const uint8_t *data)
{
    return (static_cast<uint64_t>(pkg_be32(data)) << 32) | pkg_be32(data + 4);
}

// param.sfo is little-endian, unlike the surrounding PKG header.
inline uint16_t sfo_le16(const uint8_t *data)
{
    return static_cast<uint16_t>(data[0] | (static_cast<uint16_t>(data[1]) << 8));
}

inline uint32_t sfo_le32(const uint8_t *data)
{
    return static_cast<uint32_t>(data[0]) | (static_cast<uint32_t>(data[1]) << 8) |
           (static_cast<uint32_t>(data[2]) << 16) | (static_cast<uint32_t>(data[3]) << 24);
}

// Copy at most `length` bytes and stop at the first NUL; trim surrounding
// whitespace. PKG/SFO strings are fixed-size and not always NUL-terminated.
inline std::string pkg_string(const uint8_t *data, size_t length)
{
    size_t used = 0;
    while (used < length && data[used] != 0)
        ++used;

    size_t first = 0;
    while (first < used && (data[first] == ' ' || data[first] == '\t'))
        ++first;

    size_t last = used;
    while (last > first && (data[last - 1] == ' ' || data[last - 1] == '\t'))
        --last;

    return std::string(reinterpret_cast<const char *>(data + first), last - first);
}

// UTF-8 SFO strings are length-prefixed and may carry trailing NULs.
inline std::string pkg_sfo_text(const uint8_t *data, size_t length)
{
    size_t used = 0;
    while (used < length && data[used] != 0)
        ++used;
    return std::string(reinterpret_cast<const char *>(data), used);
}

inline bool pkg_alnum(char c)
{
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

// "IV0000-ORBD00001_00-ORIBUSDM00000000": the title id is the 9 characters
// between the first '-' and the following '_'. Returns "" when malformed.
inline std::string pkg_title_id_from_content_id(const std::string &content_id)
{
    if (content_id.size() < 20)
        return std::string();
    if (content_id[6] != '-' || content_id[16] != '_')
        return std::string();

    const std::string title_id = content_id.substr(7, 9);
    for (char c : title_id)
    {
        if (!pkg_alnum(c))
            return std::string();
    }
    return title_id;
}

inline bool pkg_content_id_valid(const std::string &content_id)
{
    if (content_id.size() != 36)
        return false;
    if (content_id[6] != '-' || content_id[16] != '_' || content_id[19] != '-')
        return false;
    if (pkg_title_id_from_content_id(content_id).empty())
        return false;

    for (char c : content_id)
    {
        if (!pkg_alnum(c) && c != '-' && c != '_')
            return false;
    }
    return true;
}

// Display form of the PKG's version date. The value is not an APP_VER, so it is
// only used when the 4 KiB window carries no param.sfo.
inline std::string pkg_version_date_text(uint32_t date)
{
    if (date == 0)
        return std::string();
    char buffer[16];
    std::snprintf(buffer, sizeof(buffer), "%08X", static_cast<unsigned>(date));
    return buffer;
}

struct PkgSfoInfo
{
    std::string title;
    std::string title_id;
    std::string app_ver;
    size_t offset = 0;   // offset of the SFO inside the parsed window
};

// Scan a 4 KiB window for an embedded param.sfo ("\0PSF"). Returns false when
// no complete-enough SFO is present; unreadable offsets are skipped rather than
// trusted, so a random magic can never walk the parser out of bounds.
inline bool parse_sfo_window(const uint8_t *data, size_t length, PkgSfoInfo &out)
{
    out = PkgSfoInfo{};
    if (data == nullptr || length < 20)
        return false;

    for (size_t offset = 0; offset + 20 <= length; ++offset)
    {
        if (data[offset] != 0x00 || data[offset + 1] != 'P' || data[offset + 2] != 'S' ||
            data[offset + 3] != 'F')
            continue;

        const uint8_t *sfo = data + offset;
        const size_t available = length - offset;

        const uint32_t key_table = sfo_le32(sfo + 8);
        const uint32_t data_table = sfo_le32(sfo + 12);
        const uint32_t entry_count = sfo_le32(sfo + 16);

        if (entry_count == 0 || entry_count > 128)
            continue;
        if (key_table >= available || data_table >= available)
            continue;
        if (20 + static_cast<size_t>(entry_count) * 16 > available)
            continue;

        bool found = false;
        for (uint32_t i = 0; i < entry_count; ++i)
        {
            const size_t entry = 20 + static_cast<size_t>(i) * 16;
            const uint16_t key_offset = sfo_le16(sfo + entry);
            const uint32_t value_length = sfo_le32(sfo + entry + 4);
            const uint32_t value_offset = sfo_le32(sfo + entry + 12);

            const size_t key_at = static_cast<size_t>(key_table) + key_offset;
            if (key_at >= available)
                continue;

            size_t key_end = key_at;
            while (key_end < available && sfo[key_end] != 0)
                ++key_end;

            const std::string key(reinterpret_cast<const char *>(sfo + key_at), key_end - key_at);
            if (key != "TITLE" && key != "TITLE_ID" && key != "APP_VER")
                continue;

            const size_t value_at = static_cast<size_t>(data_table) + value_offset;
            if (value_at > available || value_length > available - value_at)
                continue;

            const std::string value = pkg_sfo_text(sfo + value_at, value_length);
            if (key == "TITLE" && out.title.empty())
                out.title = value;
            else if (key == "TITLE_ID" && out.title_id.empty())
                out.title_id = value;
            else if (key == "APP_VER" && out.app_ver.empty())
                out.app_ver = value;

            if (!value.empty())
                found = true;
        }

        if (found)
        {
            out.offset = offset;
            return true;
        }
    }

    return false;
}

struct PkgHeaderInfo
{
    bool valid = false;
    uint32_t pkg_type = 0;
    uint32_t content_type = 0;
    uint32_t content_flags = 0;
    uint32_t version_date = 0;
    uint32_t version_hash = 0;
    uint64_t body_offset = 0;
    uint64_t body_size = 0;
    uint64_t content_offset = 0;
    uint64_t content_size = 0;
    uint64_t package_size = 0;        // whole file handed to BGFT (browser size)
    uint64_t header_package_size = 0; // pkg_size field at 0x430, when present
    std::string content_id;
    std::string title_id;
    std::string title;             // SFO TITLE, else the file stem
    std::string version;           // SFO APP_VER, else the version date
    std::string error;
};

// Lowercase a path's basename and strip a trailing ".pkg".
inline std::string pkg_stem_from_filename(const std::string &filename)
{
    std::string name = filename;
    const size_t slash = name.find_last_of("/\\");
    if (slash != std::string::npos)
        name = name.substr(slash + 1);

    if (name.size() > 4 && name[name.size() - 4] == '.')
    {
        const std::string extension = name.substr(name.size() - 3);
        const bool is_pkg = (extension[0] == 'p' || extension[0] == 'P') &&
                            (extension[1] == 'k' || extension[1] == 'K') &&
                            (extension[2] == 'g' || extension[2] == 'G');
        if (is_pkg)
            name = name.substr(0, name.size() - 4);
    }
    return name;
}

// Parse the first `length` bytes of a package. `package_size` is the browser's
// File.size (the header does not carry the total length reliably).
inline PkgHeaderInfo parse_pkg_header(const uint8_t *data, size_t length,
                                      uint64_t package_size,
                                      const std::string &filename = std::string())
{
    PkgHeaderInfo info;
    info.package_size = package_size;

    if (data == nullptr || length < 0x88)
    {
        info.error = "package header is too short";
        return info;
    }

    if (pkg_be32(data) != kPkgMagic)
    {
        info.error = "not a PS4 package (bad magic)";
        return info;
    }

    info.pkg_type = pkg_be32(data + 0x04);
    info.body_offset = pkg_be64(data + kPkgBodyOffset);
    info.body_size = pkg_be64(data + kPkgBodySize);
    info.content_offset = pkg_be64(data + kPkgContentOffset);
    info.content_size = pkg_be64(data + kPkgContentSize);
    info.content_id = pkg_string(data + kPkgContentIdOffset, kPkgContentIdLength);
    info.content_type = pkg_be32(data + kPkgContentTypeOffset);
    info.content_flags = pkg_be32(data + kPkgContentFlagsOffset);
    info.version_date = pkg_be32(data + kPkgVersionDateOffset);
    info.version_hash = pkg_be32(data + kPkgVersionHashOffset);

    if (length >= kPkgSizeOffset + 8)
        info.header_package_size = pkg_be64(data + kPkgSizeOffset);

    // The header carries the intended total length, but the relay can only feed
    // the bytes the browser actually owns: prefer the browser's File.size when
    // it is present and keep the header value for diagnostics/tests.
    if (package_size == 0)
        info.package_size = info.header_package_size;

    if (info.content_id.empty())
    {
        info.error = "package header has no content id";
        return info;
    }

    if (!pkg_content_id_valid(info.content_id))
    {
        info.error = "package content id is malformed";
        return info;
    }

    info.title_id = pkg_title_id_from_content_id(info.content_id);

    // The SFO is normally inside the PFS body, but fake packages and small
    // images sometimes keep it within the first 4 KiB. Use it when present.
    PkgSfoInfo sfo;
    if (parse_sfo_window(data, length, sfo))
    {
        info.title = sfo.title;
        info.version = sfo.app_ver;
        if (!sfo.title_id.empty())
            info.title_id = sfo.title_id;
    }

    if (info.title.empty())
        info.title = pkg_stem_from_filename(filename);

    if (info.title.empty())
        info.title = info.content_id;

    if (info.version.empty())
        info.version = pkg_version_date_text(info.version_date);

    info.valid = true;
    return info;
}

// ---------------------------------------------------------------------------
// Base64 (the browser uploads the 4 KiB header as JSON)
// ---------------------------------------------------------------------------
inline int base64_value(char c)
{
    if (c >= 'A' && c <= 'Z')
        return c - 'A';
    if (c >= 'a' && c <= 'z')
        return c - 'a' + 26;
    if (c >= '0' && c <= '9')
        return c - '0' + 52;
    if (c == '+')
        return 62;
    if (c == '/')
        return 63;
    return -1;
}

inline std::string base64_decode(const std::string &text, bool *ok = nullptr)
{
    std::string out;
    out.reserve(text.size() / 4 * 3);

    uint32_t accumulator = 0;
    int bits = 0;
    bool padded = false;
    bool failed = false;

    for (char c : text)
    {
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n')
            continue;
        if (c == '=')
        {
            padded = true;
            continue;
        }
        if (padded)
        {
            failed = true;
            break;
        }

        const int value = base64_value(c);
        if (value < 0)
        {
            failed = true;
            break;
        }

        accumulator = (accumulator << 6) | static_cast<uint32_t>(value);
        bits += 6;
        if (bits >= 8)
        {
            bits -= 8;
            out.push_back(static_cast<char>((accumulator >> bits) & 0xFF));
        }
    }

    if (ok != nullptr)
        *ok = !failed;
    if (failed)
        out.clear();
    return out;
}

} // namespace oribus

#endif // ORIBUS_PKG_HEADER_HPP
