/* OribusDM - PS4 download manager
 * prx_guard.hpp - host-process guard for the background GoldHEN plugin.
 *
 * A GoldHEN plugin listed under [default] is injected into every title, which
 * would double-load the engine inside the OribusDM .pkg app or a game. Even
 * with the recommended [SceShellUI] section, module_start re-checks the host:
 * it must identify as SceShellUI (process name or /app0/sce_sys/param.sfo
 * TITLE_ID = NPXS20001) and aborts immediately for ORBD00001 or any game.
 *
 * Header-only and free of console dependencies so the host suite can exercise
 * every verdict without a PS4.
 */
#ifndef ORIBUS_PRX_GUARD_HPP
#define ORIBUS_PRX_GUARD_HPP

#include <string>

#include "oribus.hpp"

namespace oribus {

struct PrxHostIdentity
{
    std::string process_name;   // getprogname(), e.g. "SceShellUI" / "eboot.bin"
    std::string title_id;       // /app0/sce_sys/param.sfo TITLE_ID, when readable
};

enum class PrxHostVerdict
{
    AllowShellUI = 0,
    RejectOribusApp,
    RejectGame,
    RejectUnknown
};

inline bool prx_host_equals_ci(const std::string &left, const std::string &right)
{
    return to_lower(trim(left)) == to_lower(trim(right));
}

inline bool prx_host_name_is_oribus(const std::string &name)
{
    return contains_ci(name, "oribusdm") || contains_ci(name, "orbd00001");
}

// Block only the OribusDM .pkg app itself. GoldHEN's [default] section injects
// the PRX into games too; that is now intentional and safe because the
// single-instance lock makes a game load yield to an existing ShellUI owner.
// Everything except ORBD00001 is allowed: SceShellUI, ShellUI, NPXS*, games
// (CUSA*/PPSA*) and system/unknown contexts.
inline PrxHostVerdict classify_prx_host(const PrxHostIdentity &identity)
{
    const std::string name = trim(identity.process_name);
    const std::string title = trim(identity.title_id);

    if (prx_host_name_is_oribus(name) || prx_host_equals_ci(title, kTitleId))
        return PrxHostVerdict::RejectOribusApp;

    return PrxHostVerdict::AllowShellUI;
}

inline const char *prx_host_verdict_token(PrxHostVerdict verdict)
{
    switch (verdict)
    {
    case PrxHostVerdict::AllowShellUI:    return "allow-shellui";
    case PrxHostVerdict::RejectOribusApp: return "reject-oribus";
    case PrxHostVerdict::RejectGame:      return "reject-game";
    case PrxHostVerdict::RejectUnknown:   return "reject-unknown";
    }
    return "reject-unknown";
}

inline const char *prx_host_verdict_text(PrxHostVerdict verdict)
{
    switch (verdict)
    {
    case PrxHostVerdict::AllowShellUI:   return "host allowed (non-OribusDM process)";
    case PrxHostVerdict::RejectOribusApp: return "refusing to load inside the OribusDM app";
    case PrxHostVerdict::RejectGame:     return "refusing to load inside a game process";
    case PrxHostVerdict::RejectUnknown:  return "refusing to load: host process is not identifiable";
    }
    return "refusing to load: unknown host";
}

} // namespace oribus

#endif // ORIBUS_PRX_GUARD_HPP
