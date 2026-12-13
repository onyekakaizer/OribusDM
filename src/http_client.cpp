/* OribusDM - PS4 download manager
 * http_client.cpp - HTTP/HTTPS client implemented on top of the console's
 *                   libSceHttp / libSceSsl / libSceNet system libraries.
 */
#include "http_client.hpp"

#include "boot_log.hpp"
#include "http_keepalive.hpp"
#include "http_util.hpp"
#include "oribus.hpp"
#include "sce_http_extras.hpp"
#include "standby_pool.hpp"

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <atomic>
#include <mutex>
#include <string>
#include <vector>

#include <orbis/Http.h>
#include <orbis/Net.h>
#include <orbis/Ssl.h>
#include <orbis/Sysmodule.h>
#include <orbis/libkernel.h>

namespace oribus {
namespace {

// Browser-shaped agent: several file mirrors answer 401/403 to unknown
// clients while serving the same URL to a Mozilla-style UA. Built from
// kAppVersion so it can never drift from the release again.
const std::string g_user_agent =
    std::string("Mozilla/5.0 (PLAYSTATION 4; 1.00) AppleWebKit/537.36 (KHTML, like Gecko) OribusDM/") +
    kAppVersion;
// libSceHttp/libSceSsl carve every template, connection, request, response
// header buffer and receive block out of these pools. v1.0.23 runs 28
// connections (24 primaries + 4 reserves) and asks libSceHttp for a 1 MiB
// receive block, so the HTTP pool is grown well past the old 4 MiB: even if a
// firmware charges one 1 MiB block per live request, 28 MiB plus headers fits
// with room to spare. The 256 KiB userland read buffer still lives in our own
// heap and is not part of this pool.
constexpr size_t kSslPoolSize  = 8 * 1024 * 1024;    // 8 MiB
constexpr size_t kHttpPoolSize = 64 * 1024 * 1024;   // 64 MiB
constexpr size_t kNetPoolSize  = 64 * 1024;          // 64 KiB
constexpr int    kMaxRedirects = kHttpMaxRedirects;
constexpr int    kHeaderModeAdd = 0;   // ORBIS_HTTP_ADDREQ_FLAG_ADD

// Socket receive timeout hint, in microseconds. 60 s is generous for a slow CDN
// while still reclaiming a connection whose peer has silently gone away; the
// library default (often two minutes) lets a stalled stream hold a worker slot
// for longer. Applied to the shared template as a pure hint: a rejected value
// is logged at startup and the download path carries on unchanged.
constexpr uint32_t kRecvTimeoutUsec = 60u * 1000u * 1000u;

// Sony's TLS verification flags (not exported by this toolchain's headers).
constexpr uint32_t kHttpsFlagServerVerify   = 0x01;
constexpr uint32_t kHttpsFlagCnCheck        = 0x02;
constexpr uint32_t kHttpsFlagNotAfterCheck  = 0x04;
constexpr uint32_t kHttpsFlagNotBeforeCheck = 0x08;
constexpr uint32_t kHttpsFlagKnownCaCheck   = 0x10;

constexpr uint32_t kHttpsDisableFlags = kHttpsFlagServerVerify | kHttpsFlagCnCheck |
                                        kHttpsFlagNotAfterCheck | kHttpsFlagNotBeforeCheck |
                                        kHttpsFlagKnownCaCheck;

std::atomic<int> g_session_counter{0};
constexpr int kVerboseSessions = 6;    // full [probe] trace for the first few

// The console issues one HTTP request per claim, and a 45 GB download opens
// tens of thousands of them. Logging every per-header call would push boot
// diagnostics out of the 64 KiB /api/log tail within minutes, so the happy path
// is traced only for the first few sessions; failures always reach the log.
void probe_trace(bool verbose, const char *what, int32_t rc)
{
    if (!verbose && rc == 0)
        return;

    ORIBUS_LOG_INFO("[probe] %s rc=0x%08X", what, static_cast<unsigned>(rc));
    if (verbose)
        boot_log("[probe] %s rc=0x%08X", what, static_cast<unsigned>(rc));
}

// Handle-returning calls use positive values for success (0 is a failure).
void probe_handle(bool verbose, const char *what, int32_t handle)
{
    if (!verbose && handle > 0)
        return;

    ORIBUS_LOG_INFO("[probe] %s handle=0x%08X", what, static_cast<unsigned>(handle));
    if (verbose)
        boot_log("[probe] %s handle=0x%08X", what, static_cast<unsigned>(handle));
}

void probe_note(bool verbose, const char *fmt, ...)
{
    if (!verbose)
        return;

    char message[512];
    va_list args;
    va_start(args, fmt);
    vsnprintf(message, sizeof(message), fmt, args);
    va_end(args);

    ORIBUS_LOG_INFO("[probe] %s", message);
    boot_log("[probe] %s", message);
}

std::mutex g_init_mutex;
std::atomic<bool> g_initialized{false};
int g_net_mem_id = 0;
int g_ssl_ctx_id = 0;
int g_http_ctx_id = 0;

// One template for the lifetime of the process. Sony's own titles do this:
// creating and destroying a template per request also destroys the TLS
// configuration attached to it, and sceHttpDeleteTemplate() is then the call
// that faults during teardown.
int g_template_id = 0;

// Value handed to sceHttpSetResponseHeaderMaxSize(). 16 KiB comfortably covers
// GitHub's 302 to objects.githubusercontent.com while staying small enough to
// live inside the HTTP pool alongside all 28 live connections (448 KiB of the
// 64 MiB pool - see the static_assert below).
constexpr size_t kResponseHeaderLimit = 16 * 1024;

// Fallback if the firmware rejects 16 KiB for any reason.
constexpr size_t kResponseHeaderLimitFallback = 8 * 1024;

// libSceHttp hands back a pointer into request-owned memory; we copy it and
// never free it. The copy cap matches the library limit so the buffer we accept
// and the buffer the library keeps always agree - anything larger is treated as
// a malformed response.
constexpr size_t kMaxHeaderBytes = kResponseHeaderLimit;

// Compile-time guard for the v1.0.7 regression: every simultaneous response
// header buffer must never be able to consume the HTTP pool, or every
// sceHttpSendRequest() starts failing with a pool error. The engine can hold
// kMaxWorkers connections (24 primary + 4 reserves) plus the four v1.0.30
// pre-warmed standby sockets: 16 KiB * 32 = 512 KiB, comfortably inside the
// 16 MiB quarter-share of the 64 MiB pool.
constexpr size_t kPeakHttpConnections =
    static_cast<size_t>(kMaxWorkers) + static_cast<size_t>(kStandbySocketCount);
static_assert(kResponseHeaderLimit * kPeakHttpConnections <= kHttpPoolSize / 4,
              "response header buffers would starve the libSceHttp pool - raise "
              "kHttpPoolSize or lower kResponseHeaderLimit");

// v1.0.23 receive-window guard, extended to the standby pool. If libSceHttp
// charges the requested 1 MiB block per live connection, all 32 peak
// connections use 32 of the 64 MiB pool and leave the other half free.
static_assert(static_cast<size_t>(kReceiveWindowBytes) * kPeakHttpConnections <=
                  kHttpPoolSize / 2,
              "1 MiB receive blocks would starve the libSceHttp pool");

// Accept every certificate. PlayStation titles routinely hit CDNs that use
// chains Sony's trust store does not ship; the payload itself is verified by
// the user from the source they pasted.
// Strip CR/LF and control bytes from a header value: these arrive from the web
// UI and must never be able to inject a second header line.
std::string sanitize_header_value(const std::string &value)
{
    std::string out;
    out.reserve(value.size());

    for (char c : value)
    {
        const unsigned char uc = static_cast<unsigned char>(c);
        if (uc < 0x20 || uc == 0x7f)
            continue;
        out.push_back(c);
    }

    return trim(out);
}

// Returning 0 tells libSceSsl to continue the handshake even when the console
// trust store does not know the CDN chain. Homebrew packages are routinely
// served from hosts Sony never shipped a root for, and the alternative is a
// fault inside the TLS handshake.
int32_t ssl_verify_callback(int32_t /*ssl_ctx*/, uint32_t /*verify_error*/,
                            void *const /*certs*/[], int32_t /*cert_count*/,
                            void * /*user_arg*/)
{
    return 0;
}

struct Session
{
    // The template is owned by HttpClient for the whole process lifetime.
    int conn = -1;
    int req = -1;
    bool verbose = false;
    // v1.0.23: with keep-alive the connection object outlives this request and
    // is owned by the worker's KeepAliveTracker, so close() must only delete
    // the request.
    bool owns_conn = true;

