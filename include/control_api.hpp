/* OribusDM - PS4 download manager
 * control_api.hpp - shared, host-testable implementation of the v1.0.25
 *                   POST /api/pause, /api/resume and /api/cancel endpoints.
 *
 * The HTTP layer in web_paste_server.cpp only parses the request line and
 * delegates here, so the exact status codes and JSON bodies are unit tested on
 * a workstation without a PS4 or a live socket.
 *
 * Contract:
 *   POST /api/pause   {"job_id": 7}
 *   POST /api/resume  {"job_id": 7}
 *   POST /api/cancel  {"job_id": 7}
 *   200 -> {"ok":true,"action":"pause","job":{...updated JobInfo...}}
 *   400 -> {"ok":false,"error":"missing job_id"} / "invalid job_id"
 *   404 -> {"ok":false,"error":"unknown job_id"}
 *   503 -> {"ok":false,"error":"engine unavailable"}
 */
#ifndef ORIBUS_CONTROL_API_HPP
#define ORIBUS_CONTROL_API_HPP

#include <cstdint>
#include <string>

#include "idm_engine.hpp"
#include "job_status_json.hpp"

namespace oribus {

enum class ControlAction
{
    Pause = 0,
    Resume,
    Cancel
};

inline const char *control_action_name(ControlAction action)
{
    switch (action)
    {
    case ControlAction::Pause:  return "pause";
    case ControlAction::Resume: return "resume";
    case ControlAction::Cancel: return "cancel";
    }
    return "unknown";
}

// Map a request path to one of the control actions. Returns false for any
// other route, including the legacy /api/refresh and /api/hot-refresh.
inline bool control_action_from_path(const std::string &path, ControlAction &action)
{
    if (path == "/api/pause")
    {
        action = ControlAction::Pause;
        return true;
    }
    if (path == "/api/resume")
    {
        action = ControlAction::Resume;
        return true;
    }
    if (path == "/api/cancel")
    {
        action = ControlAction::Cancel;
        return true;
    }
    return false;
}

// The engine-facing operations the endpoint needs. Kept abstract so the host
// tests can drive every branch with a fake backend instead of a downloader.
struct ControlBackend
{
    virtual ~ControlBackend() = default;

    virtual bool job_info(uint64_t id, JobInfo &out) const = 0;
    virtual void pause(uint64_t id) = 0;
    virtual void resume(uint64_t id) = 0;
    virtual void cancel(uint64_t id) = 0;
};

struct ControlResponse
{
    int status = 500;
    std::string body;
};

inline std::string control_error_json(const std::string &error)
{
    return std::string("{\"ok\":false,\"error\":\"") + json_escape(error) + "\"}";
}

// Locate "job_id" and parse either a bare integer ({"job_id":7}) or a quoted
// integer ({"job_id":"7"}). Returns false when the field is absent, empty,
// non-numeric, zero or negative.
inline bool parse_control_job_id(const std::string &body, uint64_t &id, std::string &error)
{
    const std::string key = "\"job_id\"";
    size_t pos = body.find(key);
    if (pos == std::string::npos)
    {
        error = "missing job_id";
        return false;
    }

    pos += key.size();
    while (pos < body.size() &&
           (body[pos] == ' ' || body[pos] == '\t' || body[pos] == '\n' || body[pos] == '\r'))
    {
        ++pos;
    }

    if (pos >= body.size() || body[pos] != ':')
    {
        error = "malformed job_id";
        return false;
    }
    ++pos;

    while (pos < body.size() &&
           (body[pos] == ' ' || body[pos] == '\t' || body[pos] == '\n' || body[pos] == '\r'))
    {
        ++pos;
    }

    if (pos < body.size() && body[pos] == '"')
        ++pos;

    if (pos >= body.size() || body[pos] < '0' || body[pos] > '9')
    {
        error = "invalid job_id";
        return false;
    }

    uint64_t value = 0;
    while (pos < body.size() && body[pos] >= '0' && body[pos] <= '9')
    {
        value = value * 10 + static_cast<uint64_t>(body[pos] - '0');
        ++pos;
    }

    // Reject trailing garbage such as 7.5, 7abc or a quoted "+7".
    if (pos < body.size() && body[pos] != '"' && body[pos] != ',' && body[pos] != '}' &&
        body[pos] != ' ' && body[pos] != '\t' && body[pos] != '\n' && body[pos] != '\r')
    {
        error = "invalid job_id";
        return false;
    }

    if (value == 0)
    {
        error = "invalid job_id";
        return false;
    }

    id = value;
    return true;
}

// Full route semantics. `action` is supplied by the caller (already resolved
// from the path) so an unknown route never reaches this function.
inline ControlResponse handle_control_request(ControlAction action, const std::string &body,
                                              ControlBackend &backend)
{
    ControlResponse response;

    uint64_t id = 0;
    std::string error;
    if (!parse_control_job_id(body, id, error))
    {
        response.status = 400;
        response.body = control_error_json(error);
        return response;
    }

    JobInfo current;
    if (!backend.job_info(id, current))
    {
        response.status = 404;
        response.body = control_error_json("unknown job_id");
        return response;
    }

    switch (action)
    {
    case ControlAction::Pause:  backend.pause(id); break;
    case ControlAction::Resume: backend.resume(id); break;
    case ControlAction::Cancel: backend.cancel(id); break;
    }

    // The action itself may be asynchronous (a downloading job settles into
    // Paused only after its workers exit), so return the freshest snapshot the
    // engine can give us plus a `pause_requested` flag inside the job object.
    JobInfo updated = current;
    if (!backend.job_info(id, updated))
        updated = current;

    response.status = 200;
    response.body = std::string("{\"ok\":true,\"action\":\"") +
                    control_action_name(action) + "\",\"job\":" +
                    job_status_json(updated) + "}";
    return response;
}

// Convenience for the HTTP server: resolve + dispatch in one call.
inline bool handle_control_path(const std::string &path, const std::string &body,
                                ControlBackend &backend, ControlResponse &response)
{
    ControlAction action;
    if (!control_action_from_path(path, action))
        return false;

    response = handle_control_request(action, body, backend);
    return true;
}

} // namespace oribus

#endif // ORIBUS_CONTROL_API_HPP
