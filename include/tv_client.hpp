/* OribusDM - PS4 download manager
 * tv_client.hpp - TV HUD Client Mode for the background GoldHEN plugin.
 *
 * When OribusDM.prx is already serving 127.0.0.1:8080, the .pkg application
 * must not start a second engine (or a second :8080 listener). Instead it polls
 * /api/status and forwards controller actions to the running plugin, so the TV
 * shows the same live jobs, speeds and controls without interrupting a
 * download that started before the app was opened.
 *
 * The JSON parser and state mapping are header-only so the host suite can
 * verify every field without a console or an active socket.
 */
#ifndef ORIBUS_TV_CLIENT_HPP
#define ORIBUS_TV_CLIENT_HPP

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "idm_engine.hpp"
#include "oribus.hpp"

namespace oribus {

constexpr const char *kTvClientHost = "127.0.0.1";
constexpr uint16_t kTvClientPort = 8080;

// ---------------------------------------------------------------------------
// Minimal JSON DOM (objects, arrays, strings, numbers, booleans, null).
// ---------------------------------------------------------------------------
struct JsonValue
{
    enum class Type
    {
        Null = 0,
        Bool,
        Number,
        String,
        Array,
        Object
    };

    Type type = Type::Null;
    bool boolean = false;
    double number = 0.0;
    std::string text;
    std::vector<JsonValue> array;
    std::vector<std::pair<std::string, JsonValue>> object;

    const JsonValue *find(const std::string &key) const
    {
        for (const auto &entry : object)
        {
            if (entry.first == key)
                return &entry.second;
        }
        return nullptr;
    }

    std::string string_or(const std::string &fallback = std::string()) const
    {
        return type == Type::String ? text : fallback;
    }

    double number_or(double fallback = 0.0) const
    {
        return type == Type::Number ? number : fallback;
    }

