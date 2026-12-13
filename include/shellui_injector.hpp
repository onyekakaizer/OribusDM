/* OribusDM - PS4 download manager
 * shellui_injector.hpp - live SceShellUI plugin injection for v1.0.31.
 *
 * The GoldHEN plugin is no longer registered under [default]/[global]: a PRX
 * injected into ORBD00001 or a retail game is exactly what produced CE-34878-0.
 * Instead, the OribusDM app loads /data/GoldHEN/plugins/OribusDM.prx *into the
 * running SceShellUI process* through ptrace, so the plugin owns :8080 on the
 * home screen and while any game runs, and survives closing the app with no
 * reboot.
 *
 * Flow (each stage writes a flush-on-write breadcrumb to
 * /data/pkg/.oribusdm_inject.log):
 *   find_pid                 sysctl(CTL_KERN, KERN_PROC, KERN_PROC_PROC)
 *   pt_attach                PT_ATTACH + waitpid(SIGSTOP)
 *   resolve_load_start_module
 *                            sceKernelLoadStartModule / sceKernelMmap addresses
 *                            verified in the target's address space
 *   mmap_shellcode           remote sceKernelMmap(PROT_READ|WRITE|EXEC)
 *   run_stub                 shellcode -> sceKernelLoadStartModule(path, ...)
 *   pt_detach                restore the saved registers and detach
 *   verify_8080              loopback GET /api/health
 *
 * The pure parts (kinfo parsing, shellcode assembly, lock/plan policy, HUD
 * strings) are compiled on the host too, so the test suite covers them.
 */
#ifndef ORIBUS_SHELLUI_INJECTOR_HPP
#define ORIBUS_SHELLUI_INJECTOR_HPP

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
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
#include <signal.h>
#include <sys/ptrace.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>

#include <orbis/libkernel.h>

// `sceKernelGetProcessName` is exported by OrbisOS libkernel but some SDK
// headers omit it, so the injector declares the ABI it resolves at runtime.
extern "C" int32_t sceKernelGetProcessName(int32_t pid, char *name);
#endif // !ORIBUS_HOST_BUILD

