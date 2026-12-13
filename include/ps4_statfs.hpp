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
 * fstypename/mntfromname/mntonname arrays and is ~2168 bytes. The syscall
 * therefore writes into a larger backing buffer (see oribus.cpp) and only the
 * first sizeof(ps4_statfs) bytes are copied back into this type, so a kernel
 * copyout can never overrun the stack while these offsets stay authoritative.
 */
#ifndef ORIBUS_PS4_STATFS_HPP
#define ORIBUS_PS4_STATFS_HPP

#include <cstddef>
#include <cstdint>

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

} // namespace oribus

#endif // ORIBUS_PS4_STATFS_HPP
