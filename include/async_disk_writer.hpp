/* OribusDM - PS4 download manager
 * async_disk_writer.hpp - bounded, offset-sorted disk writer queue.
 *
 * v1.0.24 moved every positional write off the 24+ network worker threads. A
 * worker fills its 512 KiB coalescing block, pushes {offset, length, block}
 * onto this queue, and immediately returns to sceHttpReadData(). One dedicated
 * writer thread per job drains a wake-up batch, sorts it by ascending file
 * offset, merges adjacent runs, and issues sequential pwrite() calls. On a
 * 5400 rpm PS4 HDD that turns 24-way random head thrashing into a forward
 * sweep.
 *
 * v1.0.30 raises the high-water budget to 128 MiB (256 x 512 KiB) and makes the
 * out-of-order contract explicit: a queued block is written to its own file
 * offset as soon as the writer reaches it in the ascending batch, with no
 * contiguous-frontier barrier. A single stalled connection therefore cannot
 * pin the other 23 workers behind a missing earlier block - the only
 * backpressure is the 256-block queue itself, which is 4x more than the seven
 * blocks a 24-stream burst can produce between two writer wake-ups.
 *
 * Blocks are allocated lazily up to the ceiling and recycled through a free
 * list, so the download path never pays heap churn and the plugin reaches
 * 128 MiB only when the disk is genuinely behind.
 *
 * Durability is tracked separately from live network progress:
 *   - the engine's RangeScheduler still advances on enqueue, so the UI speed
 *     and work stealing see real-time bytes;
 *   - DurableProgress is advanced only after pwrite() returns, and
 *     save_job_state() serialises only those intervals, so a crash can never
 *     record unflushed RAM as downloaded.
 *
 * Header-only and injectable (WriteFn) so the host tests can exercise sorting,
 * coalescing, backpressure, free-list reuse and ENOSPC propagation without a
 * PS4.
 */
#ifndef ORIBUS_ASYNC_DISK_WRITER_HPP
#define ORIBUS_ASYNC_DISK_WRITER_HPP

#include <algorithm>
#include <cerrno>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <functional>
#include <mutex>
#include <new>
#include <pthread.h>
#include <string>
#include <utility>
#include <vector>

#include <unistd.h>

#include "oribus.hpp"

namespace oribus {

// v1.0.30: 128 MiB high-water mark (256 x 512 KiB). See the header comment for
// why the queue, not a contiguous frontier, is the only backpressure.
constexpr uint64_t kAsyncDiskBudgetBytes = 128ULL * 1024 * 1024;
constexpr size_t kAsyncDiskBlockSize = kWriteBufferSize;   // 512 KiB
constexpr size_t kAsyncDiskMaxBlocks =
    static_cast<size_t>(kAsyncDiskBudgetBytes / kAsyncDiskBlockSize);   // 256
static_assert(kAsyncDiskMaxBlocks == 256, "128 MiB / 512 KiB must be 256 blocks");
static_assert(kAsyncDiskMaxBlocks >= 8 * static_cast<size_t>(kMaxWorkers),
              "the queue must absorb several blocks per live stream");

// The background plugin uses the same 128 MiB ceiling. Blocks are allocated on
// demand and recycled, so a healthy HDD never approaches it; only a disk that
// has fallen behind a 24-stream download holds the whole budget, which is
// exactly when dropping the transfer rate would be worse. Keeping one constant
// means app and plugin behave identically when a job resumes in the other.
constexpr uint64_t kAsyncDiskPrxBudgetBytes = kAsyncDiskBudgetBytes;
constexpr size_t kAsyncDiskPrxMaxBlocks = kAsyncDiskMaxBlocks;

// Select the queue depth for the process that owns the writer.
inline size_t async_disk_max_blocks(bool plugin_mode)
{
    (void)plugin_mode;
    return kAsyncDiskMaxBlocks;
}

// A single pwrite() is fed from a reusable scratch buffer no larger than this;
// larger contiguous runs are written as several sequential segments.
constexpr uint64_t kAsyncMergeMaxBytes = 2ULL * 1024 * 1024;

struct AsyncDiskRun
{
    uint64_t offset = 0;
    uint64_t length = 0;
    size_t blocks = 0;
};

// Input must be sorted by offset. Adjacent/overlapping spans are folded into
// one run; the result is what the writer thread issues as sequential I/O.
inline std::vector<AsyncDiskRun> coalesce_async_spans(std::vector<AsyncDiskRun> spans)
{
    std::sort(spans.begin(), spans.end(),
              [](const AsyncDiskRun &a, const AsyncDiskRun &b) { return a.offset < b.offset; });

    std::vector<AsyncDiskRun> runs;
    for (const AsyncDiskRun &span : spans)
    {
        if (span.length == 0)
            continue;
        if (!runs.empty())
        {
            AsyncDiskRun &last = runs.back();
            const uint64_t last_end = last.offset + last.length;
            if (span.offset <= last_end)
            {
                const uint64_t span_end = span.offset + span.length;
                if (span_end > last_end)
                    last.length = span_end - last.offset;
                last.blocks += span.blocks;
                continue;
            }
        }
        runs.push_back(span);
    }
    return runs;
}

// Thread-safe, merged durable byte intervals. Only the writer thread calls
// note_written(); save_job_state()/load_job_state() use the snapshot.
class DurableProgress
{
public:
    void reset()
    {
        std::lock_guard<std::mutex> guard(mutex_);
        ranges_.clear();
        bytes_ = 0;
    }

