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

inline bool prx_host_name_is_shellui(const std::string &name)
{
    return contains_ci(name, "sceshellui") || contains_ci(name, "npxs20001");
}

inline bool prx_host_name_is_oribus(const std::string &name)
{
    return contains_ci(name, "oribusdm") || contains_ci(name, "orbd00001");
}

// Decide whether this process is allowed to run the download engine. The
// OribusDM app and any game win over a mistaken ShellUI-looking name: refusing
// is always safer than starting a second engine in a title process.
inline PrxHostVerdict classify_prx_host(const PrxHostIdentity &identity)
{
    const std::string name = trim(identity.process_name);
    const std::string title = trim(identity.title_id);

    const bool name_shell = prx_host_name_is_shellui(name);
    const bool name_oribus = prx_host_name_is_oribus(name);
    const bool title_oribus = !title.empty() && prx_host_equals_ci(title, kTitleId);
    const bool title_shell = prx_host_equals_ci(title, "NPXS20001");

    if (name_oribus || title_oribus)
        return PrxHostVerdict::RejectOribusApp;

    if (name_shell)
    {
        // Conflicting evidence (e.g. a game named over SceShellUI) is refused.
        if (!title.empty() && !title_shell)
            return PrxHostVerdict::RejectGame;
        return PrxHostVerdict::AllowShellUI;
    }

    if (title_shell)
        return PrxHostVerdict::AllowShellUI;

    if (!title.empty())
        return PrxHostVerdict::RejectGame;

    if (!name.empty())
    {
        // "eboot.bin" alone cannot identify the host; do not guess.
        if (prx_host_equals_ci(name, "eboot.bin"))
            return PrxHostVerdict::RejectUnknown;
        return PrxHostVerdict::RejectGame;
    }

    return PrxHostVerdict::RejectUnknown;
}

inline const char *prx_host_verdict_text(PrxHostVerdict verdict)
{
    switch (verdict)
    {
    case PrxHostVerdict::AllowShellUI:   return "host is SceShellUI";
    case PrxHostVerdict::RejectOribusApp: return "refusing to load inside the OribusDM app";
    case PrxHostVerdict::RejectGame:     return "refusing to load inside a game process";
    case PrxHostVerdict::RejectUnknown:  return "refusing to load: host process is not identifiable";
    }
    return "refusing to load: unknown host";
}

} // namespace oribus

#endif // ORIBUS_PRX_GUARD_HPP