    ~Session() { close(); }

    // Reverse order: request first, then its connection. Every call is logged
    // BEFORE it is made, so the trace always shows which call was in flight if
    // the firmware faults instead of returning.
    void close()
    {
        if (req > 0)
        {
            const int32_t rc = sceHttpDeleteRequest(req);
            if (rc != 0)
                ORIBUS_LOG_WARN("[probe] deleteRequest(0x%08X) rc=0x%08X", req,
                                static_cast<unsigned>(rc));
            req = -1;
        }

        if (conn > 0 && owns_conn)
        {
            const int32_t rc = sceHttpDeleteConnection(conn);
            if (rc != 0)
                ORIBUS_LOG_WARN("[probe] deleteConnection(0x%08X) rc=0x%08X", conn,
                                static_cast<unsigned>(rc));
        }
        conn = -1;
    }
};

// One keep-alive connection per worker thread. The engine releases it when the
// worker exits; probe threads pass a nullptr tracker and own their session.
//
// A plain thread_local object with a std::string member would pull in
// __cxa_thread_atexit_impl, which the OpenOrbis libc++ archive does not export.
// A thread_local pointer has a trivial destructor; the tracker is allocated on
// first use and deleted by HttpClient::release_thread_connection().
KeepAliveTracker *&thread_connection_slot()
{
    static thread_local KeepAliveTracker *slot = nullptr;
    return slot;
}

KeepAliveTracker &thread_connection()
{
    KeepAliveTracker *&slot = thread_connection_slot();
    if (slot == nullptr)
        slot = new KeepAliveTracker();
    return *slot;
}

void discard_tracked_connection(KeepAliveTracker &tracker)
{
    const int conn = tracker.conn_id();
    tracker.invalidate();
    if (conn > 0)
    {
        const int32_t rc = sceHttpDeleteConnection(conn);
        if (rc != 0)
            ORIBUS_LOG_WARN("[keepalive] deleteConnection(0x%08X) rc=0x%08X", conn,
                            static_cast<unsigned>(rc));
    }
}

// ---------------------------------------------------------------------------
// v1.0.30 warm standby pool
// ---------------------------------------------------------------------------
// The pool holds TLS-handshaked libSceHttp handles and is shared by every
// worker thread. Function-local statics keep it out of the PRX's early
// .init_array: nothing is constructed until the first standby call.

StandbyPool &standby_pool()
{
    static StandbyPool pool(static_cast<size_t>(kStandbySocketCount));
    return pool;
}

std::mutex &standby_pool_mutex()
{
    static std::mutex mutex;
    return mutex;
}

// Set while the prewarm thread is inside fetch(): it must create and handshake
// its own connection, never consume the pool it is about to fill.
bool &thread_prewarming()
{
    static thread_local bool prewarming = false;
    return prewarming;
}

void close_connection_handle(int conn)
{
    if (conn <= 0)
        return;
    const int32_t rc = sceHttpDeleteConnection(conn);
    if (rc != 0)
        ORIBUS_LOG_WARN("[standby] deleteConnection(0x%08X) rc=0x%08X", conn,
                        static_cast<unsigned>(rc));
}

// Pop the freshest warm handle for `url`, dropping stale ones. Returns -1 when
// the pool has nothing usable.
int take_standby_connection(const std::string &url)
{
    std::vector<int> stale;
    int conn = -1;
    {
        std::lock_guard<std::mutex> guard(standby_pool_mutex());
        conn = standby_pool().take(url, now_ms(), &stale);
    }
    for (int handle : stale)
        close_connection_handle(handle);
    return conn;
}

enum class OpenRequestResult
{
    Ok,
    Failed,
    Reconnect   // cached conn_id died; caller retries once on a fresh one
};

// Create connection + request for one URL, following redirects.
OpenRequestResult open_request(const std::string &url,
                               bool head_request,
                               bool ranged,
                               uint64_t range_start,
                               int64_t range_end,
                               Session &session,
                               int &status,
                               std::string &headers,
                               std::string &final_url,
                               std::string &error,
                               const HttpAuth &auth,
                               KeepAliveTracker *tracker,
                               bool allow_standby = true)
{
    if (!HttpClient::ready())
    {
        error = "HTTP stack not initialised";
        return OpenRequestResult::Failed;
    }

    if (g_template_id <= 0)
    {
        error = "HTTP template is not available";
        return OpenRequestResult::Failed;
    }

    bool used_cached_connection = false;

    std::string current = url;
    final_url = url;

    const bool verbose = (g_session_counter.fetch_add(1) < kVerboseSessions);
    session.verbose = verbose;

    // RFC 7231: a 303 tells the client to fetch the target with GET even when
    // the original request was a HEAD.
    bool use_head = head_request;

    for (int hop = 0; hop <= kMaxRedirects; ++hop)
    {
        session.verbose = verbose;
        session.close();
        headers.clear();

        // The firmware URL parser is not hardened: raw '[' in the path is read
        // as an IPv6 literal and crashes. Everything that reaches libSceHttp
        // goes through the sanitiser, while `current` stays human readable for
        // logging, redirect resolution and the saved filename.
        const std::string request_url = sanitize_url_for_scehttp(current);
        if (request_url != current)
            probe_note(verbose, "url sanitized for libSceHttp (%zu -> %zu chars)",
                       current.size(), request_url.size());

        used_cached_connection = false;
        if (tracker != nullptr && tracker->begin_request(request_url))
        {
            // Same request URL/origin as the previous Range request on this
            // worker: reuse the TLS connection, delete only the old request.
            session.conn = tracker->conn_id();
            session.owns_conn = false;
            used_cached_connection = true;
            probe_note(verbose, "keep-alive reuse conn=0x%08X for %s", session.conn,
                       request_url.c_str());
        }
        else
        {
            if (tracker != nullptr && tracker->has_connection())
            {
                // Redirect or hot refresh moved to another origin: drop the
                // old connection before opening the new one.
                discard_tracked_connection(*tracker);
            }

            // v1.0.30: adopt a pre-warmed TLS connection when one is available
            // for this exact URL. It is then used exactly like a cached
            // conn_id, so a peer that closed the idle flow still takes the
            // Reconnect path below and re-handshakes once.
            int warm_conn = -1;
            if (allow_standby && tracker != nullptr && !thread_prewarming())
                warm_conn = take_standby_connection(request_url);

            if (warm_conn > 0)
            {
                session.conn = warm_conn;
                session.owns_conn = false;
                tracker->adopt(warm_conn, request_url);
                used_cached_connection = true;
                probe_note(verbose, "standby conn=0x%08X adopted for %s", warm_conn,
                           request_url.c_str());
            }
            else
            {
                session.conn =
                    sceHttpCreateConnectionWithURL(g_template_id, request_url.c_str(), 1);
                probe_handle(verbose, "createConnection", session.conn);
                if (session.conn <= 0)
                {
                    error = "cannot connect to " + current + ": " + sce_error_text(session.conn);
                    return OpenRequestResult::Failed;
                }

                if (tracker != nullptr)
                {
                    tracker->adopt(session.conn, request_url);
                    session.owns_conn = false;
                }
                else
                {
                    session.owns_conn = true;
                }
            }
        }

        const OrbisMethods method = use_head ? ORBIS_METHOD_HEAD : ORBIS_METHOD_GET;
        session.req = sceHttpCreateRequestWithURL(session.conn, method, request_url.c_str(), 0);
        probe_handle(verbose, "createRequest", session.req);
        if (session.req <= 0)
        {
            error = "sceHttpCreateRequestWithURL failed: " + sce_error_text(session.req);
            return OpenRequestResult::Failed;
        }

        // Ask for an uncompressed, unnegotiated body: byte ranges and gzip do
        // not mix, and we never inflate responses.
        probe_trace(verbose, "addAcceptHeader",
                    sceHttpAddRequestHeader(session.req, "Accept", "*/*", kHeaderModeAdd));
        probe_trace(verbose, "addAcceptEncodingHeader",
                    sceHttpAddRequestHeader(session.req, "Accept-Encoding", "identity", kHeaderModeAdd));

        // A browser-style agent lets hosts that gate on the UA (many file
        // mirrors answer 401/403 to unknown agents) serve the file.
        probe_trace(verbose, "addUserAgentHeader",
                    sceHttpAddRequestHeader(session.req, "User-Agent", g_user_agent.c_str(), kHeaderModeAdd));

        // Session headers supplied from the web UI (browser DevTools values).
        if (!auth.referer.empty())
        {
            const std::string value = sanitize_header_value(auth.referer);
            probe_trace(verbose, "addRefererHeader",
                        sceHttpAddRequestHeader(session.req, "Referer", value.c_str(), kHeaderModeAdd));
        }

        if (!auth.cookie.empty())
        {
            const std::string value = sanitize_header_value(auth.cookie);
            probe_trace(verbose, "addCookieHeader",
                        sceHttpAddRequestHeader(session.req, "Cookie", value.c_str(), kHeaderModeAdd));
        }

        if (ranged)
        {
            char range_value[64];
            if (range_end >= 0)
                snprintf(range_value, sizeof(range_value), "bytes=%llu-%lld",
                         static_cast<unsigned long long>(range_start),
                         static_cast<long long>(range_end));
            else
                snprintf(range_value, sizeof(range_value), "bytes=%llu-",
                         static_cast<unsigned long long>(range_start));

            const int rc = sceHttpAddRequestHeader(session.req, "Range", range_value, kHeaderModeAdd);
            probe_trace(verbose, "addRangeHeader", rc);
            if (rc < 0)
            {
                ORIBUS_LOG_WARN("could not set Range header on %s (0x%08X)",
                                current.c_str(), static_cast<unsigned>(rc));
            }
        }

        const int send_rc = sceHttpSendRequest(session.req, nullptr, 0);
        probe_trace(verbose, "sendRequest", send_rc);
        if (send_rc < 0)
        {
            error = "request failed for " + current + ": " + sce_error_text(send_rc);
            if (tracker != nullptr && used_cached_connection &&
                http_keepalive_error(send_rc))
            {
                ORIBUS_LOG_INFO("[keepalive] conn=0x%08X closed by peer on %s; "
                                "recreating once",
                                session.conn, current.c_str());
                // Delete the request before its connection: libSceHttp requires
                // reverse-order teardown.
                session.close();
                discard_tracked_connection(*tracker);
                return OpenRequestResult::Reconnect;
            }
            return OpenRequestResult::Failed;
        }

        status = 0;
        const int32_t status_rc = sceHttpGetStatusCode(session.req, &status);
        probe_trace(verbose, "getStatusCode", status_rc);
        if (status_rc < 0)
        {
            error = "sceHttpGetStatusCode failed: " + sce_error_text(status_rc);
            if (tracker != nullptr && used_cached_connection &&
                http_keepalive_error(status_rc))
            {
                discard_tracked_connection(*tracker);
                return OpenRequestResult::Reconnect;
            }
            return OpenRequestResult::Failed;
        }
        if (verbose || status < 200 || status >= 300)
            ORIBUS_LOG_INFO("[probe] status=%d method=%s", status, use_head ? "HEAD" : "GET");

        // The header block is length-delimited and owned by libSceHttp: copy it
        // out and never free the pointer. free()ing it corrupts the library
        // heap and faults on the very next call (which is how the 401 trace
        // ended).
        char *raw_headers = nullptr;
        size_t raw_size = 0;
        const int32_t header_rc = sceHttpGetAllResponseHeaders(session.req, &raw_headers, &raw_size);
        probe_trace(verbose, "getAllResponseHeaders", header_rc);
        if (verbose)
            ORIBUS_LOG_INFO("[probe] response headers: %zu bytes", raw_size);

        if (header_rc == 0 && raw_headers != nullptr && raw_size > 0)
        {
            const size_t copy_size = raw_size > kMaxHeaderBytes ? kMaxHeaderBytes : raw_size;
            headers.assign(raw_headers, copy_size);
            probe_note(verbose, "headers copied (%zu bytes, library-owned buffer left untouched)",
                       copy_size);
        }

        if (is_redirect_status(status))
        {
            // 301/302/303/307/308 all carry the next target in Location. The
            // resolver handles absolute URLs (the GitHub Releases ->
            // objects.githubusercontent.com case), protocol-relative and
            // relative paths. A same-origin hop keeps the live conn_id; a
            // cross-host hop is dropped by the origin check at the top of the
            // loop and gets a fresh connection.
            const std::string location = header_value(headers, "location");
            const std::string next = next_redirect_url(current, status, location);

            if (next.empty())
            {
                error = http_status_hint(status) + " (Location header missing)";
                return OpenRequestResult::Failed;
            }

            if (hop >= kMaxRedirects)
            {
                error = "too many redirects (limit " + std::to_string(kMaxRedirects) + ")";
                return OpenRequestResult::Failed;
            }

            if (status == 303 && use_head)
                use_head = false;

            ORIBUS_LOG_INFO("[probe] redirect %d -> %s", status, next.c_str());
            current = next;
            final_url = next;
            continue;
        }

        final_url = current;
        return OpenRequestResult::Ok;
    }

    error = "too many redirects (limit " + std::to_string(kMaxRedirects) + ")";
    return OpenRequestResult::Failed;
}

} // namespace

bool HttpClient::init()
{
    std::lock_guard<std::mutex> lock(g_init_mutex);
    if (g_initialized.load())
        return true;

    // Order matters on retail hardware: the optional system libraries must be
    // resident before any of their entry points are called, and libSceNet must
    // be initialised before libSceSsl / libSceHttp are opened.
    boot_log("[net] loading libSceNet / libSceSsl / libSceHttp sysmodules");

    // "Already loaded" is a normal return value here, so these are logged as
    // notes rather than failures; the init calls below are what actually matter.
    boot_log_note("sceSysmoduleLoadModuleInternal(NET) rc=0x%08X",
                  static_cast<unsigned>(sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_NET)));
    boot_log_note("sceSysmoduleLoadModuleInternal(SSL) rc=0x%08X",
                  static_cast<unsigned>(sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_SSL)));
    boot_log_note("sceSysmoduleLoadModuleInternal(HTTP) rc=0x%08X",
                  static_cast<unsigned>(sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_HTTP)));

    // sceNetInit may report "already initialised" when another library brought
    // the stack up first; that is not fatal, so log the code and keep going.
    const int net_rc = sceNetInit();
    boot_log_note("sceNetInit rc=0x%08X", static_cast<unsigned>(net_rc));

    g_net_mem_id = sceNetPoolCreate("OribusDMNet", static_cast<int32_t>(kNetPoolSize), 0);
    boot_log_step("sceNetPoolCreate", g_net_mem_id);
    if (g_net_mem_id < 0)
    {
        ORIBUS_LOG_ERROR("sceNetPoolCreate failed (0x%08X)", static_cast<unsigned>(g_net_mem_id));
        g_net_mem_id = 0;
        return false;
    }

    g_ssl_ctx_id = sceSslInit(kSslPoolSize);
    boot_log_step("sceSslInit", g_ssl_ctx_id);
    if (g_ssl_ctx_id < 0)
    {
        ORIBUS_LOG_ERROR("sceSslInit failed (0x%08X)", static_cast<unsigned>(g_ssl_ctx_id));
        g_ssl_ctx_id = 0;
        return false;
    }

    g_http_ctx_id = sceHttpInit(g_net_mem_id, g_ssl_ctx_id, kHttpPoolSize);
    boot_log_step("sceHttpInit", g_http_ctx_id);
    if (g_http_ctx_id < 0)
    {
        ORIBUS_LOG_ERROR("sceHttpInit failed (0x%08X)", static_cast<unsigned>(g_http_ctx_id));
        g_http_ctx_id = 0;
        return false;
    }

    // One long-lived template, configured once with the TLS policy.
    g_template_id = sceHttpCreateTemplate(g_http_ctx_id, g_user_agent.c_str(), ORBIS_HTTP_VERSION_1_1, 1);
    boot_log_step("sceHttpCreateTemplate (persistent)", g_template_id);
    if (g_template_id <= 0)
    {
        ORIBUS_LOG_ERROR("sceHttpCreateTemplate failed (0x%08X)", static_cast<unsigned>(g_template_id));
        g_template_id = 0;
        return false;
    }

    // GitHub Releases redirects to objects.githubusercontent.com with far more
    // response headers than libSceHttp's ~4 KiB default, which fails the
    // redirect with 0x80431073. Raise it to 64 KiB for the template.
    // 16 KiB is the working value: big enough for GitHub's redirect headers,
    // small enough that eight buffers still fit the 4 MiB HTTP pool. The call
    // must return 0; on any failure we retry once smaller and, if that also
    // fails, leave the template on its default limit (still valid - the call
    // never invalidates the handle).
    int32_t header_limit_rc = set_response_header_max_size(g_template_id, kResponseHeaderLimit);
    size_t applied_limit = kResponseHeaderLimit;

    boot_log_note("sceHttpSetResponseHeaderMaxSize(%u) rc=0x%08X",
                  static_cast<unsigned>(kResponseHeaderLimit), static_cast<unsigned>(header_limit_rc));
    ORIBUS_LOG_INFO("[probe] setResponseHeaderMaxSize(%u) rc=0x%08X",
                    static_cast<unsigned>(kResponseHeaderLimit), static_cast<unsigned>(header_limit_rc));

    if (header_limit_rc != 0)
    {
        ORIBUS_LOG_WARN("sceHttpSetResponseHeaderMaxSize(%u) returned %s, retrying with %u bytes",
                        static_cast<unsigned>(kResponseHeaderLimit),
                        sce_error_text(header_limit_rc).c_str(),
                        static_cast<unsigned>(kResponseHeaderLimitFallback));

        header_limit_rc = set_response_header_max_size(g_template_id, kResponseHeaderLimitFallback);
        applied_limit = kResponseHeaderLimitFallback;

        boot_log_note("sceHttpSetResponseHeaderMaxSize(%u) rc=0x%08X",
                      static_cast<unsigned>(kResponseHeaderLimitFallback),
                      static_cast<unsigned>(header_limit_rc));
        ORIBUS_LOG_INFO("[probe] setResponseHeaderMaxSize(%u) rc=0x%08X",
                        static_cast<unsigned>(kResponseHeaderLimitFallback),
                        static_cast<unsigned>(header_limit_rc));

        if (header_limit_rc != 0)
            ORIBUS_LOG_WARN("response header limit left at the library default: %s",
                            sce_error_text(header_limit_rc).c_str());
    }

    // Receive-timeout hint. The SDK header stubs this symbol out as
    // "void sceHttpSetRecvTimeOut()", so it is called through the typed wrapper
    // in sce_http_extras.cpp. A non-zero return only means the firmware declined
    // the value; the template keeps working on its default timeout.
    const int32_t recv_timeout_rc = set_recv_timeout(g_template_id, kRecvTimeoutUsec);
    boot_log_note("sceHttpSetRecvTimeOut(%u us) rc=0x%08X",
                  static_cast<unsigned>(kRecvTimeoutUsec), static_cast<unsigned>(recv_timeout_rc));
    ORIBUS_LOG_INFO("[probe] setRecvTimeOut(%u us) rc=0x%08X",
                    static_cast<unsigned>(kRecvTimeoutUsec), static_cast<unsigned>(recv_timeout_rc));
    if (recv_timeout_rc != 0)
        ORIBUS_LOG_WARN("receive timeout hint unsupported, keeping the library default: %s",
                        sce_error_text(recv_timeout_rc).c_str());

    // v1.0.23 receive window. libSceHttp owns the TCP descriptor, so the only
    // exposed knob is its receive block size; 1 MiB keeps a full BDP in flight
    // on high-RTT links. A firmware that rejects it keeps the default and the
    // download path is unchanged.
    const int32_t recv_block_rc =
        set_recv_block_size(g_template_id, kReceiveWindowBytes);
    boot_log_note("sceHttpSetRecvBlockSize(%u) rc=0x%08X",
                  static_cast<unsigned>(kReceiveWindowBytes),
                  static_cast<unsigned>(recv_block_rc));
    ORIBUS_LOG_INFO("[probe] setRecvBlockSize(%u) rc=0x%08X",
                    static_cast<unsigned>(kReceiveWindowBytes),
                    static_cast<unsigned>(recv_block_rc));
    if (recv_block_rc != 0)
        ORIBUS_LOG_WARN("1 MiB receive block unsupported, keeping the library default: %s",
                        sce_error_text(recv_block_rc).c_str());

    boot_log_note("HTTP pools: ssl=%.1f MiB http=%.1f MiB, header limit=%u bytes, max connections=%d",
                  static_cast<double>(kSslPoolSize) / (1024.0 * 1024.0),
                  static_cast<double>(kHttpPoolSize) / (1024.0 * 1024.0),
                  static_cast<unsigned>(applied_limit), kMaxConnections);

    boot_log_step("sceHttpsSetSslCallback",
                  sceHttpsSetSslCallback(g_template_id, &ssl_verify_callback, nullptr));
    boot_log_step("sceHttpsDisableOption",
                  sceHttpsDisableOption(g_template_id, kHttpsDisableFlags));

    g_initialized.store(true);
    boot_log_note("HTTP stack ready (net=%d ssl=%d http=%d template=0x%08X)",
                  g_net_mem_id, g_ssl_ctx_id, g_http_ctx_id, static_cast<unsigned>(g_template_id));
    ORIBUS_LOG_INFO("HTTP stack ready (net=%d ssl=%d http=%d)", g_net_mem_id, g_ssl_ctx_id, g_http_ctx_id);
    return true;
}