namespace oribus {

constexpr const char *kShelluiProcessName = "SceShellUI";
constexpr const char *kShelluiLegacyProcessName = "ShellUI";
constexpr const char *kInjectedPrxPath = "/data/GoldHEN/plugins/OribusDM.prx";

// OrbisOS PID discovery. sysctl(KERN_PROC_PROC) is not implemented on retail
// firmware (errno 78 / ENOSYS), so the native path is
// sceKernelGetProcessTitleId/sceKernelGetProcessName, resolved from libkernel
// at runtime. v1.0.35 scans the full FreeBSD/OrbisOS PID_MAX range: SceShellUI
// routinely runs at a PID well above 4096 (e.g. 18420).
constexpr int kShelluiScanMaxPid = 99999;

// The failure diagnostic keeps at most this many (pid, title, name) entries.
constexpr size_t kShelluiDiagnosticCandidates = 25;

// The process name buffer used by sceKernelGetProcessName (the firmware writes
// at most 32 bytes); a larger buffer keeps the ABI safe across firmwares.
constexpr size_t kShelluiProcessNameBytes = 64;

// A tight x86-64 stub: set the six integer arguments, load
// sceKernelLoadStartModule and trap after it returns.
constexpr size_t kLoadModuleShellcodeBytes = 35;

inline void shellui_emit_u64(std::vector<uint8_t> &out, uint64_t value)
{
    for (int index = 0; index < 8; ++index)
        out.push_back(static_cast<uint8_t>((value >> (8 * index)) & 0xFF));
}

inline std::vector<uint8_t> assemble_load_module_shellcode(uint64_t function_address,
                                                           uint64_t path_address)
{
    std::vector<uint8_t> code;
    code.reserve(kLoadModuleShellcodeBytes);

    // mov rdi, path_address
    code.push_back(0x48);
    code.push_back(0xBF);
    shellui_emit_u64(code, path_address);

    // xor esi, esi / xor edx, edx / xor ecx, ecx / xor r8d, r8d / xor r9d, r9d
    code.push_back(0x31); code.push_back(0xF6);
    code.push_back(0x31); code.push_back(0xD2);
    code.push_back(0x31); code.push_back(0xC9);
    code.push_back(0x45); code.push_back(0x31); code.push_back(0xC0);
    code.push_back(0x45); code.push_back(0x31); code.push_back(0xC9);

    // mov rax, function_address / call rax / int3
    code.push_back(0x48);
    code.push_back(0xB8);
    shellui_emit_u64(code, function_address);
    code.push_back(0xFF);
    code.push_back(0xD0);
    code.push_back(0xCC);

    return code;
}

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

// v1.0.34: on OrbisOS SceShellUI reports the process name "eboot.bin" and the
// Title ID NPXS20001, so the Title ID is the authoritative identity. Both are
// resolved per PID (sceKernelGetProcessName + sceKernelGetProcessTitleId).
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

// A resolver seam so the scanner is testable without a console.
using ShelluiProcessLookup = std::function<ShelluiProcessInfo(int)>;

struct ShelluiPidScan
{
    int pid = -1;
    // Every non-empty identity seen during the scan (bounded), for diagnostics
    // when nothing matched.
    std::vector<ShelluiProcessInfo> candidates;
};

// Scan `1..max_pid` for Title ID NPXS20001 or a ShellUI process name. When
// `scan` is provided it also collects the discovered identities for logging.
inline int scan_pids_for_shellui(const ShelluiProcessLookup &lookup, int max_pid,
                                 ShelluiPidScan *scan = nullptr,
                                 size_t max_candidates = 32)
{
    if (scan != nullptr)
        scan->pid = -1;

    if (!lookup || max_pid <= 0)
        return -1;

    for (int pid = 1; pid <= max_pid; ++pid)
    {
        ShelluiProcessInfo info = lookup(pid);
        info.pid = pid;
        if (!info.empty() && scan != nullptr && scan->candidates.size() < max_candidates)
            scan->candidates.push_back(info);

        if (shellui_identity_is_shellui(info))
        {
            if (scan != nullptr)
                scan->pid = pid;
            return pid;
        }
    }
    return -1;
}

// "34:eboot.bin:NPXS20001, 1:SceSysCore:-" for the failure breadcrumb.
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

// v1.0.35 fast path: apps launched from the Home Screen are spawned directly by
// SceShellUI, so the parent process is usually the target. Returns the parent
// pid when its identity is NPXS20001/SceShellUI, otherwise -1.
inline int shellui_fast_path_parent(int parent_pid, const ShelluiProcessInfo &parent)
{
    if (parent_pid <= 0)
        return -1;
    return shellui_identity_is_shellui(parent) ? parent_pid : -1;
}

// Ordered, de-duplicated diagnostic list for a failed lookup: self and parent
// first (the requirement explicitly wants getpid()/getppid() visible), then the
// identities discovered by the scan, capped at `max_entries`.
inline std::vector<ShelluiProcessInfo> build_shellui_diagnostics(
    const ShelluiProcessInfo &self, const ShelluiProcessInfo &parent,
    const std::vector<ShelluiProcessInfo> &scanned,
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
    for (const ShelluiProcessInfo &candidate : scanned)
        push_unique(candidate);

    return result;
}

// procfs status fallback: FreeBSD/OrbisOS status files start with
// "Name: <comm>" (some variants use "comm:"). Returns false when no name field
// is present.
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

// v1.0.35: iterate the procfs directory instead of probing 1..99999 paths, so
// the fallback stays fast on a PID_MAX-sized space. Only numeric entries are
// considered and they are visited in ascending order.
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

// Decide whether to attempt the ptrace injection now. `:8080` answering is
// always authoritative, an existing live plugin lock means another instance
// already owns the engine, and nothing is attempted when the PRX is missing.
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

struct ShelluiRegs
{
    // FreeBSD amd64 struct reg (first 21 fields) followed by the extended
    // segment bases. Only the first 21 are read/written through PT_GETREGS.
    unsigned long r15, r14, r13, r12, rbp, rbx, r11, r10;
    unsigned long r9, r8, rax, rcx, rdx, rsi, rdi;
    unsigned long orig_rax, rip, cs, eflags, rsp, ss;
    unsigned long fs_base, gs_base, ds, es, fs, gs;
};

struct ShelluiTrapSite
{
    uint64_t address = 0;
    uint8_t original = 0;
    bool patched = false;
};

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
    // How find_pid located SceShellUI ("getppid", "sceKernelGetProcessTitleId",
    // "sceKernelGetProcessName" or "procfs:...").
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
        // find_pid already wrote the rich (pid, title, name) candidate line;
        // keep this step as the summary the injector result carries.
        if (discovery_method_.empty())
            step(kInjectStageFindPid, true, 0, "pid=" + std::to_string(pid));

