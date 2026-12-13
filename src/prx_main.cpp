/* OribusDM - PS4 download manager
 * prx_main.cpp - companion GoldHEN background plugin (OribusDM.prx).
 *
 * Loaded by GoldHEN into SceShellUI, this module starts the same IdmEngine and
 * WebPasteServer (:8080) as the standalone app, on a background pthread, so a
 * download keeps running while a PS4 game is in the foreground. It deliberately
 * links no SDL2 / VideoOut / Pad code: there is no TV UI in the plugin.
 *
 * A single-instance lock (/data/pkg/.oribusdm.lock) arbitrates between this PRX
 * and the .pkg application: whichever starts second stands down instead of
 * fighting over :8080 and the .state sidecars.
 *
 * v1.0.31 hardening: the module is built with -fvisibility=hidden so none of
 * its internal C++/engine symbols can interpose on the host process, and only
 * module_start/module_stop are exported. There is NO
 * __attribute__((constructor)): calling libkernel or the filesystem from
 * .init_array during dynamic-linker relocation is what triggered CE-34878-0 on
 * OrbisOS. The host guard runs as the first statement of module_start, before
 * .init_array, sceNet, sceSsl, threads or /data/pkg; only SceShellUI/ShellUI/
 * NPXS20001 are allowed, and everything else returns 0 immediately.
 *
 * Notifications use sceSysUtilSendSystemNotificationWithText, resolved at
 * runtime from libSceSysUtil.sprx, so a firmware without that module still
 * loads the plugin (engine notifications fall back to libkernel).
 */
#include "boot_log.hpp"
#include "idm_engine.hpp"
#include "inject_log.hpp"
#include "oribus.hpp"
#include "pkg_header.hpp"
#include "prx_guard.hpp"
#include "prx_status.hpp"
#include "ps4_modules.hpp"
#include "single_instance.hpp"
#include "web_paste_server.hpp"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <new>
#include <string>

#include <pthread.h>

#include <orbis/libkernel.h>

// libSceLibcInternal/libc exposes the host program name. The prototype is kept
// local because the OpenOrbis header stubs it as a parameterless function.
extern "C" const char *getprogname(void);

using namespace oribus;

// ---------------------------------------------------------------------------
// v1.0.34 safety marker.
//
// The installer registers [default] only when the bundled PRX carries this
// marker, i.e. it has the strict prx_guard and no .init_array constructor
// (v1.0.31+). GoldHEN builds that dispatch only [default] then still load the
// plugin into NPXS20001, while the guard returns 0 immediately in ORBD00001 and
// retail games. `used` keeps the string in .rodata; the installer scans for it.
// ---------------------------------------------------------------------------
extern "C" __attribute__((used, visibility("hidden")))
const char oribusdm_safe_prx_marker[] = "ORIBUSDM_SAFE_PRX_v1.0.31+";

// ---------------------------------------------------------------------------
// Minimal PRX startup: module_start / module_stop are the exported entry
// points; _init/_fini are what the loader calls. crtlib.o is intentionally not
// linked (it defines hidden module_start/module_stop), so this file also emits
// the module parameter block and the C++ runtime's __dso_handle.
// ---------------------------------------------------------------------------
extern "C" void (*__init_array_start[])(void);
extern "C" void (*__init_array_end[])(void);

__asm__(
    ".intel_syntax noprefix \n"
    ".align 0x8 \n"
    ".section \".data.sce_module_param\" \n"
    "_sceProcessParam: \n"
    "	.quad 	0x18 \n"
    "	.quad   0x13C13F4BF \n"
    "	.quad 	0x4508101 \n"
    ".att_syntax prefix \n");

__asm__(
    ".intel_syntax noprefix \n"
    ".align 0x8 \n"
    ".data \n"
    "__dso_handle: \n"
    "	.quad 	0 \n"
    "_sceLibc: \n"
    "	.quad 	0 \n"
    ".att_syntax prefix \n");

