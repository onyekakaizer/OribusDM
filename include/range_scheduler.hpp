/* OribusDM - PS4 download manager
 * range_scheduler.hpp - dynamic range claims, work stealing and hedged reserves.
 *
 * The engine starts with kMaxConnections claims tiling the file. Each claim is
 * owned by one worker slot (0..23 primary, 24..27 reserve hedge). When a worker
 * finishes its claim it may bisect the largest remaining claim (>= 512 KiB) and
 * take the upper half; the victim keeps its socket and simply stops at the new
 * boundary.
 *
 * A reserve hedge opens a fresh request at a slow worker's current offset while
 * the slow socket keeps running. The claim is only committed (victim clamped,
 * reserve promoted) after the probe has delivered its first chunk; a failed
 * probe leaves the victim untouched.
 *
 * In the final < 16 MiB, when no idle worker can bisect anything, the same
 * probing mechanism is reused by any idle slot: up to four sockets (the victim
 * plus three racers) race the largest remaining range, and commit_hedge() lets
 * exactly one of them take over. Every duplicate observes the moved boundary
 * and aborts without counting its bytes twice.
 *
 * All mutating operations are meant to be called under the engine's
 * range_mutex. The type itself is plain data so the arithmetic can be unit
 * tested without threads.
 *
 * Progress is a set of completed byte intervals, which is what makes splits and
 * hedges survive pause/resume: every byte is either in a completed interval or
 * in exactly one claim.
 */
#ifndef ORIBUS_RANGE_SCHEDULER_HPP
#define ORIBUS_RANGE_SCHEDULER_HPP

#include <algorithm>
#include <cstdint>
#include <utility>
#include <vector>

#include "oribus.hpp"

