/* OribusDM - PS4 download manager
 * idm_engine.cpp - 24-connection segmented downloader with resume support.
 */
#include "idm_engine.hpp"

#include "archive_extractor.hpp"
#include "async_disk_writer.hpp"
#include "boot_log.hpp"
#include "chunk_writer.hpp"
#include "chunk_plan.hpp"
#include "disk_space.hpp"
#include "download_state.hpp"
#include "fresh_link.hpp"
#include "hot_refresh.hpp"
#include "http_client.hpp"
#include "http_util.hpp"
#include "install_api.hpp"
#include "link_guard.hpp"
#include "range_scheduler.hpp"
#include "oribus.hpp"
#include "speed_meter.hpp"
#include "standby_pool.hpp"
#include "thread_util.hpp"
#include "worker_startup.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include <orbis/libkernel.h>

namespace oribus {

namespace {

constexpr int kMaxRetriesPerChunk = 6;
constexpr int kStateSaveIntervalMs = 2000;



// A tripped link latch keeps the job in Downloading for this grace period so a
// pasted replacement link can wake parked workers instead of restarting the
// job. Healthy sockets that were already inside fetch() keep draining for the
// whole window; after it expires the job settles into LinkExpired as before.
constexpr uint64_t kLinkExpiredGraceMs = 20000;

bool is_zip_archive(const std::string &path)
{
    return ends_with_ci(path, ".zip");
}

} // namespace

// ---------------------------------------------------------------------------
// Job
// ---------------------------------------------------------------------------
struct IdmEngine::Job
{
    uint64_t id = 0;

    // The request target (URL, resolved URL and browser headers) is a separate,
    // mutex-protected snapshot. Workers copy it before opening a connection, so
    // a live hot refresh swaps the next request without ever mutating a URL
    // that libSceHttp is currently parsing.
    mutable std::mutex target_mutex;
    std::string url;
    // Final URL after 301/302/303/307/308 resolution. The probe fills this so
    // the 16 workers do not each re-walk the redirect chain (GitHub Releases
    // redirects every request to objects.githubusercontent.com). Empty after a
    // restart, in which case workers fall back to `url` and follow redirects
    // themselves.
    std::string resolved_url;
    std::string dir;
    std::string filename;
    std::string path;
    std::string state_path;
    std::string error;

    // Browser session headers (optional), persisted in the .state sidecar.
    std::string referer;
    std::string cookie;

    // Incremented on every successful target swap. The finaliser uses it to
    // re-queue a job whose workers exited just as a hot refresh landed.
    std::atomic<uint64_t> target_epoch{0};
    // Bumped by refresh so retry/back-off sleeps can wake immediately.
    std::atomic<uint64_t> wake_epoch{0};
    // Monotonic timestamp of the first strike that set `link_expired`.
    std::atomic<uint64_t> link_expired_at{0};
    // Counts latch trips; lets the finaliser tell a live refresh from a plain
    // network failure without racing on the cleared latch.
    std::atomic<uint64_t> link_latch_events{0};
    // Requests currently inside HttpClient::fetch() (primary or probe).
    std::atomic<int> active_fetches{0};

    // v1.0.33 "fresh link will boost speed" advisory. The counters are fed by
    // the receive/retry paths; the monitor turns them into one flag.
    std::atomic<bool> fresh_link_recommended{false};
    std::atomic<int> fresh_link_reason{0};
    std::atomic<int> rejected_new_requests{0};
    std::atomic<int> connection_failures{0};
    std::atomic<int> standby_refill_failures{0};
    std::atomic<uint64_t> last_rejection_at{0};
    std::atomic<uint64_t> last_connection_failure_at{0};
    std::atomic<uint64_t> last_standby_failure_at{0};
    std::atomic<double> peak_speed{0.0};
    std::atomic<uint64_t> low_speed_since{0};

    // v1.0.32 lock-free telemetry: incremented by the receive sink on every
    // sceHttpReadData() result, before any scheduler or disk queue step. The
    // monitor turns the last exactly-one-second delta into raw speed, so a
    // bisection, hedge commit or socket recycle can never zero the readout.
    std::atomic<uint64_t> bytes_received{0};

    // Consecutive 401/403/410/HTML responses. Reset by any successful 2xx
    // transfer; the third back-to-back strike trips the existing refresh flow.
    std::atomic<int> expiry_strikes{0};

    // A refresh sets this so the standby warmer re-arms the new URL without
    // waiting out the initial first-warm delay.
    std::atomic<bool> warm_immediately{false};
    // Serialises .state sidecar writes between the monitor and the web thread.
    std::mutex state_mutex;

    // v1.0.24: bytes confirmed by the dedicated disk writer thread. Only these
    // intervals are persisted, so an unflushed queue block can never be
    // mistaken for downloaded data after a crash.
    DurableProgress durable;

    std::atomic<int> state{static_cast<int>(JobState::Queued)};
    std::atomic<uint64_t> total{0};
    std::atomic<uint64_t> done{0};
    std::atomic<double> speed{0.0};
    std::atomic<int> http_status{0};

    std::atomic<bool> ranged{false};
    std::atomic<bool> probed{false};
    std::atomic<bool> extract_req{false};
    std::atomic<bool> extracted{false};
    std::atomic<bool> pause_req{false};
    std::atomic<bool> cancel_req{false};
    std::atomic<bool> range_ignored{false};
    // v1.0.26: one-shot gate for Auto-Install Completed PKGs.
    AutoInstallGate auto_install_gate;

    // Host rejected the stream count (HTTP 429 / 503). Set by any worker; the
    // finaliser demotes the plan instead of failing the job.
    std::atomic<bool> throttled{false};
    std::atomic<int> throttle_status{0};

    // Ceiling for the next range plan. Defaults to kMaxConnections, is lowered
    // by a throttle demotion, and is restored from the .state sidecar so an
    // interrupted v1.0.11 (8-way) download keeps its original boundaries.
    int connection_cap = kMaxConnections;

    // The host rejected the session link or returned a different document.
    // The finaliser turns this into JobState::LinkExpired without touching the
    // partial file or its .state sidecar.
    std::atomic<bool> link_expired{false};
    std::atomic<bool> resume_refused{false};

    // The server answered a ranged request with 200 OK: we restart the job as
    // a single stream exactly once (only when there is no progress to lose).
    bool single_retry_done = false;

    int chunk_count = 1;

    // Dynamic range claims, work stealing and the reserve hedge slots.
    // Every access goes through range_mutex; the scheduler itself is plain
    // data so its arithmetic can be unit tested without threads.
    RangeScheduler ranges;
    std::mutex range_mutex;
    std::atomic<bool> range_expired{false};
    std::atomic<uint64_t> hedge_cooldown_until{0};

    HotRefreshTarget target_snapshot() const
    {
        std::lock_guard<std::mutex> guard(target_mutex);
        HotRefreshTarget target;
        target.url = url;
        target.resolved_url = resolved_url;
        target.referer = referer;
        target.cookie = cookie;
        return target;
    }

    HttpAuth auth() const
    {
        return target_snapshot().auth();
    }

    JobState get_state() const { return static_cast<JobState>(state.load()); }
    void set_state(JobState value) { state.store(static_cast<int>(value)); }
};

namespace {

void clear_expiry_strikes(IdmEngine::Job &job)
{
    job.expiry_strikes.store(0);
}

// v1.0.33: a fresh link resets every degradation signal and the session peak.
void reset_fresh_link_state(IdmEngine::Job &job)
{
    job.fresh_link_recommended.store(false);
    job.fresh_link_reason.store(0);
    job.rejected_new_requests.store(0);
    job.connection_failures.store(0);
    job.standby_refill_failures.store(0);
    job.last_rejection_at.store(0);
    job.last_connection_failure_at.store(0);
    job.last_standby_failure_at.store(0);
    job.peak_speed.store(0.0);
    job.low_speed_since.store(0);
}

bool fresh_signal_recent(uint64_t last_at, uint64_t now)
{
    return last_at != 0 && now >= last_at && now - last_at <= kFreshLinkSignalWindowMs;
}

void note_rejected_request(IdmEngine::Job &job)
{
    // Only a rejection while authenticated sockets are still draining is a
    // token-degradation signal; a lone 401 on an empty job is just LinkExpired.
    if (job.active_fetches.load() > 1)
    {
        job.rejected_new_requests.fetch_add(1);
        job.last_rejection_at.store(now_ms());
    }
}

// Set the latch only once, keeping the original timestamp so the grace window
// cannot be extended by every worker that notices the expiry.
void mark_link_expired(IdmEngine::Job &job)
{
    bool expected = false;
    if (job.link_expired.compare_exchange_strong(expected, true))
    {
        job.link_expired_at.store(now_ms());
        job.link_latch_events.fetch_add(1);

        // One toast per latch trip (not per worker): the user must know the
        // session token died even when the TV HUD is hidden behind a game.
        if (!job.filename.empty())
            notify("OribusDM: link expired - " + job.filename + " (progress saved)");
    }
}

} // namespace

// Per-worker 512 KiB blocks are queued through async_disk_writer.hpp; the
// network path never calls pwrite() or takes the range mutex per packet.

// ---------------------------------------------------------------------------
// Engine internals
// ---------------------------------------------------------------------------
struct IdmEngine::Impl
{
    mutable std::mutex mutex;
    std::vector<std::shared_ptr<Job>> jobs;

    // pthread-backed with a 1 MiB stack; std::thread + condition_variable are
    // avoided here because libc++'s timed wait is unreliable on PS4 libc.
    oribus::Thread worker;
    std::atomic<bool> running{false};
    std::atomic<bool> global_pause{false};
    std::atomic<bool> auto_unzip{true};
    std::atomic<bool> auto_install_pkgs{false};
    std::atomic<bool> http_ready{false};

    std::mutex hook_mutex;
    std::function<bool(const JobInfo &)> install_hook;

    std::string target_dir = kDataDir;
    uint64_t next_id = 1;

    std::shared_ptr<Job> find_locked(uint64_t id) const
    {
        for (const auto &job : jobs)
            if (job->id == id)
                return job;
        return nullptr;
    }

    bool has_path_locked(const std::string &path) const
    {
        for (const auto &job : jobs)
            if (job->path == path)
                return true;
        return false;
    }

