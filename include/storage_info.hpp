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

#include <functional>
#include <string>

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

// Resolve `path`, then each parent, returning the first probe that reports a
// mounted filesystem with a non-zero total. `info.mount` names the path that
// actually answered. Returns a default (ok == false) when nothing resolves.
inline StorageInfo resolve_storage(const std::string &path, const StorageProbe &probe)
{
    std::string candidate = path.empty() ? std::string("/") : path;

    while (!candidate.empty())
    {
        StorageInfo info = probe(candidate);
        if (info.ok && info.total_bytes > 0)
        {
            if (info.mount.empty())
                info.mount = candidate;
            return info;
        }

        candidate = parent_of(candidate);
    }

    return StorageInfo{};
}

} // namespace oribus

#endif // ORIBUS_STORAGE_INFO_HPP