void HttpClient::shutdown()
{
    std::lock_guard<std::mutex> lock(g_init_mutex);
    if (!g_initialized.load())
        return;

    // v1.0.30: pooled standby handles belong to the template below; delete them
    // first so sceHttpDeleteTemplate() never tears down a live connection.
    clear_standby_connections();

    if (g_template_id > 0)
    {
        boot_log_note("[probe] calling deleteTemplate(0x%08X)", static_cast<unsigned>(g_template_id));
        const int32_t rc = sceHttpDeleteTemplate(g_template_id);
        boot_log_note("[probe] deleteTemplate rc=0x%08X", static_cast<unsigned>(rc));
        g_template_id = 0;
    }

    if (g_http_ctx_id > 0)
        sceHttpTerm(g_http_ctx_id);
    if (g_ssl_ctx_id > 0)
        sceSslTerm();
    if (g_net_mem_id > 0)
        sceNetPoolDestroy(g_net_mem_id);

    g_http_ctx_id = 0;
    g_ssl_ctx_id = 0;
    g_net_mem_id = 0;
    g_initialized.store(false);
}

bool HttpClient::ready()
{
    return g_initialized.load();
}

void HttpClient::release_thread_connection()
{
    KeepAliveTracker *&slot = thread_connection_slot();
    if (slot == nullptr)
        return;

    // Do not call into libSceHttp after shutdown: the pool/template is gone and
    // deleting a handle then is a use-after-free. Worker threads are joined
    // before HttpClient::shutdown() in the application lifecycle.
    if (slot->has_connection())
    {
        if (HttpClient::ready())
            discard_tracked_connection(*slot);
        else
            slot->invalidate();
    }

    delete slot;
    slot = nullptr;
}

