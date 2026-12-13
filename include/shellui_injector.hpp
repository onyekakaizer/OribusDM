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
#endif // !ORIBUS_HOST_BUILD

namespace oribus {

constexpr const char *kShelluiProcessName = "SceShellUI";
constexpr const char *kShelluiLegacyProcessName = "ShellUI";
constexpr const char *kInjectedPrxPath = "/data/GoldHEN/plugins/OribusDM.prx";

// OrbisOS PID discovery, v1.0.36.
//
// The v1.0.35 approach (calling sceKernelGetProcessTitleId /
// sceKernelGetProcessName for every PID in 1..99999) crashes at startup with
// CE-34878-0: the export faults on protected kernel/system PIDs, and even for
// our own process it can return empty strings. It is removed completely.
//
// On retail OrbisOS every application launched from the Home Screen is a
// direct child of SceShellUI (self=68, parent=38), so getppid() IS the exact
// SceShellUI PID. Procfs is consulted first when it is mounted; otherwise the
// parent PID is used directly, with no per-PID syscall loop at all.
constexpr int kShelluiUnusableParentPid = 1;

// A failure diagnostic keeps at most this many entries.
constexpr size_t kShelluiDiagnosticCandidates = 25;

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

// On OrbisOS SceShellUI reports the process name "eboot.bin" and the Title ID
// NPXS20001. The identity type is still used for procfs matching and for the
// self/parent failure diagnostics; v1.0.36 no longer queries it per PID.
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

// v1.0.36 direct-parent rule: an app launched from the Home Screen is a direct
// child of SceShellUI, so a sane parent PID is accepted without any per-PID
// identity syscall (those fault on protected PIDs). PID 1 (init) and our own
// PID are never SceShellUI.
inline bool shellui_getppid_is_usable(int self_pid, int parent_pid)
{
    return parent_pid > kShelluiUnusableParentPid && parent_pid != self_pid;
}

// Ordered, de-duplicated diagnostic list for a failed lookup: self and parent,
// capped at `max_entries`.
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
        // even for self, which is the CE-34878-0 startup crash v1.0.36 fixes.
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