namespace {

constexpr uint16_t kPluginWebPort = 8080;
constexpr uint64_t kPluginStartTimeoutMs = 5000;

using SysUtilNotifyFn = int32_t (*)(int32_t type, const char *message);

SysUtilNotifyFn g_sysutil_notify = nullptr;
bool g_crt_initialized = false;
std::atomic<bool> g_module_started{false};

// v1.0.31: the decoded host verdict, stored as plain .bss data. It is written
// once at the top of module_start, before .init_array or any runtime C++ state.
PrxEarlyGuardState g_host_guard = {};

void plugin_notify(const char *message)
{
    if (g_sysutil_notify != nullptr && message != nullptr)
        g_sysutil_notify(0, message);
}

// Read the host identity without trusting any single source:
//   - getprogname() identifies the loaded program when libc knows it;
//   - /app0/sce_sys/param.sfo TITLE_ID identifies the app mounted as app0.
// SceShellUI runs as NPXS20001; ORBD00001 means the .pkg app; CUSA/PPSA means a
// game. v1.0.31 is a strict allow-list: a load whose name is not SceShellUI/
// ShellUI and whose title is not NPXS20001 is refused, so a missing title can
// never accidentally authorise the plugin in an unknown process.
PrxHostIdentity read_host_identity()
{
    PrxHostIdentity identity;

    const char *process_name = getprogname();
    if (process_name != nullptr)
        identity.process_name = process_name;

    FILE *file = fopen("/app0/sce_sys/param.sfo", "rb");
    if (file != nullptr)
    {
        uint8_t data[4096];
        const size_t length = fread(data, 1, sizeof(data), file);
        fclose(file);

        PkgSfoInfo sfo;
        if (parse_sfo_window(data, length, sfo))
            identity.title_id = sfo.title_id;
    }

    return identity;
}

// Run the strict host check once and cache the verdict in POD state. No boot
// log, no /data write, no libkernel call: just getprogname() and the app0
// param.sfo read that the check itself needs.
bool evaluate_host_guard_once()
{
    if (prx_guard_state_evaluated(g_host_guard))
        return prx_guard_state_allows(g_host_guard);

    const PrxHostIdentity identity = read_host_identity();
    const PrxHostVerdict verdict = classify_prx_host(identity);
    prx_guard_state_record(g_host_guard, identity, verdict);
    return verdict == PrxHostVerdict::AllowShellUI;
}

// Flush-on-write checkpoint, used only after the guard approved the host.
void prx_breadcrumb(const char *stage, bool ok, int error_code, const std::string &detail)
{
    InjectBreadcrumb crumb;
    crumb.stage = stage;
    crumb.ok = ok;
    crumb.error_code = error_code;
    crumb.detail = detail;
    inject_log_append(kInjectLogPath, crumb);
}

// Single overwrite-only diagnostic line consumed by the .pkg app's TV HUD.
void write_prx_status(const PrxHostIdentity &identity, PrxHostVerdict verdict,
                      bool server_running)
{
    PrxStatusInfo info;
    info.version = kAppVersion;
    info.process_name = identity.process_name;
    info.title_id = identity.title_id;
    info.verdict = prx_host_verdict_token(verdict);
    info.pid = static_cast<int>(getpid());
    info.server_running = server_running;

    // A second load (e.g. both ShellUI section spellings) or a stray game/app
    // injection must not overwrite a live ShellUI status with "not-started".
    if (!server_running)
    {
        std::string existing_text;
        PrxStatusInfo existing;
        if (read_text_file(kPrxStatusPath, existing_text) &&
            parse_prx_status_line(existing_text, existing) &&
            existing.server_running && existing.pid == static_cast<int>(getpid()))
        {
            boot_log_note("keeping the live PRX status line; not overwriting");
            return;
        }
    }

    const std::string line = format_prx_status_line(info);
    if (!write_prx_status_line(kPrxStatusPath, info))
        boot_log_note("could not write %s", kPrxStatusPath);
    boot_log_note("prx status: %s", line.c_str());
}

bool resolve_sysutil_notification()
{
    static const char *const kCandidates[] = {
        "libSceSysUtil.sprx",
        "/system/common/lib/libSceSysUtil.sprx",
        "/system/priv/lib/libSceSysUtil.sprx",
    };

    std::string resolved_name;
    std::string error;
    const int32_t handle =
        load_system_module(kCandidates, sizeof(kCandidates) / sizeof(kCandidates[0]),
                           "SysUtil", 0, resolved_name, error);
    if (handle <= 0)
    {
        boot_log_note("libSceSysUtil unavailable (%s); using libkernel notifications",
                      error.empty() ? "not found" : error.c_str());
        return false;
    }

    void *symbol = module_symbol(handle, "sceSysUtilSendSystemNotificationWithText");
    if (symbol == nullptr)
    {
        boot_log_note("sceSysUtilSendSystemNotificationWithText not exported by %s",
                      resolved_name.c_str());
        return false;
    }

    g_sysutil_notify = reinterpret_cast<SysUtilNotifyFn>(symbol);
    set_notify_handler(&plugin_notify);
    boot_log_note("notifications via %s!sceSysUtilSendSystemNotificationWithText",
                  resolved_name.c_str());
    return true;
}

struct PluginRuntime
{
    IdmEngine engine;
    WebPasteServer web;
    SingleInstanceLock lock;
    pthread_t thread{};
    bool thread_started = false;
    std::atomic<bool> running{false};
    std::atomic<bool> ready{false};
    std::atomic<bool> failed{false};
};

PluginRuntime *g_runtime = nullptr;

void *plugin_thread(void *argument)
{
    PluginRuntime *runtime = static_cast<PluginRuntime *>(argument);

    try
    {
        runtime->engine.set_auto_extract(false);

        // v1.0.26: install hook is ready before the engine can complete a job.
        runtime->engine.set_package_install_hook([runtime](const JobInfo &job) {
            SavedInstallResult result;
            return runtime->web.install_saved_package(job.path, result);
        });

        if (!runtime->engine.start(kDataDir))
        {
            boot_log_note("plugin engine failed to start");
            runtime->failed.store(true);
            return nullptr;
        }

        if (!runtime->web.start(kPluginWebPort, runtime->engine))
        {
            boot_log_note("plugin web server failed: %s", runtime->web.last_error().c_str());
            runtime->engine.stop();
            runtime->failed.store(true);
            return nullptr;
        }

        // The app may have reclaimed a lock it judged stale while this thread
        // was still binding. Never keep a second engine alive in that case.
        if (!runtime->lock.still_owned())
        {
            boot_log_note("plugin lost the instance lock while starting; standing down");
            runtime->web.stop();
            runtime->engine.stop();
            runtime->failed.store(true);
            return nullptr;
        }

        runtime->ready.store(true);
        boot_log_note("plugin serving :%u in the background",
                      static_cast<unsigned>(kPluginWebPort));
        ORIBUS_LOG_INFO("background plugin serving :%u", static_cast<unsigned>(kPluginWebPort));

        notify("OribusDM background plugin ready");
    }
    catch (...)
    {
        boot_log_note("plugin thread threw");
        runtime->failed.store(true);
        return nullptr;
    }

    while (runtime->running.load())
        sceKernelUsleep(250 * 1000);

    runtime->web.stop();
    runtime->engine.stop();
    runtime->ready.store(false);
    return nullptr;
}

bool start_runtime()
{
    if (g_runtime != nullptr)
        return true;

    PluginRuntime *runtime = new (std::nothrow) PluginRuntime();
    if (runtime == nullptr)
    {
        boot_log_note("plugin runtime allocation failed");
        return false;
    }

    // Lock synchronously: if the .pkg app is already running we must not even
    // create an engine, let alone open a second listener.
    std::string lock_error;
    if (!runtime->lock.acquire(kInstanceLockPath, "plugin", &lock_error))
    {
        boot_log_note("plugin not starting: %s", lock_error.c_str());
        delete runtime;
        return false;
    }

    runtime->running.store(true);

    pthread_attr_t attributes;
    bool have_attributes = (pthread_attr_init(&attributes) == 0);
    if (have_attributes)
    {
        pthread_attr_setstacksize(&attributes, 2 * 1024 * 1024);
        pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_JOINABLE);
    }