    // The worker polls at 100 ms, so a wake-up is simply the next iteration.
    void wake() {}
};

// ---------------------------------------------------------------------------
// State persistence helpers
// ---------------------------------------------------------------------------
namespace {

// Header values must never contain CR/LF: they come from the web UI and would
// otherwise be able to inject extra header lines.
std::string clean_header_value(const std::string &value)
{
    std::string out;
    out.reserve(value.size());

    for (char c : value)
    {
        const unsigned char uc = static_cast<unsigned char>(c);
        if (uc >= 0x20 && uc != 0x7f)
            out.push_back(c);
    }

    return trim(out);
}

void save_job_state(IdmEngine::Job &job)
{
    if (job.state_path.empty())
        return;

    // The monitor thread saves every 2 s; a hot refresh can rewrite the sidecar
    // at any moment. One writer at a time keeps the magic line / URL coherent.
    std::lock_guard<std::mutex> state_guard(job.state_mutex);

    const HotRefreshTarget target = job.target_snapshot();

    DownloadState state;
    state.url = target.url;
    state.filename = job.filename;
    state.referer = target.referer;
    state.cookie = target.cookie;
    state.total = job.total.load();
    state.ranged = job.ranged.load();
    state.connections = job.chunk_count > 0 ? job.chunk_count : 1;

    // v1.0.24: only disk-confirmed intervals are persisted. The live
    // RangeScheduler advances on enqueue for UI/steal purposes, but a queued
    // 512 KiB block still sitting in RAM must never appear in the sidecar.
    const std::vector<std::pair<uint64_t, uint64_t>> intervals = job.durable.intervals();
    state.has_ranges = true;
    const size_t count = intervals.size() > static_cast<size_t>(kMaxDoneRanges)
                             ? static_cast<size_t>(kMaxDoneRanges)
                             : intervals.size();
    state.done_range_count = static_cast<int>(count);
    for (size_t i = 0; i < count; ++i)
    {
        state.done_range_start[i] = intervals[i].first;
        state.done_range_end[i] = intervals[i].second;
    }

    if (!write_text_file(job.state_path, serialize_download_state(state)))
        ORIBUS_LOG_WARN("could not persist state for %s", job.filename.c_str());
}

bool load_job_state(IdmEngine::Job &job)
{
    std::string data;
    {
        std::lock_guard<std::mutex> state_guard(job.state_mutex);
        if (!read_text_file(job.state_path, data))
            return false;
    }

    DownloadState state;
    std::string error;
    if (!parse_download_state(data, state, &error))
    {
        ORIBUS_LOG_WARN("ignoring state file %s: %s", job.state_path.c_str(), error.c_str());
        return false;
    }

    if (state.url != job.target_snapshot().url)
        return false;

    const uint64_t total = job.total.load();
    if (total != 0 && state.total != 0 && state.total != total)
        return false;

    std::vector<std::pair<uint64_t, uint64_t>> completed;

    if (state.has_ranges)
    {
        for (int i = 0; i < state.done_range_count; ++i)
            completed.push_back({state.done_range_start[i], state.done_range_end[i]});
    }
    else
    {
        // Legacy fixed-plan sidecar: rebuild the completed intervals from the
        // saved chunk offsets and the plan those offsets belong to.
        const int legacy = state.connections < 1
                               ? 1
                               : (state.connections > kMaxConnections ? kMaxConnections
                                                                      : state.connections);
        const ChunkPlan plan = plan_chunks(total, state.ranged, legacy);
        if (plan.count != state.connections)
            return false;

        for (int i = 0; i < plan.count; ++i)
        {
            const uint64_t span = plan.end[i] == UINT64_MAX
                                      ? UINT64_MAX
                                      : plan.end[i] - plan.start[i] + 1;
            const uint64_t done = std::min(state.chunk_done[i], span);
            if (done > 0)
                completed.push_back({plan.start[i], plan.start[i] + done});
        }
    }

    // Only a genuinely ranged download may be split back into parallel
    // claims; a single-stream sidecar must resume as one sequential stream.
    const bool can_range = state.ranged && total >= kMinRangedSize;
    if (!can_range && completed.size() > 1)
    {
        ORIBUS_LOG_WARN("state file %s has a multi-range single stream", job.state_path.c_str());
        return false;
    }

    uint64_t done = 0;
    {
        std::lock_guard<std::mutex> guard(job.range_mutex);
        if (!job.ranges.restore(total, completed,
                                can_range ? kMaxConnections : 1))
        {
            ORIBUS_LOG_WARN("state file %s has unusable ranges", job.state_path.c_str());
            return false;
        }
        job.chunk_count = job.ranges.count();
        done = job.ranges.total_done();
    }
    if (job.chunk_count < 1)
        job.chunk_count = 1;

    // The sidecar is already durable: seed the async watermark with exactly
    // these intervals so the first 2 s save cannot fall back to empty.
    job.durable.seed(completed);

    // Headers are part of the session: resume with exactly what worked before.
    if (!state.referer.empty())
        job.referer = state.referer;
    if (!state.cookie.empty())
        job.cookie = state.cookie;

    job.ranged.store(can_range);
    job.done.store(done);
    job.probed.store(true);
    return true;
}

void remove_state_file(IdmEngine::Job &job)
{
    if (!job.state_path.empty() && file_exists(job.state_path))
        remove_file(job.state_path);
}

// Durability without stalling the queue: fsync() on a multi-gigabyte package
// can take seconds and used to freeze the speed readout right at 100%. The
// sidecar is removed only after a successful sync, so a power loss before it
// completes leaves a fully-covered .state file that restore_sessions() drops.
void sync_close_in_background(int fd, const std::string &state_path)
{
    if (fd < 0)
        return;

    auto work = [fd, state_path]() {
        if (fsync(fd) != 0)
        {
            ORIBUS_LOG_WARN("final fsync failed (errno=%d); keeping %s", errno,
                            state_path.empty() ? "(no sidecar)" : state_path.c_str());
        }
        else if (!state_path.empty() && file_exists(state_path))
        {
            remove_file(state_path);
        }
        close(fd);
    };

    oribus::Thread thread;
    if (thread.start("oribus-fsync", work, 128 * 1024))
    {
        thread.detach();
        return;
    }

    work();
}

// Fill the job's chunk table from the shared range planner. The cap is normally
// kMaxConnections, but it is lowered by a throttle demotion and restored from a
// pre-v1.0.12 state file (which was planned 8-way) so the recorded offsets stay
// valid instead of being re-mapped onto different boundaries.
void apply_chunk_plan(IdmEngine::Job &job)
{
    int cap = job.connection_cap;
    if (cap < 1)
        cap = 1;
    if (cap > kMaxConnections)
        cap = kMaxConnections;

    std::lock_guard<std::mutex> guard(job.range_mutex);
    job.ranges.reset(job.total.load(), job.ranged.load() ? cap : 1);
    job.chunk_count = job.ranges.count();
    if (job.chunk_count < 1)
        job.chunk_count = 1;
}

std::string unique_destination(const std::string &dir, const std::string &filename)
{
    std::string candidate = path_join(dir, filename);
    if (!file_exists(candidate) && !file_exists(candidate + ".state"))
        return candidate;

    const std::string base = filename;
    std::string stem = base;
    std::string extension;
    const size_t dot = base.find_last_of('.');
    if (dot != std::string::npos && dot > 0)
    {
        stem = base.substr(0, dot);
        extension = base.substr(dot);
    }

    for (int counter = 1; counter < 1000; ++counter)
    {
        char suffix[16];
        snprintf(suffix, sizeof(suffix), " (%d)", counter);
        candidate = path_join(dir, stem + suffix + extension);
        if (!file_exists(candidate) && !file_exists(candidate + ".state"))
            return candidate;
    }

    return path_join(dir, filename);
}

// Scan a directory for ".state" sidecars left by a previous run.
std::vector<std::string> find_state_files(const std::string &dir)
{
    std::vector<std::string> results;
    if (!dir_exists(dir))
        return results;

    DIR *handle = opendir(dir.c_str());
    if (!handle)
        return results;

    struct dirent *entry = nullptr;
    while ((entry = readdir(handle)) != nullptr)
    {
        const std::string name = entry->d_name;
        if (name == "." || name == "..")
            continue;
        if (!ends_with_ci(name, ".state"))
            continue;
        results.push_back(path_join(dir, name));
    }

    closedir(handle);
    return results;
}

enum class WorkerCode
{
    Ok = 0,
    Cancelled,
    Paused,
    Failed
};

} // namespace

// ---------------------------------------------------------------------------
// IdmEngine - lifecycle
// ---------------------------------------------------------------------------
IdmEngine::IdmEngine() : impl_(new Impl()) {}

IdmEngine::~IdmEngine()
{
    stop();
    delete impl_;
}

bool IdmEngine::start(const std::string &default_dir)
{
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->running.load())
            return true;

        if (!default_dir.empty())
            impl_->target_dir = default_dir;

        make_dirs(impl_->target_dir);
        make_dirs(kDataDir);

        // v1.0.26: restore the Auto-Install toggle before any job can finish.
        AutoInstallConfig auto_install;
        if (load_auto_install_config(kAutoInstallConfigPath, auto_install))
            impl_->auto_install_pkgs.store(auto_install.enabled);

        impl_->running.store(true);
    }

    impl_->http_ready.store(HttpClient::init());

    restore_sessions();

    const bool worker_started = impl_->worker.start("oribus-engine", [this]() {
      try
      {
        while (impl_->running.load())
        {
            std::shared_ptr<Job> job;

            if (impl_->global_pause.load())
            {
                sceKernelUsleep(150 * 1000);
                continue;
            }

            {
                std::lock_guard<std::mutex> guard(impl_->mutex);

                for (const auto &candidate : impl_->jobs)
                {
                    const JobState state = candidate->get_state();
                    if (state == JobState::Queued ||
                        (state == JobState::Completed && candidate->extract_req.load()))
                    {
                        job = candidate;
                        break;
                    }
                }
            }

            if (!job)
            {
                // Idle poll: cheap, and immune to the console's condition
                // variable implementation.
                sceKernelUsleep(100 * 1000);
                continue;
            }

            if (job->extract_req.load() && job->get_state() == JobState::Completed)
            {
                job->extract_req.store(false);
                job->set_state(JobState::Extracting);

                const std::string parent = job->path.empty()
                                               ? impl_->target_dir
                                               : path_dirname(job->path);
                const std::string stem = job->path.empty()
                                             ? std::string("archive")
                                             : path_basename(job->path).substr(
                                                   0, path_basename(job->path).find_last_of('.') == std::string::npos
                                                          ? path_basename(job->path).size()
                                                          : path_basename(job->path).find_last_of('.'));
                const std::string destination = path_join(parent, stem);

                ExtractStats stats;
                std::string error;
                if (extract_zip_archive(job->path, destination, stats, error))
                {
                    job->extracted.store(true);
                    job->error.clear();
                    ORIBUS_LOG_INFO("extracted %llu file(s) from %s into %s",
                                    static_cast<unsigned long long>(stats.files),
                                    job->filename.c_str(), destination.c_str());
                    notify(std::string("OribusDM: extracted ") + job->filename);
                }
                else
                {
                    job->error = error;
                    ORIBUS_LOG_ERROR("extraction of %s failed: %s", job->filename.c_str(), error.c_str());
                }
                job->set_state(JobState::Completed);
                continue;
            }

            process(job);
        }
      }
      catch (const std::exception &error)
      {
          ORIBUS_LOG_ERROR("download engine thread aborted: %s", error.what());
          boot_log_note("engine thread exception: %s", error.what());
      }
      catch (...)
      {
          ORIBUS_LOG_ERROR("download engine thread aborted (unknown exception)");
          boot_log_note("engine thread exception (unknown)");
      }
    });

    if (!worker_started)
    {
        ORIBUS_LOG_ERROR("could not start the download engine thread");
        boot_log_note("engine thread could not be created");
        impl_->running.store(false);
        return false;
    }

    ORIBUS_LOG_INFO("download engine started, target %s", impl_->target_dir.c_str());
    return true;
}

void IdmEngine::stop()
{
    if (!impl_)
        return;

    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (!impl_->running.load())
            return;
        impl_->running.store(false);
        for (auto &job : impl_->jobs)
        {
            job->cancel_req.store(true);
            job->pause_req.store(false);
        }
    }

    impl_->worker.join();

    impl_->http_ready.store(false);
}

bool IdmEngine::running() const
{
    return impl_ && impl_->running.load();
}

// ---------------------------------------------------------------------------
// IdmEngine - queue management
// ---------------------------------------------------------------------------
uint64_t IdmEngine::enqueue(const std::string &url, const std::string &dir,
                            const std::string &referer, const std::string &cookie)
{
    const std::string trimmed = trim(url);
    if (!is_http_url(trimmed))
    {
        ORIBUS_LOG_WARN("rejected non-HTTP URL: %s", trimmed.c_str());
        return 0;
    }

    auto job = std::make_shared<Job>();
    job->url = trimmed;
    job->filename = filename_from_url(trimmed);

    job->referer = clean_header_value(referer);
    job->cookie = clean_header_value(cookie);

    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        job->id = impl_->next_id++;
        job->dir = dir.empty() ? impl_->target_dir : dir;
        impl_->jobs.push_back(job);
    }

    ORIBUS_LOG_INFO("queued job %llu: %s%s", static_cast<unsigned long long>(job->id),
                    trimmed.c_str(),
                    (!job->referer.empty() || !job->cookie.empty()) ? "  [with session headers]" : "");
    impl_->wake();
    return job->id;
}

bool IdmEngine::refresh_url(uint64_t id, const std::string &new_url,
                            const std::string &referer, const std::string &cookie)
{
    const std::string trimmed = trim(new_url);
    if (!is_http_url(trimmed))
    {
        ORIBUS_LOG_WARN("refresh_url rejected a non-HTTP URL: %s", trimmed.c_str());
        return false;
    }

    std::lock_guard<std::mutex> lock(impl_->mutex);
    auto job = impl_->find_locked(id);
    if (!job)
    {
        ORIBUS_LOG_WARN("refresh_url: job %llu does not exist", static_cast<unsigned long long>(id));
        return false;
    }

    const JobState state = job->get_state();

    // Only settled jobs can be refreshed safely: rewriting the URL while its
    // workers are reading it would be a data race.
    if (job_state_is_active(state))
    {
        ORIBUS_LOG_WARN("refresh_url: job %llu is still running, pause it first",
                        static_cast<unsigned long long>(id));
        return false;
    }

    if (state == JobState::Completed)
    {
        ORIBUS_LOG_WARN("refresh_url: job %llu is already complete",
                        static_cast<unsigned long long>(id));
        return false;
    }

    const std::string previous_url = job->target_snapshot().url;

    {
        std::lock_guard<std::mutex> target_guard(job->target_mutex);
        job->url = trimmed;
        if (!referer.empty())
            job->referer = clean_header_value(referer);
        if (!cookie.empty())
            job->cookie = clean_header_value(cookie);
        job->resolved_url.clear();
    }

    // Rewrite the sidecar so the resume loads against the fresh URL, keeping
    // every recorded chunk offset. The partial file itself is never touched.
    bool state_rewritten = false;
    if (!job->state_path.empty())
    {
        save_job_state(*job);
        state_rewritten = true;
    }

    job->target_epoch.fetch_add(1);
    job->wake_epoch.fetch_add(1);
    job->range_ignored.store(false);
    job->single_retry_done = false;
    job->pause_req.store(false);
    job->cancel_req.store(false);
    // A fresh link clears the single-strike latch so stealing/hedging resumes.
    job->link_expired.store(false);
    job->link_expired_at.store(0);
    job->range_expired.store(false);
    job->hedge_cooldown_until.store(0);
    job->http_status.store(0);
    job->expiry_strikes.store(0);
    job->error.clear();
    job->speed.store(0.0);
    job->set_state(JobState::Queued);

    // v1.0.32: the old URL's warm sockets are dead weight. Flush them and ask
    // the warmer to re-arm the new URL immediately when process() restarts.
    HttpClient::clear_standby_connections();
    job->warm_immediately.store(true);
    reset_fresh_link_state(*job);

    const HotRefreshTarget refreshed = job->target_snapshot();
    ORIBUS_LOG_INFO("job %llu refreshed: %s -> %s (%s, state %s)",
                    static_cast<unsigned long long>(id), previous_url.c_str(), trimmed.c_str(),
                    (!refreshed.referer.empty() || !refreshed.cookie.empty())
                        ? "with session headers"
                        : "no session headers",
                    state_rewritten ? "rewritten" : "none");
    boot_log_note("[download] job %llu link refreshed, resuming with %llu/%llu bytes",
                  static_cast<unsigned long long>(id),
                  static_cast<unsigned long long>(job->done.load()),
                  static_cast<unsigned long long>(job->total.load()));

    impl_->wake();
    return true;
}

