/* OribusDM - PS4 download manager
 * ps4_statfs.hpp - the FreeBSD 9 / Orbis kernel `struct statfs` ABI.
 *
 * The OpenOrbis libc's statvfs()/statfs() do not reliably surface the kernel's
 * counters on retail hardware (every field reads as zero), so storage_info()
 * issues SYS_statfs (396) directly and reads the reply through this layout.
 *
 * The leading field offsets are the syscall ABI and must never change:
 *   f_bsize  16, f_blocks 32, f_bfree 40, f_bavail 48.
 *
 * `pad` is NOT the full kernel structure: the FreeBSD 9 struct also carries
 * fstypename/mntfromname/mntonname arrays and is 472 bytes (see
 * ps4_statfs_mount below). fstatfs() therefore writes into a larger backing
 * buffer (see oribus.cpp) and only the first sizeof(ps4_statfs) bytes are copied
 * back into this type, so a kernel copyout can never overrun the stack while
 * these offsets stay authoritative.
 *
 * ps4_statfs_mount is the same ABI with the mount-point names, which is the
 * record layout getfsstat() (syscall 395) returns: a fixed 472-byte stride
 * matching FreeBSD 9's MNAMELEN (88) / MFSNAMELEN (16).
 */
#ifndef ORIBUS_PS4_STATFS_HPP
#define ORIBUS_PS4_STATFS_HPP

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace oribus {

struct ps4_statfs
{
    uint32_t f_version;   //   0
    uint32_t f_type;      //   4
    uint64_t f_flags;     //   8
    uint64_t f_bsize;     //  16
    uint64_t f_iosize;    //  24
    uint64_t f_blocks;    //  32
    uint64_t f_bfree;     //  40
    int64_t  f_bavail;    //  48
    uint8_t  pad[512];    //  56
};

static_assert(offsetof(ps4_statfs, f_version) == 0, "statfs ABI: f_version");
static_assert(offsetof(ps4_statfs, f_type) == 4, "statfs ABI: f_type");
static_assert(offsetof(ps4_statfs, f_flags) == 8, "statfs ABI: f_flags");
static_assert(offsetof(ps4_statfs, f_bsize) == 16, "statfs ABI: f_bsize");
static_assert(offsetof(ps4_statfs, f_iosize) == 24, "statfs ABI: f_iosize");
static_assert(offsetof(ps4_statfs, f_blocks) == 32, "statfs ABI: f_blocks");
static_assert(offsetof(ps4_statfs, f_bfree) == 40, "statfs ABI: f_bfree");
static_assert(offsetof(ps4_statfs, f_bavail) == 48, "statfs ABI: f_bavail");
static_assert(sizeof(ps4_statfs) == 568, "statfs ABI: 56-byte header + 512 pad");

// total = f_blocks * f_bsize
inline uint64_t ps4_statfs_total(const ps4_statfs &st)
{
    return st.f_blocks * st.f_bsize;
}

// free = max(f_bavail, 0) * f_bsize. f_bavail is signed in the kernel ABI.
inline uint64_t ps4_statfs_free(const ps4_statfs &st)
{
    const uint64_t blocks = st.f_bavail > 0 ? static_cast<uint64_t>(st.f_bavail) : 0;
    return blocks * st.f_bsize;
}

// ---------------------------------------------------------------------------
// getfsstat() mount-table record (FreeBSD 9 ABI)
// ---------------------------------------------------------------------------
// MFSNAMELEN = 16, MNAMELEN = 88 and the fixed fields above put
// f_mntfromname at 296 and f_mntonname at 384; one record is 472 bytes. The
// kernel writes an array of these back-to-back for sys_getfsstat (395).
constexpr size_t kPs4StatfsRecordSize = 472;
constexpr size_t kPs4FsTypeLen       = 16;
constexpr size_t kPs4MntNameLen      = 88;
constexpr size_t kPs4MntFromOffset   = 296;
constexpr size_t kPs4MntNameOffset   = 384;

// getfsstat() mode argument (FreeBSD MNT_WAIT / MNT_NOWAIT).
constexpr int kPs4MntWait   = 1;
constexpr int kPs4MntNowait = 2;

struct ps4_statfs_mount
{
    uint32_t f_version;            //   0
    uint32_t f_type;               //   4
    uint64_t f_flags;              //   8
    uint64_t f_bsize;              //  16
    uint64_t f_iosize;             //  24
    uint64_t f_blocks;             //  32
    uint64_t f_bfree;              //  40
    int64_t  f_bavail;             //  48
    uint64_t f_files;              //  56
    int64_t  f_ffree;              //  64
    uint64_t f_syncwrites;         //  72
    uint64_t f_asyncwrites;        //  80
    uint64_t f_syncreads;          //  88
    uint64_t f_asyncreads;         //  96
    uint64_t f_spare[10];          // 104 .. 184
    uint32_t f_namemax;            // 184
    uint32_t f_owner;              // 188
    int32_t  f_fsid[2];            // 192
    char     f_charspare[80];      // 200 .. 280
    char     f_fstypename[kPs4FsTypeLen];  // 280
    char     f_mntfromname[kPs4MntNameLen]; // 296
    char     f_mntonname[kPs4MntNameLen];   // 384 .. 472
};

static_assert(offsetof(ps4_statfs_mount, f_bsize) == 16, "getfsstat ABI: f_bsize");
static_assert(offsetof(ps4_statfs_mount, f_blocks) == 32, "getfsstat ABI: f_blocks");
static_assert(offsetof(ps4_statfs_mount, f_bavail) == 48, "getfsstat ABI: f_bavail");
static_assert(offsetof(ps4_statfs_mount, f_fstypename) == 280, "getfsstat ABI: fstypename");
static_assert(offsetof(ps4_statfs_mount, f_mntfromname) == kPs4MntFromOffset,
              "getfsstat ABI: mntfromname");
static_assert(offsetof(ps4_statfs_mount, f_mntonname) == kPs4MntNameOffset,
              "getfsstat ABI: mntonname");
static_assert(sizeof(ps4_statfs_mount) == kPs4StatfsRecordSize,
              "getfsstat ABI: 472-byte record stride");

inline uint64_t ps4_statfs_total(const ps4_statfs_mount &st)
{
    return st.f_blocks * st.f_bsize;
}

inline uint64_t ps4_statfs_free(const ps4_statfs_mount &st)
{
    const uint64_t blocks = st.f_bavail > 0 ? static_cast<uint64_t>(st.f_bavail) : 0;
    return blocks * st.f_bsize;
}

// One parsed mount-table entry.
struct ps4_mount_entry
{
    std::string mount_point;   // f_mntonname, e.g. "/data" or "/mnt/usb0"
    std::string fs_type;       // f_fstypename, e.g. "ufs" / "exfatfs"
    std::string device;        // f_mntfromname
    uint64_t total_bytes = 0;
    uint64_t free_bytes = 0;

    bool usable() const { return total_bytes > 0; }
};

// Copy a kernel fixed-size string (not guaranteed NUL-terminated).
inline std::string ps4_fixed_string(const char *data, size_t capacity)
{
    size_t length = 0;
    while (length < capacity && data[length] != '\0')
        ++length;
    return std::string(data, length);
}

// "/data/pkg/" -> "/data/pkg"; "/" stays "/".
inline std::string normalize_mount_path(const std::string &path)
{
    std::string out = path;
    while (out.size() > 1 && out.back() == '/')
        out.pop_back();
    return out;
}

// True when `mount_point` is an ancestor of (or equal to) `path`. Path
// components are compared, so "/data" does not cover "/database".
inline bool mount_point_covers(const std::string &mount_point, const std::string &path)
{
    const std::string mount = normalize_mount_path(mount_point);
    const std::string target = normalize_mount_path(path);
    if (mount.empty() || target.empty())
        return false;
    if (mount == "/")
        return true;
    if (target == mount)
        return true;
    return target.size() > mount.size() && target.compare(0, mount.size(), mount) == 0 &&
           target[mount.size()] == '/';
}

// Parse `getfsstat` output. `bytes` may be smaller than one record (returns an
// empty table) and is rounded down to whole records.
inline std::vector<ps4_mount_entry> parse_ps4_mount_table(
    const unsigned char *raw, size_t bytes, size_t stride = kPs4StatfsRecordSize)
{
    std::vector<ps4_mount_entry> mounts;
    if (raw == nullptr || stride < sizeof(ps4_statfs_mount))
        return mounts;

    for (size_t offset = 0; offset + stride <= bytes; offset += stride)
    {
        ps4_statfs_mount record;
        std::memcpy(&record, raw + offset, sizeof(record));

        ps4_mount_entry entry;
        entry.mount_point = ps4_fixed_string(record.f_mntonname, kPs4MntNameLen);
        entry.fs_type = ps4_fixed_string(record.f_fstypename, kPs4FsTypeLen);
        entry.device = ps4_fixed_string(record.f_mntfromname, kPs4MntNameLen);
        entry.total_bytes = ps4_statfs_total(record);
        entry.free_bytes = ps4_statfs_free(record);

        if (!entry.mount_point.empty())
            mounts.push_back(std::move(entry));
    }

    return mounts;
}

// Longest mount-point prefix with usable counters, or -1. The mount table is
// searched instead of the filesystem so a sandbox that refuses open() still
// reports real numbers.
inline int find_ps4_mount(const std::vector<ps4_mount_entry> &mounts, const std::string &path)
{
    int best = -1;
    size_t best_length = 0;

    for (size_t i = 0; i < mounts.size(); ++i)
    {
        const ps4_mount_entry &mount = mounts[i];
        if (!mount.usable() || !mount_point_covers(mount.mount_point, path))
            continue;

        const std::string normalized = normalize_mount_path(mount.mount_point);
        const size_t length = normalized.size();
        if (best < 0 || length > best_length)
        {
            best = static_cast<int>(i);
            best_length = length;
        }
    }

    return best;
}

} // namespace oribus

#endif // ORIBUS_PS4_STATFS_HPP
