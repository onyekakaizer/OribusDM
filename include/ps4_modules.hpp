/* OribusDM - PS4 download manager
 * ps4_modules.hpp - runtime loading/resolution of optional system libraries.
 *
 * libSceBgft / libSceAppInstUtil are not part of the base libkernel import set
 * and are not present on every firmware (or on the host). Linking them would
 * add a hard NEEDED entry and turn a missing module into a load-time crash, so
 * they are loaded on demand and every entry point is resolved with dlsym.
 *
 * Host builds compile to stubs that report "unavailable" so the web server and
 * installer code still build and unit test on macOS/Linux.
 */
#ifndef ORIBUS_PS4_MODULES_HPP
#define ORIBUS_PS4_MODULES_HPP

#include <cstddef>
#include <cstdint>
#include <string>

namespace oribus {

constexpr uint32_t kSysmoduleInternalBgft = 0x8000002A;
constexpr uint32_t kSysmoduleInternalAppInstUtil = 0x80000014;

// Find an already-loaded module whose name contains `name_filter` (for example
// "Bgft" matches "libSceBgft.sprx"). Returns false when the module is absent.
bool find_loaded_module(const std::string &name_filter, int32_t &handle,
                        std::string *name = nullptr, std::string *error = nullptr);

// Resolve one exported symbol from a loaded module.
void *module_symbol(int32_t handle, const char *symbol);

// Load an optional system library. Tries each candidate path with
// sceKernelLoadStartModule, then (when `internal_id` is non-zero) asks
// sceSysmoduleLoadModuleInternal and looks the module up in the loaded-module
// table. Returns a positive handle, or <= 0 with `error` filled in.
int32_t load_system_module(const char *const *paths, size_t path_count,
                           const std::string &name_filter, uint32_t internal_id,
                           std::string &resolved_name, std::string &error);

// Primary internal free-space provider for retail firmware. The sandboxed
// fstatfs() can fail with EPERM (errno=1) and getfsstat() can hide /user and
// /data entirely, so v1.0.22 resolves the firmware's own counters at runtime:
//   libSceAppInstUtil.sprx -> sceAppInstUtilGetSize
//   libkernel / libkernel_sys -> sceKernelGetFilesystemFreeSpace
// Both are dlsym-only (no hard import), and a miss falls through to the
// existing fstatfs()/getfsstat() path in storage_info().
struct Ps4StorageReading
{
    bool ok = false;
    uint64_t free_bytes = 0;
    uint64_t total_bytes = 0;
    std::string provider;   // e.g. "sceKernelGetFilesystemFreeSpace"
    std::string detail;     // one-line diagnostic for storage_diag
};

bool ps4_internal_free_space(const std::string &path, Ps4StorageReading &out);

// Apply the high-throughput socket options to a raw libSceNet descriptor:
// SO_RCVBUF (1 MiB by default) plus TCP_NODELAY. libSceHttp owns its internal
// socket and only exposes sceHttpSetRecvBlockSize(), so this is used for the
// sockets OribusDM owns (the :8080 server / relay path) and is available to any
// future raw-socket transport. Returns false when either option is unavailable.
bool tune_tcp_socket(int fd, uint32_t receive_window_bytes = 1024u * 1024u);

} // namespace oribus

#endif // ORIBUS_PS4_MODULES_HPP
