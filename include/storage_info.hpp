/* OribusDM - PS4 download manager
 * storage_info.hpp - mount-aware free/total space resolution.
 *
 * statfs() fails on a leaf that does not exist yet (or on a filesystem whose
 * counters are zero), which is how /data/pkg ended up reporting "n/a". The
 * resolver walks from the requested path up through its parents until a real
 * mount answers, so a missing subdirectory still reports the space of the
 * filesystem that will host it.
 *
 * Header-only and probe-injectable so the fallback order can be unit tested
 * without a console.
 */
#ifndef ORIBUS_STORAGE_INFO_HPP
#define ORIBUS_STORAGE_INFO_HPP

#include <algorithm>
#include <cerrno>
#include <functional>
#include <string>
#include <vector>

#include <fcntl.h>
#include <unistd.h>

#include "oribus.hpp"

namespace oribus {

using StorageProbe = std::function<StorageInfo(const std::string &)>;

// "/data/pkg" -> "/data"; "/data" -> "/"; "/" -> "" (stop).
inline std::string parent_of(const std::string &path)
{
    if (path.empty() || path == "/")
        return std::string();

    std::string trimmed = path;
    while (trimmed.size() > 1 && trimmed.back() == '/')
        trimmed.pop_back();

    const size_t slash = trimmed.find_last_of('/');
    if (slash == std::string::npos)
        return std::string();
    if (slash == 0)
        return "/";
    return trimmed.substr(0, slash);
}

// Resolve `path`, then each parent, then any `before_root` extras (for example
// "/user" on the PS4), and finally "/". Returns the first probe that reports a
// mounted filesystem with a non-zero total; `info.mount` names the path that
// answered. Returns a default (ok == false) when nothing resolves.
inline StorageInfo resolve_storage(const std::string &path, const StorageProbe &probe,
                                   const std::vector<std::string> &before_root = {})
{
    std::vector<std::string> chain;
    std::string candidate = path.empty() ? std::string("/") : path;

    while (!candidate.empty() && candidate != "/")
    {
        chain.push_back(candidate);
        candidate = parent_of(candidate);
    }

    for (const std::string &extra : before_root)
    {
        if (!extra.empty() && extra != "/")
            chain.push_back(extra);
    }

    chain.push_back("/");

    std::vector<std::string> tried;
    for (const std::string &current : chain)
    {
        if (std::find(tried.begin(), tried.end(), current) != tried.end())
            continue;
        tried.push_back(current);

        StorageInfo info = probe(current);
        if (info.ok && info.total_bytes > 0)
        {
            if (info.mount.empty())
                info.mount = current;
            return info;
        }
    }

    return StorageInfo{};
}

// USB sticks may enumerate as usb0 or usb1. Only those two mounts are probed:
// falling back to "/" here would present internal space as external storage.
inline StorageInfo resolve_usb_storage(const StorageProbe &probe,
                                       const std::vector<std::string> &mounts)
{
    for (const std::string &mount : mounts)
    {
        if (mount.empty())
            continue;

        StorageInfo info = probe(mount);
        if (info.ok && info.total_bytes > 0)
        {
            if (info.mount.empty())
                info.mount = mount;
            return info;
        }
    }

    return StorageInfo{};
}

// Retail sandboxes can refuse O_RDONLY on a directory descriptor. Those errors
// are worth retrying on a regular file inside the same mount; ENOENT is not
// (the parent-mount walk handles a missing leaf).
inline bool storage_needs_file_fallback(int err)
{
    return err == EISDIR || err == EACCES || err == EPERM || err == EBADF || err == EINVAL;
}

// Open <dir>/oribusdm.log, else create <dir>/.oribusdm_probe, so fstatfs() can
// run on a regular-file descriptor. `temp_path` is set when a probe file was
// created and must be unlinked by the caller.
inline int open_storage_probe_file(const std::string &dir, std::string &temp_path)
{
    temp_path.clear();
    if (dir.empty())
        return -1;

    const std::string base = (dir.back() == '/') ? dir : dir + "/";

    const std::string log_path = base + "oribusdm.log";
    int fd = open(log_path.c_str(), O_RDONLY);
    if (fd >= 0)
        return fd;

    const std::string probe_path = base + ".oribusdm_probe";
    fd = open(probe_path.c_str(), O_RDONLY | O_CREAT, 0600);
    if (fd >= 0)
        temp_path = probe_path;
    return fd;
}

} // namespace oribus

#endif // ORIBUS_STORAGE_INFO_HPP
