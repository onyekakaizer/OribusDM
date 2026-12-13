/* OribusDM - PS4 download manager
 * prx_guard.hpp - host-process guard for the background GoldHEN plugin.
 *
 * v1.0.30 registers the plugin under [NPXS20001], [SceShellUI], [ShellUI],
 * [global] and [default], so GoldHEN may inject it into SceShellUI (the home
 * screen), into a running game, and into the OribusDM .pkg app itself. The
 * guard decides before any engine state exists: SceShellUI, ShellUI, NPXS*,
 * CUSA/PPSA games and system contexts are allowed; only ORBD00001 (the
 * OribusDM .pkg app) is refused, so reopening the app never creates a second
 * engine on :8080.
 *
 * The state type below is deliberately POD. prx_main.cpp keeps one instance in
 * .bss and evaluates it from a priority-101 constructor *and* from the top of
 * module_start before .init_array runs, so the ORBD00001 check never depends on
 * a dynamic C++ constructor, a heap allocation or a libc++ global.
 *
 * Header-only and free of console dependencies so the host suite can exercise
 * every verdict and every early-guard transition without a PS4.
 */
#ifndef ORIBUS_PRX_GUARD_HPP
#define ORIBUS_PRX_GUARD_HPP

#include <cstddef>
#include <cstring>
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

// Early-guard lifecycle. NotEvaluated is the .bss default, so a PRX that was
// never given a chance to run the check can never be mistaken for an approval.
enum class PrxGuardPhase
{
    NotEvaluated = 0,
    Allowed = 1,
    Rejected = 2,
};

// Fixed-size POD mirror of PrxHostIdentity. No constructors, no std::string, no
// destructor: a file-scope instance is constant-initialised in .bss.
struct PrxEarlyGuardState
{
    int phase;                  // PrxGuardPhase
    char process_name[64];
    char title_id[16];          // TITLE_ID is at most 9 chars + NUL
};

constexpr size_t kPrxGuardProcessNameMax = sizeof(PrxEarlyGuardState::process_name);
constexpr size_t kPrxGuardTitleIdMax = sizeof(PrxEarlyGuardState::title_id);

inline bool prx_host_equals_ci(const std::string &left, const std::string &right)
{
    return to_lower(trim(left)) == to_lower(trim(right));
}

inline bool prx_host_name_is_oribus(const std::string &name)
{
    return contains_ci(name, "oribusdm") || contains_ci(name, "orbd00001");
}

// Block only the OribusDM .pkg app itself. GoldHEN's [global]/[default]
// sections inject the PRX into games too; that is intentional and safe because
// the single-instance lock makes a game load yield to an existing ShellUI
// owner. Everything except ORBD00001 is allowed: SceShellUI, ShellUI, NPXS*,
// games (CUSA*/PPSA*) and system/unknown contexts.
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

// ---------------------------------------------------------------------------
// Early (pre-constructor) guard state
// ---------------------------------------------------------------------------

// Constant-initialise a file-scope state to "not evaluated". Safe to call before
// .init_array has run because it only stores to plain ints/chars.
inline void prx_guard_state_reset(PrxEarlyGuardState &state)
{
    state.phase = static_cast<int>(PrxGuardPhase::NotEvaluated);
    for (size_t i = 0; i < kPrxGuardProcessNameMax; ++i)
        state.process_name[i] = '\0';
    for (size_t i = 0; i < kPrxGuardTitleIdMax; ++i)
        state.title_id[i] = '\0';
}

// Copy a std::string into a fixed buffer with explicit truncation. strncpy is
// avoided because a truncated TITLE_ID would lose its terminator.
inline void prx_guard_copy_text(char *destination, size_t capacity,
                                const std::string &value)
{
    if (destination == nullptr || capacity == 0)
        return;

    const size_t length = value.size() < capacity - 1 ? value.size() : capacity - 1;
    for (size_t i = 0; i < length; ++i)
        destination[i] = value[i];
    destination[length] = '\0';
}

// Record the verdict (and the identity evidence) so module_start can act on it
// without allocating, locking or re-reading param.sfo.
inline void prx_guard_state_record(PrxEarlyGuardState &state,
                                   const PrxHostIdentity &identity,
                                   PrxHostVerdict verdict)
{
    prx_guard_copy_text(state.process_name, kPrxGuardProcessNameMax, identity.process_name);
    prx_guard_copy_text(state.title_id, kPrxGuardTitleIdMax, identity.title_id);
    state.phase = static_cast<int>(verdict == PrxHostVerdict::AllowShellUI
                                       ? PrxGuardPhase::Allowed
                                       : PrxGuardPhase::Rejected);
}

inline bool prx_guard_state_evaluated(const PrxEarlyGuardState &state)
{
    return state.phase != static_cast<int>(PrxGuardPhase::NotEvaluated);
}

inline bool prx_guard_state_allows(const PrxEarlyGuardState &state)
{
    return state.phase == static_cast<int>(PrxGuardPhase::Allowed);
}

inline PrxHostVerdict prx_guard_state_verdict(const PrxEarlyGuardState &state)
{
    if (state.phase == static_cast<int>(PrxGuardPhase::Allowed))
        return PrxHostVerdict::AllowShellUI;
    if (state.phase == static_cast<int>(PrxGuardPhase::Rejected))
        return PrxHostVerdict::RejectOribusApp;
    return PrxHostVerdict::RejectUnknown;
}

inline PrxHostIdentity prx_guard_state_identity(const PrxEarlyGuardState &state)
{
    PrxHostIdentity identity;
    identity.process_name = state.process_name;
    identity.title_id = state.title_id;
    return identity;
}

// True when the recorded verdict must abort module_start before any CRT or
// engine state is created.
inline bool prx_guard_state_must_abort(const PrxEarlyGuardState &state)
{
    return prx_guard_state_evaluated(state) && !prx_guard_state_allows(state);
}

// The engine/web runtime may only be heap-allocated once the guard has both run
// and approved the host. An unevaluated state is NOT an approval, so a loader
// quirk can never skip the check and still get a runtime.
inline bool prx_guard_permits_runtime(const PrxEarlyGuardState &state)
{
    return prx_guard_state_evaluated(state) && prx_guard_state_allows(state);
}

} // namespace oribus

#endif // ORIBUS_PRX_GUARD_HPP
