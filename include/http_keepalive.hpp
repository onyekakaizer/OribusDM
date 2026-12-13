/* OribusDM - PS4 download manager
 * http_keepalive.hpp - pure connection-reuse policy for libSceHttp.
 *
 * A 24-stream ranged download issues a new Range request every time a worker
 * finishes a claim or steals half of another claim. Recreating the libSceHttp
 * connection for each request tears down TLS and pays a new handshake even
 * though the next request goes to the same CDN. v1.0.23 keeps the connection
 * (`conn_id`) alive per worker and only deletes it when:
 *
 *   - the next URL has a different scheme/host/port (redirect or hot refresh),
 *   - sceHttpSendRequest/sceHttpReadData reports a network/closed error,
 *   - the request finished with a short read (the peer closed the socket).
 *
 * This header contains the state machine only. The libSceHttp calls live in
 * http_client.cpp; keeping the decision logic pure makes every transition
 * testable on a workstation.
 */
#ifndef ORIBUS_HTTP_KEEPALIVE_HPP
#define ORIBUS_HTTP_KEEPALIVE_HPP

#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <string>

#include "oribus.hpp"

namespace oribus {

// SCE_HTTP_ERROR_NETWORK / SCE_HTTP_ERROR_TIMEOUT. The public toolchain header
// does not name them, but they are the values libSceHttp returns when the
// underlying TLS/TCP session has gone away.
constexpr uint32_t kSceHttpErrorNetwork = 0x80431063u;
constexpr uint32_t kSceHttpErrorTimeout = 0x80431068u;

// True when a libSceHttp/socket result means "this conn_id is dead, reconnect".
inline bool http_keepalive_error(int32_t result)
{
    if (result >= 0)
        return false;

    const uint32_t code = static_cast<uint32_t>(result);
    if (code == kSceHttpErrorNetwork || code == kSceHttpErrorTimeout)
        return true;

    // Raw socket/read paths can surface a negative errno instead of an SCE
    // code. EOF is handled separately by the caller as a zero-length read.
    const int err = -result;
    return err == EPIPE || err == ECONNRESET || err == ECONNABORTED ||
           err == ENOTCONN || err == ETIMEDOUT || err == ESHUTDOWN;
}

struct HttpOrigin
{
    std::string scheme;
    std::string host;
    int port = 0;
    bool valid = false;
};

// scheme://[userinfo@]host[:port] with sensible defaults for http/https.
// IPv6 literals are kept inside their brackets and never split on ':'.
inline HttpOrigin http_origin_from_url(const std::string &url)
{
    HttpOrigin origin;

    const size_t scheme_end = url.find("://");
    if (scheme_end == std::string::npos || scheme_end == 0)
        return origin;

    origin.scheme = to_lower(url.substr(0, scheme_end));
    if (origin.scheme != "http" && origin.scheme != "https")
        return origin;

    const size_t authority_start = scheme_end + 3;
    size_t authority_end = url.find_first_of("/?#", authority_start);
    if (authority_end == std::string::npos)
        authority_end = url.size();
    if (authority_end <= authority_start)
        return origin;

    std::string authority = url.substr(authority_start, authority_end - authority_start);

    const size_t at = authority.rfind('@');
    if (at != std::string::npos)
        authority = authority.substr(at + 1);

    std::string host;
    std::string port_text;

    if (!authority.empty() && authority[0] == '[')
    {
        const size_t close = authority.find(']');
        if (close == std::string::npos)
            return origin;
        host = authority.substr(0, close + 1);
        if (close + 1 < authority.size() && authority[close + 1] == ':')
            port_text = authority.substr(close + 2);
    }
    else
    {
        const size_t colon = authority.rfind(':');
        if (colon != std::string::npos)
        {
            host = authority.substr(0, colon);
            port_text = authority.substr(colon + 1);
        }
        else
        {
            host = authority;
        }
    }

    if (host.empty())
        return origin;

    int port = (origin.scheme == "https") ? 443 : 80;
    if (!port_text.empty())
    {
        char *end = nullptr;
        const long parsed = strtol(port_text.c_str(), &end, 10);
        if (end == nullptr || *end != '\0' || parsed <= 0 || parsed > 65535)
            return origin;
        port = static_cast<int>(parsed);
    }

    origin.host = to_lower(host);
    origin.port = port;
    origin.valid = true;
    return origin;
}

// A zero-length sceHttpReadData() is a normal EOF only when the response has
// no fixed Range length. With a known limit it means the peer closed early and
// the cached conn_id must be recreated for the next request.
inline bool http_keepalive_short_read(bool has_limit, uint64_t total, uint64_t limit)
{
    return has_limit && total < limit;
}

inline bool http_origins_equal(const HttpOrigin &a, const HttpOrigin &b)
{
    return a.valid && b.valid && a.scheme == b.scheme && a.host == b.host &&
           a.port == b.port;
}

// One per worker thread. The engine calls HttpClient::release_thread_connection()
// when the worker exits so a recycled conn_id never leaks out of the HTTP pool.
class KeepAliveTracker
{
public:
    int conn_id() const { return conn_id_; }
    bool has_connection() const { return conn_id_ > 0; }
    const HttpOrigin &origin() const { return origin_; }

