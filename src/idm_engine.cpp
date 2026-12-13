/* OribusDM - PS4 download manager
 * idm_engine.cpp - 16-connection segmented downloader with resume support.
 */
#include "idm_engine.hpp"

#include "archive_extractor.hpp"
#include "boot_log.hpp"
#include "chunk_plan.hpp"
#include "disk_space.hpp"
#include "download_state.hpp"
#include "http_client.hpp"
#include "link_guard.hpp"
#include "oribus.hpp"
#include "thread_util.hpp"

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
constexpr int kMonitorTickMs = 400;
constexpr int kStateSaveIntervalMs = 2000;

bool is_zip_archive(const std::string &path)
{
    return ends_with_ci(path, ".zip");
}

} // namespace

const char *job_state_name(JobState state)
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

bool job_state_is_active(JobState state)
{
    return state == JobState::Probing || state == JobState::Downloading ||
           state == JobState::Extracting;
}

bool job_state_is_finished(JobState state)
{
    // LinkExpired is intentionally NOT finished: it still owns resumable bytes
    // on disk and must survive [R2] "clear finished" / clear_finished().
    return state == JobState::Completed || state == JobState::Failed ||
           state == JobState::Cancelled;
}

// ---------------------------------------------------------------------------
// Job
// ---------------------------------------------------------------------------
struct IdmEngine::Job
{
    uint64_t id = 0;

    std::string url;
    std::string dir;
    std::string filename;
    std::string path;
    std::string state_path;
    std::string error;

    // Browser session headers (optional), persisted in the .state sidecar.
    std::string referer;
    std::string cookie;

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
    uint64_t chunk_start[kMaxConnections] = {};
    uint64_t chunk_end[kMaxConnections] = {};
    std::atomic<uint64_t> chunk_done[kMaxConnections];

    Job()
    {
        for (int i = 0; i < kMaxConnections; ++i)
        {
            chunk_done[i].store(0);
            chunk_start[i] = 0;
            chunk_end[i] = 0;
        }
    }

    HttpAuth auth() const
    {
        HttpAuth headers;
        headers.referer = referer;
        headers.cookie = cookie;
        return headers;
    }

    JobState get_state() const { return static_cast<JobState>(state.load()); }
    void set_state(JobState value) { state.store(static_cast<int>(value)); }
};

namespace {

// Per-worker disk writer that coalesces the network sink into large positional
// writes. libSceHttp hands back whatever a single socket read produced (often
// 8-64 KiB), and pwrite()ing each fragment straight through turns 12 streams
// into a storm of small, interleaved HDD writes. Buffering kWriteBufferSize
// bytes turns that into one sequential extent per worker.
//
// Two invariants make this safe to resume from:
//   * the buffer lives on the heap (worker stacks are only 1 MiB), and
//   * chunk_done/done advance only after a batch has actually reached the file,
//     so the .state sidecar can never point past data that is still in RAM.
// A failed flush leaves the counters at the last durable byte; the batch is
// dropped and simply fetched again on resume, which is idempotent.
class ChunkWriter
{
public:
    ChunkWriter(int fd, IdmEngine::Job &job, int index, uint64_t base, uint64_t position)
        : fd_(fd), job_(job), index_(index), base_(base), committed_(position)
    {
        buffer_.resize(kWriteBufferSize);
    }

    uint64_t position() const { return committed_; }

    // DataSink entry point: copy into the batch, flushing whenever it is full.
    bool append(const uint8_t *data, size_t length)
    {
        if (failed_)
            return false;

        size_t offset = 0;

        while (offset < length)
        {
            const size_t room = buffer_.size() - used_;
            const size_t take = (length - offset < room) ? (length - offset) : room;

            std::memcpy(buffer_.data() + used_, data + offset, take);
            used_ += take;
            offset += take;

            if (used_ == buffer_.size() && !flush())
                return false;
        }

        return true;
    }

