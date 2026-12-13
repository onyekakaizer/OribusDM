/* OribusDM - PS4 download manager
 * stream_bridge.hpp - browser-fed range relay for direct PKG installation.
 *
 * The console's package installer (BGFT/ShellCore) downloads a PKG over HTTP,
 * so the browser's local File never has to be copied to /data/pkg: the console
 * registers http://127.0.0.1:8080/stream/<id>/<file>.pkg with BGFT, BGFT opens
 * a Range request against this server, and the server asks the browser tab that
 * owns the File for exactly those bytes:
 *
 *   BGFT   GET /stream/<id>/<file>.pkg   Range: bytes=start-end
 *   server  -> GET  /api/stream-pull/<id>      (hands out a <=1 MiB chunk)
 *   browser -> POST /api/stream-push/<id>      (file.slice(start, end + 1))
 *   server  -> write() into the BGFT socket      (no disk copy)
 *
 * This header owns the session state machine, range parsing and the exact
 * pull/push bookkeeping. It performs no socket or console I/O, so the handoff
 * can be unit tested end to end on a workstation.
 *
 * The Save fallback (BGFT unavailable) uses the same pull/push protocol but the
 * sink writes the pushed bytes to /data/pkg/<file>.pkg instead of a socket.
 */
#ifndef ORIBUS_STREAM_BRIDGE_HPP
#define ORIBUS_STREAM_BRIDGE_HPP

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "oribus.hpp"

#if defined(ORIBUS_HOST_BUILD)
#include <unistd.h>
#else
#include <orbis/libkernel.h>
#endif

