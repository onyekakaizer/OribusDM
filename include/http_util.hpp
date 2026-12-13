/* OribusDM - PS4 download manager
 * http_util.hpp - pure HTTP response helpers (headers, redirects, filenames).
 *
 * Kept header-only and free of console dependencies so the same code can be
 * exercised by tools/host_test.cpp on macOS/Linux.
 */
#ifndef ORIBUS_HTTP_UTIL_HPP
#define ORIBUS_HTTP_UTIL_HPP

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "oribus.hpp"

namespace oribus {

// Return the value of the first header with the given lowercase name.
inline std::string header_value(const std::string &headers, const std::string &lower_name)
{
    const std::string lowered = to_lower(headers);
    const std::string needle = lower_name + ":";
    size_t pos = 0;

    while ((pos = lowered.find(needle, pos)) != std::string::npos)
    {
        if (pos != 0 && lowered[pos - 1] != '\n')
        {
            pos += needle.size();
            continue;
        }

        size_t value_start = pos + needle.size();
        while (value_start < headers.size() &&
               (headers[value_start] == ' ' || headers[value_start] == '\t'))
            ++value_start;

        size_t value_end = headers.find('\r', value_start);
        if (value_end == std::string::npos)
            value_end = headers.find('\n', value_start);
        if (value_end == std::string::npos)
            value_end = headers.size();

        return trim(headers.substr(value_start, value_end - value_start));
    }
    return std::string();
}

inline bool header_contains_token(const std::string &headers, const std::string &lower_name,
                                  const std::string &token)
{
    return to_lower(header_value(headers, lower_name)).find(to_lower(token)) != std::string::npos;
}

// Parse "Content-Disposition" (RFC 6266 / 5987) into a safe filename.
inline std::string filename_from_content_disposition(const std::string &disposition)
{
    if (disposition.empty())
        return std::string();

    const std::string lowered = to_lower(disposition);

    size_t star = lowered.find("filename*=");
    if (star != std::string::npos)
    {
        std::string value = disposition.substr(star + 10);
        const size_t semicolon = value.find(';');
        if (semicolon != std::string::npos)
            value = value.substr(0, semicolon);
        value = trim(value);

        const size_t quote = value.find("''");
        if (quote != std::string::npos)
            value = value.substr(quote + 2);

        value = sanitize_filename(url_decode(value));
        if (!value.empty() && value != "download.bin")
            return value;
    }

    size_t plain = lowered.find("filename=");
    if (plain != std::string::npos)
    {
        std::string value = disposition.substr(plain + 9);
        const size_t semicolon = value.find(';');
        if (semicolon != std::string::npos)
            value = value.substr(0, semicolon);
        value = trim(value);
        if (value.size() >= 2 && value.front() == '"' && value.back() == '"')
            value = value.substr(1, value.size() - 2);

        value = sanitize_filename(value);
        if (!value.empty() && value != "download.bin")
            return value;
    }

    return std::string();
}

// Resolve a Location header against the URL that produced it.
inline std::string resolve_redirect(const std::string &base_url, const std::string &location)
{
    if (location.empty())
        return std::string();
    if (is_http_url(location))
        return location;

    const size_t scheme_end = base_url.find("://");
    if (scheme_end == std::string::npos)
        return std::string();

    const std::string scheme = base_url.substr(0, scheme_end + 3);
    const std::string rest = base_url.substr(scheme_end + 3);

    if (starts_with(location, "//"))
    {
        // "https://" -> "https:" + "//cdn..."
        const std::string bare_scheme = scheme.substr(0, scheme.size() - 2);
        return bare_scheme + location;
    }

    if (location[0] == '/')
    {
        const size_t slash = rest.find('/');
        const std::string host = slash == std::string::npos ? rest : rest.substr(0, slash);
        return scheme + host + location;
    }

    std::string path = rest;
    const size_t query = path.find_first_of("?#");
    if (query != std::string::npos)
        path = path.substr(0, query);

    const size_t last_slash = path.find_last_of('/');
    const std::string dir = (last_slash == std::string::npos) ? path + "/" : path.substr(0, last_slash + 1);

    return scheme + dir + location;
}

// Extract the total size from "Content-Range: bytes 0-0/12345".
inline uint64_t content_range_total(const std::string &content_range, bool &known)
{
    known = false;
    const size_t slash = content_range.find('/');
    if (slash == std::string::npos)
        return 0;

    const std::string total = trim(content_range.substr(slash + 1));
    if (total.empty() || total == "*")
        return 0;

    char *end = nullptr;
    const unsigned long long parsed = strtoull(total.c_str(), &end, 10);
    if (end == nullptr || *end != '\0' || parsed == 0)
        return 0;

    known = true;
    return static_cast<uint64_t>(parsed);
}

// ---------------------------------------------------------------------------
// URL hardening for Sony's libSceHttp
// ---------------------------------------------------------------------------
inline bool is_hex_digit(char c)
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

// Percent-encode one byte as %XX.
inline std::string encode_byte(unsigned char value)
{
    char buffer[8];
    snprintf(buffer, sizeof(buffer), "%%%02X", static_cast<unsigned>(value));
    return std::string(buffer);
}

// libSceHttp parses the URL with an IPv6-aware tokeniser: a raw '[' in the path
// is read as the start of a bracketed host literal and dereferences a null
// pointer, which is an instant CE-34878-0 in sceHttpCreateConnectionWithURL().
// This normalises the path/query/fragment while leaving the scheme, authority,
// port and every existing %XX escape untouched, so the request that reaches the
// firmware is always well formed.
inline std::string sanitize_url_for_scehttp(const std::string &url)
{
    if (url.empty())
        return url;

    const size_t scheme_end = url.find("://");
    const size_t authority_start = (scheme_end == std::string::npos) ? 0 : scheme_end + 3;

    size_t authority_end = url.find_first_of("/?#", authority_start);
    if (authority_end == std::string::npos)
        authority_end = url.size();

    std::string out;
    out.reserve(url.size() + 24);

    // scheme://[userinfo@]host[:port] is copied verbatim: bracketed IPv6
    // literals legitimately live here and must not be escaped.
    out.append(url, 0, authority_end);

    for (size_t i = authority_end; i < url.size(); ++i)
    {
        const unsigned char c = static_cast<unsigned char>(url[i]);

        if (c == '%')
        {
            if (i + 2 < url.size() && is_hex_digit(url[i + 1]) && is_hex_digit(url[i + 2]))
            {
                out.append(url, i, 3);   // keep an existing escape exactly as is
                i += 2;
            }
            else
            {
                out += "%25";            // stray '%' would desynchronise the parser
            }
            continue;
        }

        switch (c)
        {
        case '[':  out += "%5B"; break;
        case ']':  out += "%5D"; break;
        case ' ':  out += "%20"; break;
        case '{':  out += "%7B"; break;
        case '}':  out += "%7D"; break;
        case '|':  out += "%7C"; break;
        case '^':  out += "%5E"; break;
        case '`':  out += "%60"; break;
        case '"':  out += "%22"; break;
        case '<':  out += "%3C"; break;
        case '>':  out += "%3E"; break;
        case '\\': out += "%5C"; break;
        default:
            if (c < 0x20 || c == 0x7f)
                out += encode_byte(c);
            else
                out += static_cast<char>(c);
            break;
        }
    }

    return out;
}

// ---------------------------------------------------------------------------
// HEAD probing policy
// ---------------------------------------------------------------------------
// Many file hosts answer HEAD with an auth/permission error while serving GET
// normally, so these statuses must trigger a ranged GET probe instead of being
// reported as a hard failure.
inline bool head_status_requires_get_fallback(int status)
{
    return status == 400 || status == 401 || status == 403 || status == 405 || status == 501;
}

// A ranged GET probe carries "Range: bytes=0-0"; some hosts answer it with 416
// (or an auth error) even though a normal GET works.
inline bool ranged_probe_requires_plain_get(int status)
{
    return status == 400 || status == 401 || status == 403 || status == 416;
}

// Well-known libSceHttp error codes. 0x80431073 is what GitHub Releases hits
// when the 302 to objects.githubusercontent.com carries more response headers
// than the library's default ~4 KiB buffer.
constexpr uint32_t kSceHttpErrorTooLargeResponseHeader = 0x80431073u;

inline bool is_header_too_large_error(int32_t rc)
{
    return static_cast<uint32_t>(rc) == kSceHttpErrorTooLargeResponseHeader;
}

// Decodes an SCE return code into text suitable for the dashboard / logs.
inline std::string sce_error_text(int32_t rc)
{
    if (is_header_too_large_error(rc))
        return "HTTP response headers too large (0x80431073)";

    char buffer[64];
    snprintf(buffer, sizeof(buffer), "SCE error 0x%08X", static_cast<unsigned>(rc));
    return buffer;
}

// Human-readable failure text for the UI / job error field.
inline std::string http_status_hint(int status)
{
    switch (status)
    {
    case 401:
        return "HTTP 401 Unauthorized - the link expired or needs a login token";
    case 403:
        return "HTTP 403 Forbidden - the host rejected this client";
    case 404:
        return "HTTP 404 Not Found - the file is gone";
    case 405:
        return "HTTP 405 Method Not Allowed";
    case 416:
        return "HTTP 416 Range Not Satisfiable";
    case 429:
        return "HTTP 429 Too Many Requests - rate limited";
    case 500:
        return "HTTP 500 Internal Server Error";
    case 502:
    case 503:
    case 504:
        return "HTTP " + std::to_string(status) + " - the CDN is unavailable";
    default:
        if (status >= 300 && status < 400)
            return "HTTP " + std::to_string(status) + " - redirect without a usable Location";
        return "HTTP " + std::to_string(status);
    }
}

// Minimal JSON string reader for the paste API: finds "key", then a quoted
// value, and unescapes the standard sequences (including \uXXXX BMP).
inline std::string extract_json_string(const std::string &body, const std::string &key)
{
    const std::string needle = "\"" + key + "\"";
    size_t pos = body.find(needle);
    if (pos == std::string::npos)
        return std::string();

    pos += needle.size();
    while (pos < body.size() && (body[pos] == ' ' || body[pos] == '\t' || body[pos] == '\n' || body[pos] == '\r'))
        ++pos;

    if (pos >= body.size() || body[pos] != ':')
        return std::string();
    ++pos;

    while (pos < body.size() && (body[pos] == ' ' || body[pos] == '\t' || body[pos] == '\n' || body[pos] == '\r'))
        ++pos;

    if (pos >= body.size() || body[pos] != '"')
        return std::string();
    ++pos;

    std::string out;
    while (pos < body.size())
    {
        const char c = body[pos++];
        if (c == '"')
            break;

        if (c == '\\' && pos < body.size())
        {
            const char escape = body[pos++];
            switch (escape)
            {
            case 'n': out.push_back('\n'); break;
            case 'r': out.push_back('\r'); break;
            case 't': out.push_back('\t'); break;
            case 'b': out.push_back('\b'); break;
            case 'f': out.push_back('\f'); break;
            case '/': out.push_back('/'); break;
            case '\\': out.push_back('\\'); break;
            case '"': out.push_back('"'); break;
            case 'u':
            {
                if (pos + 4 > body.size())
                    break;
                unsigned code = 0;
                for (int i = 0; i < 4; ++i)
                {
                    const char h = body[pos + static_cast<size_t>(i)];
                    code <<= 4;
                    if (h >= '0' && h <= '9') code |= static_cast<unsigned>(h - '0');
                    else if (h >= 'a' && h <= 'f') code |= static_cast<unsigned>(h - 'a' + 10);
                    else if (h >= 'A' && h <= 'F') code |= static_cast<unsigned>(h - 'A' + 10);
                }
                pos += 4;
                if (code < 0x80)
                {
                    out.push_back(static_cast<char>(code));
                }
                else if (code < 0x800)
                {
                    out.push_back(static_cast<char>(0xC0 | (code >> 6)));
                    out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
                }
                else
                {
                    out.push_back(static_cast<char>(0xE0 | (code >> 12)));
                    out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
                    out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
                }
                break;
            }
            default:
                out.push_back(escape);
                break;
            }
            continue;
        }

        out.push_back(c);
    }

    return trim(out);
}

// Read an integer JSON field (used by the /api/refresh body).
inline long long extract_json_number(const std::string &body, const std::string &key,
                                     long long fallback = -1)
{
    const std::string needle = "\"" + key + "\"";
    size_t pos = body.find(needle);
    if (pos == std::string::npos)
        return fallback;

    pos += needle.size();
    while (pos < body.size() && (body[pos] == ' ' || body[pos] == '\t' || body[pos] == '\n' || body[pos] == '\r'))
        ++pos;
    if (pos >= body.size() || body[pos] != ':')
        return fallback;
    ++pos;
    while (pos < body.size() && (body[pos] == ' ' || body[pos] == '\t' || body[pos] == '\n' || body[pos] == '\r'))
        ++pos;

    char *end = nullptr;
    const long long value = strtoll(body.c_str() + pos, &end, 10);
    if (end == body.c_str() + pos)
        return fallback;

    return value;
}

// Read a boolean JSON field ("cancel": true). Returns `fallback` when absent.
inline bool extract_json_bool(const std::string &body, const std::string &key,
                              bool fallback = false)
{
    const std::string needle = "\"" + key + "\"";
    size_t pos = body.find(needle);
    if (pos == std::string::npos)
        return fallback;

    pos = body.find(':', pos + needle.size());
    if (pos == std::string::npos)
        return fallback;

    ++pos;
    while (pos < body.size() &&
           (body[pos] == ' ' || body[pos] == '\t' || body[pos] == '\n' || body[pos] == '\r'))
        ++pos;

    if (body.compare(pos, 4, "true") == 0)
        return true;
    if (body.compare(pos, 5, "false") == 0)
        return false;
    return fallback;
}

// Extract every http(s) URL from a request body. Handles JSON payloads,
// urlencoded forms (split on '&' before decoding) and plain text pastes.
inline std::vector<std::string> extract_http_urls(const std::string &body)
{
    std::vector<std::string> urls;

    // Form bodies separate fields with '&'; literal ampersands are %26 by then.
    std::vector<std::string> fields;
    const bool looks_like_form = body.find("url=") != std::string::npos ||
                                 body.find("%3A") != std::string::npos ||
                                 body.find("%3a") != std::string::npos;
    fields = looks_like_form ? split(body, '&') : std::vector<std::string>{body};

    for (const std::string &field : fields)
    {
        std::string text = url_decode(field);

        // Undo HTML entities that show up when links are copied out of a page.
        size_t entity = 0;
        while ((entity = text.find("&amp;", entity)) != std::string::npos)
            text.replace(entity, 5, "&");

        size_t pos = 0;
        while (pos < text.size())
        {
            const size_t http = text.find("http", pos);
            if (http == std::string::npos)
                break;

            const bool https = text.compare(http, 8, "https://") == 0;
            const bool http_plain = text.compare(http, 7, "http://") == 0;
            if (!https && !http_plain)
            {
                pos = http + 4;
                continue;
            }

            size_t end = http;
            while (end < text.size())
            {
                const char c = text[end];
                if (c == '"' || c == '\'' || c == ' ' || c == '\t' || c == '\r' || c == '\n' ||
                    c == '<' || c == '>' || c == '\\' || c == ')' || c == ']' || c == '}' ||
                    c == ',' || c == ';' || c == '|')
                    break;
                ++end;
            }

            std::string url = text.substr(http, end - http);

            // Trim trailing punctuation that belongs to prose rather than the URL.
            while (!url.empty())
            {
                const char last = url.back();
                if (last == '.' || last == ',' || last == ';' || last == ':' || last == '!' ||
                    last == '?' || last == ')')
                    url.pop_back();
                else
                    break;
            }

            if (is_http_url(url) && url.size() > 10)
                urls.push_back(url);

            pos = end > http ? end : http + 4;
        }
    }

    return urls;
}

inline bool is_redirect_status(int status)
{
    return status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
}

// ---------------------------------------------------------------------------
// Redirect chain resolution
// ---------------------------------------------------------------------------
// One recorded hop: the status a server answered with and its Location header.
// The live resolver (http_client.cpp) and the host tests share these rules, so
// the hop limit and cross-host handling cannot silently drift apart.
struct RedirectHop
{
    int status = 0;
    std::string location;
};

// Resolve one hop against the URL that produced it. Returns "" when the status
// is not a redirect or the Location header is empty/unusable.
inline std::string next_redirect_url(const std::string &current, int status,
                                     const std::string &location)
{
    if (!is_redirect_status(status) || location.empty())
        return std::string();
    return resolve_redirect(current, location);
}

// Walk a recorded chain of redirects. `max_hops` redirects are followed; the
// next one fails with "too many redirects" (5 covers GitHub Releases, which
// uses a single 302 to objects.githubusercontent.com, and every shortener).
inline bool resolve_redirect_chain(const std::string &url,
                                   const std::vector<RedirectHop> &hops,
                                   size_t max_hops,
                                   std::string &final_url,
                                   std::string &error)
{
    final_url = url;
    error.clear();

    size_t followed = 0;
    for (const RedirectHop &hop : hops)
    {
        if (!is_redirect_status(hop.status))
        {
            error = "HTTP " + std::to_string(hop.status) + " is not a redirect";
            return false;
        }

        const std::string next = next_redirect_url(final_url, hop.status, hop.location);
        if (next.empty())
        {
            error = "redirect without a usable Location";
            return false;
        }

        if (followed >= max_hops)
        {
            error = "too many redirects";
            return false;
        }

        ++followed;
        final_url = next;
    }

    return true;
}

// ---------------------------------------------------------------------------
// HTML-for-binary guard
// ---------------------------------------------------------------------------
// Binary package/archive extensions OribusDM is meant to download. A text/html
// response for one of these is a login page, a "release not found" page or a
// private-repo gate, never the payload: saving it would leave a 12 KB .pkg on
// disk that looks like a successful download.
inline bool is_binary_download_name(const std::string &name_or_url)
{
    static const char *const kExtensions[] = {".pkg", ".zip", ".bin", ".iso", ".rar", ".7z"};

    const std::string path = strip_url_query(name_or_url);
    for (const char *extension : kExtensions)
    {
        if (ends_with_ci(path, extension))
            return true;
    }
    return false;
}

constexpr const char *kHtmlForBinaryError =
    "Received HTML page instead of file (check URL or private repo auth)";

inline bool is_html_for_binary(const std::string &content_type,
                               const std::string &name_or_url)
{
    if (content_type.empty())
        return false;

    const std::string lowered = to_lower(content_type);
    const bool html = lowered.find("text/html") != std::string::npos ||
                      lowered.find("application/xhtml") != std::string::npos;
    return html && is_binary_download_name(name_or_url);
}

inline std::string html_for_binary_error()
{
    return std::string(kHtmlForBinaryError);
}

} // namespace oribus

#endif // ORIBUS_HTTP_UTIL_HPP
