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
    // Different GoldHEN builds/processes report "SceShellUI", "ShellUI", or the
    // ShellUI app title NPXS20001. All three are the system UI process.
    return contains_ci(name, "sceshellui") || contains_ci(name, "shellui") ||
           contains_ci(name, "npxs");
}

inline bool prx_host_name_is_oribus(const std::string &name)
{
    return contains_ci(name, "oribusdm") || contains_ci(name, "orbd00001");
}

inline bool prx_host_title_is_game(const std::string &title)
{
    // PS4 game/application title IDs. ShellUI itself is NPXS20001; the OribusDM
    // app is ORBD00001 and is handled separately.
    return starts_with_ci(title, "CUSA") || starts_with_ci(title, "PPSA");
}

inline bool prx_host_name_is_game(const std::string &name)
{
    return contains_ci(name, "CUSA") || contains_ci(name, "PPSA");
}

// Decide whether this process may run the download engine.
//
// GoldHEN's plugin sections are not perfectly uniform across releases, and
// /app0/sce_sys/param.sfo is not always readable inside SceShellUI. The guard
// therefore blocks only what is unambiguously wrong:
//   * ORBD00001 / OribusDM          -> the .pkg app itself
//   * CUSA* / PPSA*                 -> retail game/application processes
// Everything that identifies as ShellUI (SceShellUI, ShellUI, NPXS*) is
// allowed, and an absent or unidentifiable system context is allowed as
// well so a legitimate ShellUI load is never rejected by a missing SFO.
// (A stale [default] injection is already prevented by plugins.ini.)
inline PrxHostVerdict classify_prx_host(const PrxHostIdentity &identity)
{
    const std::string name = trim(identity.process_name);
    const std::string title = trim(identity.title_id);

    if (prx_host_name_is_oribus(name) || prx_host_equals_ci(title, kTitleId))
        return PrxHostVerdict::RejectOribusApp;

    if (prx_host_name_is_game(name) || prx_host_title_is_game(title))
        return PrxHostVerdict::RejectGame;

    if (prx_host_name_is_shellui(name) || starts_with_ci(title, "NPXS"))
        return PrxHostVerdict::AllowShellUI;

    // No readable title (or a generic eboot.bin/unknown name) is a system UI
    // context, not something we can classify as a game. Allow it; the ini
    // section already limits where GoldHEN injects this PRX.
    if (title.empty())
        return PrxHostVerdict::AllowShellUI;

    // A non-empty title that is neither NPXS nor a blocked game: refuse.
    return PrxHostVerdict::RejectGame;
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
    case PrxHostVerdict::AllowShellUI:   return "host is SceShellUI";
    case PrxHostVerdict::RejectOribusApp: return "refusing to load inside the OribusDM app";
    case PrxHostVerdict::RejectGame:     return "refusing to load inside a game process";
    case PrxHostVerdict::RejectUnknown:  return "refusing to load: host process is not identifiable";
    }
    return "refusing to load: unknown host";
}

} // namespace oribus

#endif // ORIBUS_PRX_GUARD_HPP