    void seed(const std::vector<std::pair<uint64_t, uint64_t>> &ranges)
    {
        std::lock_guard<std::mutex> guard(mutex_);
        ranges_.clear();
        for (const auto &range : ranges)
            add_locked(range.first, range.second);
        recompute_locked();
    }

    void note_written(uint64_t offset, uint64_t length)
    {
        if (length == 0)
            return;
        std::lock_guard<std::mutex> guard(mutex_);
        add_locked(offset, offset + length);
        recompute_locked();
    }

    std::vector<std::pair<uint64_t, uint64_t>> intervals() const
    {
        std::lock_guard<std::mutex> guard(mutex_);
        return ranges_;
    }

    uint64_t bytes() const
    {
        std::lock_guard<std::mutex> guard(mutex_);
        return bytes_;
    }

private:
    void add_locked(uint64_t start, uint64_t end)
    {
        if (end <= start)
            return;

        std::vector<std::pair<uint64_t, uint64_t>> merged;
        merged.reserve(ranges_.size() + 1);
        bool inserted = false;

        for (const auto &range : ranges_)
        {
            if (range.second < start)
            {
                merged.push_back(range);
            }
            else if (end < range.first)
            {
                if (!inserted)
                {
                    merged.push_back({start, end});
                    inserted = true;
                }
                merged.push_back(range);
            }
            else
            {
                start = std::min(start, range.first);
                end = std::max(end, range.second);
            }
        }

        if (!inserted)
            merged.push_back({start, end});
        ranges_.swap(merged);
    }

    void recompute_locked()
    {
        uint64_t total = 0;
        for (const auto &range : ranges_)
            total += range.second - range.first;
        bytes_ = total;
    }

    mutable std::mutex mutex_;
    std::vector<std::pair<uint64_t, uint64_t>> ranges_;
    uint64_t bytes_ = 0;
};

class AsyncDiskWriter
{
public:
    struct Block
    {
        std::vector<uint8_t> data;
        uint64_t offset = 0;
        size_t length = 0;
    };

    // Return bytes written (>= 0) or -1 with errno set. A short return is
    // treated as a write failure by the writer thread.
    using WriteFn = std::function<ssize_t(int fd, uint64_t offset, const uint8_t *data,
                                          size_t length)>;