void HttpClient::discard_thread_connection()
{
    KeepAliveTracker *&slot = thread_connection_slot();
    if (slot == nullptr)
        return;

    // The worker calls this between Range requests, never while a request is
    // live, so deleting the handle here is safe.
    if (slot->has_connection() && HttpClient::ready())
        discard_tracked_connection(*slot);
    else
        slot->invalidate();
}

int HttpClient::prewarm_standby(const std::string &url, const HttpAuth &auth, int count,
                                const CancelCheck &cancelled)
{
    if (!ready() || url.empty() || count <= 0)
        return 0;

    int warmed = 0;
    KeepAliveTracker &tracker = thread_connection();

    for (int index = 0; index < count; ++index)
    {
        if (cancelled && cancelled())
            break;
        if (!HttpClient::ready())
            break;

        // v1.0.32: warm with a HEAD request, not a `Range: bytes=0-0` GET. The
        // TCP connect and the full TLS handshake happen exactly the same way,
        // but a CDN's per-range rate limiter is never tripped before the real
        // transfer starts. The connection is left in keep-alive state and
        // parked in the standby pool.
        Session session;
        int status = 0;
        std::string headers;
        std::string final_url;
        std::string error;

        const OpenRequestResult opened =
            open_request(url, true, false, 0, -1, session, status, headers, final_url,
                         error, auth, &tracker, false);
        session.close();

        if (opened != OpenRequestResult::Ok || status < 200 || status >= 300 ||
            !tracker.has_connection())
        {
            const std::string reason = error.empty() ? std::string() : (": " + error);
            ORIBUS_LOG_INFO("[standby] HEAD warm-up stopped at %d/%d (status %d%s)",
                            warmed, count, status, reason.c_str());
            break;
        }

        // A peer that announces Connection: close cannot be pooled.
        if (contains_ci(header_value(headers, "connection"), "close"))
        {
            discard_tracked_connection(tracker);
            break;
        }

        // The probe may have followed a redirect; pool the resolved URL the
        // workers actually request.
        const std::string pool_url = final_url.empty() ? url : final_url;
        const int conn = tracker.detach();
        if (conn <= 0)
            break;

        bool stored = false;
        {
            std::lock_guard<std::mutex> guard(standby_pool_mutex());
            stored = standby_pool().add(conn, pool_url, now_ms());
        }
        if (!stored)
        {
            close_connection_handle(conn);
            break;
        }

        ++warmed;
        boot_log_note("[standby] HEAD-warmed connection %d/%d ready", warmed, count);
        ORIBUS_LOG_INFO("[standby] HEAD-warmed connection %d/%d ready", warmed, count);

        if (index + 1 < count && HttpClient::ready())
            sceKernelUsleep(kStandbyWarmGapMs * 1000);
    }

    HttpClient::release_thread_connection();
    return warmed;
}

