/* OribusDM - PS4 download manager
 * shellui_injector.hpp - live SceShellUI plugin loading for v1.0.37.
 *
 * The GoldHEN plugin is never registered under [default]/[global]: that made
 * GoldHEN inject it into ORBD00001 and retail games (CE-34878-0). Instead the
 * OribusDM app loads /data/GoldHEN/plugins/OribusDM.prx into the running
 * SceShellUI through GoldHEN's kernel PRX loader:
 *
 *   syscall(594, pid, path)            // sys_proc_prx_load
 *
 * Sycall 594 is exported by the GoldHEN kernel patches. When the running
 * firmware lacks it the call simply returns -1/ENOSYS, which is logged and
 * reported without crashing.
 *
 * PID discovery is syscall-free (v1.0.36/v1.0.37):
 *   1. procfs, when /mnt/proc or /proc is mounted: iterate the directory and
 *      match each status file's Name:/comm:.
 *   2. otherwise getppid(): an app launched from the Home Screen is a direct
 *      child of SceShellUI, so the parent PID IS SceShellUI (self=68,
 *      parent=38 on retail hardware).
 *
 * The per-PID sceKernelGetProcessTitleId/GetProcessName enumeration of
 * v1.0.33-35 is gone: those exports fault on protected kernel PIDs and caused
 * a startup CE-34878-0.
 *
 * The pure parts (procfs parsing, identity rules, lock/plan policy, HUD text,
 * syscall result formatting) compile on the host too, so the test suite covers
 * them without a console.
 */
#ifndef ORIBUS_SHELLUI_INJECTOR_HPP
#define ORIBUS_SHELLUI_INJECTOR_HPP

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <dirent.h>

#include "inject_log.hpp"
#include "oribus.hpp"
#include "prx_guard.hpp"

#if !defined(ORIBUS_HOST_BUILD)
#include <arpa/inet.h>
#include <cerrno>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif // !ORIBUS_HOST_BUILD

namespace oribus {

constexpr const char *kShelluiProcessName = "SceShellUI";
constexpr const char *kShelluiLegacyProcessName = "ShellUI";
constexpr const char *kInjectedPrxPath = "/data/GoldHEN/plugins/OribusDM.prx";

// GoldHEN kernel syscall: sys_proc_prx_load(pid, path). Not part of the
// OpenOrbis SDK; the kernel returns -1/ENOSYS when the patch is absent.
constexpr long kSysProcPrxLoad = 594;

// An application launched from the Home Screen is a direct child of
// SceShellUI; PID 1 (init) and self are never a usable parent.
constexpr int kShelluiUnusableParentPid = 1;

// A failure diagnostic keeps at most this many entries.
constexpr size_t kShelluiDiagnosticCandidates = 25;

// ---------------------------------------------------------------------------
// Process identity helpers
// ---------------------------------------------------------------------------

inline bool shellui_equals_ci(const std::string &left, const std::string &right)
{
    return to_lower(trim(left)) == to_lower(trim(right));
}

// The home screen is identified by either process-name spelling or by its
// Title ID; some firmware reports the latter as the process name.
inline bool shellui_process_is_shellui(const std::string &name)
{
    return shellui_equals_ci(name, kShelluiProcessName) ||
           shellui_equals_ci(name, kShelluiLegacyProcessName) ||
           shellui_equals_ci(name, "NPXS20001");
}

struct ShelluiProcessInfo
{
    int pid = 0;
    std::string name;
    std::string title_id;

