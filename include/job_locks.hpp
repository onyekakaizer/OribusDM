/* OribusDM - PS4 download manager
 * job_locks.hpp - which saved files are owned by a live/resumable job.
 *
 * Two different views of ownership:
 *   - active_file_names(): files a *live* job (queued/probing/downloading/
 *     extracting) is using. These get the ACTIVE badge and refuse deletion.
 *   - locked_file_names(): every resumable job's file. Kept for engine-side
 *     bookkeeping; the browser no longer blocks paused/failed leftovers, so
 *     they always expose a normal Delete action.
 */
#ifndef ORIBUS_JOB_LOCKS_HPP
#define ORIBUS_JOB_LOCKS_HPP

#include <string>
#include <vector>

#include "file_manager.hpp"
#include "idm_engine.hpp"
#include "oribus.hpp"

namespace oribus {

inline bool job_locks_its_file(JobState state)
{
    switch (state)
    {
    case JobState::Queued:
    case JobState::Probing:
    case JobState::Downloading:
    case JobState::Paused:
    case JobState::Extracting:
    case JobState::Failed:
    case JobState::LinkExpired:
        return true;
    case JobState::Completed:
    case JobState::Cancelled:
        return false;
    }
    return false;
}

// Files owned by a *live* download: queued, probing, downloading, extracting.
// Only these get the ACTIVE badge and refuse deletion from the file browser;
// paused/failed/link-expired partials are user-deletable leftovers.
inline bool job_is_live(JobState state)
{
    return state == JobState::Queued || state == JobState::Probing ||
           state == JobState::Downloading || state == JobState::Extracting;
}

inline std::vector<std::string> active_file_names(const std::vector<JobInfo> &jobs)
{
    std::vector<std::string> names;

    for (const JobInfo &job : jobs)
    {
        if (!job_is_live(job.state))
            continue;

        if (!job.filename.empty())
            names.push_back(job.filename);

        const std::string basename = path_basename(job.path);
        if (!basename.empty() && basename != job.filename)
            names.push_back(basename);
    }

    return names;
}

// Live downloaded byte counts for the SAVED FILES listing: an active job's
// destination is sparse-preallocated to the final size, so the browser must
// show the bytes already on disk instead of st_size.
inline std::vector<ActiveFileProgress> active_file_progress(const std::vector<JobInfo> &jobs)
{
    std::vector<ActiveFileProgress> progress;

    for (const JobInfo &job : jobs)
    {
        if (!job_is_live(job.state))
            continue;

        if (!job.filename.empty())
            progress.push_back({job.filename, job.done});

        const std::string basename = path_basename(job.path);
        if (!basename.empty() && basename != job.filename)
            progress.push_back({basename, job.done});
    }

    return progress;
}

// File names (basenames) that must be protected in the save folder listing.
inline std::vector<std::string> locked_file_names(const std::vector<JobInfo> &jobs)
{
    std::vector<std::string> names;

    for (const JobInfo &job : jobs)
    {
        if (!job_locks_its_file(job.state))
            continue;

        if (!job.filename.empty())
            names.push_back(job.filename);

        const std::string basename = path_basename(job.path);
        if (!basename.empty() && basename != job.filename)
            names.push_back(basename);
    }

    return names;
}

} // namespace oribus

#endif // ORIBUS_JOB_LOCKS_HPP