void HttpClient::set_streaming_stall_timeout(bool streaming)
{
    if (!g_initialized.load() || g_template_id <= 0)
        return;

    const uint32_t usec = streaming ? kStallRecvTimeoutUsec : kRecvTimeoutUsec;
    const int32_t rc = set_recv_timeout(g_template_id, usec);
    if (rc != 0)
    {
        // A rejected hint is not fatal: the previous timeout stays in force.
        ORIBUS_LOG_WARN("[net] sceHttpSetRecvTimeOut(%u) rc=0x%08X (streaming=%d)",
                        static_cast<unsigned>(usec), static_cast<unsigned>(rc),
                        streaming ? 1 : 0);
    }
}

int HttpClient::standby_available(const std::string &url)
{
    if (!ready() || url.empty())
        return 0;

    std::vector<int> stale;
    size_t count = 0;
    {
        std::lock_guard<std::mutex> guard(standby_pool_mutex());
        stale = standby_pool().expire(now_ms());
        count = standby_pool().count_for(url, now_ms());
    }
    for (int conn : stale)
        close_connection_handle(conn);
    return static_cast<int>(count);
}

void HttpClient::clear_standby_connections()
{
    std::vector<int> drained;
    {
        std::lock_guard<std::mutex> guard(standby_pool_mutex());
        drained = standby_pool().drain();
    }
    for (int conn : drained)
        close_connection_handle(conn);
}

