/* OribusDM - PS4 download manager
 * log_tail.hpp - tail of /data/pkg/oribusdm.log for GET /api/log.
 *
 * The web dashboard on :8080 exposes the application log as a one-click
 * viewer ("View" next to oribusdm.log in SAVED FILES). The console writes a few
 * hundred KB per long session, so the endpoint serves at most the last 64 KiB:
 * enough for a crash/redirect/storage diagnosis without shovelling a multi-
 * megabyte log over the LAN on every refresh.
 *
 * Header-only POSIX so the tailing and the 64 KiB cap are unit tested on a
 * workstation.
 */
#ifndef ORIBUS_LOG_TAIL_HPP
#define ORIBUS_LOG_TAIL_HPP

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include <fcntl.h>
#include <unistd.h>

namespace oribus {

constexpr const char *kLogEndpointPath = "/api/log";
constexpr const char *kLogContentType = "text/plain; charset=utf-8";
constexpr size_t kLogTailMaxBytes = 64 * 1024;

// Last `max_bytes` of `data` (whole string when it already fits). Never splits
// the string, and an empty input stays empty.
inline std::string tail_bytes(const std::string &data, size_t max_bytes)
{
    if (max_bytes == 0)
        return std::string();
    if (data.size() <= max_bytes)
        return data;
    return data.substr(data.size() - max_bytes);
}

// Read the last `max_bytes` of a file. Returns false when the file cannot be
// opened/read (missing log, permission denied); `out` is then empty.
inline bool read_log_tail(const std::string &path, size_t max_bytes, std::string &out)
{
    out.clear();
    if (max_bytes == 0)
        return false;

    const int fd = open(path.c_str(), O_RDONLY);
    if (fd < 0)
        return false;

    const off_t end = lseek(fd, 0, SEEK_END);
    if (end < 0)
    {
        close(fd);
        return false;
    }

    const uint64_t size = static_cast<uint64_t>(end);
    const uint64_t want = size < static_cast<uint64_t>(max_bytes)
                              ? size
                              : static_cast<uint64_t>(max_bytes);
    if (want == 0)
    {
        close(fd);
        return true;   // empty log: readable but has nothing to show
    }

    if (lseek(fd, static_cast<off_t>(size - want), SEEK_SET) < 0)
    {
        close(fd);
        return false;
    }

    std::vector<char> buffer(static_cast<size_t>(want));
    size_t total = 0;
    while (total < buffer.size())
    {
        const ssize_t rc = read(fd, buffer.data() + total, buffer.size() - total);
        if (rc < 0)
        {
            close(fd);
            out.clear();
            return false;
        }
        if (rc == 0)
            break;
        total += static_cast<size_t>(rc);
    }

    close(fd);
    out.assign(buffer.data(), total);
    return true;
}

// Body served by GET /api/log. A missing log is not an error page: the viewer
// shows a readable note instead of a 404.
inline std::string log_tail_body(const std::string &path, size_t max_bytes = kLogTailMaxBytes)
{
    std::string out;
    if (!read_log_tail(path, max_bytes, out))
        return "oribusdm.log is not available yet (" + path + ")\n";

    if (out.empty())
        return "oribusdm.log is empty (" + path + ")\n";

    return out;
}

} // namespace oribus

#endif // ORIBUS_LOG_TAIL_HPP