    bool empty() const { return pid <= 0 || (trim(name).empty() && trim(title_id).empty()); }
};

inline bool shellui_identity_is_shellui(const ShelluiProcessInfo &info)
{
    return shellui_process_is_shellui(info.name) ||
           shellui_equals_ci(trim(info.title_id), kShelluiTitleId);
}

// v1.0.37 direct-parent rule: an app launched from the Home Screen is a direct
// child of SceShellUI, so a sane parent PID is accepted without any per-PID
// identity syscall (those fault on protected PIDs). PID 1 (init) and our own
// PID are never SceShellUI.
inline bool shellui_getppid_is_usable(int self_pid, int parent_pid)
{
    return parent_pid > kShelluiUnusableParentPid && parent_pid != self_pid;
}

// "34:eboot.bin:NPXS20001, 1:SceSysCore:-" for breadcrumbs.
inline std::string format_shellui_candidates(const std::vector<ShelluiProcessInfo> &candidates)
{
    std::string text;
    for (const ShelluiProcessInfo &info : candidates)
    {
        if (!text.empty())
            text += ", ";
        text += std::to_string(info.pid);
        text += ":";
        text += trim(info.name).empty() ? std::string("-") : trim(info.name);
        text += ":";
        text += trim(info.title_id).empty() ? std::string("-") : trim(info.title_id);
    }
    return text;
}

// Ordered, de-duplicated diagnostic list for a failed lookup: self then parent.
inline std::vector<ShelluiProcessInfo> build_shellui_diagnostics(
    const ShelluiProcessInfo &self, const ShelluiProcessInfo &parent,
    size_t max_entries = kShelluiDiagnosticCandidates)
{
    std::vector<ShelluiProcessInfo> result;

    auto push_unique = [&result, max_entries](const ShelluiProcessInfo &info) {
        if (result.size() >= max_entries || info.pid <= 0)
            return;
        for (const ShelluiProcessInfo &existing : result)
        {
            if (existing.pid == info.pid)
                return;
        }
        result.push_back(info);
    };

    push_unique(self);
    push_unique(parent);
    return result;
}

// GoldHEN syscall outcome, used by the breadcrumb and the lossless log line.
inline bool shellui_prx_load_succeeded(long return_value)
{
    return return_value >= 0;
}

inline std::string format_shellui_prx_load_result(long return_value, int error_code)
{
    std::string text = "rc=" + std::to_string(return_value);
    text += " errno=" + std::to_string(error_code);
    if (return_value < 0)
        text += " (sys_proc_prx_load unavailable or rejected)";
    return text;
}

// ---------------------------------------------------------------------------
// procfs fallback
// ---------------------------------------------------------------------------

// FreeBSD/OrbisOS status files start with "Name: <comm>" (some variants use
// "comm:"). Returns false when no name field is present.
inline bool parse_procfs_status_name(const std::string &content, std::string &name)
{
    name.clear();
    size_t cursor = 0;
    while (cursor < content.size())
    {
        const size_t end = content.find('\n', cursor);
        const std::string line =
            trim(content.substr(cursor, end == std::string::npos ? std::string::npos
                                                                 : end - cursor));
        const size_t colon = line.find(':');
        if (colon != std::string::npos)
        {
            const std::string key = to_lower(trim(line.substr(0, colon)));
            if (key == "name" || key == "comm")
            {
                name = trim(line.substr(colon + 1));
                return !name.empty();
            }
        }
        if (end == std::string::npos)
            break;
        cursor = end + 1;
    }
    return false;
}

inline std::string shellui_procfs_status_path(const std::string &root, int pid)
{
    if (root.empty() || pid <= 0)
        return std::string();
    const std::string base = root.back() == '/' ? root.substr(0, root.size() - 1) : root;
    return base + "/" + std::to_string(pid) + "/status";
}

// Read `<root>/<pid>/status` for 1..max_pid and return the SceShellUI PID.
// A missing procfs mount simply yields -1; the caller tries the next root.
inline int scan_procfs_for_shellui(const std::string &root, int max_pid)
{
    if (root.empty() || max_pid <= 0)
        return -1;

    for (int pid = 1; pid <= max_pid; ++pid)
    {
        std::string content;
        if (!read_text_file(shellui_procfs_status_path(root, pid), content))
            continue;

        std::string name;
        if (parse_procfs_status_name(content, name) && shellui_process_is_shellui(name))
            return pid;
    }
    return -1;
}

// Iterate the procfs directory instead of probing a PID range, so the fallback
// stays fast for the full PID space. Only numeric entries are considered and
// they are visited in ascending order.
inline int scan_procfs_directory_for_shellui(const std::string &root)
{
    if (root.empty())
        return -1;

    DIR *dir = opendir(root.c_str());
    if (dir == nullptr)
        return -1;

    std::vector<int> pids;
    struct dirent *entry = nullptr;
    while ((entry = readdir(dir)) != nullptr)
    {
        const std::string name = entry->d_name;
        if (name.empty() || name == "." || name == "..")
            continue;

        bool numeric = true;
        for (char ch : name)
        {
            if (ch < '0' || ch > '9')
            {
                numeric = false;
                break;
            }
        }
        if (!numeric)
            continue;

        const int pid = atoi(name.c_str());
        if (pid > 0)
            pids.push_back(pid);
    }
    closedir(dir);

    std::sort(pids.begin(), pids.end());
    for (int pid : pids)
    {
        std::string content;
        if (!read_text_file(shellui_procfs_status_path(root, pid), content))
            continue;

        std::string name;
        if (parse_procfs_status_name(content, name) && shellui_process_is_shellui(name))
            return pid;
    }
    return -1;
}

// ---------------------------------------------------------------------------
// Instance lock + injection policy
// ---------------------------------------------------------------------------

struct ShelluiLockState
{
    bool present = false;
    bool owner_plugin = false;
    int pid = 0;
    std::string role;
};

// Parse /data/pkg/.oribusdm.lock ("pid <n>\nrole <app|plugin>\n").
inline ShelluiLockState parse_shellui_lock(const std::string &content)
{
    ShelluiLockState state;
    state.present = !trim(content).empty();

    const size_t pid_pos = content.find("pid");
    if (pid_pos != std::string::npos)
    {
        const int parsed = atoi(content.c_str() + pid_pos + 3);
        if (parsed > 0)
            state.pid = parsed;
    }

    const size_t role_pos = content.find("role");
    if (role_pos != std::string::npos)
    {
        size_t cursor = role_pos + 4;
        while (cursor < content.size() &&
               (content[cursor] == ' ' || content[cursor] == '\t' || content[cursor] == ':'))
        {
            ++cursor;
        }
        const size_t end = content.find('\n', cursor);
        state.role = trim(content.substr(cursor, end == std::string::npos
                                                     ? std::string::npos
                                                     : end - cursor));
        state.owner_plugin = shellui_equals_ci(state.role, "plugin");
    }

    return state;
}

struct ShelluiInjectionPlan
{
    bool inject = false;
    std::string reason;
};

// Decide whether to attempt the kernel load now. `:8080` answering is always
// authoritative, a live plugin lock means another instance already owns the
// engine, and nothing is attempted when the PRX is missing.
inline ShelluiInjectionPlan plan_shellui_injection(bool port_live, bool plugin_installed,
                                                   const ShelluiLockState &lock,
                                                   bool lock_owner_alive)
{
    if (port_live)
        return {false, ":8080 is already live"};
    if (!plugin_installed)
        return {false, "OribusDM.prx is not installed"};
    if (lock.present && lock.owner_plugin && lock_owner_alive)
        return {false, "a plugin instance already owns the engine lock"};
    return {true, ":8080 is not live in SceShellUI"};
}

inline std::string shellui_active_hud_text(int pid)
{
    if (pid > 0)
        return "Active - SceShellUI (PID " + std::to_string(pid) + "), :8080";
    return "Active - SceShellUI, :8080";
}

inline std::string shellui_failure_hud_text(const std::string &log)
{
    std::string summary = inject_failure_summary(log);
    if (summary.size() > 120)
    {
        summary.resize(117);
        summary += "...";
    }
    return "Injection failed - " + summary;
}

#if !defined(ORIBUS_HOST_BUILD)

// ---------------------------------------------------------------------------
// Console implementation
// ---------------------------------------------------------------------------

struct ShelluiInjectionResult
{
    bool ok = false;
    int pid = 0;
    std::string stage;
    std::string error;
    int error_code = 0;
    std::string last_breadcrumb;
};

class ShelluiInjector
{
public:
    explicit ShelluiInjector(std::string log_path = std::string(kInjectLogPath))
        : log_path_(std::move(log_path))
    {
    }