    uint64_t requests() const { return requests_; }
    uint64_t reuses() const { return reuses_; }
    uint64_t reconnects() const { return reconnects_; }

    // A conn_id is reused only for the exact same request URL on the same
    // origin. Sequential Range requests and work-steal bisections use the same
    // resolved URL, so they reuse it; a redirect that lands on another path or
    // host, and any POST /api/hot-refresh URL (including a new token), force a
    // clean recreation.
    bool matches(const std::string &url) const
    {
        if (conn_id_ <= 0 || url_ != url)
            return false;
        const HttpOrigin next = http_origin_from_url(url);
        return http_origins_equal(origin_, next);
    }

    // Count one request and report whether it can use the cached conn_id.
    bool begin_request(const std::string &url)
    {
        ++requests_;
        if (!matches(url))
            return false;
        ++reuses_;
        return true;
    }

    // Record a newly created connection. Any previous handle must have been
    // deleted by the caller first; this only clears the logical state.
    void adopt(int conn_id, const std::string &url)
    {
        conn_id_ = conn_id;
        origin_ = http_origin_from_url(url);
        url_ = url;
    }

    // v1.0.30 standby pool: hand the live handle to the caller without deleting
    // it. The tracker forgets the connection, so the next request either adopts
    // a pre-warmed one or creates a fresh one; the standby pool now owns the
    // handle and closes it when it expires or is drained.
    int detach()
    {
        const int conn = conn_id_;
        conn_id_ = -1;
        origin_ = HttpOrigin{};
        url_.clear();
        return conn;
    }

    // Invalidate after a network error / host change. Does not touch the
    // libSceHttp handle: the caller deletes it and then calls adopt().
    void invalidate()
    {
        if (conn_id_ > 0)
            ++reconnects_;
        conn_id_ = -1;
        origin_ = HttpOrigin{};
        url_.clear();
    }

    // Convenience for tests and the read path: invalidate only when `result`
    // is a connection-death error.
    bool note_result(int32_t result)
    {
        if (!http_keepalive_error(result))
            return false;
        invalidate();
        return true;
    }

    void reset_counters()
    {
        requests_ = 0;
        reuses_ = 0;
        reconnects_ = 0;
    }

private:
    int conn_id_ = -1;
    HttpOrigin origin_;
    std::string url_;
    uint64_t requests_ = 0;
    uint64_t reuses_ = 0;
    uint64_t reconnects_ = 0;
};

} // namespace oribus

#endif // ORIBUS_HTTP_KEEPALIVE_HPP