        result_.stage = kInjectStagePtAttach;
        if (!attach(pid, error, err))
        {
            step(kInjectStagePtAttach, false, err, error);
            return finish(false, error, err);
        }
        step(kInjectStagePtAttach, true, 0, "");

        ShelluiRegs saved{};
        const bool have_regs = get_regs(pid, saved);
        bool ok = false;
        if (!have_regs)
        {
            error = "PT_GETREGS failed";
            err = errno;
            step(kInjectStagePtAttach, false, err, error);
        }
        else
        {
            ok = run_stages(pid, saved, prx_path, error, err);
        }

        // Always restore what we touched and detach, even on failure.
        result_.stage = kInjectStagePtDetach;
        if (have_regs)
            set_regs(pid, saved);
        const bool detached = detach(pid, error, err);
        step(kInjectStagePtDetach, detached, detached ? 0 : err,
             detached ? std::string() : error);
        if (!detached && ok)
        {
            ok = false;
            error = error.empty() ? "PT_DETACH failed" : error;
        }

        if (!ok)
            return finish(false, error, err);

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

    // --- memory -------------------------------------------------------
    bool read_mem(pid_t pid, uint64_t address, void *out, size_t length)
    {
        struct ptrace_io_desc io;
        std::memset(&io, 0, sizeof(io));
        io.piod_op = PIOD_READ_D;
        io.piod_offs = reinterpret_cast<void *>(address);
        io.piod_addr = out;
        io.piod_len = length;
        if (::ptrace(PT_IO, pid, &io, 0) != 0)
            return false;
        return io.piod_len == length;
    }

    bool write_mem(pid_t pid, uint64_t address, const void *data, size_t length)
    {
        struct ptrace_io_desc io;
        std::memset(&io, 0, sizeof(io));
        io.piod_op = PIOD_WRITE_D;
        io.piod_offs = reinterpret_cast<void *>(address);
        io.piod_addr = const_cast<void *>(data);
        io.piod_len = length;
        if (::ptrace(PT_IO, pid, &io, 0) != 0)
            return false;
        return io.piod_len == length;
    }

    bool get_regs(pid_t pid, ShelluiRegs &regs)
    {
        std::memset(&regs, 0, sizeof(regs));
        return ::ptrace(PT_GETREGS, pid, &regs, 0) == 0;
    }

    bool set_regs(pid_t pid, const ShelluiRegs &regs)
    {
        return ::ptrace(PT_SETREGS, pid, const_cast<ShelluiRegs *>(&regs), 0) == 0;
    }

    // --- stages -------------------------------------------------------
    // v1.0.34: resolve the OrbisOS process identity exports from the resident
    // libkernel (or libkernel_sys) through sceKernelDlsym. sysctl(KERN_PROC_*)
    // is not implemented on retail OrbisOS (errno 78 / ENOSYS), and a process
    // name alone is not enough: SceShellUI reports "eboot.bin" with Title ID
    // NPXS20001 on real hardware.
    using GetProcessFieldFn = int32_t (*)(int32_t, char *);