namespace oribus {

constexpr size_t kStreamHeaderBytes = 4096;             // browser uploads this much
constexpr size_t kStreamChunkBytes = 1024 * 1024;       // one pull/push <= 1 MiB
constexpr size_t kStreamSessionJsonMax = 24 * 1024;     // header_b64 request body
constexpr uint32_t kStreamChunkTimeoutMs = 30000;       // browser must answer within 30 s
constexpr size_t kStreamMaxSessions = 8;
constexpr const char *kStreamContentType = "application/octet-stream";

enum class StreamMode
{
    Install = 0,   // BGFT is streaming into /user/app
    Save = 1,      // fallback: write the bytes to /data/pkg
};

enum class StreamState
{
    Waiting = 0,       // session created, waiting for the console/browser
    Transferring,
    Promoting,          // all bytes delivered; PS4 is installing/promoting
    Installed,
    Saved,              // fallback path finished writing /data/pkg
    Error,
};

inline const char *stream_mode_name(StreamMode mode)
{
    return mode == StreamMode::Install ? "install" : "save";
}

inline const char *stream_state_name(StreamState state)
{
    switch (state)
    {
    case StreamState::Waiting:      return "waiting";
    case StreamState::Transferring: return "transferring";
    case StreamState::Promoting:    return "promoting";
    case StreamState::Installed:    return "installed";
    case StreamState::Saved:        return "saved";
    case StreamState::Error:        return "error";
    }
    return "unknown";
}

inline bool stream_state_is_terminal(StreamState state)
{
    return state == StreamState::Installed || state == StreamState::Saved ||
           state == StreamState::Error;
}

inline void stream_sleep_ms(uint32_t milliseconds)
{
#if defined(ORIBUS_HOST_BUILD)
    usleep(static_cast<useconds_t>(milliseconds) * 1000);
#else
    sceKernelUsleep(milliseconds * 1000);
#endif
}

// ---------------------------------------------------------------------------
// URL / filename helpers
// ---------------------------------------------------------------------------
inline bool stream_ends_with_pkg(const std::string &name)
{
    if (name.size() < 4)
        return false;
    const std::string tail = name.substr(name.size() - 4);
    return (tail[0] == '.') && (tail[1] == 'p' || tail[1] == 'P') &&
           (tail[2] == 'k' || tail[2] == 'K') && (tail[3] == 'g' || tail[3] == 'G');
}

// "/stream/<id>/<filename>[?query]" -> id + filename.
inline bool parse_stream_target(const std::string &target, std::string &id,
                                std::string &filename)
{
    id.clear();
    filename.clear();

    const std::string prefix = "/stream/";
    if (target.compare(0, prefix.size(), prefix) != 0)
        return false;

    const size_t slash = target.find('/', prefix.size());
    if (slash == std::string::npos)
        return false;

    id = target.substr(prefix.size(), slash - prefix.size());
    filename = target.substr(slash + 1);

    const size_t query = filename.find_first_of("?#");
    if (query != std::string::npos)
        filename.resize(query);

    if (id.empty() || filename.empty() || id.find('/') != std::string::npos)
        return false;
    return true;
}

// Session ids are opaque, URL-safe and unique per process run.
inline std::string make_stream_id(uint64_t seed_ms, uint32_t counter)
{
    char buffer[32];
    std::snprintf(buffer, sizeof(buffer), "s%08llx%08x",
                  static_cast<unsigned long long>(seed_ms & 0xffffffffULL),
                  static_cast<unsigned>(counter));
    return buffer;
}

// Extract one query-string parameter from a raw request target.
inline std::string query_parameter(const std::string &target, const std::string &key)
{
    const size_t question = target.find('?');
    if (question == std::string::npos)
        return std::string();

    size_t pos = question + 1;
    while (pos <= target.size())
    {
        const size_t end = target.find('&', pos);
        const std::string field = target.substr(pos, end == std::string::npos
                                                         ? std::string::npos
                                                         : end - pos);
        const size_t equals = field.find('=');
        if (equals != std::string::npos && field.substr(0, equals) == key)
            return field.substr(equals + 1);
        if (end == std::string::npos)
            break;
        pos = end + 1;
    }
    return std::string();
}

// Parse "Range: bytes=start-end" / "bytes=start-" / "bytes=-suffix".
// Returns false when the header is malformed or starts past EOF (HTTP 416).
// `partial` is false only when no Range header was supplied at all.
inline bool parse_byte_range(const std::string &header, uint64_t size,
                             uint64_t &start, uint64_t &end, bool &partial)
{
    start = 0;
    end = size > 0 ? size - 1 : 0;
    partial = false;

    if (size == 0)
        return false;
    if (header.empty())
        return true;

    std::string value = header;
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t'))
        value.erase(value.begin());

    if (value.size() < 6)
        return false;
    if (!(value[0] == 'b' || value[0] == 'B') || !(value[1] == 'y' || value[1] == 'Y') ||
        !(value[2] == 't' || value[2] == 'T') || !(value[3] == 'e' || value[3] == 'E') ||
        !(value[4] == 's' || value[4] == 'S') || value[5] != '=')
        return false;

    value = value.substr(6);
    const size_t comma = value.find(',');
    if (comma != std::string::npos)
        value = value.substr(0, comma);

    const size_t dash = value.find('-');
    if (dash == std::string::npos)
        return false;

    const std::string first = value.substr(0, dash);
    const std::string last = value.substr(dash + 1);

    auto parse_number = [](const std::string &text, uint64_t &out) -> bool {
        if (text.empty())
            return false;
        uint64_t result = 0;
        for (char c : text)
        {
            if (c < '0' || c > '9')
                return false;
            if (result > (UINT64_MAX - static_cast<uint64_t>(c - '0')) / 10)
                return false;
            result = result * 10 + static_cast<uint64_t>(c - '0');
        }
        out = result;
        return true;
    };

    uint64_t first_value = 0;
    uint64_t last_value = 0;

    if (first.empty())
    {
        // "bytes=-500": the last 500 bytes.
        if (!parse_number(last, last_value) || last_value == 0)
            return false;
        if (last_value > size)
            last_value = size;
        start = size - last_value;
        end = size - 1;
    }
    else
    {
        if (!parse_number(first, first_value))
            return false;
        if (first_value >= size)
            return false;
        start = first_value;
        end = size - 1;

        if (!last.empty())
        {
            if (!parse_number(last, last_value))
                return false;
            if (last_value < start)
                return false;
            end = std::min(last_value, size - 1);
        }
    }

    partial = true;
    return true;
}

inline std::string content_range_header(uint64_t start, uint64_t end, uint64_t size)
{
    char buffer[96];
    std::snprintf(buffer, sizeof(buffer), "bytes %llu-%llu/%llu",
                  static_cast<unsigned long long>(start),
                  static_cast<unsigned long long>(end),
                  static_cast<unsigned long long>(size));
    return buffer;
}

// HEAD /stream/<id>/<file>.pkg: what BGFT/ShellCore sees before it ranges.
inline std::string stream_head_headers(uint64_t size)
{
    char header[320];
    std::snprintf(header, sizeof(header),
                  "HTTP/1.1 200 OK\r\n"
                  "Content-Type: %s\r\n"
                  "Accept-Ranges: bytes\r\n"
                  "Content-Length: %llu\r\n"
                  "Cache-Control: no-store\r\n"
                  "Connection: close\r\n"
                  "\r\n",
                  kStreamContentType, static_cast<unsigned long long>(size));
    return header;
}

// GET /stream/<id>/<file>.pkg response line + headers (no body).
inline std::string stream_get_headers(uint64_t start, uint64_t end, uint64_t size,
                                      bool partial)
{
    const uint64_t length = end >= start ? end - start + 1 : 0;

    std::string header = "HTTP/1.1 ";
    header += partial ? "206 Partial Content" : "200 OK";
    header += "\r\nContent-Type: ";
    header += kStreamContentType;
    header += "\r\nAccept-Ranges: bytes\r\n";

    if (partial)
        header += "Content-Range: " + content_range_header(start, end, size) + "\r\n";

    char length_header[64];
    std::snprintf(length_header, sizeof(length_header), "Content-Length: %llu\r\n",
                  static_cast<unsigned long long>(length));
    header += length_header;
    header += "Cache-Control: no-store\r\nConnection: close\r\n\r\n";
    return header;
}

// ---------------------------------------------------------------------------
// Fallback policy
// ---------------------------------------------------------------------------
inline std::string stream_install_unavailable_message(const std::string &reason,
                                                      const std::string &save_path)
{
    std::string message = "PS4 package installer unavailable";
    if (!reason.empty())
        message += " (" + reason + ")";
    message += "; saving to " + save_path + " instead";
    return message;
}

// Choose a /data/pkg path that does not clobber an existing file. `exists` is a
// predicate so the choice can be unit tested without touching the filesystem.
inline std::string stream_fallback_path(const std::string &dir,
                                        const std::string &filename,
                                        const std::function<bool(const std::string &)> &exists)
{
    std::string base = filename;
    if (base.empty())
        base = "install.pkg";
    if (!stream_ends_with_pkg(base))
        base += ".pkg";

    const std::string stem = base.substr(0, base.size() - 4);
    const std::string separator = (!dir.empty() && dir.back() == '/') ? "" : "/";

    for (int index = 0; index < 1000; ++index)
    {
        const std::string name = index == 0 ? base
                                            : stem + "-" + std::to_string(index) + ".pkg";
        const std::string candidate = dir + separator + name;
        if (!exists || !exists(candidate))
            return candidate;
    }
    return dir + separator + base;
}

// ---------------------------------------------------------------------------
// BGFT progress -> UI state
// ---------------------------------------------------------------------------
struct StreamProgressHint
{
    bool available = false;     // module + task id usable
    int32_t result = 0;         // sceBgftServiceIntDownloadGetProgress return
    int32_t error_result = 0;   // OrbisBgftTaskProgress.errorResult
    uint64_t transferred = 0;
    uint64_t total = 0;
    int32_t preparing_percent = 0;
    int32_t local_copy_percent = 0;
    bool task_complete = false;
};

inline StreamState stream_state_from_hint(const StreamProgressHint &hint,
                                          uint64_t relay_transferred, uint64_t size)
{
    if (!hint.available)
        return (size > 0 && relay_transferred >= size) ? StreamState::Promoting
                                                       : StreamState::Transferring;

    if (hint.error_result < 0)
        return StreamState::Error;

    if (hint.task_complete || hint.local_copy_percent >= 100 || hint.preparing_percent >= 100)
        return StreamState::Installed;

    const uint64_t transferred = std::max<uint64_t>(relay_transferred, hint.transferred);
    if (size > 0 && transferred >= size)
        return StreamState::Promoting;

    // A failed GetProgress (task temporarily invisible while promoting) is not
    // a failed install: the AppInstUtil confirmation above is authoritative.
    return StreamState::Transferring;
}

// ---------------------------------------------------------------------------
// Pull / push ticket
// ---------------------------------------------------------------------------
struct StreamTicket
{
    uint64_t reader = 0;
    uint64_t token = 0;
    uint64_t start = 0;
    uint64_t end = 0;   // inclusive
    bool valid = false;