bool HttpClient::probe(const std::string &url, UrlInfo &info, const HttpAuth &auth)
{
    info = UrlInfo();
    info.final_url = url;

    Session session;
    int status = 0;
    std::string headers;
    std::string final_url;
    std::string error;

    bool used_plain_get = false;

    bool head_ok = open_request(url, true, false, 0, -1, session, status, headers, final_url,
                                error, auth, nullptr) == OpenRequestResult::Ok;

    // Plenty of file hosts answer HEAD with 401/403/405/501 (or reject it
    // outright) while serving GET normally: retry with a one byte ranged GET.
    // CDNs that only provision GET are exactly that case.
    if (!head_ok || head_status_requires_get_fallback(status))
    {
        if (head_ok)
            ORIBUS_LOG_INFO("[probe] HEAD rejected with HTTP %d, retrying with GET Range: bytes=0-0",
                            status);

        session.close();
        head_ok = open_request(url, false, true, 0, 0, session, status, headers, final_url,
                               error, auth, nullptr) == OpenRequestResult::Ok;
    }

    // Some hosts reject ranged probes as well (or answer 416 because they
    // ignore the Range header). A plain GET without Range is the last, always
    // valid probe: read the headers, then drop the connection without touching
    // the body.
    if (!head_ok || ranged_probe_requires_plain_get(status))
    {
        if (head_ok)
            ORIBUS_LOG_INFO("[probe] ranged GET rejected with HTTP %d, retrying without Range",
                            status);

        session.close();
        head_ok = open_request(url, false, false, 0, -1, session, status, headers, final_url,
                               error, auth, nullptr) == OpenRequestResult::Ok;
        used_plain_get = true;
    }

    if (!head_ok)
    {
        info.status = 0;
        info.final_url = final_url;
        info.error = error;
        return false;
    }

    info.status = status;
    info.final_url = final_url;

    if (status < 200 || status >= 300)
    {
        // Surface the real reason in the UI instead of a generic failure, and
        // treat it as a clean, non-fatal probe result.
        info.error = http_status_hint(status);
        ORIBUS_LOG_ERROR("probe of %s failed: %s", url.c_str(), info.error.c_str());
        boot_log("[probe] giving up: %s", info.error.c_str());
        return false;
    }

    info.accept_ranges = header_contains_token(headers, "accept-ranges", "bytes");

    // The host already refused a ranged probe, so never trust a range here:
    // downloading as a single stream is the only safe option.
    if (used_plain_get)
    {
        info.accept_ranges = false;
        info.range_verified = false;
    }

    const std::string disposition = header_value(headers, "content-disposition");
    if (!disposition.empty())
        info.filename = filename_from_content_disposition(disposition);
    if (info.filename.empty())
        info.filename = filename_from_url(final_url);

    info.content_type = header_value(headers, "content-type");

    // A 200 + text/html for a .pkg/.zip/... is a login page, a "release not
    // found" page or a private-repo gate. Fail here, before the engine creates
    // the destination file, instead of silently saving a 12 KB HTML page.
    if (is_html_for_binary(info.content_type, info.filename) ||
        is_html_for_binary(info.content_type, final_url))
    {
        info.status = status;
        info.error = html_for_binary_error();
        ORIBUS_LOG_ERROR("probe of %s answered text/html for a binary download: %s",
                         final_url.c_str(), info.error.c_str());
        boot_log("[probe] rejecting HTML for binary: %s", final_url.c_str());
        return false;
    }

    int length_type = 0;
    size_t content_length = 0;
    if (sceHttpGetResponseContentLength(session.req, &length_type, &content_length) == 0 &&
        length_type == ORBIS_HTTP_CONTENTLEN_EXIST)
    {
        info.content_length = static_cast<uint64_t>(content_length);
        info.content_length_known = true;
    }

    // A HEAD response carries no body; when the server ignored HEAD the GET
    // response is a 1 byte range whose Content-Range knows the real size.
    if (!info.content_length_known)
    {
        const std::string content_range = header_value(headers, "content-range");
        if (!content_range.empty())
        {
            bool size_known = false;
            const uint64_t total = content_range_total(content_range, size_known);
            if (size_known)
            {
                info.content_length = total;
                info.content_length_known = true;
            }
        }
    }

    if (status == 206)
        info.range_verified = true;

    // Confirm range support for servers that do not advertise it.
    if (!info.range_verified && !info.accept_ranges && info.content_length_known &&
        info.content_length > kMinRangedSize)
    {
        Session probe_session;
        int probe_status = 0;
        std::string probe_headers;
        std::string probe_url;
        std::string probe_error;

        if (open_request(final_url, false, true, 0, 0, probe_session, probe_status,
                         probe_headers, probe_url, probe_error, auth, nullptr) ==
            OpenRequestResult::Ok)
        {
            if (probe_status == 206)
            {
                info.range_verified = true;
                info.accept_ranges = true;
            }
        }
    }

    session.close();
    return true;
}