    const ShelluiInjectionResult &result() const { return result_; }
    const std::string &log_path() const { return log_path_; }
    // How find_pid located SceShellUI ("getppid_direct" or "procfs:...").
    const std::string &discovery_method() const { return discovery_method_; }

    ShelluiInjectionResult inject(const std::string &prx_path)
    {
        result_ = ShelluiInjectionResult();
        std::string error;
        int err = 0;

        result_.stage = kInjectStageFindPid;
        int pid = 0;
        if (!find_pid(pid, error, err))
        {
            step(kInjectStageFindPid, false, err, error);
            return finish(false, error, err);
        }
        result_.pid = pid;

        // GoldHEN kernel PRX loader. No ptrace/PT_ATTACH (that returns ENOSYS
        // on retail OrbisOS) and no shellcode: one syscall, exact result logged.
        result_.stage = kInjectStageKernelLoad;
        errno = 0;
        const long return_value =
            ::syscall(kSysProcPrxLoad, static_cast<long>(pid), prx_path.c_str());
        const int call_errno = errno;

        step(kInjectStageKernelLoad, shellui_prx_load_succeeded(return_value), call_errno,
             "pid=" + std::to_string(pid) + " path=" + prx_path + " " +
                 format_shellui_prx_load_result(return_value, call_errno));

        if (!shellui_prx_load_succeeded(return_value))
        {
            error = "sys_proc_prx_load(594) failed: " +
                    format_shellui_prx_load_result(return_value, call_errno);
            return finish(false, error, call_errno);
        }

        result_.stage = kInjectStageVerify;
        std::string verify_error;
        if (!wait_for_8080(8000, verify_error))
            return finish(false, verify_error, 0);
        step(kInjectStageVerify, true, 0, ":8080 live");

        result_.ok = true;
        result_.error.clear();
        result_.error_code = 0;
        return result_;
    }

private:
    void step(const char *stage, bool ok, int error_code, const std::string &detail)
    {
        InjectBreadcrumb crumb;
        crumb.stage = stage;
        crumb.ok = ok;
        crumb.error_code = error_code;
        crumb.detail = detail;
        result_.stage = stage;
        result_.last_breadcrumb = format_inject_breadcrumb(crumb);
        inject_log_append(log_path_, crumb);
    }