    static int32_t find_module_handle(const char *needle)
    {
        OrbisKernelModule modules[256];
        size_t count = 0;
        if (sceKernelGetModuleList(modules, 256, &count) < 0)
            return -1;

        for (size_t index = 0; index < count && index < 256; ++index)
        {
            OrbisKernelModuleInfo info;
            std::memset(&info, 0, sizeof(info));
            info.size = sizeof(info);
            if (sceKernelGetModuleInfo(modules[index], &info) < 0)
                continue;
            if (contains_ci(info.name, needle))
                return static_cast<int32_t>(modules[index]);
        }
        return -1;
    }

    static void *resolve_kernel_symbol(const char *symbol)
    {
        void *address = nullptr;
        const int32_t kernel_handle = find_module_handle("libkernel");
        if (kernel_handle >= 0 &&
            sceKernelDlsym(kernel_handle, symbol, &address) == 0 && address != nullptr)
        {
            return address;
        }

        const int32_t sys_handle = sceKernelLoadStartModule(
            "libkernel_sys.sprx", 0, nullptr, 0, nullptr, nullptr);
        address = nullptr;
        if (sys_handle >= 0 && sceKernelDlsym(sys_handle, symbol, &address) == 0 &&
            address != nullptr)
        {
            return address;
        }

        // The injector's own main module may re-export it on some builds.
        address = nullptr;
        if (sceKernelDlsym(0, symbol, &address) == 0 && address != nullptr)
            return address;

        return nullptr;
    }

    static GetProcessFieldFn resolve_process_name_fn()
    {
        static GetProcessFieldFn cached = nullptr;
        static bool resolved = false;
        if (!resolved)
        {
            resolved = true;
            cached = reinterpret_cast<GetProcessFieldFn>(
                resolve_kernel_symbol("sceKernelGetProcessName"));
        }
        return cached;
    }

    static GetProcessFieldFn resolve_process_title_fn()
    {
        static GetProcessFieldFn cached = nullptr;
        static bool resolved = false;
        if (!resolved)
        {
            resolved = true;
            cached = reinterpret_cast<GetProcessFieldFn>(
                resolve_kernel_symbol("sceKernelGetProcessTitleId"));
        }
        return cached;
    }

    static std::string read_process_field(GetProcessFieldFn fn, int pid)
    {
        if (fn == nullptr)
            return std::string();

        char buffer[kShelluiProcessNameBytes];
        std::memset(buffer, 0, sizeof(buffer));
        if (fn(static_cast<int32_t>(pid), buffer) != 0)
            return std::string();
        buffer[sizeof(buffer) - 1] = '\0';
        return std::string(buffer);
    }