bool IdmEngine::hot_refresh_url(uint64_t id, const std::string &new_url,
                                const std::string &referer, const std::string &cookie,
                                std::string &error)
{
    error.clear();

    const std::string trimmed = trim(new_url);
    if (trimmed.empty())
    {
        error = "missing url";
        return false;
    }
    if (!is_http_url(trimmed))
    {
        error = "new link must start with http:// or https://";
        ORIBUS_LOG_WARN("hot refresh rejected a non-HTTP URL: %s", trimmed.c_str());
        return false;
    }

    std::shared_ptr<Job> job;
    JobState state = JobState::Queued;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        job = impl_->find_locked(id);
        if (!job)
        {
            error = "job does not exist";
            return false;
        }
        state = job->get_state();
    }

    if (!job_state_allows_hot_refresh(state))
    {
        error = (state == JobState::Completed)
                    ? "job is already complete"
                    : "job is not downloading or link-expired";
        ORIBUS_LOG_WARN("hot refresh: job %llu is not eligible (%s)",
                        static_cast<unsigned long long>(id), job_state_name(state));
        return false;
    }

    const HotRefreshTarget existing = job->target_snapshot();
    const uint64_t epoch_before = job->target_epoch.load();

    // Probe BEFORE touching the live target: an invalid/HTML/expired link must
    // leave the running job exactly as it was. The probe follows redirects and
    // exercises the same HTML-for-binary guard as the normal startup path.
    HttpAuth probe_auth = existing.auth();
    const std::string clean_referer = sanitize_header_value(referer);
    const std::string clean_cookie = sanitize_header_value(cookie);
    if (!clean_referer.empty())
        probe_auth.referer = clean_referer;
    if (!clean_cookie.empty())
        probe_auth.cookie = clean_cookie;

    UrlInfo probe;
    const bool probe_ok = HttpClient::probe(trimmed, probe, probe_auth);

    HotRefreshState current;
    current.target = existing;
    current.link_expired = job->link_expired.load();
    current.range_expired = job->range_expired.load();
    current.hedge_cooldown_until = job->hedge_cooldown_until.load();
    current.http_status = job->http_status.load();
    current.total = job->total.load();
    current.done = job->done.load();
    current.active_streams = job->active_fetches.load();
    {
        std::lock_guard<std::mutex> guard(job->range_mutex);
        current.claim_count = job->ranges.count();
        current.remaining_bytes = job->ranges.total_remaining();
    }
    current.target_epoch = epoch_before;

    const HotRefreshResult plan =
        plan_hot_refresh(current, trimmed, referer, cookie, probe, job->filename);
    if (!plan.ok || !probe_ok)
    {
        error = plan.ok ? (probe.error.empty() ? "could not validate the new link"
                                               : probe.error)
                        : plan.error;
        ORIBUS_LOG_WARN("hot refresh rejected for job %llu: %s",
                        static_cast<unsigned long long>(id), error.c_str());
        boot_log_note("[download] job %llu hot refresh rejected: %s",
                      static_cast<unsigned long long>(id), error.c_str());
        return false;
    }

    // The probe can take a moment; the job may have finished or been cancelled
    // while it ran. Re-check before touching a completed/cancelled target.
    const JobState state_after_probe = job->get_state();
    if (state_after_probe != JobState::Downloading &&
        state_after_probe != JobState::LinkExpired)
    {
        error = "job finished while the new link was being validated";
        ORIBUS_LOG_WARN("hot refresh: job %llu changed state to %s during the probe",
                        static_cast<unsigned long long>(id), job_state_name(state_after_probe));
        return false;
    }

    // Atomic target swap: everything a worker can observe is replaced under one
    // lock, while sockets already inside fetch() keep the snapshot they copied.
    {
        std::lock_guard<std::mutex> target_guard(job->target_mutex);
        job->url = plan.next.target.url;
        job->resolved_url = plan.next.target.resolved_url;
        job->referer = plan.next.target.referer;
        job->cookie = plan.next.target.cookie;
    }

    job->link_expired.store(false);
    job->link_expired_at.store(0);
    job->range_expired.store(false);
    job->hedge_cooldown_until.store(0);
    job->http_status.store(0);
    job->resume_refused.store(false);
    job->range_ignored.store(false);
    job->expiry_strikes.store(0);
    job->error.clear();
    job->target_epoch.store(plan.next.target_epoch);
    job->wake_epoch.fetch_add(1);

    // v1.0.32: flush the standby sockets that were handshaked for the expired
    // URL and re-warm the pool for the new one without the initial delay.
    HttpClient::clear_standby_connections();
    job->warm_immediately.store(true);
    reset_fresh_link_state(*job);

    // Persist the fresh URL with the current completed intervals. A job that
    // already settled into LinkExpired must load this sidecar without being
    // rejected by its URL comparison.
    if (!job->state_path.empty())
        save_job_state(*job);

    if (state == JobState::LinkExpired || job->get_state() == JobState::LinkExpired)
    {
        // No workers own this job any more: re-queue it. process() restores the
        // sidecar and resumes from the exact completed byte ranges.
        job->pause_req.store(false);
        job->cancel_req.store(false);
        job->set_state(JobState::Queued);
        impl_->global_pause.store(false);
    }

    ORIBUS_LOG_INFO("job %llu hot-refreshed live: %s -> %s (%s, done=%s, streams=%d)",
                    static_cast<unsigned long long>(id), existing.url.c_str(),
                    plan.next.target.url.c_str(),
                    (!plan.next.target.referer.empty() || !plan.next.target.cookie.empty())
                        ? "with session headers"
                        : "no session headers",
                    format_bytes(job->done.load()).c_str(), job->active_fetches.load());
    boot_log_note("[download] job %llu hot-refreshed live, %d stream(s) still draining",
                  static_cast<unsigned long long>(id), job->active_fetches.load());

    impl_->wake();
    return true;
}

void IdmEngine::pause(uint64_t id)
{
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        auto job = impl_->find_locked(id);
        if (!job)
            return;

        const JobState state = job->get_state();
        if (state == JobState::Queued)
        {
            job->set_state(JobState::Paused);
        }
        else if (state == JobState::Probing || state == JobState::Downloading)
        {
            job->pause_req.store(true);
        }
    }
    impl_->wake();
}

void IdmEngine::resume(uint64_t id)
{
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        auto job = impl_->find_locked(id);
        if (!job)
            return;

        const JobState state = job->get_state();
        if (state == JobState::Paused || state == JobState::Failed ||
            state == JobState::Cancelled || state == JobState::LinkExpired)
        {
            job->pause_req.store(false);
            job->cancel_req.store(false);
            job->link_expired.store(false);
            job->link_expired_at.store(0);
            job->range_expired.store(false);
            job->hedge_cooldown_until.store(0);
            job->error.clear();
            job->set_state(JobState::Queued);
            impl_->global_pause.store(false);
        }
    }
    impl_->wake();
}

void IdmEngine::cancel(uint64_t id)
{
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        auto job = impl_->find_locked(id);
        if (!job)
            return;

        const JobState state = job->get_state();
        if (state == JobState::Queued || state == JobState::Paused ||
            state == JobState::Failed || state == JobState::LinkExpired)
        {
            // Explicit user cancel is the ONLY path allowed to unlink the
            // partial file and its .state sidecar.
            job->set_state(JobState::Cancelled);
            if (!job->path.empty())
            {
                remove_file(job->path);
                remove_state_file(*job);
            }
        }
        else
        {
            job->cancel_req.store(true);
        }
    }
    impl_->wake();
}

void IdmEngine::remove(uint64_t id)
{
    std::lock_guard<std::mutex> lock(impl_->mutex);
    for (auto it = impl_->jobs.begin(); it != impl_->jobs.end(); ++it)
    {
        if ((*it)->id != id)
            continue;

        if (job_state_is_active((*it)->get_state()))
            (*it)->cancel_req.store(true);

        impl_->jobs.erase(it);
        break;
    }
}

void IdmEngine::pause_all()
{
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->global_pause.store(true);
        for (auto &job : impl_->jobs)
        {
            const JobState state = job->get_state();
            if (state == JobState::Queued)
                job->set_state(JobState::Paused);
            else if (state == JobState::Probing || state == JobState::Downloading)
                job->pause_req.store(true);
        }
    }
    impl_->wake();
}

void IdmEngine::resume_all()
{
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->global_pause.store(false);
        for (auto &job : impl_->jobs)
        {
            const JobState state = job->get_state();
            if (state == JobState::Paused || state == JobState::Failed ||
                state == JobState::LinkExpired)
            {
                job->pause_req.store(false);
                job->cancel_req.store(false);
                job->link_expired.store(false);
                job->link_expired_at.store(0);
                job->range_expired.store(false);
                job->hedge_cooldown_until.store(0);
                job->error.clear();
                job->set_state(JobState::Queued);
            }
        }
    }
    impl_->wake();
}

void IdmEngine::clear_finished()
{
    // [R2] is a queue cleanup only: completed and failed entries disappear from
    // the list, and no file or .state sidecar on disk is ever touched. Paused,
    // link-expired, cancelled and live jobs survive.
    std::lock_guard<std::mutex> lock(impl_->mutex);
    for (auto it = impl_->jobs.begin(); it != impl_->jobs.end();)
    {
        const JobState state = (*it)->get_state();
        if (state == JobState::Completed || state == JobState::Failed)
            it = impl_->jobs.erase(it);
        else
            ++it;
    }
}

bool IdmEngine::extract(uint64_t id)
{
    std::lock_guard<std::mutex> lock(impl_->mutex);
    auto job = impl_->find_locked(id);
    if (!job || job->get_state() != JobState::Completed)
        return false;
    if (!is_zip_archive(job->path))
        return false;

    job->extract_req.store(true);
    impl_->wake();
    return true;
}

// ---------------------------------------------------------------------------
// IdmEngine - queries
// ---------------------------------------------------------------------------
std::vector<JobInfo> IdmEngine::jobs() const
{
    std::lock_guard<std::mutex> lock(impl_->mutex);
    std::vector<JobInfo> result;
    result.reserve(impl_->jobs.size());

    for (const auto &job : impl_->jobs)
    {
        JobInfo info;
        info.id = job->id;
        const HotRefreshTarget target = job->target_snapshot();
        info.url = target.url;
        info.filename = job->filename.empty() ? filename_from_url(target.url) : job->filename;
        info.path = job->path;
        info.error = job->error;
        info.state = job->get_state();
        info.total = job->total.load();
        info.done = job->done.load();
        info.speed_bps = job->speed.load();
        info.connections = job->chunk_count;
        info.ranged = job->ranged.load();
        info.http_status = job->http_status.load();
        info.resumable = !job->state_path.empty() && file_exists(job->state_path);
        info.extracted = job->extracted.load();
        info.custom_headers = !target.referer.empty() || !target.cookie.empty();
        info.link_expired = job->link_expired.load();
        info.active_streams = job->active_fetches.load();
        info.fresh_link_recommended = job->fresh_link_recommended.load();
        info.fresh_link_reason = fresh_link_reason_text(
            static_cast<FreshLinkReason>(job->fresh_link_reason.load()));
        info.pause_requested = job->pause_req.load();
        result.push_back(info);
    }

    return result;
}

bool IdmEngine::job_info(uint64_t id, JobInfo &out) const
{
    const std::vector<JobInfo> all = jobs();
    for (const auto &info : all)
    {
        if (info.id == id)
        {
            out = info;
            return true;
        }
    }
    return false;
}

void IdmEngine::set_target(const std::string &dir)
{
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->target_dir = dir;
    make_dirs(impl_->target_dir);
}

std::string IdmEngine::target() const
{
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->target_dir;
}

void IdmEngine::set_auto_extract(bool enabled)
{
    impl_->auto_unzip.store(enabled);
}

bool IdmEngine::auto_extract() const
{
    return impl_->auto_unzip.load();
}

bool IdmEngine::set_auto_install_packages(bool enabled)
{
    impl_->auto_install_pkgs.store(enabled);

    AutoInstallConfig config;
    config.enabled = enabled;

    std::string error;
    const bool persisted = save_auto_install_config(kAutoInstallConfigPath, config, &error);
    if (!persisted)
        ORIBUS_LOG_WARN("[install] auto-install setting not persisted: %s", error.c_str());
    else
        ORIBUS_LOG_INFO("[install] auto-install completed PKGs -> %s",
                        enabled ? "on" : "off");

    boot_log_note("[install] auto-install completed PKGs -> %s (persisted=%d)",
                  enabled ? "on" : "off", persisted ? 1 : 0);
    return persisted;
}

bool IdmEngine::auto_install_packages() const
{
    return impl_->auto_install_pkgs.load();
}

void IdmEngine::set_package_install_hook(std::function<bool(const JobInfo &)> hook)
{
    std::lock_guard<std::mutex> guard(impl_->hook_mutex);
    impl_->install_hook = std::move(hook);
}

double IdmEngine::total_speed_bps() const
{
    std::lock_guard<std::mutex> lock(impl_->mutex);
    double total = 0.0;
    for (const auto &job : impl_->jobs)
        if (job_state_is_active(job->get_state()))
            total += job->speed.load();
    return total;
}

int IdmEngine::active_count() const
{
    std::lock_guard<std::mutex> lock(impl_->mutex);
    int count = 0;
    for (const auto &job : impl_->jobs)
        if (job_state_is_active(job->get_state()))
            ++count;
    return count;
}

