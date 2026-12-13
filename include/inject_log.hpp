/* OribusDM - PS4 download manager
 * inject_log.hpp - flush-on-write breadcrumbs for the SceShellUI injector and
 *                  the GoldHEN plugin's module_start checkpoints.
 *
 * v1.0.31 removes the PRX from [default]/[global] so a game or ORBD00001 can
 * never be crashed by a plugin load (CE-34878-0). The plugin is instead loaded
 * directly into SceShellUI by the OribusDM app through ptrace; every stage of
 * that path writes exactly one breadcrumb to /data/pkg/.oribusdm_inject.log and
 * flushes it immediately (open + write + fsync + close), so a crash on the
 * console still leaves the last attempted stage on disk for the TV HUD.
 *
 * Header-only and free of console dependencies so the host suite can exercise
 * formatting, parsing, trimming and the last-breadcrumb lookup.
 */
#ifndef ORIBUS_INJECT_LOG_HPP
#define ORIBUS_INJECT_LOG_HPP

#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <string>

#include <fcntl.h>
#include <unistd.h>

#include "oribus.hpp"

namespace oribus {

constexpr const char *kInjectLogPath = "/data/pkg/.oribusdm_inject.log";

// Only the tail is read for the HUD; the file itself is append-only.
constexpr size_t kInjectLogTailBytes = 16 * 1024;

// Injector stages, in execution order. The exact token is what the HUD shows
// when a stage fails, so keep them stable.
constexpr const char *kInjectStageFindPid = "find_pid";
constexpr const char *kInjectStagePtAttach = "pt_attach";
constexpr const char *kInjectStageResolve = "resolve_load_start_module";
constexpr const char *kInjectStageMmap = "mmap_shellcode";
constexpr const char *kInjectStageRunStub = "run_stub";
constexpr const char *kInjectStagePtDetach = "pt_detach";
constexpr const char *kInjectStageVerify = "verify_8080";

// module_start() checkpoints. They are written only after the host guard has
// approved the process, so a rejected ORBD00001/game load never touches /data.
constexpr const char *kInjectStagePrxEnter = "prx_module_start";
constexpr const char *kInjectStagePrxGuard = "prx_host_guard";
constexpr const char *kInjectStagePrxInit = "prx_init_array";
constexpr const char *kInjectStagePrxRuntime = "prx_runtime";

struct InjectBreadcrumb
{
    std::string stage;
    bool ok = false;
    int error_code = 0;
    std::string detail;
};

// Newlines and the field separator would break the one-line log format.
inline std::string inject_log_clean(std::string value)
{
    for (char &ch : value)
    {
        if (ch == '\n' || ch == '\r' || ch == '|')
            ch = ' ';
    }
    return trim(value);
}

inline std::string format_inject_breadcrumb(const InjectBreadcrumb &crumb)
{
    const std::string stage =
        crumb.stage.empty() ? std::string("unknown") : inject_log_clean(crumb.stage);

    std::string line = "stage=" + stage;
    line += " ok=";
    line += crumb.ok ? "1" : "0";
    line += " errno=" + std::to_string(crumb.error_code);
    if (!crumb.detail.empty())
        line += " detail=" + inject_log_clean(crumb.detail);
    return line;
}

inline bool parse_inject_breadcrumb(const std::string &text, InjectBreadcrumb &out)
{
    out = InjectBreadcrumb();

    const std::string line = trim(text);
    const size_t stage_pos = line.find("stage=");
    if (stage_pos == std::string::npos)
        return false;

    const size_t ok_pos = line.find(" ok=", stage_pos);
    if (ok_pos == std::string::npos)
        return false;

    out.stage = trim(line.substr(stage_pos + 6, ok_pos - (stage_pos + 6)));
    if (out.stage.empty())
        return false;

    const size_t errno_pos = line.find(" errno=", ok_pos);
    if (errno_pos == std::string::npos)
        return false;

    const std::string ok_text = trim(line.substr(ok_pos + 4, errno_pos - (ok_pos + 4)));
    out.ok = ok_text == "1" || to_lower(ok_text) == "ok" || to_lower(ok_text) == "true";

    const size_t detail_pos = line.find(" detail=", errno_pos);
    const size_t errno_end = detail_pos == std::string::npos ? line.size() : detail_pos;
    const std::string errno_text =
        trim(line.substr(errno_pos + 7, errno_end - (errno_pos + 7)));
    out.error_code = atoi(errno_text.c_str());
    if (detail_pos != std::string::npos)
        out.detail = line.substr(detail_pos + 8);

    return true;
}

inline std::string last_inject_breadcrumb_line(const std::string &log)
{
    std::string last;
    size_t cursor = 0;
    while (cursor <= log.size())
    {
        const size_t end = log.find('\n', cursor);
        const std::string line =
            trim(log.substr(cursor, end == std::string::npos ? std::string::npos
                                                             : end - cursor));
        if (!line.empty())
            last = line;
        if (end == std::string::npos)
            break;
        cursor = end + 1;
    }
    return last;
}

// Flush-on-write: one line, open + write + fsync + close. Returns false only
// when the line could not be made durable (a read-only /data still lets the
// injector run; the caller keeps the in-memory breadcrumb for the HUD).
inline bool inject_log_append(const std::string &path, const InjectBreadcrumb &crumb)
{
    const std::string directory = path_dirname(path);
    if (!directory.empty())
        make_dirs(directory);

    const std::string line = format_inject_breadcrumb(crumb) + "\n";

    const int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd < 0)
        return false;