    // Write the pending batch at its absolute offset. Partial writes are retried;
    // a hard failure is sticky so the worker reports a disk error rather than
    // retrying the same broken volume as if it were a network hiccup.
    bool flush()
    {
        if (failed_)
            return false;
        if (used_ == 0)
            return true;

        size_t written = 0;
        while (written < used_)
        {
            const ssize_t rc = pwrite(fd_, buffer_.data() + written, used_ - written,
                                      static_cast<off_t>(committed_ + written));
            if (rc < 0)
            {
                if (errno == EINTR)
                    continue;

                used_ = 0;
                failed_ = true;
                return false;
            }
            if (rc == 0)
            {
                used_ = 0;
                failed_ = true;
                return false;
            }

            written += static_cast<size_t>(rc);
        }

        committed_ += static_cast<uint64_t>(used_);
        job_.chunk_done[index_].store(committed_ - base_);
        job_.done.fetch_add(static_cast<uint64_t>(used_));
        used_ = 0;
        return true;
    }

    // Only valid with no pending bytes: used when a stream restarts at `position`.
    void reset(uint64_t position)
    {
        used_ = 0;
        committed_ = position;
    }

private:
    int fd_;
    IdmEngine::Job &job_;
    int index_;
    uint64_t base_;
    uint64_t committed_;
    size_t used_ = 0;
    bool failed_ = false;
    std::vector<uint8_t> buffer_;
};

} // namespace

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
    std::atomic<bool> http_ready{false};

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

    DownloadState state;
    state.url = job.url;
    state.filename = job.filename;
    state.referer = job.referer;
    state.cookie = job.cookie;
    state.total = job.total.load();
    state.ranged = job.ranged.load();
    state.connections = job.chunk_count;
    for (int i = 0; i < job.chunk_count; ++i)
        state.chunk_done[i] = job.chunk_done[i].load();

    if (!write_text_file(job.state_path, serialize_download_state(state)))
        ORIBUS_LOG_WARN("could not persist state for %s", job.filename.c_str());
}

bool load_job_state(IdmEngine::Job &job)
{
    std::string data;
    if (!read_text_file(job.state_path, data))
        return false;

    DownloadState state;
    std::string error;
    if (!parse_download_state(data, state, &error))
    {
        ORIBUS_LOG_WARN("ignoring state file %s: %s", job.state_path.c_str(), error.c_str());
        return false;
    }

    if (state.url != job.url)
        return false;

    if (job.total.load() != 0 && state.total != 0 && state.total != job.total.load())
        return false;

    if (state.connections != job.chunk_count)
        return false;

    // Headers are part of the session: resume with exactly what worked before.
    if (!state.referer.empty())
        job.referer = state.referer;
    if (!state.cookie.empty())
        job.cookie = state.cookie;

    job.ranged.store(state.ranged && job.chunk_count > 1);

    uint64_t sum = 0;
    for (int i = 0; i < job.chunk_count; ++i)
    {
        const uint64_t span = job.chunk_end[i] > job.chunk_start[i]
                                  ? (job.chunk_end[i] - job.chunk_start[i] + 1)
                                  : 0;
        uint64_t value = state.chunk_done[i];
        if (span > 0 && value > span)
            value = span;
        job.chunk_done[i].store(value);
        sum += value;
    }

    job.done.store(sum);
    job.probed.store(true);
    return true;
}