int IdmEngine::queued_count() const
{
    std::lock_guard<std::mutex> lock(impl_->mutex);
    int count = 0;
    for (const auto &job : impl_->jobs)
        if (job->get_state() == JobState::Queued)
            ++count;
    return count;
}

int IdmEngine::finished_count() const
{
    std::lock_guard<std::mutex> lock(impl_->mutex);
    int count = 0;
    for (const auto &job : impl_->jobs)
        if (job_state_is_finished(job->get_state()))
            ++count;
    return count;
}

bool IdmEngine::has_resume_state(uint64_t id) const
{
    std::lock_guard<std::mutex> lock(impl_->mutex);
    auto job = impl_->find_locked(id);
    return job && !job->state_path.empty() && file_exists(job->state_path);
}

// ---------------------------------------------------------------------------
// Session restore
// ---------------------------------------------------------------------------
void IdmEngine::restore_sessions()
{
    std::vector<std::string> roots;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        roots.push_back(impl_->target_dir);
    }
    roots.push_back(kDataDir);
    const std::string usb = usb_mount_point();
    if (!usb.empty())
        roots.push_back(usb);

    int restored = 0;

    for (const std::string &root : roots)
    {
        for (const std::string &state_file : find_state_files(root))
        {
            std::string data;
            if (!read_text_file(state_file, data))
                continue;

            DownloadState state;
            std::string parse_error;
            if (!parse_download_state(data, state, &parse_error))
            {
                ORIBUS_LOG_WARN("discarding unreadable state file %s: %s",
                                state_file.c_str(), parse_error.c_str());
                continue;
            }

            const std::string url = state.url;
            const uint64_t size = state.total;
            const int conns = state.connections;

            if (url.empty() || !is_http_url(url))
                continue;

            const std::string target_path = state_file.substr(0, state_file.size() - 6);
            if (!file_exists(target_path))
                continue;

            auto job = std::make_shared<Job>();
            job->url = url;
            job->dir = root;
            job->path = target_path;
            job->state_path = state_file;
            job->filename = path_basename(target_path);
            job->referer = state.referer;
            job->cookie = state.cookie;
            job->total.store(size);
            job->ranged.store(conns > 1 && size >= kMinRangedSize);
            job->probed.store(true);

            // The sidecar is authoritative: v1.0.17 files carry merged
            // completed intervals (splits and hedges included) and older files
            // carry a fixed chunk map, which load_job_state converts. No plan is
            // applied first, so saved offsets are never re-mapped.
            if (!load_job_state(*job))
            {
                ORIBUS_LOG_WARN("discarding unreadable state file %s", state_file.c_str());
                continue;
            }

            // A sidecar that already covers every byte only survives when the
            // process died before the background fsync removed it.
            if (job->total.load() > 0 && job->done.load() >= job->total.load())
            {
                ORIBUS_LOG_INFO("dropping completed sidecar %s", state_file.c_str());
                remove_state_file(*job);
                continue;
            }

            {
                std::lock_guard<std::mutex> lock(impl_->mutex);
                if (impl_->has_path_locked(target_path))
                    continue;
                job->id = impl_->next_id++;
                job->set_state(JobState::Paused);
                impl_->jobs.push_back(job);
            }

            ++restored;
            ORIBUS_LOG_INFO("restored interrupted download %s (%llu/%llu bytes)",
                            job->filename.c_str(),
                            static_cast<unsigned long long>(job->done.load()),
                            static_cast<unsigned long long>(job->total.load()));
        }
    }

    if (restored > 0)
        notify("OribusDM: " + std::to_string(restored) + " download(s) ready to resume");
}

