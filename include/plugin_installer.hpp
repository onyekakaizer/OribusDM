/* OribusDM - PS4 download manager
 * plugin_installer.hpp - zero-FTP installation of the companion GoldHEN
 *                        background plugin (OribusDM.prx).
 *
 * The .pkg carries the plugin at /app0/assets/OribusDM.prx. On every launch the
 * application compares that bundled copy against
 * /data/GoldHEN/plugins/OribusDM.prx and copies it only when it is missing or
 * byte-different, then ensures the plugin is listed exactly once under
 * [NPXS20001], [SceShellUI] and [ShellUI] in /data/GoldHEN/plugins.ini and
 * removes it from [global] and [default].
 *
 * v1.0.30 registered all five spellings. That made GoldHEN inject the PRX into
 * ORBD00001 and every retail game (CUSA/PPSA), and a plugin load inside those
 * processes is what produced CE-34878-0. v1.0.31 keeps only the ShellUI
 * spellings: GoldHEN now loads the PRX exclusively in SceShellUI, and the
 * OribusDM app starts it there directly through shellui_injector.hpp. The
 * plugin's own host guard still rejects anything but ShellUI as a last resort.
 *
 * All helpers are header-only and parameterised by path so the host test suite
 * can exercise the byte-diff and INI idempotency rules without touching /data.
 */
#ifndef ORIBUS_PLUGIN_INSTALLER_HPP
#define ORIBUS_PLUGIN_INSTALLER_HPP

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "oribus.hpp"