namespace oribus {

// A worker only steals a meaningful tail; below this it is not worth the
// request setup. 512 KiB is exactly one full lock-free write-coalescer flush,
// so finished workers keep bisecting almost to the last byte.
constexpr uint64_t kStealMinBytes = 512ULL * 1024;

// v1.0.32: a stalled chunk is bisected down to 512 KiB (was 4 MiB). A fast
// worker can therefore split any remaining slice all the way into the final
// megabyte instead of leaving a slow tail stream to finish it alone.
constexpr uint64_t kSlowStreamMinBytes = 512ULL * 1024;

// A reserve that cannot bisect (the chunk is smaller than one flush) falls back
// to the probing hand-over path.
constexpr uint64_t kHedgeMinBytes = 512ULL * 1024;

// Endgame speculation: once the whole job has <= 32 MiB left and no idle worker
// can bisect anything, up to kEndgameMaxRacers duplicate workers race the
// remaining tail ranges through pre-warmed standby sockets; only the first one
// to deliver commits and every duplicate is cancelled by the moved boundary.
constexpr uint64_t kTailRaceRemainingBytes = 32ULL * 1024 * 1024;
constexpr int kEndgameMaxRacers = 3;
constexpr int kTailRaceMaxRacers = kEndgameMaxRacers + 1;   // victim + 3 racers

// Reserve hedge pool: the last kReserveSlots slots never tile the file on a
// fresh plan; they exist to race a slow primary's socket. Four reserves let
// several throttled CDN streams be replaced at the same time.
constexpr int kFirstReserveSlot = kMaxConnections;
constexpr int kLastReserveSlot  = kMaxWorkers - 1;
static_assert(kFirstReserveSlot == 24 && kLastReserveSlot == 27,
              "slots 0..23 are primaries, 24..27 are hedged reserves");

//----------------------------------------------------------------------------
// Straggler / slow-stream policy
//----------------------------------------------------------------------------
// v1.0.32: judge each worker over the last 750 ms and evict below 45% of the
// active cohort MEDIAN. The shorter window notices a throttled edge in under a
// second (the old 2 s window let a 3-4 s valley through), and the 45% floor
// replaces flows that are clearly degraded instead of waiting for a collapse.
//
// Evictions are staggered: at most kEvictionMaxPerTick (2) per 250 ms monitor
// tick, so a CDN burst limiter never sees four standby swaps at once.
//
// A reserve that cannot bisect falls back to the probing hand-over path and, if
// that probe fails, the pool is parked for 2 seconds; three consecutive
// 401/403/410 (or HTML) responses latch job.link_expired (see
// kLinkExpiryStrikes in idm_engine.cpp).
constexpr uint32_t kHedgeWarmupMs    = 2000;
constexpr uint32_t kWorkerSpeedWindowMs = 750;
constexpr double   kStragglerRatio   = 0.45;
constexpr uint32_t kHedgeCooldownMs  = 2000;

// Staggered eviction budget (one monitor tick is 250 ms).
constexpr uint32_t kMonitorTickMs    = 250;
constexpr int      kEvictionMaxPerTick = 2;

inline bool hedge_slot_is_reserve(int slot)
{
    return slot >= kFirstReserveSlot && slot <= kLastReserveSlot;
}

inline bool hedge_warmup_elapsed(uint64_t now, uint64_t started_at)
{
    return now >= started_at && now - started_at >= kHedgeWarmupMs;
}

// Median of `count` samples. The caller passes only live, window-ready worker
// samples, so a cohort of one returns that sample. Unsorted input is copied and
// sorted: the monitor runs this once per tick, never on the packet path.
inline double cohort_median(const double *values, int count)
{
    if (values == nullptr || count <= 0)
        return 0.0;

    std::vector<double> sorted(values, values + count);
    std::sort(sorted.begin(), sorted.end());

    const int middle = count / 2;
    if (count % 2 == 1)
        return sorted[static_cast<size_t>(middle)];
    return (sorted[static_cast<size_t>(middle - 1)] + sorted[static_cast<size_t>(middle)]) / 2.0;
}

// "Slower than 45% of the active cohort median": a worker at exactly the
// threshold is kept, so only genuinely throttled streams are rotated.
inline bool hedge_is_straggler(double worker_bps, double pool_reference_bps)
{
    return worker_bps < pool_reference_bps * kStragglerRatio;
}

inline bool hedge_is_candidate(bool window_ready, uint64_t remaining, double worker_bps,
                               double pool_reference_bps)
{
    return window_ready && remaining >= kHedgeMinBytes &&
           hedge_is_straggler(worker_bps, pool_reference_bps);
}

// v1.0.32 warm-standby rotation: a live stream below 45% of the cohort median
// with at least 512 KiB still to read is replaced immediately by a pre-warmed
// standby socket and its stalled chunk is bisected so no transfer slot idles.
inline bool standby_rotation_candidate(bool window_ready, uint64_t remaining,
                                       double worker_bps, double cohort_median_bps)
{
    return window_ready && remaining >= kSlowStreamMinBytes &&
           cohort_median_bps > 1.0 &&
           hedge_is_straggler(worker_bps, cohort_median_bps);
}

// An idle worker may only join the tail race while the whole job is <= 32 MiB
// and the link has not been latched. The engine checks this before calling
// tail_race_victim()/launch_racer(). Exactly 32 MiB still qualifies, so a large
// .pkg enters endgame speculation as soon as the last 32 MiB is all that is
// left instead of alternating 0 B/s and 4-5 MB/s in the final percent.
inline bool tail_race_window(bool link_expired, uint64_t total_remaining)
{
    return !link_expired && total_remaining > 0 &&
           total_remaining <= kTailRaceRemainingBytes;
}

inline uint64_t hedge_cooldown_deadline(uint64_t now)
{
    return now + kHedgeCooldownMs;
}

// What a failed hedge probe means for the whole job. A 401/403/410 (or a 200
// HTML/short body where the file should be) is the single-strike link-expired
// latch and takes precedence over the cooldown immediately. Everything else
// only parks the hedge pool for kHedgeCooldownMs and leaves the live socket
// untouched.
enum class HedgeProbeOutcome
{
    LatchLinkExpired,
    Cooldown,
};

inline HedgeProbeOutcome hedge_probe_outcome(int status, bool payload_invalid)
{
    const bool expired = status == 401 || status == 403 || status == 410;
    return (expired || payload_invalid) ? HedgeProbeOutcome::LatchLinkExpired
                                        : HedgeProbeOutcome::Cooldown;
}

struct RangeClaim
{
    uint64_t begin = 0;      // inclusive; immutable while owned
    uint64_t end = 0;        // exclusive; may shrink when stolen / hedged
    uint64_t done = 0;       // committed bytes from begin (never > end - begin)
    int owner = -1;          // worker slot, or -1 when unowned
    bool probing = false;    // hedge reserve that has not proven itself yet
    int hedge_victim = -1;   // victim slot while probing
    uint64_t hedge_victim_begin = 0;  // victim claim identity at launch
    uint64_t hedge_victim_end = 0;
    bool hedged = false;     // this claim was replaced by a reserve: exit, don't re-steal

