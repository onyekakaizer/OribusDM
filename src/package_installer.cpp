/* OribusDM - PS4 download manager
 * package_installer.cpp - runtime-bound BGFT package installation.
 */
#include "package_installer.hpp"

#include "boot_log.hpp"
#include "oribus.hpp"
#include "ps4_modules.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>

#if !defined(ORIBUS_HOST_BUILD)
#include <orbis/AppInstUtil.h>
#include <orbis/Bgft.h>
#include <orbis/UserService.h>
#endif

namespace oribus {

#if !defined(ORIBUS_HOST_BUILD)
namespace {

// The OpenOrbis header declares packageSize as uint32_t, while the firmware
// (and the working DirectPackageInstaller implementation) treats the trailing
// field as a pointer-sized integer. Spell the ABI out explicitly so a package
// larger than 4 GiB is registered with its true size.
struct BgftDownloadParamCompat
{
    int32_t userId;
    int32_t entitlementType;
    const char *id;
    const char *contentUrl;
    const char *contentExUrl;
    const char *contentName;
    const char *iconPath;
    const char *skuId;
    uint32_t option;
    const char *playgoScenarioId;
    const char *releaseDate;
    const char *packageType;
    const char *packageSubType;
    uint64_t packageSize;
};

static_assert(offsetof(BgftDownloadParamCompat, id) == 0x08, "BGFT param: id");
static_assert(offsetof(BgftDownloadParamCompat, contentName) == 0x20, "BGFT param: contentName");
static_assert(offsetof(BgftDownloadParamCompat, contentUrl) == 0x10, "BGFT param: contentUrl");
static_assert(offsetof(BgftDownloadParamCompat, option) == 0x38, "BGFT param: option");
static_assert(offsetof(BgftDownloadParamCompat, packageType) == 0x50, "BGFT param: packageType");
static_assert(offsetof(BgftDownloadParamCompat, packageSize) == 0x60, "BGFT param: packageSize");
static_assert(sizeof(BgftDownloadParamCompat) == 0x68, "BGFT param size");

// sceBgftServiceIntDownloadRegisterTaskByStorageEx appends a storage slot to
// the same parameter block. Keeping the explicit compat layout preserves the
// 64-bit packageSize used by firmware instead of the header's uint32_t.
struct BgftDownloadParamExCompat
{
    BgftDownloadParamCompat params;
    uint32_t slot;
};

static_assert(offsetof(BgftDownloadParamExCompat, slot) == 0x68, "BGFT ex: slot");
static_assert(sizeof(BgftDownloadParamExCompat) == 0x70, "BGFT ex param size");

// OrbisBgftTaskProgress as the firmware lays it out: the four transfer counters
// are 64-bit (packages routinely exceed 4 GiB). The OpenOrbis header's uint32_t
// variant would misread every field after `transferred`.
struct BgftTaskProgressCompat
{
    uint32_t bits;
    int32_t error_result;
    uint64_t length;
    uint64_t transferred;
    uint64_t length_total;
    uint64_t transferred_total;
    uint32_t num_index;
    uint32_t num_total;
    uint32_t rest_sec;
    uint32_t rest_sec_total;
    int32_t preparing_percent;
    int32_t local_copy_percent;
};

static_assert(offsetof(BgftTaskProgressCompat, transferred) == 0x10, "BGFT progress: transferred");
static_assert(offsetof(BgftTaskProgressCompat, transferred_total) == 0x20,
              "BGFT progress: transferredTotal");
static_assert(offsetof(BgftTaskProgressCompat, preparing_percent) == 0x38,
              "BGFT progress: preparingPercent");
static_assert(sizeof(BgftTaskProgressCompat) == 0x40, "BGFT progress size");

} // namespace
#endif

struct PackageInstaller::Impl
{
    mutable std::mutex mutex;

    bool initialized = false;
    bool available = false;
    std::string reason;

    int32_t bgft_handle = -1;
    int32_t appinst_handle = -1;
    std::string bgft_module;
    std::string appinst_module;

