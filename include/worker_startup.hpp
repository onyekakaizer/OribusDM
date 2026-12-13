/* OribusDM - PS4 download manager
 * worker_startup.hpp - staggered initial worker connects.
 *
 * Sixteen TLS connections opened in the same millisecond are what produced the
 * 0x804101C9 (SCE_HTTP_ERROR_BUSY / handshake rate-limit) spikes: the console's
 * HTTP stack and the CDN both see a burst. Each primary worker now waits
 * `slot * 35 ms` (0..525 ms for slots 0..15) before its first Range request,
 * which keeps the first second of a download above 20 MB/s instead of paying
 * for a batch of failed handshakes.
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
    static_cast<uint32_t>(kMaxConnections - 1) * kWorkerConnectStaggerMs;   // 525 ms

// Delay before a primary worker's first request. Reserve hedge slots (16..19)
// are demand-driven and start immediately when a probe is requested, so they are
// deliberately not staggered.
inline uint32_t worker_connect_delay_ms(int slot)
{
    if (slot <= 0 || slot >= kMaxConnections)
        return 0;
    return static_cast<uint32_t>(slot) * kWorkerConnectStaggerMs;
}

} // namespace oribus

#endif // ORIBUS_WORKER_STARTUP_HPP