    // The failing stage has already written its own breadcrumb by the time the
    // injector finishes; this only publishes the result.
    ShelluiInjectionResult finish(bool ok, const std::string &error, int error_code)
    {
        result_.ok = ok;
        result_.error = error;
        result_.error_code = error_code;
        if (result_.last_breadcrumb.empty() && !result_.stage.empty())
        {
            InjectBreadcrumb crumb;
            crumb.stage = result_.stage;
            crumb.ok = ok;
            crumb.error_code = error_code;
            crumb.detail = error;
            result_.last_breadcrumb = format_inject_breadcrumb(crumb);
        }
        return result_;
    }

    // --- stages -------------------------------------------------------
    bool find_pid(int &pid, std::string &error, int &err)
    {
        err = 0;

        const int self_pid = static_cast<int>(::getpid());
        const int parent_pid = static_cast<int>(::getppid());

        // 1. procfs, when the firmware mounts it: iterate the directory and
        // match the status name. This is the only enumeration path left.
        static const char *const kProcRoots[] = {"/mnt/proc", "/proc"};
        for (const char *root : kProcRoots)
        {
            const int found = scan_procfs_directory_for_shellui(root);
            if (found > 0)
            {
                pid = found;
                discovery_method_ = std::string("procfs:") + root;
                matched_identity_.pid = found;
                step(kInjectStageFindPid, true, 0,
                     "candidate pid=" + std::to_string(found) + " via " +
                         discovery_method_ + " self=" + std::to_string(self_pid) +
                         " parent=" + std::to_string(parent_pid));
                return true;
            }
        }

        // 2. Direct parent. No sceKernelGetProcessTitleId/GetProcessName loop:
        // those calls fault on protected kernel PIDs and return empty strings
        // even for self, which is the CE-34878-0 startup crash v1.0.36 fixed.
        if (shellui_getppid_is_usable(self_pid, parent_pid))
        {
            pid = parent_pid;
            discovery_method_ = "getppid_direct";
            matched_identity_.pid = parent_pid;
            step(kInjectStageFindPid, true, 0,
                 "candidate pid=" + std::to_string(parent_pid) +
                     " via getppid_direct self=" + std::to_string(self_pid) +
                     " parent=" + std::to_string(parent_pid));
            return true;
        }

        // 3. Nothing usable: log self/parent and fail cleanly.
        ShelluiProcessInfo self_info;
        self_info.pid = self_pid;
        ShelluiProcessInfo parent_info;
        parent_info.pid = parent_pid;
        const std::vector<ShelluiProcessInfo> diagnostics =
            build_shellui_diagnostics(self_info, parent_info);

        error = "no SceShellUI via /mnt/proc or /proc; getppid unusable (self=" +
                std::to_string(self_pid) + " parent=" + std::to_string(parent_pid) + ")";
        if (!diagnostics.empty())
            error += "; diagnostics: " + format_shellui_candidates(diagnostics);
        return false;
    }

    bool wait_for_8080(int timeout_ms, std::string &error)
    {
        const int slice_ms = 250;
        for (int elapsed = 0; elapsed <= timeout_ms; elapsed += slice_ms)
        {
            if (probe_8080())
                return true;
            usleep(slice_ms * 1000);
        }
        error = "sys_proc_prx_load returned but :8080 never answered";
        return false;
    }

    bool probe_8080()
    {
        const int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0)
            return false;

        struct sockaddr_in address;
        std::memset(&address, 0, sizeof(address));
        address.sin_family = AF_INET;
        address.sin_port = htons(8080);
        address.sin_addr.s_addr = htonl(0x7F000001u);   // 127.0.0.1

        bool healthy = false;
        if (connect(fd, reinterpret_cast<struct sockaddr *>(&address), sizeof(address)) == 0)
        {
            // /api/status is the documented liveness endpoint: its body starts
            // with {"jobs":[. The health endpoint is accepted too.
            const char request[] =
                "GET /api/status HTTP/1.0\r\nHost: 127.0.0.1\r\n\r\n";
            if (send(fd, request, sizeof(request) - 1, 0) > 0)
            {
                char response[512];
                std::memset(response, 0, sizeof(response));
                const int received = recv(fd, response, sizeof(response) - 1, 0);
                if (received > 0 &&
                    (std::strstr(response, "\"jobs\"") != nullptr ||
                     std::strstr(response, "OribusDM") != nullptr))
                {
                    healthy = true;
                }
            }
        }

        close(fd);
        return healthy;
    }

    std::string log_path_;
    std::string discovery_method_;
    ShelluiProcessInfo matched_identity_;
    ShelluiInjectionResult result_;
};

#endif // !ORIBUS_HOST_BUILD

} // namespace oribus

#endif // ORIBUS_SHELLUI_INJECTOR_HPP