    // Set on a stolen claim so an expired link can hand the span back to the
    // victim instead of leaving a hole behind.
    int stolen_from = -1;
    uint64_t stolen_old_end = 0;
};

class RangeScheduler
{
public:
    void clear()
    {
        total_ = 0;
        completed_.clear();
        for (int i = 0; i < kMaxWorkers; ++i)
            claims_[i] = RangeClaim{};
    }

    uint64_t total() const { return total_; }

    bool empty(int slot) const
    {
        if (slot < 0 || slot >= kMaxWorkers)
            return true;
        return remaining(slot) == 0 && claims_[slot].done == 0;
    }

    const RangeClaim &claim(int slot) const { return claims_[slot]; }

    uint64_t position(int slot) const
    {
        const RangeClaim &c = claims_[slot];
        const uint64_t end = c.end > c.begin ? c.end : c.begin;
        const uint64_t pos = c.begin + c.done;
        return pos < end ? pos : end;
    }

    uint64_t remaining(int slot) const
    {
        const RangeClaim &c = claims_[slot];
        if (c.end <= c.begin)
            return 0;
        const uint64_t span = c.end - c.begin;
        return c.done >= span ? 0 : span - c.done;
    }

    int count() const
    {
        int n = 0;
        for (int i = 0; i < kMaxWorkers; ++i)
            if (remaining(i) > 0)
                ++n;
        return n;
    }

    int active_count() const
    {
        int n = 0;
        for (int i = 0; i < kMaxWorkers; ++i)
            if (claims_[i].owner >= 0 && !claims_[i].probing && remaining(i) > 0)
                ++n;
        return n;
    }

    // Live unread bytes. Probing racers overlap a victim, so they are excluded
    // to avoid double-counting the same byte range.
    uint64_t total_remaining() const
    {
        uint64_t total = 0;
        for (int i = 0; i < kMaxWorkers; ++i)
        {
            if (!claims_[i].probing)
                total += remaining(i);
        }
        return total;
    }

    // Speculative racers currently probing `victim` (the victim's own socket is
    // not included).
    int racers_on(int victim) const
    {
        int count = 0;
        for (int i = 0; i < kMaxWorkers; ++i)
            if (claims_[i].probing && claims_[i].hedge_victim == victim)
                ++count;
        return count;
    }

    // The largest active range that can still take another racer while the job
    // is below the tail threshold. Returns -1 when nothing is eligible.
    int tail_race_victim() const
    {
        int best = -1;
        uint64_t best_remaining = 0;

        for (int i = 0; i < kMaxWorkers; ++i)
        {
            if (claims_[i].owner < 0 || claims_[i].probing)
                continue;
            const uint64_t left = remaining(i);
            if (left == 0)
                continue;
            if (racers_on(i) >= kTailRaceMaxRacers - 1)
                continue;
            if (left > best_remaining)
            {
                best_remaining = left;
                best = i;
            }
        }

        return best;
    }

    // Fresh plan: `connections` claims tiling [0, total). total == 0 means an
    // unknown length and yields one open-ended claim.
    void reset(uint64_t total, int connections)
    {
        clear();
        total_ = total;

        if (connections < 1)
            connections = 1;
        if (connections > kMaxConnections)
            connections = kMaxConnections;

        if (total == 0)
        {
            claims_[0] = RangeClaim{0, UINT64_MAX, 0, 0, false, -1};
            return;
        }

        const uint64_t base = total / static_cast<uint64_t>(connections);
        uint64_t offset = 0;
        for (int i = 0; i < connections; ++i)
        {
            const bool last = (i == connections - 1);
            const uint64_t size = last ? (total - offset) : base;
            claims_[i] = RangeClaim{offset, offset + size, 0, i, false, -1};
            offset += size;
        }
    }