    bool bool_or(bool fallback = false) const
    {
        return type == Type::Bool ? boolean : fallback;
    }
};

namespace tv_detail {

constexpr int kMaxJsonDepth = 32;

inline void append_utf8(std::string &out, uint32_t code_point)
{
    if (code_point <= 0x7F)
    {
        out.push_back(static_cast<char>(code_point));
    }
    else if (code_point <= 0x7FF)
    {
        out.push_back(static_cast<char>(0xC0 | (code_point >> 6)));
        out.push_back(static_cast<char>(0x80 | (code_point & 0x3F)));
    }
    else if (code_point <= 0xFFFF)
    {
        out.push_back(static_cast<char>(0xE0 | (code_point >> 12)));
        out.push_back(static_cast<char>(0x80 | ((code_point >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (code_point & 0x3F)));
    }
    else
    {
        out.push_back(static_cast<char>(0xF0 | (code_point >> 18)));
        out.push_back(static_cast<char>(0x80 | ((code_point >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((code_point >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (code_point & 0x3F)));
    }
}

class Parser
{
public:
    explicit Parser(const std::string &input) : input_(input), pos_(0) {}

    bool parse(JsonValue &out, std::string &error)
    {
        skip_space();
        if (!parse_value(out, 0))
        {
            error = error_.empty() ? "invalid JSON" : error_;
            return false;
        }
        skip_space();
        if (pos_ != input_.size())
        {
            error = "trailing data after JSON value";
            return false;
        }
        return true;
    }

private:
    void skip_space()
    {
        while (pos_ < input_.size() &&
               (input_[pos_] == ' ' || input_[pos_] == '\t' || input_[pos_] == '\n' ||
                input_[pos_] == '\r'))
        {
            ++pos_;
        }
    }

    bool fail(const std::string &message)
    {
        if (error_.empty())
            error_ = message;
        return false;
    }

    bool parse_value(JsonValue &out, int depth)
    {
        if (depth > kMaxJsonDepth)
            return fail("JSON nesting too deep");

        skip_space();
        if (pos_ >= input_.size())
            return fail("unexpected end of JSON");

        const char ch = input_[pos_];
        if (ch == '{')
            return parse_object(out, depth + 1);
        if (ch == '[')
            return parse_array(out, depth + 1);
        if (ch == '"')
        {
            out.type = JsonValue::Type::String;
            return parse_string(out.text);
        }
        if (ch == 't' && input_.compare(pos_, 4, "true") == 0)
        {
            pos_ += 4;
            out.type = JsonValue::Type::Bool;
            out.boolean = true;
            return true;
        }
        if (ch == 'f' && input_.compare(pos_, 5, "false") == 0)
        {
            pos_ += 5;
            out.type = JsonValue::Type::Bool;
            out.boolean = false;
            return true;
        }
        if (ch == 'n' && input_.compare(pos_, 4, "null") == 0)
        {
            pos_ += 4;
            out.type = JsonValue::Type::Null;
            return true;
        }
        if (ch == '-' || (ch >= '0' && ch <= '9'))
            return parse_number(out);

        return fail("unexpected character in JSON");
    }

    bool parse_object(JsonValue &out, int depth)
    {
        out.type = JsonValue::Type::Object;
        ++pos_;   // '{'
        skip_space();

        if (pos_ < input_.size() && input_[pos_] == '}')
        {
            ++pos_;
            return true;
        }

        for (;;)
        {
            skip_space();
            std::string key;
            if (pos_ >= input_.size() || input_[pos_] != '"')
                return fail("expected object key");

            if (!parse_string(key))
                return false;

            skip_space();
            if (pos_ >= input_.size() || input_[pos_] != ':')
                return fail("expected ':' after object key");
            ++pos_;

            JsonValue value;
            if (!parse_value(value, depth))
                return false;

            out.object.emplace_back(std::move(key), std::move(value));

            skip_space();
            if (pos_ >= input_.size())
                return fail("unterminated object");

            if (input_[pos_] == ',')
            {
                ++pos_;
                continue;
            }
            if (input_[pos_] == '}')
            {
                ++pos_;
                return true;
            }
            return fail("expected ',' or '}' in object");
        }
    }

    bool parse_array(JsonValue &out, int depth)
    {
        out.type = JsonValue::Type::Array;
        ++pos_;   // '['
        skip_space();

        if (pos_ < input_.size() && input_[pos_] == ']')
        {
            ++pos_;
            return true;
        }

        for (;;)
        {
            JsonValue value;
            if (!parse_value(value, depth))
                return false;
            out.array.push_back(std::move(value));

            skip_space();
            if (pos_ >= input_.size())
                return fail("unterminated array");

            if (input_[pos_] == ',')
            {
                ++pos_;
                continue;
            }
            if (input_[pos_] == ']')
            {
                ++pos_;
                return true;
            }
            return fail("expected ',' or ']' in array");
        }
    }

    bool parse_string(std::string &out)
    {
        if (pos_ >= input_.size() || input_[pos_] != '"')
            return fail("expected string");

        ++pos_;
        out.clear();

        while (pos_ < input_.size())
        {
            const unsigned char ch = static_cast<unsigned char>(input_[pos_++]);
            if (ch == '"')
                return true;

            if (ch != '\\')
            {
                out.push_back(static_cast<char>(ch));
                continue;
            }

            if (pos_ >= input_.size())
                return fail("unterminated escape");

            const char escape = input_[pos_++];
            switch (escape)
            {
            case '"': out.push_back('"'); break;
            case '\\': out.push_back('\\'); break;
            case '/': out.push_back('/'); break;
            case 'b': out.push_back('\b'); break;
            case 'f': out.push_back('\f'); break;
            case 'n': out.push_back('\n'); break;
            case 'r': out.push_back('\r'); break;
            case 't': out.push_back('\t'); break;
            case 'u':
            {
                if (pos_ + 4 > input_.size())
                    return fail("short \\u escape");

                uint32_t code = 0;
                for (int i = 0; i < 4; ++i)
                {
                    const char digit = input_[pos_++];
                    code <<= 4;
                    if (digit >= '0' && digit <= '9')
                        code |= static_cast<uint32_t>(digit - '0');
                    else if (digit >= 'a' && digit <= 'f')
                        code |= static_cast<uint32_t>(digit - 'a' + 10);
                    else if (digit >= 'A' && digit <= 'F')
                        code |= static_cast<uint32_t>(digit - 'A' + 10);
                    else
                        return fail("invalid \\u escape");
                }

                // Surrogate pair.
                if (code >= 0xD800 && code <= 0xDBFF && pos_ + 6 <= input_.size() &&
                    input_[pos_] == '\\' && input_[pos_ + 1] == 'u')
                {
                    size_t look = pos_ + 2;
                    uint32_t low = 0;
                    bool valid = true;
                    for (int i = 0; i < 4; ++i)
                    {
                        const char digit = input_[look++];
                        low <<= 4;
                        if (digit >= '0' && digit <= '9')
                            low |= static_cast<uint32_t>(digit - '0');
                        else if (digit >= 'a' && digit <= 'f')
                            low |= static_cast<uint32_t>(digit - 'a' + 10);
                        else if (digit >= 'A' && digit <= 'F')
                            low |= static_cast<uint32_t>(digit - 'A' + 10);
                        else
                        {
                            valid = false;
                            break;
                        }
                    }

                    if (valid && low >= 0xDC00 && low <= 0xDFFF)
                    {
                        pos_ = look;
                        code = 0x10000 + ((code - 0xD800) << 10) + (low - 0xDC00);
                    }
                }

                append_utf8(out, code);
                break;
            }
            default:
                return fail("invalid escape in string");
            }
        }

        return fail("unterminated string");
    }

    bool parse_number(JsonValue &out)
    {
        const size_t start = pos_;
        if (input_[pos_] == '-')
            ++pos_;

        bool digits = false;
        while (pos_ < input_.size() && input_[pos_] >= '0' && input_[pos_] <= '9')
        {
            digits = true;
            ++pos_;
        }

        if (!digits)
            return fail("invalid number");

        if (pos_ < input_.size() && input_[pos_] == '.')
        {
            ++pos_;
            bool fraction = false;
            while (pos_ < input_.size() && input_[pos_] >= '0' && input_[pos_] <= '9')
            {
                fraction = true;
                ++pos_;
            }
            if (!fraction)
                return fail("invalid fraction");
        }

        if (pos_ < input_.size() && (input_[pos_] == 'e' || input_[pos_] == 'E'))
        {
            ++pos_;
            if (pos_ < input_.size() && (input_[pos_] == '+' || input_[pos_] == '-'))
                ++pos_;
            bool exponent = false;
            while (pos_ < input_.size() && input_[pos_] >= '0' && input_[pos_] <= '9')
            {
                exponent = true;
                ++pos_;
            }
            if (!exponent)
                return fail("invalid exponent");
        }

        out.type = JsonValue::Type::Number;
        out.number = strtod(input_.substr(start, pos_ - start).c_str(), nullptr);
        return true;
    }

    const std::string &input_;
    size_t pos_;
    std::string error_;
};

} // namespace tv_detail

inline bool json_parse(const std::string &input, JsonValue &out, std::string *error = nullptr)
{
    tv_detail::Parser parser(input);
    std::string message;
    if (!parser.parse(out, message))
    {
        if (error != nullptr)
            *error = message;
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// /api/status -> TV HUD state
// ---------------------------------------------------------------------------
struct TvJob
{
    uint64_t id = 0;
    std::string name;
    std::string state;
    std::string error;
    uint64_t done = 0;
    uint64_t total = 0;
    double speed = 0.0;
    int connections = 0;
    bool link_expired = false;
    int active_streams = 0;
    JobState state_enum = JobState::Queued;
};

struct TvStatus
{
    bool ok = false;
    std::string version;
    std::string target;
    bool usb_available = false;
    std::string usb_path;
    std::vector<TvJob> jobs;
    int active = 0;
    int queued = 0;
    int finished = 0;
    double total_speed = 0.0;
    std::string error;
};

inline JobState job_state_from_name(const std::string &name)
{
    const std::string lower = to_lower(trim(name));
    if (lower == "queued") return JobState::Queued;
    if (lower == "probing") return JobState::Probing;
    if (lower == "downloading") return JobState::Downloading;
    if (lower == "paused") return JobState::Paused;
    if (lower == "extracting") return JobState::Extracting;
    if (lower == "completed") return JobState::Completed;
    if (lower == "failed") return JobState::Failed;
    if (lower == "cancelled" || lower == "canceled") return JobState::Cancelled;
    if (lower == "link expired" || lower == "link_expired") return JobState::LinkExpired;
    return JobState::Queued;
}

// Local copies of the two engine predicates: tv_client.hpp is header-only and
// must not force the host test suite to link idm_engine.cpp.
inline bool tv_job_state_is_active(JobState state)
{
    return state == JobState::Probing || state == JobState::Downloading ||
           state == JobState::Extracting;
}

inline bool tv_job_state_is_finished(JobState state)
{
    return state == JobState::Completed || state == JobState::Failed ||
           state == JobState::Cancelled;
}

inline bool parse_tv_status(const std::string &body, TvStatus &status, std::string *error = nullptr)
{
    status = TvStatus();

    JsonValue root;
    std::string parse_error;
    if (!json_parse(body, root, &parse_error))
    {
        status.error = parse_error;
        if (error != nullptr)
            *error = parse_error;
        return false;
    }

    if (root.type != JsonValue::Type::Object)
    {
        status.error = "status root is not an object";
        if (error != nullptr)
            *error = status.error;
        return false;
    }

    const JsonValue *jobs = root.find("jobs");
    if (jobs == nullptr || jobs->type != JsonValue::Type::Array)
    {
        status.error = "status has no jobs array";
        if (error != nullptr)
            *error = status.error;
        return false;
    }

    status.ok = true;
    status.version = root.find("version") ? root.find("version")->string_or() : std::string();
    status.target = root.find("target") ? root.find("target")->string_or() : std::string();
    status.usb_available =
        root.find("usb_available") ? root.find("usb_available")->bool_or(false) : false;
    status.usb_path = root.find("usb_path") ? root.find("usb_path")->string_or() : std::string();

    for (const JsonValue &entry : jobs->array)
    {
        if (entry.type != JsonValue::Type::Object)
            continue;

        TvJob job;
        const JsonValue *value = entry.find("id");
        if (value != nullptr)
            job.id = static_cast<uint64_t>(value->number_or(0));
        if (entry.find("name") != nullptr)
            job.name = entry.find("name")->string_or();
        if (entry.find("state") != nullptr)
            job.state = entry.find("state")->string_or();
        if (entry.find("error") != nullptr)
            job.error = entry.find("error")->string_or();
        if (entry.find("done") != nullptr)
            job.done = static_cast<uint64_t>(entry.find("done")->number_or(0));
        if (entry.find("total") != nullptr)
            job.total = static_cast<uint64_t>(entry.find("total")->number_or(0));
        if (entry.find("speed") != nullptr)
            job.speed = entry.find("speed")->number_or(0);
        if (entry.find("connections") != nullptr)
            job.connections = static_cast<int>(entry.find("connections")->number_or(0));
        if (entry.find("link_expired") != nullptr)
            job.link_expired = entry.find("link_expired")->bool_or(false);
        if (entry.find("active_streams") != nullptr)
            job.active_streams = static_cast<int>(entry.find("active_streams")->number_or(0));

        job.state_enum = job_state_from_name(job.state);
        if (tv_job_state_is_active(job.state_enum))
            ++status.active;
        if (job.state_enum == JobState::Queued)
            ++status.queued;
        if (tv_job_state_is_finished(job.state_enum))
            ++status.finished;
        status.total_speed += job.speed;
        status.jobs.push_back(std::move(job));
    }

    return true;
}

inline std::vector<JobInfo> tv_jobs_to_job_info(const TvStatus &status)
{
    std::vector<JobInfo> jobs;
    jobs.reserve(status.jobs.size());

    for (const TvJob &source : status.jobs)
    {
        JobInfo job;
        job.id = source.id;
        job.filename = source.name;
        job.state = source.state_enum;
        job.error = source.error;
        job.done = source.done;
        job.total = source.total;
        job.speed_bps = source.speed;
        job.connections = source.connections;
        job.link_expired = source.link_expired;
        job.active_streams = source.active_streams;
        jobs.push_back(std::move(job));
    }

    return jobs;
}

// ---------------------------------------------------------------------------
// TV HUD actions -> plugin HTTP requests
// ---------------------------------------------------------------------------
enum class TvAction
{
    Pause = 0,
    Resume,
    Cancel,
    AddUrl,
    HotRefresh,
    Refresh,
    SetTarget
};

inline const char *tv_action_path(TvAction action)
{
    switch (action)
    {
    case TvAction::Pause:      return "/api/pause";
    case TvAction::Resume:     return "/api/resume";
    case TvAction::Cancel:     return "/api/cancel";
    case TvAction::AddUrl:     return "/api/add";
    case TvAction::HotRefresh: return "/api/hot-refresh";
    case TvAction::Refresh:    return "/api/refresh";
    case TvAction::SetTarget:  return "/api/target";
    }
    return "/api/status";
}

inline std::string tv_action_json(TvAction action, uint64_t job_id,
                                  const std::string &value = std::string())
{
    switch (action)
    {
    case TvAction::Pause:
    case TvAction::Resume:
    case TvAction::Cancel:
        return std::string("{\"job_id\":") + std::to_string(job_id) + "}";
    case TvAction::AddUrl:
        return std::string("{\"url\":\"") + json_escape(value) + "\"}";
    case TvAction::HotRefresh:
    case TvAction::Refresh:
        return std::string("{\"job_id\":") + std::to_string(job_id) +
               ",\"url\":\"" + json_escape(value) + "\"}";
    case TvAction::SetTarget:
        return std::string("{\"dir\":\"") + json_escape(value) + "\"}";
    }
    return "{}";
}

inline bool parse_action_response(const std::string &body, bool &ok, std::string &error)
{
    JsonValue root;
    std::string parse_error;
    if (!json_parse(body, root, &parse_error) || root.type != JsonValue::Type::Object)
    {
        error = parse_error.empty() ? "invalid action response" : parse_error;
        return false;
    }

    const JsonValue *ok_value = root.find("ok");
    ok = (ok_value != nullptr) ? ok_value->bool_or(false) : false;

    const JsonValue *error_value = root.find("error");
    error = (error_value != nullptr) ? error_value->string_or() : std::string();
    return true;
}

// ---------------------------------------------------------------------------
// Tiny HTTP/1.1 client (loopback only, short timeouts, Content-Length bodies).
// ---------------------------------------------------------------------------
struct TvHttpResponse
{
    bool ok = false;
    int status = 0;
    std::string body;
    std::string error;
};

class TvHttpClient
{
public:
    TvHttpClient() = default;

    void configure(const std::string &host = kTvClientHost, uint16_t port = kTvClientPort)
    {
        host_ = host;
        port_ = port;
    }

    const std::string &host() const { return host_; }
    uint16_t port() const { return port_; }

    TvHttpResponse get(const std::string &path, int timeout_ms = 700) const
    {
        return request("GET", path, std::string(), timeout_ms);
    }

    TvHttpResponse post(const std::string &path, const std::string &body,
                        int timeout_ms = 900) const
    {
        return request("POST", path, body, timeout_ms);
    }

    TvHttpResponse request(const std::string &method, const std::string &path,
                           const std::string &body, int timeout_ms) const
    {
        TvHttpResponse response;

        const int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0)
        {
            response.error = "socket() failed";
            return response;
        }

#if defined(SO_NOSIGPIPE)
        int one = 1;
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif

        sockaddr_in address;
        memset(&address, 0, sizeof(address));
        address.sin_family = AF_INET;
        address.sin_port = htons(port_);
        if (inet_pton(AF_INET, host_.c_str(), &address.sin_addr) != 1)
        {
            response.error = "invalid host";
            close(fd);
            return response;
        }

        // Non-blocking connect + select keeps the TV HUD responsive when the
        // plugin disappears mid-poll.
        const int flags = fcntl(fd, F_GETFL, 0);
        fcntl(fd, F_SETFL, flags | O_NONBLOCK);

        int rc = connect(fd, reinterpret_cast<sockaddr *>(&address), sizeof(address));
        if (rc != 0 && errno != EINPROGRESS)
        {
            response.error = "connect failed";
            close(fd);
            return response;
        }

        if (!wait_ready(fd, true, timeout_ms))
        {
            response.error = "connect timeout";
            close(fd);
            return response;
        }

        fcntl(fd, F_SETFL, flags);

        std::string request;
        request += method;
        request += ' ';
        request += path.empty() ? "/" : path;
        request += " HTTP/1.1\r\nHost: ";
        request += host_;
        request += ':';
        request += std::to_string(static_cast<unsigned>(port_));
        request += "\r\nConnection: close\r\n";
        if (method == "POST")
        {
            request += "Content-Type: application/json\r\nContent-Length: ";
            request += std::to_string(body.size());
            request += "\r\n";
        }
        request += "\r\n";
        request += body;

        if (!send_all(fd, request, timeout_ms))
        {
            response.error = "send failed";
            close(fd);
            return response;
        }

        std::string raw;
        char buffer[4096];
        for (;;)
        {
            if (!wait_ready(fd, false, timeout_ms))
            {
                response.error = "read timeout";
                close(fd);
                return response;
            }

            const ssize_t got = recv(fd, buffer, sizeof(buffer), 0);
            if (got == 0)
                break;
            if (got < 0)
            {
                if (errno == EINTR)
                    continue;
                response.error = "recv failed";
                close(fd);
                return response;
            }
            raw.append(buffer, static_cast<size_t>(got));
            if (raw.size() > 4 * 1024 * 1024)
            {
                response.error = "response too large";
                close(fd);
                return response;
            }
        }

        close(fd);

        const size_t header_end = raw.find("\r\n\r\n");
        if (header_end == std::string::npos)
        {
            response.error = "malformed HTTP response";
            return response;
        }

        const std::string status_line = raw.substr(0, raw.find("\r\n"));
        const size_t first_space = status_line.find(' ');
        if (first_space == std::string::npos)
        {
            response.error = "malformed status line";
            return response;
        }
        response.status = atoi(status_line.c_str() + first_space + 1);

        const std::string headers = raw.substr(0, header_end);
        size_t content_length_pos = headers.find("Content-Length:");
        if (content_length_pos == std::string::npos)
            content_length_pos = headers.find("content-length:");
        if (content_length_pos != std::string::npos)
        {
            content_length_pos += 15;
            const size_t value_end = headers.find("\r\n", content_length_pos);
            response.body = raw.substr(header_end + 4,
                                       static_cast<size_t>(atoll(
                                           headers.substr(content_length_pos,
                                                          value_end - content_length_pos)
                                               .c_str())));
        }
        else
        {
            response.body = raw.substr(header_end + 4);
        }

        response.ok = response.status >= 200 && response.status < 300;
        return response;
    }

private:
    static bool wait_ready(int fd, bool for_write, int timeout_ms)
    {
        fd_set set;
        FD_ZERO(&set);
        FD_SET(fd, &set);

        timeval timeout;
        timeout.tv_sec = timeout_ms / 1000;
        timeout.tv_usec = (timeout_ms % 1000) * 1000;

        const int rc = select(fd + 1, for_write ? nullptr : &set, for_write ? &set : nullptr,
                              nullptr, &timeout);
        return rc > 0;
    }

    static bool send_all(int fd, const std::string &data, int timeout_ms)
    {
        size_t sent = 0;
        while (sent < data.size())
        {
            if (!wait_ready(fd, true, timeout_ms))
                return false;

            int flags = 0;
#if defined(MSG_NOSIGNAL)
            flags |= MSG_NOSIGNAL;
#endif
            const ssize_t rc = send(fd, data.data() + sent, data.size() - sent, flags);
            if (rc < 0)
            {
                if (errno == EINTR)
                    continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK)
                    continue;
                return false;
            }
            sent += static_cast<size_t>(rc);
        }
        return true;
    }

    std::string host_ = kTvClientHost;
    uint16_t port_ = kTvClientPort;
};

} // namespace oribus

#endif // ORIBUS_TV_CLIENT_HPP
