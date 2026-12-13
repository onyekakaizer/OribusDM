/* OribusDM - PS4 download manager
 * storage_diag.hpp - one-line storage probe diagnostic for /api/status.
 *
 * `storage_info()` logs the full fstatfs/getfsstat trace, but the web UI needs
 * the exact probe result for /data/pkg on screen: which call answered, the
 * errno that made the previous one fail, the mount that matched and the
 * counters it returned. This header formats that state into a short,
 * newline-free string that survives JSON escaping and the console's width.
 *
 * Pure formatting so the exact wording can be unit tested on a workstation.
 */
#ifndef ORIBUS_STORAGE_DIAG_HPP
#define ORIBUS_STORAGE_DIAG_HPP

#include <cstdio>
#include <cstdint>
#include <string>

namespace oribus {

struct StorageDiag
{
    std::string path;              // "/data/pkg"
    int open_errno = 0;            // errno from open(), 0 when it succeeded
    int fstatfs_rc = 0;            // 0 = success
    int fstatfs_errno = 0;
    bool file_fallback = false;    // regular-file descriptor was used
    bool fstatfs_ok = false;
    bool getfsstat_used = false;
    bool getfsstat_ok = false;
    std::string getfsstat_detail;  // "4 mounts", "unavailable (...)"
    // v1.0.22 primary provider (libSceAppInstUtil / libkernel), when exported.
    std::string provider;
    std::string mount;             // mount that answered
    uint64_t total_bytes = 0;
    uint64_t free_bytes = 0;
};

// Example: "/data/pkg: fstatfs errno=13 (file fallback); getfsstat 4 mounts ->
// mount=/data total=1999999 free=123456"
inline std::string format_storage_diag(const StorageDiag &diag)
{
    std::string text = diag.path.empty() ? std::string("/data/pkg") : diag.path;
    text += ": ";

    if (!diag.provider.empty())
        text += diag.provider + "; ";

    if (diag.fstatfs_ok)
    {
        text += "fstatfs ok";
        if (diag.file_fallback)
            text += " (file fallback)";
    }
    else
    {
        text += "fstatfs failed";
        if (diag.fstatfs_errno != 0)
        {
            char errno_text[32];
            std::snprintf(errno_text, sizeof(errno_text), " errno=%d", diag.fstatfs_errno);
            text += errno_text;
        }
        if (diag.open_errno != 0 && diag.open_errno != diag.fstatfs_errno)
        {
            char open_text[32];
            std::snprintf(open_text, sizeof(open_text), " open errno=%d", diag.open_errno);
            text += open_text;
        }
        if (diag.file_fallback)
            text += " (file fallback)";
    }

    if (diag.getfsstat_used)
    {
        text += "; getfsstat ";
        text += diag.getfsstat_detail.empty()
                    ? (diag.getfsstat_ok ? "ok" : "failed")
                    : diag.getfsstat_detail;
    }

    if (!diag.mount.empty())
    {
        text += " -> mount=" + diag.mount;
        char counters[64];
        std::snprintf(counters, sizeof(counters), " total=%llu free=%llu",
                      static_cast<unsigned long long>(diag.total_bytes),
                      static_cast<unsigned long long>(diag.free_bytes));
        text += counters;
    }
    else if (diag.fstatfs_ok || diag.getfsstat_ok)
    {
        text += " (no mount matched)";
    }

    return text;
}

} // namespace oribus

#endif // ORIBUS_STORAGE_DIAG_HPP