namespace oribus {

constexpr const char *kBundledPluginPath = "/app0/assets/OribusDM.prx";
constexpr const char *kGoldhenPluginsDir = "/data/GoldHEN/plugins/";
constexpr const char *kGoldhenPluginPath = "/data/GoldHEN/plugins/OribusDM.prx";
constexpr const char *kGoldhenPluginsIni = "/data/GoldHEN/plugins.ini";
constexpr const char *kBackgroundPluginName = "OribusDM.prx";

inline bool read_binary_file(const std::string &path, std::vector<uint8_t> &out)
{
    FILE *file = fopen(path.c_str(), "rb");
    if (file == nullptr)
        return false;

    out.clear();
    uint8_t buffer[16 * 1024];
    size_t read_bytes = 0;
    while ((read_bytes = fread(buffer, 1, sizeof(buffer), file)) > 0)
        out.insert(out.end(), buffer, buffer + read_bytes);

    const bool ok = ferror(file) == 0;
    fclose(file);
    return ok;
}

inline bool write_binary_file(const std::string &path, const std::vector<uint8_t> &data)
{
    FILE *file = fopen(path.c_str(), "wb");
    if (file == nullptr)
        return false;

    const size_t written = data.empty() ? 0 : fwrite(data.data(), 1, data.size(), file);
    const bool flushed = fflush(file) == 0;
    fclose(file);
    return written == data.size() && flushed;
}

inline bool binary_files_equal(const std::string &left, const std::string &right)
{
    std::vector<uint8_t> a;
    std::vector<uint8_t> b;
    if (!read_binary_file(left, a) || !read_binary_file(right, b))
        return false;
    return a == b;
}

enum class PluginInstallAction
{
    NoSource = 0,
    UpToDate,
    Copied
};

struct PluginInstallPlan
{
    PluginInstallAction action = PluginInstallAction::NoSource;
    bool source_exists = false;
    bool destination_exists = false;
    uint64_t source_size = 0;
    uint64_t destination_size = 0;
};

// Decide whether the bundled plugin must be copied. Missing destination and any
// byte/size difference both require a copy; an identical file is a no-op.
inline PluginInstallPlan plan_plugin_install(const std::string &source, const std::string &destination)
{
    PluginInstallPlan plan;

    std::vector<uint8_t> source_bytes;
    if (!read_binary_file(source, source_bytes) || source_bytes.empty())
        return plan;

    plan.source_exists = true;
    plan.source_size = source_bytes.size();

    std::vector<uint8_t> destination_bytes;
    if (!read_binary_file(destination, destination_bytes))
    {
        plan.action = PluginInstallAction::Copied;
        return plan;
    }

    plan.destination_exists = true;
    plan.destination_size = destination_bytes.size();
    plan.action = (source_bytes == destination_bytes) ? PluginInstallAction::UpToDate
                                                      : PluginInstallAction::Copied;
    return plan;
}

// True when the trimmed line is a plugin entry for `entry` (optionally followed
// by whitespace and an argument, e.g. "path --flag").
inline bool plugins_ini_line_is_entry(const std::string &line, const std::string &entry)
{
    const std::string trimmed = trim(line);
    if (trimmed.empty() || trimmed[0] == '#' || trimmed[0] == ';')
        return false;

    if (trimmed.size() < entry.size() || trimmed.compare(0, entry.size(), entry) != 0)
        return false;

    if (trimmed.size() == entry.size())
        return true;

    const char next = trimmed[entry.size()];
    return next == ' ' || next == '\t' || next == '\r';
}

inline bool plugins_ini_is_section(const std::string &line, const std::string &name)
{
    const std::string trimmed = trim(line);
    if (trimmed.size() < 3 || trimmed.front() != '[' || trimmed.back() != ']')
        return false;
    return to_lower(trim(trimmed.substr(1, trimmed.size() - 2))) == to_lower(name);
}

// GoldHEN resolves plugin sections both by Title ID and by keyword. v1.0.31
// registers exactly the three ShellUI spellings:
//   [NPXS20001]  the PS4 home screen (SceShellUI) matched by Title ID,
//   [SceShellUI] the explicit ShellUI keyword used by current GoldHEN builds,
//   [ShellUI]    the legacy ShellUI spelling still shipped by some builds.
// [global] and [default] are deliberately NOT used: they inject the PRX into
// ORBD00001 and retail games, which is the CE-34878-0 crash this release fixes.
// They are also purged when an older OribusDM left an entry behind.
constexpr const char *kGoldhenShellTitleSection = "NPXS20001";
constexpr const char *kGoldhenPluginSection = "SceShellUI";
constexpr const char *kGoldhenPluginSectionLegacy = "ShellUI";
constexpr const char *kGoldhenGlobalSection = "global";
constexpr const char *kGoldhenDefaultSection = "default";

// Sections that must never carry the plugin entry (games / ORBD00001).
constexpr const char *kGoldhenForbiddenSections[] = {
    kGoldhenGlobalSection,
};

// v1.0.34: [default] is allowed again, but only for a PRX that carries the
// strict prx_guard and no .init_array constructor (v1.0.31+). Those builds
// return 0 immediately in ORBD00001 and games, so a [default]-only GoldHEN can
// load the plugin into NPXS20001 without CE-34878-0 risk. src/prx_main.cpp
// embeds this exact marker.
constexpr const char *kSafePrxMarker = "ORIBUSDM_SAFE_PRX_v1.0.31+";

inline bool prx_bytes_have_safe_marker(const std::vector<uint8_t> &bytes)
{
    const size_t marker_size = std::char_traits<char>::length(kSafePrxMarker);
    if (marker_size == 0 || bytes.size() < marker_size)
        return false;

    return std::search(bytes.begin(), bytes.end(), kSafePrxMarker,
                       kSafePrxMarker + marker_size) != bytes.end();
}

inline bool prx_file_is_safe(const std::string &path)
{
    std::vector<uint8_t> bytes;
    return read_binary_file(path, bytes) && prx_bytes_have_safe_marker(bytes);
}

// Ensure `entry` appears exactly once under `target_section`. An optional
// `purge_section` removes it from another section when a caller explicitly
// requests migration; the universal registration below never does. Comments,
// unrelated entries and all other sections are preserved. Running the function
// twice produces a byte-identical string.
inline std::string ensure_plugins_ini_entry(
    const std::string &content, const std::string &entry,
    const std::string &target_section = kGoldhenPluginSection,
    const std::string &purge_section = std::string())
{
    std::vector<std::string> lines;
    std::string current;
    for (char ch : content)
    {
        if (ch == '\n')
        {
            if (!current.empty() && current.back() == '\r')
                current.pop_back();
            lines.push_back(current);
            current.clear();
        }
        else
        {
            current.push_back(ch);
        }
    }
    if (!current.empty())
    {
        if (current.back() == '\r')
            current.pop_back();
        lines.push_back(current);
    }

    const std::string target = to_lower(trim(target_section));
    const std::string purge = to_lower(trim(purge_section));

    std::vector<std::string> output;
    output.reserve(lines.size() + 3);

    std::string in_section;
    bool saw_target = false;
    bool inserted = false;

    for (const std::string &line : lines)
    {
        const std::string trimmed = trim(line);
        const bool is_section =
            trimmed.size() >= 2 && trimmed.front() == '[' && trimmed.back() == ']';

        if (is_section)
        {
            if (in_section == target && !inserted)
            {
                output.push_back(entry);
                inserted = true;
            }

            in_section = to_lower(trim(trimmed.substr(1, trimmed.size() - 2)));
            if (in_section == target)
                saw_target = true;

            output.push_back(line);
            continue;
        }

        if (in_section == target && plugins_ini_line_is_entry(line, entry))
        {
            if (!inserted)
            {
                // Keep the first occurrence exactly where the user put it.
                output.push_back(line);
                inserted = true;
            }
            // Drop every duplicate under the target section.
            continue;
        }

        if (!purge.empty() && in_section == purge && plugins_ini_line_is_entry(line, entry))
        {
            // Optional cleanup for callers that explicitly request a purge.
            continue;
        }

        output.push_back(line);
    }

    if (in_section == target && !inserted)
    {
        output.push_back(entry);
        inserted = true;
    }

    if (!saw_target)
    {
        output.push_back(std::string("[") + target_section + "]");
        output.push_back(entry);
    }

    // Normalise to one trailing newline (but never add one to an empty file).
    while (!output.empty() && trim(output.back()).empty())
        output.pop_back();

    std::string result;
    for (const std::string &line : output)
    {
        result += line;
        result.push_back('\n');
    }
    return result;
}

// Remove every occurrence of `entry` from `section`, preserving the section
// header, its other plugins, comments and every other section byte-for-byte.
// Running it twice produces a byte-identical file.
inline std::string remove_plugins_ini_entry_from_section(const std::string &content,
                                                          const std::string &entry,
                                                          const std::string &section)
{
    std::vector<std::string> lines;
    std::string current;
    for (char ch : content)
    {
        if (ch == '\n')
        {
            if (!current.empty() && current.back() == '\r')
                current.pop_back();
            lines.push_back(current);
            current.clear();
        }
        else
        {
            current.push_back(ch);
        }
    }
    if (!current.empty())
    {
        if (current.back() == '\r')
            current.pop_back();
        lines.push_back(current);
    }

    const std::string target = to_lower(trim(section));

    std::vector<std::string> output;
    output.reserve(lines.size());

    std::string in_section;
    for (const std::string &line : lines)
    {
        const std::string trimmed = trim(line);
        const bool is_section =
            trimmed.size() >= 2 && trimmed.front() == '[' && trimmed.back() == ']';

        if (is_section)
        {
            in_section = to_lower(trim(trimmed.substr(1, trimmed.size() - 2)));
            output.push_back(line);
            continue;
        }

        if (in_section == target && plugins_ini_line_is_entry(line, entry))
            continue;

        output.push_back(line);
    }

    while (!output.empty() && trim(output.back()).empty())
        output.pop_back();

    std::string result;
    for (const std::string &line : output)
    {
        result += line;
        result.push_back('\n');
    }
    return result;
}

// Register once under [NPXS20001] (first), [SceShellUI] and [ShellUI]. Then:
//   - allow_default == true  -> also ensure [default], for a marker-verified
//     safe PRX on GoldHEN builds that only dispatch [default];
//   - allow_default == false -> remove it from [default].
// The entry is always removed from [global]. Every other section, plugin and
// comment is preserved, and running the helper twice is byte-identical.
inline std::string ensure_plugins_ini_entry_all(const std::string &content,
                                                 const std::string &entry,
                                                 bool allow_default = false)
{
    static constexpr const char *const kSections[] = {
        kGoldhenShellTitleSection,     // NPXS20001 (SceShellUI by Title ID)
        kGoldhenPluginSection,         // SceShellUI
        kGoldhenPluginSectionLegacy,   // ShellUI
    };

    std::string updated = content;
    for (const char *section : kSections)
        updated = ensure_plugins_ini_entry(updated, entry, section, std::string());

    if (allow_default)
        updated = ensure_plugins_ini_entry(updated, entry, kGoldhenDefaultSection,
                                           std::string());
    else
        updated = remove_plugins_ini_entry_from_section(updated, entry,
                                                        kGoldhenDefaultSection);

    for (const char *section : kGoldhenForbiddenSections)
        updated = remove_plugins_ini_entry_from_section(updated, entry, section);

    return updated;
}

struct PluginInstallResult
{
    bool ok = false;
    bool copied = false;
    bool up_to_date = false;
    bool reboot_required = false;
    bool ini_updated = false;
    bool source_found = false;
    std::string source;
    std::string destination;
    std::string status;
    std::string detail;
};

// The single status line shown on the TV HUD and in the web UI.
inline std::string background_plugin_status_text(bool active, bool installed,
                                                 bool reboot_required)
{
    if (active)
    {
        return reboot_required
                   ? "Background Plugin: Active (reboot to load the update)"
                   : "Background Plugin: Active";
    }
    if (installed)
        return "Installed (reboot once to enable)";
    return "Background Plugin: Not installed";
}

// Copy the bundled PRX when needed and make plugins.ini idempotently correct.
// `source` / `destination` / `ini` are parameterised for the host tests.
inline PluginInstallResult install_background_plugin_at(const std::string &source,
                                                         const std::string &destination,
                                                         const std::string &ini,
                                                         bool write_changes = true)
{
    PluginInstallResult result;
    result.source = source;
    result.destination = destination;

    std::vector<uint8_t> source_bytes;
    if (!read_binary_file(source, source_bytes) || source_bytes.empty())
    {
        result.status = "Background Plugin: bundled OribusDM.prx is missing";
        result.detail = "expected at " + source;
        return result;
    }
    result.source_found = true;

    std::vector<uint8_t> destination_bytes;
    const bool destination_exists = read_binary_file(destination, destination_bytes);
    const bool differs = !destination_exists || destination_bytes != source_bytes;

    if (differs && write_changes)
    {
        const std::string directory = path_dirname(destination);
        make_dirs(directory);

        const std::string temporary = destination + ".tmp";
        if (!write_binary_file(temporary, source_bytes))
        {
            remove_file(temporary);
            result.status = "Background Plugin: could not write " + destination;
            result.detail = "copy failed";
            return result;
        }

        if (!rename_file(temporary, destination))
        {
            remove_file(temporary);
            result.status = "Background Plugin: could not replace " + destination;
            result.detail = "rename failed";
            return result;
        }

        result.copied = true;
        result.reboot_required = true;
    }
    else if (differs)
    {
        result.copied = true;
        result.reboot_required = true;
    }
    else
    {
        result.up_to_date = true;
    }

    // plugins.ini: [NPXS20001] first, then [SceShellUI]/[ShellUI]. [default] is
    // added only for a marker-verified safe PRX; [global] is always purged.
    // Every other line/section/comment is preserved.
    std::vector<uint8_t> installed_bytes;
    const bool installed_readable = read_binary_file(destination, installed_bytes);
    const bool safe_prx = prx_bytes_have_safe_marker(
        installed_readable ? installed_bytes : source_bytes);

    std::string ini_content;
    const bool ini_exists = read_text_file(ini, ini_content);
    const std::string updated =
        ensure_plugins_ini_entry_all(ini_content, destination, safe_prx);

    if (updated != ini_content)
    {
        result.ini_updated = true;
        if (write_changes)
        {
            make_dirs(path_dirname(ini));

            if (ini_exists)
                write_text_file(ini + ".bak", ini_content);

            const std::string temporary = ini + ".tmp";
            if (!write_text_file(temporary, updated) || !rename_file(temporary, ini))
            {
                remove_file(temporary);
                result.status = "Background Plugin: could not update plugins.ini";
                result.detail = "plugins.ini write failed (" + ini + ")";
                return result;
            }
        }
    }

    result.ok = true;
    result.status = background_plugin_status_text(false, true, result.reboot_required);
    if (result.up_to_date)
        result.detail = "bundled and installed plugin are identical";
    else
        result.detail = result.copied ? "installed the bundled plugin" : "plugin already current";
    return result;
}

// Default-path wrapper used by main.cpp.
inline PluginInstallResult install_background_plugin(bool write_changes = true)
{
    return install_background_plugin_at(kBundledPluginPath, kGoldhenPluginPath,
                                        kGoldhenPluginsIni, write_changes);
}

} // namespace oribus

#endif // ORIBUS_PLUGIN_INSTALLER_HPP
