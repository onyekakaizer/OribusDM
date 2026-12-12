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

bool is_internal_file(const std::string &name)
{
    if (name.empty())
        return true;
    if (name[0] == '.')
        return true;
    if (ends_with_ci(name, ".state"))
        return true;
    if (ends_with_ci(name, ".part"))
        return true;
    if (name == "oribusdm.log")
        return true;

    return false;
}

std::string state_sidecar_for(const std::string &name)
{
    if (!is_safe_file_name(name))
        return std::string();
    return name + ".state";
}

FileListing list_saved_files(const std::string &directory,
                             const std::vector<std::string> &locked_names)
{
    FileListing listing;
    listing.directory = directory;

    if (!dir_exists(directory))
    {
        listing.error = "folder not found: " + directory;
        return listing;
    }

    listing.free_bytes = free_space(directory);

    DIR *handle = opendir(directory.c_str());
    if (handle == nullptr)
    {
        listing.error = "cannot open " + directory;
        return listing;
    }

    struct dirent *entry = nullptr;
    while ((entry = readdir(handle)) != nullptr)
    {
        const std::string name = entry->d_name;
        if (name == "." || name == "..")
            continue;
        if (is_internal_file(name))
            continue;

        const std::string path = path_join(directory, name);

        struct stat info;
        if (stat(path.c_str(), &info) != 0)
            continue;
        if (!S_ISREG(info.st_mode))
            continue;

        SavedFile file;
        file.name = name;
        file.size = static_cast<uint64_t>(info.st_size);
        file.active = is_locked(locked_names, name);
        file.package = ends_with_ci(name, ".pkg");
        file.archive = ends_with_ci(name, ".zip");
        listing.files.push_back(file);
    }

    closedir(handle);

    std::sort(listing.files.begin(), listing.files.end(),
              [](const SavedFile &a, const SavedFile &b) { return a.name < b.name; });

    listing.ok = true;
    return listing;
}

bool delete_saved_file(const std::string &directory, const std::string &name,
                       const std::vector<std::string> &locked_names,
                       std::string &error)
{
    error.clear();

    if (!is_safe_file_name(name))
    {
        error = "invalid file name";
        return false;
    }

    if (is_locked(locked_names, name))
    {
        error = "file is in use by a download";
        return false;
    }

    if (!dir_exists(directory))
    {
        error = "folder not found";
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
    const std::string sidecar = path + ".state";
    if (file_exists(sidecar))
        unlink(sidecar.c_str());

    return true;
}

} // namespace oribus