// ---------------------------------------------------------------------------
// IdmEngine - download pipeline
// ---------------------------------------------------------------------------
void IdmEngine::process(const std::shared_ptr<Job> &job)
{
    job->pause_req.store(false);
    job->link_expired.store(false);
    job->link_expired_at.store(0);
    job->resume_refused.store(false);
    job->range_expired.store(false);
    job->hedge_cooldown_until.store(0);

    // --- Probe -------------------------------------------------------------
    if (!job->probed.load())
    {
        job->set_state(JobState::Probing);

        if (!impl_->http_ready.load())
        {
            job->error = "network stack unavailable";
            job->set_state(JobState::Failed);
            return;
        }

        const HotRefreshTarget probe_target = job->target_snapshot();
        UrlInfo info;
        if (!HttpClient::probe(probe_target.url, info, probe_target.auth()))
        {
            job->error = info.error.empty() ? "could not query the server" : info.error;
            job->http_status.store(info.status);
            ORIBUS_LOG_ERROR("probe failed for %s: %s", probe_target.url.c_str(),
                             job->error.c_str());
            job->set_state(JobState::Failed);
            return;
        }

        job->http_status.store(info.status);
        job->total.store(info.content_length_known ? info.content_length : 0);
        job->ranged.store(info.content_length_known &&
                          info.content_length >= kMinRangedSize &&
                          (info.accept_ranges || info.range_verified));

        const std::string resolved = info.filename.empty() ? filename_from_url(info.final_url)
                                                           : info.filename;
        job->filename = sanitize_filename(resolved);

        if (!info.final_url.empty() && info.final_url != probe_target.url)
        {
            {
                std::lock_guard<std::mutex> target_guard(job->target_mutex);
                job->resolved_url = info.final_url;
            }
            ORIBUS_LOG_INFO("resolved %s -> %s", probe_target.url.c_str(),
                            info.final_url.c_str());
        }

        // The free-space decision needs to know whether a .state sidecar will
        // resume an already-allocated file, so it happens below, after the
        // plan and the state load. Only the destination name is chosen here.

        job->path = unique_destination(job->dir, job->filename);
        job->state_path = job->path + ".state";
        job->probed.store(true);
    }
    else if (job->path.empty())
    {
        job->path = unique_destination(job->dir, job->filename);
        job->state_path = job->path + ".state";
    }

    make_dirs(path_dirname(job->path));

    if (job->cancel_req.load())
    {
        job->set_state(JobState::Cancelled);
        return;
    }

    // --- Resume / planning ------------------------------------------------
    bool resumed = false;
    if (file_exists(job->state_path))
        resumed = load_job_state(*job);

    if (!resumed)
    {
        apply_chunk_plan(*job);
        job->done.store(0);
        job->durable.reset();
        remove_state_file(*job);
    }

    const uint64_t total = job->total.load();

    // --- Pre-flight free-space check --------------------------------------
    if (!resumed && total > 0)
    {
        const uint64_t available = free_space(job->dir);
        if (!space_allows_download(total, available))
        {
            job->error = insufficient_space_message(total, available);
            ORIBUS_LOG_ERROR("%s: %s (dir %s)", job->filename.c_str(), job->error.c_str(),
                             job->dir.c_str());
            boot_log_note("[download] %s rejected before start: %s",
                          job->filename.c_str(), job->error.c_str());
            job->set_state(JobState::Failed);
            return;
        }
    }

    // --- Open + preallocate ----------------------------------------------
    const int fd = open(job->path.c_str(), O_RDWR | O_CREAT, 0666);
    if (fd < 0)
    {
        job->error = "cannot create " + job->path;
        ORIBUS_LOG_ERROR("%s (errno=%d)", job->error.c_str(), errno);
        job->set_state(JobState::Failed);
        return;
    }

    if (should_preallocate(resumed, total))
    {
        if (preallocate_fd(fd, total))
        {
            ORIBUS_LOG_INFO("pre-allocated %s (%s) for %d concurrent write(s)",
                            job->filename.c_str(), format_bytes(total).c_str(), job->chunk_count);
        }
        else
        {
            ORIBUS_LOG_WARN("pre-allocation failed for %s (errno=%d), growing on demand",
                            job->filename.c_str(), errno);
        }
    }
    else if (resumed && total > 0)
    {
        ORIBUS_LOG_INFO("resuming %s, keeping the existing %s allocation",
                        job->filename.c_str(), format_bytes(total).c_str());
    }

    job->set_state(JobState::Downloading);
    job->speed.store(0.0);
    job->bytes_received.store(0);
    job->expiry_strikes.store(0);
    reset_fresh_link_state(*job);
    job->error.clear();

    // v1.0.32: a fresh run must never reuse a standby socket that was
    // handshaked for a different URL (refresh / resume across jobs).
    HttpClient::clear_standby_connections();

    // v1.0.25: a toast when a transfer actually starts (initial start, after a
    // resume, or after a hot refresh re-queues it).
    notify("OribusDM: downloading " + job->filename);

    ORIBUS_LOG_INFO("downloading %s (%s) via %d connection(s), %s already present",
                    job->filename.c_str(),
                    total > 0 ? format_bytes(total).c_str() : "unknown size",
                    job->chunk_count,
                    format_bytes(job->done.load()).c_str());

    // v1.0.24: one dedicated writer thread per job. Network workers never call
    // pwrite() directly; they enqueue 512 KiB blocks and go straight back to
    // sceHttpReadData(). The writer sorts/merges and writes sequentially.
    // v1.0.25: a PRX running inside ShellCore caps the queue at 24 MiB
    // (48 x 512 KiB) so an active game keeps maximum memory headroom.
    const size_t disk_blocks = async_disk_max_blocks(kBackgroundPluginBuild);
    AsyncDiskWriter disk(fd, AsyncDiskWriter::WriteFn(), kAsyncDiskBlockSize,
                         disk_blocks, &job->durable);
    if (!disk.start())
    {
        job->error = disk.error().empty() ? "could not start the disk writer"
                                          : disk.error();
        ORIBUS_LOG_ERROR("%s: %s", job->filename.c_str(), job->error.c_str());
        close(fd);
        job->set_state(JobState::Failed);
        return;
    }

    const auto stop_disk = [&]() -> bool {
        const bool ok = disk.flush_and_stop();
        if (!ok && job->error.empty())
            job->error = disk.error();
        return ok;
    };

    // --- Worker bookkeeping ------------------------------------------------
    const uint64_t process_target_epoch = job->target_epoch.load();
    const uint64_t process_latch_events = job->link_latch_events.load();

    std::vector<WorkerCode> outcomes(kMaxWorkers, WorkerCode::Ok);

    // v1.0.30: set when the monitor rotated this slot's stalled chunk onto a
    // pre-warmed standby. Only the owning worker touches its keep-alive handle,
    // so this flag is how the monitor asks it to recycle the degraded socket at
    // the next request boundary (never from another thread while it is in use).
    std::atomic<bool> recycle_connection[kMaxWorkers];
    for (int slot = 0; slot < kMaxWorkers; ++slot)
        recycle_connection[slot].store(false);

    std::mutex error_mutex;
    std::string first_error;

    auto note_error = [&](const std::string &text) {
        std::lock_guard<std::mutex> guard(error_mutex);
        if (first_error.empty())
            first_error = text;
    };

    const CancelCheck cancelled = [this, &job]() {
        return job->cancel_req.load() || job->pause_req.load() || !impl_->running.load();
    };

    // Keep the /api/status `active_streams` counter honest: only a request that
    // is actually inside HttpClient::fetch() is a draining stream.
    struct FetchGuard
    {
        std::atomic<int> &counter;
        explicit FetchGuard(std::atomic<int> &value) : counter(value) { counter.fetch_add(1); }
        ~FetchGuard() { counter.fetch_sub(1); }
    };

    enum class LatchWait
    {
        Resumed,    // a hot refresh cleared the latch: keep working
        TimedOut,   // grace expired: settle into LinkExpired
        Cancelled,
        Paused
    };

    // Park a worker while the token is expired. Healthy sockets that were
    // already in fetch() run to completion first; idle slots wait here so a
    // pasted link can wake them instead of tearing the job down. The window is
    // bounded by kLinkExpiredGraceMs, so a link the user never replaces still
    // settles into the resumable LinkExpired state.
    auto wait_for_refresh = [&]() -> LatchWait {
        uint64_t expired_at = job->link_expired_at.load();
        if (expired_at == 0)
            expired_at = now_ms();

        for (;;)
        {
            if (job->cancel_req.load() || !impl_->running.load())
                return LatchWait::Cancelled;
            if (job->pause_req.load())
                return LatchWait::Paused;
            if (!job->link_expired.load())
                return LatchWait::Resumed;

            const uint64_t now = now_ms();
            if (now >= expired_at && now - expired_at >= kLinkExpiredGraceMs)
                return LatchWait::TimedOut;

            // 100 ms keeps the UI response immediate without spinning.
            sceKernelUsleep(100 * 1000);
        }
    };

    // Every worker owns one coalescing block. The limit/commit callbacks are
    // the only places that touch the shared range table, and they run once per
    // 512 KiB enqueue - never on the per-packet path. The commit advances the
    // LIVE scheduler on enqueue; durable progress is advanced by the writer
    // thread after pwrite() completes.
    auto make_writer = [&](int slot) {
        const AsyncChunkWriter::LimitFn limit = [&job, slot]() -> uint64_t {
            std::lock_guard<std::mutex> guard(job->range_mutex);
            return job->ranges.claim(slot).end;
        };
        const AsyncChunkWriter::CommitFn commit = [&job, slot](uint64_t enqueued) {
            std::lock_guard<std::mutex> guard(job->range_mutex);
            const RangeClaim &claim = job->ranges.claim(slot);
            // An aborted hedge/tail racer no longer owns this claim; its
            // duplicate bytes may still land on disk, but must not advance a
            // stale slot's live progress.
            if (claim.owner != slot || claim.probing)
                return;
            const uint64_t span = claim.end > claim.begin ? claim.end - claim.begin : 0;
            const uint64_t done = enqueued > claim.begin ? enqueued - claim.begin : 0;
            job->ranges.set_done(slot, done > span ? span : done);
        };
        return AsyncChunkWriter(disk, limit, commit);
    };

    enum class ClaimResult
    {
        Done,       // claim finished (or was clamped by a thief): keep working
        Exit,       // stop this worker (expired link / throttle / retry budget)
        Cancelled,
        Paused,
        Failed      // disk error
    };

    // Drain the current claim. Returns Done when the claim has no unread bytes
    // left, including the case where a thief shrank `end` under us.
    auto drain_claim = [&](int slot, AsyncChunkWriter &writer) -> ClaimResult {
        int attempts = 0;

        for (;;)
        {
            // Between requests only, and never under range_mutex: drop the
            // connection the monitor judged degraded so the next Range request
            // opens (or adopts) a healthy one. Closing a handle while holding
            // the scheduler lock is what used to stall every other worker and
            // produce a 0 B/s tick.
            if (recycle_connection[slot].exchange(false))
            {
                HttpClient::discard_thread_connection();
                ORIBUS_LOG_INFO("[standby] slot %d recycled its degraded socket", slot);
            }

            if (job->cancel_req.load() || !impl_->running.load())
                return ClaimResult::Cancelled;
            if (job->pause_req.load())
                return ClaimResult::Paused;

            // Job-wide single strike: once the latch is set, no worker opens
            // another request. Sockets already inside fetch() finish their
            // current range and keep draining; idle slots park briefly so a live
            // hot refresh can wake them instead of waiting for a restart.
            if (job->link_expired.load())
            {
                const LatchWait wait = wait_for_refresh();
                if (wait == LatchWait::Resumed)
                    continue;
                if (wait == LatchWait::Paused)
                    return ClaimResult::Paused;
                if (wait == LatchWait::Cancelled)
                    return ClaimResult::Cancelled;
                return ClaimResult::Exit;
            }

            uint64_t pos = 0;
            uint64_t end = 0;
            {
                std::lock_guard<std::mutex> guard(job->range_mutex);
                if (job->ranges.remaining(slot) == 0)
                    return ClaimResult::Done;
                pos = job->ranges.position(slot);
                end = job->ranges.claim(slot).end;
            }
            if (pos >= end)
                return ClaimResult::Done;

            const bool ranged = job->ranged.load();
            const int64_t request_end = (ranged && total > 0)
                                            ? static_cast<int64_t>(end - 1)
                                            : -1;

            int status = 0;
            uint64_t bytes = 0;
            std::string error;
            bool range_dropped = false;
            std::string content_type;
            bool content_length_known = false;
            uint64_t content_length = 0;

            // v1.0.32: count the raw socket bytes here, on the receive path,
            // before the chunk writer or any scheduler bookkeeping. This is a
            // relaxed atomic increment; it never waits for range_mutex, so a
            // bisection or hedge commit cannot stall the speed counter.
            const DataSink sink = [&writer, &job](const uint8_t *data, size_t length) -> bool {
                if (length > 0)
                    job->bytes_received.fetch_add(length, std::memory_order_relaxed);
                return writer.append(data, length);
            };

            // Copy the target for THIS request. A hot refresh can swap the
            // job's strings at any point; this local snapshot keeps an already
            // open stream on the URL it was authenticated with.
            const HotRefreshTarget target = job->target_snapshot();
            const std::string fetch_url = target.fetch_url();

            bool ok = false;
            {
                FetchGuard fetching(job->active_fetches);
                ok = HttpClient::fetch(fetch_url, pos, request_end, sink, cancelled,
                                       &status, &bytes, &error, target.auth(),
                                       &range_dropped, &content_type,
                                       &content_length_known, &content_length);
            }
            const bool flushed = writer.flush();

            if (!flushed)
            {
                note_error(disk.error().empty() ? ("cannot write to " + job->filename)
                                                : disk.error());
                return ClaimResult::Failed;
            }

            if (ok)
            {
                clear_expiry_strikes(*job);
                return ClaimResult::Done;
            }

            // v1.0.33: a transport failure that delivered nothing is a fresh
            // connection that could not open. The monitor uses it to explain a
            // collapsed stream count.
            if (status == 0 && bytes == 0)
            {
                job->connection_failures.fetch_add(1);
                job->last_connection_failure_at.store(now_ms());
            }

            if (job->cancel_req.load() || !impl_->running.load())
                return ClaimResult::Cancelled;
            if (job->pause_req.load())
                return ClaimResult::Paused;

            // The sink stops at a boundary that moved under us; that is not a
            // network failure, the claim is simply finished.
            {
                std::lock_guard<std::mutex> guard(job->range_mutex);
                if (job->ranges.remaining(slot) == 0)
                    return ClaimResult::Done;
            }

            // A thief bisected this claim mid-read: re-open at the new, smaller
            // boundary without spending a retry on it.
            if (error == "sink rejected the data")
                continue;

            // v1.0.32: an HTML login/release page and HTTP 401/403/410 are the
            // same failure - the signed URL is gone. A single CDN edge hiccup
            // must not abort a 40 GB download, so only the third consecutive
            // strike trips the existing LinkExpired/refresh flow. Below the
            // threshold the worker drops the claim and retries on a fresh
            // connection; the .part file and .state bitmap are never touched.
            const bool html_payload = is_html_for_binary(content_type, fetch_url);
            const bool expired_status = http_status_is_link_expired(status);
            if (html_payload || expired_status)
            {
                char message[128];
                if (html_payload)
                    snprintf(message, sizeof(message), "HTML page instead of the file (HTTP %d)",
                             status);
                else
                    snprintf(message, sizeof(message), "HTTP %d (link expired)", status);
                note_error(message);
                note_rejected_request(*job);

                const int strikes = job->expiry_strikes.fetch_add(1) + 1;
                if (link_expiry_strike_latches(strikes))
                {
                    mark_link_expired(*job);
                    job->range_expired.store(true);
                    {
                        std::lock_guard<std::mutex> guard(job->range_mutex);
                        // If this was a stolen span, extend the victim back to
                        // the original end when it is still streaming;
                        // otherwise the span stays unowned and .state keeps it.
                        job->ranges.return_stolen_span(slot);
                    }
                    ORIBUS_LOG_WARN("%s: %s strike %d/%d - link expired, progress preserved",
                                    job->filename.c_str(), message, strikes,
                                    kLinkExpiryStrikes);
                    return ClaimResult::Exit;
                }

                ORIBUS_LOG_WARN("%s: %s strike %d/%d - retrying on a fresh connection",
                                job->filename.c_str(), message, strikes,
                                kLinkExpiryStrikes);
                {
                    std::lock_guard<std::mutex> guard(job->range_mutex);
                    job->ranges.return_claim(slot);
                }
                // Give the CDN edge a moment to rotate before the retry.
                sceKernelUsleep(250 * 1000);
                continue;
            }

            // Any real 2xx payload resets the strike counter: the token still
            // works, the previous responses were edge noise.
            if (status >= 200 && status < 300)
                clear_expiry_strikes(*job);

            if (range_dropped)
            {
                bool has_progress = false;
                {
                    std::lock_guard<std::mutex> guard(job->range_mutex);
                    has_progress = job->ranges.total_done() > 0;
                }

                ResponseMeta meta;
                meta.status = status;
                meta.content_type = content_type;
                meta.content_length_known = content_length_known;
                meta.content_length = content_length;

                if (response_invalidates_saved_progress(meta, total, has_progress))
                {
                    // v1.0.32: an HTML 200 is the same expired-link signal as a
                    // 401/403/410 and follows the 3-strike rule. A changed
                    // payload size is different: the bytes on disk belong to
                    // another file, so latch immediately.
                    if (content_type_is_html(content_type))
                    {
                        const int strikes = job->expiry_strikes.fetch_add(1) + 1;
                        if (!link_expiry_strike_latches(strikes))
                        {
                            note_error("server returned an HTML page (retrying)");
                            {
                                std::lock_guard<std::mutex> guard(job->range_mutex);
                                job->ranges.return_claim(slot);
                            }
                            ORIBUS_LOG_WARN("%s: HTML payload strike %d/%d - retrying",
                                            job->filename.c_str(), strikes,
                                            kLinkExpiryStrikes);
                            sceKernelUsleep(250 * 1000);
                            continue;
                        }
                    }

                    mark_link_expired(*job);
                    note_error(content_type_is_html(content_type)
                                   ? "server returned an HTML page (progress kept)"
                                   : "server payload size changed (progress kept)");
                    {
                        std::lock_guard<std::mutex> guard(job->range_mutex);
                        job->ranges.return_stolen_span(slot);
                    }
                    return ClaimResult::Exit;
                }

                if (has_progress)
                {
                    job->resume_refused.store(true);
                    note_error("server ignored Range requests (progress kept)");
                    {
                        std::lock_guard<std::mutex> guard(job->range_mutex);
                        job->ranges.return_claim(slot);
                    }
                    return ClaimResult::Exit;
                }

                job->range_ignored.store(true);
                note_error("server ignored Range requests");
                {
                    std::lock_guard<std::mutex> guard(job->range_mutex);
                    job->ranges.return_claim(slot);
                }
                return ClaimResult::Exit;
            }

            if (ranged && (status == 429 || status == 503))
            {
                // A throttled fresh request is the same early-degradation signal
                // as a 401/403/410: the token/edge limit is biting while other
                // sockets still drain.
                note_rejected_request(*job);
                job->throttle_status.store(status);
                job->throttled.store(true);
                {
                    char msg[96];
                    snprintf(msg, sizeof(msg), "host throttled %d connections (HTTP %d)",
                             job->chunk_count, status);
                    note_error(msg);
                }
                {
                    std::lock_guard<std::mutex> guard(job->range_mutex);
                    job->ranges.return_claim(slot);
                }
                ORIBUS_LOG_WARN("%s: HTTP %d at %d connections, falling back",
                                job->filename.c_str(), status, job->chunk_count);
                return ClaimResult::Exit;
            }

            ++attempts;
            if (attempts > kMaxRetriesPerChunk)
            {
                {
                    std::string message = error.empty() ? "connection failed" : error;
                    char suffix[96];
                    snprintf(suffix, sizeof(suffix), " (HTTP %d)", status);
                    message += suffix;
                    note_error(message);
                }
                {
                    std::lock_guard<std::mutex> guard(job->range_mutex);
                    job->ranges.return_claim(slot);
                }
                return ClaimResult::Exit;
            }

            // Deterministic per-slot jitter on top of the exponential backoff:
            // without it, several slots that failed at the same moment retry on
            // the same millisecond and re-trigger 0x804101C9 (HTTP BUSY).
            const uint32_t retry_jitter_ms = worker_retry_jitter_ms(slot);

            ORIBUS_LOG_WARN("retrying %s slot %d (%s), attempt %d/%d (+%u ms jitter)",
                            job->filename.c_str(), slot,
                            error.empty() ? "network error" : error.c_str(),
                            attempts, kMaxRetriesPerChunk,
                            static_cast<unsigned>(retry_jitter_ms));

            if (retry_jitter_ms > 0 &&
                !(job->cancel_req.load() || job->pause_req.load() || !impl_->running.load()))
                sceKernelUsleep(retry_jitter_ms * 1000);

            const uint64_t retry_epoch = job->wake_epoch.load();
            for (int sleep_slice = 0; sleep_slice < attempts * 10; ++sleep_slice)
            {
                if (job->cancel_req.load() || job->pause_req.load() || !impl_->running.load())
                    break;
                // A hot refresh must not wait out the remaining backoff.
                if (job->link_expired.load() || job->wake_epoch.load() != retry_epoch)
                    break;
                sceKernelUsleep(100 * 1000);
            }
        }
    };

    enum class ProbeResult
    {
        Committed,   // the racer won: it now owns [begin, end)
        Aborted,     // probe failed or lost the race; the victim is untouched
        Expired,     // 401/403/410 (or HTML payload): the job latch is set
        Cancelled,
        Paused,
        Failed,      // disk error
        NotLaunched  // the scheduler refused the probe (slot/victim not ready)
    };

    // Run one speculative probe (hedge or tail race) in `slot` against
    // `victim`. The winner is decided by commit_hedge() on the first clean
    // chunk; every duplicate fails the commit and leaves the victim alone.
    auto run_probe = [&](int slot, int victim, bool tail_race) -> ProbeResult {
        if (job->link_expired.load())
            return ProbeResult::Expired;

        bool launched = false;
        {
            std::lock_guard<std::mutex> guard(job->range_mutex);
            launched = tail_race ? job->ranges.launch_racer(victim, slot)
                                 : job->ranges.launch_hedge(victim, slot);
        }
        if (!launched)
            return ProbeResult::NotLaunched;

        const HotRefreshTarget target = job->target_snapshot();
        const std::string fetch_url = target.fetch_url();

        AsyncChunkWriter probe_writer = make_writer(slot);
        uint64_t begin = 0;
        uint64_t end = 0;
        {
            std::lock_guard<std::mutex> guard(job->range_mutex);
            begin = job->ranges.claim(slot).begin;
            end = job->ranges.claim(slot).end;
        }
        probe_writer.reset(begin);

        bool committed = false;
        bool lost_race = false;
        const DataSink probe_sink = [&](const uint8_t *data, size_t length) -> bool {
            if (!committed)
            {
                // First clean chunk after a 206: only now do we stop the
                // sluggish socket and promote this racer. If the victim moved
                // on (or another racer won) the commit is refused and the
                // probe is abandoned without touching anything.
                bool promoted = false;
                {
                    std::lock_guard<std::mutex> guard(job->range_mutex);
                    promoted = job->ranges.commit_hedge(slot);
                }
                if (!promoted)
                {
                    lost_race = true;
                    return false;
                }
                committed = true;
            }
            // Duplicate bytes that lose the race are discarded, so only a
            // committed racer's bytes enter the raw speed counter.
            if (length > 0)
                job->bytes_received.fetch_add(length, std::memory_order_relaxed);
            return probe_writer.append(data, length);
        };

        int status = 0;
        uint64_t bytes = 0;
        std::string error;
        bool range_dropped = false;
        std::string content_type;
        bool content_length_known = false;
        uint64_t content_length = 0;
        const int64_t request_end = total > 0 ? static_cast<int64_t>(end - 1) : -1;

        bool ok = false;
        {
            FetchGuard fetching(job->active_fetches);
            ok = HttpClient::fetch(fetch_url, begin, request_end, probe_sink, cancelled,
                                   &status, &bytes, &error, target.auth(), &range_dropped,
                                   &content_type, &content_length_known,
                                   &content_length);
        }
        const bool flushed = probe_writer.flush();

        if (!committed)
        {
            bool payload_invalid = false;
            if (!http_status_is_link_expired(status) && range_dropped)
            {
                bool has_progress = false;
                {
                    std::lock_guard<std::mutex> guard(job->range_mutex);
                    has_progress = job->ranges.total_done() > 0;
                }

                ResponseMeta meta;
                meta.status = status;
                meta.content_type = content_type;
                meta.content_length_known = content_length_known;
                meta.content_length = content_length;
                payload_invalid = response_invalidates_saved_progress(meta, total, has_progress);
            }

            {
                std::lock_guard<std::mutex> guard(job->range_mutex);
                job->ranges.abort_hedge(slot);
            }

            if (job->cancel_req.load() || !impl_->running.load())
                return ProbeResult::Cancelled;
            if (job->pause_req.load())
                return ProbeResult::Paused;

            // A duplicate that saw the boundary move (or another racer win) is
            // expected traffic, not a failed connection: close it quietly and
            // do not park the hedge pool for it.
            if (lost_race || job->link_expired.load())
            {
                ORIBUS_LOG_INFO("%s slot %d lost the race; duplicate closed",
                                tail_race ? "tail racer" : "hedge", slot);
                return job->link_expired.load() ? ProbeResult::Expired
                                                : ProbeResult::Aborted;
            }

            if (hedge_probe_outcome(status, payload_invalid) ==
                HedgeProbeOutcome::LatchLinkExpired)
            {
                note_rejected_request(*job);
                // v1.0.32: standby probes obey the same 3-strike rule as a
                // Range request. One or two expired probes only park the probe
                // pool; the third trips the refresh flow.
                const int strikes = job->expiry_strikes.fetch_add(1) + 1;
                if (link_expiry_strike_latches(strikes))
                {
                    mark_link_expired(*job);
                    job->range_expired.store(true);
                    ORIBUS_LOG_WARN("%s probe for slot %d hit an expired link "
                                    "(strike %d/%d); latch set, live sockets keep draining",
                                    tail_race ? "tail race" : "hedge", victim, strikes,
                                    kLinkExpiryStrikes);
                    return ProbeResult::Expired;
                }

                ORIBUS_LOG_WARN("%s probe for slot %d hit an expired link "
                                "(strike %d/%d); probe pool parked, live socket kept",
                                tail_race ? "tail race" : "hedge", victim, strikes,
                                kLinkExpiryStrikes);
                job->hedge_cooldown_until.store(hedge_cooldown_deadline(now_ms()));
                return ProbeResult::Aborted;
            }

            job->hedge_cooldown_until.store(hedge_cooldown_deadline(now_ms()));
            ORIBUS_LOG_WARN("%s probe for slot %d failed (%s); live socket kept",
                            tail_race ? "tail race" : "hedge", victim,
                            error.empty() ? "no data" : error.c_str());
            return ProbeResult::Aborted;
        }

        if (!flushed)
        {
            note_error(disk.error().empty() ? ("cannot write to " + job->filename)
                                            : disk.error());
            return ProbeResult::Failed;
        }

        clear_expiry_strikes(*job);
        (void)ok;
        return ProbeResult::Committed;
    };

    // One worker slot: finish the current claim, then either pick up an
    // unowned claim or bisect the largest remaining one.
    auto worker_loop = [&](int slot) -> WorkerCode {
        AsyncChunkWriter writer = make_writer(slot);

        for (;;)
        {
            if (job->link_expired.load())
            {
                const LatchWait wait = wait_for_refresh();
                if (wait == LatchWait::Resumed)
                    continue;
                if (wait == LatchWait::Paused)
                    return WorkerCode::Paused;
                if (wait == LatchWait::Cancelled)
                    return WorkerCode::Cancelled;
                return WorkerCode::Ok;
            }

            bool hedged = false;
            bool needs_race = false;
            bool expired_here = false;
            uint64_t start = 0;
            bool have_work = false;
            {
                std::lock_guard<std::mutex> guard(job->range_mutex);
                if (job->ranges.remaining(slot) == 0)
                {
                    hedged = job->ranges.claim(slot).hedged;
                    job->ranges.complete(slot);

                    // A hedged victim exits: the reserve already took its work,
                    // which is what keeps the active connection count at 16.
                    if (hedged)
                        return WorkerCode::Ok;

                    if (job->link_expired.load())
                    {
                        expired_here = true;
                    }
                    else if (!job->ranges.acquire(slot) && !job->ranges.steal(slot))
                    {
                        // Nothing left to acquire or bisect. In the final
                        // < 16 MiB stay alive and race the largest remaining
                        // range instead of parking the socket.
                        if (tail_race_window(job->link_expired.load(),
                                             job->ranges.total_remaining()))
                            needs_race = true;
                        else
                            return WorkerCode::Ok;
                    }
                }
                start = job->ranges.position(slot);
                have_work = job->ranges.remaining(slot) > 0;
            }

            if (expired_here)
                continue;

            if (needs_race)
            {
                int victim = -1;
                {
                    std::lock_guard<std::mutex> guard(job->range_mutex);
                    if (job->ranges.count() == 0)
                        return WorkerCode::Ok;
                    victim = job->ranges.tail_race_victim();
                }

                if (victim >= 0)
                {
                    const ProbeResult probe = run_probe(slot, victim, true);
                    switch (probe)
                    {
                    case ProbeResult::Committed:
                        continue;   // the slot now owns the remainder
                    case ProbeResult::Failed:
                        return WorkerCode::Failed;
                    case ProbeResult::Cancelled:
                        return WorkerCode::Cancelled;
                    case ProbeResult::Paused:
                        return WorkerCode::Paused;
                    case ProbeResult::Expired:
                        // Park until the grace window ends or a live refresh
                        // clears the latch, then continue instead of dying.
                        switch (wait_for_refresh())
                        {
                        case LatchWait::Resumed:  continue;
                        case LatchWait::Paused:   return WorkerCode::Paused;
                        case LatchWait::Cancelled: return WorkerCode::Cancelled;
                        case LatchWait::TimedOut: return WorkerCode::Ok;
                        }
                        return WorkerCode::Ok;
                    case ProbeResult::NotLaunched:
                    case ProbeResult::Aborted:
                        break;
                    }
                }

                if (job->cancel_req.load() || !impl_->running.load())
                    return WorkerCode::Cancelled;
                if (job->pause_req.load())
                    return WorkerCode::Paused;
                if (job->link_expired.load())
                {
                    switch (wait_for_refresh())
                    {
                    case LatchWait::Resumed:  continue;
                    case LatchWait::Paused:   return WorkerCode::Paused;
                    case LatchWait::Cancelled: return WorkerCode::Cancelled;
                    case LatchWait::TimedOut: return WorkerCode::Ok;
                    }
                }

                {
                    std::lock_guard<std::mutex> guard(job->range_mutex);
                    if (job->ranges.count() == 0)
                        return WorkerCode::Ok;
                }

                // Every racer slot is taken or the race was just lost: remain
                // available for the tail instead of tearing the thread down.
                sceKernelUsleep(50 * 1000);
                continue;
            }

            // reset() re-reads the claim boundary, so it must run outside the
            // range mutex (the callback locks it).
            writer.reset(start);
            if (!have_work)
                continue;

            switch (drain_claim(slot, writer))
            {
            case ClaimResult::Done:
                break;
            case ClaimResult::Exit:
                // Exit can mean "the grace window expired" (latch still set) or
                // an unrelated end (HTML page, throttle, retry budget). Only
                // the latch case parks; the next loop iteration re-checks it.
                if (job->link_expired.load())
                {
                    switch (wait_for_refresh())
                    {
                    case LatchWait::Resumed:  continue;
                    case LatchWait::Paused:   return WorkerCode::Paused;
                    case LatchWait::Cancelled: return WorkerCode::Cancelled;
                    case LatchWait::TimedOut: return WorkerCode::Ok;
                    }
                }
                return WorkerCode::Ok;
            case ClaimResult::Cancelled:
                return WorkerCode::Cancelled;
            case ClaimResult::Paused:
                return WorkerCode::Paused;
            case ClaimResult::Failed:
                return WorkerCode::Failed;
            }
        }
    };

    // --- Reserve hedge slots ----------------------------------------------
    // One request/busy flag per reserve slot (4): several throttled CDN streams
    // can be raced concurrently instead of waiting for a single hedge slot.
    std::atomic<int> hedge_request[kReserveSlots];
    std::atomic<bool> reserve_busy[kReserveSlots];
    for (int r = 0; r < kReserveSlots; ++r)
    {
        hedge_request[r].store(-1);
        reserve_busy[r].store(false);
    }
    std::atomic<bool> stop_reserves{false};

    auto reserve_loop = [&](int reserve_index) -> WorkerCode {
        const int slot = kMaxConnections + reserve_index;

        // A restored download may have more partial claims than primary slots;
        // the reserves pick those up before becoming idle hedge capacity.
        {
            bool preassigned = false;
            {
                std::lock_guard<std::mutex> guard(job->range_mutex);
                preassigned = job->ranges.remaining(slot) > 0;
            }
            if (preassigned && !job->link_expired.load())
            {
                const WorkerCode code = worker_loop(slot);
                if (code != WorkerCode::Ok)
                    return code;
            }
        }

        for (;;)
        {
            if (stop_reserves.load() || job->cancel_req.load() || !impl_->running.load())
                return WorkerCode::Ok;
            if (job->pause_req.load())
                return WorkerCode::Paused;

            if (job->link_expired.load())
            {
                switch (wait_for_refresh())
                {
                case LatchWait::Resumed:  break;
                case LatchWait::Paused:   return WorkerCode::Paused;
                case LatchWait::Cancelled: return WorkerCode::Cancelled;
                case LatchWait::TimedOut: return WorkerCode::Ok;
                }
                continue;
            }

            const int victim = hedge_request[reserve_index].exchange(-1);
            if (victim < 0)
            {
                // In the final < 16 MiB a reserve is a racer too rather than
                // idling until the next straggler probe.
                if (tail_race_window(job->link_expired.load(),
                                     job->ranges.total_remaining()))
                {
                    int candidate = -1;
                    {
                        std::lock_guard<std::mutex> guard(job->range_mutex);
                        candidate = job->ranges.tail_race_victim();
                    }

                    if (candidate >= 0)
                    {
                        const ProbeResult probe = run_probe(slot, candidate, true);
                        if (probe == ProbeResult::Committed)
                        {
                            const WorkerCode code = worker_loop(slot);
                            if (code != WorkerCode::Ok)
                                return code;
                        }
                        else if (probe == ProbeResult::Failed)
                        {
                            return WorkerCode::Failed;
                        }
                        else if (probe == ProbeResult::Cancelled)
                        {
                            return WorkerCode::Cancelled;
                        }
                        else if (probe == ProbeResult::Paused)
                        {
                            return WorkerCode::Paused;
                        }
                        else if (probe == ProbeResult::Expired)
                        {
                            switch (wait_for_refresh())
                            {
                            case LatchWait::Resumed:  break;
                            case LatchWait::Paused:   return WorkerCode::Paused;
                            case LatchWait::Cancelled: return WorkerCode::Cancelled;
                            case LatchWait::TimedOut: return WorkerCode::Ok;
                            }
                        }
                    }
                }

                sceKernelUsleep(100 * 1000);
                continue;
            }

            if (job->link_expired.load())
            {
                reserve_busy[reserve_index].store(false);
                continue;
            }

            // v1.0.30: a pre-warmed standby that finds a stalled chunk with at
            // least 4 MiB left bisects it instead of using the hand-over probe.
            // The slow socket keeps the lower half and the standby streams the
            // upper half through the already-handshaked connection, so all 24
            // transfer slots stay busy and no byte is duplicated.
            bool bisected = false;
            {
                std::lock_guard<std::mutex> guard(job->range_mutex);
                bisected = job->ranges.steal_from(victim, slot, kSlowStreamMinBytes);
            }

            if (bisected)
            {
                recycle_connection[victim].store(true);
                reserve_busy[reserve_index].store(false);

                uint64_t begin = 0;
                uint64_t end = 0;
                {
                    std::lock_guard<std::mutex> guard(job->range_mutex);
                    begin = job->ranges.claim(slot).begin;
                    end = job->ranges.claim(slot).end;
                }
                ORIBUS_LOG_INFO("[standby] reserve %d bisected slot %d at %llu: standby "
                                "streams %llu..%llu, slow socket keeps the lower half",
                                reserve_index, victim,
                                static_cast<unsigned long long>(begin),
                                static_cast<unsigned long long>(begin),
                                static_cast<unsigned long long>(end));

                const WorkerCode code = worker_loop(slot);
                if (code != WorkerCode::Ok)
                    return code;
                continue;
            }

            const ProbeResult probe = run_probe(slot, victim, false);
            reserve_busy[reserve_index].store(false);

            switch (probe)
            {
            case ProbeResult::Committed:
            {
                // The reserve now owns the claim. If the probe fetch ended
                // early, worker_loop resumes from the committed position.
                const WorkerCode code = worker_loop(slot);
                if (code != WorkerCode::Ok)
                    return code;
                break;
            }
            case ProbeResult::Failed:
                return WorkerCode::Failed;
            case ProbeResult::Cancelled:
                return WorkerCode::Cancelled;
            case ProbeResult::Paused:
                return WorkerCode::Paused;
            case ProbeResult::Expired:
            case ProbeResult::Aborted:
            case ProbeResult::NotLaunched:
                break;
            }
        }
    };

    // v1.0.32: while the transfer is live the libSceHttp template uses an
    // 800 ms receive timeout, so a silent CDN packet stall fails the read in
    // under a second and the worker falls over to a warm standby instead of
    // sitting in a 60 s recv(). The guard restores the 60 s probe timeout on
    // every exit path, including an exception between start and join.
    struct StallTimeoutGuard
    {
        StallTimeoutGuard() { HttpClient::set_streaming_stall_timeout(true); }
        ~StallTimeoutGuard() { HttpClient::set_streaming_stall_timeout(false); }
    };
    StallTimeoutGuard stall_timeout_guard;
    (void)stall_timeout_guard;

    // --- Start workers -----------------------------------------------------
    const int primary_count = std::min(kMaxConnections, std::max(1, job->chunk_count));

    std::vector<oribus::Thread> primaries;
    primaries.reserve(static_cast<size_t>(primary_count));

    // Stagger the first Range request of each primary by 35 ms (0..805 ms).
    // Sixteen simultaneous TLS handshakes are what triggered 0x804101C9
    // (SCE_HTTP_ERROR_BUSY) bursts and the slow first second of a download.
    if (primary_count > 1)
        ORIBUS_LOG_INFO("[download] %s: staggering %d worker connects by %u ms",
                        job->filename.c_str(), primary_count, kWorkerConnectStaggerMs);

    for (int slot = 0; slot < primary_count; ++slot)
    {
        primaries.emplace_back();
        const bool started = primaries.back().start("oribus-chunk", [&, slot]() {
            WorkerCode code = WorkerCode::Ok;
            try
            {
                const uint32_t stagger = worker_connect_delay_ms(slot);
                if (stagger > 0)
                    sceKernelUsleep(stagger * 1000);

                code = worker_loop(slot);
            }
            catch (const std::exception &error)
            {
                note_error(error.what());
                code = WorkerCode::Failed;
            }
            catch (...)
            {
                note_error("worker exception");
                code = WorkerCode::Failed;
            }
            // Return this worker's keep-alive conn_id to the libSceHttp pool.
            HttpClient::release_thread_connection();
            outcomes[static_cast<size_t>(slot)] = code;
        });

        if (!started)
        {
            outcomes[static_cast<size_t>(slot)] = WorkerCode::Failed;
            note_error("could not start a download thread");
        }
    }

    // --- v1.0.32 warm standby pool (8 sockets, HEAD-warmed) ----------------
    // Eight extra TLS connections are handshaked in the background while the
    // primaries settle, so a rotation or an endgame tail racer never pays the
    // 150-400 ms TCP/TLS handshake. The loop re-reads the job target on every
    // pass: a hot refresh flushes the old sockets and re-warms the new URL
    // immediately instead of waiting for the next job. The warmer is cancelled
    // and joined as soon as the transfer slots finish.
    std::atomic<bool> stop_standby_warmer{false};
    oribus::Thread standby_warmer;
    bool standby_warmer_started = false;
    if (job->ranged.load() && total > 0)
    {
        standby_warmer_started = standby_warmer.start("oribus-standby", [&]() {
            // Let the staggered primaries win the first handshakes; a burst of
            // 36 TLS handshakes is what libSceHttp answers with 0x804101C9.
            for (int waited = 0; waited < static_cast<int>(kStandbyFirstWarmDelayMs);
                 waited += 25)
            {
                if (stop_standby_warmer.load())
                    return;
                if (job->warm_immediately.load())
                    break;
                sceKernelUsleep(25 * 1000);
            }
            job->warm_immediately.store(false);

            const CancelCheck warm_cancelled = [&stop_standby_warmer]() {
                return stop_standby_warmer.load();
            };

            ORIBUS_LOG_INFO("[standby] warming %d connections", kStandbySocketCount);
            for (;;)
            {
                if (stop_standby_warmer.load() || !HttpClient::ready())
                    break;

                const HotRefreshTarget warm_target = job->target_snapshot();
                const std::string warm_url = warm_target.fetch_url();
                if (!warm_url.empty())
                {
                    const int free_slots =
                        kStandbySocketCount - HttpClient::standby_available(warm_url);
                    if (free_slots > 0)
                    {
                        const int warmed = HttpClient::prewarm_standby(
                            warm_url, warm_target.auth(), free_slots, warm_cancelled);
                        if (warmed > 0)
                        {
                            ORIBUS_LOG_INFO("[standby] %d connection(s) pre-warmed (%d parked)",
                                            warmed,
                                            HttpClient::standby_available(warm_url));
                        }
                        else if (!warm_cancelled())
                        {
                            // v1.0.33: the pool could not be refilled; a
                            // sustained speed drop then means a fresh link is
                            // the only way back to full speed.
                            job->standby_refill_failures.fetch_add(1);
                            job->last_standby_failure_at.store(now_ms());
                        }
                    }
                }

                // 250 ms slices: cheap when the pool is full, prompt after a
                // rotation, and quick to notice a refresh.
                for (int slice = 0; slice < 5 && !stop_standby_warmer.load(); ++slice)
                {
                    if (job->warm_immediately.load())
                        break;
                    sceKernelUsleep(50 * 1000);
                }

                if (job->warm_immediately.exchange(false))
                {
                    // The target changed: drop the old URL's sockets and loop
                    // straight back into the HEAD warm-up for the new one.
                    HttpClient::clear_standby_connections();
                }
            }
        });

        if (!standby_warmer_started)
            ORIBUS_LOG_WARN("[standby] could not start the warm-up thread");
    }

    std::vector<oribus::Thread> reserves;
    reserves.reserve(kReserveSlots);

    for (int r = 0; r < kReserveSlots; ++r)
    {
        reserves.emplace_back();
        const bool started = reserves.back().start("oribus-hedge", [&, r]() {
            WorkerCode code = WorkerCode::Ok;
            try
            {
                code = reserve_loop(r);
            }
            catch (const std::exception &error)
            {
                note_error(error.what());
                code = WorkerCode::Failed;
            }
            catch (...)
            {
                note_error("hedge exception");
                code = WorkerCode::Failed;
            }
            HttpClient::release_thread_connection();
            outcomes[static_cast<size_t>(kMaxConnections + r)] = code;
        });

        if (!started)
            outcomes[static_cast<size_t>(kMaxConnections + r)] = WorkerCode::Failed;
    }

    // --- Monitor: progress, speed, periodic save, hedge decisions ----------
    std::atomic<bool> workers_done{false};
    oribus::Thread monitor;
    monitor.start("oribus-monitor", [&]() {
        auto last_save = std::chrono::steady_clock::now();
        uint64_t last_saved_done = 0;
        const uint64_t started_at = now_ms();

        // v1.0.32 raw speed: one sample per 250 ms monitor tick, reported as
        // the exact byte delta over a fixed 1000 ms window divided by 1.0 s.
        // The counter itself is a lock-free atomic incremented on the receive
        // path, so no EMA, no smoothing and no scheduler dependency can produce
        // a spurious 0 B/s tick during a rotation.
        RawSpeedMeter speed_meter(kSpeedWindowMs);

        // Rolling per-slot speed: (position - window start) / window time.
        // 750 ms is short enough to notice a throttled CDN edge before it drags
        // the floor down, and long enough to ride out one slow recv(). The raw
        // value is what the standby rotation compares against the cohort
        // median.
        double speed_window[kMaxWorkers] = {};
        uint64_t window_pos[kMaxWorkers] = {};
        uint64_t window_at[kMaxWorkers] = {};
        uint64_t window_begin[kMaxWorkers] = {};
        bool window_primed[kMaxWorkers] = {};
        bool window_ready[kMaxWorkers] = {};

        // v1.0.33: consecutive healthy ticks before the fresh-link banner
        // clears itself (2 s of recovery at the 250 ms tick).
        int fresh_healthy_ticks = 0;

        while (!workers_done.load())
        {
            sceKernelUsleep(kMonitorTickMs * 1000);
            if (workers_done.load())
                break;

            uint64_t current = 0;
            {
                std::lock_guard<std::mutex> guard(job->range_mutex);
                current = job->ranges.total_done();
            }
            job->done.store(current);

            const auto now = std::chrono::steady_clock::now();
            const uint64_t now_raw = now_ms();

            // --- 1-second raw speed -----------------------------------
            job->speed.store(speed_meter.observe(
                now_raw, job->bytes_received.load(std::memory_order_relaxed)));

            // --- v1.0.33 fresh-link advisory ---------------------------
            // A degrading token usually warns before it dies: fresh requests
            // are rejected while sockets still drain, the pool collapses, or
            // the rate sits far below the session peak. Surface one advisory
            // flag so the user can paste a new link at full speed.
            {
                const double current_speed = job->speed.load();
                if (current_speed > job->peak_speed.load())
                    job->peak_speed.store(current_speed);
                const double peak = job->peak_speed.load();

                if (peak > 1.0 && current_speed < peak * kFreshLinkSpeedRatio)
                {
                    if (job->low_speed_since.load() == 0)
                        job->low_speed_since.store(now_raw);
                }
                else
                {
                    job->low_speed_since.store(0);
                }

                int live_streams = 0;
                {
                    std::lock_guard<std::mutex> guard(job->range_mutex);
                    live_streams = job->ranges.active_count();
                }

                FreshLinkInputs inputs;
                inputs.link_expired = job->link_expired.load();
                inputs.rejections_recent =
                    fresh_signal_recent(job->last_rejection_at.load(), now_raw);
                inputs.connection_failures_recent =
                    fresh_signal_recent(job->last_connection_failure_at.load(), now_raw);
                inputs.standby_refills_failing =
                    fresh_signal_recent(job->last_standby_failure_at.load(), now_raw);
                inputs.active_streams = live_streams;
                inputs.target_streams = job->chunk_count;
                inputs.speed_bps = current_speed;
                inputs.peak_speed_bps = peak;
                const uint64_t low_since = job->low_speed_since.load();
                inputs.low_speed_ms = low_since != 0 && now_raw >= low_since
                                          ? now_raw - low_since
                                          : 0;

                const FreshLinkReason reason = evaluate_fresh_link(inputs);
                if (reason != FreshLinkReason::None)
                {
                    job->fresh_link_reason.store(static_cast<int>(reason));
                    job->fresh_link_recommended.store(true);
                    fresh_healthy_ticks = 0;
                }
                else if (job->fresh_link_recommended.load())
                {
                    if (++fresh_healthy_ticks >= 8)
                    {
                        job->fresh_link_recommended.store(false);
                        job->fresh_link_reason.store(0);
                        fresh_healthy_ticks = 0;
                    }
                }
                else
                {
                    fresh_healthy_ticks = 0;
                }
            }

            if (std::chrono::duration_cast<std::chrono::milliseconds>(now - last_save).count() >=
                kStateSaveIntervalMs)
            {
                if (current != last_saved_done)
                {
                    save_job_state(*job);
                    last_saved_done = current;
                }
                last_save = now;
            }

            // --- Warm standby / slow-stream rotation -----------------------
            // Wait out the warmup and the post-failure cooldown, then rotate
            // every stream below 45% of the active cohort median onto a
            // pre-warmed standby socket. Evictions are staggered to at most
            // kEvictionMaxPerTick per 250 ms tick so a CDN burst limiter is
            // never hit by four simultaneous swaps.
            if (stop_reserves.load() || job->link_expired.load() ||
                !hedge_warmup_elapsed(now_ms(), started_at) ||
                now_ms() < job->hedge_cooldown_until.load())
                continue;

            double speeds[kMaxWorkers] = {};
            bool ready[kMaxWorkers] = {};
            uint64_t remaining[kMaxWorkers] = {};
            // v1.0.32: judge stragglers against the cohort MEDIAN, not the
            // average. Throttled flows drag an average down with them, which
            // hid exactly the streams the standby pool is meant to replace.
            double cohort[kMaxWorkers] = {};
            int cohort_count = 0;
            const uint64_t window_now = now_ms();

            {
                std::lock_guard<std::mutex> guard(job->range_mutex);
                for (int slot = 0; slot < kMaxWorkers; ++slot)
                {
                    const RangeClaim &claim = job->ranges.claim(slot);
                    const bool live = claim.owner >= 0 && !claim.probing &&
                                      job->ranges.remaining(slot) > 0;

                    if (!live)
                    {
                        window_primed[slot] = false;
                        window_ready[slot] = false;
                        speed_window[slot] = 0.0;
                        continue;
                    }

                    const uint64_t pos = job->ranges.position(slot);
                    remaining[slot] = job->ranges.remaining(slot);

                    if (!window_primed[slot] || claim.begin != window_begin[slot])
                    {
                        window_pos[slot] = pos;
                        window_at[slot] = window_now;
                        speed_window[slot] = 0.0;
                        window_ready[slot] = false;
                    }
                    else if (window_now > window_at[slot] + kWorkerSpeedWindowMs)
                    {
                        const uint64_t span = pos >= window_pos[slot]
                                                  ? pos - window_pos[slot]
                                                  : 0;
                        speed_window[slot] = static_cast<double>(span) * 1000.0 /
                                             static_cast<double>(window_now - window_at[slot]);
                        window_pos[slot] = pos;
                        window_at[slot] = window_now;
                        window_ready[slot] = true;
                    }

                    window_begin[slot] = claim.begin;
                    window_primed[slot] = true;

                    // A brand-new claim (after a steal, bisection or hedge) has
                    // no history yet; do not judge it against the cohort until
                    // one full window has elapsed.
                    speeds[slot] = window_ready[slot] ? speed_window[slot] : 0.0;
                    ready[slot] = window_ready[slot];
                    if (window_ready[slot])
                        cohort[cohort_count++] = speed_window[slot];
                }
            }

            if (cohort_count < 2)
                continue;

            const double cohort_median_bps = cohort_median(cohort, cohort_count);
            if (cohort_median_bps <= 1.0)
                continue;

            // Collect every straggler (slowest first) so the four reserves can
            // race several throttled streams in the same monitor tick.
            int stragglers[kMaxWorkers];
            double straggler_speed[kMaxWorkers];
            int straggler_count = 0;

            {
                std::lock_guard<std::mutex> guard(job->range_mutex);
                for (int slot = 0; slot < kMaxConnections; ++slot)
                {
                    if (!standby_rotation_candidate(ready[slot], remaining[slot],
                                                    speeds[slot], cohort_median_bps))
                        continue;

                    // Any probing socket on this victim (reserve hedge or a
                    // primary tail racer) already covers it; adding another
                    // would exceed the four-racer tail cap.
                    if (job->ranges.racers_on(slot) > 0)
                        continue;

                    int insert = straggler_count;
                    while (insert > 0 && straggler_speed[insert - 1] > speeds[slot])
                    {
                        stragglers[insert] = stragglers[insert - 1];
                        straggler_speed[insert] = straggler_speed[insert - 1];
                        --insert;
                    }
                    stragglers[insert] = slot;
                    straggler_speed[insert] = speeds[slot];
                    ++straggler_count;
                }
            }

            // v1.0.32: at most kEvictionMaxPerTick rotations per monitor tick.
            // The tick is 250 ms, so this is the required "max 2 per 250 ms"
            // stagger: a CDN burst limiter never sees all reserves swap at once.
            int dispatched_this_tick = 0;
            for (int i = 0; i < straggler_count && dispatched_this_tick < kEvictionMaxPerTick;
                 ++i)
            {
                const int slot = stragglers[i];
                bool dispatched = false;

                for (int r = 0; r < kReserveSlots; ++r)
                {
                    if (reserve_busy[r].exchange(true))
                        continue;

                    hedge_request[r].store(slot);
                    ORIBUS_LOG_INFO("[standby] slot %d at %s/s vs cohort median %s/s "
                                    "(< %d%%) - rotating in reserve %d",
                                    slot,
                                    format_bytes(static_cast<uint64_t>(straggler_speed[i])).c_str(),
                                    format_bytes(static_cast<uint64_t>(cohort_median_bps)).c_str(),
                                    static_cast<int>(kStragglerRatio * 100.0), r);
                    dispatched = true;
                    break;
                }

                if (!dispatched)
                    break;

                ++dispatched_this_tick;
            }
        }

        job->speed.store(0.0);
    });

    for (auto &thread : primaries)
        thread.join();

    stop_reserves.store(true);
    for (auto &thread : reserves)
        thread.join();

    // The transfer is over: cancel any in-flight warm-up and release the
    // standby handles this job did not consume.
    stop_standby_warmer.store(true);
    if (standby_warmer_started)
        standby_warmer.join();
    HttpClient::clear_standby_connections();

    workers_done.store(true);
    monitor.join();

    // Every network worker has stopped enqueueing. Drain the queue and join
    // the writer before any path below closes the descriptor.
    const bool disk_ok = stop_disk();

    // --- Finalise ---------------------------------------------------------
    uint64_t done = 0;
    {
        std::lock_guard<std::mutex> guard(job->range_mutex);
        done = job->ranges.total_done();
        job->chunk_count = job->ranges.count();
    }
    if (job->chunk_count < 1)
        job->chunk_count = 1;
    job->done.store(done);

    bool any_cancelled = false;
    bool any_paused = false;
    bool any_failed = false;
    for (const WorkerCode code : outcomes)
    {
        switch (code)
        {
        case WorkerCode::Cancelled: any_cancelled = true; break;
        case WorkerCode::Paused:    any_paused = true;    break;
        case WorkerCode::Failed:    any_failed = true;    break;
        case WorkerCode::Ok:        break;
        }
    }

    if (any_cancelled || job->cancel_req.load())
    {
        close(fd);
        remove_file(job->path);
        remove_state_file(*job);
        job->done.store(0);
        job->durable.reset();
        job->error = "cancelled";
        job->set_state(JobState::Cancelled);
        ORIBUS_LOG_INFO("job %llu cancelled", static_cast<unsigned long long>(job->id));
        return;
    }

    // A pwrite failure (ENOSPC, EIO, read-only volume) is a storage condition,
    // not a network failure: flush what is durable, persist the honest
    // watermark, and pause so the user can free space and resume.
    if (!disk_ok)
    {
        save_job_state(*job);
        job->done.store(job->durable.bytes());
        close(fd);
        job->speed.store(0.0);
        if (job->error.empty())
            job->error = disk.error();
        if (job->error.empty())
            job->error = "disk write failed - progress saved";
        job->set_state(JobState::Paused);
        ORIBUS_LOG_ERROR("job %llu paused after disk error: %s",
                         static_cast<unsigned long long>(job->id), job->error.c_str());
        boot_log_note("[download] %s paused after disk error: %s",
                      job->filename.c_str(), job->error.c_str());
        return;
    }

    // A hot refresh can land in the tiny window where the grace window expires
    // and the workers are already unwinding. The latch is clear but this pass
    // still owns the descriptor; re-queue so the new target is used without
    // losing the ranges that were flushed just above.
    if (job->target_epoch.load() != process_target_epoch &&
        job->link_latch_events.load() != process_latch_events &&
        !job->link_expired.load() && job->get_state() == JobState::Downloading &&
        (total == 0 || done < total))
    {
        save_job_state(*job);
        close(fd);
        job->speed.store(0.0);
        job->error.clear();
        job->set_state(JobState::Queued);
        ORIBUS_LOG_INFO("job %llu re-queued after a live refresh, %s preserved",
                        static_cast<unsigned long long>(job->id),
                        format_bytes(done).c_str());
        return;
    }

    // The server advertised ranges but answered with a full body. Restart once
    // as a clean single stream when nothing has been written yet.
    if (job->range_ignored.load() && job->ranged.load() && !job->single_retry_done)
    {
        if (done != 0)
        {
            save_job_state(*job);
            close(fd);
            job->error = "server ignored Range requests (progress saved)";
            job->set_state(JobState::Failed);
            return;
        }

        job->single_retry_done = true;
        job->ranged.store(false);
        job->range_ignored.store(false);
        job->probed.store(true);

        ftruncate(fd, 0);
        close(fd);

        {
            std::lock_guard<std::mutex> guard(job->range_mutex);
            job->ranges.reset(total, 1);
        }
        job->done.store(0);
        job->durable.reset();
        job->speed.store(0.0);
        remove_state_file(*job);

        ORIBUS_LOG_WARN("%s ignored Range requests, restarting as a single stream",
                        job->filename.c_str());
        boot_log_note("[download] %s ignored Range, retrying single-stream",
                      job->filename.c_str());

        job->error.clear();
        job->set_state(JobState::Queued);
        return;
    }

    // --- Concurrency fallback ------------------------------------------------
    if (job->throttled.load() && job->ranged.load() && job->chunk_count > 1)
    {
        const int previous = job->chunk_count;
        const int next = previous > 4 ? previous / 2 : 1;

        job->throttled.store(false);
        job->connection_cap = next;
        job->ranged.store(next > 1);
        job->probed.store(true);

        ftruncate(fd, 0);
        close(fd);

        {
            std::lock_guard<std::mutex> guard(job->range_mutex);
            job->ranges.reset(total, next > 1 ? next : 1);
        }
        job->done.store(0);
        job->durable.reset();
        job->speed.store(0.0);
        remove_state_file(*job);

        ORIBUS_LOG_WARN("%s: host refused %d connections (HTTP %d), retrying with %d",
                        job->filename.c_str(), previous, job->throttle_status.load(), next);
        boot_log_note("[download] %s throttled (HTTP %d), retry connections=%d",
                      job->filename.c_str(), job->throttle_status.load(), next);

        job->error.clear();
        job->set_state(JobState::Queued);
        return;
    }

    if (any_paused || job->pause_req.load())
    {
        save_job_state(*job);
        job->done.store(job->durable.bytes());
        close(fd);
        job->error.clear();
        job->set_state(JobState::Paused);
        ORIBUS_LOG_INFO("job %llu paused at %s", static_cast<unsigned long long>(job->id),
                        format_bytes(done).c_str());
        return;
    }

    if (any_failed || (total > 0 && done < total))
    {
        // Fail and survive: flush the completed intervals, close the
        // descriptor, and leave the partial file plus its sidecar in place.
        save_job_state(*job);
        job->done.store(job->durable.bytes());
        close(fd);
        job->speed.store(0.0);

        if (job->link_expired.load() && done > 0)
        {
            job->error = "Link expired - refresh URL to resume";
            job->set_state(JobState::LinkExpired);
            ORIBUS_LOG_WARN("job %llu link expired at %s - progress preserved for a refresh",
                            static_cast<unsigned long long>(job->id),
                            format_bytes(done).c_str());
            return;
        }

        job->error = first_error.empty() ? "download interrupted" : first_error;
        job->set_state(JobState::Failed);
        ORIBUS_LOG_ERROR("job %llu failed: %s", static_cast<unsigned long long>(job->id),
                         job->error.c_str());
        return;
    }

    if (total > 0 && ftruncate(fd, static_cast<off_t>(total)) != 0)
        ORIBUS_LOG_WARN("ftruncate(%llu) failed for %s", static_cast<unsigned long long>(total),
                        job->filename.c_str());

    if (total == 0)
        job->total.store(done);

    // Publish the finished metrics before the durability sync: the async
    // writer has been flushed and joined, and a full-file fsync must not make
    // the last 0.1% look like a speed drop.
    job->done.store(total > 0 ? total : done);
    job->speed.store(0.0);
    job->error.clear();
    job->set_state(JobState::Completed);

    sync_close_in_background(fd, job->state_path);

    ORIBUS_LOG_INFO("job %llu complete: %s (%s)", static_cast<unsigned long long>(job->id),
                    job->path.c_str(), format_bytes(done).c_str());
    notify("OribusDM: " + job->filename + " downloaded");

    // v1.0.26: Auto-Install Completed PKGs. The gate guarantees exactly one
    // BGFT hand-off per job; the hook is the web server's saved-package
    // installer (available in both the .pkg app and the background PRX).
    if (job->auto_install_gate.should_attempt(impl_->auto_install_pkgs.load(), job->path))
    {
        std::function<bool(const JobInfo &)> hook;
        {
            std::lock_guard<std::mutex> guard(impl_->hook_mutex);
            hook = impl_->install_hook;
        }

        if (hook)
        {
            JobInfo info;
            info.id = job->id;
            info.filename = job->filename;
            info.path = job->path;
            info.total = job->total.load();
            info.done = job->done.load();
            info.state = JobState::Completed;

            if (hook(info))
                notify("OribusDM: Installing " + job->filename + "...");
            else
                ORIBUS_LOG_WARN("[install] auto-install hand-off failed for %s",
                                job->path.c_str());
        }
        else
        {
            ORIBUS_LOG_WARN("[install] auto-install enabled but no installer hook is set");
        }
    }

    if (impl_->auto_unzip.load() && is_zip_archive(job->path))
    {
        job->set_state(JobState::Extracting);

        std::string stem = path_basename(job->path);
        const size_t dot = stem.find_last_of('.');
        if (dot != std::string::npos && dot > 0)
            stem = stem.substr(0, dot);

        const std::string destination = path_join(path_dirname(job->path), stem);
        ExtractStats stats;
        std::string error;

        if (extract_zip_archive(job->path, destination, stats, error))
        {
            job->extracted.store(true);
            ORIBUS_LOG_INFO("auto-extracted %llu file(s) into %s",
                            static_cast<unsigned long long>(stats.files), destination.c_str());
            notify("OribusDM: extracted " + job->filename);
        }
        else
        {
            job->error = error;
            ORIBUS_LOG_ERROR("auto-extract failed for %s: %s", job->filename.c_str(), error.c_str());
        }

        job->set_state(JobState::Completed);
    }
}

} // namespace oribus