    uint64_t length() const { return end >= start ? end - start + 1 : 0; }
};

class StreamSession
{
public:
    // Writes one pushed chunk to the fallback file at `offset`.
    using SaveSink = std::function<bool(uint64_t offset, const uint8_t *data,
                                        size_t length, std::string &error)>;

    StreamSession(std::string id, std::string filename, uint64_t size,
                  StreamMode mode, uint64_t chunk_max = kStreamChunkBytes)
        : id_(std::move(id)), filename_(std::move(filename)), size_(size), mode_(mode),
          chunk_max_(chunk_max == 0 ? 1 : chunk_max)
    {
    }

    const std::string &id() const { return id_; }
    const std::string &filename() const { return filename_; }
    uint64_t size() const { return size_; }

    StreamMode mode() const
    {
        std::lock_guard<std::mutex> guard(mutex_);
        return mode_;
    }

    // Only valid before the session is handed to a worker; the registry and all
    // normal paths create the right mode up front.
    void set_mode(StreamMode mode)
    {
        std::lock_guard<std::mutex> guard(mutex_);
        mode_ = mode;
    }

    void set_pkg_metadata(const std::string &title, const std::string &content_id,
                          const std::string &title_id, const std::string &version)
    {
        std::lock_guard<std::mutex> guard(mutex_);
        title_ = title;
        content_id_ = content_id;
        title_id_ = title_id;
        version_ = version;
    }

