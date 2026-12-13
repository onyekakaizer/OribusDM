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
};

} // namespace oribus

#endif // ORIBUS_HTTP_CLIENT_HPP