    struct Stats
    {
        uint64_t blocks_enqueued = 0;
        uint64_t blocks_written = 0;
        uint64_t bytes_written = 0;
        uint64_t batches = 0;
        uint64_t merged_writes = 0;
        uint64_t buffers_allocated = 0;
        uint64_t buffers_reused = 0;
    };

    explicit AsyncDiskWriter(int fd,
                             WriteFn write_fn = WriteFn(),
                             size_t block_size = kAsyncDiskBlockSize,
                             size_t max_blocks = kAsyncDiskMaxBlocks,
                             DurableProgress *durable = nullptr)
        : fd_(fd), write_fn_(std::move(write_fn)), block_size_(block_size == 0 ? 1 : block_size),
          max_blocks_(max_blocks == 0 ? 1 : max_blocks), durable_(durable)
    {
        if (!write_fn_)
            write_fn_ = default_write;
    }

    ~AsyncDiskWriter()
    {
        flush_and_stop();

        std::lock_guard<std::mutex> guard(mutex_);
        for (Block *block : free_blocks_)
            delete block;
        free_blocks_.clear();
        for (Block *block : ready_)
            delete block;
        ready_.clear();
    }

    AsyncDiskWriter(const AsyncDiskWriter &) = delete;
    AsyncDiskWriter &operator=(const AsyncDiskWriter &) = delete;

    bool start()
    {
        std::lock_guard<std::mutex> guard(mutex_);
        if (started_)
            return true;

        pthread_attr_t attributes;
        bool have_attributes = (pthread_attr_init(&attributes) == 0);
        if (have_attributes)
        {
            pthread_attr_setstacksize(&attributes, 2 * 1024 * 1024);
            pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_JOINABLE);
        }

        const int rc = pthread_create(&thread_, have_attributes ? &attributes : nullptr,
                                      &AsyncDiskWriter::thread_entry, this);
        if (have_attributes)
            pthread_attr_destroy(&attributes);

        if (rc != 0)
        {
            failed_ = true;
            error_ = "could not start the disk writer thread";
            return false;
        }

        started_ = true;
        return true;
    }

    // Block until a free block can be reserved. Returns nullptr when the writer
    // is stopping or has failed. The caller owns the block until enqueue() or
    // release_block().
    Block *acquire_block()
    {
        std::unique_lock<std::mutex> lock(mutex_);
        for (;;)
        {
            if (failed_ || stopping_)
                return nullptr;

            if (!free_blocks_.empty())
            {
                Block *block = free_blocks_.back();
                free_blocks_.pop_back();
                ++stats_.buffers_reused;
                block->length = 0;
                block->offset = 0;
                return block;
            }

            if (allocated_ < max_blocks_)
            {
                Block *block = new (std::nothrow) Block();
                if (block == nullptr)
                {
                    failed_ = true;
                    error_ = "out of memory allocating a disk block";
                    cv_.notify_all();
                    return nullptr;
                }
                try
                {
                    block->data.resize(block_size_);
                }
                catch (...)
                {
                    delete block;
                    failed_ = true;
                    error_ = "out of memory allocating a disk block";
                    cv_.notify_all();
                    return nullptr;
                }
                ++allocated_;
                ++stats_.buffers_allocated;
                return block;
            }

            // Every buffer is in flight: clean backpressure until the writer
            // completes a batch and returns blocks to the free list.
            cv_.wait(lock);
        }
    }

    bool enqueue(Block *block, uint64_t offset, size_t length)
    {
        if (block == nullptr || length == 0 || length > block->data.size())
        {
            release_block(block);
            return false;
        }

        std::lock_guard<std::mutex> guard(mutex_);
        if (failed_ || stopping_)
        {
            // The caller still owns the block; it will release it.
            return false;
        }

        block->offset = offset;
        block->length = length;
        ready_.push_back(block);
        ++stats_.blocks_enqueued;
        cv_.notify_all();
        return true;
    }

