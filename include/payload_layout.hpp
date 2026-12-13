/* OribusDM - PS4 download manager
 * payload_layout.hpp - layout and pure helpers for OribusDM-Loader.bin.
 *
 * The loader is a position-independent OrbisOS kernel payload for GoldHEN's
 * BinLoader (:9090). BinLoader jumps to the first byte of the blob, so the blob
 * starts with a relative jump over a 64-byte header; the entry code begins at
 * kEntryOffset.
 *
 * This header contains only freestanding-safe layout/scanning helpers so the
 * same code is compiled into the payload and exercised by the host tests.
 */
#ifndef ORIBUS_PAYLOAD_LAYOUT_HPP
#define ORIBUS_PAYLOAD_LAYOUT_HPP

#include <cstddef>
#include <cstdint>

namespace oribus {
namespace payload {

constexpr uint8_t kMagic[8] = {'O', 'R', 'I', 'B', 'L', 'D', 'R', '1'};
constexpr uint32_t kVersion = 1;
constexpr uint16_t kHeaderSize = 64;
constexpr uint16_t kEntryOffset = 64;
constexpr uint8_t kEntryJumpOpcode = 0xEB;   // jmp rel8
constexpr int8_t kEntryJumpOffset = static_cast<int8_t>(kEntryOffset - 2);

// Offsets inside the header.
constexpr size_t kOffsetJumpOpcode = 0;
constexpr size_t kOffsetJumpDelta = 1;
constexpr size_t kOffsetMagic = 2;
constexpr size_t kOffsetVersion = 10;
constexpr size_t kOffsetHeaderSize = 14;
constexpr size_t kOffsetEntry = 18;
constexpr size_t kOffsetFlags = 22;

inline uint32_t read_u32(const uint8_t *data)
{
    return static_cast<uint32_t>(data[0]) | (static_cast<uint32_t>(data[1]) << 8) |
           (static_cast<uint32_t>(data[2]) << 16) | (static_cast<uint32_t>(data[3]) << 24);
}

inline void write_u32(uint8_t *data, uint32_t value)
{
    data[0] = static_cast<uint8_t>(value & 0xFF);
    data[1] = static_cast<uint8_t>((value >> 8) & 0xFF);
    data[2] = static_cast<uint8_t>((value >> 16) & 0xFF);
    data[3] = static_cast<uint8_t>((value >> 24) & 0xFF);
}

// Fill a 64-byte header. The entry code itself is emitted by the assembly stub,
// which places the same bytes at the start of the blob.
inline void write_header(uint8_t *out, size_t size, uint32_t flags = 0)
{
    if (out == nullptr || size < kHeaderSize)
        return;

    for (size_t index = 0; index < size; ++index)
        out[index] = 0;

    out[kOffsetJumpOpcode] = kEntryJumpOpcode;
    out[kOffsetJumpDelta] = static_cast<uint8_t>(kEntryJumpOffset);
    for (size_t index = 0; index < sizeof(kMagic); ++index)
        out[kOffsetMagic + index] = kMagic[index];
    write_u32(out + kOffsetVersion, kVersion);
    write_u32(out + kOffsetHeaderSize, kHeaderSize);
    write_u32(out + kOffsetEntry, kEntryOffset);
    write_u32(out + kOffsetFlags, flags);
}

// Validate that a blob starts with the expected jump/header and that the jump
// lands exactly on the entry offset.
inline bool validate_header(const uint8_t *data, size_t size)
{
    if (data == nullptr || size < kHeaderSize)
        return false;

    if (data[kOffsetJumpOpcode] != kEntryJumpOpcode)
        return false;

    const int8_t delta = static_cast<int8_t>(data[kOffsetJumpDelta]);
    const int64_t target = static_cast<int64_t>(kOffsetJumpOpcode) + 2 + delta;
    if (target != static_cast<int64_t>(kEntryOffset))
        return false;

    for (size_t index = 0; index < sizeof(kMagic); ++index)
    {
        if (data[kOffsetMagic + index] != kMagic[index])
            return false;
    }

    if (read_u32(data + kOffsetVersion) != kVersion)
        return false;
    if (read_u32(data + kOffsetHeaderSize) != kHeaderSize)
        return false;
    if (read_u32(data + kOffsetEntry) != kEntryOffset)
        return false;

    return true;
}

// Byte pattern with a per-byte mask: 0xFF means "must match", 0x00 means
// "wildcard". Allproc/proc_rwmem signatures are firmware-versioned, so the
// payload scans a list of masked patterns instead of using fixed offsets.
struct Pattern
{
    const uint8_t *bytes = nullptr;
    const uint8_t *mask = nullptr;
    size_t length = 0;
};

inline bool pattern_matches(const uint8_t *data, const Pattern &pattern)
{
    if (data == nullptr || pattern.bytes == nullptr || pattern.length == 0)
        return false;

    for (size_t index = 0; index < pattern.length; ++index)
    {
        const uint8_t mask = pattern.mask != nullptr ? pattern.mask[index] : 0xFF;
        if ((data[index] & mask) != (pattern.bytes[index] & mask))
            return false;
    }
    return true;
}

// First match in [start, start+size), or nullptr.
inline const uint8_t *scan_pattern(const uint8_t *start, size_t size,
                                   const Pattern &pattern)
{
    if (start == nullptr || pattern.length == 0 || size < pattern.length)
        return nullptr;

    const size_t last = size - pattern.length;
    for (size_t offset = 0; offset <= last; ++offset)
    {
        if (pattern_matches(start + offset, pattern))
            return start + offset;
    }
    return nullptr;
}

// --- proc-table heuristics ------------------------------------------------

struct ProcIdentity
{
    int32_t pid = 0;
    char comm[32] = {};
};

inline bool ascii_comm_plausible(const char *comm, size_t length)
{
    if (comm == nullptr || length == 0)
        return false;

    size_t seen = 0;
    for (size_t index = 0; index < length; ++index)
    {
        const unsigned char ch = static_cast<unsigned char>(comm[index]);
        if (ch == 0)
            return seen > 0;
        if (ch < 0x20 || ch > 0x7E)
            return false;
        ++seen;
    }
    return seen > 0;
}

inline bool proc_identity_is_shellui(const ProcIdentity &proc)
{
    if (proc.pid == 38)
        return true;

    const char *name = proc.comm;
    auto equals_ci = [name](const char *candidate) {
        for (size_t index = 0; candidate[index] != '\0'; ++index)
        {
            char left = name[index];
            if (left >= 'A' && left <= 'Z')
                left = static_cast<char>(left - 'A' + 'a');
            if (left != candidate[index])
                return false;
        }
        return name[0] != '\0';
    };

    return equals_ci("sceshellui") || equals_ci("shellui") || equals_ci("npxs20001");
}

// A candidate allproc walk is only trusted when its samples look like a real
// process table: strictly increasing, non-zero PIDs and printable comm names.
inline bool validate_proc_table(const ProcIdentity *entries, size_t count)
{
    if (entries == nullptr || count == 0)
        return false;

    int32_t previous = 0;
    for (size_t index = 0; index < count; ++index)
    {
        if (entries[index].pid <= previous)
            return false;
        if (!ascii_comm_plausible(entries[index].comm, sizeof(entries[index].comm)))
            return false;
        previous = entries[index].pid;
    }
    return true;
}

} // namespace payload
} // namespace oribus

#endif // ORIBUS_PAYLOAD_LAYOUT_HPP
