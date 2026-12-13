/* OribusDM - PS4 download manager
 * file_manager.cpp - directory listing and deletion for /data/pkg and usb0.
 */
#include "file_manager.hpp"

#include "oribus.hpp"

#include <algorithm>
#include <cerrno>
#include <cstring>

#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

namespace oribus {
namespace {

bool contains_control_bytes(const std::string &value)
{
    for (char c : value)
    {
        const unsigned char uc = static_cast<unsigned char>(c);
        if (uc < 0x20 || uc == 0x7f)
            return true;
    }
    return false;
}

bool is_locked(const std::vector<std::string> &locked_names, const std::string &name)
{
    return std::find(locked_names.begin(), locked_names.end(), name) != locked_names.end();
}

} // namespace

bool is_safe_file_name(const std::string &name)
{
    if (name.empty() || name == "." || name == "..")
        return false;

    // A save-folder entry is a single path component: no separators, no drive
    // letters, no traversal, no control bytes.
    if (name.find('/') != std::string::npos)
        return false;
    if (name.find('\\') != std::string::npos)
        return false;
    if (name.find(':') != std::string::npos)
        return false;
    if (contains_control_bytes(name))
        return false;

    return true;
}

std::string state_sidecar_for(const std::string &name)
{
    if (!is_safe_file_name(name))
        return std::string();
    return name + ".state";
}

FileListing list_saved_files(const std::string &directory,
                             const std::vector<std::string> &active_names,
                             const std::vector<ActiveFileProgress> &active_progress)
{
    FileListing listing;
    listing.directory = directory;

    if (!dir_exists(directory))
    {
        listing.error = "folder not found: " + directory;
        return listing;
    }

    const StorageInfo storage = storage_info(directory);
    listing.free_bytes = storage.free_bytes;
    listing.total_bytes = storage.total_bytes;

    DIR *handle = opendir(directory.c_str());
    if (handle == nullptr)
    {
        listing.error = "cannot open " + directory;
        return listing;
    }

    // First pass: every regular file, "." and ".." excluded.
    std::vector<std::string> names;
    struct dirent *entry = nullptr;
    while ((entry = readdir(handle)) != nullptr)
    {
        const std::string name = entry->d_name;
        if (name == "." || name == "..")
            continue;

        // v1.0.32: never surface internal dotfiles or incomplete temporaries.
        if (saved_file_is_hidden(name))
            continue;

        const std::string path = path_join(directory, name);
        struct stat info;
        if (stat(path.c_str(), &info) != 0 || !S_ISREG(info.st_mode))
            continue;

        names.push_back(name);
    }
    closedir(handle);

    std::sort(names.begin(), names.end());

    for (const std::string &name : names)
    {
        const bool sidecar = ends_with_ci(name, ".state");
        const bool orphan = sidecar &&
                            !file_exists(path_join(directory, name.substr(0, name.size() - 6)));

        // A sidecar next to a live payload is implementation detail.
        if (sidecar && !orphan)
            continue;

        const std::string path = path_join(directory, name);
        struct stat info;
        if (stat(path.c_str(), &info) != 0 || !S_ISREG(info.st_mode))
            continue;

        SavedFile file;
        file.name = name;
        file.active = !sidecar && is_locked(active_names, name);

        const ActiveFileProgress *progress = nullptr;
        if (file.active)
        {
            for (const ActiveFileProgress &candidate : active_progress)
            {
                if (candidate.name == name)
                {
                    progress = &candidate;
                    break;
                }
            }
        }

        // st_size on its own is wrong for an active download: the destination
        // was ftruncate()d to the final length, and st_blocks only counts the
        // sparse extents. Use the live byte count while a job owns the file.
        file.size = saved_file_display_size(static_cast<uint64_t>(info.st_size),
                                            file.active, progress);
        if (file.active && progress != nullptr &&
            static_cast<uint64_t>(info.st_size) > file.size)
            file.full_size = static_cast<uint64_t>(info.st_size);

        file.package = !sidecar && ends_with_ci(name, ".pkg");
        file.archive = !sidecar && ends_with_ci(name, ".zip");
        file.sidecar = sidecar;
        file.orphan = orphan;
        listing.files.push_back(file);
    }

    listing.ok = true;
    return listing;
}

bool delete_saved_file(const std::string &directory, const std::string &name,
                       const std::vector<std::string> &active_names,
                       std::string &error)
{
    error.clear();

    if (!is_safe_file_name(name))
    {
        error = "invalid file name";
        return false;
    }

    if (is_locked(active_names, name))
    {
        error = "file is in use by a download";
        return false;
    }

    if (!dir_exists(directory))
    {
        error = "folder not found";
        return false;
    }

    const bool sidecar = ends_with_ci(name, ".state");

    // Deleting a sidecar while its payload still exists would resurrect an
    // inconsistent resume entry; the payload must go first (and takes its
    // sidecar with it).
    if (sidecar && file_exists(path_join(directory, name.substr(0, name.size() - 6))))
    {
        error = "paired .state sidecar - delete the downloaded file instead";
        return false;
    }

    const std::string path = path_join(directory, name);

    struct stat info;
    if (stat(path.c_str(), &info) != 0)
    {
        error = "file not found";
        return false;
    }
    if (!S_ISREG(info.st_mode))
    {
        error = "not a regular file";
        return false;
    }

    if (unlink(path.c_str()) != 0)
    {
        error = std::string("delete failed (errno ") + std::to_string(errno) + ")";
        return false;
    }

    // A leftover sidecar would resurrect a ghost resume entry on next boot.
    if (!sidecar)
    {
        const std::string sidecar_path = path + ".state";
        if (file_exists(sidecar_path))
            unlink(sidecar_path.c_str());
    }

    return true;
}

} // namespace oribus