    std::string title() const
    {
        std::lock_guard<std::mutex> guard(mutex_);
        return title_;
    }

    std::string content_id() const
    {
        std::lock_guard<std::mutex> guard(mutex_);
        return content_id_;
    }

    std::string title_id() const
    {
        std::lock_guard<std::mutex> guard(mutex_);
        return title_id_;
    }

    std::string version() const
    {
        std::lock_guard<std::mutex> guard(mutex_);
        return version_;
    }

    void set_message(const std::string &message)
    {
        std::lock_guard<std::mutex> guard(mutex_);
        message_ = message;
    }

    std::string message() const
    {
        std::lock_guard<std::mutex> guard(mutex_);
        return message_;
    }

    void set_save_sink(SaveSink sink)
    {
        std::lock_guard<std::mutex> guard(mutex_);
        save_sink_ = std::move(sink);
    }

    void set_save_path(const std::string &path)
    {
        std::lock_guard<std::mutex> guard(mutex_);
        save_path_ = path;
    }

    std::string save_path() const
    {
        std::lock_guard<std::mutex> guard(mutex_);
        return save_path_;
    }

    StreamState state() const
    {
        std::lock_guard<std::mutex> guard(mutex_);
        return state_;
    }

    std::string error() const
    {
        std::lock_guard<std::mutex> guard(mutex_);
        return error_;
    }