    size_t written = 0;
    while (written < line.size())
    {
        const ssize_t rc = write(fd, line.data() + written, line.size() - written);
        if (rc < 0)
        {
            if (errno == EINTR)
                continue;
            close(fd);
            return false;
        }
        if (rc == 0)
        {
            close(fd);
            return false;
        }
        written += static_cast<size_t>(rc);
    }

    const bool synced = fsync(fd) == 0;
    close(fd);

    // v1.0.33: mirror every stage breadcrumb into the main application log so
    // "View" on oribusdm.log always shows the injection trail. Only the real
    // /data/pkg/.oribusdm_inject.log is mirrored; tests use their own paths.
    if (path == std::string(kInjectLogPath))
    {
        const std::string mirrored = line.size() > 0 && line.back() == '\n'
                                         ? line.substr(0, line.size() - 1)
                                         : line;
        ORIBUS_LOG_INFO("[inject] %s", mirrored.c_str());
    }

    return synced;
}

// Read the last few KiB of the log and return its final complete line.
inline std::string inject_log_last_line(const std::string &path)
{
    FILE *file = fopen(path.c_str(), "rb");
    if (file == nullptr)
        return std::string();

    if (fseek(file, 0, SEEK_END) != 0)
    {
        fclose(file);
        return std::string();
    }

    const long size = ftell(file);
    long start = 0;
    if (size > static_cast<long>(kInjectLogTailBytes))
        start = size - static_cast<long>(kInjectLogTailBytes);

    if (start < 0 || fseek(file, start, SEEK_SET) != 0)
    {
        fclose(file);
        return std::string();
    }

    std::string data;
    char buffer[1024];
    size_t read_bytes = 0;
    while ((read_bytes = fread(buffer, 1, sizeof(buffer), file)) > 0)
        data.append(buffer, read_bytes);
    fclose(file);

    // A tail read can start mid-line; drop the partial first line.
    if (start > 0)
    {
        const size_t newline = data.find('\n');
        if (newline != std::string::npos)
            data.erase(0, newline + 1);
    }

    return last_inject_breadcrumb_line(data);
}

// "run_stub (errno 5): target did not hit the injection trap".
inline std::string inject_failure_summary(const std::string &log)
{
    InjectBreadcrumb crumb;
    if (!parse_inject_breadcrumb(last_inject_breadcrumb_line(log), crumb))
        return std::string("injection did not start");

    std::string text = crumb.stage;
    if (crumb.error_code != 0)
        text += " (errno " + std::to_string(crumb.error_code) + ")";
    if (!crumb.detail.empty())
        text += ": " + inject_log_clean(crumb.detail);
    return text;
}

} // namespace oribus

#endif // ORIBUS_INJECT_LOG_HPP
