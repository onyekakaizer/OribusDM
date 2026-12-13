/* OribusDM - PS4 download manager
 * speed_meter.hpp - raw, unsmoothed one-second throughput meter.
 *
 * v1.0.32 replaces the scheduler-derived speed readout. The download path
 * increments a lock-free std::atomic<uint64_t> on every sceHttpReadData()
 * result; this meter samples that counter every monitor tick and reports the
 * byte delta across an exactly 1000 ms window, divided by 1.0 s.
 *
 * There is no EMA and no smoothing: the value is literally "bytes received in
 * the last second". Sampling is independent of the range scheduler, so a
 * bisection, hedge commit or socket recycle can never produce a spurious
 * 0 B/s tick while bytes are still arriving.
 *
 * Header-only and free of console dependencies so the host suite can feed it
 * synthetic sample histories (including rotation pauses) and check the exact
 * window arithmetic.
 */
#ifndef ORIBUS_SPEED_METER_HPP
#define ORIBUS_SPEED_METER_HPP

#include <cstddef>
#include <cstdint>

#include "oribus.hpp"

namespace oribus {

// A fixed-size ring of (timestamp, cumulative bytes) samples. The caller
// decides the sampling cadence; the reported window is always kSpeedWindowMs.
class RawSpeedMeter
{
public:
    static constexpr int kCapacity = 16;

    explicit RawSpeedMeter(uint32_t window_ms = kSpeedWindowMs)
        : window_ms_(window_ms == 0 ? 1 : window_ms)
    {
        reset();
    }

    void reset()
    {
        count_ = 0;
        next_ = 0;
        last_speed_ = 0.0;
        for (int index = 0; index < kCapacity; ++index)
        {
            samples_[index].at_ms = 0;
            samples_[index].bytes = 0;
        }
    }

    uint32_t window_ms() const { return window_ms_; }
    double last_speed() const { return last_speed_; }

    // Record `total_bytes` at `now_ms` and return the throughput over the last
    // window (bytes per second). Until a full window of history exists this
    // returns the best available average, so the first second of a download
    // shows real progress instead of a hard zero.
    double observe(uint64_t now_ms, uint64_t total_bytes)
    {
        const uint64_t previous_total =
            count_ > 0 ? samples_[(next_ + kCapacity - 1) % kCapacity].bytes : 0;

        // A counter that went backwards means the job restarted its accounting;
        // start a fresh history rather than reporting a huge negative delta.
        if (count_ > 0 && total_bytes < previous_total)
            reset();

        samples_[next_].at_ms = now_ms;
        samples_[next_].bytes = total_bytes;
        next_ = (next_ + 1) % kCapacity;
        if (count_ < kCapacity)
            ++count_;

        last_speed_ = compute(now_ms, total_bytes);
        return last_speed_;
    }

private:
    struct Sample
    {
        uint64_t at_ms;
        uint64_t bytes;
    };

    // Bytes at `target_ms`, linearly interpolated between the two samples that
    // bracket it. Returns false when there is no sample at or before the target
    // (the window extends before the history we have).
    bool interpolate_bytes(uint64_t target_ms, uint64_t &out) const
    {
        const int newest = (next_ + kCapacity - 1) % kCapacity;
        int older = newest;
        int newer = newest;

        for (int age = 1; age < count_; ++age)
        {
            const int index = (newest - age + kCapacity) % kCapacity;
            if (samples_[index].at_ms <= target_ms)
            {
                older = index;
                break;
            }
            newer = index;
        }

        if (samples_[older].at_ms > target_ms)
            return false;

        if (older == newer || samples_[newer].at_ms <= samples_[older].at_ms)
        {
            out = samples_[older].bytes;
            return true;
        }

        const uint64_t span = samples_[newer].at_ms - samples_[older].at_ms;
        const uint64_t offset = target_ms - samples_[older].at_ms;
        const uint64_t bytes_span =
            samples_[newer].bytes >= samples_[older].bytes
                ? samples_[newer].bytes - samples_[older].bytes
                : 0;

        out = samples_[older].bytes + (bytes_span * offset) / span;
        return true;
    }

    double compute(uint64_t now_ms, uint64_t total_bytes) const
    {
        if (count_ == 0 || window_ms_ == 0)
            return 0.0;

        const uint64_t newest_ms =
            samples_[(next_ + kCapacity - 1) % kCapacity].at_ms;
        if (now_ms < newest_ms)
            return last_speed_;

        // A full window of history: exact bytes across now-1000..now.
        if (newest_ms >= window_ms_)
        {
            uint64_t at_window = 0;
            if (interpolate_bytes(newest_ms - window_ms_, at_window) &&
                total_bytes >= at_window)
            {
                return static_cast<double>(total_bytes - at_window) * 1000.0 /
                       static_cast<double>(window_ms_);
            }
        }

        // Warming up: average over the history we do have, never divide by an
        // artificially tiny span and never report nonsense.
        const int oldest = (next_ + kCapacity - count_) % kCapacity;
        const uint64_t oldest_ms = samples_[oldest].at_ms;
        const uint64_t oldest_bytes = samples_[oldest].bytes;
        if (newest_ms <= oldest_ms || total_bytes < oldest_bytes)
            return 0.0;

        const uint64_t elapsed = newest_ms - oldest_ms;
        if (elapsed == 0)
            return last_speed_;
        return static_cast<double>(total_bytes - oldest_bytes) * 1000.0 /
               static_cast<double>(elapsed);
    }

    uint32_t window_ms_;
    Sample samples_[kCapacity];
    int count_ = 0;
    int next_ = 0;
    double last_speed_ = 0.0;
};

} // namespace oribus

#endif // ORIBUS_SPEED_METER_HPP