    uint64_t transferred() const
    {
        std::lock_guard<std::mutex> guard(mutex_);
        return transferred_;
    }

    int percent() const
    {
        std::lock_guard<std::mutex> guard(mutex_);
        if (size_ == 0)
            return 0;
        const uint64_t value = transferred_ >= size_ ? 100 : (transferred_ * 100) / size_;
        return static_cast<int>(value);
    }

    bool terminal() const
    {
        std::lock_guard<std::mutex> guard(mutex_);
        return stream_state_is_terminal(state_);
    }

    void set_error(const std::string &error)
    {
        std::lock_guard<std::mutex> guard(mutex_);
        if (state_ == StreamState::Installed || state_ == StreamState::Saved)
            return;
        state_ = StreamState::Error;
        error_ = error;
    }

    // Fold a BGFT poll into the session. Progress never moves backwards and a
    // terminal state is never overwritten by a stale poll.
    void merge_progress(StreamState state, uint64_t external_transferred)
    {
        std::lock_guard<std::mutex> guard(mutex_);
        if (state_ == StreamState::Installed || state_ == StreamState::Saved ||
            state_ == StreamState::Error)
            return;

        if (external_transferred > transferred_)
            transferred_ = std::min(external_transferred, size_);

        if (state == StreamState::Error)
        {
            state_ = StreamState::Error;
            if (error_.empty())
                error_ = "PS4 installation failed";
            return;
        }

        if (state == StreamState::Installed || state == StreamState::Saved)
        {
            state_ = state;
            return;
        }

        if (state == StreamState::Transferring || state == StreamState::Promoting)
        {
            // Never regress from promoting back to transferring on a stale poll.
            if (state_ != StreamState::Promoting)
                state_ = state;
        }
    }

    // Open one GET /stream connection. Returns 0 when the range is unusable.
    uint64_t open_reader(uint64_t start, uint64_t end)
    {
        std::lock_guard<std::mutex> guard(mutex_);
        if (size_ == 0 || start >= size_ || end < start)
            return 0;

        Reader reader;
        reader.id = next_reader_++;
        reader.start = start;
        reader.end = std::min(end, size_ - 1);
        readers_.push_back(std::move(reader));
        return readers_.back().id;
    }

    void abort_reader(uint64_t reader_id)
    {
        std::lock_guard<std::mutex> guard(mutex_);
        for (Reader &reader : readers_)
        {
            if (reader.id == reader_id)
            {
                reader.aborted = true;
                reader.assigned = false;
                reader.ready = false;
                reader.token = 0;
                reader.data.clear();
                return;
            }
        }
    }

    // Hand the browser its next chunk. Returns false when nothing needs bytes
    // right now (install mode before BGFT connects, or a chunk already in
    // flight). `error` is set only for a terminal/aborted session.
    bool next_pull(StreamTicket &ticket, std::string &error)
    {
        std::lock_guard<std::mutex> guard(mutex_);
        ticket = StreamTicket{};
        error.clear();

        if (state_ == StreamState::Error || state_ == StreamState::Installed ||
            state_ == StreamState::Saved)
            return false;
        if (aborted_)
        {
            error = "session aborted";
            return false;
        }

        if (mode_ == StreamMode::Save)
        {
            if (save_in_flight_ || save_cursor_ >= size_)
                return false;

            const uint64_t chunk = std::min<uint64_t>(chunk_max_, size_ - save_cursor_);
            save_in_flight_ = true;
            save_token_ = ++next_token_;
            ticket.reader = 0;
            ticket.token = save_token_;
            ticket.start = save_cursor_;
            ticket.end = save_cursor_ + chunk - 1;
            ticket.valid = true;
            return true;
        }

        for (Reader &reader : readers_)
        {
            if (reader.aborted || reader.assigned || reader.ready)
                continue;

            const uint64_t span = reader.end - reader.start + 1;
            if (reader.sent >= span)
                continue;

            const uint64_t chunk_start = reader.start + reader.sent;
            const uint64_t chunk = std::min<uint64_t>(chunk_max_, span - reader.sent);

            reader.assigned = true;
            reader.ready = false;
            reader.token = ++next_token_;
            reader.chunk_start = chunk_start;
            reader.chunk_length = chunk;
            reader.data.clear();

            ticket.reader = reader.id;
            ticket.token = reader.token;
            ticket.start = chunk_start;
            ticket.end = chunk_start + chunk - 1;
            ticket.valid = true;
            return true;
        }

        return false;
    }