    bool find_pid(int &pid, std::string &error, int &err)
    {
        err = 0;

        // 1. OrbisOS-native: process name and Title ID over the full PID space.
        const GetProcessFieldFn name_fn = resolve_process_name_fn();
        const GetProcessFieldFn title_fn = resolve_process_title_fn();
        if (name_fn != nullptr || title_fn != nullptr)
        {
            const ShelluiProcessLookup lookup = [name_fn, title_fn](int candidate) {
                ShelluiProcessInfo info;
                info.name = read_process_field(name_fn, candidate);
                info.title_id = read_process_field(title_fn, candidate);
                return info;
            };

            auto identity_of = [&lookup](int candidate) {
                ShelluiProcessInfo info = lookup(candidate);
                info.pid = candidate;
                return info;
            };

            // 1a. Parent fast path. An app launched from the Home Screen is a
            // direct child of SceShellUI, so getppid() is usually NPXS20001 and
            // the 100k-PID scan can be skipped entirely.
            const int parent_pid = static_cast<int>(::getppid());
            ShelluiProcessInfo parent_info;
            if (parent_pid > 0)
            {
                parent_info = identity_of(parent_pid);
                const int fast = shellui_fast_path_parent(parent_pid, parent_info);
                if (fast > 0)
                {
                    pid = fast;
                    matched_identity_ = parent_info;
                    discovery_method_ = "getppid";
                    step(kInjectStageFindPid, true, 0,
                         "candidate pid=" + std::to_string(fast) +
                             " title=" + (trim(parent_info.title_id).empty()
                                              ? std::string("-")
                                              : trim(parent_info.title_id)) +
                             " name=" + (trim(parent_info.name).empty()
                                             ? std::string("-")
                                             : trim(parent_info.name)) +
                             " via getppid");
                    return true;
                }
            }

            // 1b. Full scan up to OrbisOS PID_MAX (99999).
            ShelluiPidScan scan;
            const int found = scan_pids_for_shellui(lookup, kShelluiScanMaxPid, &scan,
                                                    kShelluiDiagnosticCandidates);

            if (found > 0)
            {
                ShelluiProcessInfo matched;
                for (const ShelluiProcessInfo &candidate : scan.candidates)
                {
                    if (candidate.pid == found)
                    {
                        matched = candidate;
                        break;
                    }
                }
                if (matched.pid <= 0)
                    matched = identity_of(found);

                pid = found;
                matched_identity_ = matched;
                discovery_method_ = shellui_equals_ci(trim(matched.title_id),
                                                      kShelluiTitleId)
                                        ? "sceKernelGetProcessTitleId"
                                        : "sceKernelGetProcessName";

                step(kInjectStageFindPid, true, 0,
                     "candidate pid=" + std::to_string(found) +
                         " title=" + (trim(matched.title_id).empty()
                                          ? std::string("-")
                                          : trim(matched.title_id)) +
                         " name=" + (trim(matched.name).empty()
                                         ? std::string("-")
                                         : trim(matched.name)) +
                         " via " + discovery_method_);
                return true;
            }

            // 1c. Nothing matched: log the first 25 discovered identities,
            // including this process and its parent, so the breadcrumb shows
            // exactly what the firmware reported.
            const int self_pid = static_cast<int>(::getpid());
            const ShelluiProcessInfo self_info =
                self_pid > 0 ? identity_of(self_pid) : ShelluiProcessInfo();
            const std::vector<ShelluiProcessInfo> diagnostics =
                build_shellui_diagnostics(self_info, parent_info, scan.candidates);

            error = "no NPXS20001/SceShellUI in PIDs 1.." +
                    std::to_string(kShelluiScanMaxPid) + " (self=" +
                    std::to_string(self_pid) + " parent=" +
                    std::to_string(parent_pid) + ")";
            error += "; diagnostics: " + format_shellui_candidates(diagnostics);
        }
        else
        {
            error = "sceKernelGetProcessName/GetProcessTitleId are unavailable";
        }

        // 2. procfs fallback: /mnt/proc (OrbisOS) then /proc, iterating the
        // directory so the fallback stays fast for the full PID space.
        static const char *const kProcRoots[] = {"/mnt/proc", "/proc"};
        for (const char *root : kProcRoots)
        {
            const int found = scan_procfs_directory_for_shellui(root);
            if (found > 0)
            {
                pid = found;
                discovery_method_ = std::string("procfs:") + root;
                step(kInjectStageFindPid, true, 0,
                     "candidate pid=" + std::to_string(found) + " title=- name=- via " +
                         discovery_method_);
                return true;
            }
        }

        error += "; no SceShellUI entry in /mnt/proc or /proc";
        return false;
    }

    bool attach(pid_t pid, std::string &error, int &err)
    {
        if (::ptrace(PT_ATTACH, pid, nullptr, 0) != 0)
        {
            error = "PT_ATTACH denied";
            err = errno;
            return false;
        }

        int status = 0;
        for (int attempt = 0; attempt < 32; ++attempt)
        {
            const pid_t waited = waitpid(pid, &status, 0);
            if (waited < 0)
            {
                if (errno == EINTR)
                    continue;
                error = "waitpid failed after PT_ATTACH";
                err = errno;
                return false;
            }
            if (WIFSTOPPED(status))
                return true;
            if (WIFEXITED(status) || WIFSIGNALED(status))
            {
                error = "SceShellUI exited during PT_ATTACH";
                err = 0;
                return false;
            }
        }

        error = "SceShellUI did not stop for PT_ATTACH";
        err = 0;
        return false;
    }

