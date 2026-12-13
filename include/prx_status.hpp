/* OribusDM - PS4 download manager
 * prx_status.hpp - one-line on-console PRX diagnostic for the TV HUD.
 *
 * The background plugin cannot show a console UI, so module_start writes the
 * detected host process/title, the guard verdict and whether the :8080 server
 * actually started to /data/pkg/.oribusdm_prx.log. The .pkg app reads that line
 * and surfaces it in the HUD's "Background Plugin:" status without FTP.
 *
 * Header-only so the host suite can test formatting, parsing and HUD wording.
 */
#ifndef ORIBUS_PRX_STATUS_HPP
#define ORIBUS_PRX_STATUS_HPP

#include <cstdlib>
#include <string>

#include "oribus.hpp"
#include "prx_guard.hpp"

namespace oribus {

constexpr const char *kPrxStatusPath = "/data/pkg/.oribusdm_prx.log";

struct PrxStatusInfo
{
    std::string version;
    std::string process_name;
    std::string title_id;
    std::string verdict;
    int pid = 0;
    bool server_running = false;
};

inline bool prx_status_equals_ci(const std::string &left, const std::string &right)
{
    return to_lower(trim(left)) == to_lower(trim(right));
}

inline std::string prx_status_clean(const std::string &value)
{
    std::string out;
    out.reserve(value.size());
    for (char ch : value)
    {
        if (ch == '\r' || ch == '\n' || ch == '|')
            out.push_back(' ');
        else
            out.push_back(ch);
    }
    return trim(out);
}

inline std::string prx_status_value_or_dash(const std::string &value)
{
    const std::string clean = prx_status_clean(value);
    return clean.empty() ? std::string("-") : clean;
}

inline std::string format_prx_status_line(const PrxStatusInfo &info)
{
    const std::string version = prx_status_value_or_dash(
        info.version.empty() ? std::string(kAppVersion) : info.version);

    return "OribusDM.prx v" + version +
           " | process=" + prx_status_value_or_dash(info.process_name) +
           " | title=" + prx_status_value_or_dash(info.title_id) +
           " | verdict=" + prx_status_value_or_dash(info.verdict) +
           " | pid=" + (info.pid > 0 ? std::to_string(info.pid) : std::string("-")) +
           " | server=" + (info.server_running ? "running" : "not-started");
}

inline bool parse_prx_status_line(const std::string &text, PrxStatusInfo &info)
{
    info = PrxStatusInfo();

    const size_t end = text.find('\n');
    const std::string line = trim(text.substr(0, end == std::string::npos ? text.size() : end));
    if (line.empty())
        return false;

    bool found = false;
    for (const std::string &raw_field : split(line, '|'))
    {
        const std::string field = trim(raw_field);
        const size_t equals = field.find('=');
        if (equals == std::string::npos)
            continue;

        const std::string key = to_lower(trim(field.substr(0, equals)));
        const std::string value = trim(field.substr(equals + 1));
        const std::string normalised = (value == "-") ? std::string() : value;

        if (key == "process")
        {
            info.process_name = normalised;
            found = true;
        }
        else if (key == "title")
        {
            info.title_id = normalised;
            found = true;
        }
        else if (key == "verdict")
        {
            info.verdict = normalised;
            found = true;
        }
        else if (key == "server")
        {
            info.server_running = prx_status_equals_ci(normalised, "running");
            found = true;
        }
        else if (key == "pid")
        {
            info.pid = atoi(normalised.c_str());
        }
        else if (key == "version")
        {
            info.version = normalised;
        }
    }

    return found;
}

inline bool write_prx_status_line(const std::string &path, const PrxStatusInfo &info)
{
    const std::string directory = path_dirname(path);
    if (!directory.empty())
        make_dirs(directory);

    return write_text_file(path, format_prx_status_line(info) + "\n");
}

inline std::string prx_status_host_label(const PrxStatusInfo &info)
{
    std::string who = trim(info.process_name);
    if (who.empty() || prx_status_equals_ci(who, "eboot.bin") || prx_status_equals_ci(who, "unknown"))
        who = trim(info.title_id);
    if (who.empty())
        who = "unknown";
    return who;
}

inline std::string prx_status_host_label_with_pid(const PrxStatusInfo &info)
{
    std::string label = prx_status_host_label(info);
    if (info.pid > 0)
        label += " (PID " + std::to_string(info.pid) + ")";
    return label;
}

// v1.0.38 TV HUD mode line. Standalone means this app owns :8080 and the PRX is
// not running; a running PRX is loaded with the BinLoader :9090 payload.
inline std::string tv_mode_status_line(bool prx_active)
{
    return prx_active ? "Mode: Active (:8080) | Background PRX: serving"
                      : "Mode: Standalone (:8080) | Background PRX: Ready for :9090 payload";
}

inline std::string prx_status_hud_detail(const PrxStatusInfo &info)
{
    return prx_status_host_label_with_pid(info) +
           (info.server_running ? ", :8080" : ", no :8080");
}

inline std::string prx_status_hud_text(bool active, bool installed, bool reboot_required,
                                       bool have_log, const PrxStatusInfo &info)
{
    (void)reboot_required;
    const std::string detail = prx_status_hud_detail(info);

    if (active)
    {
        // A successful :8080 probe is authoritative: show the SceShellUI PID
        // that owns the listener, e.g. "Active - SceShellUI (PID 42), :8080".
        return have_log ? "Active - " + prx_status_host_label_with_pid(info) + ", :8080"
                        : "Active - :8080";
    }

    if (have_log && info.server_running)
        return "Active in log - " + detail;

    if (have_log)
        return std::string(installed ? "Installed" : "Not installed") +
               " - last PRX: " + detail;

    if (installed)
        return "Installed (active in ShellUI / games)";
    return "Not installed";
}

} // namespace oribus

#endif // ORIBUS_PRX_STATUS_HPP
