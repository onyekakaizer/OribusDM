/* OribusDM - PS4 download manager
 * oribus.cpp - implementation of the shared helpers.
 */
#include "oribus.hpp"

#include "boot_log.hpp"
#include "ps4_statfs.hpp"
#include "storage_log_gate.hpp"
#include "ps4_modules.hpp"
#include "storage_diag.hpp"
#include "storage_info.hpp"

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>

#include <cerrno>
#include <fcntl.h>
#include <arpa/inet.h>
#include <dirent.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#if defined(ORIBUS_HOST_BUILD)
#include <sys/statvfs.h>
#else
// On retail hardware the OpenOrbis libc's statvfs()/statfs() do not surface the
// kernel counters, and its syscall() is a stub (it sets errno = ENOSYS and
// returns -1 without entering the kernel - verified in the linked libc). The
// supported path is fstatfs() on an opened descriptor, which libc forwards to
// the real libkernel _fstatfs symbol. The reply is read through the FreeBSD 9
// layout in ps4_statfs.hpp rather than the libc's own struct.
//
// The toolchain does NOT define __ORBIS__ (only __FreeBSD__), so the project's
// own host-build macro separates the two implementations.
#include <sys/statfs.h>
#endif

#ifndef ORIBUS_HOST_BUILD
#include <orbis/libkernel.h>
#endif