    bool detach(pid_t pid, std::string &error, int &err)
    {
        if (::ptrace(PT_DETACH, pid, reinterpret_cast<void *>(1), 0) != 0)
        {
            error = "PT_DETACH failed";
            err = errno;
            return false;
        }
        return true;
    }

    // In a dynamically linked eboot, `&sceKernelLoadStartModule` is the local
    // canonical PLT entry, not libkernel's code. Follow the x86-64 `FF 25`
    // jump through the GOT to the real address before probing the target.
    static uint64_t resolve_import_target(void *local_address)
    {
        const uint8_t *code = static_cast<const uint8_t *>(local_address);
        if (code[0] == 0xFF && code[1] == 0x25)
        {
            int32_t displacement = 0;
            std::memcpy(&displacement, code + 2, sizeof(displacement));
            const uint64_t slot = reinterpret_cast<uint64_t>(code + 6) +
                                  static_cast<uint64_t>(
                                      static_cast<int64_t>(displacement));
            uint64_t target = 0;
            std::memcpy(&target, reinterpret_cast<const void *>(slot), sizeof(target));
            if (target != 0)
                return target;
        }
        return reinterpret_cast<uint64_t>(local_address);
    }

    bool resolve_function(pid_t pid, void *local_address, const char *name,
                          uint64_t &address, std::string &error, int &err)
    {
        address = resolve_import_target(local_address);

        uint8_t expected[16];
        std::memcpy(expected, reinterpret_cast<const void *>(address), sizeof(expected));

        uint8_t observed[16];
        std::memset(observed, 0, sizeof(observed));
        if (read_mem(pid, address, observed, sizeof(observed)) &&
            std::memcmp(expected, observed, sizeof(expected)) == 0)
        {
            return true;
        }

        // OrbisOS maps system modules at the same address in every process, but
        // if that is not the case here, re-derive the address from the target's
        // own libkernel mapping.
        uint64_t own_base = 0;
        uint64_t target_base = 0;
        if (own_module_base("libkernel", own_base) &&
            target_module_base(pid, "libkernel", target_base))
        {
            const uint64_t candidate = target_base + (address - own_base);
            std::memset(observed, 0, sizeof(observed));
            if (read_mem(pid, candidate, observed, sizeof(observed)) &&
                std::memcmp(expected, observed, sizeof(expected)) == 0)
            {
                address = candidate;
                return true;
            }
        }

        error = std::string("could not verify ") + name + " in SceShellUI";
        err = 0;
        return false;
    }

    bool own_module_base(const char *needle, uint64_t &base)
    {
        OrbisKernelModule modules[128];
        size_t count = 0;
        if (sceKernelGetModuleList(modules, 128, &count) < 0)
            return false;

        for (size_t index = 0; index < count && index < 128; ++index)
        {
            OrbisKernelModuleInfo info;
            std::memset(&info, 0, sizeof(info));
            info.size = sizeof(info);
            if (sceKernelGetModuleInfo(modules[index], &info) < 0)
                continue;
            if (contains_ci(info.name, needle) && info.segmentCount > 0)
            {
                base = reinterpret_cast<uint64_t>(info.segmentInfo[0].address);
                return base != 0;
            }
        }
        return false;
    }

    bool target_module_base(pid_t pid, const char *needle, uint64_t &base)
    {
        struct ptrace_vm_entry entry;
        char path[256];
        std::memset(&entry, 0, sizeof(entry));
        entry.pve_entry = 0;
        entry.pve_path = path;
        entry.pve_pathlen = sizeof(path);

        for (int index = 0; index < 30000; ++index)
        {
            path[0] = '\0';
            if (::ptrace(PT_VM_ENTRY, pid, &entry, 0) != 0)
                break;
            if (contains_ci(path, needle))
            {
                base = static_cast<uint64_t>(entry.pve_start);
                return base != 0;
            }
            ++entry.pve_entry;
        }
        return false;
    }

