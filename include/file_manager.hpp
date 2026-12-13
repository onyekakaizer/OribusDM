/* OribusDM - PS4 download manager
 * file_manager.hpp - saved-file listing and deletion for the save folders.
 *
 * Pure POSIX (opendir/stat/free-space helper/unlink) so it can be unit tested
 * on a workstation and carries no dependency on the download engine.
 *
 * Listing rules:
 *   - non-log dotfiles (.oribusdm.lock, ...) and incomplete "<file>.part"
 *     temporaries are NEVER listed; they are implementation detail;
 *   - every "*.log" file, including the hidden .oribusdm_prx.log and
 *     .oribusdm_inject.log, stays visible so the Web UI can render its View
 *     button (v1.0.33);
 *   - every other regular file in the folder is listed, so leftovers from older
 *     sessions can always be cleaned up;
 *   - a "<file>.state" sidecar is hidden while "<file>" exists, because it is
 *     bookkeeping for that download;
 *   - an orphaned "<file>.state" (its payload is gone) is surfaced so the user
 *     can delete it;
 *   - `active` is true only for files owned by a *live* queued/downloading job.
 */
#ifndef ORIBUS_FILE_MANAGER_HPP
#define ORIBUS_FILE_MANAGER_HPP

#include <cstdint>
#include <string>
#include <vector>

#include "oribus.hpp"

namespace oribus {

struct SavedFile
{
    std::string name;
    // Bytes the user has actually downloaded. For a finished file this is the
    // real st_size; for an active job it is the live byte count, not the sparse
    // preallocated length.
    uint64_t size = 0;
    // Preallocated length of an active sparse file (0 for finished files), so
    // the UI can show "12.4 MB of 1.8 GB" while a download runs.
    uint64_t full_size = 0;
    bool active = false;      // a live queued/downloading job owns this name
    bool package = false;     // .pkg
    bool archive = false;     // .zip
    bool sidecar = false;     // "<file>.state"
    bool orphan = false;      // sidecar whose payload file is gone
};

// Live progress for one file. The engine preallocates the destination to its
// final length (ftruncate) when a ranged download starts, so st_size reports
// the full unfinished size and st_blocks reports the sparse allocation; neither
// is the number SAVED FILES should display.
struct ActiveFileProgress
{
    std::string name;
    uint64_t downloaded = 0;
};

// The size SAVED FILES reports:
//   finished file            -> true st_size (never st_blocks)
//   active sparse file       -> downloaded byte count
inline uint64_t saved_file_display_size(uint64_t st_size, bool active,
                                        const ActiveFileProgress *progress)
{
    if (active && progress != nullptr)
        return progress->downloaded;
    return st_size;
}

struct FileListing
{
    std::string directory;
    uint64_t free_bytes = 0;
    uint64_t total_bytes = 0;
    std::vector<SavedFile> files;
    bool ok = false;
    std::string error;
};

// v1.0.32: entries that must never appear in SAVED FILES / GET /api/files.
// Internal dotfiles and incomplete .part temporaries are hidden; a finished
// payload (including a `.pkg`) is shown.
inline bool saved_file_is_log(const std::string &name)
{
    return ends_with_ci(name, ".log");
}

inline bool saved_file_is_hidden(const std::string &name)
{
    if (name.empty())
        return true;
    if (ends_with_ci(name, ".part"))
        return true;
    // Dotfiles are implementation detail, except logs the user can inspect.
    if (name[0] == '.' && !saved_file_is_log(name))
        return true;
    return false;
}

// Reject anything that could escape the save directory: "", ".", "..",
// absolute paths, separators, control bytes.
bool is_safe_file_name(const std::string &name);

// List the regular files of `directory`, sorted by name. `active_names` holds
// the basenames owned by live jobs (see active_file_names()); `active_progress`
// carries their downloaded byte counts (see active_file_progress()).
FileListing list_saved_files(const std::string &directory,
                             const std::vector<std::string> &active_names,
                             const std::vector<ActiveFileProgress> &active_progress = {});

// Delete `name` from `directory`; deleting a payload also removes its
// "<name>.state" sidecar. Orphaned sidecars are deletable, paired sidecars are
// refused (delete the payload instead). Refuses unsafe names, active downloads
// and anything that is not a regular file.
bool delete_saved_file(const std::string &directory, const std::string &name,
                       const std::vector<std::string> &active_names,
                       std::string &error);

// "<name>.state" for a saved file, or "" when the name is unsafe.
std::string state_sidecar_for(const std::string &name);

} // namespace oribus

#endif // ORIBUS_FILE_MANAGER_HPP