namespace oribus {

// ---------------------------------------------------------------------------
// String helpers
// ---------------------------------------------------------------------------
std::string to_lower(std::string value)
{
    for (char &c : value)
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
    return value;
}

std::string trim(const std::string &value)
{
    size_t first = 0;
    while (first < value.size() && (value[first] == ' ' || value[first] == '\t' ||
                                    value[first] == '\r' || value[first] == '\n'))
        ++first;

    size_t last = value.size();
    while (last > first && (value[last - 1] == ' ' || value[last - 1] == '\t' ||
                            value[last - 1] == '\r' || value[last - 1] == '\n'))
        --last;

    return value.substr(first, last - first);
}

bool starts_with(const std::string &value, const std::string &prefix)
{
    return value.size() >= prefix.size() && value.compare(0, prefix.size(), prefix) == 0;
}

bool starts_with_ci(const std::string &value, const std::string &prefix)
{
    return value.size() >= prefix.size() &&
           to_lower(value.substr(0, prefix.size())) == to_lower(prefix);
}

bool ends_with_ci(const std::string &value, const std::string &suffix)
{
    return value.size() >= suffix.size() &&
           to_lower(value.substr(value.size() - suffix.size())) == to_lower(suffix);
}

bool contains_ci(const std::string &value, const std::string &needle)
{
    return to_lower(value).find(to_lower(needle)) != std::string::npos;
}

std::vector<std::string> split(const std::string &value, char separator)
{
    std::vector<std::string> parts;
    std::string current;
    for (char c : value)
    {
        if (c == separator)
        {
            parts.push_back(current);
            current.clear();
        }
        else
        {
            current.push_back(c);
        }
    }
    parts.push_back(current);
    return parts;
}

std::string json_escape(const std::string &value)
{
    std::string out;
    out.reserve(value.size() + 8);
    for (unsigned char c : value)
    {
        switch (c)
        {
        case '"':  out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\b': out += "\\b";  break;
        case '\f': out += "\\f";  break;
        case '\n': out += "\\n";  break;
        case '\r': out += "\\r";  break;
        case '\t': out += "\\t";  break;
        default:
            if (c < 0x20)
            {
                char escape[8];
                snprintf(escape, sizeof(escape), "\\u%04x", c);
                out += escape;
            }
            else
            {
                out.push_back(static_cast<char>(c));
            }
            break;
        }
    }
    return out;
}

bool is_http_url(const std::string &url)
{
    return starts_with_ci(url, "http://") || starts_with_ci(url, "https://");
}

std::string url_decode(const std::string &value)
{
    std::string out;
    out.reserve(value.size());
    for (size_t i = 0; i < value.size(); ++i)
    {
        if (value[i] == '%' && i + 2 < value.size())
        {
            const char hi = value[i + 1];
            const char lo = value[i + 2];
            auto hex = [](char c) -> int {
                if (c >= '0' && c <= '9') return c - '0';
                if (c >= 'a' && c <= 'f') return c - 'a' + 10;
                if (c >= 'A' && c <= 'F') return c - 'A' + 10;
                return -1;
            };
            const int h = hex(hi);
            const int l = hex(lo);
            if (h >= 0 && l >= 0)
            {
                out.push_back(static_cast<char>((h << 4) | l));
                i += 2;
                continue;
            }
        }
        out.push_back(value[i]);
    }
    return out;
}

std::string strip_url_query(const std::string &url)
{
    size_t cut = url.find_first_of("?#");
    return cut == std::string::npos ? url : url.substr(0, cut);
}

std::string sanitize_filename(const std::string &name)
{
    std::string out;
    out.reserve(name.size());

    for (char c : name)
    {
        const unsigned char uc = static_cast<unsigned char>(c);
        if (uc < 0x20 || uc == 0x7f)
            continue;
        if (c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' ||
            c == '"' || c == '<' || c == '>' || c == '|')
        {
            out.push_back('_');
        }
        else
        {
            out.push_back(c);
        }
    }

    // Never allow leading dots or spaces to hide the file / break dotfiles.
    while (!out.empty() && (out.front() == '.' || out.front() == ' '))
        out.erase(out.begin());
    while (!out.empty() && (out.back() == ' ' || out.back() == '.'))
        out.pop_back();

    if (out.empty())
        out = "download.bin";
    if (out.size() > 180)
        out = out.substr(0, 180);

    return out;
}

std::string filename_from_url(const std::string &url, const std::string &fallback)
{
    const std::string clean = strip_url_query(url);
    size_t slash = clean.find_last_of('/');
    std::string name = (slash == std::string::npos) ? clean : clean.substr(slash + 1);
    name = url_decode(name);
    name = sanitize_filename(name);

    if (name.empty() || name == "." || name == ".." || name == "download.bin")
    {
        // No usable tail (e.g. "https://host/"): fall back to the host name.
        size_t scheme = clean.find("://");
        if (scheme != std::string::npos)
        {
            std::string host = clean.substr(scheme + 3);
            size_t slash2 = host.find('/');
            if (slash2 != std::string::npos)
                host = host.substr(0, slash2);
            host = sanitize_filename(host);
            if (!host.empty())
                return host + ".bin";
        }
        return fallback;
    }
    return name;
}

std::string path_basename(const std::string &path)
{
    if (path.empty())
        return "";
    size_t slash = path.find_last_of('/');
    if (slash == std::string::npos)
        return path;
    if (slash + 1 >= path.size())
        return path.substr(0, slash);
    return path.substr(slash + 1);
}

std::string path_dirname(const std::string &path)
{
    size_t slash = path.find_last_of('/');
    if (slash == std::string::npos)
        return ".";
    if (slash == 0)
        return "/";
    return path.substr(0, slash);
}

std::string path_join(const std::string &dir, const std::string &name)
{
    if (dir.empty())
        return name;
    if (dir.back() == '/')
        return dir + name;
    return dir + "/" + name;
}

// ---------------------------------------------------------------------------
// Formatting helpers
// ---------------------------------------------------------------------------
std::string format_bytes(uint64_t bytes)
{
    static const char *units[] = {"B", "KB", "MB", "GB", "TB"};
    double value = static_cast<double>(bytes);
    int unit = 0;
    while (value >= 1024.0 && unit < 4)
    {
        value /= 1024.0;
        ++unit;
    }

    char buffer[64];
    if (unit == 0)
        snprintf(buffer, sizeof(buffer), "%llu %s", static_cast<unsigned long long>(bytes), units[unit]);
    else
        snprintf(buffer, sizeof(buffer), "%.1f %s", value, units[unit]);
    return buffer;
}

std::string format_speed(double bytes_per_sec)
{
    if (bytes_per_sec < 1.0)
        return "0 B/s";

    static const char *units[] = {"B/s", "KB/s", "MB/s", "GB/s"};
    double value = bytes_per_sec;
    int unit = 0;
    while (value >= 1024.0 && unit < 3)
    {
        value /= 1024.0;
        ++unit;
    }

    char buffer[64];
    if (unit == 0)
        snprintf(buffer, sizeof(buffer), "%.0f %s", value, units[unit]);
    else
        snprintf(buffer, sizeof(buffer), "%.1f %s", value, units[unit]);
    return buffer;
}

std::string format_eta(double seconds)
{
    if (seconds < 0.0 || seconds > 359999.0)
        return "--:--";

    const uint64_t total = static_cast<uint64_t>(seconds);
    const uint64_t hours = total / 3600;
    const uint64_t minutes = (total % 3600) / 60;
    const uint64_t secs = total % 60;

    char buffer[32];
    if (hours > 0)
        snprintf(buffer, sizeof(buffer), "%02llu:%02llu:%02llu",
                 static_cast<unsigned long long>(hours),
                 static_cast<unsigned long long>(minutes),
                 static_cast<unsigned long long>(secs));
    else
        snprintf(buffer, sizeof(buffer), "%02llu:%02llu",
                 static_cast<unsigned long long>(minutes),
                 static_cast<unsigned long long>(secs));
    return buffer;
}

std::string format_percent(double fraction)
{
    if (fraction < 0.0)
        fraction = 0.0;
    if (fraction > 1.0)
        fraction = 1.0;

    char buffer[16];
    snprintf(buffer, sizeof(buffer), "%5.1f%%", fraction * 100.0);
    return buffer;
}

// ---------------------------------------------------------------------------
// Filesystem helpers
// ---------------------------------------------------------------------------
bool file_exists(const std::string &path)
{
    struct stat st;
    return stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

bool dir_exists(const std::string &path)
{
    struct stat st;
    return stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

bool make_dirs(const std::string &path)
{
    if (path.empty())
        return false;
    if (dir_exists(path))
        return true;

    std::string current;
    current.reserve(path.size());

    size_t index = 0;
    if (path[0] == '/')
    {
        current = "/";
        index = 1;
    }

    while (index <= path.size())
    {
        size_t slash = path.find('/', index);
        const std::string part = path.substr(index, (slash == std::string::npos ? path.size() : slash) - index);
        if (!part.empty())
        {
            if (current.empty() || current.back() != '/')
                current += "/";
            current += part;
            if (mkdir(current.c_str(), 0777) != 0 && errno != EEXIST)
                return false;
        }
        if (slash == std::string::npos)
            break;
        index = slash + 1;
    }

    return dir_exists(path);
}

uint64_t file_size(const std::string &path)
{
    struct stat st;
    if (stat(path.c_str(), &st) != 0)
        return 0;
    return static_cast<uint64_t>(st.st_size);
}

#if !defined(ORIBUS_HOST_BUILD)
namespace {

// getfsstat(2) returns an array of 472-byte FreeBSD 9 statfs records and is the
// last-resort way to answer "how much space is left" when the sandbox refuses
// open()/fstatfs() for every probe candidate. libkernel_sys exports it but is
// not part of the base libkernel import set, so a hard eboot import could make
// the whole package fail to load on firmware without that module. Resolve it
// through the loaded-module table instead: no import, no load-time risk, and a
// clear log line when the firmware declines.
using GetFsStatFn = int (*)(void *buf, long bufsize, int mode);

GetFsStatFn resolve_getfsstat(std::string &source)
{
    static std::mutex mutex;
    static bool tried = false;
    static GetFsStatFn cached = nullptr;
    static std::string cached_source;

    std::lock_guard<std::mutex> guard(mutex);
    if (tried)
    {
        source = cached_source;
        return cached;
    }
    tried = true;

    OrbisKernelModule modules[256];
    std::memset(modules, 0, sizeof(modules));
    size_t available = 0;
    const int32_t list_rc = sceKernelGetModuleList(modules, 256, &available);
    if (list_rc < 0)
    {
        cached_source = "module list unavailable (0x" + std::to_string(static_cast<unsigned>(list_rc)) + ")";
        source = cached_source;
        ORIBUS_LOG_WARN("[storage] getfsstat fallback: sceKernelGetModuleList failed (0x%08X)",
                        static_cast<unsigned>(list_rc));
        return nullptr;
    }

    // Firmware variants fill `available`; a few report the count as the return
    // value instead. Accept either (never more than the array).
    size_t count = available;
    if (count == 0 && list_rc > 0)
        count = static_cast<size_t>(list_rc);
    if (count > 256)
        count = 256;
    for (size_t i = 0; i < count; ++i)
    {
        void *address = nullptr;
        if (sceKernelDlsym(static_cast<int32_t>(modules[i]), "getfsstat", &address) == 0 &&
            address != nullptr)
        {
            cached = reinterpret_cast<GetFsStatFn>(address);
            break;
        }
    }

    if (cached != nullptr)
    {
        cached_source = "resolved from a loaded module";
        ORIBUS_LOG_INFO("[storage] getfsstat resolved from a loaded module (%zu module(s) scanned)",
                        count);
    }
    else
    {
        cached_source = "not exported by any loaded module";
        ORIBUS_LOG_WARN("[storage] getfsstat fallback: no loaded module exports getfsstat");
    }

    source = cached_source;
    return cached;
}

// The mount table changes rarely, but storage_info() runs from the per-frame
// render path. Cache it for 3 s (and failed lookups for 10 s) so the fallback
// never turns into a syscall per frame.
struct MountTableCache
{
    std::vector<ps4_mount_entry> mounts;
    uint64_t fetched_at = 0;
    bool valid = false;
    std::string diagnostic;
};

bool mount_table_snapshot(std::vector<ps4_mount_entry> &mounts, std::string &diagnostic)
{
    static std::mutex mutex;
    static MountTableCache cache;

    std::lock_guard<std::mutex> guard(mutex);

    const uint64_t now = now_ms();
    const uint64_t ttl = cache.valid ? 3000 : 10000;
    if (cache.fetched_at != 0 && now >= cache.fetched_at && now - cache.fetched_at < ttl)
    {
        mounts = cache.mounts;
        diagnostic = cache.diagnostic;
        return cache.valid;
    }

    cache.fetched_at = now;
    cache.valid = false;
    cache.mounts.clear();

    std::string source;
    GetFsStatFn getfsstat = resolve_getfsstat(source);
    if (getfsstat == nullptr)
    {
        cache.diagnostic = "getfsstat unavailable (" + source + ")";
        diagnostic = cache.diagnostic;
        return false;
    }

    // NULL buffer / zero size asks for the number of mounted filesystems.
    const int count = getfsstat(nullptr, 0, kPs4MntNowait);
    if (count <= 0)
    {
        cache.diagnostic = "getfsstat count returned " + std::to_string(count);
        ORIBUS_LOG_WARN("[storage] getfsstat: %s", cache.diagnostic.c_str());
        diagnostic = cache.diagnostic;
        return false;
    }

    // A little slack: a mount can appear between the two calls.
    std::vector<unsigned char> raw(static_cast<size_t>(count + 4) * kPs4StatfsRecordSize);
    const int records = getfsstat(raw.data(), static_cast<long>(raw.size()), kPs4MntNowait);
    if (records < 0)
    {
        cache.diagnostic = "getfsstat failed (" + std::to_string(records) + ")";
        ORIBUS_LOG_WARN("[storage] getfsstat: %s", cache.diagnostic.c_str());
        diagnostic = cache.diagnostic;
        return false;
    }

    cache.mounts = parse_ps4_mount_table(raw.data(),
                                         static_cast<size_t>(records) * kPs4StatfsRecordSize);

    std::string names;
    for (const ps4_mount_entry &mount : cache.mounts)
    {
        if (!names.empty())
            names += ", ";
        names += mount.mount_point;
    }

    cache.valid = !cache.mounts.empty();
    cache.diagnostic = "getfsstat: " + std::to_string(cache.mounts.size()) +
                       " mount(s) [" + names + "]";
    ORIBUS_LOG_INFO("[storage] %s", cache.diagnostic.c_str());
    boot_log_note("[storage] %s", cache.diagnostic.c_str());

    mounts = cache.mounts;
    diagnostic = cache.diagnostic;
    return cache.valid;
}

// Resolve `path`'s storage from the kernel mount table. The longest matching
// f_mntonname prefix wins, so /data/pkg lands on /data (or /data/pkg when it is
// a separate mount) and /mnt/usb0 never falls back to internal storage unless
// the table itself says so.
bool storage_from_mount_table(const std::string &path, StorageInfo &info)
{
    std::vector<ps4_mount_entry> mounts;
    std::string diagnostic;

    if (!mount_table_snapshot(mounts, diagnostic))
        return false;

    const int index = find_ps4_mount(mounts, path);
    if (index < 0)
    {
        ORIBUS_LOG_WARN("[storage] getfsstat: no mount covers %s (%s)", path.c_str(),
                        diagnostic.c_str());
        return false;
    }

    const ps4_mount_entry &mount = mounts[static_cast<size_t>(index)];
    info.mount = mount.mount_point;
    info.total_bytes = mount.total_bytes;
    info.free_bytes = mount.free_bytes;
    info.ok = info.total_bytes > 0;

    ORIBUS_LOG_INFO("[storage] getfsstat matched %s -> %s (%s) total=%llu free=%llu",
                    path.c_str(), mount.mount_point.c_str(), mount.fs_type.c_str(),
                    static_cast<unsigned long long>(info.total_bytes),
                    static_cast<unsigned long long>(info.free_bytes));
    return info.ok;
}

} // namespace
#endif // !ORIBUS_HOST_BUILD

namespace {

std::mutex g_storage_diag_mutex;
std::string g_storage_diag = "storage diagnostic not collected yet";

// v1.0.33: /api/status polls the readout continuously. Log a provider miss once
// per (path, reason) instead of on every poll, so oribusdm.log stays readable.
std::mutex g_storage_miss_mutex;
StorageMissLogGate g_storage_miss_gate;

void record_storage_diag(const std::string &text)
{
    std::lock_guard<std::mutex> guard(g_storage_diag_mutex);
    g_storage_diag = text;
}

bool is_data_pkg_path(const std::string &path)
{
    std::string trimmed = path;
    while (trimmed.size() > 1 && trimmed.back() == '/')
        trimmed.pop_back();
    return trimmed == "/data/pkg";
}

} // namespace

std::string storage_diag()
{
    std::lock_guard<std::mutex> guard(g_storage_diag_mutex);
    return g_storage_diag;
}

StorageInfo storage_info(const std::string &path)
{
    // The default save directory is ours to create; never fabricate a USB
    // mountpoint, because that would report internal space as external.
    if (path == kDataDir)
        make_dirs(path);

#if defined(ORIBUS_HOST_BUILD)
    const StorageProbe probe = [](const std::string &candidate) -> StorageInfo {
        StorageInfo info;

        struct statvfs vfs;
        errno = 0;
        const int statvfs_rc = statvfs(candidate.c_str(), &vfs);
        const int statvfs_errno = statvfs_rc != 0 ? errno : 0;

        if (statvfs_rc != 0 || vfs.f_blocks == 0)
        {
            if (is_data_pkg_path(candidate))
            {
                StorageDiag diag;
                diag.path = "/data/pkg";
                diag.fstatfs_ok = false;
                diag.fstatfs_errno = statvfs_errno;
                record_storage_diag(format_storage_diag(diag));
            }
            return info;
        }

        info.total_bytes = static_cast<uint64_t>(vfs.f_blocks) *
                           static_cast<uint64_t>(vfs.f_frsize);
        info.free_bytes = vfs.f_bavail > 0
                              ? static_cast<uint64_t>(vfs.f_bavail) *
                                    static_cast<uint64_t>(vfs.f_frsize)
                              : 0;
        info.ok = true;
        info.mount = candidate;

        if (is_data_pkg_path(candidate))
        {
            StorageDiag diag;
            diag.path = "/data/pkg";
            diag.fstatfs_ok = true;
            diag.mount = candidate;
            diag.total_bytes = info.total_bytes;
            diag.free_bytes = info.free_bytes;
            record_storage_diag(format_storage_diag(diag));
        }

        return info;
    };
#else
    // fstatfs(fd) is the kernel entry point that actually answers on retail
    // hardware. The kernel writes the full FreeBSD 9 struct (~2168 bytes), so
    // the call targets a 4 KiB zeroed backing buffer and only the ABI header is
    // copied into ps4_statfs. The first few probes log the exact return codes.
    const StorageProbe probe = [](const std::string &candidate) -> StorageInfo {
        StorageInfo info;

        StorageDiag diag;
        diag.path = candidate;

        const auto store_diag = [&diag, &candidate]() {
            if (is_data_pkg_path(candidate))
            {
                diag.path = "/data/pkg";
                record_storage_diag(format_storage_diag(diag));
            }
        };

        static std::atomic<int> probe_logs{0};
        const int log_index = probe_logs.fetch_add(1);
        const bool log_this = log_index < 8;

        if (log_index == 0)
            ORIBUS_LOG_INFO("[storage] probing with fstatfs(fd); the libc syscall() is a stub "
                            "(returns -1/ENOSYS) so SYS_statfs is not used");

        alignas(8) unsigned char raw[4096] = {};

        errno = 0;
        int fd = open(candidate.c_str(), O_RDONLY);
        int open_errno = (fd < 0) ? errno : 0;
        bool file_fallback = false;
        std::string probe_temp;

        diag.open_errno = open_errno;

        if (fd < 0 && storage_needs_file_fallback(open_errno))
        {
            // The sandbox refused a directory descriptor: fstatfs a regular
            // file inside the mount instead.
            errno = 0;
            fd = open_storage_probe_file(candidate, probe_temp);
            file_fallback = (fd >= 0);
            if (fd < 0)
                open_errno = errno;
        }

        diag.file_fallback = file_fallback;

        int fstatfs_rc = -1;
        int fstatfs_errno = 0;
        if (fd >= 0)
        {
            errno = 0;
            fstatfs_rc = fstatfs(fd, reinterpret_cast<struct statfs *>(raw));
            fstatfs_errno = (fstatfs_rc != 0) ? errno : 0;
            close(fd);
        }

        if (!probe_temp.empty())
            unlink(probe_temp.c_str());

        diag.fstatfs_rc = fstatfs_rc;
        diag.fstatfs_errno = fstatfs_errno;

        if (fstatfs_rc != 0)
        {
            if (log_this)
                ORIBUS_LOG_WARN("[storage] probe %s failed: open=%d errno=%d fallback=%d "
                                "fstatfs=%d errno=%d - trying getfsstat",
                                candidate.c_str(), fd, open_errno, file_fallback ? 1 : 0,
                                fstatfs_rc, fstatfs_errno);

            // Last resort: ask the kernel mount table. getfsstat(MNT_NOWAIT)
            // answers even when the sandbox refuses every descriptor, and the
            // longest f_mntonname prefix names the filesystem that would host
            // this path.
            StorageInfo from_mounts;
            diag.getfsstat_used = true;

            if (storage_from_mount_table(candidate, from_mounts))
            {
                diag.getfsstat_ok = true;
                diag.getfsstat_detail = "matched";
                diag.mount = from_mounts.mount;
                diag.total_bytes = from_mounts.total_bytes;
                diag.free_bytes = from_mounts.free_bytes;
                store_diag();

                if (log_this)
                    ORIBUS_LOG_INFO("[storage] probe %s answered by getfsstat (%s)",
                                    candidate.c_str(), from_mounts.mount.c_str());
                return from_mounts;
            }

            diag.getfsstat_detail = "no matching mount";
            store_diag();
            return info;
        }

        ps4_statfs st;
        std::memcpy(&st, raw, sizeof(st));

        if (st.f_blocks == 0 || st.f_bsize == 0)
        {
            if (log_this)
                ORIBUS_LOG_WARN("[storage] probe %s: fstatfs ok but blocks=%llu bsize=%llu",
                                candidate.c_str(),
                                static_cast<unsigned long long>(st.f_blocks),
                                static_cast<unsigned long long>(st.f_bsize));

            diag.fstatfs_ok = false;
            diag.mount = candidate;
            store_diag();
            return info;
        }

        info.total_bytes = ps4_statfs_total(st);
        info.free_bytes = ps4_statfs_free(st);
        info.ok = info.total_bytes > 0;
        info.mount = candidate;

        diag.fstatfs_ok = info.ok;
        diag.mount = candidate;
        diag.total_bytes = info.total_bytes;
        diag.free_bytes = info.free_bytes;
        store_diag();

        if (log_this)
            ORIBUS_LOG_INFO("[storage] probe %s: total=%llu free=%llu "
                            "(bsize=%llu blocks=%llu bavail=%lld fallback=%d)",
                            candidate.c_str(),
                            static_cast<unsigned long long>(info.total_bytes),
                            static_cast<unsigned long long>(info.free_bytes),
                            static_cast<unsigned long long>(st.f_bsize),
                            static_cast<unsigned long long>(st.f_blocks),
                            static_cast<long long>(st.f_bavail),
                            file_fallback ? 1 : 0);
        return info;
    };
#endif

#if defined(ORIBUS_HOST_BUILD)
    return resolve_storage(path, probe);
#else
    // USB sticks never fall back to internal storage: a missing stick must not
    // look like free space on /data.
    if (path.rfind("/mnt/usb", 0) == 0)
        return resolve_usb_storage(probe, {kUsbDir, kUsbDir2});

    const bool internal = path == "/" || path.rfind("/data", 0) == 0 ||
                          path.rfind("/user", 0) == 0;

    // v1.0.22: ask the firmware's own counters first. On retail hardware the
    // sandbox can refuse fstatfs() with EPERM (errno=1) and hide /user and
    // /data from getfsstat(); libSceAppInstUtil / libkernel still know the real
    // internal free space when the exports are present.
    if (path.rfind("/data", 0) == 0 || path.rfind("/user", 0) == 0)
    {
        Ps4StorageReading reading;
        if (ps4_internal_free_space(path, reading) && reading.ok)
        {
            StorageInfo info;
            info.free_bytes = reading.free_bytes;
            info.total_bytes = reading.total_bytes;
            info.ok = info.total_bytes > 0;
            info.mount = path;

            if (info.ok)
            {
                StorageDiag diag;
                diag.path = is_data_pkg_path(path) ? "/data/pkg" : path;
                diag.provider = reading.provider;
                diag.fstatfs_ok = true;
                diag.mount = info.mount;
                diag.total_bytes = info.total_bytes;
                diag.free_bytes = info.free_bytes;
                record_storage_diag(format_storage_diag(diag));

                ORIBUS_LOG_INFO("[storage] primary provider %s answered for %s: "
                                "total=%llu free=%llu",
                                reading.provider.c_str(), path.c_str(),
                                static_cast<unsigned long long>(info.total_bytes),
                                static_cast<unsigned long long>(info.free_bytes));
                boot_log_note("[storage] %s -> %s free=%llu",
                              reading.provider.c_str(), path.c_str(),
                              static_cast<unsigned long long>(info.free_bytes));
                return info;
            }
        }
        else if (!reading.detail.empty())
        {
            bool log_once = false;
            {
                std::lock_guard<std::mutex> guard(g_storage_miss_mutex);
                log_once = g_storage_miss_gate.should_log(path, reading.detail);
            }
            if (log_once)
            {
                ORIBUS_LOG_INFO("[storage] primary provider miss for %s: %s "
                                "(logged once per path/reason)",
                                path.c_str(), reading.detail.c_str());
            }
        }
    }

    // /user is the console's main user-data partition; when /data is not mounted
    // yet it is a better answer than the root filesystem.
    return resolve_storage(path, probe,
                           internal ? std::vector<std::string>{"/user"}
                                    : std::vector<std::string>{});
#endif
}

std::string usb_mount_point()
{
    // The system creates /mnt/usbN only while a stick is mounted, so a stat is
    // enough and this stays cheap enough for the per-frame console render.
    if (dir_exists(kUsbDir))
        return kUsbDir;
    if (dir_exists(kUsbDir2))
        return kUsbDir2;
    return std::string();
}

uint64_t free_space(const std::string &path)
{
    return storage_info(path).free_bytes;
}

std::string human_free_space(const std::string &path)
{
    const uint64_t bytes = free_space(path);
    if (bytes == 0)
        return "n/a";
    return format_bytes(bytes) + " free";
}

std::string human_storage(const std::string &path)
{
    const StorageInfo info = storage_info(path);
    if (!info.ok)
        return "n/a";
    return format_bytes(info.free_bytes) + " free of " + format_bytes(info.total_bytes);
}

bool remove_file(const std::string &path)
{
    return unlink(path.c_str()) == 0;
}

bool rename_file(const std::string &from, const std::string &to)
{
    return rename(from.c_str(), to.c_str()) == 0;
}

bool read_text_file(const std::string &path, std::string &out)
{
    FILE *file = fopen(path.c_str(), "rb");
    if (!file)
        return false;

    out.clear();
    char buffer[4096];
    size_t read_bytes = 0;
    while ((read_bytes = fread(buffer, 1, sizeof(buffer), file)) > 0)
        out.append(buffer, read_bytes);

    fclose(file);
    return true;
}

bool write_text_file(const std::string &path, const std::string &data)
{
    FILE *file = fopen(path.c_str(), "wb");
    if (!file)
        return false;

    const size_t written = fwrite(data.data(), 1, data.size(), file);
    const bool flushed = fflush(file) == 0;
    fclose(file);
    return written == data.size() && flushed;
}

// ---------------------------------------------------------------------------
// Logging
// ---------------------------------------------------------------------------
namespace {
std::mutex g_log_mutex;
bool g_log_ready = false;
FILE *g_log_file = nullptr;
}

void log_init()
{
    {
        std::lock_guard<std::mutex> lock(g_log_mutex);
        if (g_log_ready)
            return;

        make_dirs(kDataDir);
        g_log_file = fopen(kLogPath, "ab");
        g_log_ready = true;
    }

    if (!g_log_file)
        ORIBUS_LOG_WARN("log file %s is not writable, console logging only", kLogPath);
}

void log_shutdown()
{
    std::lock_guard<std::mutex> lock(g_log_mutex);
    if (g_log_file)
    {
        fflush(g_log_file);
        fclose(g_log_file);
        g_log_file = nullptr;
    }
    g_log_ready = false;
}

void log_msg(const char *level, const char *fmt, ...)
{
    char message[2048];
    va_list args;
    va_start(args, fmt);
    vsnprintf(message, sizeof(message), fmt, args);
    va_end(args);

    char stamp[32];
    const time_t now = time(nullptr);
    struct tm tm_now;
    if (localtime_r(&now, &tm_now) != nullptr)
        strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S", &tm_now);
    else
        snprintf(stamp, sizeof(stamp), "----/--/-- --:--:--");

    std::lock_guard<std::mutex> lock(g_log_mutex);
    printf("[%s] [%s] %s\n", stamp, level, message);

    if (g_log_file)
    {
        fprintf(g_log_file, "[%s] [%s] %s\n", stamp, level, message);
        fflush(g_log_file);
    }
}

std::string log_tail(size_t max_lines)
{
    std::string content;
    if (!read_text_file(kLogPath, content))
        return "";

    std::vector<std::string> lines = split(content, '\n');
    const size_t first = lines.size() > max_lines ? lines.size() - max_lines : 0;

    std::string out;
    for (size_t i = first; i < lines.size(); ++i)
    {
        if (lines[i].empty())
            continue;
        out += lines[i];
        out += '\n';
    }
    return out;
}

// ---------------------------------------------------------------------------
// PS4 system integration
// ---------------------------------------------------------------------------
std::string local_ip_address()
{
#ifdef ORIBUS_HOST_BUILD
    return std::string();
#else
    // libSceNetCtl would work, but it is an optional system library that must
    // be initialised (sceNetCtlInit) and loaded before use; calling
    // sceNetCtlGetInfo without that is an instant crash on retail hardware.
    // A connected UDP socket needs neither: connect() only selects a route, it
    // does not send a packet, and getsockname() reports the chosen local
    // address. Pure libkernel, zero module dependencies.
    static std::string cached;
    static bool resolved = false;
    if (resolved)
        return cached;
    resolved = true;

    const int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0)
        return cached;

    sockaddr_in target;
    memset(&target, 0, sizeof(target));
    target.sin_family = AF_INET;
    target.sin_port = htons(53);
    inet_pton(AF_INET, "8.8.8.8", &target.sin_addr);

    if (connect(fd, reinterpret_cast<sockaddr *>(&target), sizeof(target)) == 0)
    {
        sockaddr_in local;
        socklen_t length = sizeof(local);
        memset(&local, 0, sizeof(local));

        if (getsockname(fd, reinterpret_cast<sockaddr *>(&local), &length) == 0)
        {
            char buffer[INET_ADDRSTRLEN];
            memset(buffer, 0, sizeof(buffer));
            if (inet_ntop(AF_INET, &local.sin_addr, buffer, sizeof(buffer)) != nullptr)
                cached.assign(buffer);
        }
    }

    close(fd);

    if (cached == "0.0.0.0" || cached == "127.0.0.1")
        cached.clear();

    return cached;
#endif
}

namespace {
NotifyHandler g_notify_handler = nullptr;
} // namespace

void set_notify_handler(NotifyHandler handler)
{
    g_notify_handler = handler;
}

NotifyHandler notify_handler()
{
    return g_notify_handler;
}

void notify(const std::string &message)
{
#ifdef ORIBUS_HOST_BUILD
    if (g_notify_handler != nullptr)
        g_notify_handler(message.c_str());
#else
    // v1.0.25: the background plugin installs the libSceSysUtil entry point
    // after resolving it with dlsym. The standalone app leaves this null and
    // keeps the libkernel request below.
    if (g_notify_handler != nullptr)
    {
        g_notify_handler(message.c_str());
        return;
    }

    OrbisNotificationRequest request;
    memset(&request, 0, sizeof(request));

    request.type = NotificationRequest;
    request.reqId = -1;
    request.priority = 0;
    request.msgId = 0;
    request.targetId = -1;
    request.userId = -1;
    request.unk1 = 0;
    request.unk2 = 0;
    request.appId = 0;
    request.errorNum = 0;
    request.unk3 = 0;
    request.useIconImageUri = 0;

    snprintf(request.message, sizeof(request.message), "%s", message.c_str());
    snprintf(request.iconUri, sizeof(request.iconUri), "%s", "");

    sceKernelSendNotificationRequest(0, &request, sizeof(request), 0);
#endif
}

uint64_t now_ms()
{
    struct timeval tv;
    gettimeofday(&tv, nullptr);
    return static_cast<uint64_t>(tv.tv_sec) * 1000ULL + static_cast<uint64_t>(tv.tv_usec) / 1000ULL;
}

} // namespace oribus