    bool arm_trap(pid_t pid, uint64_t address, ShelluiTrapSite &site,
                  std::string &error, int &err)
    {
        uint8_t original = 0;
        if (!read_mem(pid, address, &original, 1))
        {
            error = "cannot read the trap site";
            err = errno;
            return false;
        }

        const uint8_t int3 = 0xCC;
        if (!write_mem(pid, address, &int3, 1))
        {
            error = "cannot patch the trap site";
            err = errno;
            return false;
        }

        site.address = address;
        site.original = original;
        site.patched = true;
        return true;
    }

    void disarm_trap(pid_t pid, ShelluiTrapSite &site)
    {
        if (!site.patched)
            return;
        write_mem(pid, site.address, &site.original, 1);
        site.patched = false;
    }

    bool continue_to_trap(pid_t pid, std::string &error, int &err)
    {
        if (::ptrace(PT_CONTINUE, pid, reinterpret_cast<void *>(1), 0) != 0)
        {
            error = "PT_CONTINUE failed";
            err = errno;
            return false;
        }

        int status = 0;
        for (int attempt = 0; attempt < 32; ++attempt)
        {
            const pid_t waited = waitpid(pid, &status, 0);
            if (waited < 0)
            {
                if (errno == EINTR)
                    continue;
                error = "waitpid failed while waiting for the trap";
                err = errno;
                return false;
            }
            if (WIFEXITED(status))
            {
                error = "SceShellUI exited during injection";
                err = 0;
                return false;
            }
            if (WIFSIGNALED(status))
            {
                error = "SceShellUI was killed during injection";
                err = 0;
                return false;
            }
            if (!WIFSTOPPED(status))
                continue;

            const int signal = WSTOPSIG(status);
            if (signal == SIGTRAP)
                return true;

            // An unrelated stop (a normal signal) must be passed through.
            ::ptrace(PT_CONTINUE, pid, reinterpret_cast<void *>(1), signal);
        }

        error = "SceShellUI did not reach the int3 trap";
        err = 0;
        return false;
    }

    bool remote_mmap(pid_t pid, const ShelluiRegs &saved, uint64_t length,
                     uint64_t &mapped, std::string &error, int &err)
    {
        uint64_t mmap_function = 0;
        if (!resolve_function(pid, reinterpret_cast<void *>(&sceKernelMmap), "sceKernelMmap",
                              mmap_function, error, err))
            return false;

        // Fake call frame: [rsp] = return address, [rsp + 8] = 7th argument
        // (sceKernelMmap's out pointer). rsp % 16 == 8 matches the SysV entry
        // state after a real call.
        const uint64_t base = (saved.rsp - 0x800) & ~0xFULL;
        const uint64_t return_slot = base - 8;
        const uint64_t argv7_slot = base;
        const uint64_t out_slot = base + 0x40;

        ShelluiTrapSite site;
        if (!arm_trap(pid, saved.rip, site, error, err))
            return false;

        uint64_t zero = 0;
        bool prepared = write_mem(pid, out_slot, &zero, sizeof(zero)) &&
                        write_mem(pid, argv7_slot, &out_slot, sizeof(out_slot)) &&
                        write_mem(pid, return_slot, &saved.rip, sizeof(saved.rip));
        if (!prepared)
        {
            error = "cannot prepare the mmap call frame";
            err = errno;
            disarm_trap(pid, site);
            return false;
        }

        ShelluiRegs regs = saved;
        regs.rdi = 0;
        regs.rsi = length;
        regs.rdx = 7;          // PROT_READ | PROT_WRITE | PROT_EXEC
        regs.rcx = 0x1002;     // MAP_PRIVATE | MAP_ANON
        regs.r8 = static_cast<unsigned long>(-1);
        regs.r9 = 0;
        regs.rsp = return_slot;
        regs.rip = mmap_function;

        bool trapped = false;
        if (!set_regs(pid, regs))
        {
            error = "PT_SETREGS failed for sceKernelMmap";
            err = errno;
        }
        else
        {
            trapped = continue_to_trap(pid, error, err);
        }

        disarm_trap(pid, site);
        if (!trapped)
            return false;

        mapped = 0;
        if (!read_mem(pid, out_slot, &mapped, sizeof(mapped)) || mapped == 0)
        {
            error = "sceKernelMmap returned no executable page";
            err = 0;
            return false;
        }
        return true;
    }

