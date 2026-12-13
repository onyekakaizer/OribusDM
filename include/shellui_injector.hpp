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

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "inject_log.hpp"
#include "oribus.hpp"

#if !defined(ORIBUS_HOST_BUILD)
#include <arpa/inet.h>
#include <cerrno>
#include <netinet/in.h>
#include <signal.h>
#include <sys/ptrace.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>

#include <orbis/libkernel.h>

// OrbisOS exposes ptrace/syscall through libc, but the public toolchain drops
// the sysctl wrapper; the raw __sysctl syscall (202) is what everything uses.
#ifndef SYS___sysctl
#define SYS___sysctl 202
#endif
#endif // !ORIBUS_HOST_BUILD

namespace oribus {

constexpr const char *kShelluiProcessName = "SceShellUI";
constexpr const char *kShelluiLegacyProcessName = "ShellUI";
constexpr const char *kInjectedPrxPath = "/data/GoldHEN/plugins/OribusDM.prx";

// sysctl MIB: CTL_KERN / KERN_PROC / KERN_PROC_PROC.
constexpr int kShelluiCtlKern = 1;
constexpr int kShelluiKernProc = 14;
constexpr int kShelluiKernProcProc = 8;

// FreeBSD's struct kinfo_proc starts with int ki_structsize / int ki_layout and
// then eight pointers, so ki_pid is at offset 8 + 8 * 8 = 72 on every version
// OrbisOS derives from. The process name is located by scanning the entry, so
// a layout change cannot point us at the wrong PID.
constexpr size_t kKinfoPidOffset = 72;
constexpr size_t kKinfoMinEntryBytes = 128;
constexpr size_t kKinfoMaxEntryBytes = 8192;
constexpr size_t kKinfoNameScanBytes = 1024;

// A tight x86-64 stub: set the six integer arguments, load
// sceKernelLoadStartModule and trap after it returns.
constexpr size_t kLoadModuleShellcodeBytes = 35;

inline uint32_t shellui_read_le32(const uint8_t *data)
{
    return static_cast<uint32_t>(data[0]) | (static_cast<uint32_t>(data[1]) << 8) |
           (static_cast<uint32_t>(data[2]) << 16) | (static_cast<uint32_t>(data[3]) << 24);
}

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

// Find `name` as a NUL-terminated token inside one KERN_PROC_PROC buffer and
// return that entry's ki_pid. Returns -1 when the name is absent or the buffer
// is not a plausible kinfo_proc array.
inline int find_process_pid_in_kinfo(const uint8_t *data, size_t size,
                                     const std::string &name)
{
    if (data == nullptr || name.empty() || size < kKinfoMinEntryBytes)
        return -1;

    size_t offset = 0;
    while (offset + kKinfoMinEntryBytes <= size)
    {
        const uint32_t stride32 = shellui_read_le32(data + offset);
        if (stride32 < kKinfoMinEntryBytes || stride32 > kKinfoMaxEntryBytes)
            return -1;

        const size_t stride = static_cast<size_t>(stride32);
        if (offset + stride > size)
            break;

        const int32_t pid =
            static_cast<int32_t>(shellui_read_le32(data + offset + kKinfoPidOffset));
        if (pid > 0)
        {
            const size_t scan_end = offset + (stride < kKinfoNameScanBytes
                                                  ? stride
                                                  : kKinfoNameScanBytes);
            for (size_t cursor = offset; cursor + name.size() < scan_end; ++cursor)
            {
                if (data[cursor] != static_cast<uint8_t>(name[0]))
                    continue;
                if (std::memcmp(data + cursor, name.data(), name.size()) == 0 &&
                    data[cursor + name.size()] == '\0')
                    return static_cast<int>(pid);
            }
        }

        offset += stride;
    }

    return -1;
}

inline bool shellui_equals_ci(const std::string &left, const std::string &right)
{
    return to_lower(trim(left)) == to_lower(trim(right));
}

inline bool shellui_process_is_shellui(const std::string &name)
{
    return shellui_equals_ci(name, kShelluiProcessName) ||
           shellui_equals_ci(name, kShelluiLegacyProcessName);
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
        int mib[3] = {kShelluiCtlKern, kShelluiKernProc, kShelluiKernProcProc};
        size_t size = 0;
        if (::syscall(SYS___sysctl, mib, 3u, nullptr, &size, nullptr, 0u) != 0 ||
            size == 0)
        {
            error = "sysctl(KERN_PROC_PROC) size query failed";
            err = errno;
            return false;
        }

        // Kernels add processes between the two calls; retry once with headroom.
        for (int attempt = 0; attempt < 2; ++attempt)
        {
            std::vector<uint8_t> buffer(size + 64 * 1024);
            size_t length = buffer.size();
            if (::syscall(SYS___sysctl, mib, 3u, buffer.data(), &length, nullptr, 0u) != 0)
            {
                error = "sysctl(KERN_PROC_PROC) read failed";
                err = errno;
                size += 64 * 1024;
                continue;
            }

            int found = find_process_pid_in_kinfo(buffer.data(), length, kShelluiProcessName);
            if (found <= 0)
                found = find_process_pid_in_kinfo(buffer.data(), length,
                                                  kShelluiLegacyProcessName);
            if (found > 0)
            {
                pid = found;
                return true;
            }

            error = "SceShellUI is not in the process table";
            err = 0;
            return false;
        }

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
    ShelluiInjectionResult result_;
};

#endif // !ORIBUS_HOST_BUILD

} // namespace oribus

#endif // ORIBUS_SHELLUI_INJECTOR_HPP