    // Restore from completed intervals: gaps become claims, split across up to
    // `connections` slots so a resumed download still runs in parallel.
    // Returns false when the intervals are not usable.
    bool restore(uint64_t total, const std::vector<std::pair<uint64_t, uint64_t>> &completed,
                 int connections)
    {
        clear();
        total_ = total;

        std::vector<std::pair<uint64_t, uint64_t>> merged;
        for (const auto &range : completed)
        {
            if (range.second <= range.first)
                continue;
            if (total > 0 && range.second > total)
                return false;
            merged.push_back(range);
        }
        std::sort(merged.begin(), merged.end());

        std::vector<std::pair<uint64_t, uint64_t>> normalized;
        for (const auto &range : merged)
        {
            if (!normalized.empty() && range.first <= normalized.back().second)
            {
                normalized.back().second = std::max(normalized.back().second, range.second);
            }
            else
            {
                normalized.push_back(range);
            }
        }
        completed_ = normalized;

        if (total == 0)
        {
            // Unknown length: only a single prefix can have been completed.
            if (completed_.size() > 1)
                return false;
            if (!completed_.empty() && completed_[0].first != 0)
                return false;

            const uint64_t start = completed_.empty() ? 0 : completed_[0].second;
            claims_[0] = RangeClaim{start, UINT64_MAX, 0, 0, false, -1};
            return true;
        }

        // Complement of the completed intervals.
        std::vector<std::pair<uint64_t, uint64_t>> gaps;
        uint64_t cursor = 0;
        for (const auto &range : completed_)
        {
            if (range.first > cursor)
                gaps.push_back({cursor, range.first});
            cursor = std::max(cursor, range.second);
        }
        if (cursor < total)
            gaps.push_back({cursor, total});

        if (connections < 1)
            connections = 1;
        if (connections > kMaxConnections)
            connections = kMaxConnections;

        // Split the largest gaps until every connection has work.
        while (static_cast<int>(gaps.size()) < connections)
        {
            size_t best = 0;
            uint64_t best_span = 0;
            for (size_t i = 0; i < gaps.size(); ++i)
            {
                const uint64_t span = gaps[i].second - gaps[i].first;
                if (span > best_span)
                {
                    best_span = span;
                    best = i;
                }
            }
            if (best_span < 2)
                break;

            const uint64_t mid = gaps[best].first + best_span / 2;
            const std::pair<uint64_t, uint64_t> upper{mid, gaps[best].second};
            gaps[best].second = mid;
            gaps.insert(gaps.begin() + static_cast<long>(best) + 1, upper);
        }

        // Up to kMaxWorkers claims: slots 24..27 are reserves that process a
        // pre-assigned claim before they go idle.
        for (size_t i = 0; i < gaps.size() && i < static_cast<size_t>(kMaxWorkers); ++i)
            claims_[i] = RangeClaim{gaps[i].first, gaps[i].second, 0, static_cast<int>(i), false, -1};

        return true;
    }

    // Move the largest unowned claim into `slot`. Returns false when there is
    // nothing to pick up.
    bool acquire(int slot)
    {
        if (slot < 0 || slot >= kMaxWorkers || remaining(slot) > 0)
            return false;

        int best = -1;
        uint64_t best_remaining = 0;
        for (int i = 0; i < kMaxWorkers; ++i)
        {
            if (i == slot)
                continue;
            if (claims_[i].owner >= 0 || claims_[i].probing)
                continue;
            const uint64_t left = remaining(i);
            if (left > best_remaining)
            {
                best_remaining = left;
                best = i;
            }
        }

        if (best < 0 || best_remaining == 0)
            return false;

        claims_[slot] = claims_[best];
        claims_[slot].owner = slot;
        claims_[slot].probing = false;
        claims_[slot].hedge_victim = -1;
        claims_[slot].stolen_from = -1;
        claims_[slot].stolen_old_end = 0;
        claims_[best] = RangeClaim{};
        return true;
    }

    // Bisect the active claim with the largest remaining span. The victim keeps
    // its socket; only its `end` moves, so its next write is capped.
    bool steal(int slot)
    {
        if (total_ == 0 || slot < 0 || slot >= kMaxWorkers || remaining(slot) > 0)
            return false;

        int victim = -1;
        uint64_t best_remaining = 0;
        for (int i = 0; i < kMaxWorkers; ++i)
        {
            if (i == slot || claims_[i].owner < 0 || claims_[i].probing)
                continue;
            const uint64_t left = remaining(i);
            if (left > best_remaining)
            {
                best_remaining = left;
                victim = i;
            }
        }

        if (victim < 0)
            return false;

        return steal_from(victim, slot, kStealMinBytes);
    }