    void release_block(Block *block)
    {
        if (block == nullptr)
            return;

        {
            std::lock_guard<std::mutex> guard(mutex_);
            block->length = 0;
            block->offset = 0;
            free_blocks_.push_back(block);
        }
        cv_.notify_all();
    }

    // Stop accepting work, drain every queued block (sorted/merged), join the
    // writer, and report whether every write succeeded. Idempotent.
    bool flush_and_stop()
    {
        pthread_t thread;
        bool join_thread = false;
        {
            std::lock_guard<std::mutex> guard(mutex_);
            stopping_ = true;
            if (started_ && !stopped_)
            {
                thread = thread_;
                join_thread = true;
                cv_.notify_all();
            }
        }

        if (join_thread)
        {
            pthread_join(thread, nullptr);
            std::lock_guard<std::mutex> guard(mutex_);
            stopped_ = true;
        }
        else
        {
            std::lock_guard<std::mutex> guard(mutex_);
            stopped_ = true;
        }

        std::lock_guard<std::mutex> guard(mutex_);
        return !failed_;
    }

    bool failed() const
    {
        std::lock_guard<std::mutex> guard(mutex_);
        return failed_;
    }

    bool stopped() const
    {
        std::lock_guard<std::mutex> guard(mutex_);
        return stopped_;
    }

    std::string error() const
    {
        std::lock_guard<std::mutex> guard(mutex_);
        return error_;
    }

    Stats stats() const
    {
        std::lock_guard<std::mutex> guard(mutex_);
        return stats_;
    }

    size_t allocated_buffers() const
    {
        std::lock_guard<std::mutex> guard(mutex_);
        return allocated_;
    }

    size_t block_size() const { return block_size_; }

    size_t free_buffers() const
    {
        std::lock_guard<std::mutex> guard(mutex_);
        return free_blocks_.size();
    }

    DurableProgress *durable()
    {
        return durable_;
    }

private:
    static ssize_t default_write(int fd, uint64_t offset, const uint8_t *data, size_t length)
    {
        size_t written = 0;
        while (written < length)
        {
            const ssize_t rc = pwrite(fd, data + written, length - written,
                                      static_cast<off_t>(offset + written));
            if (rc < 0)
            {
                if (errno == EINTR)
                    continue;
                return written > 0 ? static_cast<ssize_t>(written) : -1;
            }
            if (rc == 0)
            {
                errno = EIO;
                return written > 0 ? static_cast<ssize_t>(written) : -1;
            }
            written += static_cast<size_t>(rc);
        }
        return static_cast<ssize_t>(written);
    }

    static void *thread_entry(void *argument)
    {
        AsyncDiskWriter *self = static_cast<AsyncDiskWriter *>(argument);
        try
        {
            self->writer_loop();
        }
        catch (...)
        {
            std::lock_guard<std::mutex> guard(self->mutex_);
            self->failed_ = true;
            self->error_ = "disk writer thread threw an exception";
            self->cv_.notify_all();
        }
        return nullptr;
    }

    void writer_loop()
    {
        for (;;)
        {
            std::vector<Block *> batch;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                cv_.wait(lock, [&]() { return stopping_ || failed_ || !ready_.empty(); });

                if (failed_)
                    break;
                if (ready_.empty())
                {
                    if (stopping_)
                        break;
                    continue;
                }

                batch.swap(ready_);
                ++stats_.batches;
            }

            if (!write_batch(batch))
                break;

            std::lock_guard<std::mutex> guard(mutex_);
            if (stopping_ && ready_.empty())
                break;
        }