    const int rc = pthread_create(&runtime->thread, have_attributes ? &attributes : nullptr,
                                  &plugin_thread, runtime);
    if (have_attributes)
        pthread_attr_destroy(&attributes);

    if (rc != 0)
    {
        boot_log_note("plugin pthread_create failed (%d)", rc);
        runtime->running.store(false);
        runtime->lock.release();
        delete runtime;
        return false;
    }

    runtime->thread_started = true;
    g_runtime = runtime;

    // Keep module_start from returning before :8080 is usable, so opening the
    // .pkg immediately after boot always sees the plugin and enters client
    // mode instead of starting a competing engine.
    const uint64_t deadline = now_ms() + kPluginStartTimeoutMs;
    while (!runtime->ready.load() && !runtime->failed.load() && now_ms() < deadline)
        sceKernelUsleep(20 * 1000);

    if (!runtime->ready.load())
    {
        boot_log_note("plugin did not become ready within %llu ms",
                      static_cast<unsigned long long>(kPluginStartTimeoutMs));
        runtime->running.store(false);
        pthread_join(runtime->thread, nullptr);
        runtime->thread_started = false;
        runtime->lock.release();
        g_runtime = nullptr;
        delete runtime;
        return false;
    }

    return true;
}

void stop_runtime()
{
    if (g_runtime == nullptr)
        return;

    PluginRuntime *runtime = g_runtime;
    g_runtime = nullptr;

    runtime->running.store(false);
    if (runtime->thread_started)
    {
        pthread_join(runtime->thread, nullptr);
        runtime->thread_started = false;
    }

    runtime->web.stop();
    runtime->engine.stop();
    runtime->lock.release();
    delete runtime;

    notify("OribusDM background plugin stopped");
}

} // namespace

