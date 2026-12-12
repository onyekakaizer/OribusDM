/* OribusDM - PS4 download manager
 * job_locks.hpp - which saved files are owned by a live/resumable job.
 *
 * The file browser must not delete a file that a job is still writing to, or
 * one that a paused/failed job needs in order to resume. Completed and
 * cancelled jobs do not lock their file: those packages are exactly what users
 * want to clean up.
 */
#ifndef ORIBUS_JOB_LOCKS_HPP
#define ORIBUS_JOB_LOCKS_HPP

#include <string>
#include <vector>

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
        return true;
    case JobState::Completed:
    case JobState::Cancelled:
        return false;
    }
    return false;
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
