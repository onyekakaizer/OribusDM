/* OribusDM - PS4 download manager
 * fresh_link.hpp - "Fresh link will boost speed" early-warning policy.
 *
 * A signed CDN URL usually degrades before it hard-expires: new Range attempts
 * start coming back 401/403/410/429, the active stream count collapses because
 * fresh connections cannot open, and the throughput settles far below the peak
 * the job already demonstrated. v1.0.33 turns those signals into one advisory
 * flag so the user can paste a fresh URL while the transfer is still healthy,
 * instead of waiting for a full stall and the LinkExpired state.
 *
 * The policy is pure so the host suite can drive every trigger, the 10 s
 * sustain window and the reset behaviour without a console.
 */
#ifndef ORIBUS_FRESH_LINK_HPP
#define ORIBUS_FRESH_LINK_HPP

#include <cstdint>
#include <string>

#include "oribus.hpp"

namespace oribus {

// Below this fraction of the recorded peak, a stream is "degraded".
constexpr double kFreshLinkSpeedRatio = 0.35;

// The speed must stay degraded for this long before the flag appears.
constexpr uint64_t kFreshLinkSlowSustainMs = 10000;

// A job with fewer planned streams than this is not "collapsed": a 2-chunk
// download legitimately has 1-2 active sockets.
constexpr int kFreshLinkMinTargetStreams = 8;

// Rejection/connection/refill signals stay relevant for this long.
constexpr uint64_t kFreshLinkSignalWindowMs = 5000;

enum class FreshLinkReason : int
{
    None = 0,
    RejectedRequests,
    LowStreams,
    SpeedDrop,
};

inline const char *fresh_link_reason_token(FreshLinkReason reason)
{
    switch (reason)
    {
    case FreshLinkReason::None:             return "none";
    case FreshLinkReason::RejectedRequests: return "rejected_requests";
    case FreshLinkReason::LowStreams:       return "low_streams";
    case FreshLinkReason::SpeedDrop:        return "speed_drop";
    }
    return "none";
}

inline const char *fresh_link_reason_text(FreshLinkReason reason)
{
    switch (reason)
    {
    case FreshLinkReason::None:             return "";
    case FreshLinkReason::RejectedRequests:
        return "new Range requests are being rejected";
    case FreshLinkReason::LowStreams:
        return "active streams collapsed below half of the target";
    case FreshLinkReason::SpeedDrop:
        return "speed stayed below 35% of the session peak";
    }
    return "";
}

inline FreshLinkReason fresh_link_reason_from_token(const std::string &token)
{
    const std::string value = to_lower(trim(token));
    if (value == "rejected_requests") return FreshLinkReason::RejectedRequests;
    if (value == "low_streams")       return FreshLinkReason::LowStreams;
    if (value == "speed_drop")        return FreshLinkReason::SpeedDrop;
    return FreshLinkReason::None;
}

struct FreshLinkInputs
{
    bool link_expired = false;
    // A new Range attempt or standby probe was rejected (401/403/410/429)
    // while at least one authenticated stream was still draining.
    bool rejections_recent = false;
    // At least one fresh connection failed to open recently.
    bool connection_failures_recent = false;
    // The standby warmer failed to refill the pool recently.
    bool standby_refills_failing = false;

    int active_streams = 0;
    int target_streams = 0;
    double speed_bps = 0.0;
    double peak_speed_bps = 0.0;
    uint64_t low_speed_ms = 0;   // how long the speed has been below the ratio
};

inline FreshLinkReason evaluate_fresh_link(const FreshLinkInputs &in)
{
    // LinkExpired is a hard state and already has its own banner/flow.
    if (in.link_expired || in.target_streams <= 0)
        return FreshLinkReason::None;

    // 1. The token works for the sockets already open but new requests are
    //    rejected: a fresh link restores full concurrency immediately.
    if (in.rejections_recent && in.active_streams > 0)
        return FreshLinkReason::RejectedRequests;

    // 2. The pool collapsed because new connections cannot open.
    if (in.target_streams >= kFreshLinkMinTargetStreams &&
        in.active_streams * 2 < in.target_streams &&
        in.connection_failures_recent)
    {
        return FreshLinkReason::LowStreams;
    }

    // 3. Sustained degradation vs the peak this same job already reached, and
    //    the standby pool cannot be refilled to compensate.
    if (in.peak_speed_bps > 1.0 &&
        in.speed_bps < in.peak_speed_bps * kFreshLinkSpeedRatio &&
        in.low_speed_ms >= kFreshLinkSlowSustainMs &&
        in.standby_refills_failing)
    {
        return FreshLinkReason::SpeedDrop;
    }

    return FreshLinkReason::None;
}

// Text used by the TV HUD and the web banner.
inline const char *fresh_link_hud_text()
{
    return "Fresh link will boost speed";
}

inline std::string fresh_link_badge(FreshLinkReason reason)
{
    if (reason == FreshLinkReason::None)
        return std::string();
    return std::string(fresh_link_hud_text()) + " - " + fresh_link_reason_text(reason);
}

} // namespace oribus

#endif // ORIBUS_FRESH_LINK_HPP