extern "C" {

__attribute__((visibility("default"))) int32_t module_start(size_t argc, const void *argv)
{
    (void)argc;
    (void)argv;

    // A loader may call _init and the exported module_start in the same load.
    // This atomic is the single authoritative gate: the second call returns
    // before touching CRT state, the lock, or the network stack.
    if (g_module_started.exchange(true))
        return 0;

    // -----------------------------------------------------------------------
    // v1.0.31: the strict host guard is the FIRST thing that runs.
    //
    // No __attribute__((constructor)), no .init_array entry, no sceNet/sceSsl,
    // no threads and no /data/pkg access happen before this decision. A load in
    // ORBD00001 or a retail game (CUSA*/PPSA*) returns 0 right here, which is
    // the fix for the CE-34878-0 crashes caused by [default]/[global]
    // injection.
    // -----------------------------------------------------------------------
    if (!evaluate_host_guard_once())
        return 0;

    const PrxHostIdentity host_identity = prx_guard_state_identity(g_host_guard);

    // v1.0.33: share the application log so every injection breadcrumb this
    // module writes is also visible under "View" on oribusdm.log.
    log_init();

    prx_breadcrumb(kInjectStagePrxEnter, true, 0,
                   "pid=" + std::to_string(static_cast<long>(getpid())));

    // .init_array entry points are executed here because crtlib.o (which does
    // this for eboot.bin) is not linked into the PRX. They are ordinary C++
    // static constructors, executed from module_start, never from the dynamic
    // linker's relocation path.
    if (!g_crt_initialized)
    {
        g_crt_initialized = true;
        for (void (**entry)(void) = __init_array_start; entry != __init_array_end; ++entry)
            (*entry)();
    }
    prx_breadcrumb(kInjectStagePrxInit, true, 0, "init_array complete");

    boot_log_open();
    boot_log_note("OribusDM.prx module_start (v%s)", kAppVersion);
    boot_log_note("host guard: process='%s' title='%s' -> %s",
                  host_identity.process_name.c_str(), host_identity.title_id.c_str(),
                  prx_host_verdict_text(PrxHostVerdict::AllowShellUI));

    // Belt and braces: an unevaluated state never authorises the runtime.
    if (!prx_guard_permits_runtime(g_host_guard))
    {
        prx_breadcrumb(kInjectStagePrxRuntime, false, 0, "guard did not authorise runtime");
        return 0;
    }

    resolve_sysutil_notification();

    // Heap-allocated lazily only after the guard approved the host process.
    const bool server_started = start_runtime();
    prx_breadcrumb(kInjectStagePrxRuntime, server_started,
                   server_started ? 0 : 1,
                   server_started ? ":8080 serving" : "engine/web failed to start");
    write_prx_status(host_identity, PrxHostVerdict::AllowShellUI, server_started);

    if (!server_started)
    {
        boot_log_note("plugin runtime did not start; module idle");
        return 0;
    }

    boot_log_note("OribusDM.prx module_start complete");
    return 0;
}

__attribute__((visibility("default"))) int32_t module_stop(size_t argc, const void *argv)
{
    (void)argc;
    (void)argv;

    // A rejected host never opened the boot log or /data, so it stays silent
    // on the way out too.
    if (prx_guard_permits_runtime(g_host_guard))
        boot_log_note("OribusDM.prx module_stop");

    stop_runtime();
    set_notify_handler(nullptr);
    boot_log_close();
    g_module_started.store(false);
    return 0;
}

// _init/_fini stay hidden (the build uses -fvisibility=hidden) so the host's own
// DT_INIT/DT_FINI symbols can never be interposed by this module. The ELF entry
// point still resolves to _init through the linker script.
__attribute__((used)) int32_t _init(size_t argc, const void *argv)
{
    return module_start(argc, argv);
}

__attribute__((used)) int32_t _fini(size_t argc, const void *argv)
{
    return module_stop(argc, argv);
}

} // extern "C"
