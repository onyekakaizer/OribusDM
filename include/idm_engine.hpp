/* OribusDM - PS4 download manager
 * idm_engine.hpp - multi-connection (IDM style) download engine.
 *
 * Files that advertise byte ranges are split across up to kMaxConnections HTTP
 * connections and
 * written concurrently into a pre-allocated file; anything else falls back to a
 * single stream. Progress is persisted in a ".state" sidecar file so multi
 * gigabyte .pkg downloads survive a pause, a crash or a console reboot.
 */
#ifndef ORIBUS_IDM_ENGINE_HPP
#define ORIBUS_IDM_ENGINE_HPP

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace oribus {

enum class JobState : int
{
    Queued = 0,
    Probing,
    Downloading,
    Paused,
    Extracting,
    Completed,
    Failed,
    Cancelled,
    // The host rejected the session link (401/403/410) or answered with a
    // document that is not the file we were downloading. The partial file and
    // its .state sidecar are deliberately kept so a fresh link can resume.
    LinkExpired
};

const char *job_state_name(JobState state);
bool job_state_is_active(JobState state);
bool job_state_is_finished(JobState state);

// Thread-safe, copyable view of a job for the UI / web API.
struct JobInfo
{
    uint64_t id = 0;
    std::string url;
    std::string filename;
    std::string path;
    std::string error;
    JobState state = JobState::Queued;
    uint64_t total = 0;
    uint64_t done = 0;
    double speed_bps = 0.0;
    int connections = 0;
    bool ranged = false;
    int http_status = 0;
    bool resumable = false;
    bool extracted = false;
    bool custom_headers = false;

    double fraction() const
    {
        if (total == 0)
            return 0.0;
        const double value = static_cast<double>(done) / static_cast<double>(total);
        return value > 1.0 ? 1.0 : value;
    }
};

class IdmEngine
{
public:
    // Opaque implementation detail, defined in idm_engine.cpp.
    struct Job;

    IdmEngine();
    ~IdmEngine();

    IdmEngine(const IdmEngine &) = delete;
    IdmEngine &operator=(const IdmEngine &) = delete;

    // Start the worker thread; restores interrupted sessions found on disk.
    bool start(const std::string &default_dir);
    void stop();
    bool running() const;

    // Queue a URL. `referer` / `cookie` are optional browser session headers
    // forwarded on the probe and on every download request.
    uint64_t enqueue(const std::string &url,
                     const std::string &dir = std::string(),
                     const std::string &referer = std::string(),
                     const std::string &cookie = std::string());

    // Replace an expired session URL (and optionally the Referer/Cookie) on a
    // paused or failed job. Completed byte ranges on disk are preserved and the
    // job is queued again, resuming exactly where it stopped.
    bool refresh_url(uint64_t id, const std::string &new_url,
                     const std::string &referer = std::string(),
                     const std::string &cookie = std::string());

    void pause(uint64_t id);
    void resume(uint64_t id);
    void cancel(uint64_t id);
    void remove(uint64_t id);

    void pause_all();
    void resume_all();
    void clear_finished();

    // Extract a completed .zip job into <target>/<archive name>/.
    bool extract(uint64_t id);

    std::vector<JobInfo> jobs() const;
    bool job_info(uint64_t id, JobInfo &out) const;

    void set_target(const std::string &dir);
    std::string target() const;

    void set_auto_extract(bool enabled);
    bool auto_extract() const;

    double total_speed_bps() const;
    int active_count() const;
    int queued_count() const;
    int finished_count() const;

    // True when a resumable ".state" sidecar exists for the target.
    bool has_resume_state(uint64_t id) const;

private:
    struct Impl;

    void process(const std::shared_ptr<Job> &job);
    void restore_sessions();

    Impl *impl_;
};

} // namespace oribus

#endif // ORIBUS_IDM_ENGINE_HPP
