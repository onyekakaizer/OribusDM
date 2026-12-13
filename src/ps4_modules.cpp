/* OribusDM - PS4 download manager
 * ps4_modules.cpp - optional system-library loading via libkernel.
 */
#include "ps4_modules.hpp"

#include "boot_log.hpp"
#include "oribus.hpp"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>

#if !defined(ORIBUS_HOST_BUILD)
#include <orbis/Net.h>
#include <orbis/Sysmodule.h>
#include <orbis/libkernel.h>

#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#endif

namespace oribus {

#if defined(ORIBUS_HOST_BUILD)

bool find_loaded_module(const std::string &, int32_t &handle, std::string *name,
                        std::string *error)
{
    handle = -1;
    if (name != nullptr)
        name->clear();
    if (error != nullptr)
        *error = "host build has no console modules";
    return false;
}

void *module_symbol(int32_t, const char *)
{
    return nullptr;
}

int32_t load_system_module(const char *const *, size_t, const std::string &,
                           uint32_t, std::string &resolved_name, std::string &error)
{
    resolved_name.clear();
    error = "host build has no console modules";
    return -1;
}

bool ps4_internal_free_space(const std::string &, Ps4StorageReading &out)
{
    out = Ps4StorageReading{};
    out.detail = "host build has no console storage counters";
    return false;
}

bool tune_tcp_socket(int, uint32_t)
{
    return false;
}

#else

namespace {

bool contains_ci_ascii(const std::string &haystack, const std::string &needle)
{
    if (needle.empty())
        return true;

    const std::string hay = to_lower(haystack);
    const std::string lower_needle = to_lower(needle);
    return hay.find(lower_needle) != std::string::npos;
}

} // namespace

bool find_loaded_module(const std::string &name_filter, int32_t &handle, std::string *name,
                        std::string *error)
{
    handle = -1;
    if (name != nullptr)
        name->clear();

    OrbisKernelModule modules[256];
    std::memset(modules, 0, sizeof(modules));

    size_t available = 0;
    const int32_t list_rc = sceKernelGetModuleList(modules, 256, &available);
    if (list_rc < 0)
    {
        if (error != nullptr)
            *error = "sceKernelGetModuleList failed";
        return false;
    }

    size_t count = available;
    if (count == 0 && list_rc > 0)
        count = static_cast<size_t>(list_rc);
    if (count > 256)
        count = 256;

    for (size_t i = 0; i < count; ++i)
    {
        OrbisKernelModuleInfo info;
        std::memset(&info, 0, sizeof(info));
        info.size = sizeof(info);

        if (sceKernelGetModuleInfo(modules[i], &info) != 0)
            continue;

        const std::string module_name(info.name);
        if (!contains_ci_ascii(module_name, name_filter))
            continue;

        handle = static_cast<int32_t>(modules[i]);
        if (name != nullptr)
            *name = module_name;
        return true;
    }

    if (error != nullptr)
        *error = "module not loaded";
    return false;
}

void *module_symbol(int32_t handle, const char *symbol)
{
    if (handle <= 0 || symbol == nullptr)
        return nullptr;

    void *address = nullptr;
    if (sceKernelDlsym(handle, symbol, &address) != 0)
        return nullptr;
    return address;
}

int32_t load_system_module(const char *const *paths, size_t path_count,
                           const std::string &name_filter, uint32_t internal_id,
                           std::string &resolved_name, std::string &error)
{
    resolved_name.clear();
    error.clear();

    for (size_t i = 0; i < path_count; ++i)
    {
        if (paths[i] == nullptr)
            continue;

        const uint32_t rc = sceKernelLoadStartModule(paths[i], 0, nullptr, 0, nullptr, nullptr);
        boot_log_note("sceKernelLoadStartModule(%s) rc=0x%08X", paths[i],
                      static_cast<unsigned>(rc));

        if (static_cast<int32_t>(rc) > 0)
        {
            resolved_name = paths[i];
            return static_cast<int32_t>(rc);
        }
    }

    if (internal_id != 0)
    {
        const uint32_t rc = sceSysmoduleLoadModuleInternal(
            static_cast<enum OrbisSysModuleInternal>(internal_id));
        boot_log_note("sceSysmoduleLoadModuleInternal(0x%08X) rc=0x%08X",
                      static_cast<unsigned>(internal_id), static_cast<unsigned>(rc));

        std::string module_name;
        std::string lookup_error;
        int32_t handle = -1;
        if (find_loaded_module(name_filter, handle, &module_name, &lookup_error))
        {
            resolved_name = module_name;
            return handle;
        }
        error = lookup_error;
    }

    if (error.empty())
        error = "module could not be loaded";
    return -1;
}

// ---------------------------------------------------------------------------
// Primary internal free-space provider (v1.0.22)
// ---------------------------------------------------------------------------
namespace {

// Both entry points are optional and firmware-specific, so they are only ever
// reached through dlsym. Signatures follow the public toolchain styles:
//   sceAppInstUtilGetSize(uint64_t *free_or_size)
//   sceKernelGetFilesystemFreeSpace(const char *path, uint64_t *free,
//                                   uint64_t *total)
// Passing two output pointers to the kernel variant is safe when a firmware
// implements only the first one; the second remains untouched at zero.
using AppInstGetSizeFn = int32_t (*)(uint64_t *size_out);
using KernelFreeSpaceFn = int32_t (*)(const char *path, uint64_t *free_out,
                                      uint64_t *total_out);

struct StorageProvider
{
    bool tried = false;
    AppInstGetSizeFn appinst = nullptr;
    KernelFreeSpaceFn kernel = nullptr;
    std::string detail;
};

// Scan every loaded module for `symbol`. getfsstat uses the same trick because
// the exporting module is not guaranteed to be called libkernel.
void *symbol_across_modules(const char *symbol)
{
    OrbisKernelModule modules[256];
    std::memset(modules, 0, sizeof(modules));
    size_t available = 0;
    const int32_t list_rc = sceKernelGetModuleList(modules, 256, &available);
    if (list_rc < 0)
        return nullptr;

    size_t count = available;
    if (count == 0 && list_rc > 0)
        count = static_cast<size_t>(list_rc);
    if (count > 256)
        count = 256;

    for (size_t i = 0; i < count; ++i)
    {
        void *address = nullptr;
        if (sceKernelDlsym(static_cast<int32_t>(modules[i]), symbol, &address) == 0 &&
            address != nullptr)
            return address;
    }
    return nullptr;
}

StorageProvider &storage_provider()
{
    static std::mutex mutex;
    static StorageProvider provider;

    std::lock_guard<std::mutex> guard(mutex);
    if (provider.tried)
        return provider;
    provider.tried = true;

    // libSceAppInstUtil first, as requested by the storage fallback order.
    int32_t handle = -1;
    std::string module_name;
    std::string lookup_error;
    if (!find_loaded_module("AppInstUtil", handle, &module_name, &lookup_error))
    {
        static const char *const appinst_paths[] = {
            "/system/common/lib/libSceAppInstUtil.sprx",
            "/system/priv/lib/libSceAppInstUtil.sprx",
            "libSceAppInstUtil.sprx",
        };
        handle = load_system_module(
            appinst_paths, sizeof(appinst_paths) / sizeof(appinst_paths[0]), "AppInstUtil",
            kSysmoduleInternalAppInstUtil, module_name, lookup_error);
    }

    if (handle > 0)
    {
        using AppInstInitFn = int32_t (*)();
        AppInstInitFn init =
            reinterpret_cast<AppInstInitFn>(module_symbol(handle, "sceAppInstUtilInitialize"));
        if (init != nullptr)
        {
            const int32_t rc = init();
            if (rc < 0 && static_cast<uint32_t>(rc) != 0x80990001u)
                ORIBUS_LOG_WARN("[storage] sceAppInstUtilInitialize failed (0x%08X)",
                                static_cast<unsigned>(rc));
        }

        provider.appinst = reinterpret_cast<AppInstGetSizeFn>(
            module_symbol(handle, "sceAppInstUtilGetSize"));
        if (provider.appinst != nullptr)
            provider.detail = "sceAppInstUtilGetSize resolved from " + module_name;
    }

    // libkernel / libkernel_sys (and any other resident module that exports it).
    provider.kernel = reinterpret_cast<KernelFreeSpaceFn>(
        symbol_across_modules("sceKernelGetFilesystemFreeSpace"));
    if (provider.kernel != nullptr)
    {
        if (!provider.detail.empty())
            provider.detail += "; ";
        provider.detail += "sceKernelGetFilesystemFreeSpace resolved";
    }

    if (provider.detail.empty())
        provider.detail = "no internal free-space export found";
    else
        ORIBUS_LOG_INFO("[storage] %s", provider.detail.c_str());

    return provider;
}

constexpr uint64_t kPlausibleStorageCeiling = 256ULL * 1024 * 1024 * 1024 * 1024;

bool plausible_size(uint64_t value)
{
    return value > 0 && value < kPlausibleStorageCeiling;
}

} // namespace

bool ps4_internal_free_space(const std::string &path, Ps4StorageReading &out)
{
    // storage_info() runs from the per-frame render path and from every status
    // poll; cache both success and failure so the dlsym/IPC path is not a
    // syscall per frame.
    static std::mutex cache_mutex;
    static Ps4StorageReading cached;
    static uint64_t cached_at = 0;
    static bool cached_valid = false;

    {
        std::lock_guard<std::mutex> guard(cache_mutex);
        const uint64_t now = now_ms();
        if (cached_valid && now >= cached_at &&
            now - cached_at < (cached.ok ? 2000u : 5000u))
        {
            out = cached;
            return cached.ok;
        }
    }

    StorageProvider &provider = storage_provider();
    Ps4StorageReading reading;
    reading.provider = provider.detail;

    if (provider.appinst != nullptr)
    {
        uint64_t size = 0;
        const int32_t rc = provider.appinst(&size);
        if (rc == 0 && plausible_size(size))
        {
            reading.ok = true;
            reading.free_bytes = size;
            // The export reports one value; use it as both counters so the UI
            // can show a real "free" number instead of a bogus zero total.
            reading.total_bytes = size;
            reading.provider = "sceAppInstUtilGetSize";
            reading.detail = "sceAppInstUtilGetSize rc=0 free=" +
                             format_bytes(reading.free_bytes);
        }
        else
        {
            char buffer[96];
            snprintf(buffer, sizeof(buffer), "sceAppInstUtilGetSize rc=0x%08X size=%llu",
                     static_cast<unsigned>(rc),
                     static_cast<unsigned long long>(size));
            reading.detail = buffer;
        }
    }

    if (!reading.ok && provider.kernel != nullptr)
    {
        uint64_t free_bytes = 0;
        uint64_t total_bytes = 0;
        const int32_t rc = provider.kernel(path.c_str(), &free_bytes, &total_bytes);
        if (rc == 0 && plausible_size(free_bytes))
        {
            reading.ok = true;
            reading.free_bytes = free_bytes;
            reading.total_bytes = plausible_size(total_bytes) ? total_bytes : free_bytes;
            if (reading.total_bytes < reading.free_bytes)
                reading.total_bytes = reading.free_bytes;
            reading.provider = "sceKernelGetFilesystemFreeSpace";
            reading.detail = "sceKernelGetFilesystemFreeSpace rc=0 path=" + path +
                             " free=" + format_bytes(reading.free_bytes) +
                             " total=" + format_bytes(reading.total_bytes);
        }
        else
        {
            char buffer[128];
            snprintf(buffer, sizeof(buffer),
                     "sceKernelGetFilesystemFreeSpace rc=0x%08X free=%llu total=%llu",
                     static_cast<unsigned>(rc),
                     static_cast<unsigned long long>(free_bytes),
                     static_cast<unsigned long long>(total_bytes));
            if (!reading.detail.empty())
                reading.detail += "; ";
            reading.detail += buffer;
        }
    }

    if (!reading.ok && reading.detail.empty())
        reading.detail = provider.detail;

    {
        std::lock_guard<std::mutex> guard(cache_mutex);
        cached = reading;
        cached_at = now_ms();
        cached_valid = true;
    }

    out = reading;
    return reading.ok;
}

bool tune_tcp_socket(int fd, uint32_t receive_window_bytes)
{
    if (fd < 0 || receive_window_bytes == 0)
        return false;

    // FreeBSD/Orbis options: both values are plain ints. A larger SO_RCVBUF
    // keeps a full bandwidth-delay product in flight on high-RTT links, while
    // TCP_NODELAY removes the Nagle delay from the request/response headers.
    int window = static_cast<int>(receive_window_bytes);
    const int32_t rcvbuf_rc =
        sceNetSetsockopt(fd, SOL_SOCKET, SO_RCVBUF, &window, sizeof(window));

    int nodelay = 1;
    const int32_t nodelay_rc =
        sceNetSetsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));

    if (rcvbuf_rc != 0 || nodelay_rc != 0)
    {
        // The :8080 server accepts many short-lived connections; log the first
        // couple of refusals instead of one line per request.
        static std::atomic<int> warnings{0};
        if (warnings.fetch_add(1) < 2)
            ORIBUS_LOG_WARN("[net] socket tuning partially failed "
                            "(rcvbuf=0x%08X nodelay=0x%08X)",
                            static_cast<unsigned>(rcvbuf_rc),
                            static_cast<unsigned>(nodelay_rc));
    }
    return rcvbuf_rc == 0 && nodelay_rc == 0;
}

#endif // ORIBUS_HOST_BUILD

} // namespace oribus