    // Accept one pushed chunk. The length must match the ticket exactly.
    bool deliver(uint64_t token, const std::string &data, std::string &error)
    {
        std::lock_guard<std::mutex> guard(mutex_);
        error.clear();

        if (aborted_)
        {
            error = "session aborted";
            return false;
        }

        if (mode_ == StreamMode::Save)
        {
            if (!save_in_flight_ || token != save_token_)
            {
                error = "no matching pull for this session";
                return false;
            }

            const uint64_t expected = std::min<uint64_t>(chunk_max_, size_ - save_cursor_);
            if (data.size() != expected)
            {
                error = "chunk size mismatch";
                return false;
            }

            if (!save_sink_)
            {
                error = "no save sink configured";
                state_ = StreamState::Error;
                error_ = error;
                return false;
            }

            std::string sink_error;
            if (!save_sink_(save_cursor_, reinterpret_cast<const uint8_t *>(data.data()),
                            data.size(), sink_error))
            {
                error = sink_error.empty() ? "could not write the fallback file" : sink_error;
                state_ = StreamState::Error;
                error_ = error;
                return false;
            }

            save_cursor_ += data.size();
            transferred_ = save_cursor_;
            save_in_flight_ = false;
            save_token_ = 0;

            if (save_cursor_ >= size_)
            {
                state_ = StreamState::Saved;
                message_ = "Saved to " + save_path_;
            }
            else
            {
                state_ = StreamState::Transferring;
            }
            return true;
        }

        for (Reader &reader : readers_)
        {
            if (reader.token != token || !reader.assigned)
                continue;

            if (data.size() != reader.chunk_length)
            {
                error = "chunk size mismatch";
                return false;
            }

            reader.data = data;
            reader.ready = true;
            reader.assigned = false;
            return true;
        }

        error = "unknown pull token";
        return false;
    }

    // Stream thread: wait for the reader's current chunk.
    //   1 = `data` filled and already accounted for
    //   0 = timeout
    //  -1 = reader finished/aborted/session failed
    int take_chunk(uint64_t reader_id, std::string &data, uint64_t &remaining,
                   uint32_t timeout_ms)
    {
        data.clear();
        remaining = 0;

        const uint64_t deadline = oribus::now_ms() + timeout_ms;
        for (;;)
        {
            {
                std::lock_guard<std::mutex> guard(mutex_);

                if (aborted_)
                    return -1;

                Reader *reader = nullptr;
                for (Reader &candidate : readers_)
                {
                    if (candidate.id == reader_id)
                    {
                        reader = &candidate;
                        break;
                    }
                }

                if (reader == nullptr || reader->aborted)
                    return -1;

                if (reader->ready)
                {
                    data.swap(reader->data);
                    reader->ready = false;
                    reader->token = 0;

                    reader->sent += data.size();
                    transferred_ += data.size();
                    if (transferred_ > size_)
                        transferred_ = size_;

                    const uint64_t span = reader->end - reader->start + 1;
                    remaining = reader->sent >= span ? 0 : span - reader->sent;

                    if (state_ == StreamState::Waiting)
                        state_ = StreamState::Transferring;
                    if (size_ > 0 && transferred_ >= size_ && state_ != StreamState::Error)
                        state_ = StreamState::Promoting;

                    return 1;
                }

                const uint64_t span = reader->end - reader->start + 1;
                if (reader->sent >= span)
                    return -1;
            }

            if (oribus::now_ms() >= deadline)
                return 0;

            stream_sleep_ms(10);
        }
    }

