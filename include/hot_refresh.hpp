/* OribusDM - PS4 download manager
 * hot_refresh.hpp - live signed-URL rotation policy for an active download.
 *
 * A signed CDN link can expire while a multi-gigabyte transfer is still
 * running. The old engine could only refresh a paused/failed job, which meant
 * stopping healthy TCP streams and losing seconds. This header holds the pure,
 * host-testable half of the v1.0.22 fix:
 *
 *   - parse and sanitize the POST /api/hot-refresh body,
 *   - validate the freshly pasted link against a probe result (redirect
 *     resolution, HTML-for-binary guard, same-file size check),
 *   - compute the replacement request snapshot (URL + Referer + Cookie) while
 *     preserving progress, active stream count and every range claim.
 *
 * The engine performs the actual swap under its target mutex, so workers that
 * are already inside HttpClient::fetch keep their old strings and finish
 * undisturbed while the next request picks up the new target.
 */
#ifndef ORIBUS_HOT_REFRESH_HPP
#define ORIBUS_HOT_REFRESH_HPP

#include <cstdint>
#include <string>

#include "http_client.hpp"
#include "http_util.hpp"
#include "oribus.hpp"

namespace oribus {

// One immutable request target. Workers copy this before opening a connection,
// so a concurrent hot refresh cannot mutate a URL that libSceHttp is parsing.
struct HotRefreshTarget
{
    std::string url;            // what the user pasted
    std::string resolved_url;   // final redirect target, when one was followed
    std::string referer;
    std::string cookie;

    std::string fetch_url() const
    {
        return resolved_url.empty() ? url : resolved_url;
    }

    HttpAuth auth() const
    {
        HttpAuth headers;
        headers.referer = referer;
        headers.cookie = cookie;
        return headers;
    }
};

// Parsed POST /api/hot-refresh body. `headers` is accepted as an object with
// Referer/Cookie members in addition to the flat fields.
struct HotRefreshRequest
{
    uint64_t job_id = 0;
    std::string url;
    std::string referer;
    std::string cookie;
};

inline HotRefreshRequest parse_hot_refresh_request(const std::string &body)
{
    HotRefreshRequest request;

    long long id = extract_json_number(body, "job_id", -1);
    if (id <= 0)
        id = extract_json_number(body, "id", -1);
    if (id > 0)
        request.job_id = static_cast<uint64_t>(id);

    request.url = extract_json_string(body, "url");

    request.referer = extract_json_string(body, "referer");
    if (request.referer.empty())
        request.referer = extract_json_string(body, "Referer");

    request.cookie = extract_json_string(body, "cookie");
    if (request.cookie.empty())
        request.cookie = extract_json_string(body, "Cookie");

    // Also accept a raw header block ("Referer: ...\r\nCookie: ..."), which is
    // convenient when a browser extension copies both values at once.
    const std::string header_block = extract_json_string(body, "headers");
    if (!header_block.empty())
    {
        for (const std::string &raw_line : split(header_block, '\n'))
        {
            const std::string line = trim(raw_line);
            const size_t colon = line.find(':');
            if (colon == std::string::npos)
                continue;
            const std::string name = trim(line.substr(0, colon));
            const std::string value = trim(line.substr(colon + 1));
            if (starts_with_ci(name, "referer") && request.referer.empty())
                request.referer = value;
            else if (starts_with_ci(name, "cookie") && request.cookie.empty())
                request.cookie = value;
        }
    }

    return request;
}

// Header values must never contain CR/LF: they come from the web UI and would
// otherwise be able to inject extra header lines into the next request.
inline std::string sanitize_header_value(const std::string &value)
{
    std::string out;
    out.reserve(value.size());

    for (char c : value)
    {
        const unsigned char uc = static_cast<unsigned char>(c);
        if (uc >= 0x20 && uc != 0x7f)
            out.push_back(c);
    }

    return trim(out);
}

// Response emitted by POST /api/hot-refresh. Kept here so the host tests cover
// the exact shape the web UI consumes (and both new status fields).
inline std::string hot_refresh_response_json(bool ok, bool link_expired, int active_streams,
                                             const std::string &error)
{
    std::string json = "{\"ok\":";
    json += ok ? "true" : "false";
    json += ",\"link_expired\":";
    json += link_expired ? "true" : "false";
    json += ",\"active_streams\":" + std::to_string(active_streams);
    if (!ok)
        json += ",\"error\":\"" + json_escape(error) + "\"";
    json += "}";
    return json;
}

// The job fields a refresh is allowed to change. Everything else (done bytes,
// total, active streams, completed ranges) is deliberately absent so a refresh
// can never reset progress by construction.
struct HotRefreshState
{
    HotRefreshTarget target;
    bool link_expired = false;
    bool range_expired = false;
    uint64_t hedge_cooldown_until = 0;
    int http_status = 0;
    std::string error;

