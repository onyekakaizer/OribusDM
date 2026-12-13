/* OribusDM - PS4 download manager
 * prx_guard.hpp - host-process guard for the background GoldHEN plugin.
 *
 * v1.0.31 registers the plugin only under [NPXS20001]/[SceShellUI]/[ShellUI],
 * and the OribusDM app starts it inside SceShellUI through ptrace. The guard is
 * the safety net: it runs at the very top of module_start(), before sceNet,
 * sceSsl, threads or /data/pkg are touched, and it allows EXACTLY SceShellUI,
 * ShellUI and the home-screen title NPXS20001. ORBD00001 (the OribusDM .pkg
 * app), any retail game (CUSA/PPSA), and anything else are refused with an
 * immediate `return 0` - loading the PRX into those processes is what caused
 * CE-34878-0.
 *
 * The state type below is deliberately POD. prx_main.cpp keeps one instance in
 * .bss and fills it at the top of module_start (no __attribute__((constructor))
 * syscalls, no dynamic C++ constructor, no heap allocation before the verdict).
 *
 * Header-only and free of console dependencies so the host suite can exercise
 * every verdict and every guard transition without a PS4.
 */
#ifndef ORIBUS_PRX_GUARD_HPP
#define ORIBUS_PRX_GUARD_HPP

#include <cstddef>
#include <cstring>
#include <string>

#include "oribus.hpp"

namespace oribus {

// The PS4 home screen (SceShellUI) Title ID. This is the only non-name identity
// that authorises the plugin.
constexpr const char *kShelluiTitleId = "NPXS20001";

struct PrxHostIdentity
{
    std::string process_name;   // getprogname(), e.g. "SceShellUI" / "eboot.bin"
    std::string title_id;       // /app0/sce_sys/param.sfo TITLE_ID, when readable
    // v1.0.37: on retail OrbisOS the title id is empty, so the decisive signal
    // is the parent. SceShellUI (pid 38) is spawned by init (getppid() == 1);
    // ORBD00001 and every game are children of SceShellUI (getppid() > 1).
    int parent_pid = 0;
};

enum class PrxHostVerdict
{
    AllowShellUI = 0,
    RejectOribusApp,
    RejectGame,
    RejectNotInitParent,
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
    int verdict;                // PrxHostVerdict, kept for diagnostics
    int parent_pid;             // getppid(): 1 only for an init-spawned shell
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

// Retail game Title IDs are CUSAxxxxx (PS4) and PPSAxxxxx (PS5 titles that also
// run on PS4). A game process must never host the plugin.
inline bool prx_title_is_game(const std::string &title)
{
    const std::string value = to_lower(trim(title));
    return starts_with(value, "cusa") || starts_with(value, "ppsa");
}

// A process whose executable name is a retail Title ID is a game too.
inline bool prx_process_name_is_game(const std::string &name)
{
    const std::string value = to_lower(trim(name));
    return starts_with(value, "cusa") || starts_with(value, "ppsa");
}

// The only hosts allowed to run the plugin: the home screen process under
// either process-name spelling, or the NPXS20001 home-screen title.
inline bool prx_host_is_shellui(const PrxHostIdentity &identity)
{
    return prx_host_equals_ci(identity.process_name, "SceShellUI") ||
           prx_host_equals_ci(identity.process_name, "ShellUI") ||
           prx_host_equals_ci(identity.title_id, kShelluiTitleId);
}

// v1.0.37: SceShellUI is the only process OrbisOS spawns directly from init.
// Its children are ORBD00001, every game and the rest of the user session.
inline bool prx_parent_is_init(int parent_pid)
{
    return parent_pid == 1;
}

// Strict allow-list with the parent rule first. Order matters: the OribusDM app
// and games are rejected on every piece of evidence, then any process whose
// parent is not init is refused. That makes it impossible for the PRX to run
// inside ORBD00001 or a game even when the firmware reports an empty title id.
inline PrxHostVerdict classify_prx_host(const PrxHostIdentity &identity)
{
    const std::string name = trim(identity.process_name);
    const std::string title = trim(identity.title_id);

    if (prx_host_name_is_oribus(name) || prx_host_equals_ci(title, kTitleId))
        return PrxHostVerdict::RejectOribusApp;

    if (prx_title_is_game(title) || prx_process_name_is_game(name))
        return PrxHostVerdict::RejectGame;

    if (!prx_parent_is_init(identity.parent_pid))
        return PrxHostVerdict::RejectNotInitParent;

    return PrxHostVerdict::AllowShellUI;
}

inline const char *prx_host_verdict_token(PrxHostVerdict verdict)
{
    switch (verdict)
    {
    case PrxHostVerdict::AllowShellUI:    return "allow-shellui";
    case PrxHostVerdict::RejectOribusApp: return "reject-oribus";
    case PrxHostVerdict::RejectGame:      return "reject-game";
    case PrxHostVerdict::RejectNotInitParent: return "reject-parent";
    case PrxHostVerdict::RejectUnknown:   return "reject-unknown";
    }
    return "reject-unknown";
}

inline const char *prx_host_verdict_text(PrxHostVerdict verdict)
{
    switch (verdict)
    {
    case PrxHostVerdict::AllowShellUI:   return "host allowed (SceShellUI)";
    case PrxHostVerdict::RejectOribusApp: return "refusing to load inside the OribusDM app";
    case PrxHostVerdict::RejectGame:     return "refusing to load inside a game process";
    case PrxHostVerdict::RejectNotInitParent:
        return "refusing to load: the home screen is the only init-spawned process";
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
    state.verdict = static_cast<int>(PrxHostVerdict::RejectUnknown);
    state.parent_pid = 0;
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
    state.parent_pid = identity.parent_pid;
    state.verdict = static_cast<int>(verdict);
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
    if (!prx_guard_state_evaluated(state))
        return PrxHostVerdict::RejectUnknown;
    return static_cast<PrxHostVerdict>(state.verdict);
}

inline PrxHostIdentity prx_guard_state_identity(const PrxEarlyGuardState &state)
{
    PrxHostIdentity identity;
    identity.process_name = state.process_name;
    identity.title_id = state.title_id;
    identity.parent_pid = state.parent_pid;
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