bool HttpClient::fetch(const std::string &url,
                       uint64_t range_start,
                       int64_t range_end,
                       const DataSink &on_data,
                       const CancelCheck &cancelled,
                       int *status_out,
                       uint64_t *bytes_out,
                       std::string *error_out,
                       const HttpAuth &auth,
                       bool *range_dropped,
                       std::string *content_type_out,
                       bool *content_length_known_out,
                       uint64_t *content_length_out)
{
    return fetch_with_standby(url, range_start, range_end, on_data, cancelled, status_out,
                              bytes_out, error_out, auth, range_dropped, content_type_out,
                              content_length_known_out, content_length_out, true);
}

bool HttpClient::fetch_with_standby(const std::string &url,
                                    uint64_t range_start,
                                    int64_t range_end,
                                    const DataSink &on_data,
                                    const CancelCheck &cancelled,
                                    int *status_out,
                                    uint64_t *bytes_out,
                                    std::string *error_out,
                                    const HttpAuth &auth,
                                    bool *range_dropped,
                                    std::string *content_type_out,
                                    bool *content_length_known_out,
                                    uint64_t *content_length_out,
                                    bool allow_standby)
{
    if (range_dropped)
        *range_dropped = false;

    int status = 0;
    uint64_t total = 0;
    std::string error;

    const bool ranged = (range_end >= 0) || (range_start > 0);
    const bool expects_partial = ranged && (range_end >= 0 || range_start > 0);

    // One keep-alive connection per worker thread, reused across work-steal
    // bisections and sequential Range requests to the same origin.
    KeepAliveTracker &tracker = thread_connection();

    Session session;
    std::string headers;
    std::string final_url;

    OpenRequestResult opened = OpenRequestResult::Failed;
    for (int attempt = 0; attempt < 2; ++attempt)
    {
        // A standby is only tried on the first attempt: if the adopted idle
        // connection died (the CDN closed it, or it was warmed on another
        // thread), the retry must create a clean connection on this thread
        // instead of burning a second warm socket.
        opened = open_request(url, false, ranged, range_start, range_end, session, status,
                              headers, final_url, error, auth, &tracker,
                              allow_standby && attempt == 0);
        if (opened == OpenRequestResult::Ok)
            break;
        if (opened == OpenRequestResult::Reconnect && attempt == 0)
        {
            session.close();
            continue;
        }
        break;
    }

    const auto drop_connection = [&tracker, &session]() {
        // Reverse order: request, then the keep-alive connection.
        session.close();
        if (tracker.has_connection())
            discard_tracked_connection(tracker);
    };

    if (opened != OpenRequestResult::Ok)
    {
        // A half-created request may leave the cached conn_id unusable.
        drop_connection();
        if (status_out)
            *status_out = 0;
        if (bytes_out)
            *bytes_out = 0;
        if (error_out)
            *error_out = error;
        return false;
    }

    if (status_out)
        *status_out = status;

    // Response metadata for the engine's progress-preservation guard. Read it
    // before any early return: a 200 HTML error page is exactly the case the
    // caller must recognise *without* touching the partial file.
    if (content_type_out)
        *content_type_out = header_value(headers, "content-type");

    if (content_length_known_out || content_length_out)
    {
        bool known = false;
        uint64_t length = 0;

        int length_type = 0;
        size_t response_length = 0;
        if (sceHttpGetResponseContentLength(session.req, &length_type, &response_length) == 0 &&
            length_type == ORBIS_HTTP_CONTENTLEN_EXIST)
        {
            known = true;
            length = static_cast<uint64_t>(response_length);
        }
        else
        {
            const std::string header = header_value(headers, "content-length");
            if (!header.empty())
            {
                char *end = nullptr;
                const unsigned long long parsed = strtoull(header.c_str(), &end, 10);
                if (end != nullptr && *end == '\0')
                {
                    known = true;
                    length = static_cast<uint64_t>(parsed);
                }
            }
        }

        if (content_length_known_out)
            *content_length_known_out = known;
        if (content_length_out)
            *content_length_out = length;
    }

    if (status < 200 || status >= 300)
    {
        // The error body was never consumed; do not hand this conn_id to the
        // next Range request.
        drop_connection();
        char buffer[96];
        snprintf(buffer, sizeof(buffer), "server returned HTTP %d", status);
        if (error_out)
            *error_out = buffer;
        if (bytes_out)
            *bytes_out = 0;
        return false;
    }

    // Same guard as the probe, applied to the response that actually arrived
    // after redirects: a worker must never range-write a login page into the
    // partial file.
    if (is_html_for_binary(header_value(headers, "content-type"), final_url) ||
        is_html_for_binary(header_value(headers, "content-type"), url))
    {
        drop_connection();
        if (error_out)
            *error_out = html_for_binary_error();
        if (bytes_out)
            *bytes_out = 0;
        return false;
    }

    // A range request that came back as 200 means the server ignored it; the
    // caller has to restart from byte zero.
    if (expects_partial && status != 206)
    {
        // The server answered a ranged request with a full body: tell the
        // engine so it can restart the job as a single stream.
        drop_connection();
        if (range_dropped)
            *range_dropped = (status == 200);

        if (error_out)
            *error_out = "server ignored the Range request";
        if (bytes_out)
            *bytes_out = 0;
        return false;
    }

    uint64_t limit = 0;
    bool has_limit = false;
    if (range_end >= 0 && status == 206)
    {
        limit = static_cast<uint64_t>(range_end) - range_start + 1;
        has_limit = true;
    }

    // Deliberately heap-allocated (std::vector), never a stack array: each of the
    // kMaxConnections workers owns one 256 KiB buffer, and a console thread
    // stack is far too small for that. The buffer is the upper bound handed to
    // sceHttpReadData(); a short return is normal and simply produces one more
    // iteration, so partial reads never lose data.
    std::vector<uint8_t> buffer(kReadBufferSize);

    for (;;)
    {
        if (cancelled && cancelled())
        {
            // Unread body bytes would poison a keep-alive socket.
            drop_connection();
            if (error_out)
                *error_out = "cancelled";
            if (bytes_out)
                *bytes_out = total;
            return false;
        }

        uint32_t to_read = static_cast<uint32_t>(buffer.size());
        if (has_limit)
        {
            const uint64_t remaining = limit - total;
            if (remaining == 0)
                break;
            if (remaining < to_read)
                to_read = static_cast<uint32_t>(remaining);
        }

        const int read = sceHttpReadData(session.req, buffer.data(), to_read);
        if (read < 0)
        {
            // Connection death is exactly the case keep-alive must recover
            // from: drop the cached conn_id so the next request re-handshakes
            // cleanly. Other read errors also leave the body unread.
            drop_connection();
            char msg[96];
            snprintf(msg, sizeof(msg), "sceHttpReadData failed (0x%08X)", static_cast<unsigned>(read));
            if (error_out)
                *error_out = msg;
            if (bytes_out)
                *bytes_out = total;
            return false;
        }
        if (read == 0)
        {
            if (http_keepalive_short_read(has_limit, total, limit))
            {
                ORIBUS_LOG_INFO("[keepalive] peer closed a Range early (%llu/%llu); "
                                "reconnecting next request",
                                static_cast<unsigned long long>(total),
                                static_cast<unsigned long long>(limit));
                drop_connection();
            }
            break;
        }

        if (on_data && !on_data(buffer.data(), static_cast<size_t>(read)))
        {
            drop_connection();
            if (error_out)
                *error_out = "sink rejected the data";
            if (bytes_out)
                *bytes_out = total;
            return false;
        }

        total += static_cast<uint64_t>(read);
    }

    if (bytes_out)
        *bytes_out = total;
    if (error_out)
        error_out->clear();

    if (http_keepalive_short_read(has_limit, total, limit))
    {
        drop_connection();
        char buffer_msg[96];
        snprintf(buffer_msg, sizeof(buffer_msg), "short read (%llu of %llu bytes)",
                 static_cast<unsigned long long>(total),
                 static_cast<unsigned long long>(limit));
        if (error_out)
            *error_out = buffer_msg;
        return false;
    }

    // A well-formed response can still announce that it will close the socket.
    // Drop it now instead of discovering it on the next Range request.
    if (contains_ci(header_value(headers, "connection"), "close"))
        drop_connection();

    return true;
}

bool HttpClient::get_text(const std::string &url, std::string &out, size_t max_bytes)
{
    out.clear();
    std::string error;
    int status = 0;

    const DataSink sink = [&out, max_bytes](const uint8_t *data, size_t length) -> bool {
        if (out.size() + length > max_bytes)
            return false;
        out.append(reinterpret_cast<const char *>(data), length);
        return true;
    };

    return fetch(url, 0, -1, sink, CancelCheck(), &status, nullptr, &error);
}

} // namespace oribus
