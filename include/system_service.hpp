/* OribusDM - PS4 download manager
 * system_service.hpp - OS lifecycle plumbing (splash screen + event queue).
 *
 * Two console-specific behaviours matter here:
 *   - the system compositor keeps sce_sys/pic1.png on screen until the title
 *     calls sceSystemServiceHideSplashScreen(), so the dashboard is invisible
 *     without it;
 *   - the shell queues lifecycle events (return-to-dashboard, suspend, resume)
 *     that a well behaved title drains with sceSystemServiceReceiveEvent().
 */
#ifndef ORIBUS_SYSTEM_SERVICE_HPP
#define ORIBUS_SYSTEM_SERVICE_HPP

#include <cstdint>

namespace oribus {

// Loads the internal system service module (idempotent, logged) so the calls
// below are safe on a retail console.
bool system_service_ready();

// Dismisses the boot splash. Safe to call more than once; returns the last
// sceSystemServiceHideSplashScreen result (0 on success).
int32_t hide_boot_splash();

// One drained entry from the system service queue. The firmware writes a small
// fixed block; the reserved tail keeps us comfortably over-sized.
struct SystemServiceEvent
{
    int32_t type = 0;
    int32_t reason = 0;
    int32_t reserved[14] = {};
};

// Drains a single queued event. Returns true when the firmware returned one.
bool poll_system_event(SystemServiceEvent &event);

// Lightweight liveness check against the system service (reads the console's
// confirm-button assignment). Returns the value, or a negative error code.
int32_t system_service_ping();

} // namespace oribus

#endif // ORIBUS_SYSTEM_SERVICE_HPP