    bool run_shellcode(pid_t pid, const ShelluiRegs &saved, uint64_t code_address,
                       int32_t &return_code, std::string &error, int &err)
    {
        ShelluiTrapSite site;
        if (!arm_trap(pid, saved.rip, site, error, err))
            return false;

        ShelluiRegs regs = saved;
        regs.rip = code_address;
        // 16-byte aligned; the stub's `call` pushes 8 bytes, so the callee sees
        // the ABI-required rsp % 16 == 8.
        regs.rsp = (saved.rsp - 0x400) & ~0xFULL;

        bool trapped = false;
        if (!set_regs(pid, regs))
        {
            error = "PT_SETREGS failed for the shellcode";
            err = errno;
        }
        else
        {
            trapped = continue_to_trap(pid, error, err);
        }

        disarm_trap(pid, site);
        if (!trapped)
            return false;

        ShelluiRegs after{};
        if (get_regs(pid, after))
            return_code = static_cast<int32_t>(after.rax);
        return true;
    }

    bool run_stages(pid_t pid, const ShelluiRegs &saved, const std::string &prx_path,
                    std::string &error, int &err)
    {
        // 1. Resolve sceKernelLoadStartModule in the target.
        result_.stage = kInjectStageResolve;
        uint64_t load_function = 0;
        if (!resolve_function(pid, reinterpret_cast<void *>(&sceKernelLoadStartModule),
                              "sceKernelLoadStartModule", load_function, error, err))
        {
            step(kInjectStageResolve, false, err, error);
            return false;
        }
        step(kInjectStageResolve, true, 0, "addr=0x" + hex_address(load_function));

        // 2. Copy the PRX path into the target's stack.
        const uint64_t path_address = (saved.rsp - 0x600) & ~0xFULL;
        if (!write_mem(pid, path_address, prx_path.c_str(), prx_path.size() + 1))
        {
            result_.stage = kInjectStageMmap;
            error = "cannot write the plugin path into SceShellUI";
            err = errno;
            step(result_.stage.c_str(), false, err, error);
            return false;
        }

        // 3. Allocate an RWX page for the shellcode.
        result_.stage = kInjectStageMmap;
        uint64_t code_address = 0;
        if (!remote_mmap(pid, saved, 0x1000, code_address, error, err))
        {
            step(kInjectStageMmap, false, err, error);
            return false;
        }
        step(kInjectStageMmap, true, 0, "addr=0x" + hex_address(code_address));

        // 4. Write and run the load-module stub.
        result_.stage = kInjectStageRunStub;
        const std::vector<uint8_t> code =
            assemble_load_module_shellcode(load_function, path_address);
        if (code.size() != kLoadModuleShellcodeBytes ||
            !write_mem(pid, code_address, code.data(), code.size()))
        {
            error = "cannot write the shellcode into SceShellUI";
            err = errno;
            step(kInjectStageRunStub, false, err, error);
            return false;
        }

        int32_t return_code = -1;
        if (!run_shellcode(pid, saved, code_address, return_code, error, err))
        {
            step(kInjectStageRunStub, false, err, error);
            return false;
        }

        if (return_code < 0)
        {
            error = "sceKernelLoadStartModule failed";
            err = return_code;
            step(kInjectStageRunStub, false, err, error);
            return false;
        }

        step(kInjectStageRunStub, true, 0,
             "module=0x" + hex_address(static_cast<uint64_t>(return_code)));
        return true;
    }

    static std::string hex_address(uint64_t value)
    {
        char buffer[32];
        std::snprintf(buffer, sizeof(buffer), "%llx",
                      static_cast<unsigned long long>(value));
        return std::string(buffer);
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
        error = "sceKernelLoadStartModule returned but :8080 never answered";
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
            // with {"jobs":[. The health endpoint is accepted too, so a
            // firmware/hot-refresh variant that only exposes one still verifies.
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
