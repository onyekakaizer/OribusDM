/* OribusDM - PS4 download manager
 * job_status_json.hpp - serialization of one JobInfo for GET /api/status.
 *
 * Header-only so the exact JSON emitted by the web server (including the
 * v1.0.22 `link_expired` / `active_streams` fields) can be checked by the host
 * test suite without starting a socket server.
 */
#ifndef ORIBUS_JOB_STATUS_JSON_HPP
#define ORIBUS_JOB_STATUS_JSON_HPP

#include <string>

#include "idm_engine.hpp"
#include "oribus.hpp"

namespace oribus {

inline std::string job_status_json(const JobInfo &job)
{
    std::string json = "{\"id\":" + std::to_string(job.id);
    json += ",\"name\":\"" + json_escape(job.filename) + "\"";
    json += ",\"state\":\"" + std::string(job_state_name(job.state)) + "\"";
    json += ",\"done\":" + std::to_string(job.done);
    json += ",\"total\":" + std::to_string(job.total);
    json += ",\"speed\":" + std::to_string(static_cast<long long>(job.speed_bps));
    json += ",\"connections\":" + std::to_string(job.connections);
    json += ",\"error\":\"" + json_escape(job.error) + "\"";
    // A vacant latch is still serialized: both UIs poll this field to decide
    // whether to show the hot-refresh banner and to count draining sockets.
    json += ",\"link_expired\":";
    json += job.link_expired ? "true" : "false";
    json += ",\"active_streams\":" + std::to_string(job.active_streams);
    // v1.0.33: early "fresh link will boost speed" advice for the web banner.
    json += ",\"fresh_link_recommended\":";
    json += job.fresh_link_recommended ? "true" : "false";
    json += ",\"fresh_link_reason\":\"" + json_escape(job.fresh_link_reason) + "\"";
    // v1.0.25: the control API returns this snapshot immediately after
    // accepting a pause, before the workers have drained their sockets.
    json += ",\"pause_requested\":";
    json += job.pause_requested ? "true" : "false";
    json += "}";
    return json;
}

} // namespace oribus

#endif // ORIBUS_JOB_STATUS_JSON_HPP
