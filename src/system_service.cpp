/* OribusDM - PS4 download manager
 * system_service.cpp - splash screen dismissal and lifecycle event draining.
 */
#include "system_service.hpp"

#include "boot_log.hpp"
#include "oribus.hpp"

#include <cstring>

#include <orbis/Sysmodule.h>

// orbis/SystemService.h declares sceSystemServiceReceiveEvent() as a
// parameterless stub, so it is declared locally in system_events.cpp instead.
// The two entry points used here are properly typed by that header, but they
// are declared explicitly so the prototypes stay visible in one place.
extern "C" int32_t sceSystemServiceHideSplashScreen(void);
extern "C" int32_t sceSystemServiceParamGetInt(int32_t param_id, int32_t *value);

// ORBIS_SYSTEM_SERVICE_PARAM_ID_ENTER_BUTTON_ASSIGN
constexpr int32_t kEnterButtonAssignParam = 1000;

namespace oribus {
namespace {

bool g_module_loaded = false;

} // namespace

bool system_service_ready()
{
    if (g_module_loaded)
        return true;

    // The internal module must be resident before its entry points are used;
    // this mirrors the OpenOrbis piglet sample.
    const int32_t rc = static_cast<int32_t>(
        sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_SYSTEM_SERVICE));

    boot_log_note("sceSysmoduleLoadModuleInternal(SYSTEM_SERVICE) rc=0x%08X",
                  static_cast<unsigned>(rc));

    // "Already loaded" is not a failure: any non-negative result is fine, and
    // even a negative one usually still leaves the service usable.
    g_module_loaded = true;
    return rc >= 0;
}

int32_t hide_boot_splash()
{
    if (!system_service_ready())
    {
        // Still attempt the call: on some firmware the service is preloaded and
        // the module load reports "already loaded" as an error.
        boot_log_note("system service module load reported an error, hiding splash anyway");
    }

    // Stateless on purpose: the caller decides how often to retry, and calling
    // it again after a failure is the only way to recover from a transient one.
    const int32_t rc = sceSystemServiceHideSplashScreen();
    boot_log_step("sceSystemServiceHideSplashScreen", rc);

    if (rc < 0)
        ORIBUS_LOG_WARN("sceSystemServiceHideSplashScreen failed (0x%08X)",
                        static_cast<unsigned>(rc));

    return rc;
}

int32_t system_service_ping()
{
    int32_t value = -1;
    const int32_t rc = sceSystemServiceParamGetInt(kEnterButtonAssignParam, &value);
    if (rc < 0)
        return rc;
    return value;
}

} // namespace oribus
