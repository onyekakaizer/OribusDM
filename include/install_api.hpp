/* OribusDM - PS4 download manager
 * install_api.hpp - saved-file PKG installation and Auto-Install settings.
 *
 * v1.0.26 adds two browser-facing features that share these pure helpers:
 *
 *   POST /api/install  {"path":"/data/pkg/Game.pkg"}  or  {"filename":"Game.pkg"}
 *     Resolve strictly inside /data/pkg/ and /mnt/usb0/pkg/ (plus usb1 when
 *     present), reject ".." / absolute paths outside those roots, require a
 *     regular *.pkg file, then hand it to BGFT.
 *
 *   POST /api/settings {"auto_install_pkgs":true}
 *     Persist the Auto-Install Completed PKGs toggle in
 *     /data/pkg/.oribusdm.conf and expose it through /api/status.
 *
 * Header-only so the host suite can exercise resolution, traversal rejection,
 * persistence and the once-only completion trigger without a console.
 */
#ifndef ORIBUS_INSTALL_API_HPP
#define ORIBUS_INSTALL_API_HPP

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "http_util.hpp"
#include "oribus.hpp"
#include "pkg_header.hpp"

namespace oribus {

constexpr const char *kAutoInstallConfigPath = "/data/pkg/.oribusdm.conf";

// ---------------------------------------------------------------------------
// Auto-Install persistence
// ---------------------------------------------------------------------------
struct AutoInstallConfig
{
    bool enabled = false;
};

inline bool parse_auto_install_bool(const std::string &raw, bool &value)
{
    const std::string text = to_lower(trim(raw));
    if (text == "1" || text == "true" || text == "yes" || text == "on")
    {
        value = true;
        return true;
    }
    if (text == "0" || text == "false" || text == "no" || text == "off")
    {
        value = false;
        return true;
    }
    return false;
}

inline bool parse_auto_install_config(const std::string &text, AutoInstallConfig &config)
{
    config = AutoInstallConfig();

    bool found = false;
    for (const std::string &raw_line : split(text, '\n'))
    {
        const std::string line = trim(raw_line);
        if (line.empty() || line[0] == '#' || line[0] == ';')
            continue;

        const size_t equals = line.find('=');
        if (equals == std::string::npos)
            continue;

        const std::string key = to_lower(trim(line.substr(0, equals)));
        const std::string value = trim(line.substr(equals + 1));

        if (key != "auto_install_pkgs" && key != "auto_install" && key != "autoinstall")
            continue;

        bool parsed = false;
        if (parse_auto_install_bool(value, parsed))
        {
            config.enabled = parsed;
            found = true;
        }
    }

    return found;
}

inline std::string serialize_auto_install_config(const AutoInstallConfig &config)
{
    return std::string("# OribusDM settings\nversion=1\nauto_install_pkgs=") +
           (config.enabled ? "1" : "0") + "\n";
}

inline bool load_auto_install_config(const std::string &path, AutoInstallConfig &config)
{
    config = AutoInstallConfig();

    std::string text;
    if (!read_text_file(path, text))
        return false;

    parse_auto_install_config(text, config);
    return true;
}

inline bool save_auto_install_config(const std::string &path, const AutoInstallConfig &config,
                                     std::string *error = nullptr)
{
    const std::string directory = path_dirname(path);
    if (!directory.empty() && !make_dirs(directory))
    {
        if (error != nullptr)
            *error = "could not create " + directory;
        return false;
    }

    const std::string temporary = path + ".tmp";
    if (!write_text_file(temporary, serialize_auto_install_config(config)) ||
        !rename_file(temporary, path))
    {
        remove_file(temporary);
        if (error != nullptr)
            *error = "could not write " + path;
        return false;
    }

    return true;
}

// JSON fragment shared by /api/status and /api/settings responses.
inline std::string auto_install_settings_json(bool enabled)
{
    return std::string("\"settings\":{\"auto_install_pkgs\":") +
           (enabled ? "true" : "false") + "}";
}

// Parse {"auto_install_pkgs":true}, {"auto_install":1} or {"enabled":"on"}.
inline bool parse_auto_install_toggle(const std::string &body, bool &enabled,
                                      std::string &error)
{
    static const char *const kKeys[] = {"auto_install_pkgs", "auto_install", "enabled"};

    for (const char *key : kKeys)
    {
        const std::string needle = std::string("\"") + key + "\"";
        size_t pos = body.find(needle);
        if (pos == std::string::npos)
            continue;

        pos += needle.size();
        while (pos < body.size() &&
               (body[pos] == ' ' || body[pos] == '\t' || body[pos] == '\n' ||
                body[pos] == '\r'))
        {
            ++pos;
        }

        if (pos >= body.size() || body[pos] != ':')
            continue;
        ++pos;

        while (pos < body.size() &&
               (body[pos] == ' ' || body[pos] == '\t' || body[pos] == '\n' ||
                body[pos] == '\r'))
        {
            ++pos;
        }

        if (pos < body.size() && body[pos] == '"')
        {
            ++pos;
            const size_t end = body.find('"', pos);
            if (end == std::string::npos)
                break;

            if (parse_auto_install_bool(body.substr(pos, end - pos), enabled))
                return true;
            break;
        }

        size_t end = pos;
        while (end < body.size() && body[end] != ',' && body[end] != '}' &&
               body[end] != ' ' && body[end] != '\t' && body[end] != '\n' &&
               body[end] != '\r')
        {
            ++end;
        }

        if (parse_auto_install_bool(body.substr(pos, end - pos), enabled))
            return true;
        break;
    }

    error = "missing auto_install_pkgs";
    return false;
}

// ---------------------------------------------------------------------------
// Saved-file path resolution
// ---------------------------------------------------------------------------
struct SavedPkgRoots
{
    std::string data = "/data/pkg/";
    std::string usb0 = "/mnt/usb0/pkg/";
    std::string usb1 = "/mnt/usb1/pkg/";
    // The downloader's USB target is the mount root (/mnt/usb0), while some
    // users keep packages in a pkg/ subfolder. Both are console-local save
    // roots; neither permits an escape above the stick.
    std::string usb0_flat = "/mnt/usb0/";
    std::string usb1_flat = "/mnt/usb1/";
};

struct SavedPkgResolution
{
    int status = 400;   // 0 = resolvable, 400 = invalid, 404 = missing
    std::string path;
    std::string filename;
    std::string error;
};

inline bool has_pkg_extension(const std::string &path)
{
    if (path.size() <= 4 || path[path.size() - 4] != '.')
        return false;
    return ends_with_ci(path, ".pkg");
}

// Lexically normalise an absolute path. Any ".." component is rejected
// outright (even when it would resolve back inside a root), and backslashes are
// never treated as separators on Orbis.
inline bool normalize_saved_path(const std::string &input, std::string &out,
                                 std::string &error)
{
    if (input.empty())
    {
        error = "missing path";
        return false;
    }
    if (input.find('\\') != std::string::npos)
    {
        error = "invalid characters in path";
        return false;
    }
    if (input[0] != '/')
    {
        error = "path must be absolute or relative to the save folder";
        return false;
    }

    std::vector<std::string> parts;
    size_t start = 1;
    while (start <= input.size())
    {
        const size_t slash = input.find('/', start);
        const std::string part =
            input.substr(start, (slash == std::string::npos ? input.size() : slash) - start);

        if (part == "..")
        {
            error = "path traversal is not allowed";
            return false;
        }
        if (!part.empty() && part != ".")
            parts.push_back(part);

        if (slash == std::string::npos)
            break;
        start = slash + 1;
    }

    if (parts.empty())
    {
        error = "path is empty";
        return false;
    }

    out = "/";
    for (size_t i = 0; i < parts.size(); ++i)
    {
        if (i > 0)
            out += '/';
        out += parts[i];
    }
    return true;
}

inline std::string normalize_root(const std::string &root)
{
    std::string normalised;
    std::string ignored;
    if (!normalize_saved_path(root, normalised, ignored))
        return std::string();

    if (normalised.empty() || normalised.back() != '/')
        normalised += '/';
    return normalised;
}

inline bool path_inside_root(const std::string &candidate, const std::string &root)
{
    const std::string prefix = normalize_root(root);
    return !prefix.empty() && candidate.size() > prefix.size() &&
           candidate.compare(0, prefix.size(), prefix) == 0;
}

inline std::vector<std::string> saved_pkg_root_list(const SavedPkgRoots &roots)
{
    std::vector<std::string> list;
    if (!roots.data.empty())
        list.push_back(roots.data);
    if (!roots.usb0.empty())
        list.push_back(roots.usb0);
    if (!roots.usb1.empty())
        list.push_back(roots.usb1);
    if (!roots.usb0_flat.empty())
        list.push_back(roots.usb0_flat);
    if (!roots.usb1_flat.empty())
        list.push_back(roots.usb1_flat);
    return list;
}

inline bool valid_pkg_filename_component(const std::string &filename)
{
    if (filename.empty() || filename == "." || filename == "..")
        return false;
    if (filename.find('/') != std::string::npos || filename.find('\\') != std::string::npos)
        return false;
    return has_pkg_extension(filename);
}

inline SavedPkgResolution resolve_saved_pkg_request(const std::string &body,
                                                    const SavedPkgRoots &roots = SavedPkgRoots())
{
    SavedPkgResolution result;

    const std::string requested_path = trim(extract_json_string(body, "path"));
    const std::string requested_filename = trim(extract_json_string(body, "filename"));
    const std::vector<std::string> root_list = saved_pkg_root_list(roots);

    if (requested_path.empty() && requested_filename.empty())
    {
        result.status = 400;
        result.error = "missing path or filename";
        return result;
    }

    if (!requested_path.empty())
    {
        if (!has_pkg_extension(requested_path))
        {
            result.status = 400;
            result.error = "only .pkg files can be installed";
            return result;
        }

        std::string candidate;
        std::string normalise_error;

        if (!requested_path.empty() && requested_path[0] == '/')
        {
            if (!normalize_saved_path(requested_path, candidate, normalise_error))
            {
                result.status = 400;
                result.error = normalise_error;
                return result;
            }

            bool inside = false;
            for (const std::string &root : root_list)
                inside = inside || path_inside_root(candidate, root);

            if (!inside)
            {
                result.status = 400;
                result.error = "path is outside the allowed save folders";
                return result;
            }
        }
        else
        {
            // A relative path is anchored to the primary save folder.
            const std::string combined =
                (root_list.empty() ? std::string("/data/pkg/") : root_list.front()) +
                requested_path;
            if (!normalize_saved_path(combined, candidate, normalise_error))
            {
                result.status = 400;
                result.error = normalise_error;
                return result;
            }

            bool inside = false;
            for (const std::string &root : root_list)
                inside = inside || path_inside_root(candidate, root);

            if (!inside)
            {
                result.status = 400;
                result.error = "path is outside the allowed save folders";
                return result;
            }
        }

        if (!file_exists(candidate))
        {
            result.status = 404;
            result.error = "file not found";
            return result;
        }

        result.status = 0;
        result.path = candidate;
        result.filename = path_basename(candidate);
        return result;
    }

    if (!valid_pkg_filename_component(requested_filename))
    {
        result.status = 400;
        result.error = "filename must be a plain .pkg name";
        return result;
    }

    for (const std::string &root : root_list)
    {
        const std::string candidate = normalize_root(root) + requested_filename;
        if (file_exists(candidate))
        {
            result.status = 0;
            result.path = candidate;
            result.filename = requested_filename;
            return result;
        }
    }

    result.status = 404;
    result.filename = requested_filename;
    result.error = "file not found";
    return result;
}

// Read and validate the first 4 KiB of a saved package so BGFT receives real
// content id/title/size metadata rather than values guessed from the name.
inline bool read_saved_pkg_header(const std::string &path, PkgHeaderInfo &out,
                                  std::string &error)
{
    out = PkgHeaderInfo();

    if (!file_exists(path))
    {
        error = "file not found";
        return false;
    }

    FILE *file = fopen(path.c_str(), "rb");
    if (file == nullptr)
    {
        error = "could not open the package";
        return false;
    }

    uint8_t header[4096];
    const size_t length = fread(header, 1, sizeof(header), file);
    fclose(file);

    const uint64_t size = file_size(path);
    out = parse_pkg_header(header, length, size, path_basename(path));
    if (!out.valid)
    {
        error = out.error.empty() ? "not a valid PS4 package" : out.error;
        return false;
    }

    // Never hand a half-downloaded package to BGFT. The header advertises the
    // intended length; a shorter file is still an active/interrupted download.
    if (out.header_package_size != 0 && size < out.header_package_size)
    {
        error = "package is incomplete";
        out = PkgHeaderInfo();
        return false;
    }

    return true;
}

// ---------------------------------------------------------------------------
// Auto-install trigger gate
// ---------------------------------------------------------------------------
// One instance lives in each download Job. It guarantees a completed .pkg is
// offered to BGFT exactly once, even if the completion path is re-entered.
class AutoInstallGate
{
public:
    bool should_attempt(bool enabled, const std::string &path)
    {
        if (attempted_)
            return false;
        if (!enabled || !has_pkg_extension(path))
            return false;

        attempted_ = true;
        return true;
    }

    bool attempted() const { return attempted_; }
    void reset() { attempted_ = false; }

private:
    bool attempted_ = false;
};

} // namespace oribus

#endif // ORIBUS_INSTALL_API_HPP
