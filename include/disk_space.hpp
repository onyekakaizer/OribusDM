/* OribusDM - PS4 download manager
 * disk_space.hpp - free-space policy and output pre-allocation.
 *
 * Header-only and console-independent (only <unistd.h> for ftruncate) so the
 * decisions that matter can be unit tested on a workstation instead of being
 * discovered after a 40-minute download dies with ENOSPC:
 *   - does a fresh download fit, with headroom?
 *   - is this a fresh file (pre-allocate) or a resumed one (never truncate)?
 */
#ifndef ORIBUS_DISK_SPACE_HPP
#define ORIBUS_DISK_SPACE_HPP

#include <cstdint>
#include <string>

#include <sys/types.h>
#include <unistd.h>

#include "oribus.hpp"

namespace oribus {

// Kept clear on top of the download size so the last writes, the .state sidecar
// and an extraction cannot land on a volume with literally zero bytes left.
// v1.0.12 used 32 MiB; 64 MiB is the conservative value for 16 concurrent
// streams, each holding a 256 KiB write batch that flushes in bursts.
constexpr uint64_t kSpaceHeadroom = 64ULL * 1024 * 1024;

// True when a fresh download of `content_length` bytes fits in `free_bytes`
// with kSpaceHeadroom to spare.
//
// An unknown size (0) or unknown free space (0) never blocks a download: the
// console has already proven it can report untrustworthy values for some
// mounts, and a false rejection is worse than a late ENOSPC. The caller is
// responsible for passing real free bytes (see free_space(), which now uses
// statfs() on the console).
inline bool space_allows_download(uint64_t content_length, uint64_t free_bytes)
{
    if (content_length == 0 || free_bytes == 0)
        return true;
    if (content_length > UINT64_MAX - kSpaceHeadroom)
        return false;
    return content_length + kSpaceHeadroom <= free_bytes;
}

// Human-readable rejection: "Not enough free space (need 45.2 GB, only 12.1 GB free)".
// "need" includes the headroom so the two numbers can never look contradictory.
inline std::string insufficient_space_message(uint64_t content_length, uint64_t free_bytes)
{
    const uint64_t needed = content_length > UINT64_MAX - kSpaceHeadroom
                                ? UINT64_MAX
                                : content_length + kSpaceHeadroom;
    return "Not enough free space (need " + format_bytes(needed) + ", only " +
           format_bytes(free_bytes) + " free)";
}

// Only a brand-new output is pre-allocated. A resumed file already spans its
// final size and may already hold completed chunk data beyond the resumed
// offset, so truncating it would destroy bytes that were never re-fetched.
inline bool should_preallocate(bool resumed, uint64_t content_length)
{
    return !resumed && content_length > 0;
}

// Reserve the full extent up front so 16 concurrent pwrite() workers do not
// force the filesystem to extend the inode (and zero sparse gaps) in 4 KiB
// steps while they write. Best-effort: a filesystem that refuses pre-allocation
// still grows correctly on demand, so the caller only logs the failure.
inline bool preallocate_fd(int fd, uint64_t content_length)
{
    if (fd < 0)
        return false;
    if (content_length == 0)
        return true;
    if (content_length > static_cast<uint64_t>(INT64_MAX))
        return false;
    return ftruncate(fd, static_cast<off_t>(content_length)) == 0;
}

} // namespace oribus

#endif // ORIBUS_DISK_SPACE_HPP