        // A failed writer must not leave producers waiting forever.
        std::vector<Block *> leftover;
        {
            std::lock_guard<std::mutex> guard(mutex_);
            leftover.swap(ready_);
            cv_.notify_all();
        }
        for (Block *block : leftover)
            release_block(block);
    }

    bool write_batch(std::vector<Block *> &batch)
    {
        std::sort(batch.begin(), batch.end(),
                  [](const Block *a, const Block *b) { return a->offset < b->offset; });

        size_t index = 0;
        while (index < batch.size())
        {
            // Build the longest contiguous segment starting at `index`, capped
            // by the reusable merge scratch size.
            uint64_t segment_offset = batch[index]->offset;
            uint64_t segment_length = 0;
            size_t segment_blocks = 0;
            size_t cursor = index;

            while (cursor < batch.size())
            {
                const Block *block = batch[cursor];
                const uint64_t expected = segment_offset + segment_length;
                if (segment_blocks > 0 && block->offset != expected)
                    break;
                if (segment_blocks > 0 &&
                    segment_length + block->length > kAsyncMergeMaxBytes)
                    break;

                segment_length += block->length;
                ++segment_blocks;
                ++cursor;
            }

            if (!write_segment(segment_offset, segment_length, batch, index, segment_blocks))
            {
                // Successful earlier segments already went back to the free
                // list; release this failed segment and every block after it.
                for (size_t i = index; i < batch.size(); ++i)
                    release_block(batch[i]);
                return false;
            }

            if (segment_blocks > 1)
            {
                std::lock_guard<std::mutex> guard(mutex_);
                ++stats_.merged_writes;
            }

            for (size_t i = index; i < cursor; ++i)
                release_block(batch[i]);
            index = cursor;
        }

        return true;
    }

    bool write_segment(uint64_t offset, uint64_t length, std::vector<Block *> &batch,
                       size_t begin, size_t count)
    {
        if (count == 0)
            return true;

        const uint8_t *data = nullptr;
        if (count == 1)
        {
            data = batch[begin]->data.data();
        }
        else
        {
            if (merge_buffer_.size() < length)
            {
                try
                {
                    merge_buffer_.resize(static_cast<size_t>(length));
                }
                catch (...)
                {
                    set_write_error(offset, ENOMEM);
                    return false;
                }
            }
            size_t cursor = 0;
            for (size_t i = begin; i < begin + count; ++i)
            {
                std::memcpy(merge_buffer_.data() + cursor, batch[i]->data.data(),
                            batch[i]->length);
                cursor += batch[i]->length;
            }
            data = merge_buffer_.data();
        }

        errno = 0;
        ssize_t written = -1;
        try
        {
            written = write_fn_(fd_, offset, data, static_cast<size_t>(length));
        }
        catch (...)
        {
            errno = EIO;
        }
        if (written < 0)
        {
            set_write_error(offset, errno);
            return false;
        }

        if (static_cast<uint64_t>(written) != length)
        {
            if (written > 0 && durable_ != nullptr)
                durable_->note_written(offset, static_cast<uint64_t>(written));
            set_write_error(offset, errno != 0 ? errno : EIO);
            return false;
        }

        if (durable_ != nullptr)
            durable_->note_written(offset, length);

        {
            std::lock_guard<std::mutex> guard(mutex_);
            stats_.blocks_written += count;
            stats_.bytes_written += length;
        }
        return true;
    }

    void set_write_error(uint64_t offset, int err)
    {
        std::lock_guard<std::mutex> guard(mutex_);
        failed_ = true;
        std::string message = "disk write failed at offset " + std::to_string(offset);
        if (err != 0)
        {
            message += ": ";
            message += strerror(err);
            message += " (errno " + std::to_string(err) + ")";
        }
        error_ = message;
        cv_.notify_all();
    }

    int fd_ = -1;
    WriteFn write_fn_;
    size_t block_size_;
    size_t max_blocks_;
    DurableProgress *durable_ = nullptr;

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::vector<Block *> ready_;
    std::vector<Block *> free_blocks_;
    size_t allocated_ = 0;

    pthread_t thread_{};
    bool started_ = false;
    bool stopping_ = false;
    bool stopped_ = false;
    bool failed_ = false;
    std::string error_;
    Stats stats_;
    std::vector<uint8_t> merge_buffer_;
};