    void abort()
    {
        std::lock_guard<std::mutex> guard(mutex_);
        aborted_ = true;
        for (Reader &reader : readers_)
        {
            reader.aborted = true;
            reader.assigned = false;
            reader.ready = false;
            reader.data.clear();
        }
        save_in_flight_ = false;
    }

private:
    struct Reader
    {
        uint64_t id = 0;
        uint64_t start = 0;
        uint64_t end = 0;
        uint64_t sent = 0;
        uint64_t token = 0;
        uint64_t chunk_start = 0;
        uint64_t chunk_length = 0;
        bool assigned = false;
        bool ready = false;
        bool aborted = false;
        std::string data;
    };

    mutable std::mutex mutex_;

    std::string id_;
    std::string filename_;
    uint64_t size_ = 0;
    StreamMode mode_ = StreamMode::Install;
    size_t chunk_max_ = kStreamChunkBytes;

    StreamState state_ = StreamState::Waiting;
    std::string error_;
    std::string message_;
    std::string title_;
    std::string content_id_;
    std::string title_id_;
    std::string version_;
    std::string save_path_;

    uint64_t transferred_ = 0;
    uint64_t next_token_ = 0;
    uint64_t next_reader_ = 1;
    std::vector<Reader> readers_;

    SaveSink save_sink_;
    uint64_t save_cursor_ = 0;
    uint64_t save_token_ = 0;
    bool save_in_flight_ = false;
    bool aborted_ = false;
};

// ---------------------------------------------------------------------------
// Session registry
// ---------------------------------------------------------------------------
class StreamSessionRegistry
{
public:
    explicit StreamSessionRegistry(size_t max_sessions = kStreamMaxSessions)
        : max_sessions_(max_sessions == 0 ? 1 : max_sessions)
    {
    }

    std::shared_ptr<StreamSession> create(const std::string &filename, uint64_t size,
                                          StreamMode mode)
    {
        std::lock_guard<std::mutex> guard(mutex_);

        const uint32_t counter = ++counter_;
        auto session = std::make_shared<StreamSession>(make_stream_id(now_ms(), counter),
                                                       filename, size, mode);

        if (sessions_.size() >= max_sessions_)
        {
            // Evict the oldest finished session only. An active install must
            // never be killed to make room for another drop; the caller then
            // reports "too many installs" instead.
            size_t victim = sessions_.size();
            for (size_t i = 0; i < sessions_.size(); ++i)
            {
                if (sessions_[i]->terminal())
                {
                    victim = i;
                    break;
                }
            }

            if (victim == sessions_.size())
                return nullptr;

            sessions_[victim]->abort();
            sessions_.erase(sessions_.begin() + static_cast<long>(victim));
        }

        sessions_.push_back(session);
        return session;
    }

    std::shared_ptr<StreamSession> find(const std::string &id) const
    {
        std::lock_guard<std::mutex> guard(mutex_);
        for (const auto &session : sessions_)
        {
            if (session->id() == id)
                return session;
        }
        return nullptr;
    }

    std::vector<std::shared_ptr<StreamSession>> snapshot() const
    {
        std::lock_guard<std::mutex> guard(mutex_);
        return sessions_;
    }

    void abort_all()
    {
        std::lock_guard<std::mutex> guard(mutex_);
        for (auto &session : sessions_)
            session->abort();
    }

private:
    mutable std::mutex mutex_;
    std::vector<std::shared_ptr<StreamSession>> sessions_;
    size_t max_sessions_;
    uint32_t counter_ = 0;
};

} // namespace oribus

#endif // ORIBUS_STREAM_BRIDGE_HPP