    // v1.0.30 warm-standby bisection: split the stalled worker's remaining span
    // at its midpoint. The victim keeps streaming the lower half and the
    // pre-warmed standby takes the upper half, so both transfer slots stay busy
    // instead of one slow connection being clamped and parked. Returns false
    // when the span is too small to be worth splitting.
    bool steal_from(int victim, int slot, uint64_t min_bytes = kSlowStreamMinBytes)
    {
        if (total_ == 0 || victim < 0 || victim >= kMaxWorkers || slot < 0 ||
            slot >= kMaxWorkers || victim == slot)
            return false;
        if (remaining(slot) > 0 || claims_[slot].probing)
            return false;
        if (claims_[victim].owner != victim || claims_[victim].probing)
            return false;

        // A probing hedge/racer on the victim is allowed: moving the victim's
        // end invalidates its commit identity, so commit_hedge() refuses it and
        // the probe aborts without touching the bisected claims.
        const uint64_t left = remaining(victim);
        if (left < min_bytes)
            return false;

        const uint64_t old_end = claims_[victim].end;
        const uint64_t mid = position(victim) + left / 2;
        if (mid <= claims_[victim].begin || mid >= old_end)
            return false;

        claims_[victim].end = mid;
        if (claims_[victim].done > mid - claims_[victim].begin)
            claims_[victim].done = mid - claims_[victim].begin;

        claims_[slot] = RangeClaim{mid, old_end, 0, slot, false, -1};
        claims_[slot].stolen_from = victim;
        claims_[slot].stolen_old_end = old_end;
        return true;
    }

    // Create a probing hedge at the victim's current offset. The victim keeps
    // running; the claim overlaps it until commit_hedge().
    bool launch_hedge(int victim, int reserve)
    {
        if (total_ == 0 || victim < 0 || victim >= kMaxWorkers ||
            !hedge_slot_is_reserve(reserve))
            return false;
        if (remaining(reserve) > 0 || claims_[victim].owner < 0 ||
            claims_[victim].probing || remaining(victim) < kHedgeMinBytes)
            return false;

        const uint64_t pos = position(victim);
        claims_[reserve] = RangeClaim{pos, claims_[victim].end, 0, reserve, true, victim};
        claims_[reserve].hedge_victim_begin = claims_[victim].begin;
        claims_[reserve].hedge_victim_end = claims_[victim].end;
        return true;
    }

    // Speculative tail racer: any idle slot (primary or reserve) may duplicate
    // the victim's current position. Up to kTailRaceMaxRacers sockets race the
    // range (the victim plus this many probes); commit_hedge() still decides the
    // single winner and aborts every duplicate.
    bool launch_racer(int victim, int slot)
    {
        if (total_ == 0 || victim < 0 || slot < 0 || victim >= kMaxWorkers ||
            slot >= kMaxWorkers || victim == slot)
            return false;
        if (total_remaining() >= kTailRaceRemainingBytes)
            return false;
        if (remaining(slot) > 0 || claims_[slot].probing)
            return false;   // the racer slot must be idle
        if (claims_[victim].owner < 0 || claims_[victim].probing ||
            remaining(victim) == 0)
            return false;
        if (racers_on(victim) >= kTailRaceMaxRacers - 1)
            return false;

        const uint64_t pos = position(victim);
        claims_[slot] = RangeClaim{pos, claims_[victim].end, 0, slot, true, victim};
        claims_[slot].hedge_victim_begin = claims_[victim].begin;
        claims_[slot].hedge_victim_end = claims_[victim].end;
        return true;
    }

    // Promote the reserve: the victim stops at the hedge's start and its done
    // is capped so the two claims cannot double count.
    bool commit_hedge(int reserve)
    {
        if (reserve < 0 || reserve >= kMaxWorkers || !claims_[reserve].probing)
            return false;

        const int victim = claims_[reserve].hedge_victim;
        if (victim < 0 || victim >= kMaxWorkers)
            return false;

        // The victim may have finished its claim and moved on (or been stolen
        // from) while the probe was connecting. In that case the hedge no
        // longer owns a coherent span: abandon it and leave everything alone.
        if (claims_[victim].owner != victim ||
            claims_[victim].begin != claims_[reserve].hedge_victim_begin ||
            claims_[victim].end != claims_[reserve].hedge_victim_end)
            return false;

        {
            const uint64_t new_end = claims_[reserve].begin;
            if (new_end >= claims_[victim].begin && new_end < claims_[victim].end)
                claims_[victim].end = new_end;
            const uint64_t span = claims_[victim].end > claims_[victim].begin
                                      ? claims_[victim].end - claims_[victim].begin
                                      : 0;
            if (claims_[victim].done > span)
                claims_[victim].done = span;
            claims_[victim].hedged = true;
        }

        claims_[reserve].probing = false;
        claims_[reserve].hedge_victim = -1;
        return true;
    }

