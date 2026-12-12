/* OribusDM - PS4 download manager
 * system_events.cpp - drains the shell lifecycle event queue.
 *
 * This translation unit deliberately does not include <orbis/SystemService.h>:
 * OpenOrbis declares sceSystemServiceReceiveEvent() there as a parameterless
 * stub, which cannot be called with an event block. The firmware ABI is
 * "int sceSystemServiceReceiveEvent(event_block *)", so the real prototype is
 * declared here and resolved from libSceSystemService at link time.
 */
#include "system_service.hpp"

#include <cstring>

extern "C" int32_t sceSystemServiceReceiveEvent(void *event_block);

namespace oribus {

bool poll_system_event(SystemServiceEvent &event)
{
    // Never touch the entry point before libSceSystemService is resident: the
    // poll runs from frame 1, the module load happens during initialise().
    if (!system_service_ready())
        return false;

    memset(&event, 0, sizeof(event));

    // Logging is left to the caller, which rate-limits it: an event storm must
    // never turn into a storm of flash writes on the boot trace.
    return sceSystemServiceReceiveEvent(&event) >= 0 && (event.type != 0 || event.reason != 0);
}

} // namespace oribus
