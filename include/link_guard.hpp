/* OribusDM - PS4 download manager
 * link_guard.hpp - decide when an HTTP response must not touch saved progress.
 *
 * Session links expire: the host starts answering 401/403/410, or a redirect
 * lands on an HTML error page, or the payload silently changes size. Any of
 * those means the bytes already on disk belong to a different object and must
 * be preserved untouched while the user fetches a fresh link.
 *
 * Pure decision logic so the policy is unit tested independently of threads,
 * sockets and the console.
 */
#ifndef ORIBUS_LINK_GUARD_HPP
#define ORIBUS_LINK_GUARD_HPP

#include <cstdint>
#include <string>

namespace oribus {

// Statuses that mean "this session link is no longer valid".
// v1.0.32: a single 401/403/410 (or HTML error page) must not abort a large
// download - CDN edges occasionally answer one request with an expired-token
// page. Three consecutive fresh responses are definitive, so the job moves to
// the existing LinkExpired/refresh flow and keeps its .part bitmap on disk.
constexpr int kLinkExpiryStrikes = 3;

inline bool link_expiry_strike_latches(int strikes)
{
    return strikes >= kLinkExpiryStrikes;
}

inline bool http_status_is_link_expired(int status)
{
    return status == 401 || status == 403 || status == 410;
}

inline bool content_type_is_html(const std::string &content_type)
{
    std::string lower;
    lower.reserve(content_type.size());
    for (char c : content_type)
        lower.push_back((c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c);

    return lower.find("text/html") != std::string::npos ||
           lower.find("application/xhtml") != std::string::npos;
}

struct ResponseMeta
{
    int status = 0;
    std::string content_type;
    bool content_length_known = false;
    uint64_t content_length = 0;
};

// True when `meta` describes a response that cannot be a continuation of the
// partial file we already hold, so the caller must keep the file and .state
// sidecar exactly as they are.
//
// `has_saved_progress` is what makes the check meaningful: a fresh download is
// allowed to start from any 200 document. 401/403/410 are always "expired".
inline bool response_invalidates_saved_progress(const ResponseMeta &meta,
                                                uint64_t expected_total,
                                                bool has_saved_progress)
{
    if (http_status_is_link_expired(meta.status))
        return true;

    if (!has_saved_progress)
        return false;

    if (meta.status != 200)
        return false;

    // A 200 where a byte range was requested is only acceptable if it is the
    // same object: not an HTML page, and not a different length.
    if (content_type_is_html(meta.content_type))
        return true;

    if (meta.content_length_known && expected_total > 0 &&
        meta.content_length != expected_total)
        return true;

    return false;
}

} // namespace oribus

#endif // ORIBUS_LINK_GUARD_HPP