// Network-side writer. It owns one 512 KiB block at a time, enqueues it when
// full (or at a claim boundary), and advances the live scheduler only after the
// block has been accepted by the queue. Durability is advanced later by the
// writer thread. Drop-in replacement for ChunkWriter's append/flush/reset API.
class AsyncChunkWriter
{
public:
    using LimitFn = std::function<uint64_t()>;
    using CommitFn = std::function<void(uint64_t)>;

    AsyncChunkWriter(AsyncDiskWriter &writer, LimitFn limit, CommitFn commit,
                     size_t capacity = kAsyncDiskBlockSize)
        : writer_(writer), limit_fn_(std::move(limit)), commit_(std::move(commit)),
          capacity_(std::min(capacity == 0 ? 1 : capacity, writer.block_size()))
    {
    }

    ~AsyncChunkWriter()
    {
        if (block_ != nullptr)
            writer_.release_block(block_);
    }

    AsyncChunkWriter(const AsyncChunkWriter &) = delete;
    AsyncChunkWriter &operator=(const AsyncChunkWriter &) = delete;

    uint64_t position() const { return position_; }
    bool failed() const { return failed_ || writer_.failed(); }
    size_t capacity() const { return capacity_; }
    size_t buffered() const { return block_ == nullptr ? 0 : block_->length; }
    uint64_t flushes() const { return flushes_; }

    void reset(uint64_t position)
    {
        if (block_ != nullptr)
            flush();
        if (failed_)
            return;
        position_ = position;
        block_start_ = position;
        limit_ = limit_fn_ ? limit_fn_() : UINT64_MAX;
    }

    bool append(const uint8_t *data, size_t length)
    {
        if (failed_)
            return false;

        size_t offset = 0;
        while (offset < length)
        {
            if (!ensure_block())
                return false;

            const uint64_t write_pos = block_start_ + block_->length;
            if (write_pos >= limit_)
            {
                if (!limit_fn_)
                    return false;
                limit_ = limit_fn_();
                if (write_pos >= limit_)
                    return false;
            }

            const size_t room = capacity_ - block_->length;
            const uint64_t allowed64 = limit_ - write_pos;
            const size_t allowed =
                allowed64 < room ? static_cast<size_t>(allowed64) : room;
            const size_t take = std::min(allowed, length - offset);
            if (take == 0)
                return false;

            std::memcpy(block_->data.data() + block_->length, data + offset, take);
            block_->length += take;
            offset += take;

            if (block_->length == capacity_ && !enqueue_current())
                return false;
        }
        return true;
    }

    bool flush()
    {
        if (failed_)
            return false;
        if (block_ != nullptr && block_->length > 0)
            return enqueue_current();
        if (block_ != nullptr)
        {
            writer_.release_block(block_);
            block_ = nullptr;
        }
        return true;
    }

private:
    bool ensure_block()
    {
        if (block_ != nullptr)
            return true;

        block_ = writer_.acquire_block();
        if (block_ == nullptr)
        {
            failed_ = true;
            return false;
        }
        block_start_ = position_;
        block_->length = 0;
        block_->offset = block_start_;
        return true;
    }

    bool enqueue_current()
    {
        if (block_ == nullptr || block_->length == 0)
            return true;

        const size_t length = block_->length;
        if (!writer_.enqueue(block_, block_start_, length))
        {
            writer_.release_block(block_);
            block_ = nullptr;
            failed_ = true;
            return false;
        }

        block_ = nullptr;
        position_ = block_start_ + length;
        block_start_ = position_;
        ++flushes_;
        if (commit_)
            commit_(position_);
        return true;
    }

    AsyncDiskWriter &writer_;
    LimitFn limit_fn_;
    CommitFn commit_;
    size_t capacity_;
    AsyncDiskWriter::Block *block_ = nullptr;
    uint64_t position_ = 0;
    uint64_t block_start_ = 0;
    uint64_t limit_ = 0;
    uint64_t flushes_ = 0;
    bool failed_ = false;
};

} // namespace oribus

#endif // ORIBUS_ASYNC_DISK_WRITER_HPP