    void abort_hedge(int reserve)
    {
        // Any slot may host a probe now (tail racers can be primary slots), but
        // never clear a live (non-probing) claim.
        if (reserve < 0 || reserve >= kMaxWorkers || !claims_[reserve].probing)
            return;
        claims_[reserve] = RangeClaim{};
    }

    // Mark a claim finished and fold it into the completed set.
    void complete(int slot)
    {
        if (slot < 0 || slot >= kMaxWorkers)
            return;

        RangeClaim &c = claims_[slot];
        if (c.end > c.begin)
            add_completed(c.begin, c.begin + std::min(c.done, c.end - c.begin));
        c = RangeClaim{};
    }

    // Keep the remaining span but release ownership (expired link / failure),
    // so another worker or the next resume can pick it up.
    void return_claim(int slot)
    {
        if (slot < 0 || slot >= kMaxWorkers)
            return;
        claims_[slot].owner = -1;
        claims_[slot].probing = false;
        claims_[slot].hedge_victim = -1;
        if (remaining(slot) == 0)
            complete(slot);
    }

    // Expired link on a stolen span: give [mid, old_end) back to the victim by
    // extending its end, but only if it still owns the exact claim that was
    // bisected. Otherwise leave the span unowned so .state keeps it.
    bool return_stolen_span(int slot)
    {
        if (slot < 0 || slot >= kMaxWorkers)
            return false;

        RangeClaim &thief = claims_[slot];
        const int victim = thief.stolen_from;
        const uint64_t mid = thief.begin;
        const uint64_t old_end = thief.stolen_old_end;

        // Only restore when the thief still owns the full [mid, old_end) span:
        // if it was bisected again, extending the original victim would overlap
        // the newer claim.
        if (victim >= 0 && victim < kMaxWorkers && victim != slot && old_end > mid &&
            thief.end == old_end &&
            claims_[victim].owner == victim && !claims_[victim].probing &&
            !claims_[victim].hedged && claims_[victim].end == mid)
        {
            claims_[victim].end = old_end;
            claims_[slot] = RangeClaim{};
            return true;
        }

        return_claim(slot);
        return false;
    }

    void set_done(int slot, uint64_t done)
    {
        if (slot < 0 || slot >= kMaxWorkers)
            return;
        const uint64_t span = claims_[slot].end > claims_[slot].begin
                                  ? claims_[slot].end - claims_[slot].begin
                                  : 0;
        claims_[slot].done = std::min(done, span);
    }

    uint64_t total_done() const
    {
        uint64_t done = 0;
        for (const auto &range : completed_)
            done += range.second - range.first;

        for (int i = 0; i < kMaxWorkers; ++i)
        {
            const RangeClaim &c = claims_[i];
            if (c.probing)
                continue;
            const uint64_t span = c.end > c.begin ? c.end - c.begin : 0;
            done += std::min(c.done, span);
        }

        return done;
    }

    // Completed intervals, merged, for the .state sidecar.
    std::vector<std::pair<uint64_t, uint64_t>> done_intervals() const
    {
        std::vector<std::pair<uint64_t, uint64_t>> ranges = completed_;
        for (int i = 0; i < kMaxWorkers; ++i)
        {
            const RangeClaim &c = claims_[i];
            if (c.probing || c.done == 0)
                continue;
            const uint64_t span = c.end > c.begin ? c.end - c.begin : 0;
            const uint64_t used = std::min(c.done, span);
            if (used > 0)
                ranges.push_back({c.begin, c.begin + used});
        }
        return merge_ranges(ranges);
    }

    static std::vector<std::pair<uint64_t, uint64_t>>
    merge_ranges(std::vector<std::pair<uint64_t, uint64_t>> ranges)
    {
        std::sort(ranges.begin(), ranges.end());
        std::vector<std::pair<uint64_t, uint64_t>> out;
        for (const auto &range : ranges)
        {
            if (range.second <= range.first)
                continue;
            if (!out.empty() && range.first <= out.back().second)
                out.back().second = std::max(out.back().second, range.second);
            else
                out.push_back(range);
        }
        return out;
    }

private:
    void add_completed(uint64_t start, uint64_t end)
    {
        if (end <= start)
            return;
        std::vector<std::pair<uint64_t, uint64_t>> ranges = completed_;
        ranges.push_back({start, end});
        completed_ = merge_ranges(std::move(ranges));
    }

    uint64_t total_ = 0;
    std::vector<std::pair<uint64_t, uint64_t>> completed_;
    RangeClaim claims_[kMaxWorkers];
};

} // namespace oribus

#endif // ORIBUS_RANGE_SCHEDULER_HPP