    // Console entry points. The public header stays free of Orbis types, so the
    // slots are typed as void*; the .cpp casts them to the real prototypes.
    int32_t (*init)(void *params) = nullptr;
    int32_t (*register_task)(void *params, int32_t *task_id) = nullptr;
    int32_t (*register_task_by_storage)(void *params, int32_t *task_id) = nullptr;
    int32_t (*debug_register)(void *params, int32_t *task_id) = nullptr;
    int32_t (*start_task)(int32_t task_id) = nullptr;
    int32_t (*get_progress)(int32_t task_id, void *progress) = nullptr;
    int32_t (*unregister_task)(int32_t task_id) = nullptr;
    int32_t (*term)() = nullptr;
    int32_t (*appinst_init)() = nullptr;
    int32_t (*app_exists)(const char *title_id, int32_t *exists) = nullptr;
    int32_t (*get_primary_slot)(const char *title_id, int32_t *slot) = nullptr;

    void *heap = nullptr;
    size_t heap_size = 0;
    int32_t user_id = 0;                          // foreground user at init
    std::map<int32_t, std::string> task_titles;   // task id -> title id

    // BGFT receives raw pointers; keep the strings alive for the lifetime of
    // the registration instead of pointing at stack temporaries.
    std::string stored_content_id;
    std::string stored_url;
    std::string stored_title;
};

PackageInstaller::PackageInstaller() : impl_(new Impl()) {}

PackageInstaller::~PackageInstaller()
{
    shutdown();
    delete impl_;
}

bool PackageInstaller::initialize(std::string &error)
{
    error.clear();

    std::lock_guard<std::mutex> guard(impl_->mutex);
    if (impl_->initialized)
    {
        error = impl_->reason;
        return impl_->available;
    }
    impl_->initialized = true;

#if defined(ORIBUS_HOST_BUILD)
    impl_->reason = "host build has no PS4 installer";
    error = impl_->reason;
    return false;
#else
    static const char *const bgft_paths[] = {
        "/system/common/lib/libSceBgft.sprx",
        "/system/priv/lib/libSceBgft.sprx",
        "libSceBgft.sprx",
    };
    static const char *const appinst_paths[] = {
        "/system/common/lib/libSceAppInstUtil.sprx",
        "/system/priv/lib/libSceAppInstUtil.sprx",
        "libSceAppInstUtil.sprx",
    };

    std::string load_error;
    impl_->bgft_handle = load_system_module(
        bgft_paths, sizeof(bgft_paths) / sizeof(bgft_paths[0]), "Bgft",
        kSysmoduleInternalBgft, impl_->bgft_module, load_error);
    if (impl_->bgft_handle <= 0)
    {
        impl_->reason = "libSceBgft unavailable";
        if (!load_error.empty())
            impl_->reason += ": " + load_error;
        ORIBUS_LOG_WARN("[install] %s", impl_->reason.c_str());
        error = impl_->reason;
        return false;
    }

    impl_->init = reinterpret_cast<decltype(impl_->init)>(
        module_symbol(impl_->bgft_handle, "sceBgftServiceIntInit"));
    impl_->register_task = reinterpret_cast<decltype(impl_->register_task)>(
        module_symbol(impl_->bgft_handle, "sceBgftServiceIntDownloadRegisterTask"));
    impl_->register_task_by_storage = reinterpret_cast<decltype(impl_->register_task_by_storage)>(
        module_symbol(impl_->bgft_handle, "sceBgftServiceIntDownloadRegisterTaskByStorageEx"));
    impl_->debug_register = reinterpret_cast<decltype(impl_->debug_register)>(
        module_symbol(impl_->bgft_handle, "sceBgftServiceIntDebugDownloadRegisterPkg"));
    impl_->start_task = reinterpret_cast<decltype(impl_->start_task)>(
        module_symbol(impl_->bgft_handle, "sceBgftServiceIntDownloadStartTask"));
    impl_->get_progress = reinterpret_cast<decltype(impl_->get_progress)>(
        module_symbol(impl_->bgft_handle, "sceBgftServiceIntDownloadGetProgress"));
    impl_->unregister_task = reinterpret_cast<decltype(impl_->unregister_task)>(
        module_symbol(impl_->bgft_handle, "sceBgftServiceIntDownloadUnregisterTask"));
    impl_->term = reinterpret_cast<decltype(impl_->term)>(
        module_symbol(impl_->bgft_handle, "sceBgftServiceIntTerm"));

    if (impl_->init == nullptr || impl_->register_task == nullptr ||
        impl_->start_task == nullptr || impl_->get_progress == nullptr)
    {
        impl_->reason = "libSceBgft is missing a required entry point";
        ORIBUS_LOG_WARN("[install] %s", impl_->reason.c_str());
        error = impl_->reason;
        return false;
    }

    // libSceAppInstUtil is optional for BGFT but initialising it is what makes
    // the install database available for is_installed().
    impl_->appinst_handle = load_system_module(
        appinst_paths, sizeof(appinst_paths) / sizeof(appinst_paths[0]), "AppInstUtil",
        kSysmoduleInternalAppInstUtil, impl_->appinst_module, load_error);
    if (impl_->appinst_handle > 0)
    {
        impl_->appinst_init = reinterpret_cast<decltype(impl_->appinst_init)>(
            module_symbol(impl_->appinst_handle, "sceAppInstUtilInitialize"));
        impl_->app_exists = reinterpret_cast<decltype(impl_->app_exists)>(
            module_symbol(impl_->appinst_handle, "sceAppInstUtilAppExists"));
        impl_->get_primary_slot = reinterpret_cast<decltype(impl_->get_primary_slot)>(
            module_symbol(impl_->appinst_handle, "sceAppInstUtilGetPrimaryAppSlot"));

        if (impl_->appinst_init != nullptr)
        {
            const int32_t rc = impl_->appinst_init();
            boot_log_note("sceAppInstUtilInitialize rc=0x%08X", static_cast<unsigned>(rc));
            if (rc < 0)
                ORIBUS_LOG_WARN("[install] sceAppInstUtilInitialize failed (0x%08X)",
                                static_cast<unsigned>(rc));
        }
    }
    else
    {
        ORIBUS_LOG_WARN("[install] libSceAppInstUtil unavailable (%s)", load_error.c_str());
    }

    // BGFT allocates its transfers from this heap; 1 MiB is the size used by
    // the package-installer samples. A firmware that prefers its own pool is
    // retried with a null heap before the installer is declared unusable.
    impl_->heap_size = 1024 * 1024;
    impl_->heap = std::malloc(impl_->heap_size);
    if (impl_->heap == nullptr)
        impl_->heap_size = 0;

    OrbisBgftInitParams params;
    std::memset(&params, 0, sizeof(params));
    params.heap = impl_->heap;
    params.heapSize = impl_->heap_size;

    // 0x80990001 means "already initialized" (another component or a previous
    // run of this process brought BGFT up first); that is success for us.
    const auto init_succeeded = [](int32_t rc) {
        return rc == 0 || static_cast<uint32_t>(rc) == 0x80990001u;
    };

    int32_t rc = impl_->init(&params);
    boot_log_note("sceBgftServiceIntInit rc=0x%08X (heap=%p size=%zu)",
                  static_cast<unsigned>(rc), impl_->heap, impl_->heap_size);

    if (!init_succeeded(rc) && impl_->heap != nullptr)
    {
        std::free(impl_->heap);
        impl_->heap = nullptr;
        impl_->heap_size = 0;

        std::memset(&params, 0, sizeof(params));
        rc = impl_->init(&params);
        boot_log_note("sceBgftServiceIntInit (null heap) rc=0x%08X", static_cast<unsigned>(rc));
    }

    if (!init_succeeded(rc))
    {
        char detail[64];
        std::snprintf(detail, sizeof(detail), " (0x%08X)", static_cast<unsigned>(rc));
        impl_->reason = std::string("sceBgftServiceIntInit failed") + detail;
        ORIBUS_LOG_WARN("[install] %s", impl_->reason.c_str());
        error = impl_->reason;
        return false;
    }

    // BGFT registers the task for a real user; the foreground user is what
    // ShellCore itself would install for.
    int32_t foreground = 0;
    if (sceUserServiceGetForegroundUser(&foreground) == 0 && foreground >= 0)
        impl_->user_id = foreground;

    impl_->available = true;
    impl_->reason.clear();
    ORIBUS_LOG_INFO("[install] BGFT ready (%s, appinst=%s, user=%d)",
                    impl_->bgft_module.c_str(),
                    impl_->appinst_module.empty() ? "unavailable" : impl_->appinst_module.c_str(),
                    impl_->user_id);
    return true;
#endif
}

bool PackageInstaller::available() const
{
    std::lock_guard<std::mutex> guard(impl_->mutex);
    return impl_->available;
}

std::string PackageInstaller::unavailable_reason() const
{
    std::lock_guard<std::mutex> guard(impl_->mutex);
    return impl_->reason;
}

bool PackageInstaller::register_and_start(const PkgHeaderInfo &pkg,
                                          const std::string &stream_url,
                                          int32_t &task_id, std::string &error)
{
    error.clear();
    task_id = 0;

    std::lock_guard<std::mutex> guard(impl_->mutex);
    if (!impl_->available || impl_->register_task == nullptr || impl_->start_task == nullptr)
    {
        error = impl_->reason.empty() ? "PS4 installer unavailable" : impl_->reason;
        return false;
    }

#if defined(ORIBUS_HOST_BUILD)
    error = "host build has no PS4 installer";
    return false;
#else
    impl_->stored_content_id = pkg.content_id;
    impl_->stored_url = stream_url;
    impl_->stored_title = pkg.title.empty() ? pkg.content_id : pkg.title;

    if (impl_->stored_title.size() > 0x250)
        impl_->stored_title.resize(0x250);   // contentName max size is 0x259

    const std::string &content_id = impl_->stored_content_id;
    const std::string &title = impl_->stored_title;
    const std::string &url = impl_->stored_url;

    // Values match the working DirectPackageInstaller / OrbisControl approach:
    // foreground user, entitlement 5 (local/free), PS4GD package type, an empty
    // sub-type and "0" as the playgo scenario. The CDN query-param option keeps
    // BGFT from appending its own query string to a 127.0.0.1 URL.
    const char *package_type = "PS4GD";
    switch (pkg.content_type)
    {
    case 0x1B:
    case 0x16: package_type = "PS4AC"; break;
    case 0x1C: package_type = "PS4AL"; break;
    case 0x1E:
    case 0x17: package_type = "PS4DP"; break;
    default: break;
    }

    BgftDownloadParamCompat param;
    std::memset(&param, 0, sizeof(param));
    param.userId = impl_->user_id;
    param.entitlementType = 5;
    param.id = content_id.c_str();
    param.contentUrl = url.c_str();
    param.contentName = title.c_str();
    param.option = ORBIS_BGFT_TASK_OPT_DISABLE_CDN_QUERY_PARAM;
    param.playgoScenarioId = "0";
    param.packageType = package_type;
    param.packageSubType = "";
    param.packageSize = pkg.package_size;

    int32_t id = 0;
    int32_t register_rc = impl_->register_task(&param, &id);
    boot_log_note("sceBgftServiceIntDownloadRegisterTask(%s) rc=0x%08X task=%d",
                  content_id.c_str(), static_cast<unsigned>(register_rc), id);

    if (register_rc < 0 && impl_->debug_register != nullptr)
    {
        // Some firmware builds route local http://127.0.0.1 packages through
        // the debug registrar instead.
        id = 0;
        register_rc = impl_->debug_register(&param, &id);
        boot_log_note("sceBgftServiceIntDebugDownloadRegisterPkg(%s) rc=0x%08X task=%d",
                      content_id.c_str(), static_cast<unsigned>(register_rc), id);
    }

    if (register_rc < 0)
    {
        char detail[64];
        std::snprintf(detail, sizeof(detail), "BGFT register failed (0x%08X)",
                      static_cast<unsigned>(register_rc));
        error = detail;
        return false;
    }

    const int32_t start_rc = impl_->start_task(id);
    boot_log_note("sceBgftServiceIntDownloadStartTask(%d) rc=0x%08X", id,
                  static_cast<unsigned>(start_rc));

    if (start_rc < 0)
    {
        if (impl_->unregister_task != nullptr)
            impl_->unregister_task(id);

        char detail[64];
        std::snprintf(detail, sizeof(detail), "BGFT start failed (0x%08X)",
                      static_cast<unsigned>(start_rc));
        error = detail;
        return false;
    }

    impl_->task_titles[id] = pkg.title_id;
    task_id = id;
    ORIBUS_LOG_INFO("[install] BGFT task %d registered for %s (%s, %llu bytes)", id,
                    content_id.c_str(), title.c_str(),
                    static_cast<unsigned long long>(pkg.package_size));
    return true;
#endif
}

bool PackageInstaller::install_saved_pkg(const PkgHeaderInfo &pkg,
                                         const std::string &pkg_path,
                                         int32_t &task_id, std::string &error)
{
    error.clear();
    task_id = 0;

    std::lock_guard<std::mutex> guard(impl_->mutex);
    if (!impl_->available || impl_->start_task == nullptr ||
        (impl_->register_task_by_storage == nullptr && impl_->debug_register == nullptr))
    {
        error = impl_->reason.empty() ? "PS4 installer unavailable" : impl_->reason;
        return false;
    }

#if defined(ORIBUS_HOST_BUILD)
    error = "host build has no PS4 installer";
    return false;
#else
    if (pkg_path.empty() || !file_exists(pkg_path))
    {
        error = "package file not found";
        return false;
    }

    const uint64_t package_size = pkg.package_size != 0 ? pkg.package_size : file_size(pkg_path);
    if (package_size == 0)
    {
        error = "package file is empty";
        return false;
    }

    impl_->stored_content_id = pkg.content_id;
    impl_->stored_url = pkg_path;
    impl_->stored_title = pkg.title.empty()
                              ? (pkg.content_id.empty() ? path_basename(pkg_path) : pkg.content_id)
                              : pkg.title;
    if (impl_->stored_title.size() > 0x250)
        impl_->stored_title.resize(0x250);

    const std::string &content_id = impl_->stored_content_id;
    const std::string &title = impl_->stored_title;

    const char *package_type = "PS4GD";
    switch (pkg.content_type)
    {
    case 0x1B:
    case 0x16: package_type = "PS4AC"; break;
    case 0x1C: package_type = "PS4AL"; break;
    case 0x1E:
    case 0x17: package_type = "PS4DP"; break;
    default: break;
    }

    BgftDownloadParamExCompat param;
    std::memset(&param, 0, sizeof(param));
    param.params.userId = impl_->user_id;
    param.params.entitlementType = 5;
    param.params.id = content_id.c_str();
    param.params.contentUrl = pkg_path.c_str();
    param.params.contentName = title.c_str();
    param.params.option = ORBIS_BGFT_TASK_OPT_DISABLE_CDN_QUERY_PARAM;
    param.params.playgoScenarioId = "0";
    param.params.packageType = package_type;
    param.params.packageSubType = "";
    param.params.packageSize = package_size;
    param.slot = 0;

    // An existing title installs into its primary slot; a new title uses slot 0.
    if (impl_->get_primary_slot != nullptr && !pkg.title_id.empty())
    {
        int32_t slot = 0;
        const int32_t slot_rc = impl_->get_primary_slot(pkg.title_id.c_str(), &slot);
        if (slot_rc == 0 && slot >= 0)
            param.slot = static_cast<uint32_t>(slot);
        else if (slot_rc != static_cast<int32_t>(0x80A3000E))
            boot_log_note("sceAppInstUtilGetPrimaryAppSlot(%s) rc=0x%08X",
                          pkg.title_id.c_str(), static_cast<unsigned>(slot_rc));
    }

    int32_t id = 0;
    int32_t register_rc = -1;

    if (impl_->register_task_by_storage != nullptr)
    {
        register_rc = impl_->register_task_by_storage(&param, &id);
        boot_log_note("sceBgftServiceIntDownloadRegisterTaskByStorageEx(%s, slot=%u) "
                      "rc=0x%08X task=%d",
                      pkg_path.c_str(), static_cast<unsigned>(param.slot),
                      static_cast<unsigned>(register_rc), id);
    }

    if (register_rc < 0 && impl_->debug_register != nullptr)
    {
        id = 0;
        register_rc = impl_->debug_register(&param.params, &id);
        boot_log_note("sceBgftServiceIntDebugDownloadRegisterPkg(%s) rc=0x%08X task=%d",
                      pkg_path.c_str(), static_cast<unsigned>(register_rc), id);
    }

    if (register_rc < 0)
    {
        char detail[96];
        std::snprintf(detail, sizeof(detail), "BGFT local install failed (0x%08X)",
                      static_cast<unsigned>(register_rc));
        error = detail;
        return false;
    }

    const int32_t start_rc = impl_->start_task(id);
    boot_log_note("sceBgftServiceIntDownloadStartTask(%d) rc=0x%08X", id,
                  static_cast<unsigned>(start_rc));
    if (start_rc < 0)
    {
        if (impl_->unregister_task != nullptr)
            impl_->unregister_task(id);

        char detail[96];
        std::snprintf(detail, sizeof(detail), "BGFT local start failed (0x%08X)",
                      static_cast<unsigned>(start_rc));
        error = detail;
        return false;
    }

    impl_->task_titles[id] = pkg.title_id;
    task_id = id;
    ORIBUS_LOG_INFO("[install] BGFT local task %d registered for %s (%s, %llu bytes)",
                    id, pkg_path.c_str(), title.c_str(),
                    static_cast<unsigned long long>(package_size));
    return true;
#endif
}

StreamProgressHint PackageInstaller::poll(int32_t task_id) const
{
    StreamProgressHint hint;

    std::lock_guard<std::mutex> guard(impl_->mutex);
    if (!impl_->available || impl_->get_progress == nullptr || task_id <= 0)
        return hint;

#if defined(ORIBUS_HOST_BUILD)
    return hint;
#else
    hint.available = true;

    BgftTaskProgressCompat progress;
    std::memset(&progress, 0, sizeof(progress));

    hint.result = impl_->get_progress(task_id, &progress);
    hint.error_result = progress.error_result;
    hint.transferred = progress.transferred_total != 0 ? progress.transferred_total
                                                       : progress.transferred;
    hint.total = progress.length_total != 0 ? progress.length_total : progress.length;
    hint.preparing_percent = progress.preparing_percent;
    hint.local_copy_percent = progress.local_copy_percent;

    // Both promotion counters are percentages; require both to reach 100 so a
    // half-finished promote is never mistaken for an installed title.
    if (hint.local_copy_percent >= 100 && hint.preparing_percent >= 100)
        hint.task_complete = true;

    // A finished BGFT task can disappear from the service; the install database
    // is then the source of truth.
    if (hint.result < 0)
    {
        const auto it = impl_->task_titles.find(task_id);
        if (it != impl_->task_titles.end() && impl_->app_exists != nullptr)
        {
            int32_t exists = 0;
            if (impl_->app_exists(it->second.c_str(), &exists) == 0 && exists != 0)
                hint.task_complete = true;
        }
    }

    return hint;
#endif
}

bool PackageInstaller::is_installed(const std::string &title_id) const
{
    if (title_id.empty())
        return false;

    std::lock_guard<std::mutex> guard(impl_->mutex);
    if (impl_->app_exists == nullptr)
        return false;

#if defined(ORIBUS_HOST_BUILD)
    return false;
#else
    int32_t exists = 0;
    if (impl_->app_exists(title_id.c_str(), &exists) != 0)
        return false;
    return exists != 0;
#endif
}

void PackageInstaller::shutdown()
{
    std::lock_guard<std::mutex> guard(impl_->mutex);
    if (!impl_->initialized)
        return;

#if !defined(ORIBUS_HOST_BUILD)
    if (impl_->term != nullptr)
        impl_->term();
    if (impl_->heap != nullptr)
    {
        std::free(impl_->heap);
        impl_->heap = nullptr;
        impl_->heap_size = 0;
    }
#endif

    impl_->available = false;
    impl_->initialized = false;
    impl_->init = nullptr;
    impl_->register_task = nullptr;
    impl_->register_task_by_storage = nullptr;
    impl_->start_task = nullptr;
    impl_->get_progress = nullptr;
    impl_->unregister_task = nullptr;
    impl_->term = nullptr;
    impl_->appinst_init = nullptr;
    impl_->app_exists = nullptr;
    impl_->get_primary_slot = nullptr;
    impl_->task_titles.clear();
}

} // namespace oribus
