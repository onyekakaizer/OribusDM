/* OribusDM - PS4 download manager
 * main.cpp - console dashboard, controller input and on-screen URL entry.
 */
#include "archive_extractor.hpp"
#include "boot_log.hpp"
#include "clear_confirmation.hpp"
#include "file_manager.hpp"
#include "fresh_link.hpp"
#include "http_client.hpp"
#include "idm_engine.hpp"
#include "job_locks.hpp"
#include "oribus.hpp"
#include "plugin_installer.hpp"
#include "prx_status.hpp"
#include "shellui_injector.hpp"
#include "single_instance.hpp"
#include "storage_display.hpp"
#include "system_service.hpp"
#include "tv_client.hpp"
#include "ui.hpp"
#include "web_paste_server.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cxxabi.h>
#include <exception>
#include <new>
#include <string>
#include <typeinfo>
#include <vector>

#include <orbis/ImeDialog.h>
#include <orbis/Pad.h>
#include <orbis/SystemService.h>
#include <orbis/Sysmodule.h>
#include <orbis/UserService.h>
#include <orbis/libkernel.h>

using namespace oribus;

namespace {

// Demangle an Itanium ABI type name, falling back to the raw name.
std::string pretty_type_name(const char *mangled)
{
    if (mangled == nullptr)
        return "unknown";

    int status = 0;
    char *demangled = abi::__cxa_demangle(mangled, nullptr, nullptr, &status);
    if (status == 0 && demangled != nullptr)
    {
        std::string result(demangled);
        free(demangled);
        return result;
    }

    if (demangled != nullptr)
        free(demangled);

    return mangled;
}

// ---------------------------------------------------------------------------
// Layout constants (1080p)
// ---------------------------------------------------------------------------
constexpr int kHeaderHeight = 120;
constexpr int kFooterHeight = 100;
constexpr int kMargin = 40;
constexpr int kLeftX = kMargin;
constexpr int kLeftW = 1160;
constexpr int kRightX = kLeftX + kLeftW + 40;
constexpr int kRightW = 1920 - kRightX - kMargin;
constexpr int kPanelY = kHeaderHeight + 20;
constexpr int kPanelH = 1080 - kFooterHeight - kPanelY - 20;
constexpr int kRowH = 90;
constexpr int kMaxVisibleRows = 8;

// The 8x8 console font is ASCII-only, so the web UI's em dash becomes " - ".
constexpr const char *kLinkExpiredConsole =
    "Link expired - refresh URL to resume (progress saved; Refresh Link on your PC or phone)";

// Live token expiry while streams are still draining: the job stays Downloading
// for a grace window, so the TV must point at the :8080 hot-refresh field.
constexpr const char *kLinkRefreshActiveHint =
    "Token expired (%d streams active) - paste fresh link on :8080 to keep full speed";

constexpr uint16_t kWebPort = 8080;

// ---------------------------------------------------------------------------
// Input state
// ---------------------------------------------------------------------------
enum class InputMode
{
    Dashboard = 0,
    Keyboard
};

struct KeyRow
{
    std::vector<std::string> keys;
};

const std::vector<KeyRow> &keyboard_layout()
{
    static const std::vector<KeyRow> rows = {
        {{"1", "2", "3", "4", "5", "6", "7", "8", "9", "0", "-", "."}},
        {{"q", "w", "e", "r", "t", "y", "u", "i", "o", "p", ":", "/"}},
        {{"a", "s", "d", "f", "g", "h", "j", "k", "l", "_", "?", "="}},
        {{"z", "x", "c", "v", "b", "n", "m", "&", "%", "#", "~", "+"}},
        {{"SPACE", "BACK", "CLEAR", "HTTPS://", "DONE"}},
    };
    return rows;
}

wchar_t g_ime_buffer[1024];

// libSceImeDialog is an optional system library. Linking its stub makes the
// loader resolve the import before main() runs, which fails the whole eboot on
// consoles where the module is not resident (CE-34878-0). Instead we load the
// module at runtime and resolve the four entry points through dlsym; if any of
// that fails the built-in keyboard is used and nothing else is affected.
using ImeInitFn = int32_t (*)(const OrbisImeDialogSetting *, OrbisImeSettingsExtended *);
using ImeStatusFn = OrbisDialogStatus (*)();
using ImeGetResultFn = int32_t (*)(OrbisDialogResult *);
using ImeTermFn = int32_t (*)();

struct ImeApi
{
    ImeInitFn init = nullptr;
    ImeStatusFn status = nullptr;
    ImeGetResultFn get_result = nullptr;
    ImeTermFn term = nullptr;

    bool ready() const { return init != nullptr && status != nullptr && get_result != nullptr && term != nullptr; }
};

ImeApi g_ime;

template <typename T>
bool resolve_symbol(int32_t handle, const char *name, T &target)
{
    void *symbol = nullptr;
    if (sceKernelDlsym(handle, name, &symbol) < 0 || symbol == nullptr)
        return false;
    target = reinterpret_cast<T>(symbol);
    return true;
}

bool load_ime_api()
{
    if (g_ime.ready())
        return true;

    // Make the library resident through the sysmodule table first.
    const int32_t module_rc = static_cast<int32_t>(sceSysmoduleLoadModule(ORBIS_SYSMODULE_IME_DIALOG));
    boot_log_step("sceSysmoduleLoadModule(IME_DIALOG)", module_rc);

    static const char *const kCandidates[] = {
        "libSceImeDialog.sprx",
        "/system/common/lib/libSceImeDialog.sprx",
        "/system/priv/lib/libSceImeDialog.sprx",
    };

    int32_t handle = -1;
    for (const char *candidate : kCandidates)
    {
        const uint32_t loaded = sceKernelLoadStartModule(candidate, 0, nullptr, 0, nullptr, nullptr);
        handle = static_cast<int32_t>(loaded);
        boot_log_note("sceKernelLoadStartModule(%s) rc=0x%08X", candidate,
                      static_cast<unsigned>(loaded));
        if (handle >= 0)
            break;
    }

    if (handle < 0)
        return false;

    const bool resolved = resolve_symbol(handle, "sceImeDialogInit", g_ime.init) &&
                          resolve_symbol(handle, "sceImeDialogGetStatus", g_ime.status) &&
                          resolve_symbol(handle, "sceImeDialogGetResult", g_ime.get_result) &&
                          resolve_symbol(handle, "sceImeDialogTerm", g_ime.term);

    if (!resolved)
        boot_log_note("IME entry points unresolved; built-in keyboard only");

    return resolved;
}

class Application
{
public:
    bool initialise();
    int run();
    void run_failure_screen();

private:
    // Setup helpers.
    void refresh_pad();

    // Input.
    void handle_input(uint32_t buttons);
    void handle_dashboard_input(uint32_t buttons);
    void handle_keyboard_input(uint32_t buttons);
    bool start_ime();
    void poll_ime();

    // Actions.
    void toggle_pause_selected();
    void cancel_selected();
    void extract_selected();
    void open_url_entry();
    void open_hot_refresh_entry(const JobInfo &job);
    void submit_url();
    void submit_hot_refresh(const std::string &url, uint64_t job_id);
    void submit_typed_url();
    void install_background_plugin_action();
    void refresh_plugin_status_from_log(bool force = false);
    void try_shellui_injection(bool force = false);

    // Background-plugin client mode / fallback.
    bool probe_background_plugin();
    void poll_client_status();
    bool start_standalone_engine();
    void fallback_to_standalone();

    bool post_tv_action(TvAction action, uint64_t job_id, const std::string &value,
                        std::string &error);

    // Snapshot helpers so the same rendering works in both modes.
    std::string current_target() const;
    bool current_auto_extract() const;
    int current_active_count() const;
    int current_queued_count() const;
    int current_finished_count() const;
    double current_total_speed() const;
    std::string web_display_url() const;

    // Rendering.
    void render();
    void render_header();
    void render_jobs();
    void render_side_panel();
    void render_footer();
    void render_keyboard();
    void render_clear_confirm();
    void render_job_row(int index, const JobInfo &job, int x, int y, int width, int height);
    void render_stat_line(int x, int y, const std::string &label, const std::string &value);
    void render_boot_error();
    void render_warning_banner(int y);

    // System service plumbing.
    void reveal_dashboard();
    void poll_system_service();

    // Saved-file browser.
    void handle_files_input(uint32_t pressed);
    void refresh_files(bool force);
    void delete_selected_file();
    void render_files();

    Ui ui_;
    IdmEngine engine_;
    WebPasteServer web_;

    int pad_handle_ = -1;
    int user_id_ = -1;
    uint32_t pad_buttons_ = 0;
    uint32_t pad_previous_ = 0;
    uint64_t pad_last_probe_ = 0;

    std::vector<JobInfo> jobs_;
    uint64_t jobs_refresh_at_ = 0;
    int selected_ = 0;
    int scroll_ = 0;

    bool use_usb_ = false;
    bool web_running_ = false;
    bool net_ready_ = false;
    bool ime_ready_ = false;
    std::string web_error_;
    std::string activity_cache_;
    uint64_t activity_refresh_at_ = 0;

    // v1.0.25: background GoldHEN plugin.
    bool client_mode_ = false;
    bool instance_ready_ = false;
    bool plugin_installed_ = false;
    bool plugin_reboot_required_ = false;
    std::string plugin_status_;
    std::string plugin_hud_text_;
    PrxStatusInfo prx_status_;
    bool prx_status_known_ = false;
    uint64_t prx_status_at_ = 0;
    // v1.0.31 live SceShellUI injection (no reboot, no [default]/[global]).
    bool inject_attempted_ = false;
    ShelluiInjectionResult inject_result_;
    SingleInstanceLock instance_lock_;
    TvHttpClient tv_client_;
    TvStatus tv_status_;
    uint64_t tv_status_at_ = 0;
    int tv_failures_ = 0;
    std::string client_target_ = kDataDir;

    enum class MainView
    {
        Downloads = 0,
        Files
    };

    MainView view_ = MainView::Downloads;
    FileListing files_;
    uint64_t files_refresh_at_ = 0;
    int file_selected_ = 0;
    std::string confirm_file_delete_;
    uint64_t confirm_file_until_ = 0;
    uint64_t confirm_job_delete_ = 0;
    uint64_t confirm_job_until_ = 0;
    ClearConfirmState clear_confirm_;

    InputMode mode_ = InputMode::Dashboard;
    // v1.0.25: the built-in keyboard is reused for a fresh signed link.
    enum class KeyboardPurpose
    {
        AddUrl = 0,
        HotRefresh
    };

    KeyboardPurpose keyboard_purpose_ = KeyboardPurpose::AddUrl;
    uint64_t hot_refresh_job_id_ = 0;
    std::string typed_url_;
    int key_row_ = 0;
    int key_column_ = 0;

    bool ime_active_ = false;
    uint64_t ime_started_at_ = 0;
    bool first_frame_done_ = false;
    uint64_t frame_index_ = 0;
    uint64_t frame_exceptions_ = 0;

    bool splash_hidden_ = false;
    int splash_attempts_ = 0;
    uint64_t splash_retry_at_ = 0;
    uint64_t last_system_poll_ = 0;
    uint64_t last_service_ping_ = 0;
    uint64_t system_events_seen_ = 0;
    bool service_ping_logged_ = false;

