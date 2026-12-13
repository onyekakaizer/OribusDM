/* OribusDM - PS4 download manager
 * http_client.hpp - thin, thread-safe HTTP/HTTPS client over the console's
 *                   native libSceHttp / libSceSsl stack.
 *
 * The PS4 ships a complete HTTP client with TLS support in firmware; using it
 * keeps OribusDM free of cross-compiled third-party libraries while still
 * supporting every https:// link (Sony's trust store handles the CA chain).
 */
#ifndef ORIBUS_HTTP_CLIENT_HPP
#define ORIBUS_HTTP_CLIENT_HPP

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>

namespace oribus {

// Redirect hops followed on the probe and on every ranged request. v1.0.32
// keeps the same five-hop ceiling for Range requests so a refreshed CDN edge
// redirect works seamlessly on all 24 workers.
constexpr int kHttpMaxRedirects = 5;

// Result of a HEAD (or probing GET) request.
struct UrlInfo
{
    int status = 0;                  // HTTP status code, 0 = transport failure
    uint64_t content_length = 0;
    bool content_length_known = false;
    bool accept_ranges = false;      // server advertises "Accept-Ranges: bytes"
    bool range_verified = false;     // a real "Range: bytes=0-0" probe returned 206
    std::string filename;            // from Content-Disposition, else from URL
    std::string content_type;
    std::string final_url;           // URL after redirects
    std::string error;               // human readable error when status == 0
};

// Optional per-job HTTP headers. Real-world file hosts gate on the browser
// session: the same URL answers 401 without the Referer and Cookie that the
// download page used.
struct HttpAuth
{
    std::string referer;
    std::string cookie;

    bool empty() const { return referer.empty() && cookie.empty(); }
};

using DataSink = std::function<bool(const uint8_t *data, size_t length)>;
using CancelCheck = std::function<bool()>;

class HttpClient
{
public:
    // Initialise libSceNet / libSceSsl / libSceHttp. Idempotent, thread-safe.
    static bool init();
    static void shutdown();
    static bool ready();

    // Query size / range support / filename without downloading the payload.
    // HEAD is tried first, then a ranged GET, then a plain GET without Range.
    static bool probe(const std::string &url, UrlInfo &info,
                      const HttpAuth &auth = HttpAuth());

    // Stream a byte range into on_data. range_end < 0 means "to end of file".
    // The optional metadata outputs describe the response that was opened, so a
    // caller that owns saved progress can tell a real continuation from an
    // expired-link HTML page or a different payload.
    static bool fetch(const std::string &url,
                      uint64_t range_start,
                      int64_t range_end,
                      const DataSink &on_data,
                      const CancelCheck &cancelled,
                      int *status_out,
                      uint64_t *bytes_out,
                      std::string *error_out,
                      const HttpAuth &auth = HttpAuth(),
                      bool *range_dropped = nullptr,
                      std::string *content_type_out = nullptr,
                      bool *content_length_known_out = nullptr,
                      uint64_t *content_length_out = nullptr);

    // Download a small document (used by the ZIP / link helpers) into memory.
    static bool get_text(const std::string &url, std::string &out, size_t max_bytes = 64 * 1024);

    // v1.0.23: each worker thread keeps one HTTP/1.1 keep-alive connection
    // between sequential Range requests. Call this from the worker thread
    // before it exits so the conn_id is returned to the libSceHttp pool.
    static void release_thread_connection();

    // v1.0.30 warm standby pool.
    //
    // prewarm_standby() opens up to `count` TLS connections for `url` (a 1-byte
    // ranged GET each) and parks the resulting keep-alive conn_ids in a
    // process-wide pool. A worker thread that starts a request with no cached
    // connection adopts one of them instead of paying the 150-400 ms
    // TCP/TLS handshake, which is what removes the mid-download and tail speed
    // drop when a throttled CDN edge is rotated out.
    //
    // Must run on a dedicated thread: the per-thread keep-alive tracker is used
    // and then released. Returns the number of connections warmed.
    static int prewarm_standby(const std::string &url, const HttpAuth &auth,
                               int count, const CancelCheck &cancelled = CancelCheck());

    // Number of fresh warm sockets currently parked for `url`. Stale entries
    // are deleted as a side effect. Used by the engine's top-up loop.
    static int standby_available(const std::string &url);

    // Delete every pooled standby handle (job end / shutdown).
    static void clear_standby_connections();

    // Drop this worker thread's cached keep-alive connection *now*, so the next
    // request re-handshakes. Called by a worker after the monitor rotated its
    // stream out; never called from another thread while the socket is in use.
    static void discard_thread_connection();

    // v1.0.32: switch the libSceHttp template between the normal 60 s receive
    // timeout and the 800 ms stall timeout used while a download is streaming.
    // A silent CDN packet stall then fails the read in under a second and the
    // worker falls over to a warm standby instead of blocking a slot.
    static void set_streaming_stall_timeout(bool streaming);

private:
    static bool fetch_with_standby(const std::string &url,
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
                                   bool allow_standby);
};

} // namespace oribus

#endif // ORIBUS_HTTP_CLIENT_HPP