void remove_state_file(IdmEngine::Job &job)
{
    if (!job.state_path.empty() && file_exists(job.state_path))
        remove_file(job.state_path);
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

    const ChunkPlan plan = plan_chunks(job.total.load(), job.ranged.load(), cap);

    job.chunk_count = plan.count;
    job.ranged.store(plan.ranged);

    for (int i = 0; i < kMaxConnections; ++i)
    {
        job.chunk_start[i] = plan.start[i];
        job.chunk_end[i] = plan.end[i];
    }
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

    const std::string previous_url = job->url;

    job->url = trimmed;
    if (!referer.empty())
        job->referer = clean_header_value(referer);
    if (!cookie.empty())
        job->cookie = clean_header_value(cookie);

    // Rewrite the sidecar so the resume loads against the fresh URL, keeping
    // every recorded chunk offset. The partial file itself is never touched.
    bool state_rewritten = false;
    if (!job->state_path.empty() && file_exists(job->state_path))
    {
        std::string raw;
        DownloadState persisted;
        if (read_text_file(job->state_path, raw) &&
            parse_download_state(raw, persisted, nullptr))
        {
            persisted = with_refreshed_url(persisted, job->url, job->referer, job->cookie);
            state_rewritten = write_text_file(job->state_path,
                                              serialize_download_state(persisted));
        }
        else
        {
            // Unreadable sidecar: rewrite it from the in-memory offsets instead.
            save_job_state(*job);
            state_rewritten = true;
        }
    }

    job->range_ignored.store(false);
    job->single_retry_done = false;
    job->pause_req.store(false);
    job->cancel_req.store(false);
    job->http_status.store(0);
    job->error.clear();
    job->speed.store(0.0);
    job->set_state(JobState::Queued);

    ORIBUS_LOG_INFO("job %llu refreshed: %s -> %s (%s, state %s)",
                    static_cast<unsigned long long>(id), previous_url.c_str(), trimmed.c_str(),
                    (!job->referer.empty() || !job->cookie.empty()) ? "with session headers"
                                                                   : "no session headers",
                    state_rewritten ? "rewritten" : "none");
    boot_log_note("[download] job %llu link refreshed, resuming with %llu/%llu bytes",
                  static_cast<unsigned long long>(id),
                  static_cast<unsigned long long>(job->done.load()),
                  static_cast<unsigned long long>(job->total.load()));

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
        info.url = job->url;
        info.filename = job->filename.empty() ? filename_from_url(job->url) : job->filename;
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
        info.custom_headers = !job->referer.empty() || !job->cookie.empty();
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

            // Resume on the exact boundaries the sidecar was written with. A
            // v1.0.11 file holds an 8-way map; planning it with today's 12-way
            // default would shift every start/end and silently mismatch the
            // saved offsets, so the saved count is adopted before planning.
            job->connection_cap = state.ranged ? conns : 1;
            if (job->connection_cap < 1)
                job->connection_cap = 1;
            if (job->connection_cap > kMaxConnections)
                job->connection_cap = kMaxConnections;

            apply_chunk_plan(*job);
            if (!load_job_state(*job))
            {
                ORIBUS_LOG_WARN("discarding unreadable state file %s", state_file.c_str());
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
    job->resume_refused.store(false);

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

        UrlInfo info;
        if (!HttpClient::probe(job->url, info, job->auth()))
        {
            job->error = info.error.empty() ? "could not query the server" : info.error;
            job->http_status.store(info.status);
            ORIBUS_LOG_ERROR("probe failed for %s: %s", job->url.c_str(), job->error.c_str());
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

        if (!info.final_url.empty() && info.final_url != job->url)
            ORIBUS_LOG_INFO("resolved %s -> %s", job->url.c_str(), info.final_url.c_str());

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
    apply_chunk_plan(*job);

    bool resumed = false;
    if (file_exists(job->state_path))
        resumed = load_job_state(*job);

    if (!resumed)
    {
        for (int i = 0; i < kMaxConnections; ++i)
            job->chunk_done[i].store(0);
        job->done.store(0);
        remove_state_file(*job);
    }

    const uint64_t total = job->total.load();

    // --- Pre-flight free-space check --------------------------------------
    // Only a fresh output needs this. A resumed job already owns its extent on
    // disk, so charging `total` against the free count again would reject a
    // download that is in fact resumable. The margin also covers the .state
    // sidecar and any later extraction.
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
            // exFAT/PFS can refuse to reserve the extent; writes still extend the
            // file on demand, so this is a performance hint, never a failure.
            ORIBUS_LOG_WARN("pre-allocation failed for %s (errno=%d), growing on demand",
                            job->filename.c_str(), errno);
        }
    }
    else if (resumed && total > 0)
    {
        // Never ftruncate here: the resumed file already spans `total` and may
        // hold completed chunk data past the first missing byte.
        ORIBUS_LOG_INFO("resuming %s, keeping the existing %s allocation",
                        job->filename.c_str(), format_bytes(total).c_str());
    }

    job->set_state(JobState::Downloading);
    job->speed.store(0.0);
    job->error.clear();

    ORIBUS_LOG_INFO("downloading %s (%s) via %d connection(s), %s already present",
                    job->filename.c_str(),
                    total > 0 ? format_bytes(total).c_str() : "unknown size",
                    job->chunk_count,
                    format_bytes(job->done.load()).c_str());

    // --- Workers ----------------------------------------------------------
    const int worker_count = job->chunk_count;
    std::vector<WorkerCode> outcomes(static_cast<size_t>(worker_count), WorkerCode::Ok);
    std::mutex error_mutex;
    std::string first_error;

    const CancelCheck cancelled = [this, &job]() {
        return job->cancel_req.load() || job->pause_req.load() || !impl_->running.load();
    };

    std::vector<oribus::Thread> workers;
    workers.reserve(static_cast<size_t>(worker_count));

    for (int index = 0; index < worker_count; ++index)
    {
        workers.emplace_back();
        const bool started = workers.back().start("oribus-chunk", [this, &job, &outcomes, &error_mutex,
                                                                   &first_error, &cancelled,
                                                                   fd, index, total]() {
            const uint64_t base = job->chunk_start[index];
            const uint64_t last = job->chunk_end[index];
            const bool ranged = job->ranged.load();
            uint64_t pos = base + job->chunk_done[index].load();
            int attempts = 0;

            try
            {
            // One heap-backed batch buffer per worker. Progress counters only
            // advance once a batch is on disk, so a pause/failure can never
            // record bytes that are still sitting in RAM.
            ChunkWriter writer(fd, *job, index, base, pos);
            const DataSink sink = [&writer](const uint8_t *data, size_t length) -> bool {
                return writer.append(data, length);
            };

            for (;;)
            {
                if (job->cancel_req.load() || !impl_->running.load())
                {
                    outcomes[static_cast<size_t>(index)] = WorkerCode::Cancelled;
                    return;
                }
                if (job->pause_req.load())
                {
                    outcomes[static_cast<size_t>(index)] = WorkerCode::Paused;
                    return;
                }
                if (total > 0 && pos > last)
                {
                    outcomes[static_cast<size_t>(index)] = WorkerCode::Ok;
                    return;
                }

                int status = 0;
                uint64_t bytes = 0;
                std::string error;
                bool range_dropped = false;

                const int64_t request_end = ranged ? static_cast<int64_t>(last) : -1;
                std::string content_type;
                bool content_length_known = false;
                uint64_t content_length = 0;
                const bool ok = HttpClient::fetch(job->url, pos, request_end, sink, cancelled,
                                                  &status, &bytes, &error, job->auth(),
                                                  &range_dropped, &content_type,
                                                  &content_length_known, &content_length);

                // Settle the batch before deciding anything else: the sink may
                // have accepted bytes that a cancelled/failed fetch left
                // buffered, and those must not be re-downloaded unnecessarily.
                const bool flushed = writer.flush();
                pos = writer.position();

                if (!flushed)
                {
                    {
                        std::lock_guard<std::mutex> guard(error_mutex);
                        if (first_error.empty())
                            first_error = "cannot write to " + job->filename;
                    }
                    outcomes[static_cast<size_t>(index)] = WorkerCode::Failed;
                    return;
                }

                if (ok)
                {
                    outcomes[static_cast<size_t>(index)] = WorkerCode::Ok;
                    return;
                }
                if (job->cancel_req.load() || !impl_->running.load())
                {
                    outcomes[static_cast<size_t>(index)] = WorkerCode::Cancelled;
                    return;
                }
                if (job->pause_req.load())
                {
                    outcomes[static_cast<size_t>(index)] = WorkerCode::Paused;
                    return;
                }

                // An expired session link is not retryable: stop immediately
                // and let the finaliser keep the partial file for a refresh.
                if (http_status_is_link_expired(status))
                {
                    job->link_expired.store(true);
                    {
                        std::lock_guard<std::mutex> guard(error_mutex);
                        if (first_error.empty())
                        {
                            char message[96];
                            snprintf(message, sizeof(message), "HTTP %d (link expired)", status);
                            first_error = message;
                        }
                    }
                    ORIBUS_LOG_WARN("%s: HTTP %d, session link expired - progress preserved",
                                    job->filename.c_str(), status);
                    outcomes[static_cast<size_t>(index)] = WorkerCode::Failed;
                    return;
                }

                if (range_dropped)
                {
                    const bool has_progress = job->done.load() > 0;

                    ResponseMeta meta;
                    meta.status = status;
                    meta.content_type = content_type;
                    meta.content_length_known = content_length_known;
                    meta.content_length = content_length;

                    if (response_invalidates_saved_progress(meta, total, has_progress))
                    {
                        // A 200 where a range was requested, describing an HTML
                        // page or a different payload. Keep every saved byte.
                        job->link_expired.store(true);
                        {
                            std::lock_guard<std::mutex> guard(error_mutex);
                            if (first_error.empty())
                            {
                                first_error = content_type_is_html(content_type)
                                                  ? "server returned an HTML page (progress kept)"
                                                  : "server payload size changed (progress kept)";
                            }
                        }
                        ORIBUS_LOG_WARN("%s: response no longer matches %s - progress preserved",
                                        job->filename.c_str(), format_bytes(job->done.load()).c_str());
                        outcomes[static_cast<size_t>(index)] = WorkerCode::Failed;
                        return;
                    }

                    if (has_progress)
                    {
                        // The host ignored Range but there is real progress on
                        // disk. Restarting would throw it away, so stop and let
                        // the user decide (refresh / cancel).
                        job->resume_refused.store(true);
                        {
                            std::lock_guard<std::mutex> guard(error_mutex);
                            if (first_error.empty())
                                first_error = "server ignored Range requests (progress kept)";
                        }
                        outcomes[static_cast<size_t>(index)] = WorkerCode::Failed;
                        return;
                    }

                    // Nothing downloaded yet: a clean single-stream restart is
                    // lossless.
                    job->range_ignored.store(true);
                    {
                        std::lock_guard<std::mutex> guard(error_mutex);
                        if (first_error.empty())
                            first_error = "server ignored Range requests";
                    }
                    outcomes[static_cast<size_t>(index)] = WorkerCode::Failed;
                    return;
                }

                // HTTP 429/503 with a ranged plan means the host refused the
                // stream count, not that the bytes are unavailable. Flag it and
                // let the finaliser retry with fewer connections; burning the
                // shared retry budget would only hammer the same limit.
                if (ranged && (status == 429 || status == 503))
                {
                    job->throttle_status.store(status);
                    job->throttled.store(true);
                    {
                        std::lock_guard<std::mutex> guard(error_mutex);
                        if (first_error.empty())
                        {
                            char msg[96];
                            snprintf(msg, sizeof(msg), "host throttled %d connections (HTTP %d)",
                                     job->chunk_count, status);
                            first_error = msg;
                        }
                    }
                    ORIBUS_LOG_WARN("%s: HTTP %d at %d connections, falling back",
                                    job->filename.c_str(), status, job->chunk_count);
                    outcomes[static_cast<size_t>(index)] = WorkerCode::Failed;
                    return;
                }

                ++attempts;
                if (attempts > kMaxRetriesPerChunk)
                {
                    {
                        std::lock_guard<std::mutex> guard(error_mutex);
                        if (first_error.empty())
                        {
                            first_error = error.empty() ? "connection failed" : error;
                            char suffix[96];
                            snprintf(suffix, sizeof(suffix), " (HTTP %d)", status);
                            first_error += suffix;
                        }
                    }
                    outcomes[static_cast<size_t>(index)] = WorkerCode::Failed;
                    return;
                }

                ORIBUS_LOG_WARN("retrying %s chunk %d (%s), attempt %d/%d",
                                job->filename.c_str(), index,
                                error.empty() ? "network error" : error.c_str(),
                                attempts, kMaxRetriesPerChunk);

                for (int sleep_slice = 0; sleep_slice < attempts * 5; ++sleep_slice)
                {
                    if (job->cancel_req.load() || job->pause_req.load() || !impl_->running.load())
                        break;
                    sceKernelUsleep(200 * 1000);
                }
            }
            }
            catch (const std::exception &error)
            {
                {
                    std::lock_guard<std::mutex> guard(error_mutex);
                    if (first_error.empty())
                        first_error = error.what();
                }
                outcomes[static_cast<size_t>(index)] = WorkerCode::Failed;
            }
            catch (...)
            {
                {
                    std::lock_guard<std::mutex> guard(error_mutex);
                    if (first_error.empty())
                        first_error = "worker exception";
                }
                outcomes[static_cast<size_t>(index)] = WorkerCode::Failed;
            }
        });

        if (!started)
        {
            outcomes[static_cast<size_t>(index)] = WorkerCode::Failed;
            if (first_error.empty())
                first_error = "could not start a download thread";
        }
    }

    // --- Monitor: live speed + periodic state flush ------------------------
    std::atomic<bool> workers_done{false};
    oribus::Thread monitor;
    monitor.start("oribus-monitor", [&job, &workers_done]() {
        uint64_t last_done = job->done.load();
        uint64_t last_saved_done = last_done;
        auto last_time = std::chrono::steady_clock::now();
        auto last_save = last_time;
        double smoothed = 0.0;

        while (!workers_done.load())
        {
            sceKernelUsleep(kMonitorTickMs * 1000);
            if (workers_done.load())
                break;

            const auto now = std::chrono::steady_clock::now();
            const double elapsed = std::chrono::duration<double>(now - last_time).count();
            const uint64_t current = job->done.load();

            if (elapsed > 0.05)
            {
                const double instant = static_cast<double>(current - last_done) / elapsed;
                smoothed = (smoothed <= 0.0) ? instant : (smoothed * 0.55 + instant * 0.45);
                job->speed.store(smoothed);
                last_done = current;
                last_time = now;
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
        }

        job->speed.store(0.0);
    });

    for (auto &thread : workers)
        thread.join();

    workers_done.store(true);
    monitor.join();

    // --- Finalise ---------------------------------------------------------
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
        job->error = "cancelled";
        job->set_state(JobState::Cancelled);
        ORIBUS_LOG_INFO("job %llu cancelled", static_cast<unsigned long long>(job->id));
        return;
    }

    // The server advertised ranges (or passed the probe) but answered with a
    // full body. Restart once as a clean single stream rather than failing.
    if (job->range_ignored.load() && job->ranged.load() && !job->single_retry_done)
    {
        if (job->done.load() != 0)
        {
            // Defensive: the worker only sets this with zero progress, but never
            // let a restart discard saved bytes if that ever changes.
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

        for (int i = 0; i < kMaxConnections; ++i)
            job->chunk_done[i].store(0);
        job->done.store(0);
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
    // A worker saw HTTP 429/503, i.e. the host refused this many parallel
    // streams. Chunk boundaries depend on the stream count, so the partial
    // offsets cannot be re-mapped: truncate, re-plan at roughly half the
    // concurrency (16 -> 8 -> 4 -> 1) and start over. Only a ranged job can be
    // demoted, which also guarantees this cannot loop once we reach 1.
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

        for (int i = 0; i < kMaxConnections; ++i)
            job->chunk_done[i].store(0);
        job->done.store(0);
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
        close(fd);
        job->error.clear();
        job->set_state(JobState::Paused);
        ORIBUS_LOG_INFO("job %llu paused at %s", static_cast<unsigned long long>(job->id),
                        format_bytes(job->done.load()).c_str());
        return;
    }

    if (any_failed || (total > 0 && job->done.load() < total))
    {
        // Fail and survive: flush the chunk bitmap, close the descriptor, and
        // leave the partial file plus its .state sidecar exactly where they are.
        save_job_state(*job);
        close(fd);
        job->speed.store(0.0);

        if (job->link_expired.load() && job->done.load() > 0)
        {
            job->error = "link expired (progress saved)";
            job->set_state(JobState::LinkExpired);
            ORIBUS_LOG_WARN("job %llu link expired at %s - progress preserved for a refresh",
                            static_cast<unsigned long long>(job->id),
                            format_bytes(job->done.load()).c_str());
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

    fsync(fd);
    close(fd);

    if (total == 0)
        job->total.store(job->done.load());

    remove_state_file(*job);
    job->error.clear();
    job->set_state(JobState::Completed);
    job->speed.store(0.0);

    ORIBUS_LOG_INFO("job %llu complete: %s (%s)", static_cast<unsigned long long>(job->id),
                    job->path.c_str(), format_bytes(job->done.load()).c_str());
    notify("OribusDM: " + job->filename + " downloaded");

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
