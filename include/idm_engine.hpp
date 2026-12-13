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

inline const char *job_state_name(JobState state)
{
    switch (state)
    {
    case JobState::Queued:      return "Queued";
    case JobState::Probing:     return "Probing";
    case JobState::Downloading: return "Downloading";
    case JobState::Paused:      return "Paused";
    case JobState::Extracting:  return "Extracting";
    case JobState::Completed:   return "Completed";
    case JobState::Failed:      return "Failed";
    case JobState::Cancelled:   return "Cancelled";
    case JobState::LinkExpired: return "Link expired";
    }
    return "Unknown";
}

// Header-inline so the host suite can assert the LinkExpired contract without
// linking the console engine.
inline bool job_state_is_active(JobState state)
{
    return state == JobState::Probing || state == JobState::Downloading ||
           state == JobState::Extracting;
}

inline bool job_state_is_finished(JobState state)
{
    // LinkExpired is intentionally NOT finished: it still owns resumable bytes
    // on disk and must survive [R2] "clear finished" / clear_finished().
    return state == JobState::Completed || state == JobState::Failed ||
           state == JobState::Cancelled;
}

// Job states that accept a live signed-URL rotation. Downloading is swapped in
// place; LinkExpired is re-queued with its saved ranges untouched. Probing is
// deliberately excluded because its in-flight probe owns the same target.
inline bool job_state_allows_hot_refresh(JobState state)
{
    return state == JobState::Downloading || state == JobState::LinkExpired;
}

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

    // v1.0.22 live hot refresh: the latch can trip while healthy sockets are
    // still draining an expired token. `active_streams` is the number of
    // requests currently inside HttpClient::fetch() (including probes).
    bool link_expired = false;
    int active_streams = 0;

    // v1.0.33: the signed URL is degrading (rejections, a collapsed stream
    // count, or a sustained drop from the session peak) while the transfer is
    // still draining. A fresh link restores full speed without a restart.
    bool fresh_link_recommended = false;
    std::string fresh_link_reason;
    // A pause request landed while the job was still downloading. The state
    // stays Downloading until the workers settle, so the API/UI use this flag
    // to show "Pausing..." instead of offering a duplicate Pause.
    bool pause_requested = false;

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

    // v1.0.22 live hot refresh: atomically rotate the target URL / headers of
    // a job that is still Downloading (or re-queue a LinkExpired one) without
    // stopping already-open TCP streams. The new link is validated with a quick
    // HEAD/range probe first, including redirect resolution and the
    // HTML-for-binary guard. Progress and every range claim are preserved.
    bool hot_refresh_url(uint64_t id, const std::string &new_url,
                         const std::string &referer, const std::string &cookie,
                         std::string &error);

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

    // v1.0.26: hand every newly completed .pkg to BGFT automatically. The
    // setting is persisted in /data/pkg/.oribusdm.conf; the hook is called on
    // the engine thread exactly once per completed package.
    bool set_auto_install_packages(bool enabled);   // false when not persisted
    bool auto_install_packages() const;
    void set_package_install_hook(std::function<bool(const JobInfo &)> hook);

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
