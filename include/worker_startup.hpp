/* OribusDM - PS4 download manager
 * worker_startup.hpp - staggered connects and per-slot retry jitter.
 *
 * Twenty-four TLS connections opened in the same millisecond are what produced
 * the 0x804101C9 (SCE_HTTP_ERROR_BUSY / handshake rate-limit) spikes: the
 * console's HTTP stack and the CDN both see a burst. Each primary worker waits
 * `slot * 35 ms` (0..805 ms for slots 0..23) before its first Range request,
 * which keeps the first second of a download above 20 MB/s instead of paying
 * for a batch of failed handshakes.
 *
 * The same problem returns mid-transfer when several slots retry after a
 * transient failure: their exponential backoffs expire together and burst the
 * HTTP stack again. A deterministic per-slot offset
 * `(slot * 37) % 150 ms` is added to every retry backoff so two retrying slots
 * never land on the exact same millisecond. The step (37) and modulus (150) are
 * coprime, so slots 0..23 all map to distinct offsets.
 *
 * Header-only and trivial to test.
 */
#ifndef ORIBUS_WORKER_STARTUP_HPP
#define ORIBUS_WORKER_STARTUP_HPP

#include <cstdint>

#include "oribus.hpp"

namespace oribus {

constexpr uint32_t kWorkerConnectStaggerMs = 35;
constexpr uint32_t kWorkerConnectStaggerMaxMs =
    static_cast<uint32_t>(kMaxConnections - 1) * kWorkerConnectStaggerMs;   // 805 ms

// Delay before a primary worker's first request. Reserve hedge slots (24..27)
// are demand-driven and start immediately when a probe is requested, so they are
// deliberately not staggered.
inline uint32_t worker_connect_delay_ms(int slot)
{
    if (slot <= 0 || slot >= kMaxConnections)
        return 0;
    return static_cast<uint32_t>(slot) * kWorkerConnectStaggerMs;
}

// Retry backoff jitter: (slot * 37) % 150 ms. Slots 0..23 map to distinct
// offsets in [0, 150), so a retry storm is spread over 150 ms instead of one
// millisecond.
constexpr uint32_t kWorkerRetryJitterStepMs = 37;
constexpr uint32_t kWorkerRetryJitterModuloMs = 150;

inline uint32_t worker_retry_jitter_ms(int slot)
{
    if (slot < 0)
        return 0;
    return (static_cast<uint32_t>(slot) * kWorkerRetryJitterStepMs) %
           kWorkerRetryJitterModuloMs;
}

} // namespace oribus

#endif // ORIBUS_WORKER_STARTUP_HPP