    uint64_t started_at_ = 0;
    std::string status_message_;
    uint64_t status_until_ = 0;
};

// ---------------------------------------------------------------------------
// Setup
// ---------------------------------------------------------------------------
bool Application::initialise()
{
    boot_log_note("initialise() begin");

    // Secondary log (also used by the activity panel); failures here are fine.
    log_init();
    boot_log_note("log_init done (%s)", kLogPath);

    // -----------------------------------------------------------------------
    // 1. Video output first: it is the only fatal dependency, and bringing it
    //    up before the network means the user always gets a visible explanation
    //    instead of a black screen if something later fails or stalls.
    // -----------------------------------------------------------------------
    boot_log_note("video output");
    if (!ui_.init())
    {
        boot_log_note("VIDEO INIT FAILED, cannot run the dashboard");
        notify("OribusDM: video initialisation failed");
        return false;
    }
    boot_log_note("video output ready");

    // -----------------------------------------------------------------------
    // 2. Controller stack. Every call is optional: the dashboard still runs
    //    (and the web UI still works) without a pad.
    // -----------------------------------------------------------------------
    boot_log_note("controller stack");

    OrbisUserServiceInitializeParams service_params;
    memset(&service_params, 0, sizeof(service_params));
    service_params.priority = ORBIS_KERNEL_PRIO_FIFO_LOWEST;

    int32_t rc = sceUserServiceInitialize(&service_params);
    boot_log_step("sceUserServiceInitialize", rc);

    int initial_user = -1;
    if (rc >= 0)
    {
        rc = sceUserServiceGetInitialUser(&initial_user);
        boot_log_step("sceUserServiceGetInitialUser", rc);
    }
    else
    {
        boot_log_note("skipping sceUserServiceGetInitialUser (library not initialised)");
    }
    user_id_ = (rc >= 0 && initial_user >= 0) ? initial_user : -1;
    boot_log_note("initial user id = %d", user_id_);

    rc = scePadInit();
    boot_log_step("scePadInit", rc);

    if (rc >= 0)
    {
        const int open_user = user_id_ >= 0 ? user_id_ : 1;
        pad_handle_ = scePadOpen(open_user, ORBIS_PAD_PORT_TYPE_STANDARD, 0, 0);
        boot_log_step("scePadOpen", pad_handle_);
        if (pad_handle_ < 0)
            pad_handle_ = -1;
    }

    // -----------------------------------------------------------------------
    // 2b. System service: must be resident before the splash can be dismissed
    //     or the event queue drained (see src/system_service.cpp).
    // -----------------------------------------------------------------------
    boot_log_note("system service");
    boot_log_note("system service module -> %d", system_service_ready() ? 1 : 0);

    // -----------------------------------------------------------------------
    // 3. Network stack (libSceNet -> pool -> libSceSsl -> libSceHttp), with the
    //    sysmodules loaded first. Non-fatal: downloads are disabled and the
    //    dashboard explains why.
    // -----------------------------------------------------------------------
    boot_log_note("network stack");
    net_ready_ = HttpClient::init();
    boot_log_note("HttpClient::init -> %d", net_ready_ ? 1 : 0);

    // -----------------------------------------------------------------------
    // 4. Background plugin: install/update first, then decide whether the TV
    //    HUD is a thin client of that already-running plugin or runs its own
    //    engine. Never start a second engine/listener when the plugin is up.
    // -----------------------------------------------------------------------
    boot_log_note("background plugin install");
    const PluginInstallResult plugin_install = install_background_plugin();
    plugin_installed_ = plugin_install.ok;
    plugin_reboot_required_ = plugin_install.copied;
    plugin_status_ = background_plugin_status_text(false, plugin_installed_,
                                                   plugin_reboot_required_);
    boot_log_note("plugin install -> ok=%d copied=%d up_to_date=%d (%s)",
                  plugin_install.ok ? 1 : 0, plugin_install.copied ? 1 : 0,
                  plugin_install.up_to_date ? 1 : 0, plugin_install.detail.c_str());

    boot_log_note("background plugin probe");
    tv_client_.configure(kTvClientHost, kWebPort);
    client_mode_ = probe_background_plugin();

    // v1.0.31: the PRX is no longer injected into games/ORBD00001 by GoldHEN.
    // If :8080 is not already live, load it into the running SceShellUI right
    // now; success means the home screen and every game keep :8080 with no
    // reboot, and this app becomes a thin client.
    if (!client_mode_)
        try_shellui_injection();

    bool engine_ok = false;
    if (client_mode_)
    {
        // The plugin owns the engine, the :8080 listener and the .state files.
        plugin_status_ = background_plugin_status_text(true, plugin_installed_,
                                                       plugin_reboot_required_);
        web_running_ = true;
        web_error_.clear();
        poll_client_status();
        boot_log_note("background plugin is serving :8080 - TV HUD client mode");
    }
    else
    {
        engine_ok = start_standalone_engine();
    }
    (void)engine_ok;

    refresh_plugin_status_from_log(true);

    boot_log_note("WebPasteServer::start -> %d (%s)", web_running_ ? 1 : 0,
                  web_running_ ? "listening" : (web_error_.empty() ? "skipped" : web_error_.c_str()));

    // -----------------------------------------------------------------------
    // 5. Optional system keyboard: loaded lazily on first use so it can never
    //    affect startup stability.
    // -----------------------------------------------------------------------
    boot_log_note("system keyboard deferred until first use");

    started_at_ = now_ms();
    if (client_mode_ && inject_result_.ok)
        status_message_ = "Background plugin injected into SceShellUI (PID " +
                          std::to_string(inject_result_.pid) +
                          ") - :8080 live, no reboot needed.";
    else if (client_mode_)
        status_message_ = "Background plugin active - the TV is now a live client of :8080.";
    else if (!instance_ready_)
        status_message_ = "Another OribusDM instance holds the engine lock - downloads are read-only here.";
    else
        status_message_ = "Ready. Paste links from your PC or phone, or press OPTIONS to type a URL.";
    status_until_ = started_at_ + 7000;

    activity_cache_ = boot_log_tail(4);
    activity_refresh_at_ = started_at_;

    const std::string failures = boot_log_failures();
    boot_log_note("initialise() complete (non-fatal failures: %s)",
                  failures.empty() ? "none" : failures.c_str());

    refresh_pad();
    return true;
}

// ---------------------------------------------------------------------------
// Background plugin: detection, client mode and fallback
// ---------------------------------------------------------------------------
bool Application::probe_background_plugin()
{
    const TvHttpResponse response = tv_client_.get("/api/health", 700);
    if (!response.ok)
        return false;
    return response.body.find("\"app\":\"OribusDM\"") != std::string::npos ||
           response.body.find("OribusDM") != std::string::npos;
}

bool Application::start_standalone_engine()
{
    if (client_mode_)
        return true;

    if (!instance_ready_)
    {
        std::string lock_error;
        instance_ready_ = instance_lock_.acquire(kInstanceLockPath, "app", &lock_error);

        if (!instance_ready_)
        {
            // The plugin may be between acquiring its lock and binding :8080.
            // Give it a short grace window before declaring this launch
            // read-only.
            for (int attempt = 0; attempt < 16; ++attempt)
            {
                if (probe_background_plugin())
                {
                    client_mode_ = true;
                    web_running_ = true;
                    web_error_.clear();
                    plugin_status_ = background_plugin_status_text(true, plugin_installed_,
                                                                   plugin_reboot_required_);
                    boot_log_note("standalone start backed off: background plugin answered :8080");
                    return true;
                }
                usleep(150 * 1000);
            }

            // A PRX runs inside SceShellUI, whose PID survives a plugin unload:
            // PID liveness alone would wedge the app forever. If the lock says
            // "plugin" and :8080 never answered, reclaim it for a local engine.
            if (SingleInstanceLock::break_lock(kInstanceLockPath, "plugin"))
            {
                boot_log_note("reclaimed a stale plugin instance lock");
                instance_ready_ =
                    instance_lock_.acquire(kInstanceLockPath, "app", &lock_error);
            }

            if (!instance_ready_)
            {
                web_error_ = lock_error.empty() ? "instance lock unavailable" : lock_error;
                boot_log_note("standalone engine skipped: %s", web_error_.c_str());
                plugin_status_ = background_plugin_status_text(false, plugin_installed_,
                                                               plugin_reboot_required_);
                return false;
            }
        }

        boot_log_note("download engine (standalone)");
        engine_.set_auto_extract(true);

        // Set the Auto-Install hook before the engine can complete anything;
        // the installer is owned by the web server object, which already exists.
        engine_.set_package_install_hook([this](const JobInfo &job) {
            SavedInstallResult result;
            return web_.install_saved_package(job.path, result);
        });
    }

    const bool engine_ok = engine_.start(kDataDir);
    boot_log_note("IdmEngine::start -> %d", engine_ok ? 1 : 0);

    boot_log_note("paste server");
    web_running_ = engine_ok && web_.start(kWebPort, engine_);
    if (!web_running_)
        web_error_ = web_.last_error();

    plugin_status_ = background_plugin_status_text(false, plugin_installed_,
                                                   plugin_reboot_required_);
    return engine_ok;
}

void Application::poll_client_status()
{
    if (!client_mode_)
        return;

    const uint64_t now = now_ms();
    if (now - tv_status_at_ < 400)
        return;
    tv_status_at_ = now;

    const TvHttpResponse response = tv_client_.get("/api/status", 900);
    TvStatus status;
    std::string error;
    if (response.ok && parse_tv_status(response.body, status, &error))
    {
        tv_status_ = status;
        tv_failures_ = 0;

        const std::vector<JobInfo> jobs = tv_jobs_to_job_info(status);
        jobs_ = jobs;
        if (!status.target.empty())
            client_target_ = status.target;

        if (selected_ >= static_cast<int>(jobs_.size()))
            selected_ = jobs_.empty() ? 0 : static_cast<int>(jobs_.size()) - 1;
        return;
    }

    ++tv_failures_;
    boot_log_note("client-mode status poll failed (%d): %s", tv_failures_,
                  error.empty() ? (response.error.empty() ? "no response" : response.error.c_str())
                                : error.c_str());

    if (tv_failures_ >= 6)
    {
        tv_failures_ = 0;
        fallback_to_standalone();
    }
}

void Application::fallback_to_standalone()
{
    if (!client_mode_)
        return;

    boot_log_note("background plugin stopped answering - falling back to local engine");

    // Leave client mode for the duration of the attempt; start_standalone_engine
    // re-enters it if the plugin answers during the grace window.
    client_mode_ = false;

    if (start_standalone_engine())
    {
        if (client_mode_)
        {
            // The plugin answered during the grace window; stay a thin client.
            status_message_ = "Background plugin is responding again - staying in client mode.";
        }
        else
        {
            plugin_status_ = background_plugin_status_text(false, plugin_installed_,
                                                           plugin_reboot_required_);
            status_message_ = "Background plugin stopped - local download engine started.";
        }
    }
    else
    {
        // Keep polling the plugin; it may still be shutting down.
        client_mode_ = true;
        status_message_ = "Background plugin stopped and the local engine could not start.";
    }
    status_until_ = now_ms() + 8000;
}

bool Application::post_tv_action(TvAction action, uint64_t job_id, const std::string &value,
                                 std::string &error)
{
    const TvHttpResponse response =
        tv_client_.post(tv_action_path(action), tv_action_json(action, job_id, value));
    if (!response.ok)
    {
        error = response.error.empty()
                    ? ("HTTP " + std::to_string(response.status))
                    : response.error;
        return false;
    }

    bool ok = false;
    std::string message;
    if (!parse_action_response(response.body, ok, message))
    {
        error = "invalid response from the background plugin";
        return false;
    }

    if (!ok)
    {
        error = message.empty() ? "the background plugin refused the action" : message;
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// v1.0.31: live SceShellUI injection.
//
// GoldHEN no longer loads the PRX in games or ORBD00001 (that was CE-34878-0),
// so the app starts it inside the already-running SceShellUI with ptrace. A
// successful load owns :8080 on the home screen and while a game runs, and
// survives closing the app without rebooting the console.
// ---------------------------------------------------------------------------
void Application::try_shellui_injection(bool force)
{
    if (client_mode_ && !force)
        return;
    if (inject_attempted_ && !force)
        return;
    if (!plugin_installed_)
    {
        boot_log_note("shellui injection skipped: the plugin is not installed");
        return;
    }
    if (!net_ready_)
    {
        boot_log_note("shellui injection skipped: network stack unavailable");
        return;
    }

    inject_attempted_ = true;

    const bool port_live = client_mode_ || probe_background_plugin();

    std::string lock_content;
    const bool lock_present = read_text_file(kInstanceLockPath, lock_content);
    const ShelluiLockState lock =
        parse_shellui_lock(lock_present ? lock_content : std::string());
    const bool lock_owner_alive =
        lock.pid > 0 && instance_lock_process_alive(lock.pid);

    const ShelluiInjectionPlan plan =
        plan_shellui_injection(port_live, plugin_installed_, lock, lock_owner_alive);
    if (!plan.inject)
    {
        boot_log_note("shellui injection skipped: %s", plan.reason.c_str());
        return;
    }

    // A lock left behind by a CRASHED plugin would make the freshly loaded PRX
    // stand down immediately; reclaim it first.
    if (lock.present && lock.owner_plugin && !lock_owner_alive)
    {
        if (SingleInstanceLock::break_lock(kInstanceLockPath, "plugin"))
            boot_log_note("cleared a stale plugin instance lock before injection");
    }

    boot_log_note("shellui injection: %s", plan.reason.c_str());

    ShelluiInjector injector;
    inject_result_ = injector.inject(kGoldhenPluginPath);

    if (inject_result_.ok)
    {
        // The injector only returns success after :8080 answered /api/status.
        client_mode_ = true;
        plugin_reboot_required_ = false;
        plugin_status_ = background_plugin_status_text(true, true, false);
        boot_log_note("shellui injection -> SceShellUI pid %d, :8080 live (no reboot needed)",
                      inject_result_.pid);
        notify("OribusDM background plugin active in SceShellUI (PID " +
               std::to_string(inject_result_.pid) + ")");
        poll_client_status();
        refresh_plugin_status_from_log(true);
    }
    else
    {
        boot_log_note("shellui injection failed at %s: %s", inject_result_.stage.c_str(),
                      inject_result_.error.c_str());
        notify("OribusDM: SceShellUI injection failed (" + inject_result_.stage + ")");
    }
}

void Application::install_background_plugin_action()
{
    const PluginInstallResult result = install_background_plugin();

    plugin_installed_ = result.ok;
    if (result.copied)
        plugin_reboot_required_ = true;

    plugin_status_ = background_plugin_status_text(client_mode_, plugin_installed_,
                                                   plugin_reboot_required_);

    refresh_plugin_status_from_log(true);
    status_message_ = plugin_status_;
    if (!result.detail.empty())
        status_message_ += " - " + result.detail;
    status_until_ = now_ms() + 9000;

    boot_log_note("manual plugin install -> ok=%d copied=%d (%s)", result.ok ? 1 : 0,
                  result.copied ? 1 : 0, result.detail.c_str());

    // A fresh copy normally means "reboot once"; v1.0.31 can load it into the
    // running SceShellUI instead, so R3 never requires a reboot.
    if (result.ok && result.copied)
        try_shellui_injection(true);

    notify(plugin_status_);
}

void Application::refresh_plugin_status_from_log(bool force)
{
    const uint64_t now = now_ms();
    if (!force && now - prx_status_at_ < 2000)
        return;
    prx_status_at_ = now;

    std::string text;
    if (!read_text_file(kPrxStatusPath, text) || !parse_prx_status_line(text, prx_status_))
    {
        prx_status_ = PrxStatusInfo();
        prx_status_known_ = false;
    }
    else
    {
        prx_status_known_ = true;
    }

    plugin_hud_text_ = prx_status_hud_text(client_mode_, plugin_installed_,
                                           plugin_reboot_required_, prx_status_known_,
                                           prx_status_);

    // v1.0.31: make the injection itself visible on the HUD. On success the
    // PRX's own status line carries the SceShellUI PID; before it is written,
    // the injector's verified PID is just as authoritative. On failure the last
    // flush-on-write breadcrumb becomes the diagnostic.
    if (!client_mode_ && inject_attempted_ && !inject_result_.ok &&
        !inject_result_.last_breadcrumb.empty())
    {
        plugin_hud_text_ = shellui_failure_hud_text(inject_result_.last_breadcrumb);
    }
    else if (client_mode_ && inject_result_.ok && inject_result_.pid > 0 &&
             (!prx_status_known_ || prx_status_.pid <= 0))
    {
        plugin_hud_text_ = shellui_active_hud_text(inject_result_.pid);
    }
}

std::string Application::current_target() const
{
    if (client_mode_)
        return client_target_;
    return engine_.target();
}

bool Application::current_auto_extract() const
{
    // The background plugin keeps auto-extract off to stay light while a game
    // runs; the HUD reflects what that process is actually doing.
    return client_mode_ ? false : engine_.auto_extract();
}

int Application::current_active_count() const
{
    int count = 0;
    for (const JobInfo &job : jobs_)
    {
        if (job_state_is_active(job.state))
            ++count;
    }
    return count;
}

int Application::current_queued_count() const
{
    int count = 0;
    for (const JobInfo &job : jobs_)
    {
        if (job.state == JobState::Queued)
            ++count;
    }
    return count;
}

int Application::current_finished_count() const
{
    int count = 0;
    for (const JobInfo &job : jobs_)
    {
        if (job_state_is_finished(job.state))
            ++count;
    }
    return count;
}

double Application::current_total_speed() const
{
    double total = 0.0;
    for (const JobInfo &job : jobs_)
        total += job.speed_bps;
    return total;
}

std::string Application::web_display_url() const
{
    if (!client_mode_)
        return net_ready_ ? web_.display_url() : std::string();

    const std::string ip = local_ip_address();
    return "http://" + (ip.empty() ? std::string(kTvClientHost) : ip) + ":" +
           std::to_string(static_cast<unsigned>(kWebPort));
}

void Application::refresh_pad()
{
    if (pad_handle_ < 0)
    {
        const uint64_t now = now_ms();
        if (now - pad_last_probe_ < 2000)
        {
            pad_buttons_ = 0;
            return;
        }
        pad_last_probe_ = now;

        pad_handle_ = scePadOpen(user_id_ < 0 ? 1 : user_id_, ORBIS_PAD_PORT_TYPE_STANDARD, 0, nullptr);
        if (pad_handle_ < 0)
        {
            pad_buttons_ = 0;
            return;
        }
        ORIBUS_LOG_INFO("controller reconnected (handle %d)", pad_handle_);
    }

    OrbisPadData data;
    memset(&data, 0, sizeof(data));
    if (scePadReadState(pad_handle_, &data) < 0)
    {
        pad_buttons_ = 0;
        return;
    }

    pad_buttons_ = data.buttons;
}

// ---------------------------------------------------------------------------
// Url entry
// ---------------------------------------------------------------------------
bool Application::start_ime()
{
    // Resolve the library lazily; if it is not usable the caller silently falls
    // back to the built-in keyboard instead of touching an unloaded module.
    if (!ime_ready_)
        ime_ready_ = load_ime_api();

    if (!ime_ready_ || !g_ime.ready())
    {
        boot_log_note("system keyboard requested but unavailable");
        return false;
    }

    memset(g_ime_buffer, 0, sizeof(g_ime_buffer));
    if (!typed_url_.empty())
    {
        size_t index = 0;
        for (char ch : typed_url_)
        {
            if (index + 1 >= sizeof(g_ime_buffer) / sizeof(g_ime_buffer[0]))
                break;
            g_ime_buffer[index++] = static_cast<wchar_t>(static_cast<unsigned char>(ch));
        }
    }

    OrbisImeDialogSetting setting;
    memset(&setting, 0, sizeof(setting));
    setting.userId = static_cast<uint32_t>(user_id_ < 0 ? 0 : user_id_);
    setting.type = ORBIS_TYPE_TYPE_URL;
    setting.supportedLanguages = 0;
    setting.enterLabel = ORBIS_BUTTON_LABEL_GO;
    setting.inputMethod = ORBIS__DEFAULT;
    setting.option = 0;
    setting.maxTextLength = 1023;
    setting.inputTextBuffer = g_ime_buffer;
    setting.posx = 0.0f;
    setting.posy = 0.0f;
    setting.horizontalAlignment = ORBIS_H_CENTER;
    setting.verticalAlignment = ORBIS_V_CENTER;
    setting.placeholder = keyboard_purpose_ == KeyboardPurpose::HotRefresh
                              ? L"https://example.com/file.pkg?token=..."
                              : L"https://example.com/file.pkg";
    setting.title = keyboard_purpose_ == KeyboardPurpose::HotRefresh
                        ? L"OribusDM - fresh signed link"
                        : L"OribusDM - download URL";

    const int32_t rc = g_ime.init(&setting, nullptr);
    boot_log_step("sceImeDialogInit", rc);
    if (rc < 0)
    {
        boot_log_note("system keyboard rejected the request, using the built-in keyboard");
        return false;
    }

    ime_active_ = true;
    ime_started_at_ = now_ms();
    ORIBUS_LOG_INFO("system keyboard opened");
    return true;
}

void Application::poll_ime()
{
    if (!ime_active_)
        return;

    const OrbisDialogStatus status = g_ime.status();
    if (status == ORBIS_DIALOG_STATUS_STOPPED)
    {
        OrbisDialogResult result;
        memset(&result, 0, sizeof(result));

        if (g_ime.get_result(&result) >= 0 && result.endstatus == ORBIS_DIALOG_OK)
        {
            std::string typed;
            for (size_t i = 0; i < sizeof(g_ime_buffer) / sizeof(g_ime_buffer[0]); ++i)
            {
                const wchar_t ch = g_ime_buffer[i];
                if (ch == 0)
                    break;
                if (ch < 127)
                    typed.push_back(static_cast<char>(ch));
            }

            typed = trim(typed);
            if (!typed.empty())
            {
                typed_url_ = typed;
                submit_typed_url();
            }
        }

        g_ime.term();
        ime_active_ = false;
        ORIBUS_LOG_INFO("system keyboard closed");
        return;
    }

    // Safety valve: never leave the dashboard locked behind a stuck dialog.
    if (status == ORBIS_DIALOG_STATUS_NONE && now_ms() - ime_started_at_ > 2000)
    {
        ime_active_ = false;
    }
}

void Application::open_url_entry()
{
    keyboard_purpose_ = KeyboardPurpose::AddUrl;
    hot_refresh_job_id_ = 0;
    typed_url_.clear();
    key_row_ = 0;
    key_column_ = 0;

    if (start_ime())
    {
        mode_ = InputMode::Dashboard;
        return;
    }

    mode_ = InputMode::Keyboard;
    status_message_ = "Type the download URL, then press SQUARE to confirm.";
    status_until_ = now_ms() + 8000;
}

void Application::open_hot_refresh_entry(const JobInfo &job)
{
    keyboard_purpose_ = KeyboardPurpose::HotRefresh;
    hot_refresh_job_id_ = job.id;
    typed_url_.clear();
    key_row_ = 0;
    key_column_ = 0;

    if (start_ime())
    {
        mode_ = InputMode::Dashboard;
        return;
    }

    mode_ = InputMode::Keyboard;
    status_message_ = "Paste the fresh signed link for " + job.filename +
                      ", then press SQUARE to apply it.";
    status_until_ = now_ms() + 9000;
}

void Application::submit_url()
{
    std::string url = trim(typed_url_);
    if (url.empty())
        return;

    if (!is_http_url(url))
        url = "https://" + url;

    if (client_mode_)
    {
        std::string error;
        if (post_tv_action(TvAction::AddUrl, 0, url, error))
        {
            status_message_ = "Queued on the background plugin: " + filename_from_url(url);
            notify("OribusDM: queued " + filename_from_url(url));
        }
        else
        {
            status_message_ = "Could not queue that URL: " + error;
        }
    }
    else
    {
        const uint64_t id = engine_.enqueue(url);
        if (id != 0)
        {
            status_message_ = "Queued: " + filename_from_url(url);
            notify("OribusDM: queued " + filename_from_url(url));
        }
        else
        {
            status_message_ = "That URL could not be queued.";
        }
    }

    status_until_ = now_ms() + 6000;
    typed_url_.clear();
    mode_ = InputMode::Dashboard;
}

void Application::submit_hot_refresh(const std::string &raw_url, uint64_t job_id)
{
    std::string url = trim(raw_url);
    if (url.empty() || job_id == 0)
        return;

    if (!is_http_url(url))
        url = "https://" + url;

    JobInfo current;
    bool found = false;
    for (const JobInfo &job : jobs_)
    {
        if (job.id == job_id)
        {
            current = job;
            found = true;
            break;
        }
    }

    const bool paused_style = found && (current.state == JobState::Paused ||
                                        current.state == JobState::Failed);

    if (client_mode_)
    {
        const TvAction action = paused_style ? TvAction::Refresh : TvAction::HotRefresh;
        std::string error;
        if (post_tv_action(action, job_id, url, error))
            status_message_ = paused_style ? "Link refreshed - resuming from saved bytes"
                                           : "Hot-refreshed live - streams keep running";
        else
            status_message_ = "Hot refresh failed: " + error;
    }
    else if (paused_style)
    {
        if (engine_.refresh_url(job_id, url))
            status_message_ = "Link refreshed - resuming from saved bytes";
        else
            status_message_ = "Could not refresh that job.";
    }
    else
    {
        std::string error;
        if (engine_.hot_refresh_url(job_id, url, std::string(), std::string(), error))
            status_message_ = "Hot-refreshed live - streams keep running";
        else
            status_message_ = "Hot refresh failed: " + error;
    }

    status_until_ = now_ms() + 8000;
    typed_url_.clear();
    mode_ = InputMode::Dashboard;
}

void Application::submit_typed_url()
{
    if (keyboard_purpose_ == KeyboardPurpose::HotRefresh)
        submit_hot_refresh(typed_url_, hot_refresh_job_id_);
    else
        submit_url();

    keyboard_purpose_ = KeyboardPurpose::AddUrl;
    hot_refresh_job_id_ = 0;
}

// ---------------------------------------------------------------------------
// Actions
// ---------------------------------------------------------------------------
namespace {
JobInfo *selected_job(std::vector<JobInfo> &jobs, int index)
{
    if (index < 0 || index >= static_cast<int>(jobs.size()))
        return nullptr;
    return &jobs[static_cast<size_t>(index)];
}
} // namespace

void Application::toggle_pause_selected()
{
    JobInfo *job = selected_job(jobs_, selected_);
    if (!job)
        return;

    if (job_state_is_active(job->state) || job->state == JobState::Queued)
    {
        if (client_mode_)
        {
            std::string error;
            if (!post_tv_action(TvAction::Pause, job->id, std::string(), error))
            {
                status_message_ = "Pause failed: " + error;
                status_until_ = now_ms() + 6000;
                return;
            }
        }
        else
        {
            engine_.pause(job->id);
        }
        status_message_ = "Paused " + job->filename;
    }
    else if (job->state == JobState::Paused || job->state == JobState::Failed ||
             job->state == JobState::LinkExpired || job->state == JobState::Cancelled)
    {
        if (client_mode_)
        {
            std::string error;
            if (!post_tv_action(TvAction::Resume, job->id, std::string(), error))
            {
                status_message_ = "Resume failed: " + error;
                status_until_ = now_ms() + 6000;
                return;
            }
        }
        else
        {
            engine_.resume(job->id);
        }
        status_message_ = "Resuming " + job->filename;
    }
    else if (job->state == JobState::Completed)
    {
        status_message_ = job->filename + " is already complete.";
    }

    status_until_ = now_ms() + 5000;
}

void Application::cancel_selected()
{
    JobInfo *job = selected_job(jobs_, selected_);
    if (!job)
        return;

    if (client_mode_)
    {
        std::string error;
        if (!post_tv_action(TvAction::Cancel, job->id, std::string(), error))
        {
            status_message_ = "Cancel failed: " + error;
            status_until_ = now_ms() + 6000;
            return;
        }
    }
    else
    {
        engine_.cancel(job->id);
    }

    status_message_ = "Cancelled " + job->filename;
    status_until_ = now_ms() + 5000;
}

void Application::extract_selected()
{
    JobInfo *job = selected_job(jobs_, selected_);
    if (!job)
        return;

    if (client_mode_)
    {
        status_message_ = "Extraction runs in the PS4 app, not the background plugin.";
        status_until_ = now_ms() + 6000;
        return;
    }

    if (job->state != JobState::Completed)
    {
        status_message_ = "Only completed downloads can be extracted.";
        status_until_ = now_ms() + 5000;
        return;
    }

    const ArchiveKind kind = detect_archive(job->path);
    if (kind != ArchiveKind::Zip)
    {
        status_message_ = std::string("Cannot extract ") + archive_kind_name(kind) +
                          " archives (ZIP only).";
        status_until_ = now_ms() + 6000;
        return;
    }

    if (engine_.extract(job->id))
    {
        status_message_ = "Extracting " + job->filename;
        notify("OribusDM: extracting " + job->filename);
    }
    status_until_ = now_ms() + 5000;
}

// ---------------------------------------------------------------------------
// Input
// ---------------------------------------------------------------------------
void Application::handle_input(uint32_t buttons)
{
    if (ime_active_)
        return;

    const uint32_t pressed = buttons & ~pad_previous_;

    if (mode_ == InputMode::Keyboard)
        handle_keyboard_input(pressed);
    else
        handle_dashboard_input(pressed);

    pad_previous_ = buttons;
}

void Application::handle_dashboard_input(uint32_t pressed)
{
    // [R2] confirmation modal captures every input while it is open.
    if (clear_confirm_.open)
    {
        int direction = 0;
        if (pressed & ORBIS_PAD_BUTTON_LEFT)
            direction = -1;
        if (pressed & ORBIS_PAD_BUTTON_RIGHT)
            direction = 1;

        const ClearAction action = clear_confirm_input(
            clear_confirm_, direction, (pressed & ORBIS_PAD_BUTTON_CROSS) != 0,
            (pressed & ORBIS_PAD_BUTTON_CIRCLE) != 0);

        if (action == ClearAction::Apply)
        {
            if (client_mode_)
            {
                status_message_ = "Clear finished from the web UI - the background plugin owns the queue.";
            }
            else
            {
                engine_.clear_finished();
                selected_ = 0;
                scroll_ = 0;
                status_message_ = "Cleared completed and failed entries. Files on disk were kept.";
            }
            status_until_ = now_ms() + 5000;
        }
        else if (action == ClearAction::Close)
        {
            status_message_ = "Clear cancelled.";
            status_until_ = now_ms() + 3000;
        }
        return;
    }

    if (!client_mode_)
    {
        jobs_ = engine_.jobs();
        jobs_refresh_at_ = now_ms();
    }

    // [L2] switches the main panel between the download queue and the files
    // that actually exist in the selected save folder.
    if (pressed & ORBIS_PAD_BUTTON_L2)
    {
        view_ = (view_ == MainView::Downloads) ? MainView::Files : MainView::Downloads;
        if (view_ == MainView::Files)
        {
            refresh_files(true);
            file_selected_ = 0;
            confirm_file_delete_.clear();
        }
        confirm_job_delete_ = 0;
        status_message_ = (view_ == MainView::Files) ? "Saved files in " + current_target()
                                                     : "Back to the download queue";
        status_until_ = now_ms() + 4000;
        return;
    }

    if (view_ == MainView::Files)
    {
        handle_files_input(pressed);
        return;
    }

    if (pressed & ORBIS_PAD_BUTTON_DOWN)
    {
        if (!jobs_.empty())
            selected_ = (selected_ + 1) % static_cast<int>(jobs_.size());
    }
    if (pressed & ORBIS_PAD_BUTTON_UP)
    {
        if (!jobs_.empty())
            selected_ = (selected_ - 1 + static_cast<int>(jobs_.size())) % static_cast<int>(jobs_.size());
    }

    if (pressed & ORBIS_PAD_BUTTON_CROSS)
        toggle_pause_selected();

    if (pressed & ORBIS_PAD_BUTTON_CIRCLE)
    {
        JobInfo *job = selected_job(jobs_, selected_);
        if (job == nullptr)
        {
            // No job selected: CIRCLE keeps its old meaning (switch drive).
            const std::string usb = usb_mount_point();
            if (!use_usb_ && usb.empty())
            {
                status_message_ = "No USB storage connected.";
                status_until_ = now_ms() + 4000;
            }
            else
            {
                use_usb_ = !use_usb_;
                const std::string target = use_usb_ ? usb : kDataDir;

                if (client_mode_)
                {
                    std::string error;
                    if (!post_tv_action(TvAction::SetTarget, 0, target, error))
                    {
                        status_message_ = "Could not switch the save folder: " + error;
                        status_until_ = now_ms() + 6000;
                        return;
                    }
                    client_target_ = target;
                }
                else
                {
                    engine_.set_target(target);
                }

                status_message_ = "New downloads go to " + target;
                status_until_ = now_ms() + 5000;
            }
        }
        else if (job->state == JobState::Queued || job_state_is_active(job->state))
        {
            if (client_mode_)
            {
                std::string error;
                if (!post_tv_action(TvAction::Cancel, job->id, std::string(), error))
                {
                    status_message_ = "Cancel failed: " + error;
                    status_until_ = now_ms() + 6000;
                    return;
                }
            }
            else
            {
                engine_.cancel(job->id);
            }
            status_message_ = "Cancelled " + job->filename;
            status_until_ = now_ms() + 5000;
        }
        else if (now_ms() < confirm_job_until_ && confirm_job_delete_ == job->id)
        {
            // Second press: remove the job and its file from disk.
            const std::string path = job->path;
            const std::string filename = job->filename;
            const uint64_t id = job->id;

            confirm_job_delete_ = 0;
            confirm_job_until_ = 0;

            if (client_mode_)
            {
                // The plugin owns the file and its sidecar; ask it to delete.
                bool ok = false;
                std::string error;
                const TvHttpResponse response = tv_client_.post(
                    "/api/files/delete", std::string("{\"name\":\"") +
                                             json_escape(path_basename(filename)) + "\"}");
                if (response.ok && parse_action_response(response.body, ok, error) && ok)
                {
                    status_message_ = "Deleted " + filename + " from disk";
                }
                else
                {
                    status_message_ = "Delete failed: " +
                                      (error.empty() ? std::string("background plugin refused")
                                                     : error);
                }
                status_until_ = now_ms() + 6000;
                refresh_files(true);
                return;
            }

            if (job->state == JobState::Completed && !path.empty())
            {
                std::string error;
                if (!delete_saved_file(path_dirname(path), path_basename(path),
                                       active_file_names(jobs_), error))
                {
                    // No lock applies to a completed job, but report anything else.
                    boot_log_note("delete after complete failed for %s: %s",
                                  path.c_str(), error.c_str());
                }
            }

            engine_.cancel(id);
            engine_.remove(id);

            status_message_ = "Deleted " + filename + " from disk";
            status_until_ = now_ms() + 5000;
            refresh_files(true);
        }
        else
        {
            confirm_job_delete_ = job->id;
            confirm_job_until_ = now_ms() + 5000;
            status_message_ = "Press [CIRCLE] again to delete " + job->filename +
                              " from disk (and its .state)";
            status_until_ = now_ms() + 5000;
        }
    }

    if (pressed & ORBIS_PAD_BUTTON_SQUARE)
        cancel_selected();

    if (pressed & ORBIS_PAD_BUTTON_TRIANGLE)
    {
        JobInfo *job = selected_job(jobs_, selected_);
        // v1.0.25: TRIANGLE is context-sensitive. A paused/link-expired/live
        // expired job asks for a fresh signed link; a completed ZIP extracts.
        if (job != nullptr &&
            (job->state == JobState::Paused || job->state == JobState::Failed ||
             job->state == JobState::LinkExpired ||
             (job->state == JobState::Downloading && job->link_expired)))
        {
            open_hot_refresh_entry(*job);
        }
        else
        {
            extract_selected();
        }
    }

    if (pressed & ORBIS_PAD_BUTTON_L1)
    {
        if (client_mode_)
        {
            int paused = 0;
            for (const JobInfo &job : jobs_)
            {
                if (job_state_is_active(job.state) || job.state == JobState::Queued)
                {
                    std::string error;
                    if (post_tv_action(TvAction::Pause, job.id, std::string(), error))
                        ++paused;
                }
            }
            status_message_ = "Paused " + std::to_string(paused) + " job(s) on the plugin.";
        }
        else
        {
            engine_.pause_all();
            status_message_ = "All downloads paused.";
        }
        status_until_ = now_ms() + 5000;
    }

    if (pressed & ORBIS_PAD_BUTTON_R1)
    {
        if (client_mode_)
        {
            int resumed = 0;
            for (const JobInfo &job : jobs_)
            {
                if (job.state == JobState::Paused || job.state == JobState::Failed ||
                    job.state == JobState::LinkExpired || job.state == JobState::Cancelled)
                {
                    std::string error;
                    if (post_tv_action(TvAction::Resume, job.id, std::string(), error))
                        ++resumed;
                }
            }
            status_message_ = "Resumed " + std::to_string(resumed) + " job(s) on the plugin.";
        }
        else
        {
            engine_.resume_all();
            status_message_ = "Resuming downloads.";
        }
        status_until_ = now_ms() + 5000;
    }

    if (pressed & ORBIS_PAD_BUTTON_L3)
    {
        if (client_mode_)
        {
            status_message_ = "Auto-extract is controlled by the background plugin.";
        }
        else
        {
            engine_.set_auto_extract(!engine_.auto_extract());
            status_message_ = std::string("Auto-extract ") +
                              (engine_.auto_extract() ? "enabled" : "disabled");
        }
        status_until_ = now_ms() + 5000;
    }

    if (pressed & ORBIS_PAD_BUTTON_R2)
    {
        // Destructive-looking actions ask first: D-Pad picks [Clear] / [Back],
        // CROSS confirms, CIRCLE backs out. Only the queue is touched.
        if (client_mode_)
        {
            status_message_ = "Clear finished from the web UI - the plugin owns the queue.";
            status_until_ = now_ms() + 5000;
        }
        else
        {
            clear_confirm_open(clear_confirm_);
        }
    }

    if (pressed & ORBIS_PAD_BUTTON_R3)
        install_background_plugin_action();

    if (pressed & ORBIS_PAD_BUTTON_OPTIONS)
        open_url_entry();

    if (pressed & ORBIS_PAD_BUTTON_TOUCH_PAD)
    {
        keyboard_purpose_ = KeyboardPurpose::AddUrl;
        hot_refresh_job_id_ = 0;
        typed_url_.clear();
        key_row_ = 0;
        key_column_ = 0;
        mode_ = InputMode::Keyboard;
        status_message_ = "Type the download URL, then press SQUARE to confirm.";
        status_until_ = now_ms() + 8000;
    }

    if (selected_ >= static_cast<int>(jobs_.size()))
        selected_ = jobs_.empty() ? 0 : static_cast<int>(jobs_.size()) - 1;
}

void Application::handle_keyboard_input(uint32_t pressed)
{
    const std::vector<KeyRow> &rows = keyboard_layout();

    if (pressed & ORBIS_PAD_BUTTON_CIRCLE)
    {
        mode_ = InputMode::Dashboard;
        return;
    }

    if (pressed & ORBIS_PAD_BUTTON_OPTIONS)
    {
        mode_ = InputMode::Dashboard;
        return;
    }

    if (key_row_ < 0)
        key_row_ = 0;
    if (key_row_ >= static_cast<int>(rows.size()))
        key_row_ = static_cast<int>(rows.size()) - 1;
    if (key_column_ >= static_cast<int>(rows[key_row_].keys.size()))
        key_column_ = static_cast<int>(rows[key_row_].keys.size()) - 1;
    if (key_column_ < 0)
        key_column_ = 0;

    if (pressed & ORBIS_PAD_BUTTON_RIGHT)
        key_column_ = (key_column_ + 1) % static_cast<int>(rows[key_row_].keys.size());
    if (pressed & ORBIS_PAD_BUTTON_LEFT)
        key_column_ = (key_column_ - 1 + static_cast<int>(rows[key_row_].keys.size())) %
                      static_cast<int>(rows[key_row_].keys.size());

    if (pressed & ORBIS_PAD_BUTTON_DOWN)
    {
        const int previous_columns = static_cast<int>(rows[key_row_].keys.size());
        key_row_ = (key_row_ + 1) % static_cast<int>(rows.size());
        const int columns = static_cast<int>(rows[key_row_].keys.size());
        if (previous_columns > 0)
            key_column_ = key_column_ * columns / previous_columns;
        if (key_column_ >= columns)
            key_column_ = columns - 1;
    }

    if (pressed & ORBIS_PAD_BUTTON_UP)
    {
        const int previous_columns = static_cast<int>(rows[key_row_].keys.size());
        key_row_ = (key_row_ - 1 + static_cast<int>(rows.size())) % static_cast<int>(rows.size());
        const int columns = static_cast<int>(rows[key_row_].keys.size());
        if (previous_columns > 0)
            key_column_ = key_column_ * columns / previous_columns;
        if (key_column_ >= columns)
            key_column_ = columns - 1;
    }

    if (pressed & ORBIS_PAD_BUTTON_R1)
    {
        submit_typed_url();
        return;
    }

    if (!(pressed & ORBIS_PAD_BUTTON_CROSS))
        return;

    const std::string &key = rows[key_row_].keys[static_cast<size_t>(key_column_)];

    if (key == "SPACE")
    {
        typed_url_.push_back(' ');
    }
    else if (key == "BACK")
    {
        if (!typed_url_.empty())
            typed_url_.pop_back();
    }
    else if (key == "CLEAR")
    {
        typed_url_.clear();
    }
    else if (key == "HTTPS://")
    {
        if (typed_url_.compare(0, 8, "https://") != 0)
            typed_url_ = "https://" + typed_url_;
    }
    else if (key == "DONE")
    {
        submit_typed_url();
    }
    else
    {
        typed_url_ += key;
    }
}

// ---------------------------------------------------------------------------
// Rendering
// ---------------------------------------------------------------------------
void Application::render_stat_line(int x, int y, const std::string &label, const std::string &value)
{
    ui_.text(x, y, 1, theme::TextDim, label);
    ui_.text_right(x + (kRightW - 48), y, 1, theme::Text, value);
}

void Application::render_header()
{
    ui_.rect(0, 0, 1920, kHeaderHeight, theme::Panel);
    ui_.rect(0, kHeaderHeight - 2, 1920, 2, theme::Line);

    // Logo tile.
    ui_.rect(kMargin, 26, 68, 68, theme::Accent);
    ui_.rect(kMargin + 6, 32, 56, 56, theme::Panel);
    ui_.text_centered(kMargin + 34, 46, 2, theme::Accent, "OD");

    ui_.text(kMargin + 88, 26, 3, theme::Text, "OribusDM");

    // Non-fatal subsystem failures are surfaced here instead of aborting: the
    // dashboard keeps running, downloads are disabled where necessary, and the
    // boot log path is always shown.
    std::string warning;
    uint32_t warning_color = theme::Warning;

    if (!net_ready_)
    {
        warning = "NETWORK STACK UNAVAILABLE - downloads disabled - see /data/OribusDM_boot.log";
        warning_color = theme::Danger;
    }
    else if (!web_running_)
    {
        warning = "paste server offline (" + (web_error_.empty() ? std::string("port 8080 busy")
                                                                 : web_error_) +
                  ") - press OPTIONS to type a URL";
    }
    else if (boot_log_had_failure())
    {
        warning = "degraded: " + boot_log_failures() + " - see /data/OribusDM_boot.log";
    }

    if (warning.empty())
    {
        ui_.text(kMargin + 90, 82, 1, theme::TextDim,
                 std::string("PS4 download manager  v") + kAppVersion + "  -  title " + kTitleId);
    }
    else
    {
        ui_.rect(kMargin + 88, 80, 1920 - kMargin - 88 - kMargin, 30,
                 warning_color == theme::Danger ? theme::Danger : theme::PanelAlt);
        ui_.text_clipped(kMargin + 96, 86, 1, 1920 - 2 * kMargin - 100, theme::White, warning);
    }

    // Right side: companion web address.
    const std::string url = web_display_url();
    if (!url.empty())
    {
        ui_.text_right(1920 - kMargin, 30, 1, theme::TextDim,
                       client_mode_ ? "BACKGROUND PLUGIN ACTIVE - LIVE CLIENT OF"
                                    : "PASTE LINKS FROM YOUR PC OR PHONE");
        ui_.text_right(1920 - kMargin, 52, 2, theme::Accent, url);
        ui_.text_right(1920 - kMargin, 88, 1, theme::TextFaint,
                       client_mode_ ? "this TV mirrors the plugin without interrupting it"
                                    : "open it on any PC or phone on this network");
    }
    else if (web_running_)
    {
        ui_.text_right(1920 - kMargin, 44, 2, theme::Warning, "web server: waiting for LAN");
    }
    else
    {
        ui_.text_right(1920 - kMargin, 30, 1, theme::TextDim, "PASTE SERVER OFFLINE");
        ui_.text_right(1920 - kMargin, 52, 2, theme::Danger, "port 8080 busy");
        ui_.text_right(1920 - kMargin, 88, 1, theme::TextFaint,
                       web_error_.empty() ? "downloads continue normally" : web_error_);
    }
}

void Application::render_job_row(int index, const JobInfo &job, int x, int y, int width, int height)
{
    const bool is_selected = (index == selected_);
    const bool is_active = job_state_is_active(job.state);

    ui_.rect(x, y, width, height, is_selected ? theme::PanelAlt : theme::PanelDeep);
    if (is_selected)
    {
        ui_.rect(x, y, 6, height, theme::Accent);
        ui_.border(x, y, width, height, theme::AccentDeep, 1);
    }
    else
    {
        ui_.rect(x, y + height - 1, width, 1, theme::Line);
    }

    uint32_t state_color = theme::TextDim;
    switch (job.state)
    {
    case JobState::Completed:   state_color = theme::Success; break;
    case JobState::Failed:      state_color = theme::Danger;  break;
    case JobState::Cancelled:   state_color = theme::Danger;  break;
    case JobState::Paused:      state_color = theme::Warning; break;
    case JobState::Downloading:
        state_color = job.link_expired ? theme::Warning : theme::Accent;
        break;
    case JobState::Probing:     state_color = theme::Accent;  break;
    case JobState::Extracting:  state_color = theme::Accent;  break;
    case JobState::Queued:      state_color = theme::TextDim; break;
    case JobState::LinkExpired: state_color = theme::Warning; break;
    }

    const int text_x = x + 24;
    ui_.text_clipped(text_x, y + 12, 2, width - 260, theme::Text, job.filename);
    ui_.text_right(x + width - 24, y + 14, 2, state_color, job_state_name(job.state));

    const double fraction = job.fraction();
    const uint32_t bar_color = (job.state == JobState::Completed) ? theme::Success
                              : (job.state == JobState::Failed || job.state == JobState::Cancelled)
                                    ? theme::Danger
                                    : (job.state == JobState::Paused ||
                                       job.state == JobState::LinkExpired ||
                                       (job.state == JobState::Downloading && job.link_expired))
                                          ? theme::Warning
                                          : theme::Accent;

    ui_.progress(text_x, y + 48, width - 48, 8, fraction, bar_color, theme::PanelAlt);

    std::string details;
    if (job.total > 0)
        details = format_bytes(job.done) + " / " + format_bytes(job.total);
    else
        details = format_bytes(job.done);

    if (is_active && job.link_expired)
    {
        char hint[192];
        snprintf(hint, sizeof(hint), kLinkRefreshActiveHint,
                 job.active_streams > 0 ? job.active_streams : 0);
        details = hint;
    }
    else if (is_active)
    {
        details += "   ";
        details += format_speed(job.speed_bps);

        if (job.total > 0 && job.speed_bps > 1.0)
        {
            const double remaining = static_cast<double>(job.total - job.done) / job.speed_bps;
            details += "   ETA " + format_eta(remaining);
        }
        details += "   " + std::to_string(job.connections) + " conn";

        // v1.0.33: the signed URL is degrading before it hard-expires. Tell the
        // user on the download status line so they can paste a fresh link while
        // the transfer is still fast.
        if (job.fresh_link_recommended)
        {
            details += "   ";
            details += fresh_link_hud_text();
        }
    }
    else if (job.state == JobState::Completed)
    {
        details += "   ";
        details += job.extracted ? "extracted" : "complete";
    }
    else if (job.state == JobState::LinkExpired)
    {
        details = kLinkExpiredConsole;
    }
    else if (!job.error.empty())
    {
        details += "   ";
        details += job.error;
    }

    const uint32_t details_color =
        (job.state == JobState::Failed) ? theme::Danger
        : (job.state == JobState::LinkExpired ||
           (job.state == JobState::Downloading && job.link_expired) ||
           (job.state == JobState::Downloading && job.fresh_link_recommended))
              ? theme::Warning
              : theme::TextDim;
    ui_.text_clipped(text_x, y + 66, 1, width - 48, details_color, details);
}

void Application::render_jobs()
{
    ui_.rect(kLeftX, kPanelY, kLeftW, kPanelH, theme::Panel);
    ui_.border(kLeftX, kPanelY, kLeftW, kPanelH, theme::Line, 1);

    const std::string heading = "DOWNLOADS  (" + std::to_string(jobs_.size()) + ")";
    ui_.text(kLeftX + 24, kPanelY + 18, 2, theme::Text, heading);

    const int active = current_active_count();
    const int queued = current_queued_count();
    std::string summary = std::to_string(active) + " active   " +
                          std::to_string(queued) + " queued";
    if (static_cast<int>(jobs_.size()) > kMaxVisibleRows)
        summary += "   " + std::to_string(selected_ + 1) + "/" + std::to_string(jobs_.size());
    ui_.text_right(kLeftX + kLeftW - 24, kPanelY + 22, 1, theme::TextDim, summary);

    ui_.rect(kLeftX + 24, kPanelY + 56, kLeftW - 48, 1, theme::Line);

    if (jobs_.empty())
    {
        ui_.text_centered(kLeftX + kLeftW / 2, kPanelY + 220, 2, theme::TextDim,
                          "Nothing queued yet");
        ui_.text_centered(kLeftX + kLeftW / 2, kPanelY + 262, 1, theme::TextFaint,
                          "Open the address in the top right corner on your PC or phone,");
        ui_.text_centered(kLeftX + kLeftW / 2, kPanelY + 286, 1, theme::TextFaint,
                          "or press OPTIONS to type a URL with the controller.");
        return;
    }

    // Keep the selection visible.
    if (selected_ < scroll_)
        scroll_ = selected_;
    if (selected_ >= scroll_ + kMaxVisibleRows)
        scroll_ = selected_ - kMaxVisibleRows + 1;

    const int first_row_y = kPanelY + 72;
    int visible = 0;
    for (int index = scroll_; index < static_cast<int>(jobs_.size()) && visible < kMaxVisibleRows;
         ++index, ++visible)
    {
        render_job_row(visible + scroll_, jobs_[static_cast<size_t>(index)], kLeftX + 16,
                       first_row_y + visible * kRowH, kLeftW - 32, kRowH - 8);
    }

}

void Application::render_side_panel()
{
    ui_.rect(kRightX, kPanelY, kRightW, kPanelH, theme::Panel);
    ui_.border(kRightX, kPanelY, kRightW, kPanelH, theme::Line, 1);

    int y = kPanelY + 18;
    const int x = kRightX + 24;
    const int stat_width = kRightW - 48;

    ui_.text(x, y, 2, theme::Text, "DOWNLOAD STATUS");
    y += 44;

    render_stat_line(x, y, "TOTAL SPEED", format_speed(current_total_speed()));
    y += 24;
    render_stat_line(x, y, "ACTIVE JOBS", std::to_string(current_active_count()));
    y += 24;
    render_stat_line(x, y, "QUEUED", std::to_string(current_queued_count()));
    y += 24;
    render_stat_line(x, y, "FINISHED", std::to_string(current_finished_count()));
    y += 40;

    ui_.rect(x, y, stat_width, 1, theme::Line);
    y += 18;

    ui_.text(x, y, 2, theme::Text, "STORAGE");
    y += 34;
    // Clean readout: an unavailable sandboxed probe only names the destination
    // (no "unavailable", no "0 B free"), and an empty USB port says so.
    const std::string usb_mount = usb_mount_point();
    const StorageInfo internal_storage = storage_info(kDataDir);
    StorageInfo usb_storage;
    if (!usb_mount.empty())
        usb_storage = storage_info(usb_mount);
    ui_.text_clipped(x, y, 1, stat_width, theme::Text,
                     storage_summary_plain(internal_storage, usb_storage,
                                           !usb_mount.empty(), usb_mount));
    y += 34;

    ui_.text(x, y, 1, theme::TextDim, "SAVE TO");
    ui_.text_right(x + stat_width, y, 1, theme::Accent, current_target());
    y += 20;
    ui_.text(x, y, 1, theme::TextDim, "AUTO EXTRACT ZIP");
    ui_.text_right(x + stat_width, y, 1, current_auto_extract() ? theme::Success : theme::TextDim,
                   current_auto_extract() ? "ON" : "OFF");
    y += 20;
    ui_.text(x, y, 1, theme::TextDim, "BACKGROUND PLUGIN");
    const uint32_t plugin_color = client_mode_ ? theme::Success
                                  : plugin_installed_ ? theme::Warning
                                                      : theme::TextFaint;
    y += 16;
    ui_.text_clipped(x, y, 1, stat_width, plugin_color,
                     !plugin_hud_text_.empty()
                         ? plugin_hud_text_
                         : (plugin_status_.empty()
                                ? background_plugin_status_text(client_mode_, plugin_installed_,
                                                                plugin_reboot_required_)
                                : plugin_status_));
    y += 24;

    ui_.rect(x, y, stat_width, 1, theme::Line);
    y += 18;

    // Selected job detail card.
    ui_.text(x, y, 2, theme::Text, "SELECTED");
    y += 34;

    JobInfo *job = selected_job(jobs_, selected_);
    if (!job)
    {
        ui_.text(x, y, 1, theme::TextFaint, "Nothing selected.");
        y += 20;
    }
    else
    {
        ui_.text_clipped(x, y, 1, stat_width, theme::Text, job->filename);
        y += 20;
        ui_.text_clipped(x, y, 1, stat_width, theme::TextFaint,
                         job->path.empty()
                             ? (job->url.empty() && client_mode_
                                    ? std::string("served by the background plugin")
                                    : job->url)
                             : job->path);
        y += 20;
        std::string connection_info = job->ranged ? std::to_string(job->connections) + " parallel connections"
                                                  : "single stream";
        if (job->http_status > 0)
            connection_info += "   HTTP " + std::to_string(job->http_status);
        if (job->custom_headers)
            connection_info += "   session headers";
        ui_.text_clipped(x, y, 1, stat_width, theme::TextDim, connection_info);
        y += 20;
        if (job->state == JobState::LinkExpired)
        {
            ui_.text_clipped(x, y, 1, stat_width, theme::Warning, kLinkExpiredConsole);
            y += 20;
        }
        else if (job->state == JobState::Downloading && job->link_expired)
        {
            char hint[192];
            snprintf(hint, sizeof(hint), kLinkRefreshActiveHint,
                     job->active_streams > 0 ? job->active_streams : 0);
            ui_.text_clipped(x, y, 1, stat_width, theme::Warning, hint);
            y += 20;
        }
        else if (!job->error.empty())
        {
            ui_.text_clipped(x, y, 1, stat_width, theme::Danger, job->error);
            y += 20;
        }
    }

    // Activity log, pinned to the bottom of the panel.
    y = kPanelY + kPanelH - 196;
    ui_.rect(x, y, stat_width, 1, theme::Line);
    y += 14;
    ui_.text(x, y, 1, theme::TextDim, "ACTIVITY");
    y += 22;

    if (now_ms() - activity_refresh_at_ > 1000)
    {
        std::string tail = boot_log_tail(4);
        if (tail.empty())
            tail = log_tail(4);
        activity_cache_ = tail;
        activity_refresh_at_ = now_ms();
    }

    const std::vector<std::string> lines = split(activity_cache_, '\n');
    int logged = 0;
    for (const std::string &line : lines)
    {
        if (line.empty() || logged >= 4)
            continue;
        ui_.text_clipped(x, y + logged * 18, 1, stat_width, theme::TextFaint, line);
        ++logged;
    }

    if (!status_message_.empty() && now_ms() < status_until_)
        ui_.text_clipped(x, kPanelY + kPanelH - 40, 1, stat_width, theme::Accent, status_message_);

    (void)started_at_;
}

void Application::reveal_dashboard()
{
    if (splash_hidden_)
        return;

    if (splash_attempts_ > 0 && now_ms() < splash_retry_at_)
        return;

    // The compositor keeps sce_sys/pic1.png on screen until this call, so it is
    // issued immediately after the first frame has actually been flipped onto
    // the display (never before, or the user would see a black frame).
    const int32_t rc = hide_boot_splash();
    ++splash_attempts_;

    if (rc >= 0)
    {
        splash_hidden_ = true;
        boot_log_note("dashboard revealed after %d attempt(s)", splash_attempts_);
        return;
    }

    if (splash_attempts_ >= 5)
    {
        splash_hidden_ = true;
        boot_log_note("splash screen could not be hidden (0x%08X); giving up",
                      static_cast<unsigned>(rc));
        return;
    }

    splash_retry_at_ = now_ms() + 1000;
}

void Application::poll_system_service()
{
    const uint64_t now = now_ms();

    // Drain at most one queued lifecycle event every 250 ms.
    if (now - last_system_poll_ >= 250)
    {
        last_system_poll_ = now;

        SystemServiceEvent event;
        if (poll_system_event(event))
        {
            ++system_events_seen_;
            if (system_events_seen_ <= 10)
                boot_log_note("system event type=0x%08X reason=0x%08X",
                              static_cast<unsigned>(event.type),
                              static_cast<unsigned>(event.reason));
        }
    }

    // A cheap, typed round-trip proves the system service is still answering;
    // it also confirms the console's confirm-button assignment is readable.
    if (now - last_service_ping_ >= 3000)
    {
        last_service_ping_ = now;

        const int32_t enter_button = system_service_ping();
        if (!service_ping_logged_)
        {
            service_ping_logged_ = true;
            boot_log_note("system service ping: enter button assignment = %d", enter_button);
        }
    }
}

void Application::render_boot_error()
{
    ui_.begin(theme::Background);
    ui_.rect(0, 0, 1920, 1080, theme::Background);

    ui_.rect(kMargin, 120, 1920 - 2 * kMargin, 700, theme::Panel);
    ui_.border(kMargin, 120, 1920 - 2 * kMargin, 700, theme::Danger, 3);

    ui_.text(kMargin + 40, 170, 3, theme::Danger, "ORIBUS DM COULD NOT START");
    ui_.text(kMargin + 42, 240, 2, theme::Text,
             "A required subsystem failed during initialisation.");

    int y = 310;
    ui_.text(kMargin + 42, y, 1, theme::TextDim, "FAILED CALLS");
    y += 30;

    const std::string failures = boot_log_failures();
    if (failures.empty())
    {
        ui_.text(kMargin + 42, y, 1, theme::Text, "none recorded");
        y += 22;
    }
    else
    {
        for (const std::string &line : split(failures, ';'))
        {
            ui_.text_clipped(kMargin + 42, y, 1, 1800, theme::Danger, trim(line));
            y += 22;
        }
    }

    y += 24;
    ui_.text(kMargin + 42, y, 1, theme::TextDim, "BOOT TRACE");
    y += 26;

    for (const std::string &line : split(boot_log_tail(16), '\n'))
    {
        if (line.empty())
            continue;
        ui_.text_clipped(kMargin + 42, y, 1, 1800, theme::TextFaint, line);
        y += 18;
        if (y > 780)
            break;
    }

    ui_.text(kMargin + 42, 860, 1, theme::Accent,
             "Boot log written to /data/OribusDM_boot.log - copy it with FTP for support.");
    ui_.text(kMargin + 42, 890, 1, theme::TextDim,
             "The application is still running so the log can be read; press the PS button to close it.");

    ui_.present();
}

void Application::run_failure_screen()
{
    // Even on a failed boot the splash must go, otherwise the error screen we
    // render would never be visible.
    reveal_dashboard();

    if (!ui_.ready())
    {
        boot_log_note("no video output, idling so the boot log can be collected");
        for (;;)
            sceKernelUsleep(1000 * 1000);
    }

    for (;;)
    {
        refresh_pad();
        if (pad_handle_ >= 0)
        {
            OrbisPadData data;
            memset(&data, 0, sizeof(data));
            if (scePadReadState(pad_handle_, &data) >= 0)
            {
                const uint32_t pressed = data.buttons & ~pad_previous_;
                pad_previous_ = data.buttons;
                // CIRCLE exits to the PS4 dashboard.
                if (pressed & ORBIS_PAD_BUTTON_CIRCLE)
                    exit(0);
            }
        }

        render_boot_error();
        sceKernelUsleep(33 * 1000);
    }
}

void Application::render_footer()
{
    const int y = 1080 - kFooterHeight;
    ui_.rect(0, y, 1920, kFooterHeight, theme::Panel);
    ui_.rect(0, y, 1920, 2, theme::Line);

    if (view_ == MainView::Files)
    {
        ui_.text(kMargin, y + 22, 1, theme::TextDim,
                 "[D-PAD] select file    [CIRCLE] delete (press twice)    [TRIANGLE] rescan folder");
        ui_.text(kMargin, y + 46, 1, theme::TextDim,
                 "[L2] back to downloads    [L1] pause all    [R1] resume all    files marked ACTIVE cannot be deleted");
        ui_.text(kMargin, y + 70, 1, theme::Accent,
                 "Deleting a file also removes its .state sidecar, so no ghost download is left behind.");
        return;
    }

    ui_.text(kMargin, y + 22, 1, theme::TextDim,
             client_mode_
                 ? "[D-PAD] select    [CROSS] pause / resume    [SQUARE] cancel    [TRIANGLE] hot-refresh link"
                 : "[D-PAD] select    [CROSS] pause / resume    [SQUARE] cancel    [TRIANGLE] extract ZIP / hot-refresh");
    ui_.text(kMargin, y + 46, 1, theme::TextDim,
             client_mode_
                 ? "[CIRCLE] cancel / delete (twice) / switch drive    [L1] pause all    [R1] resume all    [R3] install plugin"
                 : "[CIRCLE] cancel / delete (twice) / switch drive    [L2] saved files    [L1] pause all    [R1] resume all    [R3] install plugin");
    ui_.text(kMargin, y + 70, 1, theme::Accent,
             client_mode_
                 ? "Live client of the background plugin on :8080 - no second engine, no interrupted download."
                 : "[OPTIONS] type a URL with the system keyboard    [TOUCHPAD] built-in keyboard    [L3] auto-extract    [R2] clear finished");

    const std::string clock = std::to_string(static_cast<unsigned long long>(
        (now_ms() - started_at_) / 1000)) + "s";
    (void)clock;
}

void Application::render_clear_confirm()
{
    // Opaque backdrop so the modal owns the screen while it is open.
    ui_.rect(0, 0, 1920, 1080, theme::Background);

    const int panel_w = 820;
    const int panel_h = 300;
    const int x = (1920 - panel_w) / 2;
    const int y = (1080 - panel_h) / 2;

    ui_.rect(x, y, panel_w, panel_h, theme::Panel);
    ui_.border(x, y, panel_w, panel_h, theme::AccentDeep, 2);

    ui_.text_centered(x + panel_w / 2, y + 36, 2, theme::Text,
                      "CLEAR FINISHED DOWNLOADS?");
    ui_.text_centered(x + panel_w / 2, y + 104, 1, theme::TextDim,
                      "Removes completed and failed entries from the queue.");
    ui_.text_centered(x + panel_w / 2, y + 128, 1, theme::TextDim,
                      "Files already saved on disk are kept.");

    const int button_w = 240;
    const int button_h = 56;
    const int gap = 32;
    const int total = button_w * 2 + gap;
    int bx = x + (panel_w - total) / 2;
    const int by = y + 170;

    const bool clear_selected = (clear_confirm_.choice == ClearChoice::Clear);

    ui_.rect(bx, by, button_w, button_h,
             clear_selected ? theme::Accent : theme::PanelAlt);
    if (clear_selected)
        ui_.border(bx, by, button_w, button_h, theme::White, 2);
    ui_.text_centered(bx + button_w / 2, by + (button_h - 15) / 2, 1,
                      clear_selected ? theme::White : theme::Text, "CLEAR");
    bx += button_w + gap;

    ui_.rect(bx, by, button_w, button_h,
             !clear_selected ? theme::Accent : theme::PanelAlt);
    if (!clear_selected)
        ui_.border(bx, by, button_w, button_h, theme::White, 2);
    ui_.text_centered(bx + button_w / 2, by + (button_h - 15) / 2, 1,
                      !clear_selected ? theme::White : theme::Text, "BACK");

    ui_.text_centered(x + panel_w / 2, y + 250, 1, theme::TextFaint,
                      "[D-PAD left/right] choose    [CROSS] confirm    [CIRCLE] back");
}

void Application::render_keyboard()
{
    // Dim panel over the dashboard.
    ui_.rect(0, 0, 1920, 1080, theme::Background);

    const int panel_x = 220;
    const int panel_y = 150;
    const int panel_w = 1480;
    const int panel_h = 780;

    ui_.rect(panel_x, panel_y, panel_w, panel_h, theme::Panel);
    ui_.border(panel_x, panel_y, panel_w, panel_h, theme::Line, 2);

    const bool hot_refresh = keyboard_purpose_ == KeyboardPurpose::HotRefresh;
    ui_.text(panel_x + 32, panel_y + 26, 3, theme::Text,
             hot_refresh ? "FRESH SIGNED LINK" : "DOWNLOAD URL");
    ui_.text(panel_x + 34, panel_y + 84, 1, theme::TextDim,
             hot_refresh
                 ? "Paste the replacement link for the selected job, then press SQUARE to apply it."
                 : "Type the direct link, then press SQUARE to queue it on this console.");

    // Input field.
    const int field_x = panel_x + 32;
    const int field_y = panel_y + 118;
    const int field_w = panel_w - 64;
    const int field_h = 74;

    ui_.rect(field_x, field_y, field_w, field_h, theme::PanelDeep);
    ui_.border(field_x, field_y, field_w, field_h, theme::AccentDeep, 2);

    const std::string shown = typed_url_.empty() ? "https://" : typed_url_;
    ui_.text_clipped(field_x + 20, field_y + 22, 2, field_w - 40,
                     typed_url_.empty() ? theme::TextFaint : theme::Text, shown);

    // Keyboard grid.
    const std::vector<KeyRow> &rows = keyboard_layout();
    const int grid_x = panel_x + 32;
    int grid_y = panel_y + 220;
    const int key_gap = 10;

    for (int row = 0; row < static_cast<int>(rows.size()); ++row)
    {
        const int key_count = static_cast<int>(rows[static_cast<size_t>(row)].keys.size());
        const int total_width = field_w;
        const int key_width = (total_width - key_gap * (key_count - 1)) / (key_count > 0 ? key_count : 1);
        const int key_height = 92;

        for (int column = 0; column < key_count; ++column)
        {
            const bool is_selected = (row == key_row_ && column == key_column_);
            const int key_x = grid_x + column * (key_width + key_gap);
            const std::string &label = rows[static_cast<size_t>(row)].keys[static_cast<size_t>(column)];

            ui_.rect(key_x, grid_y, key_width, key_height,
                     is_selected ? theme::Accent : theme::PanelAlt);
            if (is_selected)
                ui_.border(key_x, grid_y, key_width, key_height, theme::White, 2);

            const int label_scale = label.size() > 4 ? 1 : 2;
            ui_.text_centered(key_x + key_width / 2, grid_y + (key_height - ui_.line_height(label_scale)) / 2,
                              label_scale, is_selected ? theme::White : theme::Text, label);
        }

        grid_y += key_height + key_gap;
    }

    ui_.text(panel_x + 32, panel_y + panel_h - 52, 1, theme::TextDim,
             "[D-PAD] move    [CROSS] type    [CIRCLE] backspace    [R1] queue download    [OPTIONS] close");
}

// ---------------------------------------------------------------------------
// Saved-file browser
// ---------------------------------------------------------------------------
void Application::refresh_files(bool force)
{
    const uint64_t now = now_ms();
    if (!force && now - files_refresh_at_ < 1500)
        return;

    files_refresh_at_ = now;

    const std::vector<JobInfo> jobs = client_mode_ ? jobs_ : engine_.jobs();
    files_ = list_saved_files(current_target(), active_file_names(jobs),
                              active_file_progress(jobs));

    if (file_selected_ >= static_cast<int>(files_.files.size()))
        file_selected_ = files_.files.empty() ? 0 : static_cast<int>(files_.files.size()) - 1;
}

void Application::handle_files_input(uint32_t pressed)
{
    refresh_files(true);

    if (pressed & ORBIS_PAD_BUTTON_DOWN)
    {
        if (!files_.files.empty())
            file_selected_ = (file_selected_ + 1) % static_cast<int>(files_.files.size());
        confirm_file_delete_.clear();
    }

    if (pressed & ORBIS_PAD_BUTTON_UP)
    {
        if (!files_.files.empty())
            file_selected_ = (file_selected_ - 1 + static_cast<int>(files_.files.size())) %
                             static_cast<int>(files_.files.size());
        confirm_file_delete_.clear();
    }

    if (pressed & ORBIS_PAD_BUTTON_TRIANGLE)
    {
        refresh_files(true);
        status_message_ = "Rescanned " + files_.directory;
        status_until_ = now_ms() + 4000;
    }

    if (!(pressed & ORBIS_PAD_BUTTON_CIRCLE))
        return;

    if (files_.files.empty())
    {
        status_message_ = "No files to delete in " + files_.directory;
        status_until_ = now_ms() + 4000;
        return;
    }

    const SavedFile &file = files_.files[static_cast<size_t>(file_selected_)];

    if (file.active)
    {
        status_message_ = file.name + " is in use by a download - cancel it in the queue first";
        status_until_ = now_ms() + 6000;
        return;
    }

    if (confirm_file_delete_ != file.name || now_ms() > confirm_file_until_)
    {
        confirm_file_delete_ = file.name;
        confirm_file_until_ = now_ms() + 6000;
        status_message_ = "Press [CIRCLE] again to permanently delete " + file.name;
        status_until_ = now_ms() + 6000;
        return;
    }

    delete_selected_file();
}

void Application::delete_selected_file()
{
    if (files_.files.empty())
        return;

    const std::string name = files_.files[static_cast<size_t>(file_selected_)].name;

    if (client_mode_)
    {
        bool ok = false;
        std::string error;
        const TvHttpResponse response =
            tv_client_.post("/api/files/delete",
                            std::string("{\"name\":\"") + json_escape(name) + "\"}");
        if (!response.ok || !parse_action_response(response.body, ok, error) || !ok)
        {
            status_message_ = "Could not delete " + name + ": " +
                              (error.empty() ? std::string("plugin refused") : error);
            status_until_ = now_ms() + 7000;
            return;
        }

        confirm_file_delete_.clear();
        confirm_file_until_ = 0;
        status_message_ = "Deleted " + name + " (" + human_free_space(files_.directory) + ")";
        status_until_ = now_ms() + 6000;
        refresh_files(true);
        return;
    }

    std::string error;
    if (!delete_saved_file(files_.directory, name, active_file_names(engine_.jobs()), error))
    {
        status_message_ = "Could not delete " + name + ": " + error;
        status_until_ = now_ms() + 7000;
        boot_log_note("[files] delete failed for %s: %s", name.c_str(), error.c_str());
        return;
    }

    confirm_file_delete_.clear();
    confirm_file_until_ = 0;

    status_message_ = "Deleted " + name + " (" + human_free_space(files_.directory) + ")";
    status_until_ = now_ms() + 6000;

    boot_log_note("[files] deleted %s/%s", files_.directory.c_str(), name.c_str());
    ORIBUS_LOG_INFO("[files] deleted %s/%s", files_.directory.c_str(), name.c_str());

    refresh_files(true);
}

void Application::render_files()
{
    ui_.rect(kLeftX, kPanelY, kLeftW, kPanelH, theme::Panel);
    ui_.border(kLeftX, kPanelY, kLeftW, kPanelH, theme::Line, 1);

    ui_.text(kLeftX + 24, kPanelY + 18, 2, theme::Text, "SAVED FILES");
    ui_.text(kLeftX + 24 + 11 * 9 * 2 + 24, kPanelY + 24, 1, theme::Accent, files_.directory);
    ui_.text_right(kLeftX + kLeftW - 24, kPanelY + 24, 1, theme::TextDim,
                   human_free_space(files_.directory));
    ui_.rect(kLeftX + 24, kPanelY + 56, kLeftW - 48, 1, theme::Line);

    if (!files_.ok)
    {
        ui_.text_centered(kLeftX + kLeftW / 2, kPanelY + 200, 2, theme::Danger,
                          "Cannot read " + files_.directory);
        ui_.text_centered(kLeftX + kLeftW / 2, kPanelY + 244, 1, theme::TextFaint,
                          files_.error.empty() ? "Is the USB drive connected?" : files_.error);
        return;
    }

    if (files_.files.empty())
    {
        ui_.text_centered(kLeftX + kLeftW / 2, kPanelY + 220, 2, theme::TextDim,
                          "No saved files in this folder");
        ui_.text_centered(kLeftX + kLeftW / 2, kPanelY + 262, 1, theme::TextFaint,
                          "Downloaded packages and archives will appear here.");
        return;
    }

    const int row_height = 74;
    const int first_row_y = kPanelY + 72;
    const int visible_rows = std::min<int>(static_cast<int>(files_.files.size()),
                                           (kPanelH - 120) / row_height);

    // Keep the selection on screen.
    static int scroll = 0;
    if (file_selected_ < scroll)
        scroll = file_selected_;
    if (file_selected_ >= scroll + visible_rows)
        scroll = file_selected_ - visible_rows + 1;
    if (scroll < 0)
        scroll = 0;
    if (scroll > static_cast<int>(files_.files.size()) - visible_rows)
        scroll = std::max(0, static_cast<int>(files_.files.size()) - visible_rows);

    for (int row = 0; row < visible_rows; ++row)
    {
        const int index = scroll + row;
        if (index >= static_cast<int>(files_.files.size()))
            break;

        const SavedFile &file = files_.files[static_cast<size_t>(index)];
        const bool selected = (index == file_selected_);
        const int y = first_row_y + row * row_height;

        ui_.rect(kLeftX + 16, y, kLeftW - 32, row_height - 6,
                 selected ? theme::PanelAlt : theme::PanelDeep);
        if (selected)
        {
            ui_.rect(kLeftX + 16, y, 6, row_height - 6, theme::Accent);
            ui_.border(kLeftX + 16, y, kLeftW - 32, row_height - 6, theme::AccentDeep, 1);
        }

        // Type badge + name.
        const char *badge = file.package ? "PKG" : (file.archive ? "ZIP" : "FILE");
        ui_.rect(kLeftX + 40, y + 16, 58, 24, file.package ? theme::AccentDeep : theme::PanelAlt);
        ui_.text_centered(kLeftX + 40 + 29, y + 21, 1, theme::White, badge);

        ui_.text_clipped(kLeftX + 112, y + 14, 2,
                         kLeftW - 112 - 24 - (file.active ? 150 : 0), theme::Text, file.name);

        const std::string size_text =
            file.full_size > file.size
                ? format_bytes(file.size) + " of " + format_bytes(file.full_size)
                : format_bytes(file.size);
        ui_.text(kLeftX + 112, y + 44, 1, theme::TextDim, size_text);

        if (file.active)
        {
            ui_.rect(kLeftX + kLeftW - 24 - 132, y + 14, 132, 26, theme::Warning);
            ui_.text_centered(kLeftX + kLeftW - 24 - 66, y + 18, 1, theme::Background, "ACTIVE");
            ui_.text_right(kLeftX + kLeftW - 24, y + 44, 1, theme::Warning, "download in progress");
        }
        else
        {
            ui_.text_right(kLeftX + kLeftW - 24, y + 44, 1, theme::TextFaint, "ok to delete");
        }
    }

    if (static_cast<int>(files_.files.size()) > visible_rows)
        ui_.text_right(kLeftX + kLeftW - 24, kPanelY + kPanelH - 34, 1, theme::TextFaint,
                       std::to_string(file_selected_ + 1) + " / " +
                           std::to_string(files_.files.size()));

    // Armed deletion prompt.
    if (!confirm_file_delete_.empty() && now_ms() < confirm_file_until_)
    {
        ui_.rect(kLeftX + 16, kPanelY + kPanelH - 66, kLeftW - 32, 44, theme::Danger);
        ui_.text_centered(kLeftX + kLeftW / 2, kPanelY + kPanelH - 54, 1, theme::White,
                          "Press [CIRCLE] again to permanently delete " + confirm_file_delete_);
    }
}

void Application::render()
{
    ui_.begin(theme::Background);

    if (mode_ == InputMode::Keyboard)
    {
        render_keyboard();
        ui_.present();
        return;
    }

    render_header();

    if (view_ == MainView::Files)
        render_files();
    else
        render_jobs();

    render_side_panel();
    render_footer();

    if (clear_confirm_.open)
        render_clear_confirm();

    ui_.present();
}

// ---------------------------------------------------------------------------
// Main loop
// ---------------------------------------------------------------------------
int Application::run()
{
    uint64_t last_frame = 0;

    boot_log_note("main loop entered");

    for (;;)
    {
        ++frame_index_;

        try
        {
            refresh_pad();
            handle_input(pad_buttons_);

            poll_ime();
            poll_system_service();

            if (view_ == MainView::Files)
                refresh_files(false);

            // Cheap no-op once the splash is gone; retries after a transient
            // HideSplashScreen failure otherwise.
            reveal_dashboard();
            refresh_plugin_status_from_log();

            if (client_mode_)
            {
                poll_client_status();
            }
            else if (now_ms() - jobs_refresh_at_ > 120)
            {
                jobs_ = engine_.jobs();
                jobs_refresh_at_ = now_ms();
                if (selected_ >= static_cast<int>(jobs_.size()))
                    selected_ = jobs_.empty() ? 0 : static_cast<int>(jobs_.size()) - 1;
            }

            render();

            if (!first_frame_done_)
            {
                first_frame_done_ = true;
                boot_log_note("first dashboard frame presented");

                // The frame is on screen now, so dismiss the boot splash.
                reveal_dashboard();
            }
            else if (frame_index_ <= 12)
            {
                // Frame-by-frame trace for the first ~250 ms: enough to tell a
                // rendering fault apart from a background-thread fault.
                boot_log_note("frame %d completed (%.1f ms uptime)", static_cast<int>(frame_index_),
                              static_cast<double>(now_ms() - started_at_));
            }
            else if (frame_index_ == 60 || frame_index_ == 300 ||
                     (frame_index_ % 18000) == 0)
            {
                // Milestones rather than every frame: ~1 s, ~6 s, then roughly
                // every six minutes, so the boot trace grows slowly and flash
                // writes stay rare.
                boot_log_note("frame %d completed (%llu s uptime)",
                              static_cast<int>(frame_index_),
                              static_cast<unsigned long long>((now_ms() - started_at_) / 1000));
            }
        }
        catch (const std::exception &error)
        {
            ++frame_exceptions_;
            if (frame_exceptions_ <= 5)
                boot_log("[!] frame %d threw %s: %s", static_cast<int>(frame_index_),
                         pretty_type_name(typeid(error).name()).c_str(), error.what());

            // Keep the dashboard alive: a bad frame must not kill the app.
            sceKernelUsleep(100 * 1000);
        }
        catch (...)
        {
            ++frame_exceptions_;
            if (frame_exceptions_ <= 5)
                boot_log("[!] frame %d threw an unknown exception", static_cast<int>(frame_index_));

            sceKernelUsleep(100 * 1000);
        }

        // ~50 fps is plenty for a dashboard and keeps CPU fan noise down.
        const uint64_t frame_start = now_ms();
        const uint64_t elapsed = frame_start - last_frame;
        if (elapsed < 20)
            sceKernelUsleep(static_cast<unsigned>(20 - elapsed) * 1000);
        last_frame = now_ms();
    }

    return 0;
}

} // namespace

// ---------------------------------------------------------------------------
// Entry point
// ---------------------------------------------------------------------------
namespace {

// If anything throws where it should not (thread creation, allocation, a
// library wrapper), the console would otherwise abort with CE-34878-0 and no
// explanation. Record the concrete exception type and message first, then let
// the runtime do what it must.
void oribus_terminate_handler()
{
    boot_log("[!] std::terminate invoked");

    // The MaskRay/cxxabi hook reports the type even when the exception is not a
    // std::exception subclass.
    const std::type_info *active = abi::__cxa_current_exception_type();
    if (active != nullptr)
        boot_log("[!] active exception type: %s", pretty_type_name(active->name()).c_str());

    const std::exception_ptr current = std::current_exception();

    if (current)
    {
        try
        {
            std::rethrow_exception(current);
        }
        catch (const std::exception &error)
        {
            boot_log("[!] exception class: %s", pretty_type_name(typeid(error).name()).c_str());
            boot_log("[!] exception what(): %s", error.what());
        }
        catch (const std::string &text)
        {
            boot_log("[!] thrown std::string: %s", text.c_str());
        }
        catch (const char *text)
        {
            boot_log("[!] thrown C string: %s", text != nullptr ? text : "(null)");
        }
        catch (...)
        {
            boot_log("[!] thrown non-std exception (see active exception type above)");
        }
    }
    else
    {
        // Typical causes: a noexcept violation, a joinable thread being
        // destroyed, or an explicit std::terminate() from a library.
        boot_log("[!] no active exception: noexcept violation, joinable thread destroyed, "
                 "or an explicit terminate() inside libc/libc++");
    }

    boot_log_close();
    abort();
}

} // namespace

int main(void)
{
    // First instruction: open the boot trace. Everything after this point is
    // recorded, so a hardware hang identifies the exact call that killed the
    // process (the file survives because it is flushed after every line).
    // Unbuffered stdio before anything writes to the stream (C99 forbids
    // setvbuf() after the first I/O operation on it).
    setvbuf(stdout, nullptr, _IONBF, 0);

    boot_log_open();
    boot_log_note("main started (OribusDM %s, title %s)", kAppVersion, kTitleId);

    std::set_terminate(&oribus_terminate_handler);

    // Heap allocation keeps the main thread stack free for the libc++/firmware
    // call chain; a failed allocation is reported instead of throwing.
    Application *app = new (std::nothrow) Application();
    if (app == nullptr)
    {
        boot_log("[1] Application allocation failed, aborting");
        boot_log_close();
        return 1;
    }
    boot_log("Application constructed");

    bool ok = false;
    try
    {
        ok = app->initialise();
    }
    catch (const std::exception &error)
    {
        boot_log("[!] exception during initialise(): %s", error.what());
        ok = false;
    }
    catch (...)
    {
        boot_log("[!] unknown exception during initialise()");
        ok = false;
    }

    boot_log_note("initialise() -> %s", ok ? "true" : "false");

    if (!ok)
    {
        boot_log("[!] entering failure screen");
        app->run_failure_screen();
        return 1;
    }

    boot_log_note("entering main loop");
    try
    {
        return app->run();
    }
    catch (const std::exception &error)
    {
        boot_log("[!] exception in the main loop: %s", error.what());
    }
    catch (...)
    {
        boot_log("[!] unknown exception in the main loop");
    }

    app->run_failure_screen();
    return 1;
}
