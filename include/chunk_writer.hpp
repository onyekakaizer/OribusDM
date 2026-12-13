/* OribusDM - PS4 download manager
 * chunk_writer.hpp - lock-free per-worker write coalescing.
 *
 * libSceHttp hands back whatever a single socket read produced (often 8-64 KiB),
 * and pwrite()ing each fragment straight through turns 24 streams into a storm
 * of small, interleaved HDD writes. Every seek on the console's 5400 rpm drive
 * costs milliseconds, which is exactly what showed up as the occasional
 * 6 MB/s dip in the sustained floor. Each worker therefore owns a private
 * kWriteBufferSize (512 KiB) heap arena: recv() chunks are memcpy'd into it
 * without taking the engine's range mutex, and one pwrite() flushes the arena
 * when it is full (or when the claim completes / the job pauses).
 *
 * Two invariants make this safe to resume from:
 *   * the buffer lives on the heap (worker stacks are only 1 MiB), and
 *   * the caller's commit callback advances the claim's done counter only after
 *     the whole arena has actually reached the file, so the .state sidecar can
 *     never point past data that is still in RAM.
 * A failed flush leaves the counters at the last durable byte; the batch is
 * dropped and simply fetched again on resume, which is idempotent.
 *
 * The claim's end may shrink while we write (a thief bisected it, or a hedge
 * was committed). The limit callback is re-read only when the buffer crosses
 * the known boundary (and after each flush), never once per packet. Bytes
 * written past a shrunken end are harmless: they are the same file offsets the
 * thief is about to fetch, and the commit callback clamps `done` to the span.
 *
 * Header-only and callback-driven so tools/host_test.cpp can exercise the
 * coalescing, boundary capping and flush accounting on a workstation.
 */
#ifndef ORIBUS_CHUNK_WRITER_HPP
#define ORIBUS_CHUNK_WRITER_HPP

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <utility>
#include <vector>

#include <unistd.h>

#include "oribus.hpp"

namespace oribus {

class ChunkWriter
{
public:
    // Re-read the owning claim's exclusive end. Called under the caller's lock.
    using LimitFn = std::function<uint64_t()>;
    // Called after a successful flush with the byte position now durable.
    using CommitFn = std::function<void(uint64_t)>;

    ChunkWriter(int fd, LimitFn limit, CommitFn commit,
                size_t capacity = kWriteBufferSize)
        : fd_(fd), limit_fn_(std::move(limit)), commit_(std::move(commit)),
          capacity_(capacity == 0 ? 1 : capacity)
    {
        buffer_.resize(capacity_);
    }

    uint64_t position() const { return committed_; }
    bool failed() const { return failed_; }
    size_t capacity() const { return capacity_; }
    size_t buffered() const { return used_; }
    uint64_t flushes() const { return flushes_; }

    // Start (or restart) a claim at `position`. One limit read per claim, not
    // per packet, so this must be called without the range mutex held.
    void reset(uint64_t position)
    {
        used_ = 0;
        committed_ = position;
        failed_ = false;
        limit_ = limit_fn_ ? limit_fn_() : UINT64_MAX;
    }

    // DataSink entry point: copy as much as the current claim allows. Returns
    // false when the claim boundary has moved behind us (the worker then
    // re-opens at the new position) or when a flush failed.
    bool append(const uint8_t *data, size_t length)
    {
        if (failed_)
            return false;

        size_t offset = 0;
        while (offset < length)
        {
            const uint64_t write_pos = committed_ + used_;
            if (write_pos >= limit_)
            {
                // The claim may have been bisected or hedged since the last
                // read: refresh once, and stop when it really is finished.
                if (!limit_fn_)
                    return false;
                limit_ = limit_fn_();
                if (write_pos >= limit_)
                    return false;
            }

            const size_t room = capacity_ - used_;
            const uint64_t allowed64 = limit_ - write_pos;
            const size_t allowed = allowed64 < room ? static_cast<size_t>(allowed64) : room;
            const size_t take = std::min(allowed, length - offset);
            if (take == 0)
                return false;

            std::memcpy(buffer_.data() + used_, data + offset, take);
            used_ += take;
            offset += take;

            if (used_ == capacity_ && !flush())
                return false;
        }

        return true;
    }

    // One positional write outside any engine lock. Also used when the claim
    // completes or the job pauses so no acknowledged byte stays in RAM.
    bool flush()
    {
        if (failed_)
            return false;
        if (used_ == 0)
            return true;

        size_t written = 0;
        while (written < used_)
        {
            const ssize_t rc = pwrite(fd_, buffer_.data() + written, used_ - written,
                                      static_cast<off_t>(committed_ + written));
            if (rc < 0)
            {
                if (errno == EINTR)
                    continue;
                used_ = 0;
                failed_ = true;
                return false;
            }
            if (rc == 0)
            {
                used_ = 0;
                failed_ = true;
                return false;
            }
            written += static_cast<size_t>(rc);
        }

        committed_ += used_;
        used_ = 0;
        ++flushes_;

        // Durable now: advance the claim's progress, then refresh the boundary
        // for the next batch (two lock acquisitions per 512 KiB at most).
        if (commit_)
            commit_(committed_);
        if (limit_fn_)
            limit_ = limit_fn_();

        return true;
    }

private:
    int fd_;
    LimitFn limit_fn_;
    CommitFn commit_;
    size_t capacity_;
    uint64_t limit_ = 0;
    uint64_t committed_ = 0;
    size_t used_ = 0;
    uint64_t flushes_ = 0;
    bool failed_ = false;
    std::vector<uint8_t> buffer_;
};

} // namespace oribus

#endif // ORIBUS_CHUNK_WRITER_HPP