    uint64_t total = 0;
    uint64_t done = 0;
    int active_streams = 0;
    // Range claims are never touched by a refresh; carrying their summary here
    // makes that a testable invariant instead of a comment.
    int claim_count = 0;
    uint64_t remaining_bytes = 0;
    uint64_t target_epoch = 0;
};

struct HotRefreshResult
{
    bool ok = false;
    std::string error;
    HotRefreshState next;   // equal to the input state when ok == false
};

// Validate a pasted link and decide whether it may replace an active target.
//
// `probe` is the result of HttpClient::probe() for the new link (HEAD, ranged
// GET or plain GET; redirects already followed). The swap is refused, leaving
// the running job untouched, when:
//   - the URL is not a usable http(s) link or contains control bytes,
//   - the probe failed / answered a non-2xx status (401/403/410 login page),
//   - the response is HTML for a binary target (the classic expired-token page),
//   - the advertised size disagrees with the file already on disk.
inline HotRefreshResult plan_hot_refresh(const HotRefreshState &current,
                                         const std::string &raw_url,
                                         const std::string &referer,
                                         const std::string &cookie,
                                         const UrlInfo &probe,
                                         const std::string &expected_name = std::string())
{
    HotRefreshResult result;
    result.next = current;

    const std::string trimmed = trim(raw_url);
    if (trimmed.empty())
    {
        result.error = "missing url";
        return result;
    }
    if (!is_http_url(trimmed))
    {
        result.error = "new link must start with http:// or https://";
        return result;
    }
    if (trimmed.size() > 8192)
    {
        result.error = "new link is too long";
        return result;
    }
    for (char c : trimmed)
    {
        const unsigned char uc = static_cast<unsigned char>(c);
        if (uc < 0x20 || uc == 0x7f)
        {
            result.error = "new link contains control characters";
            return result;
        }
    }

    const std::string sanitized = sanitize_url_for_scehttp(trimmed);
    if (!is_http_url(sanitized))
    {
        result.error = "new link is not a usable http(s) URL";
        return result;
    }

    if (probe.status < 200 || probe.status >= 300)
    {
        result.error = probe.status == 0
                           ? (probe.error.empty() ? std::string("could not reach the new link")
                                                  : probe.error)
                           : ("new link answered " + http_status_hint(probe.status));
        return result;
    }

    const std::string final_url = probe.final_url.empty()
                                      ? sanitized
                                      : sanitize_url_for_scehttp(probe.final_url);
    const std::string download_name =
        expected_name.empty() ? (probe.filename.empty() ? final_url : probe.filename)
                              : expected_name;

    // A 200 OK that is really a login page must never replace a healthy target:
    // the workers would write HTML over the partial .pkg.
    if (is_html_for_binary(probe.content_type, download_name) ||
        is_html_for_binary(probe.content_type, final_url) ||
        is_html_for_binary(probe.content_type, sanitized))
    {
        result.error = html_for_binary_error();
        return result;
    }

    if (probe.content_length_known && current.total > 0 &&
        probe.content_length != current.total)
    {
        result.error = "fresh link points at a different file (" +
                       format_bytes(probe.content_length) + " vs saved " +
                       format_bytes(current.total) + ")";
        return result;
    }

    HotRefreshState next = current;
    next.target.url = sanitized;
    next.target.resolved_url = (final_url == sanitized) ? std::string() : final_url;

    const std::string clean_referer = sanitize_header_value(referer);
    const std::string clean_cookie = sanitize_header_value(cookie);
    if (!clean_referer.empty())
        next.target.referer = clean_referer;
    if (!clean_cookie.empty())
        next.target.cookie = clean_cookie;

    // Clear the single-strike latch and every cooldown so stealing, hedges and
    // tail racers resume on the next monitor tick.
    next.link_expired = false;
    next.range_expired = false;
    next.hedge_cooldown_until = 0;
    next.http_status = 0;
    next.error.clear();
    next.target_epoch = current.target_epoch + 1;

    result.ok = true;
    result.next = next;
    return result;
}

} // namespace oribus

#endif // ORIBUS_HOT_REFRESH_HPP
