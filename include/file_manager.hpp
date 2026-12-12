/* OribusDM - PS4 download manager
 * file_manager.hpp - saved-file listing and deletion for the save folders.
 *
 * Pure POSIX (opendir/stat/free-space helper/unlink) so it can be unit tested
 * on a workstation and carries no dependency on the download engine.
 */
#ifndef ORIBUS_FILE_MANAGER_HPP
#define ORIBUS_FILE_MANAGER_HPP

#include <cstdint>
#include <string>
#include <vector>

namespace oribus {

struct SavedFile
{
    std::string name;
    uint64_t size = 0;
    bool active = false;      // a download job owns this name
    bool package = false;     // .pkg
    bool archive = false;     // .zip
};

struct FileListing
{
    std::string directory;
    uint64_t free_bytes = 0;
    std::vector<SavedFile> files;
    bool ok = false;
    std::string error;
};

// Reject anything that could escape the save directory: "", ".", "..",
// absolute paths, separators, control bytes.
bool is_safe_file_name(const std::string &name);

// Internal bookkeeping that must never appear in the file browser:
// "*.state" sidecars, the application log, dotfiles.
bool is_internal_file(const std::string &name);

// List the user-visible files of `directory`, sorted by name. Entries whose
// name is in `locked_names` are flagged active.
FileListing list_saved_files(const std::string &directory,
                             const std::vector<std::string> &locked_names);

// Delete `name` from `directory` and its "<name>.state" sidecar. Refuses
// unsafe names, active downloads and anything that is not a regular file.
bool delete_saved_file(const std::string &directory, const std::string &name,
                       const std::vector<std::string> &locked_names,
                       std::string &error);

// "<name>.state" for a saved file, or "" when the name is unsafe.
std::string state_sidecar_for(const std::string &name);

} // namespace oribus

#endif // ORIBUS_FILE_MANAGER_HPP
