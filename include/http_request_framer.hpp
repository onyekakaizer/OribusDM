/* OribusDM - PS4 download manager
 * http_request_framer.hpp - reassemble one HTTP/1.1 request from packets.
 *
 * Desktop browsers routinely send the request line and headers in the first TCP
 * segment and the JSON body in a second one. Reading a single recv() and parsing
 * immediately therefore yields an empty body (and a queue that never fills).
 * This framer accumulates bytes until the header terminator *and* every
 * Content-Length body byte have arrived.
 */
#ifndef ORIBUS_HTTP_REQUEST_FRAMER_HPP
#define ORIBUS_HTTP_REQUEST_FRAMER_HPP

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string>

#include "oribus.hpp"

namespace oribus {

class RequestFramer
{
public:
    // Default cap on a single request (headers + body). The web server raises
    // it for the binary stream-push relay, whose chunks are up to 1 MiB.
    static constexpr size_t kMaxRequestBytes = 32 * 1024;

    explicit RequestFramer(size_t max_bytes = kMaxRequestBytes)
        : max_bytes_(max_bytes == 0 ? kMaxRequestBytes : max_bytes)
    {
    }

    size_t max_bytes() const { return max_bytes_; }

    // Append received bytes. Returns false when the request exceeds the cap.
    bool append(const char *data, size_t length)
    {
        if (data == nullptr || length == 0)
            return true;

        if (buffer_.size() + length > max_bytes_)
        {
            oversized_ = true;
            return false;
        }

        buffer_.append(data, length);
        parse_headers();
        return true;
    }

    bool headers_complete() const { return header_end_ != std::string::npos; }

    bool complete() const
    {
        if (!headers_complete())
            return false;
        return buffer_.size() >= header_end_ + 4 + content_length_;
    }

    size_t content_length() const { return content_length_; }
    size_t header_end() const { return header_end_; }
    bool oversized() const { return oversized_; }
    const std::string &data() const { return buffer_; }

    void reset()
    {
        buffer_.clear();
        header_end_ = std::string::npos;
        content_length_ = 0;
        parsed_ = false;
        oversized_ = false;
    }

    // Total bytes a complete request needs (headers + body); 0 before headers.
    size_t expected_total() const
    {
        if (!headers_complete())
            return 0;
        return header_end_ + 4 + content_length_;
    }

private:
    void parse_headers()
    {
        if (parsed_)
            return;

        header_end_ = buffer_.find("\r\n\r\n");
        if (header_end_ == std::string::npos)
            return;

        parsed_ = true;

        // Case-insensitive "content-length:" lookup inside the header block.
        const std::string lowered = to_lower(buffer_.substr(0, header_end_));
        const size_t pos = lowered.find("content-length:");
        if (pos == std::string::npos)
            return;

        const size_t value_start = pos + 15;
        content_length_ = static_cast<size_t>(strtoull(buffer_.c_str() + value_start, nullptr, 10));
        if (content_length_ > max_bytes_)
            content_length_ = max_bytes_;
    }

    std::string buffer_;
    size_t max_bytes_ = kMaxRequestBytes;
    size_t header_end_ = std::string::npos;
    size_t content_length_ = 0;
    bool parsed_ = false;
    bool oversized_ = false;
};

} // namespace oribus

#endif // ORIBUS_HTTP_REQUEST_FRAMER_HPP
