/* OribusDM - PS4 download manager
 * standby_pool.hpp - pre-warmed standby TLS connections for slow-stream rotation.
 *
 * v1.0.32 keeps EIGHT extra libSceHttp connections already TLS-handshaked and
 * idle next to the 24 active download workers. When the monitor notices that a
 * worker's rolling 750 ms rate fell below 45% of the active cohort median (a CDN
 * edge throttling that one flow), a reserve takes over the stalled chunk
 * immediately through a warm connection instead of paying the 150-400 ms
 * TLS/TCP handshake first. The warm-up uses a HEAD request (never a
 * `Range: bytes=0-0` GET) so a CDN's per-range rate limiter is not tripped
 * before the transfer even starts.
 *
 * This header is the pure bookkeeping: what is warm, for which URL, how old it
 * is, which one to hand out, and when an idle connection has gone stale. The
 * libSceHttp handle creation/deletion lives in http_client.cpp, and the
 * stalled-chunk bisection lives in range_scheduler.hpp, so every rule here can
 * be exercised by the host test suite without a console.
 */
#ifndef ORIBUS_STANDBY_POOL_HPP
#define ORIBUS_STANDBY_POOL_HPP

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "oribus.hpp"

namespace oribus {

// Eight standby sockets: double the four reserve workers, so a rotation burst
// always has a warm socket ready and the endgame tail racers can draw from the
// same pool. v1.0.30 had four; v1.0.32 doubles it for sub-second eviction.
constexpr int kStandbySocketCount = 8;

// An idle keep-alive connection is only usable while the CDN keeps it open.
// 30 s is conservative (most edges close an idle flow after ~60 s); anything
// older is deleted and replaced by a fresh handshake.
constexpr uint32_t kStandbyMaxIdleMs = 30000;

// Give the primaries a head start before the standby handshakes begin: 24
// connects are already staggered over 805 ms and the console's libSceHttp
// rejects handshake bursts with 0x804101C9 (SCE_HTTP_ERROR_BUSY).
constexpr uint32_t kStandbyFirstWarmDelayMs = 250;
constexpr uint32_t kStandbyWarmGapMs = 120;

// A HEAD warm-up is cheap and rate-limiter friendly, but eight TLS handshakes
// still belong in a burst of their own rather than on top of the first ranged
// requests.
constexpr uint32_t kStandbyHeadWarmupMs = 120;

struct StandbySocket
{
    int conn_id = 0;
    std::string url;             // exact request URL the connection was opened for
    uint64_t warmed_at_ms = 0;   // now_ms() when the handshake completed
};

inline bool standby_socket_fresh(const StandbySocket &socket, uint64_t now_ms)
{
    if (socket.conn_id <= 0)
        return false;
    if (now_ms < socket.warmed_at_ms)
        return false;   // clock moved backwards: treat as unusable
    return now_ms - socket.warmed_at_ms <= kStandbyMaxIdleMs;
}

// Bounded LIFO-ish pool of warm connections. Not thread-safe by itself: the
// HTTP client guards it with one mutex. Entries that expire are handed back to
// the caller so libSceHttp handles are always deleted on the owning thread.
class StandbyPool
{
public:
    explicit StandbyPool(size_t capacity = static_cast<size_t>(kStandbySocketCount))
        : capacity_(capacity == 0 ? 1 : capacity)
    {
    }

    size_t capacity() const { return capacity_; }
    size_t size() const { return sockets_.size(); }
    bool empty() const { return sockets_.empty(); }
    bool full() const { return sockets_.size() >= capacity_; }

    void set_capacity(size_t capacity)
    {
        capacity_ = capacity == 0 ? 1 : capacity;
        while (sockets_.size() > capacity_)
            sockets_.pop_back();
    }

    // Bookkeeping only: the caller is responsible for closing live handles
    // (drain() returns them first).
    void clear() { sockets_.clear(); }

    std::vector<int> drain()
    {
        std::vector<int> handles;
        handles.reserve(sockets_.size());
        for (const StandbySocket &socket : sockets_)
        {
            if (socket.conn_id > 0)
                handles.push_back(socket.conn_id);
        }
        sockets_.clear();
        return handles;
    }

    bool add(int conn_id, const std::string &url, uint64_t now_ms)
    {
        if (conn_id <= 0 || url.empty() || full())
            return false;

        StandbySocket socket;
        socket.conn_id = conn_id;
        socket.url = url;
        socket.warmed_at_ms = now_ms;
        sockets_.push_back(std::move(socket));
        return true;
    }

    // Remove every stale entry and return its handle so the caller can delete
    // it. Never returns an entry that is still fresh.
    std::vector<int> expire(uint64_t now_ms)
    {
        std::vector<int> handles;
        std::vector<StandbySocket> kept;
        kept.reserve(sockets_.size());

        for (const StandbySocket &socket : sockets_)
        {
            if (standby_socket_fresh(socket, now_ms))
                kept.push_back(socket);
            else if (socket.conn_id > 0)
                handles.push_back(socket.conn_id);
        }

        sockets_.swap(kept);
        return handles;
    }

    // Pop the freshest connection warmed for exactly `url`. Stale entries are
    // removed and reported through `stale` so the caller can close them.
    int take(const std::string &url, uint64_t now_ms, std::vector<int> *stale = nullptr)
    {
        if (stale != nullptr)
            stale->clear();

        int best = -1;
        uint64_t best_age = 0;

        for (size_t i = 0; i < sockets_.size();)
        {
            StandbySocket &socket = sockets_[i];
            if (!standby_socket_fresh(socket, now_ms))
            {
                if (stale != nullptr && socket.conn_id > 0)
                    stale->push_back(socket.conn_id);
                sockets_.erase(sockets_.begin() + static_cast<long>(i));
                continue;
            }

            if (socket.url == url)
            {
                const uint64_t age = now_ms - socket.warmed_at_ms;
                if (best < 0 || age < best_age)
                {
                    best = static_cast<int>(i);
                    best_age = age;
                }
            }
            ++i;
        }

        if (best < 0)
            return -1;

        const int conn_id = sockets_[static_cast<size_t>(best)].conn_id;
        sockets_.erase(sockets_.begin() + best);
        return conn_id;
    }

    size_t count_for(const std::string &url, uint64_t now_ms) const
    {
        size_t count = 0;
        for (const StandbySocket &socket : sockets_)
        {
            if (socket.url == url && standby_socket_fresh(socket, now_ms))
                ++count;
        }
        return count;
    }

private:
    size_t capacity_;
    std::vector<StandbySocket> sockets_;
};

} // namespace oribus

#endif // ORIBUS_STANDBY_POOL_HPP
