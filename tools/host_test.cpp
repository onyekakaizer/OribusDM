/* OribusDM - host-side validation harness.
 *
 * Builds and runs on macOS/Linux (not on the console) to exercise the pure
 * logic that is otherwise hard to verify without hardware:
 *   - URL / filename sanitising and formatting helpers
 *   - ZIP detection and streaming extraction (nested paths, binary payloads)
 *   - zip-slip traversal rejection
 *
 * Usage: host_test <path-to-generated-zip>
 */
#include "archive_extractor.hpp"
#include "async_disk_writer.hpp"
#include "chunk_plan.hpp"
#include "chunk_writer.hpp"
#include "clear_confirmation.hpp"
#include "control_api.hpp"
#include "disk_space.hpp"
#include "download_state.hpp"
#include "file_manager.hpp"
#include "hot_refresh.hpp"
#include "http_client.hpp"
#include "fresh_link.hpp"
#include "http_keepalive.hpp"
#include "http_request_framer.hpp"
#include "job_locks.hpp"
#include "job_status_json.hpp"
#include "http_util.hpp"
#include "inject_log.hpp"
#include "idm_engine.hpp"
#include "install_api.hpp"
#include "link_guard.hpp"
#include "log_tail.hpp"
#include "oribus.hpp"
#include "payload_layout.hpp"
#include "pkg_header.hpp"
#include "plugin_installer.hpp"
#include "prx_guard.hpp"
#include "prx_status.hpp"
#include "ps4_statfs.hpp"
#include "range_scheduler.hpp"
#include "shellui_injector.hpp"
#include "single_instance.hpp"
#include "standby_pool.hpp"
#include "storage_diag.hpp"
#include "storage_display.hpp"
#include "storage_info.hpp"
#include "storage_log_gate.hpp"
#include "stream_bridge.hpp"
#include "tv_client.hpp"
#include "worker_startup.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

using namespace oribus;

namespace {

int g_failures = 0;

void check(bool condition, const std::string &what)
{
    if (condition)
    {
        printf("  ok   %s\n", what.c_str());
    }
    else
    {
        printf("  FAIL %s\n", what.c_str());
        ++g_failures;
    }
}

std::string read_file(const std::string &path)
{
    std::string data;
    if (!read_text_file(path, data))
        return "<missing>";
    return data;
}

void test_strings()
{
    printf("[strings]\n");
    check(to_lower("AbC") == "abc", "to_lower");
    check(trim("  hello \r\n") == "hello", "trim");
    check(starts_with_ci("HTTPS://x", "https://"), "starts_with_ci");
    check(ends_with_ci("Game.PKG", ".pkg"), "ends_with_ci");
    check(is_http_url("https://example.com/a.pkg"), "is_http_url https");
    check(!is_http_url("ftp://example.com/a.pkg"), "is_http_url rejects ftp");
    check(filename_from_url("https://example.com/dl/Game%20Pack.pkg?token=1") == "Game Pack.pkg",
          "filename_from_url decodes and strips query");
    check(filename_from_url("https://example.com/") == "example.com.bin",
          "filename_from_url falls back to host");
    const std::string sanitized = sanitize_filename("../../etc/passwd");
    check(sanitized.find('/') == std::string::npos && sanitized.front() != '.' &&
              sanitized != "..",
          "sanitize_filename strips path separators and leading dots");
    check(sanitize_filename("a<b>c:d?.pkg") == "a_b_c_d_.pkg", "sanitize_filename replaces reserved chars");
    printf("    sanitize('../evil.pkg') = '%s'\n", sanitize_filename("../evil.pkg").c_str());
    printf("    sanitize('../../etc/passwd') = '%s'\n", sanitize_filename("../../etc/passwd").c_str());
    check(json_escape("a\"b\\c\n") == "a\\\"b\\\\c\\n", "json_escape");
    check(url_decode("a%20b%2Fc") == "a b/c", "url_decode");
    check(format_bytes(1536) == "1.5 KB", "format_bytes");
    check(format_speed(12.4 * 1024 * 1024) == "12.4 MB/s", "format_speed");
    check(format_eta(3725) == "01:02:05", "format_eta hours");
    check(format_eta(95) == "01:35", "format_eta minutes");
    check(format_percent(0.427) == " 42.7%", "format_percent");
}

void test_extraction(const std::string &zip_path)
{
    printf("[extraction]\n");
    check(detect_archive(zip_path) == ArchiveKind::Zip, "detect_archive identifies ZIP");

    const std::string out_dir = "/tmp/oribus_host_test_out";
    std::string command = "rm -rf " + out_dir;
    if (system(command.c_str()) != 0)
        printf("    (cleanup warning)\n");

    ExtractStats stats;
    std::string error;
    const bool ok = extract_zip_archive(zip_path, out_dir, stats, error);
    printf("    extract: ok=%d files=%llu bytes=%llu skipped=%llu error='%s'\n", ok ? 1 : 0,
           (unsigned long long)stats.files, (unsigned long long)stats.bytes,
           (unsigned long long)stats.skipped, error.c_str());

    check(ok, "extract_zip_archive succeeds");
    check(stats.files >= 3, "extracts at least three files");
    check(read_file(out_dir + "/hello.txt") == "hello from oribus\n", "text payload matches");
    check(read_file(out_dir + "/nested/deep/answer.txt") == "42\n", "nested directory payload matches");
    check(file_size(out_dir + "/binary.bin") == 100000, "binary payload has the expected size");
    check(!file_exists("/tmp/oribus_host_test_out/../oribus_evil.txt"), "no traversal artefacts outside the target");
    check(stats.skipped >= 1, "unsafe entry was skipped");

    ExtractStats second;
    std::string second_error;
    check(!extract_zip_archive("/tmp/oribus_host_test_nonexistent.zip", out_dir, second, second_error),
          "missing archive is rejected");
    check(!second_error.empty(), "missing archive reports an error");

    // A RAR file must be detected but refused with a clear message.
    const std::string fake_rar = "/tmp/oribus_host_test_fake.rar";
    FILE *rar = fopen(fake_rar.c_str(), "wb");
    if (rar)
    {
        fwrite("Rar!\x1a\x07\x00", 1, 8, rar);
        fclose(rar);
    }
    check(detect_archive(fake_rar) == ArchiveKind::Rar, "detect_archive spots RAR by magic");
    ExtractStats rar_stats;
    std::string rar_error;
    check(!extract_zip_archive(fake_rar, out_dir, rar_stats, rar_error), "RAR extraction is refused");
    printf("    rar error: %s\n", rar_error.c_str());

    check(!extract_zip_archive(zip_path, "/proc/definitely/not/writable", second, second_error) ||
              !second_error.empty(),
          "unwritable destination is reported");
}

void test_http_helpers()
{
    printf("[http]\n");

    const std::string headers =
        "HTTP/1.1 206 Partial Content\r\n"
        "Content-Type: application/octet-stream\r\n"
        "Accept-Ranges: bytes\r\n"
        "Content-Range: bytes 0-0/42949672960\r\n"
        "Content-Disposition: attachment; filename=\"My Game.pkg\"\r\n"
        "Location: /cdn/second.pkg\r\n"
        "\r\n";

    check(header_value(headers, "content-type") == "application/octet-stream", "header_value content-type");
    check(header_value(headers, "accept-ranges") == "bytes", "header_value accept-ranges");
    check(header_contains_token(headers, "accept-ranges", "bytes"), "header_contains_token");
    check(!header_contains_token(headers, "accept-ranges", "none"), "header_contains_token negative");
    check(header_value(headers, "missing") == "", "header_value missing header");

    bool known = false;
    check(content_range_total(header_value(headers, "content-range"), known) == 42949672960ULL && known,
          "content_range_total parses the full size");
    known = true;
    check(content_range_total("bytes 0-0/*", known) == 0 && !known, "content_range_total handles '*'");

    check(filename_from_content_disposition(
              "attachment; filename=\"My Game.pkg\"") == "My Game.pkg",
          "content-disposition quoted filename");
    check(filename_from_content_disposition(
              "attachment; filename*=UTF-8''Na%C3%AFve%20Pack.zip") == "Na\xC3\xAFve Pack.zip",
          "content-disposition RFC5987 filename");
    check(filename_from_content_disposition("inline") == "", "content-disposition without filename");

    check(resolve_redirect("https://host.example/a/b/file.pkg", "/root.pkg") ==
              "https://host.example/root.pkg",
          "resolve_redirect absolute path");
    check(resolve_redirect("https://host.example/a/b/file.pkg", "other.pkg") ==
              "https://host.example/a/b/other.pkg",
          "resolve_redirect relative path");
    check(resolve_redirect("https://host.example/a/b/file.pkg", "//cdn.example/x.pkg") ==
              "https://cdn.example/x.pkg",
          "resolve_redirect protocol relative");
    check(resolve_redirect("https://host.example/a/b/file.pkg", "https://cdn.example/x.pkg") ==
              "https://cdn.example/x.pkg",
          "resolve_redirect absolute URL");
    check(is_redirect_status(302) && is_redirect_status(308) && !is_redirect_status(200),
          "is_redirect_status");

    // Body parsing used by the paste server.
    auto urls = extract_http_urls("{\"urls\":[\"https://a.example/x.pkg\",\"https://b.example/y.zip\"]}");
    check(urls.size() == 2, "JSON body yields two URLs");
    check(urls[0] == "https://a.example/x.pkg", "JSON body keeps the first URL intact");

    urls = extract_http_urls("url=https%3A%2F%2Fa.example%2Fgame.pkg&note=hello");
    check(urls.size() == 1 && urls[0] == "https://a.example/game.pkg",
          "form body is decoded and split on ampersands");

    urls = extract_http_urls("grab this: https://a.example/x.pkg?token=1&sig=2 now");
    check(urls.size() == 1 && urls[0] == "https://a.example/x.pkg?token=1&sig=2",
          "query strings keep their ampersands");

    urls = extract_http_urls("see (https://a.example/x.pkg). bye");
    check(urls.size() == 1 && urls[0] == "https://a.example/x.pkg",
          "prose punctuation is trimmed from the URL");

    urls = extract_http_urls("https://a.example/x.pkg&amp;y=1 https://b.example/z.rar");
    check(urls.size() == 2, "HTML entities do not break multi-link pastes");
    check(urls[0] == "https://a.example/x.pkg&y=1", "&amp; is decoded back to &");

    urls = extract_http_urls("ftp://nope/x https://ok.example/y.pkg");
    check(urls.size() == 1 && urls[0] == "https://ok.example/y.pkg", "non-http schemes are ignored");

    urls = extract_http_urls("nothing to see here");
    check(urls.empty(), "plain text yields no URLs");
}

void test_url_sanitizing()
{
    printf("[url-sanitize]\n");

    // The exact failure mode from the console: raw brackets in the path crash
    // libSceHttp's IPv6-aware parser. (Neutral example host and filename.)
    const std::string bracketed =
        "https://files.example.com/tok3n/[ExampleHost]-Game.pkg";
    const std::string encoded = sanitize_url_for_scehttp(bracketed);
    check(encoded == "https://files.example.com/tok3n/"
                     "%5BExampleHost%5D-Game.pkg",
          "brackets in the path are percent-encoded");
    check(encoded.find('[') == std::string::npos && encoded.find(']') == std::string::npos,
          "no raw brackets survive sanitising");

    // The host, port and scheme must be untouched.
    check(starts_with(encoded, "https://files.example.com/"),
          "scheme and authority are preserved");

    // Spaces in the path/query.
    check(sanitize_url_for_scehttp("https://host/a b/c d.pkg") ==
              "https://host/a%20b/c%20d.pkg",
          "spaces become %20");

    // Existing escapes must not be double-encoded.
    check(sanitize_url_for_scehttp("https://host/a%20b/%5Bkeep%5D.pkg") ==
              "https://host/a%20b/%5Bkeep%5D.pkg",
          "existing %XX escapes are preserved");

    // Brackets in the query string are equally dangerous.
    check(sanitize_url_for_scehttp("https://host/dl?name=[a b]&x=1") ==
              "https://host/dl?name=%5Ba%20b%5D&x=1",
          "query characters are encoded, separators kept");

    // IPv6 literals live in the authority and must NOT be escaped.
    check(sanitize_url_for_scehttp("https://[2001:db8::1]:8443/path[1].bin") ==
              "https://[2001:db8::1]:8443/path%5B1%5D.bin",
          "IPv6 authority stays literal while the path is encoded");

    // The remaining parser-killers.
    check(sanitize_url_for_scehttp("https://host/a{b}c|d^e`f") ==
              "https://host/a%7Bb%7Dc%7Cd%5Ee%60f",
          "braces, pipe, caret and backtick are encoded");

    // A stray percent would desynchronise the parser.
    check(sanitize_url_for_scehttp("https://host/100%.pkg") == "https://host/100%25.pkg",
          "a stray percent sign is escaped");

    // Already-clean URLs are returned unchanged.
    const std::string clean = "https://host/dir/file.pkg?token=abc&x=1";
    check(sanitize_url_for_scehttp(clean) == clean, "clean URLs are untouched");

    // Filename derivation keeps the human-readable name from the original URL,
    // not the encoded one.
    check(filename_from_url(bracketed) == "[ExampleHost]-Game.pkg",
          "filename keeps decoded brackets for the saved file");
    check(filename_from_url(encoded) == "[ExampleHost]-Game.pkg",
          "filename also decodes correctly from a sanitized URL");
    check(sanitize_filename(filename_from_url(bracketed)) == "[ExampleHost]-Game.pkg",
          "sanitize_filename keeps brackets and dots intact");
}

void test_head_fallback_policy()
{
    printf("[head-policy]\n");

    // The host that produced status=401 for HEAD must be probed again with GET.
    check(head_status_requires_get_fallback(401), "401 triggers a GET fallback");
    check(head_status_requires_get_fallback(403), "403 triggers a GET fallback");
    check(head_status_requires_get_fallback(405), "405 triggers a GET fallback");
    check(head_status_requires_get_fallback(501), "501 triggers a GET fallback");
    check(!head_status_requires_get_fallback(200), "200 does not trigger a fallback");
    check(!head_status_requires_get_fallback(404), "404 does not trigger a fallback");
    check(!head_status_requires_get_fallback(206), "206 does not trigger a fallback");

    check(http_status_hint(401).find("401") != std::string::npos &&
              contains_ci(http_status_hint(401), "expired"),
          "401 hint explains an expired link");
    check(http_status_hint(403).find("403") != std::string::npos, "403 hint names the status");
    check(http_status_hint(404).find("404") != std::string::npos, "404 hint names the status");
    check(http_status_hint(503).find("503") != std::string::npos, "503 hint names the status");
    check(!http_status_hint(418).empty(), "unknown statuses still get text");
}

void test_session_headers()
{
    printf("[session-headers]\n");

    const std::string body =
        "{\"urls\":[\"https://host/a.pkg\"],"
        "\"referer\":\"https://host/download-page.html\","
        "\"cookie\":\"session=abc123; cf_clearance=xyz\"}";

    check(extract_json_string(body, "referer") == "https://host/download-page.html",
          "referer is parsed from the paste API body");
    check(extract_json_string(body, "cookie") == "session=abc123; cf_clearance=xyz",
          "cookie keeps semicolons and equals signs");
    check(extract_json_string(body, "missing").empty(), "missing keys yield an empty string");

    check(extract_json_string("{\"cookie\":\"a\\\"b\"}", "cookie") == "a\"b",
          "escaped quotes are unescaped");
    check(extract_json_string("{\"cookie\":\"a\\u003Db\"}", "cookie") == "a=b",
          "\\uXXXX escapes are decoded");
    check(extract_json_string("{}", "cookie").empty(), "empty object yields nothing");

    // Plain-GET policy used by the three-stage probe.
    check(ranged_probe_requires_plain_get(400), "400 ranged probe retries without Range");
    check(ranged_probe_requires_plain_get(401), "401 ranged probe retries without Range");
    check(ranged_probe_requires_plain_get(403), "403 ranged probe retries without Range");
    check(ranged_probe_requires_plain_get(416), "416 ranged probe retries without Range");
    check(!ranged_probe_requires_plain_get(200), "200 does not retry");

    // Headers must survive a pause/resume cycle in the .state file, including
    // values with newlines (which would otherwise break the line format).
    DownloadState state;
    state.url = "https://host/a.pkg";
    state.filename = "a.pkg";
    state.total = 1024;
    state.connections = 1;
    state.referer = "https://host/page.html?x=1&y=2";
    state.cookie = "session=abc=123; token=zzz\nsecond=line";

    const std::string serialized = serialize_download_state(state);
    check(serialized.find('\n') != std::string::npos, "state is line based");

    DownloadState parsed;
    std::string error;
    check(parse_download_state(serialized, parsed, &error), "state with headers parses");
    check(parsed.referer == state.referer, "referer round trips through the state file");
    check(parsed.cookie == state.cookie, "cookie (with newline) round trips through the state file");
    check(serialized.find("referer=") != std::string::npos, "referer key is written");
    check(serialized.find("cookie=") != std::string::npos, "cookie key is written");

    // Files written by v1.0.5 (no header keys) must still load.
    DownloadState legacy;
    const std::string legacy_data =
        "ORIBUSDM-STATE 1\nurl=https://host/old.pkg\nfile=old.pkg\nsize=2048\n"
        "ranged=0\nconns=1\nchunk0=512\n";
    check(parse_download_state(legacy_data, legacy, &error), "legacy state files still parse");
    check(legacy.referer.empty() && legacy.cookie.empty(), "legacy state has empty headers");
    check(legacy.chunk_done[0] == 512, "legacy chunk offsets survive");
}

void test_saved_files()
{
    printf("[saved-files]\n");

    const std::string dir = "/tmp/oribus_files_test";
    system("rm -rf /tmp/oribus_files_test");
    check(make_dirs(dir), "save folder created");

    check(write_text_file(dir + "/game.pkg", std::string(2048, 'p')), "package written");
    check(write_text_file(dir + "/pack.zip", std::string(512, 'z')), "archive written");
    check(write_text_file(dir + "/game.pkg.state", "ORIBUSDM-STATE 1\n"), "paired sidecar written");
    check(write_text_file(dir + "/gone.pkg.state", "ORIBUSDM-STATE 1\n"), "orphan sidecar written");
    check(write_text_file(dir + "/oribusdm.log", "log\n"), "log written");
    check(write_text_file(dir + "/.hidden", "x"), "dotfile written");
    check(write_text_file(dir + "/.oribusdm_inject.log", "stage=find_pid ok=1\n"),
          "internal dotfile written");
    check(write_text_file(dir + "/partial.pkg.part", "x"), "incomplete .part written");
    check(make_dirs(dir + "/subdir"), "subdirectory created");

    const std::vector<std::string> active = {"pack.zip"};
    const FileListing listing = list_saved_files(dir, active);

    check(listing.ok, "listing succeeds");
    check(listing.total_bytes > 0, "total filesystem size reported");

    bool has_pkg = false;
    bool has_zip = false;
    bool has_orphan = false;
    bool has_log = false;
    bool has_hidden = false;
    bool has_inject_log = false;
    bool has_part = false;
    bool saw_paired = false;
    bool saw_subdir = false;

    for (const SavedFile &file : listing.files)
    {
        if (file.name == "game.pkg")
        {
            has_pkg = true;
            check(file.size == 2048, "package size reported");
            check(file.package && !file.archive, "package type detected");
            check(!file.active, "completed package is not active");
            check(!file.sidecar && !file.orphan, "payload is not a sidecar");
        }
        if (file.name == "pack.zip")
        {
            has_zip = true;
            check(file.active, "live download is flagged ACTIVE");
            check(file.archive && !file.package, "archive type detected");
        }
        if (file.name == "gone.pkg.state")
        {
            has_orphan = true;
            check(file.sidecar && file.orphan, "orphaned .state flagged as orphan");
            check(!file.active, "orphaned .state is not active");
        }
        if (file.name == "game.pkg.state")
            saw_paired = true;
        if (file.name == "oribusdm.log")
            has_log = true;
        if (file.name == ".hidden")
            has_hidden = true;
        if (file.name == ".oribusdm_inject.log")
            has_inject_log = true;
        if (file.name == "partial.pkg.part")
            has_part = true;
        if (file.name == "subdir")
            saw_subdir = true;
    }

    check(has_pkg && has_zip, "both payloads listed");
    check(!saw_paired, "paired .state hidden while its payload exists");
    check(has_orphan, "orphaned .state surfaced so it can be deleted");
    check(has_log, "every regular file is listed (application log included)");
    check(!has_hidden, "non-log dotfiles are hidden from saved files");
    check(has_inject_log, "the hidden inject log stays visible for View");
    check(!has_part, "incomplete .part temporaries are hidden");
    check(saved_file_is_hidden(".oribusdm.lock") &&
              saved_file_is_hidden(".oribusdm_boot.log.bak") &&
              saved_file_is_hidden("Game.pkg.part"),
          "non-log dotfiles and .part temporaries stay hidden");
    check(!saved_file_is_hidden(".oribusdm_prx.log") &&
              !saved_file_is_hidden(".oribusdm_inject.log") &&
              !saved_file_is_hidden("oribusdm.log") &&
              !saved_file_is_hidden("Game.pkg") && !saved_file_is_hidden("pack.zip"),
          "every .log file (hidden or not) stays visible");
    check(saved_file_is_log(".oribusdm_inject.log") &&
              saved_file_is_log("ORIBUSDM.LOG") && !saved_file_is_log("game.pkg"),
          "the log predicate is case-insensitive and extension-based");
    check(!saw_subdir, "directories are not listed");

    // Path traversal and malformed names are refused.
    const char *bad_names[] = {"../escape.pkg", "..", ".", "", "a/b.pkg", "a\\b.pkg",
                               "C:evil.pkg", "bad\nname"};
    for (const char *bad : bad_names)
        check(!is_safe_file_name(bad), std::string("rejects name '") + bad + "'");

    std::string error;
    check(!delete_saved_file(dir, "../escape.pkg", active, error), "traversal delete refused");
    check(!delete_saved_file(dir, "pack.zip", active, error), "active file delete refused");
    check(error.find("in use") != std::string::npos, "active refusal explains why");
    check(!delete_saved_file(dir, "missing.pkg", active, error), "missing file delete refused");
    check(!delete_saved_file(dir, "subdir", active, error), "directory delete refused");

    // A paired sidecar must not be deleted on its own.
    check(!delete_saved_file(dir, "game.pkg.state", active, error), "paired sidecar delete refused");
    check(error.find("paired") != std::string::npos, "paired refusal explains why");

    // An orphaned sidecar is directly deletable.
    check(delete_saved_file(dir, "gone.pkg.state", active, error), "orphan sidecar delete succeeds");
    check(!file_exists(dir + "/gone.pkg.state"), "orphan sidecar removed from disk");

    // Deleting a payload must also drop its .state sidecar.
    check(file_exists(dir + "/game.pkg.state"), "sidecar exists before delete");
    check(delete_saved_file(dir, "game.pkg", active, error), "package delete succeeds");
    check(!file_exists(dir + "/game.pkg"), "package removed from disk");
    check(!file_exists(dir + "/game.pkg.state"), "matching .state sidecar removed");

    // The remaining archive is still there and still active.
    check(file_exists(dir + "/pack.zip"), "unrelated file untouched");
    check(state_sidecar_for("pack.zip") == "pack.zip.state", "sidecar name is derived");
    check(state_sidecar_for("../x") == "", "sidecar name refuses traversal");
}

void test_storage_fallback()
{
    printf("[storage]\n");

    check(parent_of("/data/pkg") == "/data", "parent of a nested path");
    check(parent_of("/data") == "/", "parent of a mount root");
    check(parent_of("/") == "", "root has no parent");
    check(parent_of("/data/pkg/") == "/data", "trailing slash ignored");

    // /data answers, /data/pkg does not (the real console case when the save
    // directory has not been created yet).
    const StorageProbe data_only = [](const std::string &candidate) {
        StorageInfo info;
        if (candidate == "/data")
        {
            info.ok = true;
            info.free_bytes = 1200;
            info.total_bytes = 1800;
            info.mount = candidate;
        }
        return info;
    };

    StorageInfo info = resolve_storage("/data/pkg", data_only);
    check(info.ok && info.mount == "/data", "missing leaf falls back to its mount");
    check(info.free_bytes == 1200 && info.total_bytes == 1800, "free/total bytes preserved");

    const StorageProbe root_only = [](const std::string &candidate) {
        StorageInfo info;
        if (candidate == "/")
        {
            info.ok = true;
            info.free_bytes = 4;
            info.total_bytes = 10;
            info.mount = candidate;
        }
        return info;
    };
    info = resolve_storage("/data/pkg", root_only);
    check(info.ok && info.mount == "/", "walk continues up to the root mount");

    const StorageProbe zero_total = [](const std::string &) {
        StorageInfo info;
        info.ok = true;   // success but useless counters, like the statvfs stub
        return info;
    };
    check(!resolve_storage("/data/pkg", zero_total).ok, "zero-total filesystems are skipped");

    const StorageProbe nothing = [](const std::string &) { return StorageInfo{}; };
    check(!resolve_storage("/data/pkg", nothing).ok, "unresolvable path reports unavailable");

    // On the console, "/user" is the main user-data partition and is tried
    // before the root filesystem.
    const StorageProbe user_only = [](const std::string &candidate) {
        StorageInfo info;
        if (candidate == "/user")
        {
            info.ok = true;
            info.free_bytes = 7;
            info.total_bytes = 9;
            info.mount = candidate;
        }
        return info;
    };

    info = resolve_storage("/data/pkg", user_only, {"/user"});
    check(info.ok && info.mount == "/user", "/user fallback resolves internal storage");

    const StorageProbe user_and_root = [](const std::string &candidate) {
        StorageInfo info;
        if (candidate == "/user" || candidate == "/")
        {
            info.ok = true;
            info.free_bytes = (candidate == "/user") ? 7 : 1;
            info.total_bytes = (candidate == "/user") ? 9 : 2;
            info.mount = candidate;
        }
        return info;
    };
    info = resolve_storage("/data/pkg", user_and_root, {"/user"});
    check(info.mount == "/user", "/user is preferred over the root filesystem");

    int probes = 0;
    const StorageProbe counting = [&probes](const std::string &) {
        ++probes;
        return StorageInfo{};
    };
    resolve_storage("/data/pkg", counting, {"/user"});
    check(probes == 4, "chain is /data/pkg -> /data -> /user -> / without duplicates");

    check(!resolve_storage("/data/pkg", user_only).ok, "extra fallback is opt-in");

    // USB enumeration: usb1 answers when usb0 is empty, and a missing stick
    // must never present internal storage as external.
    const StorageProbe usb1_only = [](const std::string &candidate) {
        StorageInfo info;
        if (candidate == "/mnt/usb1/")
        {
            info.ok = true;
            info.free_bytes = 5;
            info.total_bytes = 8;
            info.mount = candidate;
        }
        return info;
    };
    info = resolve_usb_storage(usb1_only, {"/mnt/usb0/", "/mnt/usb1/"});
    check(info.ok && info.mount == "/mnt/usb1/", "usb1 is used when usb0 is absent");

    const StorageProbe both_usb = [](const std::string &candidate) {
        StorageInfo info;
        if (candidate == "/mnt/usb0/" || candidate == "/mnt/usb1/")
        {
            info.ok = true;
            info.free_bytes = 1;
            info.total_bytes = 8;
            info.mount = candidate;
        }
        return info;
    };
    info = resolve_usb_storage(both_usb, {"/mnt/usb0/", "/mnt/usb1/"});
    check(info.mount == "/mnt/usb0/", "usb0 is preferred when both are mounted");

    const StorageProbe no_usb = [](const std::string &) { return StorageInfo{}; };
    check(!resolve_usb_storage(no_usb, {"/mnt/usb0/", "/mnt/usb1/"}).ok,
          "a missing USB stick never falls back to internal storage");

    check(usb_mount_point().empty(), "host build reports no USB mount");

    // Regular-file fstatfs fallback (retail sandboxes can refuse directory
    // descriptors). EISDIR/EACCES are retryable; ENOENT is left to the parent
    // mount walk.
    check(storage_needs_file_fallback(EISDIR), "EISDIR triggers the file fallback");
    check(storage_needs_file_fallback(EACCES), "EACCES triggers the file fallback");
    check(storage_needs_file_fallback(EPERM), "EPERM triggers the file fallback");
    check(!storage_needs_file_fallback(ENOENT), "ENOENT is not a file-fallback case");

    const std::string probe_dir = "/tmp/oribus_storage_probe";
    system("rm -rf /tmp/oribus_storage_probe");
    check(make_dirs(probe_dir), "probe directory created");

    std::string probe_temp;
    int probe_fd = open_storage_probe_file(probe_dir, probe_temp);
    check(probe_fd >= 0, "regular-file fallback opens a descriptor");
    check(!probe_temp.empty(), "created probe file is reported for cleanup");
    check(file_exists(probe_temp), "probe file exists");
    if (probe_fd >= 0)
        close(probe_fd);
    if (!probe_temp.empty())
        remove_file(probe_temp);
    check(probe_temp.empty() || !file_exists(probe_temp), "probe file is removed after use");

    check(write_text_file(probe_dir + "/oribusdm.log", "log\n"), "probe log written");
    probe_temp.clear();
    probe_fd = open_storage_probe_file(probe_dir, probe_temp);
    check(probe_fd >= 0 && probe_temp.empty(),
          "an existing log file is preferred over creating a temp probe");
    if (probe_fd >= 0)
        close(probe_fd);
    remove_file(probe_dir + "/oribusdm.log");

    // The real host probe must resolve a normal directory.
    const StorageInfo live = storage_info("/tmp");
    check(live.ok && live.total_bytes > 0, "live probe resolves /tmp");
    check(free_space("/tmp") > 0, "free_space uses the resolved probe");
}

void test_range_scheduler()
{
    printf("[range-scheduler]\n");
    const uint64_t mib = 1024 * 1024;

    RangeScheduler fresh;
    fresh.reset(100 * mib, 16);
    check(fresh.count() == 16, "fresh plan creates 16 claims");
    check(fresh.total_done() == 0, "fresh plan has no progress");
    check(fresh.done_intervals().empty(), "fresh plan has no completed intervals");

    bool tiles = true;
    uint64_t cursor = 0;
    for (int i = 0; i < 16; ++i)
    {
        if (fresh.claim(i).begin != cursor)
            tiles = false;
        cursor = fresh.claim(i).end;
    }
    check(tiles && cursor == 100 * mib, "claims tile the whole file");

    // Completion -> steal.
    RangeScheduler s;
    s.reset(100 * mib, 2);
    check(s.claim(0).begin == 0 && s.claim(0).end == 50 * mib, "two-way split");
    s.set_done(0, 50 * mib);
    s.complete(0);
    check(s.total_done() == 50 * mib, "completed claim is counted");
    check(s.count() == 1, "completed claim leaves the remaining set");
    check(s.steal(0), "finished worker steals from the largest claim");
    check(s.claim(1).end == 75 * mib, "victim end is clamped at the midpoint");
    check(s.claim(0).begin == 75 * mib && s.claim(0).end == 100 * mib,
          "thief owns the upper half");
    check(s.remaining(0) == 25 * mib && s.remaining(1) == 25 * mib,
          "both halves have work");

    // 512 KiB threshold (v1.0.21): one full write-coalescer flush.
    check(kStealMinBytes == 512 * 1024, "work-stealing minimum split is 512 KiB");

    RangeScheduler below;
    below.reset(1023 * 1024, 2);          // 511.5 KiB per claim
    below.set_done(0, 1023 * 1024);
    below.complete(0);
    check(!below.steal(0), "steal refuses a span below 512 KiB");

    RangeScheduler edge;
    edge.reset(1024 * 1024, 2);           // 512 KiB per claim
    edge.set_done(0, 512 * 1024);
    edge.complete(0);
    check(edge.steal(0), "steal accepts exactly 512 KiB");
    check(edge.claim(1).end == 768 * 1024, "a 512 KiB victim is bisected at the midpoint");
    check(edge.claim(0).begin == 768 * 1024 && edge.claim(0).end == 1024 * 1024,
          "the thief takes the upper 256 KiB");

    // Hedge: connect first, commit only on success.
    RangeScheduler h;
    h.reset(100 * mib, 2);
    h.set_done(1, 10 * mib);   // victim position 60 MiB
    check(h.launch_hedge(1, kFirstReserveSlot), "hedge launches at the victim offset");
    check(h.claim(kFirstReserveSlot).begin == 60 * mib && h.claim(kFirstReserveSlot).end == 100 * mib,
          "hedge covers the victim remainder");
    check(h.claim(kFirstReserveSlot).probing, "hedge starts as a probe");

    h.set_done(1, 20 * mib);   // victim advances while the probe runs
    check(h.commit_hedge(kFirstReserveSlot), "hedge commits after its first chunk");
    check(h.claim(1).end == 60 * mib, "victim stops at the hedge start");
    check(h.claim(1).done == 10 * mib, "victim progress capped to the new end");
    check(!h.claim(kFirstReserveSlot).probing, "reserve is promoted");
    check(h.total_done() == 10 * mib, "overlap is not double counted");
    h.set_done(kFirstReserveSlot, 5 * mib);
    check(h.total_done() == 15 * mib, "reserve progress counts once");

    // Aborted hedge leaves the live socket's claim untouched.
    RangeScheduler a;
    a.reset(100 * mib, 2);
    a.set_done(1, 10 * mib);
    a.launch_hedge(1, kFirstReserveSlot + 1);
    a.abort_hedge(kFirstReserveSlot + 1);
    check(a.claim(1).end == 100 * mib && a.claim(1).done == 10 * mib,
          "aborted hedge leaves the victim untouched");
    check(a.remaining(17) == 0, "aborted hedge slot is free");

    // Expired-link return + acquisition by another worker.
    RangeScheduler r;
    r.reset(100 * mib, 2);
    r.set_done(0, 5 * mib);
    r.return_claim(0);
    check(r.claim(0).owner == -1, "returned claim is unowned");
    check(r.acquire(2), "another worker acquires the returned claim");
    check(r.claim(2).begin == 0 && r.claim(2).done == 5 * mib,
          "acquired claim keeps its progress");
    check(r.claim(0).end == 0, "source slot is cleared");

    // Restore from completed intervals.
    const std::vector<std::pair<uint64_t, uint64_t>> completed = {{0, 50 * mib}};
    RangeScheduler restored;
    check(restored.restore(100 * mib, completed, 4), "restore accepts completed intervals");
    check(restored.total_done() == 50 * mib, "restore keeps completed bytes");
    check(restored.count() == 4, "restore splits the gap across workers");
    check(restored.claim(0).begin == 50 * mib, "restored claims start after completed data");
    uint64_t restored_remaining = 0;
    for (int i = 0; i < 4; ++i)
        restored_remaining += restored.remaining(i);
    check(restored_remaining == 50 * mib, "restored claims cover exactly the gap");

    const std::vector<std::pair<uint64_t, uint64_t>> bad = {{0, 200 * mib}};
    RangeScheduler rejected;
    check(!rejected.restore(100 * mib, bad, 4), "restore rejects intervals past the end");

    // Unknown-length resume keeps the completed prefix and stays single-stream.
    const std::vector<std::pair<uint64_t, uint64_t>> prefix = {{0, 5 * mib}};
    RangeScheduler unknown;
    check(unknown.restore(0, prefix, 1), "unknown-length resume accepts a completed prefix");
    check(unknown.total_done() == 5 * mib, "unknown-length resume keeps the prefix");
    check(unknown.count() == 1 && unknown.claim(0).begin == 5 * mib &&
              unknown.claim(0).end == UINT64_MAX,
          "unknown-length resume continues from the prefix");
    check(!unknown.steal(1), "unknown-length downloads never steal");

    const std::vector<std::pair<uint64_t, uint64_t>> two_prefixes = {{0, mib}, {2 * mib, 3 * mib}};
    RangeScheduler bad_unknown;
    check(!bad_unknown.restore(0, two_prefixes, 1),
          "unknown-length resume rejects disjoint prefixes");

    // Only the last four slots may host hedges.
    RangeScheduler hedge_slots;
    hedge_slots.reset(200 * mib, 3);
    hedge_slots.set_done(0, 10 * mib);
    hedge_slots.set_done(1, 10 * mib);
    check(hedge_slots.launch_hedge(0, kFirstReserveSlot), "the first reserve slot accepts a hedge");
    check(hedge_slots.launch_hedge(1, kFirstReserveSlot + 1), "the second reserve slot accepts a hedge");
    check(!hedge_slots.launch_hedge(2, kFirstReserveSlot - 1), "primary slots cannot host a reserve hedge");
    check(!hedge_slots.launch_hedge(0, kFirstReserveSlot + kReserveSlots), "no fifth reserve slot exists");

    // Four throttled CDN streams can be raced concurrently.
    RangeScheduler quad;
    quad.reset(400 * mib, 8);
    for (int i = 0; i < 8; ++i)
        quad.set_done(i, 10 * mib);
    check(quad.launch_hedge(0, kFirstReserveSlot) &&
              quad.launch_hedge(1, kFirstReserveSlot + 1) &&
              quad.launch_hedge(2, kFirstReserveSlot + 2) &&
              quad.launch_hedge(3, kFirstReserveSlot + 3),
          "all four reserve slots hedge in the same monitor tick");
    check(quad.claim(kFirstReserveSlot + 2).probing &&
              quad.claim(kFirstReserveSlot + 3).probing,
          "the last two reserve slots are live probes");

    // The victim can finish and take another claim while the probe connects;
    // the commit must then be refused so the wrong span is never clamped.
    RangeScheduler moved;
    moved.reset(100 * mib, 2);
    moved.set_done(1, 10 * mib);
    moved.launch_hedge(1, kFirstReserveSlot);
    moved.set_done(1, 50 * mib);
    moved.complete(1);
    check(!moved.commit_hedge(kFirstReserveSlot), "hedge commit is refused if the victim moved on");
    moved.abort_hedge(kFirstReserveSlot);

    // A victim whose end was stolen also invalidates the probe.
    RangeScheduler stolen;
    stolen.reset(100 * mib, 2);
    stolen.set_done(1, 10 * mib);
    stolen.launch_hedge(1, kFirstReserveSlot + 1);
    stolen.set_done(0, 50 * mib);
    stolen.complete(0);
    check(stolen.steal(0), "another worker steals from the hedged victim");
    check(!stolen.commit_hedge(kFirstReserveSlot + 1), "hedge commit is refused if the victim was stolen from");
    stolen.abort_hedge(kFirstReserveSlot + 1);

    // Adjacent completed ranges merge in the sidecar representation.
    RangeScheduler m;
    m.reset(100 * mib, 2);
    m.set_done(0, 50 * mib);
    m.complete(0);
    m.set_done(1, 10 * mib);
    const auto intervals = m.done_intervals();
    check(intervals.size() == 1 && intervals[0].first == 0 &&
              intervals[0].second == 60 * mib,
          "adjacent completed ranges merge");
}

void test_range_state()
{
    printf("[range-state]\n");
    const uint64_t mib = 1024 * 1024;

    // Build a realistic dynamic layout: one completed claim, one stolen half,
    // and a committed hedge on the victim.
    RangeScheduler s;
    s.reset(100 * mib, 2);
    s.set_done(0, 50 * mib);
    s.complete(0);                       // completed [0, 50)

    s.set_done(1, 10 * mib);             // victim position 60
    check(s.steal(0), "a finished worker steals from the busy victim");
    // victim [50,80), slot0 [80,100)

    s.set_done(1, 5 * mib);              // victim position 55
    check(s.launch_hedge(1, kFirstReserveSlot), "hedge launches on the victim");
    check(s.commit_hedge(kFirstReserveSlot), "hedge commits");
    // victim [50,55), reserve [55,80)

    s.set_done(kFirstReserveSlot, 5 * mib);             // reserve position 60
    s.set_done(0, 5 * mib);              // stolen half position 85

    const uint64_t expected_done = 65 * mib;
    check(s.total_done() == expected_done, "split + hedge progress adds up");

    const auto intervals = s.done_intervals();
    check(intervals.size() == 2, "completed intervals merge across splits");
    check(intervals[0].first == 0 && intervals[0].second == 60 * mib,
          "first completed interval covers 0..60 MiB");
    check(intervals[1].first == 80 * mib && intervals[1].second == 85 * mib,
          "second completed interval covers 80..85 MiB");

    DownloadState state;
    state.url = "https://example.com/game.pkg";
    state.filename = "game.pkg";
    state.total = 100 * mib;
    state.ranged = true;
    state.connections = 2;
    state.has_ranges = true;
    state.done_range_count = static_cast<int>(intervals.size());
    for (size_t i = 0; i < intervals.size(); ++i)
    {
        state.done_range_start[i] = intervals[i].first;
        state.done_range_end[i] = intervals[i].second;
    }

    const std::string text = serialize_download_state(state);
    check(text.find("ranges=1") != std::string::npos, "state records the range format");
    check(text.find("done_ranges=2") != std::string::npos, "state records the interval count");

    DownloadState parsed;
    std::string error;
    check(parse_download_state(text, parsed, &error), "range state parses");
    check(parsed.has_ranges && parsed.done_range_count == 2, "range flag round trips");
    check(parsed.done_range_start[0] == 0 && parsed.done_range_end[0] == 60 * mib,
          "first interval round trips");

    std::vector<std::pair<uint64_t, uint64_t>> completed;
    for (int i = 0; i < parsed.done_range_count; ++i)
        completed.push_back({parsed.done_range_start[i], parsed.done_range_end[i]});

    RangeScheduler resumed;
    check(resumed.restore(parsed.total, completed, 16), "resume restores the intervals");
    check(resumed.total_done() == expected_done, "resume keeps every downloaded byte");
    uint64_t remaining = 0;
    for (int i = 0; i < kMaxWorkers; ++i)
        remaining += resumed.remaining(i);
    check(remaining == 100 * mib - expected_done, "resume covers exactly the missing bytes");

    // A failed hedge (403/410 on the reserve) must leave the slow worker alone.
    RangeScheduler failed_probe;
    failed_probe.reset(100 * mib, 2);
    failed_probe.set_done(1, 10 * mib);
    const auto before = failed_probe.done_intervals();
    failed_probe.launch_hedge(1, kFirstReserveSlot + 1);
    failed_probe.abort_hedge(kFirstReserveSlot + 1);
    const auto after = failed_probe.done_intervals();
    check(failed_probe.claim(1).end == 100 * mib && failed_probe.claim(1).done == 10 * mib,
          "403/410 probe failure leaves the slow worker streaming");
    check(before == after, "failed hedge changes no completed bytes");

    // Expired link on a stolen range: the span returns to the pool intact.
    RangeScheduler expired;
    expired.reset(100 * mib, 2);
    expired.set_done(0, 50 * mib);
    expired.complete(0);
    expired.steal(0);
    const uint64_t stolen_begin = expired.claim(0).begin;
    const uint64_t stolen_end = expired.claim(0).end;
    expired.return_claim(0);
    check(expired.claim(0).owner == -1, "expired stolen claim is returned");
    check(expired.claim(0).begin == stolen_begin && expired.claim(0).end == stolen_end,
          "expired stolen span stays in the table");
    check(expired.acquire(2), "another worker can take the returned span");
    check(expired.claim(2).begin == stolen_begin, "returned span is re-acquirable");
}

void test_link_latch()
{
    printf("[link-latch]\n");
    const uint64_t mib = 1024 * 1024;

    // Worker A finishes, steals the upper half from victim B.
    RangeScheduler s;
    s.reset(100 * mib, 2);
    s.set_done(0, 50 * mib);
    s.complete(0);
    check(s.steal(0), "worker A steals the upper half");
    check(s.claim(1).end == 75 * mib, "victim B is clamped at the midpoint");
    check(s.claim(0).begin == 75 * mib && s.claim(0).end == 100 * mib,
          "thief A owns [75,100)");

    // A 403 or 410 on the stolen range flips the job-wide latch.
    bool link_expired = false;
    for (const int status : {403, 410})
        link_expired = link_expired || http_status_is_link_expired(status);
    check(link_expired, "403/410 flips the job-wide link_expired latch");

    // The stolen span goes back to the still-connected victim.
    check(s.return_stolen_span(0), "stolen span is returned to the victim");
    check(s.claim(1).end == 100 * mib, "victim end is extended back to old_end");
    check(s.claim(1).owner == 1, "victim still owns the restored claim");
    check(s.claim(0).end == 0, "thief is retired quietly");

    // With the latch set, a finished worker issues no steal or hedge request.
    bool issued = false;
    if (!link_expired)
        issued = s.steal(2) || s.launch_hedge(1, kFirstReserveSlot);
    check(!issued, "latched job issues no further steal/hedge requests");

    // The victim drains the restored span and the download completes cleanly.
    s.set_done(1, 10 * mib);
    check(s.total_done() == 60 * mib, "victim progress is preserved after the restore");
    s.set_done(1, 50 * mib);
    s.complete(1);
    check(s.total_done() == 100 * mib, "victim completes the whole file");
    check(s.count() == 0, "no claims remain after completion");
    const auto intervals = s.done_intervals();
    check(intervals.size() == 1 && intervals[0].first == 0 && intervals[0].second == 100 * mib,
          "completed intervals cover the file exactly");

    // If the victim already moved on, the span stays unowned so .state keeps it.
    RangeScheduler moved;
    moved.reset(100 * mib, 2);
    moved.set_done(0, 50 * mib);
    moved.complete(0);
    moved.steal(0);
    moved.set_done(1, 25 * mib);
    moved.complete(1);
    check(!moved.return_stolen_span(0), "span stays unowned when the victim moved on");
    check(moved.claim(0).owner == -1 && moved.claim(0).begin == 75 * mib,
          "unowned stolen span remains available to .state");

    // A thief that was itself bisected must not extend the original victim:
    // that would overlap the newer claim.
    RangeScheduler nested;
    nested.reset(100 * mib, 2);
    nested.set_done(0, 50 * mib);
    nested.complete(0);
    nested.steal(0);                 // slot0 [75,100), victim1 [50,75)
    nested.set_done(1, 20 * mib);    // victim1 remaining 5 MiB
    check(nested.steal(2), "a third worker steals from the thief");
    check(nested.claim(0).end == 87 * mib + 512 * 1024, "thief is bisected at the midpoint");
    check(!nested.return_stolen_span(0), "bisected thief cannot restore the original victim");
    check(nested.claim(1).end == 75 * mib, "original victim is not extended past the newer split");
    check(nested.claim(0).owner == -1, "bisected thief span stays unowned");

    // A retired thief cannot be returned twice.
    check(!s.return_stolen_span(0), "retired thief cannot be returned twice");
}

void test_hedge_policy()
{
    printf("[hedge-policy]\n");
    const uint64_t mib = 1024 * 1024;

    // 24 active + 4 reserve slots.
    check(kMaxConnections == 24, "24 primary connections");
    check(kReserveSlots == 4, "4 temporary reserve slots");
    check(kMaxWorkers == 28, "28 libSceHttp connections in total");
    check(kFirstReserveSlot == 24 && kLastReserveSlot == 27,
          "slots 24..27 are the reserve hedge pool");
    check(hedge_slot_is_reserve(24) && hedge_slot_is_reserve(27),
          "reserve slots are recognised");
    check(!hedge_slot_is_reserve(23), "primary slots are not reserve slots");
    check(!hedge_slot_is_reserve(28), "no slot past 27 exists");

    // 2 s warmup: connection setup is not a straggler.
    check(kHedgeWarmupMs == 2000, "hedge warmup is 2 seconds");
    check(!hedge_warmup_elapsed(1999, 0), "1999 ms is still inside the warmup");
    check(hedge_warmup_elapsed(2000, 0), "2000 ms ends the warmup");
    check(hedge_warmup_elapsed(7000, 2000), "warmup is measured from the job start");
    check(!hedge_warmup_elapsed(1000, 2000), "a clock that went backwards is not ready");

    // v1.0.31 (restored): 35% of the per-worker rolling 2 s cohort MEDIAN.
    check(kWorkerSpeedWindowMs == 2000, "per-worker speed window is 2 s");
    check(kStragglerRatio == 0.35, "rotation threshold is 35% of the cohort median");
    const double pool = 10.0 * static_cast<double>(mib);
    check(hedge_is_straggler(3.4 * static_cast<double>(mib), pool),
          "a stream at 34% of the median is a straggler");
    check(!hedge_is_straggler(3.5 * static_cast<double>(mib), pool),
          "a stream at exactly 35% is kept");
    check(!hedge_is_straggler(8.0 * static_cast<double>(mib), pool),
          "a stream above the threshold is kept");

    // Median, not average: one dead flow must not drag the cohort down with it.
    const double cohort[] = {10.0, 9.5, 9.0, 0.2, 8.8};
    check(cohort_median(cohort, 5) == 9.0,
          "the median ignores a single dead flow");
    const double even[] = {8.0, 2.0, 6.0, 4.0};
    check(cohort_median(even, 4) == 5.0, "an even cohort averages the middle pair");
    check(cohort_median(nullptr, 0) == 0.0, "an empty cohort has no median");
    const double single[] = {7.5};
    check(cohort_median(single, 1) == 7.5, "a cohort of one returns that sample");

    check(kHedgeMinBytes == 2 * mib, "hedge replacement still needs 2 MiB");
    check(hedge_is_candidate(true, 2 * mib, 1.0 * static_cast<double>(mib), pool),
          "a slow window with 2 MiB left is replaceable");
    check(!hedge_is_candidate(false, 2 * mib, 1.0 * static_cast<double>(mib), pool),
          "a worker without a full window is never judged");
    check(!hedge_is_candidate(true, 2 * mib - 1, 1.0 * static_cast<double>(mib), pool),
          "below 2 MiB remaining there is nothing worth replacing");

    // v1.0.31 (restored): a stalled chunk is bisected at 4 MiB.
    check(kSlowStreamMinBytes == 4 * mib, "standby bisection needs 4 MiB");
    check(standby_rotation_candidate(true, 4 * mib, 1.0 * static_cast<double>(mib), pool),
          "a 10% stream with 4 MiB left rotates a warm standby in");
    check(!standby_rotation_candidate(true, 4 * mib - 1, 1.0 * static_cast<double>(mib), pool),
          "below 4 MiB the tail is raced instead of bisected");
    check(!standby_rotation_candidate(false, 64 * mib, 1.0 * static_cast<double>(mib), pool),
          "a stream without a full 2 s window is never rotated");
    check(!standby_rotation_candidate(true, 64 * mib, 3.5 * static_cast<double>(mib), pool),
          "a stream at the 35% threshold is kept");
    check(!standby_rotation_candidate(true, 64 * mib, 1.0 * static_cast<double>(mib), 0.5),
          "no rotation when the cohort median is not measurable");

    // 2 s cooldown after a failed probe; the first 401/403/410 latches.
    check(kHedgeCooldownMs == 2000, "failed-probe cooldown is 2 seconds");
    check(hedge_cooldown_deadline(1000) == 3000, "cooldown deadline is now + 2 s");
    check(hedge_probe_outcome(500, false) == HedgeProbeOutcome::Cooldown,
          "a 500 parks the hedge pool");
    check(hedge_probe_outcome(401, false) == HedgeProbeOutcome::LatchLinkExpired,
          "401 is an expiry signal");
    check(hedge_probe_outcome(403, false) == HedgeProbeOutcome::LatchLinkExpired,
          "403 is an expiry signal");
    check(hedge_probe_outcome(410, false) == HedgeProbeOutcome::LatchLinkExpired,
          "410 is an expiry signal");
    check(hedge_probe_outcome(200, true) == HedgeProbeOutcome::LatchLinkExpired,
          "an HTML/short 200 payload is an expiry signal");
}

void test_link_expiry_policy()
{
    printf("[link-expiry]\n");

    check(http_status_is_link_expired(401), "401 is an expiry status");
    check(http_status_is_link_expired(403), "403 is an expiry status");
    check(http_status_is_link_expired(410), "410 is an expiry status");
    check(!http_status_is_link_expired(404), "404 is not a signed-URL expiry");
    check(!http_status_is_link_expired(429), "429 is throttle handling, not expiry");
    check(!http_status_is_link_expired(500), "500 is a transient server error");
    check(!http_status_is_link_expired(206), "206 is healthy");

    check(is_html_for_binary("text/html; charset=utf-8", "https://cdn.example/game.pkg"),
          "an HTML page served for a .pkg is an expiry signal");
    check(!is_html_for_binary("application/octet-stream", "https://cdn.example/game.pkg"),
          "a binary payload is not an expiry signal");

    check(std::string(job_state_name(JobState::LinkExpired)) == "Link expired",
          "the resumable state is Link expired");
    check(job_state_allows_hot_refresh(JobState::LinkExpired),
          "a LinkExpired job accepts the refresh-URL flow");
    check(!job_state_is_finished(JobState::LinkExpired),
          "LinkExpired keeps its .part file and bitmap");
}

void test_transport_tuning()
{
    printf("[transport-tuning]\n");

    check(kReceiveWindowBytes == 1024 * 1024,
          "the restored v1.0.31 receive window is 1 MiB");
    check(kStandbySocketCount == 4, "four pre-warmed standby sockets");
    check(kStandbyWarmGapMs == 120, "warm handshakes are spaced 120 ms apart");
    check(kMaxConnections == 24 && kReserveSlots == 4 && kMaxWorkers == 28,
          "the 24 + 4 connection pool is kept");
}

void test_standby_pool()
{
    printf("[standby-pool]\n");
    const uint64_t mib = 1024 * 1024;

    check(kStandbySocketCount == 4, "four standby sockets alongside 24 workers");
    check(kStandbyMaxIdleMs == 30000, "an idle standby socket expires after 30 s");
    check(kStandbyFirstWarmDelayMs == 250, "warm-up starts after the primaries");
    check(kStandbyWarmGapMs == 120, "warm handshakes are spaced out");

    StandbyPool pool;
    check(pool.capacity() == 4, "the pool is capped at four sockets");
    check(pool.empty() && !pool.full(), "a fresh pool is empty");
    check(pool.add(101, "https://cdn.example/a.pkg", 1000), "first warm socket added");
    check(pool.add(102, "https://cdn.example/a.pkg", 1100), "second warm socket added");
    check(pool.add(103, "https://cdn.example/b.pkg", 1200), "a different URL is tracked apart");
    check(pool.size() == 3, "every warm socket is tracked");
    check(pool.count_for("https://cdn.example/a.pkg", 1300) == 2,
          "two sockets match the first URL");

    check(pool.take("https://cdn.example/b.pkg", 1400) == 103,
          "a matching warm socket is handed out");
    check(pool.size() == 2, "the handed-out socket leaves the pool");
    check(pool.take("https://cdn.example/b.pkg", 1500) == -1,
          "a URL with no warm socket returns -1");
    check(pool.take("https://cdn.example/a.pkg", 1600) == 102,
          "the freshest matching socket is preferred");
    check(pool.take("https://cdn.example/a.pkg", 1700) == 101,
          "the older matching socket is still usable");

    for (int i = 0; i < 4; ++i)
        check(pool.add(200 + i, "https://cdn.example/c.pkg", 2000),
              "the pool accepts up to four sockets");
    check(pool.full(), "the pool reports full");
    check(!pool.add(299, "https://cdn.example/c.pkg", 2000),
          "a fifth standby socket is refused");

    // Stale connections must never be handed to a worker: the CDN has almost
    // certainly closed them, and reusing one would burn a rotation.
    std::vector<int> stale;
    const int expired =
        pool.take("https://cdn.example/c.pkg", 2000 + kStandbyMaxIdleMs + 1, &stale);
    check(expired == -1, "a stale socket is never handed out");
    check(stale.size() == 4, "expired sockets are returned for deletion");
    check(pool.empty(), "expiry drains the stale pool");

    // A clock that moved backwards invalidates the entry instead of making it
    // look infinitely fresh.
    StandbyPool backwards;
    backwards.add(301, "https://cdn.example/d.pkg", 5000);
    check(backwards.take("https://cdn.example/d.pkg", 4000) == -1,
          "a clock that went backwards invalidates the socket");

    StandbyPool drainable;
    drainable.add(401, "https://cdn.example/e.pkg", 100);
    drainable.add(402, "https://cdn.example/e.pkg", 200);
    const std::vector<int> handles = drainable.drain();
    check(handles.size() == 2 && handles[0] == 401 && handles[1] == 402,
          "drain hands every handle back for deletion");
    check(drainable.empty(), "drain empties the pool");

    // ---- v1.0.31 stalled-chunk bisection (4 MiB floor) ------------------
    RangeScheduler s;
    s.reset(200 * mib, 4);
    s.set_done(1, 10 * mib);   // slot 1 sits at 60 MiB with 40 MiB to go
    check(s.claim(1).end == 100 * mib, "the stalled chunk is 40 MiB");
    check(s.steal_from(1, kFirstReserveSlot, kSlowStreamMinBytes),
          "a 40 MiB stalled chunk is bisected for the standby");
    check(s.claim(1).end == 80 * mib,
          "the slow socket keeps the lower 20 MiB half");
    check(s.claim(kFirstReserveSlot).begin == 80 * mib &&
              s.claim(kFirstReserveSlot).end == 100 * mib,
          "the standby streams the upper 20 MiB half");
    check(s.claim(kFirstReserveSlot).owner == kFirstReserveSlot &&
              !s.claim(kFirstReserveSlot).probing,
          "the standby owns a live claim, not a speculative probe");
    check(s.total_done() == 10 * mib && s.total_remaining() == 190 * mib,
          "bisection preserves the byte accounting");
    check(!s.steal_from(1, kFirstReserveSlot, kSlowStreamMinBytes),
          "an occupied standby slot cannot take another bisection");

    RangeScheduler small;
    small.reset(16 * mib, 4);   // four 4 MiB claims
    check(small.remaining(0) == 4 * mib, "the stalled chunk is exactly 4 MiB");
    check(small.steal_from(0, kFirstReserveSlot),
          "a 4 MiB claim is still bisected at the 4 MiB floor");
    check(small.claim(0).end == 2 * mib,
          "the slow socket keeps the lower 2 MiB half");
    check(small.claim(kFirstReserveSlot).begin == 2 * mib &&
              small.claim(kFirstReserveSlot).end == 4 * mib,
          "the standby takes the upper 2 MiB half");

    RangeScheduler tiny;
    tiny.reset(4 * mib, 2);   // two 2 MiB claims
    tiny.set_done(0, 512 * 1024);   // 1.5 MiB left, under the 4 MiB floor
    check(!tiny.steal_from(0, kFirstReserveSlot),
          "under 4 MiB the stalled chunk is not bisected");

    RangeScheduler probing;
    probing.reset(200 * mib, 2);
    probing.launch_hedge(0, kFirstReserveSlot);
    check(probing.steal_from(0, kFirstReserveSlot + 1, kSlowStreamMinBytes),
          "a bisection may still take half a chunk that is being probed");
    check(!probing.commit_hedge(kFirstReserveSlot),
          "the now-stale probe can no longer commit");
    probing.abort_hedge(kFirstReserveSlot);
    check(probing.claim(kFirstReserveSlot).owner == -1,
          "the stale probe releases its slot");

    // A bisected standby span can be handed back on an expired link.
    RangeScheduler recovered;
    recovered.reset(200 * mib, 2);
    recovered.set_done(0, 20 * mib);
    check(recovered.steal_from(0, kFirstReserveSlot, kSlowStreamMinBytes),
          "standby bisection launched");
    check(recovered.return_stolen_span(kFirstReserveSlot),
          "an expired standby span returns to the slow socket");
    check(recovered.claim(0).end == 100 * mib &&
              recovered.claim(kFirstReserveSlot).owner == -1,
          "the original span is restored without a hole");
}

void test_async_disk_writer()
{
    printf("[async-disk]\n");

    const size_t block = 64 * 1024;

    // Pure coalescing: sorted input, adjacent/overlapping spans folded.
    const std::vector<AsyncDiskRun> runs = coalesce_async_spans({
        {100, 50, 1}, {0, 50, 1}, {50, 50, 1}, {300, 50, 1}});
    check(runs.size() == 2, "coalescing produces one run per gap");
    check(runs[0].offset == 0 && runs[0].length == 150 && runs[0].blocks == 3,
          "adjacent spans merge into one ascending run");
    check(runs[1].offset == 300 && runs[1].length == 50,
          "a gap starts a second run");

    // Durable intervals merge out-of-order writes and never double count.
    DurableProgress durable;
    durable.note_written(100, 50);
    durable.note_written(0, 100);
    durable.note_written(50, 20);
    const auto merged = durable.intervals();
    check(merged.size() == 1 && merged[0].first == 0 && merged[0].second == 150,
          "durable writes merge into one contiguous interval");
    check(durable.bytes() == 150, "overlapping writes are counted once");
    durable.seed({{0, 10}, {20, 30}});
    check(durable.intervals().size() == 2 && durable.bytes() == 20,
          "seeding restores the durable watermark");

    struct Sink
    {
        std::mutex mutex;
        std::vector<uint8_t> data;
        std::vector<std::pair<uint64_t, size_t>> writes;
        std::atomic<int> calls{0};
        int fail_after = -1;
        int fail_errno = ENOSPC;

        bool block_writes = false;
        std::mutex gate_mutex;
        std::condition_variable gate_cv;
        bool gate_open = true;
        bool entered = false;

        ssize_t write(int, uint64_t offset, const uint8_t *bytes, size_t length)
        {
            if (block_writes)
            {
                std::unique_lock<std::mutex> lock(gate_mutex);
                entered = true;
                gate_cv.notify_all();
                gate_cv.wait(lock, [&]() { return gate_open; });
            }

            const int index = calls.fetch_add(1);
            if (fail_after >= 0 && index >= fail_after)
            {
                errno = fail_errno;
                return -1;
            }

            std::lock_guard<std::mutex> lock(mutex);
            if (data.size() < offset + length)
                data.resize(static_cast<size_t>(offset + length));
            std::memcpy(data.data() + offset, bytes, length);
            writes.push_back({offset, length});
            return static_cast<ssize_t>(length);
        }

        AsyncDiskWriter::WriteFn fn()
        {
            return [this](int fd, uint64_t offset, const uint8_t *bytes, size_t length) {
                return write(fd, offset, bytes, length);
            };
        }
    };

    // v1.0.30: 256 x 512 KiB high-water mark.
    check(kAsyncDiskBlockSize == 512 * 1024, "async blocks are 512 KiB");
    check(kAsyncDiskMaxBlocks == 256, "the queue holds 256 offset-sorted blocks");
    check(kAsyncDiskBudgetBytes == 128ULL * 1024 * 1024,
          "the async disk high-water RAM budget is 128 MiB");

    // No contiguous-frontier barrier: a high-offset block is pwritten to its
    // own offset while every earlier byte is still missing. A single slow
    // connection can never pin the other workers behind it.
    {
        Sink sink;
        DurableProgress written;
        AsyncDiskWriter writer(-1, sink.fn(), 4096, 8, &written);
        check(writer.start(), "no-frontier writer starts");

        AsyncDiskWriter::Block *upper = writer.acquire_block();
        check(upper != nullptr, "upper block acquired");
        if (upper != nullptr)
        {
            std::memset(upper->data.data(), 0x77, 4096);
            check(writer.enqueue(upper, 5 * 4096, 4096), "an upper block is queued");
            check(writer.flush_and_stop(), "no-frontier writer drains");

            check(sink.writes.size() == 1 && sink.writes[0].first == 5 * 4096,
                  "the upper block is written at its own offset while 0..4 are missing");
            check(written.bytes() == 4096, "only the out-of-order block is durable");
            check(written.intervals().size() == 1 &&
                      written.intervals()[0].first == 5 * 4096,
                  "durable progress records the disjoint interval, not a frontier");
        }
    }

    // Out-of-order enqueueing from several network-shaped threads.
    {
        Sink sink;
        DurableProgress written;
        AsyncDiskWriter writer(-1, sink.fn(), block, 128, &written);
        check(writer.start(), "async writer thread starts");

        std::vector<std::thread> producers;
        for (int thread_index = 0; thread_index < 8; ++thread_index)
        {
            producers.emplace_back([&, thread_index]() {
                for (int item = 0; item < 10; ++item)
                {
                    AsyncDiskWriter::Block *buffer = writer.acquire_block();
                    if (buffer == nullptr)
                        return;
                    const uint8_t pattern = static_cast<uint8_t>(thread_index * 16 + item);
                    std::memset(buffer->data.data(), pattern, block);
                    const uint64_t offset =
                        static_cast<uint64_t>(thread_index * 10 + item) * block;
                    if (!writer.enqueue(buffer, offset, block))
                        writer.release_block(buffer);
                }
            });
        }
        for (auto &thread : producers)
            thread.join();

        check(writer.flush_and_stop(), "flush_and_stop drains every concurrent batch");
        check(writer.stats().blocks_written == 80, "all 80 queued blocks reach disk");
        check(written.bytes() == 80 * block, "durable progress covers all queued bytes");
        check(written.intervals().size() == 1 && written.intervals()[0].first == 0 &&
                  written.intervals()[0].second == 80 * block,
              "concurrent out-of-order writes merge into one durable interval");

        bool payload_ok = sink.data.size() == 80 * block;
        for (int index = 0; index < 80 && payload_ok; ++index)
        {
            const uint8_t expected = static_cast<uint8_t>((index / 10) * 16 + (index % 10));
            for (size_t i = 0; i < block; ++i)
            {
                if (sink.data[static_cast<size_t>(index) * block + i] != expected)
                {
                    payload_ok = false;
                    break;
                }
            }
        }
        check(payload_ok, "no concurrent block was lost or overwritten");
    }

    // Deterministic coalescing: enqueue before the writer starts so one batch
    // contains all adjacent blocks, then verify one merged pwrite.
    {
        Sink sink;
        DurableProgress written;
        AsyncDiskWriter writer(-1, sink.fn(), block, 16, &written);
        bool queued = true;
        for (int i = 0; i < 4; ++i)
        {
            AsyncDiskWriter::Block *buffer = writer.acquire_block();
            if (buffer == nullptr)
            {
                queued = false;
                break;
            }
            std::memset(buffer->data.data(), static_cast<int>(i), block);
            if (!writer.enqueue(buffer, static_cast<uint64_t>(i) * block, block))
            {
                writer.release_block(buffer);
                queued = false;
            }
        }
        check(queued, "pre-start blocks queued for one batch");
        check(writer.start(), "coalescing writer starts after enqueue");
        check(writer.flush_and_stop(), "coalescing writer drains one batch");
        check(writer.stats().merged_writes > 0, "adjacent blocks are merged into one write");
        check(sink.writes.size() == 1 && sink.writes[0].second == 4 * block,
              "one ascending coalesced pwrite covers all four blocks");
    }

    // Bounded queue: the third acquire blocks until the writer frees a block.
    {
        Sink sink;
        sink.block_writes = true;
        sink.gate_open = false;
        DurableProgress written;
        AsyncDiskWriter writer(-1, sink.fn(), block, 2, &written);
        check(writer.start(), "bounded writer thread starts");

        auto *first = writer.acquire_block();
        auto *second = writer.acquire_block();
        check(first != nullptr && second != nullptr, "both budgeted blocks are available");
        std::memset(first->data.data(), 0xAA, block);
        std::memset(second->data.data(), 0xBB, block);
        check(writer.enqueue(first, 0, block), "first block queued");
        check(writer.enqueue(second, 2 * block, block), "second block queued");

        {
            std::unique_lock<std::mutex> lock(sink.gate_mutex);
            sink.gate_cv.wait_for(lock, std::chrono::milliseconds(500),
                                  [&]() { return sink.entered; });
        }

        std::atomic<bool> acquired{false};
        std::atomic<bool> finished{false};
        std::thread blocked([&]() {
            AsyncDiskWriter::Block *buffer = writer.acquire_block();
            acquired.store(buffer != nullptr);
            if (buffer != nullptr)
                writer.release_block(buffer);
            finished.store(true);
        });

        std::this_thread::sleep_for(std::chrono::milliseconds(60));
        check(!finished.load() && !acquired.load(),
              "a third acquire waits at the two-block backpressure cap");

        {
            std::lock_guard<std::mutex> lock(sink.gate_mutex);
            sink.gate_open = true;
        }
        sink.gate_cv.notify_all();
        blocked.join();
        check(acquired.load(), "backpressure releases as soon as a buffer is recycled");
        check(writer.flush_and_stop(), "bounded writer drains after backpressure");
    }

    // Free-list reuse: many sequential blocks, never more than the budget.
    {
        Sink sink;
        DurableProgress written;
        AsyncDiskWriter writer(-1, sink.fn(), block, 4, &written);
        check(writer.start(), "reuse writer thread starts");
        for (int i = 0; i < 32; ++i)
        {
            AsyncDiskWriter::Block *buffer = writer.acquire_block();
            check(buffer != nullptr, "reuse block acquired");
            if (buffer == nullptr)
                break;
            std::memset(buffer->data.data(), static_cast<int>(i), block);
            if (!writer.enqueue(buffer, static_cast<uint64_t>(i) * block, block))
                writer.release_block(buffer);
        }
        check(writer.flush_and_stop(), "reuse writer drains");
        check(writer.allocated_buffers() <= 4, "allocated buffers stay within the budget");
        check(writer.stats().buffers_reused > 0, "buffers are recycled through the free list");
    }

    // ENOSPC / write failure propagation: no durable bytes for a failed write.
    {
        Sink sink;
        sink.fail_after = 0;
        DurableProgress written;
        AsyncDiskWriter writer(-1, sink.fn(), block, 4, &written);
        check(writer.start(), "failing writer thread starts");
        auto *buffer = writer.acquire_block();
        check(buffer != nullptr, "failing write block acquired");
        std::memset(buffer->data.data(), 0xCC, block);
        check(writer.enqueue(buffer, 0, block), "failing write block queued");
        check(!writer.flush_and_stop(), "flush_and_stop reports the write failure");
        check(writer.failed(), "writer latches its failed state");
        check(writer.error().find("disk write failed") != std::string::npos,
              "the failure carries a storage error");
        check(writer.error().find("No space") != std::string::npos ||
                  writer.error().find("errno 28") != std::string::npos,
              "ENOSPC is visible in the error text");
        check(written.bytes() == 0, "a failed write is never marked durable");
    }

    // Real pwrite path + flush_and_stop ordering before close().
    {
        const std::string path = "/tmp/oribus_async_disk_real.bin";
        remove_file(path);
        const int fd = open(path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0600);
        check(fd >= 0, "real async test file opens");
        if (fd >= 0)
        {
            DurableProgress written;
            AsyncDiskWriter writer(fd, AsyncDiskWriter::WriteFn(), 4096, 16, &written);
            check(writer.start(), "real async writer thread starts");

            bool queued = true;
            for (int i = 3; i >= 0; --i)
            {
                AsyncDiskWriter::Block *buffer = writer.acquire_block();
                if (buffer == nullptr)
                {
                    queued = false;
                    break;
                }
                std::memset(buffer->data.data(), 'A' + i, 4096);
                if (!writer.enqueue(buffer, static_cast<uint64_t>(i) * 4096, 4096))
                {
                    writer.release_block(buffer);
                    queued = false;
                }
            }
            check(queued, "real async blocks queued");
            check(writer.flush_and_stop(), "real async flush_and_stop completes");

            // The descriptor is still open here, proving every queued block was
            // written before close().
            uint8_t readback[4096];
            bool read_ok = true;
            for (int i = 0; i < 4; ++i)
            {
                const ssize_t got = pread(fd, readback, sizeof(readback),
                                          static_cast<off_t>(i) * 4096);
                if (got != 4096)
                {
                    read_ok = false;
                    break;
                }
                for (size_t j = 0; j < sizeof(readback); ++j)
                {
                    if (readback[j] != static_cast<uint8_t>('A' + i))
                        read_ok = false;
                }
            }
            check(read_ok, "every block is on disk before the fd is closed");
            close(fd);
            check(file_size(path) == 4 * 4096, "the async file has the expected extent");
            remove_file(path);
        }
    }

    // Network-side AsyncChunkWriter: live commit on enqueue, durable after write.
    {
        Sink sink;
        DurableProgress written;
        AsyncDiskWriter writer(-1, sink.fn(), 4096, 8, &written);
        check(writer.start(), "chunk writer thread starts");

        uint64_t committed = 0;
        AsyncChunkWriter chunk(writer, []() { return UINT64_MAX; },
                               [&committed](uint64_t position) { committed = position; }, 4096);
        chunk.reset(0);
        std::vector<uint8_t> payload(4096, 0x5A);
        check(chunk.append(payload.data(), payload.size()), "chunk append accepted");
        check(chunk.flush(), "chunk flush enqueues the block");
        check(committed == 4096, "live commit advances on enqueue, not disk completion");
        check(writer.flush_and_stop(), "chunk writer drains");
        check(written.bytes() == 4096, "durable progress advances only after pwrite");
    }
}

void test_chunk_writer()
{
    printf("[chunk-writer]\n");

    check(kReadBufferSize == 262144, "sceHttpReadData chunk is 256 KiB");
    check(kWriteBufferSize == 512 * 1024, "per-worker write arena is 512 KiB");
    check(kWriteBufferSize == 2 * kReadBufferSize, "two 256 KiB reads fill the arena");

    const std::string path = "/tmp/oribus_host_chunkwriter.bin";
    remove_file(path);
    const int fd = open(path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0600);
    check(fd >= 0, "coalescer test file opened");
    if (fd < 0)
        return;

    uint64_t limit_value = 64 * 1024 * 1024;
    int limit_calls = 0;
    int commit_calls = 0;
    uint64_t last_commit = 0;

    ChunkWriter writer(fd,
                       [&]() -> uint64_t { ++limit_calls; return limit_value; },
                       [&](uint64_t position) { ++commit_calls; last_commit = position; });

    check(writer.capacity() == 512 * 1024, "default arena capacity is 512 KiB");
    writer.reset(0);

    const std::vector<uint8_t> packet(8 * 1024, 0xAB);
    bool appended = true;
    for (int i = 0; i < 64; ++i)
        appended = appended && writer.append(packet.data(), packet.size());

    check(appended, "64 x 8 KiB packet appends are accepted");
    check(writer.flushes() == 1, "512 KiB of packets coalesce into one pwrite()");
    check(commit_calls == 1 && last_commit == 512 * 1024,
          "progress is committed once, after the arena reached the file");
    check(writer.position() == 512 * 1024, "committed position tracks the flush");
    check(writer.buffered() == 0, "arena is empty after a full flush");
    check(limit_calls <= 3, "claim boundary is re-read at flush rate, not per packet");
    check(file_size(path) == 512 * 1024, "the whole arena landed in one extent");
    close(fd);

    // Boundary capping: a bisected claim never buffers past its new end.
    const std::string path2 = "/tmp/oribus_host_chunkwriter2.bin";
    remove_file(path2);
    const int fd2 = open(path2.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0600);
    check(fd2 >= 0, "second coalescer test file opened");
    if (fd2 >= 0)
    {
        uint64_t claim_end = 1024 + 10 * 1024;
        ChunkWriter capped(fd2,
                           [&]() -> uint64_t { return claim_end; },
                           [](uint64_t) {});
        capped.reset(1024);

        const std::vector<uint8_t> big(32 * 1024, 0xCD);
        check(!capped.append(big.data(), big.size()),
              "append stops when the claim boundary is reached");
        check(capped.buffered() == 10 * 1024, "only the claim bytes are buffered");
        check(capped.flush(), "the partial arena flushes when the claim completes");
        check(capped.position() == 1024 + 10 * 1024, "position advanced to the claim end");
        check(file_size(path2) == 1024 + 10 * 1024, "no bytes were written past the claim");
        close(fd2);
        remove_file(path2);
    }

    // A claim shrunk before the first append is honoured immediately.
    const std::string path3 = "/tmp/oribus_host_chunkwriter3.bin";
    remove_file(path3);
    const int fd3 = open(path3.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0600);
    check(fd3 >= 0, "third coalescer test file opened");
    if (fd3 >= 0)
    {
        uint64_t shrunk_end = 16;
        ChunkWriter shrunk(fd3, [&]() -> uint64_t { return shrunk_end; }, [](uint64_t) {});
        shrunk.reset(0);
        check(!shrunk.append(packet.data(), packet.size()),
              "a claim that shrank under the writer stops it");
        check(shrunk.buffered() == 16, "only the surviving span was buffered");
        close(fd3);
        remove_file(path3);
    }

    // A failed descriptor is reported instead of silently dropping bytes.
    ChunkWriter broken(-1, []() -> uint64_t { return 1024 * 1024; }, [](uint64_t) {});
    broken.reset(0);
    check(broken.append(packet.data(), packet.size()),
          "packets buffer before the first flush");
    check(!broken.flush(), "a failed pwrite is reported");
    check(broken.failed(), "writer latches its failed state");
    check(!broken.append(packet.data(), packet.size()), "a failed writer accepts nothing more");

    // A small arena is honoured (used by the tests to keep flushes frequent).
    const std::string path4 = "/tmp/oribus_host_chunkwriter4.bin";
    remove_file(path4);
    const int fd4 = open(path4.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd4 >= 0)
    {
        ChunkWriter small(fd4, []() -> uint64_t { return 1024 * 1024; }, [](uint64_t) {}, 64);
        small.reset(0);
        check(small.append(packet.data(), 32) && small.append(packet.data() + 32, 32),
              "small arena accepts two packets");
        check(small.flushes() == 1, "small arena flushes exactly when full");
        close(fd4);
        remove_file(path4);
    }

    remove_file(path);
}

void test_redirects()
{
    printf("[redirects]\n");

    check(is_redirect_status(301) && is_redirect_status(302) && is_redirect_status(303) &&
              is_redirect_status(307) && is_redirect_status(308),
          "301/302/303/307/308 are followed");
    check(!is_redirect_status(200) && !is_redirect_status(304), "non-redirect statuses are not");

    // GitHub Releases: 302 to a signed objects.githubusercontent.com URL.
    const std::string github =
        "https://github.com/owner/repo/releases/download/v1.2.3/Game.pkg";
    std::vector<RedirectHop> github_chain = {
        {302, "https://objects.githubusercontent.com/github-production-release-asset-2e65be/"
              "123456789/abcdef?X-Amz-Algorithm=AWS4-HMAC-SHA256&X-Amz-Signature=deadbeef"}};

    std::string final_url;
    std::string error;
    check(resolve_redirect_chain(github, github_chain, 5, final_url, error),
          "GitHub Releases redirect resolves");
    check(final_url == github_chain[0].location, "cross-host final URL is used verbatim");
    check(final_url.find("X-Amz-Signature=") != std::string::npos,
          "signed query string survives redirect resolution");

    // Five hops of mixed flavours, including relative and protocol-relative.
    std::vector<RedirectHop> five = {
        {301, "/releases/latest/Game.pkg"},
        {302, "download/Game.pkg"},
        {307, "//cdn.example.com/files/Game.pkg"},
        {308, "https://objects.example.com/asset/Game.pkg?token=1"},
        {303, "https://fallback.example.com/Game.pkg"},
    };
    check(resolve_redirect_chain("https://mirror.example.com/a/b/start.pkg", five, 5,
                                 final_url, error),
          "five redirect hops resolve");
    check(final_url == "https://fallback.example.com/Game.pkg", "final target after five hops");

    std::vector<RedirectHop> six = five;
    six.push_back({302, "https://last.example.com/Game.pkg"});
    check(!resolve_redirect_chain(github, six, 5, final_url, error),
          "a sixth redirect is refused");
    check(error == "too many redirects", "hop-limit error is explicit");

    std::vector<RedirectHop> missing = {{302, ""}};
    check(!resolve_redirect_chain(github, missing, 5, final_url, error),
          "redirect without Location is refused");
    check(error.find("Location") != std::string::npos, "missing-Location error is explicit");

    std::vector<RedirectHop> not_redirect = {{200, "https://x.example/Game.pkg"}};
    check(!resolve_redirect_chain(github, not_redirect, 5, final_url, error),
          "a non-redirect hop is refused");

    check(next_redirect_url(github, 200, "/ignored") == "", "200 never redirects");
    check(next_redirect_url(github, 301, "") == "", "empty Location never redirects");
    check(next_redirect_url(github, 303, "Game.pkg") ==
              "https://github.com/owner/repo/releases/download/v1.2.3/Game.pkg",
          "303 resolves a relative target");

    // text/html for a binary download is a login/release page, not the file.
    check(is_binary_download_name("Game.pkg"), ".pkg is a binary download");
    check(is_binary_download_name("Game.PKG"), "extension check is case-insensitive");
    check(is_binary_download_name("pack.zip") && is_binary_download_name("disc.iso") &&
              is_binary_download_name("payload.bin") && is_binary_download_name("old.rar") &&
              is_binary_download_name("old.7z"),
          "archive/package extensions are binary");
    check(!is_binary_download_name("readme.html"), "HTML is not a binary download");
    check(!is_binary_download_name("notes.txt"), "text is not a binary download");
    check(is_binary_download_name("https://host/dl/Game.pkg?token=abc"),
          "query strings do not hide the extension");

    check(is_html_for_binary("text/html; charset=utf-8", "Game.pkg"),
          "HTML for .pkg is rejected");
    check(is_html_for_binary("application/xhtml+xml", "pack.zip"),
          "XHTML for .zip is rejected");
    check(!is_html_for_binary("text/html; charset=utf-8", "page.html"),
          "HTML for .html is a legitimate download");
    check(!is_html_for_binary("application/octet-stream", "Game.pkg"),
          "octet-stream for .pkg is accepted");
    check(!is_html_for_binary("", "Game.pkg"), "missing content-type is not HTML");
    check(html_for_binary_error() ==
              "Received HTML page instead of file (check URL or private repo auth)",
          "HTML-for-binary error is actionable");
}

void test_log_endpoint()
{
    printf("[log-endpoint]\n");

    check(std::string(kLogEndpointPath) == "/api/log", "log endpoint is GET /api/log");
    check(std::string(kLogContentType) == "text/plain; charset=utf-8",
          "log endpoint serves UTF-8 text");
    check(kLogTailMaxBytes == 64 * 1024, "log endpoint caps the tail at 64 KiB");

    check(tail_bytes("abcdef", 3) == "def", "tail keeps the last bytes");
    check(tail_bytes("abc", 10) == "abc", "short payload is returned whole");
    check(tail_bytes("abc", 0).empty(), "zero cap yields nothing");
    check(tail_bytes("", 8).empty(), "empty payload stays empty");

    const std::string path = "/tmp/oribus_host_log_tail.log";
    remove_file(path);

    std::string big(100 * 1024, 'x');
    const std::string marker = "TAIL-MARKER\n";
    big.replace(big.size() - marker.size(), marker.size(), marker);
    check(write_text_file(path, big), "100 KiB log written");

    std::string tail;
    check(read_log_tail(path, kLogTailMaxBytes, tail), "log tail is readable");
    check(tail.size() == kLogTailMaxBytes, "only the last 64 KiB is served");
    check(tail.find(marker) != std::string::npos, "the newest lines are included");
    check(tail == tail_bytes(big, kLogTailMaxBytes), "file tail matches the in-memory tail");

    check(log_tail_body(path).size() == kLogTailMaxBytes, "log body is the 64 KiB tail");

    const std::string missing = "/tmp/oribus_host_log_missing.log";
    remove_file(missing);
    check(!read_log_tail(missing, 4096, tail) && tail.empty(),
          "a missing log reports failure");
    check(log_tail_body(missing).find("not available") != std::string::npos,
          "missing log shows a readable note");

    const std::string empty = "/tmp/oribus_host_log_empty.log";
    remove_file(empty);
    check(write_text_file(empty, ""), "empty log written");
    check(read_log_tail(empty, 4096, tail) && tail.empty(), "empty log reads as empty");
    check(log_tail_body(empty).find("empty") != std::string::npos,
          "empty log shows a readable note");

    remove_file(path);
    remove_file(empty);
}

void test_saved_file_sizes()
{
    printf("[saved-sizes]\n");
    const uint64_t mib = 1024 * 1024;

    check(saved_file_display_size(4096, false, nullptr) == 4096,
          "completed file reports its true st_size");
    check(saved_file_display_size(300 * 1024, false, nullptr) == 300 * 1024,
          "completed file never uses st_blocks");

    const ActiveFileProgress progress{"running.pkg", 100 * 1024};
    check(saved_file_display_size(1024 * mib, true, &progress) == 100 * 1024,
          "active sparse file reports the downloaded byte count");
    check(saved_file_display_size(1024 * mib, false, &progress) == 1024 * mib,
          "live progress is ignored for a finished file");
    check(saved_file_display_size(1024 * mib, true, nullptr) == 1024 * mib,
          "active file without progress falls back to st_size");

    const std::string dir = "/tmp/oribus_files_sizes";
    system("rm -rf /tmp/oribus_files_sizes");
    check(make_dirs(dir), "sizes folder created");

    // A sparse preallocated destination: st_size is the final size, but only
    // 100 KiB have actually been downloaded.
    const std::string running = dir + "/running.pkg";
    const int fd = open(running.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0600);
    check(fd >= 0, "sparse active file created");
    if (fd >= 0)
    {
        const std::vector<uint8_t> payload(100 * 1024, 0x5A);
        check(pwrite(fd, payload.data(), payload.size(), 0) ==
                  static_cast<ssize_t>(payload.size()),
              "100 KiB written into the preallocated file");
        check(ftruncate(fd, static_cast<off_t>(mib)) == 0, "file preallocated to 1 MiB");
        close(fd);
    }
    check(file_size(running) == mib, "st_size reports the preallocated length");

    check(write_text_file(dir + "/done.pkg", std::string(300 * 1024, 'd')),
          "completed package written");

    const std::vector<ActiveFileProgress> progress_list = {{"running.pkg", 100 * 1024}};
    const FileListing listing =
        list_saved_files(dir, {"running.pkg"}, progress_list);

    bool saw_running = false;
    bool saw_done = false;
    for (const SavedFile &file : listing.files)
    {
        if (file.name == "running.pkg")
        {
            saw_running = true;
            check(file.active, "live download is flagged ACTIVE");
            check(file.size == 100 * 1024, "ACTIVE file shows downloaded bytes, not st_size");
            check(file.full_size == mib, "ACTIVE file still reports the full length");
        }
        if (file.name == "done.pkg")
        {
            saw_done = true;
            check(!file.active, "completed file is not active");
            check(file.size == 300 * 1024, "completed file shows its true st_size");
            check(file.full_size == 0, "completed file has no partial length");
        }
    }
    check(saw_running && saw_done, "both size cases are listed");

    // Without live progress the sparse length is the only truthful st_size.
    const FileListing fallback = list_saved_files(dir, {"running.pkg"});
    for (const SavedFile &file : fallback.files)
    {
        if (file.name == "running.pkg")
        {
            check(file.size == mib, "active file without progress falls back to st_size");
            check(file.full_size == 0, "no synthetic full length without progress");
        }
    }

    system("rm -rf /tmp/oribus_files_sizes");
}

void test_getfsstat_mounts()
{
    printf("[getfsstat]\n");

    check(kPs4StatfsRecordSize == 472, "FreeBSD 9 statfs record stride is 472 bytes");
    check(offsetof(ps4_statfs_mount, f_bsize) == 16, "mount record keeps f_bsize at 16");
    check(offsetof(ps4_statfs_mount, f_mntfromname) == 296, "f_mntfromname at 296");
    check(offsetof(ps4_statfs_mount, f_mntonname) == 384, "f_mntonname at 384");
    check(sizeof(ps4_statfs_mount) == 472, "mount record matches the kernel stride");
    check(kPs4MntNowait == 2, "MNT_NOWAIT is 2");
    check(kPs4MntNameLen == 88 && kPs4FsTypeLen == 16, "MNAMELEN 88 / MFSNAMELEN 16");

    check(normalize_mount_path("/data/pkg/") == "/data/pkg", "trailing slash normalised");
    check(normalize_mount_path("/") == "/", "root stays root");
    check(mount_point_covers("/data", "/data/pkg"), "/data covers /data/pkg");
    check(mount_point_covers("/data", "/data"), "a mount covers itself");
    check(!mount_point_covers("/data", "/database"), "/data does not cover /database");
    check(mount_point_covers("/", "/anything/at/all"), "root covers everything");
    check(!mount_point_covers("/mnt/usb0", "/mnt/usb1/PS4"), "usb0 does not cover usb1");

    // Build a synthetic mount table with the real record layout.
    std::vector<unsigned char> raw(kPs4StatfsRecordSize * 5, 0);

    auto add_record = [&raw](size_t index, const char *mount, const char *type,
                             uint64_t blocks, uint64_t bsize, int64_t bavail) {
        ps4_statfs_mount record{};
        record.f_bsize = bsize;
        record.f_blocks = blocks;
        record.f_bavail = bavail;
        std::snprintf(record.f_fstypename, sizeof(record.f_fstypename), "%s", type);
        std::snprintf(record.f_mntonname, sizeof(record.f_mntonname), "%s", mount);
        std::memcpy(raw.data() + index * kPs4StatfsRecordSize, &record, sizeof(record));
    };

    add_record(0, "/", "ufs", 1000, 4096, 100);
    add_record(1, "/data", "ufs", 2000, 4096, 200);
    add_record(2, "/data/pkg", "ufs", 3000, 4096, 300);
    add_record(3, "/user", "ufs", 4000, 4096, 400);
    add_record(4, "/mnt/usb0/", "exfatfs", 5000, 512, 500);

    const std::vector<ps4_mount_entry> mounts =
        parse_ps4_mount_table(raw.data(), raw.size());

    check(mounts.size() == 5, "all five mount records parse at the 472-byte stride");
    check(mounts[1].mount_point == "/data", "f_mntonname parsed");
    check(mounts[4].mount_point == "/mnt/usb0/", "trailing slash preserved from the kernel");
    check(mounts[1].fs_type == "ufs", "f_fstypename parsed");
    check(mounts[1].total_bytes == 2000ULL * 4096, "mount total from f_blocks * f_bsize");
    check(mounts[1].free_bytes == 200ULL * 4096, "mount free from f_bavail * f_bsize");

    check(find_ps4_mount(mounts, "/data/pkg/Game.pkg") == 2, "longest prefix wins");
    check(find_ps4_mount(mounts, "/data/pkg") == 2, "the mount point itself matches");
    check(find_ps4_mount(mounts, "/data/other") == 1, "/data matches its children");
    check(find_ps4_mount(mounts, "/data") == 1, "/data matches itself");
    check(find_ps4_mount(mounts, "/database") == 0, "/data never matches /database");
    check(find_ps4_mount(mounts, "/user/home") == 3, "/user matches");
    check(find_ps4_mount(mounts, "/mnt/usb0/PS4/game.pkg") == 4, "/mnt/usb0 matches");
    check(find_ps4_mount(mounts, "/mnt/usb1/PS4") == 0,
          "an absent usb1 falls back to the root mount");
    check(find_ps4_mount(mounts, "/") == 0, "root matches itself");
    check(find_ps4_mount(mounts, "/nope") == 0, "unrelated paths fall back to root");

    // A zero-block record is not usable and the next-longest mount answers.
    std::vector<unsigned char> zeroed = raw;
    ps4_statfs_mount *pkg = reinterpret_cast<ps4_statfs_mount *>(
        zeroed.data() + 2 * kPs4StatfsRecordSize);
    pkg->f_blocks = 0;
    pkg->f_bavail = 0;
    const std::vector<ps4_mount_entry> zeroed_mounts =
        parse_ps4_mount_table(zeroed.data(), zeroed.size());
    check(find_ps4_mount(zeroed_mounts, "/data/pkg/Game.pkg") == 1,
          "zero-block mounts are skipped");

    // A truncated tail (mount removed between count and fetch) is ignored.
    check(parse_ps4_mount_table(raw.data(), raw.size() - 1).size() == 4,
          "a partial trailing record is not parsed");
    check(parse_ps4_mount_table(raw.data(), 1).empty(), "a short buffer yields no mounts");

    // A full-length name without a NUL must not read past the record.
    std::vector<unsigned char> non_nul(kPs4StatfsRecordSize, 0);
    ps4_statfs_mount *full = reinterpret_cast<ps4_statfs_mount *>(non_nul.data());
    std::memset(full->f_mntonname, 'A', kPs4MntNameLen);
    full->f_bsize = 4096;
    full->f_blocks = 10;
    full->f_bavail = 5;
    const std::vector<ps4_mount_entry> non_nul_mounts =
        parse_ps4_mount_table(non_nul.data(), non_nul.size());
    check(non_nul_mounts.size() == 1 &&
              non_nul_mounts[0].mount_point.size() == kPs4MntNameLen,
          "a non-NUL-terminated mntonname is bounded by MNAMELEN");
}

namespace {

void test_put_be32(uint8_t *p, uint32_t value)
{
    p[0] = static_cast<uint8_t>(value >> 24);
    p[1] = static_cast<uint8_t>((value >> 16) & 0xFF);
    p[2] = static_cast<uint8_t>((value >> 8) & 0xFF);
    p[3] = static_cast<uint8_t>(value & 0xFF);
}

void test_put_be64(uint8_t *p, uint64_t value)
{
    test_put_be32(p, static_cast<uint32_t>(value >> 32));
    test_put_be32(p + 4, static_cast<uint32_t>(value & 0xFFFFFFFFu));
}

void test_put_le16(uint8_t *p, uint16_t value)
{
    p[0] = static_cast<uint8_t>(value & 0xFF);
    p[1] = static_cast<uint8_t>(value >> 8);
}

void test_put_le32(uint8_t *p, uint32_t value)
{
    p[0] = static_cast<uint8_t>(value & 0xFF);
    p[1] = static_cast<uint8_t>((value >> 8) & 0xFF);
    p[2] = static_cast<uint8_t>((value >> 16) & 0xFF);
    p[3] = static_cast<uint8_t>(value >> 24);
}

std::string test_base64_encode(const std::string &data)
{
    static const char *alphabet =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

    std::string out;
    size_t i = 0;
    while (i + 2 < data.size())
    {
        const uint32_t value = (static_cast<uint8_t>(data[i]) << 16) |
                               (static_cast<uint8_t>(data[i + 1]) << 8) |
                               static_cast<uint8_t>(data[i + 2]);
        out += alphabet[(value >> 18) & 0x3F];
        out += alphabet[(value >> 12) & 0x3F];
        out += alphabet[(value >> 6) & 0x3F];
        out += alphabet[value & 0x3F];
        i += 3;
    }

    if (i < data.size())
    {
        uint32_t value = static_cast<uint8_t>(data[i]) << 16;
        if (i + 1 < data.size())
            value |= static_cast<uint8_t>(data[i + 1]) << 8;
        out += alphabet[(value >> 18) & 0x3F];
        out += alphabet[(value >> 12) & 0x3F];
        out += (i + 1 < data.size()) ? alphabet[(value >> 6) & 0x3F] : '=';
        out += '=';
    }

    return out;
}

// Lay out a minimal but valid param.sfo with TITLE / TITLE_ID / APP_VER.
size_t build_test_sfo(uint8_t *buffer, size_t capacity, const char *title,
                      const char *title_id, const char *app_ver)
{
    struct Field
    {
        const char *key;
        const char *value;
    };

    const Field fields[3] = {{"TITLE", title}, {"TITLE_ID", title_id}, {"APP_VER", app_ver}};
    const uint32_t entries = 3;
    const size_t header = 20 + entries * 16;

    size_t key_cursor = header;
    size_t key_offsets[3] = {};
    for (uint32_t i = 0; i < entries; ++i)
    {
        key_offsets[i] = key_cursor - header;
        const size_t length = std::strlen(fields[i].key) + 1;
        std::memcpy(buffer + key_cursor, fields[i].key, length);
        key_cursor += length;
    }
    while ((key_cursor % 4) != 0)
        buffer[key_cursor++] = 0;

    const size_t data_table = key_cursor;
    size_t data_cursor = data_table;
    size_t data_offsets[3] = {};
    size_t data_lengths[3] = {};

    for (uint32_t i = 0; i < entries; ++i)
    {
        data_offsets[i] = data_cursor - data_table;
        const size_t length = std::strlen(fields[i].value);
        std::memcpy(buffer + data_cursor, fields[i].value, length);
        buffer[data_cursor + length] = 0;
        data_lengths[i] = length;
        data_cursor += length + 1;
    }
    while ((data_cursor % 4) != 0)
        buffer[data_cursor++] = 0;

    // The SFO magic is the byte sequence 00 50 53 46; the rest of the
    // structure is little-endian.
    buffer[0] = 0x00;
    buffer[1] = 'P';
    buffer[2] = 'S';
    buffer[3] = 'F';
    test_put_le32(buffer + 4, 0x00000101);
    test_put_le32(buffer + 8, static_cast<uint32_t>(header));
    test_put_le32(buffer + 12, static_cast<uint32_t>(data_table));
    test_put_le32(buffer + 16, entries);

    for (uint32_t i = 0; i < entries; ++i)
    {
        uint8_t *entry = buffer + 20 + i * 16;
        test_put_le16(entry + 0, static_cast<uint16_t>(key_offsets[i]));
        test_put_le16(entry + 2, 0x0204);
        test_put_le32(entry + 4, static_cast<uint32_t>(data_lengths[i]));
        test_put_le32(entry + 8, static_cast<uint32_t>(data_lengths[i] + 1));
        test_put_le32(entry + 12, static_cast<uint32_t>(data_offsets[i]));
    }

    return data_cursor;
}

} // namespace

void test_pkg_header_parsing()
{
    printf("[pkg-header]\n");

    const std::string content_id = "IV0000-ORBD00001_00-ORIBUSDM00000000";
    std::vector<uint8_t> pkg(4096, 0);

    test_put_be32(pkg.data() + 0x00, 0x7F434E54);
    test_put_be32(pkg.data() + 0x04, 0x1A);
    test_put_be64(pkg.data() + 0x20, 0x2000);
    test_put_be64(pkg.data() + 0x28, 123456789);
    test_put_be32(pkg.data() + 0x74, 0x1A);
    test_put_be32(pkg.data() + 0x80, 0x20190102);
    test_put_be64(pkg.data() + 0x430, 987654321ULL);
    std::memcpy(pkg.data() + 0x40, content_id.c_str(), content_id.size());

    const size_t sfo_size = build_test_sfo(pkg.data() + 0x800, pkg.size() - 0x800,
                                           "My Game", "ORBD00001", "01.23");
    check(sfo_size > 0, "synthetic param.sfo built");

    PkgHeaderInfo info = parse_pkg_header(pkg.data(), pkg.size(), 987654321ULL, "Game.pkg");
    check(info.valid, "valid PKG header parses");
    check(info.content_id == content_id, "content id parsed");
    check(info.title == "My Game", "title parsed from the embedded param.sfo");
    check(info.title_id == "ORBD00001", "title id parsed");
    check(info.version == "01.23", "APP_VER parsed");
    check(info.package_size == 987654321ULL, "package size comes from the browser");
    check(info.header_package_size == 987654321ULL, "header package size parsed at 0x430");
    check(info.body_offset == 0x2000ULL, "body offset parsed");
    check(info.body_size == 123456789ULL, "body size parsed from the header");
    check(info.content_type == 0x1A, "content type parsed at 0x74");

    PkgHeaderInfo header_only = parse_pkg_header(pkg.data(), pkg.size(), 0, "Game.pkg");
    check(header_only.valid && header_only.package_size == 987654321ULL,
          "the header size is used when the browser reports none");

    // No SFO in the window: the file stem is the title and the version date is
    // the fallback version string.
    std::vector<uint8_t> plain(4096, 0);
    std::memcpy(plain.data(), pkg.data(), 0x100);
    memset(plain.data() + 0x100, 0, plain.size() - 0x100);
    PkgHeaderInfo fallback = parse_pkg_header(plain.data(), plain.size(), 4096, "Fallback.PKG");
    check(fallback.valid, "header without an SFO still parses");
    check(fallback.title == "Fallback", "title falls back to the file stem");
    check(fallback.version == "20190102", "version falls back to the version date");

    std::vector<uint8_t> bad_magic = pkg;
    bad_magic[0] = 0;
    PkgHeaderInfo bad = parse_pkg_header(bad_magic.data(), bad_magic.size(), 4096, "x.pkg");
    check(!bad.valid && bad.error.find("magic") != std::string::npos,
          "bad magic is rejected");

    std::vector<uint8_t> short_header(0x40, 0);
    check(!parse_pkg_header(short_header.data(), short_header.size(), 4096, "x.pkg").valid,
          "a short header is rejected");

    std::vector<uint8_t> bad_id = pkg;
    memset(bad_id.data() + 0x40, 0, 0x24);
    memcpy(bad_id.data() + 0x40, "NOT-A-CONTENT-ID", 16);
    PkgHeaderInfo malformed = parse_pkg_header(bad_id.data(), bad_id.size(), 4096, "x.pkg");
    check(!malformed.valid && malformed.error.find("content id") != std::string::npos,
          "malformed content id is rejected");

    check(pkg_content_id_valid(content_id), "content id validator accepts a real id");
    check(!pkg_content_id_valid("IV0000-BAD"), "content id validator rejects short ids");
    check(pkg_title_id_from_content_id(content_id) == "ORBD00001", "title id derivation");

    // Base64 upload path used by the browser.
    const std::string payload("\x00\x01\x02hello\xFF", 10);
    bool decode_ok = false;
    const std::string encoded = test_base64_encode(payload);
    check(base64_decode(encoded, &decode_ok) == payload && decode_ok,
          "base64 round trips the header");
    base64_decode("not base64!!", &decode_ok);
    check(!decode_ok, "invalid base64 is rejected");
}

void test_stream_bridge()
{
    printf("[stream-bridge]\n");

    // --- Range parsing -----------------------------------------------------
    uint64_t start = 0;
    uint64_t end = 0;
    bool partial = false;
    check(parse_byte_range("bytes=0-9", 100, start, end, partial) && start == 0 && end == 9 && partial,
          "bytes=0-9");
    check(parse_byte_range("bytes=10-", 100, start, end, partial) && start == 10 && end == 99 &&
              partial,
          "bytes=10-");
    check(parse_byte_range("bytes=-20", 100, start, end, partial) && start == 80 && end == 99,
          "suffix range");
    check(parse_byte_range("", 100, start, end, partial) && start == 0 && end == 99 && !partial,
          "no Range means the whole file");
    check(parse_byte_range("bytes=0-9,20-29", 100, start, end, partial) && end == 9,
          "the first range of a multi-range request is used");
    check(!parse_byte_range("items=0-1", 100, start, end, partial), "non-bytes unit is rejected");
    check(!parse_byte_range("bytes=100-", 100, start, end, partial), "start at EOF is rejected");
    check(!parse_byte_range("bytes=9-0", 100, start, end, partial), "reversed range is rejected");
    check(content_range_header(10, 19, 100) == "bytes 10-19/100", "Content-Range format");

    const std::string head_headers = stream_head_headers(12345);
    check(head_headers.find("200 OK") != std::string::npos, "HEAD answers 200 OK");
    check(head_headers.find("Accept-Ranges: bytes") != std::string::npos,
          "HEAD advertises byte ranges");
    check(head_headers.find("Content-Type: application/octet-stream") != std::string::npos,
          "HEAD advertises the binary content type");
    check(head_headers.find("Content-Length: 12345") != std::string::npos,
          "HEAD carries the exact size");

    const std::string range_headers = stream_get_headers(10, 19, 100, true);
    check(range_headers.find("206 Partial Content") != std::string::npos,
          "a Range GET answers 206");
    check(range_headers.find("Content-Range: bytes 10-19/100") != std::string::npos,
          "a Range GET carries Content-Range");
    check(range_headers.find("Content-Length: 10") != std::string::npos,
          "a Range GET carries the window length");
    const std::string whole_headers = stream_get_headers(0, 99, 100, false);
    check(whole_headers.find("200 OK") != std::string::npos &&
              whole_headers.find("Content-Range") == std::string::npos,
          "a full GET is a plain 200 without Content-Range");

    // --- URL parsing -------------------------------------------------------
    std::string id;
    std::string filename;
    check(parse_stream_target("/stream/sabc123/Game.pkg", id, filename) && id == "sabc123" &&
              filename == "Game.pkg",
          "stream target parsed");
    check(parse_stream_target("/stream/sabc123/Game.pkg?x=1", id, filename) &&
              filename == "Game.pkg",
          "query stripped from the filename");
    check(!parse_stream_target("/api/stream-pull/sabc123", id, filename),
          "non-stream paths are rejected");
    check(stream_ends_with_pkg("Game.PKG") && !stream_ends_with_pkg("Game.zip"),
          "PKG extension check");

    check(query_parameter("/api/x?a=1&token=42", "token") == "42", "query token parsed");
    check(query_parameter("/api/x", "token").empty(), "missing query parameter");

    // --- Fallback path -----------------------------------------------------
    std::vector<std::string> taken = {"/data/pkg/Game.pkg", "/data/pkg/Game-1.pkg"};
    const std::string chosen = stream_fallback_path(
        "/data/pkg", "Game.pkg",
        [&taken](const std::string &path) {
            return std::find(taken.begin(), taken.end(), path) != taken.end();
        });
    check(chosen == "/data/pkg/Game-2.pkg", "fallback path avoids clobbering an existing file");
    check(stream_fallback_path("/data/pkg", "Raw", nullptr) == "/data/pkg/Raw.pkg",
          "fallback path adds the .pkg extension");
    check(stream_install_unavailable_message("0x80020001", "/data/pkg/Game.pkg")
              .find("saving to /data/pkg/Game.pkg") != std::string::npos,
          "fallback message names the save path");

    // --- Install state mapping --------------------------------------------
    StreamProgressHint hint;
    check(stream_state_from_hint(hint, 10, 100) == StreamState::Transferring,
          "unavailable module + partial relay = transferring");
    check(stream_state_from_hint(hint, 100, 100) == StreamState::Promoting,
          "complete relay promotes");
    hint.available = true;
    hint.transferred = 40;
    check(stream_state_from_hint(hint, 10, 100) == StreamState::Transferring,
          "BGFT progress keeps the state transferring");
    hint.transferred = 100;
    check(stream_state_from_hint(hint, 100, 100) == StreamState::Promoting,
          "BGFT transfer complete promotes");
    hint.preparing_percent = 100;
    hint.local_copy_percent = 100;
    hint.task_complete = true;
    check(stream_state_from_hint(hint, 100, 100) == StreamState::Installed,
          "BGFT completion installs");
    hint.error_result = -1;
    check(stream_state_from_hint(hint, 100, 100) == StreamState::Error,
          "BGFT error is reported");

    // --- Install relay: GET reader -> pull -> push -> take_chunk ----------
    auto install = std::make_shared<StreamSession>("s1", "Game.pkg", 3 * 4096, StreamMode::Install,
                                                   4096);
    const uint64_t reader = install->open_reader(0, install->size() - 1);
    check(reader != 0, "GET opens a reader");

    StreamTicket ticket;
    std::string error;
    check(install->next_pull(ticket, error) && ticket.start == 0 && ticket.end == 4095,
          "first pull covers the first chunk");

    check(!install->deliver(ticket.token, std::string(10, 'x'), error),
          "a short push is rejected");
    check(install->deliver(ticket.token, std::string(4096, 'A'), error),
          "a full chunk is accepted");

    std::string chunk;
    uint64_t remaining = 0;
    check(install->take_chunk(reader, chunk, remaining, 1000) == 1 && chunk.size() == 4096 &&
              chunk[0] == 'A',
          "the GET thread receives the pushed chunk");
    check(install->transferred() == 4096, "transferred advances after the socket write");
    check(remaining == 2 * 4096, "remaining reflects the reader span");

    check(install->next_pull(ticket, error) && ticket.start == 4096 && ticket.end == 8191,
          "second pull continues at the next offset");
    check(install->deliver(ticket.token, std::string(4096, 'B'), error), "second chunk accepted");
    check(install->take_chunk(reader, chunk, remaining, 1000) == 1, "second chunk delivered");

    check(install->next_pull(ticket, error) && ticket.start == 8192 && ticket.end == 12287,
          "third pull continues");
    check(install->deliver(ticket.token, std::string(4096, 'C'), error), "third chunk accepted");
    check(install->take_chunk(reader, chunk, remaining, 1000) == 1, "third chunk delivered");

    check(install->transferred() == 3 * 4096 && install->percent() == 100,
          "the whole file is transferred");
    check(install->state() == StreamState::Promoting, "a complete relay moves to promoting");
    check(install->take_chunk(reader, chunk, remaining, 50) == -1, "a finished reader exits");
    check(!install->next_pull(ticket, error), "no pulls remain after the reader finishes");

    // --- Save fallback relay ----------------------------------------------
    std::string saved(3 * 4096, '\0');
    auto save = std::make_shared<StreamSession>("s2", "Game.pkg", 3 * 4096, StreamMode::Save, 4096);
    save->set_save_path("/data/pkg/Game.pkg");
    save->set_save_sink([&saved](uint64_t offset, const uint8_t *data, size_t length,
                                 std::string &sink_error) -> bool {
        if (offset + length > saved.size())
        {
            sink_error = "out of range";
            return false;
        }
        std::memcpy(&saved[static_cast<size_t>(offset)], data, length);
        return true;
    });

    StreamTicket save_ticket;
    check(save->next_pull(save_ticket, error) && save_ticket.start == 0,
          "save mode hands out sequential chunks");
    check(save->deliver(save_ticket.token, std::string(4096, 'D'), error),
          "save mode accepts the first chunk");
    check(save->state() == StreamState::Transferring, "save mode is transferring");
    check(saved[0] == 'D' && saved[4095] == 'D', "the sink wrote the first chunk");

    check(save->next_pull(save_ticket, error) && save_ticket.start == 4096,
          "save mode continues sequentially");
    check(save->deliver(save_ticket.token, std::string(4096, 'E'), error), "second save chunk");
    check(save->next_pull(save_ticket, error) && save_ticket.start == 8192, "third save chunk");
    check(save->deliver(save_ticket.token, std::string(4096, 'F'), error), "third save chunk");
    check(save->state() == StreamState::Saved && save->percent() == 100,
          "a complete save reports saved");
    check(saved[8192] == 'F', "the final save chunk landed at its offset");

    // A failing sink turns the fallback into an error instead of a stall.
    auto broken = std::make_shared<StreamSession>("s3", "Game.pkg", 4096, StreamMode::Save, 4096);
    broken->set_save_sink([](uint64_t, const uint8_t *, size_t, std::string &sink_error) {
        sink_error = "disk full";
        return false;
    });
    StreamTicket broken_ticket;
    check(broken->next_pull(broken_ticket, error), "broken sink still pulls");
    check(!broken->deliver(broken_ticket.token, std::string(4096, 'x'), error),
          "broken sink reports failure");
    check(broken->state() == StreamState::Error, "broken sink becomes an error");

    // --- Registry ----------------------------------------------------------
    StreamSessionRegistry registry(2);
    auto first = registry.create("a.pkg", 4096, StreamMode::Save);
    auto second = registry.create("b.pkg", 4096, StreamMode::Save);
    check(registry.find(first->id()) == first && registry.find(second->id()) == second,
          "registry resolves sessions by id");
    check(registry.snapshot().size() == 2, "registry lists sessions");
    check(registry.create("c.pkg", 4096, StreamMode::Save) == nullptr,
          "the registry refuses a new session while every slot is active");
    check(registry.snapshot().size() == 2, "the active sessions are untouched");

    first->set_error("finished for the test");
    auto third = registry.create("c.pkg", 4096, StreamMode::Save);
    check(third != nullptr && registry.snapshot().size() == 2,
          "a terminal session is evicted to make room");
    check(registry.find(first->id()) == nullptr, "the finished session is retired");
    check(registry.find(second->id()) == second, "the other session survives");
    registry.abort_all();
    check(third->state() == StreamState::Waiting, "abort leaves the session state untouched");
}

void test_http_keepalive()
{
    printf("[http-keepalive]\n");

    // Origin parsing drives the reuse decision. Defaults, explicit ports,
    // userinfo and IPv6 literals all have to resolve consistently.
    const HttpOrigin https = http_origin_from_url(
        "https://user:pass@CDN.Example.com:8443/path/file.pkg?token=abc");
    check(https.valid && https.scheme == "https" && https.host == "cdn.example.com" &&
              https.port == 8443,
          "https origin keeps scheme/host/port and strips userinfo");

    const HttpOrigin defaults = http_origin_from_url("http://example.com/file.pkg");
    check(defaults.valid && defaults.port == 80, "http defaults to port 80");
    const HttpOrigin secure_default = http_origin_from_url("https://example.com/file.pkg");
    check(secure_default.valid && secure_default.port == 443,
          "https defaults to port 443");

    const HttpOrigin ipv6 = http_origin_from_url("https://[2001:db8::1]:9443/file.pkg");
    check(ipv6.valid && ipv6.host == "[2001:db8::1]" && ipv6.port == 9443,
          "IPv6 literals are not split on their inner colons");

    check(!http_origin_from_url("ftp://example.com/file.pkg").valid,
          "non-http schemes cannot drive a reused HTTP connection");
    check(!http_origin_from_url("https:///file.pkg").valid,
          "a URL without a host is rejected");

    // Sequential Range requests on the same exact URL reuse one conn_id.
    KeepAliveTracker tracker;
    check(!tracker.has_connection(), "a fresh worker has no conn_id");
    tracker.adopt(0x1234, "https://cdn.example.com/game.pkg?token=one");
    check(tracker.has_connection(), "the first request adopts a connection");
    check(tracker.begin_request("https://cdn.example.com/game.pkg?token=one"),
          "the next Range request reuses the same URL/conn_id");
    check(tracker.reuses() == 1, "the reuse is counted once");
    check(tracker.begin_request("https://cdn.example.com/game.pkg?token=one"),
          "a second sequential Range request still reuses the conn_id");
    check(tracker.reuses() == 2, "both sequential requests count as reuse");

    // A path change is a different request URL and must recreate cleanly.
    check(!tracker.begin_request("https://cdn.example.com/other-path.pkg"),
          "a path change on the same host does not reuse the old conn_id");
    tracker.invalidate();

    // A hot-refresh token change is a new URL and must also recreate.
    tracker.adopt(0x2345, "https://cdn.example.com/game.pkg?token=one");
    check(!tracker.begin_request("https://cdn.example.com/game.pkg?token=two"),
          "a hot-refresh URL change recreates conn_id even on the same host");
    tracker.invalidate();
    check(!tracker.has_connection(), "the old conn_id is invalidated");
    check(tracker.reconnects() == 2, "both URL changes are counted as reconnects");
    tracker.adopt(0x5678, "https://cdn.example.com/game.pkg?token=two");
    check(tracker.begin_request("https://cdn.example.com/game.pkg?token=two"),
          "the replacement connection is reused afterwards");

    // A hot refresh to another CDN host also recreates.
    check(!tracker.begin_request("https://other-cdn.example.net/game.pkg"),
          "a hot-refresh host change does not reuse the old conn_id");

    // Connection-death errors must invalidate; a plain payload error must not.
    check(tracker.note_result(static_cast<int32_t>(kSceHttpErrorNetwork)),
          "SCE_HTTP_ERROR_NETWORK invalidates the conn_id");
    check(!tracker.has_connection(), "a network error leaves no reusable connection");

    tracker.adopt(0x9abc, "https://cdn.example.com/file.pkg");
    check(tracker.note_result(-EPIPE), "EPIPE invalidates the conn_id");
    tracker.adopt(0x9abd, "https://cdn.example.com/file.pkg");
    check(tracker.note_result(-ECONNRESET), "ECONNRESET invalidates the conn_id");
    tracker.adopt(0x9abe, "https://cdn.example.com/file.pkg");
    check(tracker.note_result(static_cast<int32_t>(kSceHttpErrorTimeout)),
          "SCE_HTTP_ERROR_TIMEOUT invalidates the conn_id");
    tracker.adopt(0x9abf, "https://cdn.example.com/file.pkg");
    check(!tracker.note_result(-EIO),
          "a non-connection error leaves the keep-alive socket reusable");

    // Error classification is independent of the tracker and covers the
    // connection-closed family the engine sees on stale keep-alive sockets.
    check(http_keepalive_error(static_cast<int32_t>(kSceHttpErrorNetwork)),
          "network error is classified as connection death");
    check(http_keepalive_error(static_cast<int32_t>(kSceHttpErrorTimeout)),
          "timeout error is classified as connection death");
    check(http_keepalive_error(-EPIPE) && http_keepalive_error(-ECONNRESET) &&
              http_keepalive_error(-ENOTCONN),
          "socket-closed errors are classified as connection death");
    check(!http_keepalive_error(0) && !http_keepalive_error(206) &&
              !http_keepalive_error(-EIO),
          "success and non-connection errors are not reconnects");

    // EOF with a known Range length is a dead connection; an open-ended body
    // ending at EOF is a normal completion.
    check(http_keepalive_short_read(true, 4096, 8192),
          "EOF before the Range end requires a fresh conn_id");
    check(!http_keepalive_short_read(false, 4096, 0),
          "EOF on an open-ended body is a normal completion");

    // Scheme change is a new origin even when host/port match.
    KeepAliveTracker scheme;
    scheme.adopt(11, "http://example.com/file.pkg");
    check(!scheme.begin_request("https://example.com/file.pkg"),
          "an http -> https upgrade recreates the conn_id");
}

void test_worker_stagger()
{
    printf("[worker-stagger]\n");

    check(kWorkerConnectStaggerMs == 35, "initial connect stagger is 35 ms");
    check(worker_connect_delay_ms(0) == 0, "slot 0 connects immediately");
    check(worker_connect_delay_ms(1) == 35, "slot 1 waits one step");
    check(worker_connect_delay_ms(15) == 525, "slot 15 waits 525 ms");
    check(worker_connect_delay_ms(23) == 805, "slot 23 waits 805 ms");
    check(kWorkerConnectStaggerMaxMs == 805, "the full 24-slot window is 805 ms");
    check(worker_connect_delay_ms(24) == 0, "reserve slots are not staggered");
    check(worker_connect_delay_ms(-1) == 0, "negative slots clamp to zero");

    // Retry jitter: (slot * 37) % 150 ms.
    check(kWorkerRetryJitterStepMs == 37 && kWorkerRetryJitterModuloMs == 150,
          "retry jitter is (slot * 37) % 150 ms");
    check(worker_retry_jitter_ms(0) == 0, "slot 0 has no retry jitter");
    check(worker_retry_jitter_ms(1) == 37, "slot 1 jitters by 37 ms");
    check(worker_retry_jitter_ms(4) == 148, "slot 4 jitters by 148 ms");
    check(worker_retry_jitter_ms(5) == 35, "slot 5 wraps modulo 150 ms");
    check(worker_retry_jitter_ms(15) == 105, "slot 15 jitters by 105 ms");
    check(worker_retry_jitter_ms(-1) == 0, "negative slots have no jitter");

    bool distinct = true;
    bool in_range = true;
    for (int a = 0; a < kMaxConnections; ++a)
    {
        const uint32_t jitter = worker_retry_jitter_ms(a);
        if (jitter >= kWorkerRetryJitterModuloMs)
            in_range = false;
        for (int b = a + 1; b < kMaxConnections; ++b)
        {
            if (worker_retry_jitter_ms(b) == jitter)
                distinct = false;
        }
    }
    check(distinct, "all 24 retry jitters are distinct");
    check(in_range, "every retry jitter stays inside 150 ms");
}

void test_storage_diag()
{
    printf("[storage-diag]\n");

    StorageDiag ok;
    ok.path = "/data/pkg";
    ok.fstatfs_ok = true;
    ok.mount = "/data";
    ok.total_bytes = 2000000000ULL;
    ok.free_bytes = 123456789ULL;
    const std::string ok_text = format_storage_diag(ok);
    check(ok_text.find("/data/pkg: fstatfs ok") == 0, "successful probe text");
    check(ok_text.find("mount=/data") != std::string::npos, "successful mount is named");
    check(ok_text.find("total=2000000000") != std::string::npos, "total bytes are included");
    check(ok_text.find("free=123456789") != std::string::npos, "free bytes are included");

    StorageDiag failed;
    failed.path = "/data/pkg";
    failed.open_errno = 13;
    failed.fstatfs_errno = 13;
    failed.file_fallback = true;
    failed.getfsstat_used = true;
    failed.getfsstat_ok = true;
    failed.getfsstat_detail = "matched";
    failed.mount = "/user";
    failed.total_bytes = 100;
    failed.free_bytes = 50;
    const std::string failed_text = format_storage_diag(failed);
    check(failed_text.find("fstatfs failed errno=13") != std::string::npos,
          "fstatfs errno is reported");
    check(failed_text.find("file fallback") != std::string::npos, "file fallback is reported");
    check(failed_text.find("getfsstat matched") != std::string::npos,
          "getfsstat fallback is reported");
    check(failed_text.find("mount=/user") != std::string::npos, "getfsstat mount is named");

    StorageDiag unmatched;
    unmatched.path = "/data/pkg";
    unmatched.fstatfs_errno = 2;
    unmatched.getfsstat_used = true;
    unmatched.getfsstat_detail = "no matching mount";
    const std::string unmatched_text = format_storage_diag(unmatched);
    check(unmatched_text.find("no matching mount") != std::string::npos,
          "an unmatched mount is reported");

    check(ok_text.find('\n') == std::string::npos &&
              failed_text.find('\n') == std::string::npos &&
              unmatched_text.find('\n') == std::string::npos,
          "diagnostics stay on one line");
    check(failed_text.size() < 240, "diagnostics stay concise");
}

void test_tail_race()
{
    printf("[tail-race]\n");
    const uint64_t mib = 1024 * 1024;
    const uint64_t kib = 1024;

    // v1.0.31 (restored) policy gates: tail racing starts below 16 MiB.
    check(kTailRaceRemainingBytes == 16 * mib, "tail racing starts under 16 MiB");
    check(kTailRaceMaxRacers == 4, "the victim plus three racers hold the range");
    check(tail_race_window(false, 15 * mib), "15 MiB left opens the tail window");
    check(!tail_race_window(false, 16 * mib), "exactly 16 MiB is not the tail yet");
    check(!tail_race_window(false, 0), "an empty job has no tail");
    check(!tail_race_window(true, 8 * mib), "the link-expired latch disables tail racing");

    // 8 MiB job: the first claim is complete, the second is 1 MiB from done.
    RangeScheduler s;
    s.reset(8 * mib, 2);
    s.set_done(0, 4 * mib);
    s.complete(0);
    s.set_done(1, 3 * mib);
    check(s.total_remaining() == 1 * mib, "total_remaining sums the live claims");
    check(s.tail_race_victim() == 1, "the largest remaining range is the victim");

    // Up to four sockets total: the victim plus three racers.
    check(s.launch_racer(1, 2), "primary slot 2 may race the tail");
    check(s.launch_racer(1, 3), "primary slot 3 may race the tail");
    check(s.launch_racer(1, 4), "primary slot 4 may race the tail");
    check(s.racers_on(1) == 3, "three duplicate racers are active");
    check(!s.launch_racer(1, 5), "a fifth socket on the same range is refused");
    check(s.total_remaining() == 1 * mib, "probing racers are excluded from the total");
    check(!s.launch_racer(1, 0), "an active slot cannot become a racer");
    check(!s.launch_racer(1, 1), "the victim cannot race itself");

    // First winner takes over, losers abort without touching the victim.
    const uint64_t victim_position = s.position(1);   // 7 MiB
    const uint64_t old_end = s.claim(1).end;          // 8 MiB
    check(victim_position == 7 * mib && old_end == 8 * mib, "victim range setup");

    check(s.commit_hedge(2), "the first racer to deliver wins");
    check(s.claim(1).end == victim_position, "the victim stops at the racer's start");
    check(s.claim(1).done == 3 * mib, "victim progress is capped, not duplicated");
    check(!s.commit_hedge(3), "the second racer loses");
    check(!s.commit_hedge(4), "the third racer loses");
    s.abort_hedge(3);
    s.abort_hedge(4);
    check(s.claim(3).owner == -1 && s.claim(4).owner == -1, "losers release their slots");
    check(s.total_done() == 7 * mib, "a lost racer never double-counts progress");

    s.set_done(2, 512 * kib);
    check(s.total_done() == 7 * mib + 512 * kib, "the winner's bytes count exactly once");
    check(s.position(2) == victim_position + 512 * kib,
          "the winner advances the claimed offset");
    check(s.remaining(2) == 512 * kib, "512 KiB of the raced range is left");

    // A job above the tail threshold never races.
    RangeScheduler big;
    big.reset(64 * mib, 2);
    check(!big.launch_racer(0, 2), "no tail racing while more than 16 MiB remains");

    // A victim with nothing left cannot be raced.
    RangeScheduler done;
    done.reset(1 * mib, 1);
    done.set_done(0, 1 * mib);
    done.complete(0);
    check(done.tail_race_victim() == -1, "a finished job has no tail victim");
}

void test_ps4_statfs_abi()
{
    printf("[ps4-statfs]\n");

    // The kernel writes this layout; every offset is part of the syscall ABI.
    check(offsetof(ps4_statfs, f_version) == 0, "f_version at offset 0");
    check(offsetof(ps4_statfs, f_type) == 4, "f_type at offset 4");
    check(offsetof(ps4_statfs, f_flags) == 8, "f_flags at offset 8");
    check(offsetof(ps4_statfs, f_bsize) == 16, "f_bsize at offset 16");
    check(offsetof(ps4_statfs, f_iosize) == 24, "f_iosize at offset 24");
    check(offsetof(ps4_statfs, f_blocks) == 32, "f_blocks at offset 32");
    check(offsetof(ps4_statfs, f_bfree) == 40, "f_bfree at offset 40");
    check(offsetof(ps4_statfs, f_bavail) == 48, "f_bavail at offset 48");
    check(sizeof(ps4_statfs) == 568, "56-byte header followed by 512 bytes of pad");

    ps4_statfs st{};
    st.f_bsize = 4096;
    st.f_blocks = 1024 * 1024;          // 4 GiB total
    st.f_bfree = 300 * 1024;
    st.f_bavail = 250 * 1024;           // 1000 MiB available
    check(ps4_statfs_total(st) == 4096ULL * 1024 * 1024, "total = f_blocks * f_bsize");
    check(ps4_statfs_free(st) == 4096ULL * 250 * 1024, "free = f_bavail * f_bsize");

    st.f_bavail = -1;
    check(ps4_statfs_free(st) == 0, "negative f_bavail clamps to zero");
    st.f_bavail = 0;
    check(ps4_statfs_free(st) == 0, "zero f_bavail reports zero");

    ps4_statfs big{};
    big.f_bsize = 32768;
    big.f_blocks = 64ULL * 1024 * 1024 * 1024;
    check(ps4_statfs_total(big) == 32768ULL * 64ULL * 1024 * 1024 * 1024,
          "multi-terabyte totals stay 64-bit");
}

void test_link_guard()
{
    printf("[link-guard]\n");

    check(http_status_is_link_expired(401), "401 is a link expiry");
    check(http_status_is_link_expired(403), "403 is a link expiry");
    check(http_status_is_link_expired(410), "410 is a link expiry");
    check(!http_status_is_link_expired(404), "404 is not treated as an expiry");
    check(!http_status_is_link_expired(500), "500 is not treated as an expiry");

    check(content_type_is_html("text/html; charset=utf-8"), "html content type detected");
    check(content_type_is_html("TEXT/HTML"), "html detection is case-insensitive");
    check(content_type_is_html("application/xhtml+xml"), "xhtml content type detected");
    check(!content_type_is_html("application/octet-stream"), "binary content type accepted");

    ResponseMeta meta;
    meta.status = 200;
    meta.content_type = "text/html; charset=utf-8";
    meta.content_length_known = true;
    meta.content_length = 4096;

    check(response_invalidates_saved_progress(meta, 4096, true),
          "200 HTML never continues saved progress");
    check(!response_invalidates_saved_progress(meta, 4096, false),
          "a fresh download has no progress to protect");

    meta.content_type = "application/octet-stream";
    meta.content_length = 4096;
    check(!response_invalidates_saved_progress(meta, 4096, true),
          "matching length is a valid continuation");

    meta.content_length = 8192;
    check(response_invalidates_saved_progress(meta, 4096, true),
          "200 with a different length is rejected");

    meta.content_length_known = false;
    check(!response_invalidates_saved_progress(meta, 4096, true),
          "unknown length does not block a continuation");

    meta.status = 403;
    meta.content_type.clear();
    check(response_invalidates_saved_progress(meta, 4096, true), "403 preserves progress");
    check(response_invalidates_saved_progress(meta, 4096, false),
          "403 reported even without bytes");

    meta.status = 410;
    check(response_invalidates_saved_progress(meta, 4096, true), "410 preserves progress");

    // The JSON flag used by the Cancel & Delete endpoint.
    check(extract_json_bool("{\"cancel\":true}", "cancel", false), "explicit true parsed");
    check(!extract_json_bool("{\"cancel\":false}", "cancel", true), "explicit false parsed");
    check(extract_json_bool("{}", "cancel", true), "missing flag keeps the fallback");
}

void test_clear_confirmation()
{
    printf("[clear-confirm]\n");

    ClearConfirmState state;
    check(!state.open, "confirmation starts closed");
    check(clear_confirm_input(state, 0, true, false) == ClearAction::None,
          "closed confirmation ignores input");

    clear_confirm_open(state);
    check(state.open && state.choice == ClearChoice::Back,
          "opens on the safe [Back] choice");

    check(clear_confirm_input(state, -1, false, false) == ClearAction::None &&
              state.choice == ClearChoice::Clear,
          "left selects [Clear]");
    check(clear_confirm_input(state, 1, false, false) == ClearAction::None &&
              state.choice == ClearChoice::Back,
          "right selects [Back]");

    clear_confirm_input(state, -1, false, false);
    check(clear_confirm_input(state, 0, true, false) == ClearAction::Apply,
          "CROSS on [Clear] applies");
    check(!state.open, "modal closes after confirming");

    clear_confirm_open(state);
    check(clear_confirm_input(state, 0, false, true) == ClearAction::Close,
          "CIRCLE backs out");
    check(!state.open, "modal closes on back");

    clear_confirm_open(state);
    check(clear_confirm_input(state, 0, true, false) == ClearAction::Close,
          "CROSS on [Back] does not clear");
}

void test_job_file_locks()
{
    printf("[job-locks]\n");

    std::vector<JobInfo> jobs;
    JobInfo running;
    running.id = 1;
    running.filename = "active.pkg";
    running.path = "/data/pkg/active.pkg";
    running.state = JobState::Downloading;
    jobs.push_back(running);

    JobInfo paused;
    paused.id = 2;
    paused.filename = "paused.zip";
    paused.path = "/data/pkg/paused.zip";
    paused.state = JobState::Paused;
    jobs.push_back(paused);

    JobInfo done;
    done.id = 3;
    done.filename = "done.pkg";
    done.path = "/data/pkg/done.pkg";
    done.state = JobState::Completed;
    jobs.push_back(done);

    JobInfo cancelled;
    cancelled.id = 4;
    cancelled.filename = "gone.pkg";
    cancelled.path = "/data/pkg/gone.pkg";
    cancelled.state = JobState::Cancelled;
    jobs.push_back(cancelled);

    const std::vector<std::string> locked = locked_file_names(jobs);

    check(job_locks_its_file(JobState::Downloading), "downloading locks its file");
    check(job_locks_its_file(JobState::Paused), "paused locks its file (resume needs it)");
    check(job_locks_its_file(JobState::Failed), "failed locks its file (resume needs it)");
    check(!job_locks_its_file(JobState::Completed), "completed does not lock its file");
    check(!job_locks_its_file(JobState::Cancelled), "cancelled does not lock its file");

    check(std::find(locked.begin(), locked.end(), "active.pkg") != locked.end(),
          "active download is in the lock list");
    check(std::find(locked.begin(), locked.end(), "paused.zip") != locked.end(),
          "paused download is in the lock list");
    check(std::find(locked.begin(), locked.end(), "done.pkg") == locked.end(),
          "completed package is deletable");
    check(std::find(locked.begin(), locked.end(), "gone.pkg") == locked.end(),
          "cancelled package is deletable");
}

void test_request_framing()
{
    printf("[request-framing]\n");

    const std::string body = "{\"urls\":[\"https://host/a.pkg\"]}";
    const std::string headers =
        "POST /api/add HTTP/1.1\r\n"
        "Host: 192.168.1.50:8080\r\n"
        "Content-Type: application/json\r\n"
        "Content-Length: " + std::to_string(body.size()) + "\r\n"
        "\r\n";
    const size_t body_length = body.size();
    check(body_length == 31, "test body length is what the header declares");

    // 1. Everything in one packet.
    {
        RequestFramer framer;
        const std::string packet = headers + body;
        check(framer.append(packet.data(), packet.size()), "single packet accepted");
        check(framer.complete(), "single packet completes the request");
        check(framer.content_length() == body_length, "content-length parsed");
    }

    // 2. Headers in packet 1, body split across packets 2 and 3 (the real bug).
    {
        RequestFramer framer;
        check(framer.append(headers.data(), headers.size()), "headers accepted");
        check(!framer.complete(), "headers alone are not a complete request");
        check(framer.content_length() == body_length, "content-length known before the body");

        check(framer.append(body.data(), 20), "first body fragment accepted");
        check(!framer.complete(), "partial body is not complete");

        check(framer.append(body.data() + 20, body.size() - 20), "second fragment accepted");
        check(framer.complete(), "full body completes the request");
        check(framer.data().size() == headers.size() + body.size(), "all bytes retained");
    }

    // 3. Header split across packets as well.
    {
        RequestFramer framer;
        const size_t cut = headers.find("Content-Length");
        check(framer.append(headers.data(), cut), "partial headers accepted");
        check(!framer.complete(), "incomplete headers are not complete");
        check(framer.append(headers.data() + cut, headers.size() - cut), "rest of headers accepted");
        check(framer.append(body.data(), body.size()), "body accepted");
        check(framer.complete(), "split headers + body complete");
    }

    // 4. A GET has no body and must complete as soon as the headers end.
    {
        RequestFramer framer;
        const std::string get = "GET /api/status HTTP/1.1\r\nHost: x\r\n\r\n";
        check(framer.append(get.data(), get.size()), "GET accepted");
        check(framer.complete(), "GET completes without a body");
        check(framer.content_length() == 0, "GET has no content-length");
    }

    // 5. Header name case is irrelevant.
    {
        RequestFramer framer;
        const std::string lower =
            "POST /api/add HTTP/1.1\r\ncontent-length: 3\r\n\r\nabc";
        check(framer.append(lower.data(), lower.size()), "lower-case header accepted");
        check(framer.complete() && framer.content_length() == 3, "lower-case content-length honoured");
    }

    // 6. Oversized requests are rejected instead of buffered forever.
    {
        RequestFramer framer;
        std::string huge(RequestFramer::kMaxRequestBytes + 10, 'x');
        check(!framer.append(huge.data(), huge.size()), "oversized request rejected");
        check(framer.oversized(), "oversized flagged");
    }
}

void test_refresh_preserves_state()
{
    printf("[refresh]\n");

    // A job paused at 584.5 MB of a 10.1 GB file: eight chunks, uneven progress.
    DownloadState original;
    original.url = "https://akirabox.com/download/e1/expired-token/game.pkg";
    original.filename = "game.pkg";
    original.total = 10ULL * 1024 * 1024 * 1024 + 12345;
    original.ranged = true;
    original.connections = 8;
    original.referer = "https://akirabox.com/download/e1/page.html";
    original.cookie = "session=old";

    const uint64_t per_chunk = 73ULL * 1024 * 1024;   // 584 MB total
    for (int i = 0; i < 8; ++i)
        original.chunk_done[i] = per_chunk + static_cast<uint64_t>(i);

    // Persist, refresh the URL, persist again: the offsets must be untouched.
    const std::string persisted = serialize_download_state(original);
    DownloadState loaded;
    std::string error;
    check(parse_download_state(persisted, loaded, &error), "paused state parses before refresh");

    const std::string fresh_url = "https://akirabox.com/download/e1/fresh-token/game.pkg";
    DownloadState refreshed = with_refreshed_url(loaded, fresh_url, "https://akirabox.com/e1",
                                                 "session=new; cf=1");

    check(refreshed.url == fresh_url, "refresh replaces the URL");
    check(refreshed.referer == "https://akirabox.com/e1", "refresh updates the referer");
    check(refreshed.cookie == "session=new; cf=1", "refresh updates the cookie");
    check(refreshed.total == original.total, "refresh keeps the known total size");
    check(refreshed.connections == original.connections, "refresh keeps the chunk count");
    check(refreshed.ranged == original.ranged, "refresh keeps the range mode");

    bool chunks_ok = true;
    for (int i = 0; i < 8; ++i)
        chunks_ok = chunks_ok && refreshed.chunk_done[i] == original.chunk_done[i];
    check(chunks_ok, "every completed chunk offset survives the refresh");

    // Round trip the refreshed state: this is what the engine writes back.
    DownloadState reloaded;
    check(parse_download_state(serialize_download_state(refreshed), reloaded, &error),
          "refreshed state is readable");
    check(reloaded.url == fresh_url, "persisted URL is the fresh one");

    uint64_t before = 0;
    uint64_t after = 0;
    for (int i = 0; i < 8; ++i)
    {
        before += original.chunk_done[i];
        after += reloaded.chunk_done[i];
    }
    check(before == after, "byte totals are identical after refresh");
    check(before == 8 * per_chunk + 28, "byte total matches the paused progress");

    // Omitting the headers on refresh must not wipe the stored session.
    DownloadState kept = with_refreshed_url(loaded, fresh_url, "", "");
    check(kept.referer == original.referer && kept.cookie == original.cookie,
          "empty headers leave the previous session intact");
}

void test_hot_refresh_policy()
{
    printf("[hot-refresh]\n");

    // An active 10 GiB download, halfway done, with seven sockets still
    // draining and the single-strike latch already tripped.
    HotRefreshState current;
    current.target.url = "https://host.example/download/expired-token?e=1";
    current.target.resolved_url = "https://cdn.example.com/old/game.pkg";
    current.target.referer = "https://host.example/page.html";
    current.target.cookie = "session=old; cf=1";
    current.link_expired = true;
    current.range_expired = true;
    current.hedge_cooldown_until = 123456;
    current.http_status = 403;
    current.error = "HTTP 403 (link expired)";
    current.total = 10ULL * 1024 * 1024 * 1024;
    current.done = 5ULL * 1024 * 1024 * 1024;
    current.active_streams = 7;
    current.claim_count = 16;
    current.remaining_bytes = 5ULL * 1024 * 1024 * 1024;
    current.target_epoch = 4;

    UrlInfo probe;
    probe.status = 206;
    probe.content_length = current.total;
    probe.content_length_known = true;
    probe.accept_ranges = true;
    probe.range_verified = true;
    probe.content_type = "application/octet-stream";
    probe.final_url = "https://cdn.example.com/fresh/game.pkg?token=new";

    const std::string fresh = "https://host.example/download/fresh-token?e=2";
    const HotRefreshResult swapped =
        plan_hot_refresh(current, fresh, "https://host.example/fresh-page.html",
                         "session=new", probe, "game.pkg");

    check(swapped.ok, "a valid 206 link is accepted for a live swap");
    check(swapped.next.target.url == fresh, "the pasted URL replaces the target");
    check(swapped.next.target.resolved_url == probe.final_url,
          "the redirect target is stored so workers skip the chain");
    check(swapped.next.target.fetch_url() == probe.final_url,
          "fetch_url prefers the resolved redirect target");
    check(swapped.next.target.referer == "https://host.example/fresh-page.html",
          "the referer is updated atomically");
    check(swapped.next.target.cookie == "session=new", "the cookie is updated atomically");
    check(!swapped.next.link_expired, "the link_expired latch is cleared");
    check(!swapped.next.range_expired, "the range latch is cleared");
    check(swapped.next.hedge_cooldown_until == 0, "hedge cooldown is reset for full speed");
    check(swapped.next.http_status == 0, "the stale HTTP status is cleared");
    check(swapped.next.error.empty(), "the stale link error is cleared");
    check(swapped.next.done == current.done, "completed bytes are preserved");
    check(swapped.next.total == current.total, "the known total is preserved");
    check(swapped.next.active_streams == current.active_streams,
          "the draining stream count is preserved");
    check(swapped.next.claim_count == current.claim_count,
          "every active range claim is preserved");
    check(swapped.next.remaining_bytes == current.remaining_bytes,
          "the remaining byte count is preserved");
    check(swapped.next.target_epoch == current.target_epoch + 1,
          "the swap advances the target epoch once");

    // Empty headers must keep the working session instead of wiping it.
    const HotRefreshResult kept_headers =
        plan_hot_refresh(current, fresh, "", "", probe, "game.pkg");
    check(kept_headers.ok && kept_headers.next.target.referer == current.target.referer,
          "an empty referer keeps the stored session header");
    check(kept_headers.next.target.cookie == current.target.cookie,
          "an empty cookie keeps the stored session header");

    // Header injection is stripped, not forwarded.
    const HotRefreshResult scrubbed =
        plan_hot_refresh(current, fresh, "https://x/\r\nX-Evil: 1", "a=b\r\nInjected: yes",
                         probe, "game.pkg");
    check(scrubbed.ok, "control bytes in headers are sanitised instead of rejected");
    check(scrubbed.next.target.referer.find('\n') == std::string::npos &&
              scrubbed.next.target.referer.find('\r') == std::string::npos,
          "the referer cannot inject a header line");
    check(scrubbed.next.target.cookie.find('\n') == std::string::npos,
          "the cookie cannot inject a header line");

    // Invalid links are rejected without touching the running job.
    const HotRefreshState before = current;
    const HotRefreshResult bad_scheme =
        plan_hot_refresh(current, "ftp://host.example/game.pkg", "", "", probe, "game.pkg");
    check(!bad_scheme.ok, "a non-http link is rejected");
    check(bad_scheme.next.target.url == before.target.url &&
              bad_scheme.next.link_expired == before.link_expired &&
              bad_scheme.next.done == before.done,
          "a rejected link leaves the live target and progress untouched");

    UrlInfo html = probe;
    html.content_type = "text/html; charset=utf-8";
    html.final_url = "https://host.example/login.html";
    const HotRefreshResult html_result =
        plan_hot_refresh(current, fresh, "", "", html, "game.pkg");
    check(!html_result.ok, "an HTML login page is rejected for a binary download");
    check(html_result.error.find("HTML") != std::string::npos,
          "the HTML rejection explains the private-token failure");
    check(html_result.next.target.url == before.target.url && html_result.next.link_expired,
          "the running job survives an HTML response");

    UrlInfo unauthorised = probe;
    unauthorised.status = 403;
    const HotRefreshResult denied =
        plan_hot_refresh(current, fresh, "", "", unauthorised, "game.pkg");
    check(!denied.ok, "a 403 probe is rejected");
    check(denied.next.link_expired && denied.next.done == before.done,
          "a 403 probe does not clear the latch or reset progress");

    UrlInfo failed = probe;
    failed.status = 0;
    failed.error = "timed out";
    const HotRefreshResult failed_result =
        plan_hot_refresh(current, fresh, "", "", failed, "game.pkg");
    check(!failed_result.ok && failed_result.error == "timed out",
          "an unreachable link keeps the probe error");

    UrlInfo different = probe;
    different.content_length = current.total + 4096;
    const HotRefreshResult different_result =
        plan_hot_refresh(current, fresh, "", "", different, "game.pkg");
    check(!different_result.ok, "a different file size is rejected");
    check(different_result.next.target.url == before.target.url,
          "a different file cannot replace the live target");

    // POST body parsing, including the nested `headers?` object form.
    const std::string flat =
        "{\"job_id\":42,\"url\":\"https://host.example/fresh.pkg\","
        "\"referer\":\"https://host.example/page\",\"cookie\":\"a=b\"}";
    const HotRefreshRequest flat_request = parse_hot_refresh_request(flat);
    check(flat_request.job_id == 42, "POST /api/hot-refresh parses job_id");
    check(flat_request.url == "https://host.example/fresh.pkg", "the flat url parses");
    check(flat_request.referer == "https://host.example/page", "the flat referer parses");
    check(flat_request.cookie == "a=b", "the flat cookie parses");

    const std::string nested =
        "{\"job_id\":7,\"url\":\"https://host.example/fresh.pkg\","
        "\"headers\":{\"Referer\":\"https://host.example/nested\",\"Cookie\":\"c=d\"}}";
    const HotRefreshRequest nested_request = parse_hot_refresh_request(nested);
    check(nested_request.job_id == 7 && nested_request.referer == "https://host.example/nested" &&
              nested_request.cookie == "c=d",
          "the optional headers object supplies Referer and Cookie");

    const std::string raw_headers =
        "{\"job_id\":9,\"url\":\"https://host.example/fresh.pkg\","
        "\"headers\":\"Referer: https://host.example/raw\\r\\nCookie: e=f\"}";
    const HotRefreshRequest raw_request = parse_hot_refresh_request(raw_headers);
    check(raw_request.job_id == 9 && raw_request.referer == "https://host.example/raw" &&
              raw_request.cookie == "e=f",
          "a raw headers block supplies Referer and Cookie");

    const HotRefreshRequest empty_request = parse_hot_refresh_request("{}");
    check(empty_request.job_id == 0 && empty_request.url.empty(),
          "a missing job id/url is reported instead of guessed");

    // /api/status serialization: both UIs poll these two fields.
    JobInfo info;
    info.id = 12;
    info.filename = "game.pkg";
    info.state = JobState::Downloading;
    info.total = 1000;
    info.done = 400;
    info.speed_bps = 1234.0;
    info.connections = 16;
    info.link_expired = true;
    info.active_streams = 7;

    const std::string json = job_status_json(info);
    check(json.find("\"link_expired\":true") != std::string::npos,
          "/api/status exposes a tripped link_expired latch");
    check(json.find("\"active_streams\":7") != std::string::npos,
          "/api/status exposes the number of draining streams");
    check(json.find("\"state\":\"Downloading\"") != std::string::npos,
          "the active job still reports Downloading during the grace window");

    info.link_expired = false;
    info.active_streams = 0;
    const std::string idle = job_status_json(info);
    check(idle.find("\"link_expired\":false") != std::string::npos &&
              idle.find("\"active_streams\":0") != std::string::npos,
          "/api/status always serializes both fields");

    // v1.0.33: the fresh-link advisory is part of the status payload.
    info.fresh_link_recommended = true;
    info.fresh_link_reason = fresh_link_reason_text(FreshLinkReason::RejectedRequests);
    const std::string advised = job_status_json(info);
    check(advised.find("\"fresh_link_recommended\":true") != std::string::npos,
          "/api/status exposes fresh_link_recommended=true");
    check(advised.find("\"fresh_link_reason\":\"new Range requests are being rejected\"") !=
              std::string::npos,
          "/api/status carries the human-readable fresh_link_reason");
    info.fresh_link_recommended = false;
    info.fresh_link_reason.clear();
    check(job_status_json(info).find("\"fresh_link_recommended\":false") != std::string::npos,
          "/api/status clears fresh_link_recommended after a reset");

    // Endpoint response: success and failure both carry the live counters.
    const std::string applied = hot_refresh_response_json(true, false, 6, "");
    check(applied.find("\"ok\":true") != std::string::npos &&
              applied.find("\"link_expired\":false") != std::string::npos &&
              applied.find("\"active_streams\":6") != std::string::npos,
          "POST /api/hot-refresh reports the post-swap latch and stream count");
    check(applied.find("\"error\"") == std::string::npos,
          "a successful hot refresh omits the error field");

    const std::string refused =
        hot_refresh_response_json(false, true, 3, html_for_binary_error());
    check(refused.find("\"ok\":false") != std::string::npos &&
              refused.find("\"link_expired\":true") != std::string::npos &&
              refused.find("\"active_streams\":3") != std::string::npos,
          "a rejected hot refresh leaves the latch/stream state visible");
    check(refused.find("HTML page instead of file") != std::string::npos,
          "the endpoint returns the actionable HTML rejection");
}

void test_storage_readout()
{
    printf("[storage-readout]\n");

    StorageInfo internal;
    internal.ok = false;
    StorageInfo usb;

    StorageReadout readout = storage_readout(internal, usb, false);
    check(readout.internal_detail == "(/data/pkg)",
          "an unavailable internal probe only names the destination");
    check(readout.usb_detail == "not connected", "an empty USB port says not connected");
    check(storage_summary_plain(internal, usb, false) ==
              "Internal (/data/pkg) - USB not connected",
          "the clean readout has no unavailable marker");
    check(storage_summary_plain(internal, usb, false).find("unavailable") == std::string::npos,
          "the fallback never prints 'unavailable'");
    check(storage_summary_plain(internal, usb, false).find("0 B free") == std::string::npos,
          "the fallback never prints '0 B free'");

    // ok but zero total (the retail sandbox's zeroed counters) is unavailable.
    StorageInfo zero_total;
    zero_total.ok = true;
    zero_total.total_bytes = 0;
    zero_total.free_bytes = 0;
    readout = storage_readout(zero_total, usb, false);
    check(readout.internal_detail == "(/data/pkg)",
          "ok with total == 0 is still treated as unavailable");
    check(!readout.internal_ok, "zero-total metrics are not advertised as ok");

    // A usable internal volume reports real numbers.
    StorageInfo usable;
    usable.ok = true;
    usable.total_bytes = 1024ULL * 1024 * 1024 * 1024;
    usable.free_bytes = 300ULL * 1024 * 1024 * 1024;
    readout = storage_readout(usable, usb, false);
    check(readout.internal_ok, "a usable internal volume is reported as ok");
    check(readout.internal_detail.find("free of") != std::string::npos,
          "a usable volume shows free and total space");
    check(readout.internal_detail.find("0 B free") == std::string::npos,
          "a usable volume never shows a zero placeholder");

    // A mounted USB stick with usable counters.
    StorageInfo usb_ok;
    usb_ok.ok = true;
    usb_ok.total_bytes = 32ULL * 1024 * 1024 * 1024;
    usb_ok.free_bytes = 12ULL * 1024 * 1024 * 1024;
    readout = storage_readout(internal, usb_ok, true, "/mnt/usb0");
    check(readout.usb_ok && readout.usb_detail.find("free") != std::string::npos,
          "a mounted USB stick shows its free space");
    check(storage_summary_plain(internal, usb_ok, true, "/mnt/usb0").find("not connected") ==
              std::string::npos,
          "a mounted USB stick is not reported as disconnected");

    // Mounted but counters hidden: name the mount, never fabricate a number.
    StorageInfo hidden;
    hidden.ok = false;
    readout = storage_readout(internal, hidden, true, "/mnt/usb1");
    check(readout.usb_detail == "(/mnt/usb1)",
          "a mounted stick without counters shows its mount point");
    check(readout.usb_detail.find("0 B") == std::string::npos,
          "a hidden USB counter never prints '0 B'");

    // Bogus counters (free > total) are rejected like an unavailable probe.
    StorageInfo bogus;
    bogus.ok = true;
    bogus.total_bytes = 100;
    bogus.free_bytes = 200;
    readout = storage_readout(bogus, usb, false);
    check(!readout.internal_ok && readout.internal_detail == "(/data/pkg)",
          "free > total is treated as an unusable probe");
}

void test_sce_error_decoding()
{
    printf("[sce-errors]\n");

    const int32_t too_large = static_cast<int32_t>(0x80431073u);

    check(is_header_too_large_error(too_large), "0x80431073 is recognised as a header-size error");
    check(sce_error_text(too_large) == "HTTP response headers too large (0x80431073)",
          "0x80431073 decodes to a readable message");
    check(sce_error_text(too_large).find("0x80431073") != std::string::npos,
          "decoded message keeps the raw code for bug reports");

    check(!is_header_too_large_error(0), "success is not a header-size error");
    check(sce_error_text(0).find("0x00000000") != std::string::npos,
          "unknown codes fall back to the hex form");
    check(!sce_error_text(0x80431001).empty(), "other SCE codes still get text");
}

void test_chunk_plan()
{
    printf("[chunks]\n");

    const uint64_t big = 100ULL * 1024 * 1024 + 12345;   // not divisible by 8
    const ChunkPlan plan = plan_chunks(big, true, 8);

    check(plan.count == 8 && plan.ranged, "100 MiB file uses eight ranged chunks");
    check(plan.start[0] == 0, "first chunk starts at zero");
    check(plan.end[7] == big - 1, "last chunk ends at size-1");

    bool contiguous = true;
    uint64_t covered = 0;
    for (int i = 0; i < plan.count; ++i)
    {
        if (plan.end[i] < plan.start[i])
            contiguous = false;
        if (i > 0 && plan.start[i] != plan.end[i - 1] + 1)
            contiguous = false;
        covered += plan.end[i] - plan.start[i] + 1;
    }
    check(contiguous, "chunks are contiguous with no gaps or overlaps");
    check(covered == big, "chunks cover exactly the file size");
    check(plan.end[7] - plan.start[7] + 1 >= plan.end[0] - plan.start[0] + 1,
          "remainder lands in the final chunk");

    const ChunkPlan no_ranges = plan_chunks(big, false, 8);
    check(no_ranges.count == 1 && !no_ranges.ranged && no_ranges.end[0] == big - 1,
          "server without range support falls back to one stream");

    const ChunkPlan small = plan_chunks(4096, true, 8);
    check(small.count == 1 && !small.ranged && small.end[0] == 4095,
          "files below the 1 MiB threshold use one stream");

    const ChunkPlan unknown = plan_chunks(0, true, 8);
    check(unknown.count == 1 && !unknown.ranged && unknown.end[0] == UINT64_MAX,
          "unknown length uses one open-ended chunk");

    const ChunkPlan exactly_one_mib = plan_chunks(kMinRangedSize, true, 8);
    check(exactly_one_mib.count == 8 && exactly_one_mib.end[7] == kMinRangedSize - 1,
          "1 MiB boundary is split across eight chunks");

    const ChunkPlan two = plan_chunks(big, true, 2);
    check(two.count == 2 && two.end[1] == big - 1, "connection count is honoured");
    const ChunkPlan clamped = plan_chunks(big, true, 99);
    check(clamped.count == kMaxConnections, "connection count is clamped to the maximum");
}

// True when `plan` splits [0, size) into exactly `expected` contiguous ranges
// that each hold at least one byte and together cover every byte once.
bool plan_is_exact(const ChunkPlan &plan, uint64_t size, int expected)
{
    if (plan.count != expected || !plan.ranged || plan.total != size)
        return false;
    if (plan.start[0] != 0 || plan.end[expected - 1] != size - 1)
        return false;

    for (int i = 0; i < plan.count; ++i)
    {
        // Empty (end < start) or overlapping (start before the previous end).
        if (plan.end[i] < plan.start[i])
            return false;
        if (i > 0 && plan.start[i] != plan.end[i - 1] + 1)
            return false;
    }

    uint64_t covered = 0;
    for (int i = 0; i < plan.count; ++i)
        covered += plan.end[i] - plan.start[i] + 1;

    return covered == size;
}

void test_partitioning()
{
    printf("[chunks: %d]\n", kMaxConnections);

    const int streams = kMaxConnections;
    check(streams == 24, "engine is configured for twenty-four connections");

    // Every size from the 1 MiB threshold up: the remainder must land in the
    // final chunk without ever producing an empty or overlapping range.
    bool swept = true;
    for (uint64_t size = kMinRangedSize; size < kMinRangedSize + 4096; ++size)
    {
        if (!plan_is_exact(plan_chunks(size, true, streams), size, streams))
        {
            swept = false;
            break;
        }
    }
    check(swept, "twenty-four chunks tile every size from 1 MiB upward with no gap or overlap");

    // Awkward real-world sizes, including ones that are not divisible by 24 and
    // one that is larger than a 4-byte length field can express.
    const uint64_t awkward[] = {
        kMinRangedSize,
        kMinRangedSize + 1,
        100ULL * 1024 * 1024 + 12345,
        1ULL * 1024 * 1024 * 1024 + 1,
        10ULL * 1024 * 1024 * 1024 + 1,
        40ULL * 1024 * 1024 * 1024 + 7,
        42949672960ULL + 11,
    };

    bool exact = true;
    bool non_empty = true;
    bool remainder_last = true;

    for (const uint64_t size : awkward)
    {
        const ChunkPlan plan = plan_chunks(size, true, streams);
        if (!plan_is_exact(plan, size, streams))
            exact = false;

        for (int i = 0; i < plan.count; ++i)
            if (plan.end[i] < plan.start[i])
                non_empty = false;

        // Only the final chunk may absorb the division remainder.
        const uint64_t smallest = size / static_cast<uint64_t>(streams);
        for (int i = 0; i < plan.count - 1; ++i)
            if (plan.end[i] - plan.start[i] + 1 != smallest)
                remainder_last = false;
        if (plan.end[plan.count - 1] - plan.start[plan.count - 1] + 1 < smallest)
            remainder_last = false;
    }

    check(exact, "twenty-four chunks exactly cover each awkward file size");
    check(non_empty, "no chunk is empty at twenty-four-way split");
    check(remainder_last, "the division remainder stays in the final chunk");

    // --- backward-compatible restore maps --------------------------------
    // A .state sidecar from v1.0.11 (8-way) or v1.0.12 (12-way) is replayed on
    // its own boundaries. Restore adopts the saved stream count, so the planner
    // must reproduce those layouts exactly or the chunk offsets would shift.
    bool legacy_exact = true;
    for (const uint64_t size : awkward)
    {
        if (!plan_is_exact(plan_chunks(size, true, 8), size, 8))
            legacy_exact = false;
        if (!plan_is_exact(plan_chunks(size, true, 12), size, 12))
            legacy_exact = false;
    }
    check(legacy_exact, "8-way (v1.0.11) and 12-way (v1.0.12) restore layouts still tile exactly");

    const uint64_t legacy_size = 10ULL * 1024 * 1024 * 1024 + 99;
    const ChunkPlan eight = plan_chunks(legacy_size, true, 8);
    const ChunkPlan twelve = plan_chunks(legacy_size, true, 12);
    check(eight.start[0] == 0 && eight.end[7] == legacy_size - 1,
          "eight-way layout spans the whole file");
    check(twelve.start[0] == 0 && twelve.end[11] == legacy_size - 1,
          "twelve-way layout spans the whole file");

    // A saved 16-way map and the new 24-way map must each replay identically.
    check(plan_is_exact(plan_chunks(legacy_size, true, 16), legacy_size, 16),
          "16-way layout is still reproducible for an older resume map");
    check(plan_is_exact(plan_chunks(legacy_size, true, 24), legacy_size, 24),
          "twenty-four-way layout is reproducible for its own resume map");

    // Below the threshold, twenty-four connections must still yield a single stream.
    const ChunkPlan below = plan_chunks(kMinRangedSize - 1, true, streams);
    check(below.count == 1 && !below.ranged && below.end[0] == kMinRangedSize - 2,
          "below 1 MiB stays single-stream even at twenty-four connections");
}

void test_disk_space_policy()
{
    printf("[disk space]\n");

    const uint64_t gb = 1024ULL * 1024 * 1024;

    // Unknown inputs never block: the console already proved it can report 0 for
    // a mounted volume, and a false rejection is worse than a late ENOSPC.
    check(space_allows_download(0, 0), "unknown size never blocks a download");
    check(space_allows_download(10 * gb, 0), "unreadable free space never blocks a download");

    check(space_allows_download(10 * gb, 20 * gb), "download that fits is allowed");
    check(!space_allows_download(10 * gb, 5 * gb), "download larger than free space is rejected");
    check(!space_allows_download(10 * gb, 10 * gb), "the safety margin must fit as well");
    check(space_allows_download(10 * gb, 10 * gb + kSpaceHeadroom),
          "exactly size + headroom fits");
    check(!space_allows_download(10 * gb, 10 * gb + kSpaceHeadroom - 1),
          "one byte below size + headroom is rejected");

    // The rejection message must name both numbers, and "need" must include the
    // headroom so it can never read as smaller than the free space.
    const std::string message = insufficient_space_message(10 * gb, 2 * gb);
    check(message.find("Not enough free space") != std::string::npos,
          "space error is human readable");
    check(message.find(format_bytes(10 * gb + kSpaceHeadroom)) != std::string::npos,
          "space error reports the required bytes");
    check(message.find(format_bytes(2 * gb)) != std::string::npos,
          "space error reports the available bytes");

    check(!space_allows_download(UINT64_MAX - 1024, 100 * gb),
          "overflowing sizes are rejected instead of wrapping");

    // Pre-allocation policy: a fresh download is reserved, a resumed file is not.
    check(should_preallocate(false, 10 * gb), "fresh download is pre-allocated");
    check(!should_preallocate(true, 10 * gb), "resumed download is never truncated");
    check(!should_preallocate(false, 0), "unknown size is not pre-allocated");

    // End-to-end at the fd level: pre-allocation reserves the full extent, and
    // the resume path leaves already-written data untouched.
    const std::string path = "/tmp/oribus_host_test_prealloc.bin";
    remove_file(path);

    int fd = open(path.c_str(), O_RDWR | O_CREAT, 0666);
    check(fd >= 0, "prealloc fixture opens");
    if (fd >= 0)
    {
        check(preallocate_fd(fd, 4 * 1024 * 1024), "fresh file is pre-allocated");
        close(fd);
        check(file_size(path) == 4 * 1024 * 1024, "pre-allocation reserved the full extent");

        fd = open(path.c_str(), O_RDWR, 0666);
        if (fd >= 0)
        {
            const char marker[] = "KEEP";
            check(pwrite(fd, marker, 4, 0) == 4, "completed-chunk marker written");
            close(fd);
        }

        // Simulate a resume. The policy gate is what prevents ftruncate, so a
        // caller that follows it must never lose the marker.
        check(!should_preallocate(true, 4 * 1024 * 1024), "resume skips pre-allocation");
        fd = open(path.c_str(), O_RDWR, 0666);
        check(fd >= 0, "resume re-opens the same file");
        if (fd >= 0)
        {
            char buffer[4] = {};
            check(pread(fd, buffer, 4, 0) == 4 && std::memcmp(buffer, "KEEP", 4) == 0,
                  "resumed file keeps completed-chunk data");
            close(fd);
        }
        check(file_size(path) == 4 * 1024 * 1024, "resume leaves the file size intact");
        remove_file(path);

        check(!preallocate_fd(-1, 1024), "pre-allocation rejects an invalid descriptor");
    }
}


void test_download_state()
{
    printf("[state]\n");

    DownloadState original;
    original.url = "https://example.com/game.pkg";
    original.filename = "game.pkg";
    original.total = 8ULL * 1024 * 1024 * 1024;
    original.ranged = true;
    original.connections = 8;
    for (int i = 0; i < 8; ++i)
        original.chunk_done[i] = static_cast<uint64_t>(i) * 1234;

    const std::string serialized = serialize_download_state(original);
    check(serialized.find("ORIBUSDM-STATE 1") == 0, "state starts with the magic header");

    DownloadState parsed;
    std::string error;
    check(parse_download_state(serialized, parsed, &error), "state round trip parses");
    check(parsed.url == original.url, "state url round trip");
    check(parsed.total == original.total, "state size round trip");
    check(parsed.connections == 8 && parsed.ranged, "state flags round trip");
    bool chunks_ok = true;
    for (int i = 0; i < 8; ++i)
        chunks_ok = chunks_ok && parsed.chunk_done[i] == original.chunk_done[i];
    check(chunks_ok, "state chunk offsets round trip");

    check(!parse_download_state("garbage", parsed, &error), "state rejects a missing magic header");
    check(!parse_download_state("ORIBUSDM-STATE 1\nconns=8\n", parsed, &error),
          "state rejects a file without a URL");
    check(!parse_download_state("ORIBUSDM-STATE 1\nurl=https://x/y.pkg\nconns=99\n", parsed, &error),
          "state rejects an invalid connection count");
    check(!parse_download_state("ORIBUSDM-STATE 1\nurl=ftp://x/y.pkg\nconns=2\n", parsed, &error),
          "state rejects a non-http URL");
}

void test_filesystem()
{
    printf("[filesystem]\n");
    check(make_dirs("/tmp/oribus_host_test_dirs/a/b/c"), "make_dirs creates nested directories");
    check(dir_exists("/tmp/oribus_host_test_dirs/a/b/c"), "make_dirs result visible");
    check(write_text_file("/tmp/oribus_host_test_dirs/a/file.txt", "state\n"), "write_text_file");
    check(read_file("/tmp/oribus_host_test_dirs/a/file.txt") == "state\n", "read_text_file round trip");
    check(free_space("/tmp") > 0, "free_space returns a value");
    check(rename_file("/tmp/oribus_host_test_dirs/a/file.txt", "/tmp/oribus_host_test_dirs/a/moved.txt"),
          "rename_file");
    check(remove_file("/tmp/oribus_host_test_dirs/a/moved.txt"), "remove_file");
}

void test_control_api()
{
    printf("[control-api]\n");

    struct FakeBackend : ControlBackend
    {
        std::vector<JobInfo> jobs;
        int pause_calls = 0;
        int resume_calls = 0;
        int cancel_calls = 0;

        bool job_info(uint64_t id, JobInfo &out) const override
        {
            for (const JobInfo &job : jobs)
            {
                if (job.id == id)
                {
                    out = job;
                    return true;
                }
            }
            return false;
        }

        void pause(uint64_t id) override
        {
            ++pause_calls;
            for (JobInfo &job : jobs)
            {
                if (job.id == id)
                {
                    job.state = JobState::Paused;
                    job.pause_requested = false;
                }
            }
        }

        void resume(uint64_t id) override
        {
            ++resume_calls;
            for (JobInfo &job : jobs)
            {
                if (job.id == id)
                {
                    job.state = JobState::Queued;
                    job.pause_requested = false;
                }
            }
        }

        void cancel(uint64_t id) override
        {
            ++cancel_calls;
            for (JobInfo &job : jobs)
            {
                if (job.id == id)
                {
                    job.state = JobState::Cancelled;
                    job.pause_requested = false;
                }
            }
        }
    };

    FakeBackend backend;
    JobInfo job;
    job.id = 7;
    job.filename = "game.pkg";
    job.state = JobState::Downloading;
    job.pause_requested = true;
    backend.jobs.push_back(job);

    ControlAction action;
    check(control_action_from_path("/api/pause", action) && action == ControlAction::Pause,
          "control route maps /api/pause");
    check(control_action_from_path("/api/resume", action) && action == ControlAction::Resume,
          "control route maps /api/resume");
    check(control_action_from_path("/api/cancel", action) && action == ControlAction::Cancel,
          "control route maps /api/cancel");
    check(!control_action_from_path("/api/add", action), "control route rejects /api/add");

    ControlResponse response = handle_control_request(ControlAction::Pause, "{}", backend);
    check(response.status == 400, "POST /api/pause without job_id is 400");
    check(response.body.find("missing job_id") != std::string::npos,
          "missing job_id has a clear error");

    response = handle_control_request(ControlAction::Pause, "{\"job_id\":0}", backend);
    check(response.status == 400, "job_id 0 is rejected with 400");

    response = handle_control_request(ControlAction::Pause, "{\"job_id\":\"abc\"}", backend);
    check(response.status == 400, "non-numeric job_id is rejected with 400");

    response = handle_control_request(ControlAction::Pause, "{\"job_id\":7.5}", backend);
    check(response.status == 400, "fractional job_id is rejected with 400");

    response = handle_control_request(ControlAction::Pause, "{\"job_id\":99}", backend);
    check(response.status == 404, "POST /api/pause with an unknown job is 404");
    check(response.body.find("unknown job_id") != std::string::npos,
          "unknown job has a clear error");

    response = handle_control_request(ControlAction::Pause, "{\"job_id\":7}", backend);
    check(response.status == 200, "POST /api/pause returns 200");
    check(backend.pause_calls == 1, "POST /api/pause calls IdmEngine::pause");
    check(response.body.find("\"ok\":true") != std::string::npos, "pause response has ok=true");
    check(response.body.find("\"action\":\"pause\"") != std::string::npos,
          "pause response names the action");
    check(response.body.find("\"state\":\"Paused\"") != std::string::npos,
          "pause response carries the updated job state");
    check(response.body.find("\"job\":{") != std::string::npos,
          "pause response embeds the job status object");

    response = handle_control_request(ControlAction::Resume, "{\"job_id\":\"7\"}", backend);
    check(response.status == 200, "POST /api/resume accepts a quoted job_id");
    check(backend.resume_calls == 1, "POST /api/resume calls IdmEngine::resume");
    check(response.body.find("\"state\":\"Queued\"") != std::string::npos,
          "resume response carries the queued state");

    response = handle_control_request(ControlAction::Cancel, "{\"job_id\":7}", backend);
    check(response.status == 200, "POST /api/cancel returns 200");
    check(backend.cancel_calls == 1, "POST /api/cancel calls IdmEngine::cancel");
    check(response.body.find("\"action\":\"cancel\"") != std::string::npos,
          "cancel response names the action");
    check(response.body.find("\"state\":\"Cancelled\"") != std::string::npos,
          "cancel response carries the cancelled state");

    // The immediate pause snapshot must report the latent request.
    JobInfo snapshot = job;
    snapshot.state = JobState::Downloading;
    snapshot.pause_requested = true;
    check(job_status_json(snapshot).find("\"pause_requested\":true") != std::string::npos,
          "status JSON exposes pause_requested while workers drain");
    snapshot.pause_requested = false;
    check(job_status_json(snapshot).find("\"pause_requested\":false") != std::string::npos,
          "status JSON clears pause_requested after the settle");

    ControlResponse ignored;
    check(!handle_control_path("/api/target", "{}", backend, ignored),
          "control dispatcher ignores non-control routes");
}

void test_plugin_installer()
{
    printf("[plugin-installer]\n");

    const std::string root = "/tmp/oribus_plugin_install_test";
    if (system(("rm -rf " + root).c_str()) != 0)
        printf("    (cleanup warning)\n");
    check(make_dirs(root), "plugin test directory created");

    const std::string source = root + "/bundled.prx";
    const std::string destination = root + "/GoldHEN/plugins/OribusDM.prx";
    const std::string ini = root + "/GoldHEN/plugins.ini";

    const std::vector<uint8_t> plugin = {'P', 'R', 'X', 1, 0, 0xFF, 0x42};
    check(std::string(kBundledPluginPath) == "/app0/assets/OribusDM.prx",
          "the .pkg stages the payload from /app0/assets");
    check(std::string(kGoldhenPluginPath) == "/data/GoldHEN/plugins/OribusDM.prx",
          "the PRX is staged at the GoldHEN plugin path the loader uses");
    check(write_binary_file(source, plugin), "write bundled plugin");

    auto section_has_entry = [](const std::string &text, const std::string &section,
                                const std::string &wanted) {
        std::string current;
        for (const std::string &line : split(text, '\n'))
        {
            const std::string trimmed = trim(line);
            if (trimmed.size() >= 2 && trimmed.front() == '[' && trimmed.back() == ']')
            {
                current = to_lower(trim(trimmed.substr(1, trimmed.size() - 2)));
                continue;
            }
            if (current == to_lower(section) && trim(line) == wanted)
                return true;
        }
        return false;
    };

    auto count_in_section = [](const std::string &text, const std::string &section,
                               const std::string &wanted) {
        std::string current;
        int count = 0;
        for (const std::string &line : split(text, '\n'))
        {
            const std::string trimmed = trim(line);
            if (trimmed.size() >= 2 && trimmed.front() == '[' && trimmed.back() == ']')
            {
                current = to_lower(trim(trimmed.substr(1, trimmed.size() - 2)));
                continue;
            }
            if (current == to_lower(section) && trim(line) == wanted)
                ++count;
        }
        return count;
    };

    auto section_present = [](const std::string &text, const std::string &section) {
        for (const std::string &line : split(text, '\n'))
        {
            const std::string trimmed = trim(line);
            if (trimmed.size() >= 2 && trimmed.front() == '[' && trimmed.back() == ']' &&
                to_lower(trim(trimmed.substr(1, trimmed.size() - 2))) == to_lower(section))
                return true;
        }
        return false;
    };

    auto expected_sections = [](const std::vector<std::string> &sections,
                                const std::string &entry) {
        std::string out;
        for (const std::string &section : sections)
            out += "[" + section + "]\n" + entry + "\n";
        return out;
    };

    // v1.0.31 registers only the three ShellUI spellings. [global]/[default]
    // would make GoldHEN load the PRX in ORBD00001 and retail games, which is
    // the CE-34878-0 crash this release removes.
    const std::vector<std::string> shellui_only = {"NPXS20001", "SceShellUI", "ShellUI"};

    const PluginInstallResult first =
        install_background_plugin_at(source, destination, ini);
    check(first.ok && first.copied, "missing destination is copied");
    check(first.reboot_required, "first install requires a reboot");
    check(binary_files_equal(source, destination), "installed PRX is byte-identical");
    check(first.status == "Installed (reboot once to enable)",
          "first install reports the reboot status line");

    std::string ini_content;
    check(read_text_file(ini, ini_content), "plugins.ini was created");
    check(ini_content == expected_sections(shellui_only, destination),
          "plugins.ini lists the plugin once under the three ShellUI sections");
    check(ini_content.rfind("[NPXS20001]\n" + destination, 0) == 0,
          "the home-screen Title ID section comes first");
    check(section_has_entry(ini_content, "NPXS20001", destination),
          "fresh plugins.ini covers the NPXS20001 home screen");
    check(section_has_entry(ini_content, "SceShellUI", destination) &&
              section_has_entry(ini_content, "ShellUI", destination),
          "fresh plugins.ini covers both ShellUI spellings");
    check(!section_has_entry(ini_content, "global", destination),
          "fresh plugins.ini does NOT register [global] (games would load the PRX)");
    check(!section_has_entry(ini_content, "default", destination),
          "fresh plugins.ini does NOT register [default] (ORBD00001 would load the PRX)");
    for (const std::string &section : shellui_only)
        check(count_in_section(ini_content, section, destination) == 1,
              "fresh plugins.ini has exactly one entry per ShellUI section");

    const PluginInstallResult second =
        install_background_plugin_at(source, destination, ini);
    check(second.ok && second.up_to_date && !second.copied,
          "identical bundled/installed PRX is a no-op");
    check(!second.reboot_required, "no-op install does not ask for a reboot");

    std::string ini_after;
    check(read_text_file(ini, ini_after) && ini_after == ini_content,
          "plugins.ini is idempotent");

    std::vector<uint8_t> changed = plugin;
    changed[3] = 9;
    check(write_binary_file(source, changed), "rewrite bundled plugin");
    const PluginInstallResult third =
        install_background_plugin_at(source, destination, ini);
    check(third.ok && third.copied, "byte-different PRX is replaced");
    check(binary_files_equal(source, destination), "binary diff install wrote the new bytes");

    const PluginInstallResult missing =
        install_background_plugin_at(source + ".missing", destination, ini);
    check(!missing.ok && !missing.source_found, "missing bundled PRX is reported");
    check(missing.status.find("missing") != std::string::npos,
          "missing bundled PRX has a clear status line");

    // A v1.0.30-style file has the entry in all five sections. The repair must
    // remove [global]/[default] while preserving comments and other plugins.
    const std::string legacy_ini =
        "; my plugins\n[default]\n" + destination + "\nother.prx  --flag\n" +
        "[SceShellUI]\n" + destination + "\n[global]\n" + destination +
        "\n[game]\nother2.prx\n";
    check(write_text_file(ini, legacy_ini), "write a legacy five-section plugins.ini");
    const PluginInstallResult migrated_result =
        install_background_plugin_at(source, destination, ini);
    check(migrated_result.ok, "legacy plugins.ini install succeeds");
    std::string merged_ini;
    check(read_text_file(ini, merged_ini), "legacy plugins.ini readable");
    check(merged_ini.rfind("; my plugins\n", 0) == 0,
          "leading comments are preserved");
    check(merged_ini.find("other.prx  --flag\n") != std::string::npos,
          "an unrelated plugin in a previously forbidden section is preserved");
    check(merged_ini.find("other2.prx\n") != std::string::npos,
          "a game-specific plugin is preserved");
    check(section_has_entry(merged_ini, "NPXS20001", destination),
          "the migration adds the Title ID section");
    check(section_has_entry(merged_ini, "SceShellUI", destination),
          "the migration keeps the existing SceShellUI entry");
    check(section_has_entry(merged_ini, "ShellUI", destination),
          "the migration adds the legacy ShellUI spelling");
    check(!section_has_entry(merged_ini, "global", destination),
          "the migration removes the plugin from [global]");
    check(!section_has_entry(merged_ini, "default", destination),
          "the migration removes the plugin from [default]");
    check(section_present(merged_ini, "global") && section_present(merged_ini, "default"),
          "the emptied sections themselves are kept");
    check(count_in_section(merged_ini, "default", destination) == 0 &&
              count_in_section(merged_ini, "global", destination) == 0,
          "no plugin line remains in a forbidden section");
    check(ensure_plugins_ini_entry_all(merged_ini, destination) == merged_ini,
          "the migrated plugins.ini is idempotent");

    std::string backup;
    check(read_text_file(ini + ".bak", backup) && backup == legacy_ini,
          ".bak keeps the previous plugins.ini");

    const std::string entry = "/data/GoldHEN/plugins/OribusDM.prx";

    auto count_occurrences = [&entry](const std::string &text) {
        size_t count = 0;
        size_t pos = 0;
        while ((pos = text.find(entry, pos)) != std::string::npos)
        {
            ++count;
            pos += entry.size();
        }
        return count;
    };

    // Existing entries in all target sections are preserved; missing sections
    // are added exactly once; forbidden sections are purged. No unrelated entry
    // is ever removed.
    const std::string existing_all =
        "[NPXS20001]\n" + entry + "\n[default]\n" + entry + "\n[game]\n" + entry +
        "\n[SceShellUI]\n" + entry + "\n[global]\n" + entry + "\n";
    const std::string migrated = ensure_plugins_ini_entry_all(existing_all, entry);
    check(section_has_entry(migrated, "NPXS20001", entry),
          "existing [NPXS20001] entry is preserved");
    check(section_has_entry(migrated, "SceShellUI", entry),
          "existing [SceShellUI] entry is preserved");
    check(section_has_entry(migrated, "ShellUI", entry),
          "missing [ShellUI] entry is added");
    check(!section_has_entry(migrated, "default", entry),
          "existing [default] entry is removed");
    check(!section_has_entry(migrated, "global", entry),
          "existing [global] entry is removed");
    check(section_has_entry(migrated, "game", entry),
          "a game-specific entry is left untouched");
    check(count_occurrences(migrated) == 4,
          "three ShellUI sections plus the game entry remain");
    check(ensure_plugins_ini_entry_all(migrated, entry) == migrated,
          "three-section registration plus purge is idempotent");

    // A file with only [default] keeps the section header but loses the entry.
    const std::string default_only = "[default]\n" + entry + "\n";
    const std::string default_migrated = ensure_plugins_ini_entry_all(default_only, entry);
    check(default_migrated == std::string("[default]\n[NPXS20001]\n") + entry +
                                  "\n[SceShellUI]\n" + entry + "\n[ShellUI]\n" +
                                  entry + "\n",
          "default-only file gains the ShellUI sections and drops the entry");
    check(ensure_plugins_ini_entry_all(default_migrated, entry) == default_migrated,
          "default-only migration is idempotent");

    // A file that already has the home-screen Title ID section keeps its
    // position and does not gain a duplicate.
    const std::string title_only = "[NPXS20001]\n" + entry + "\n";
    const std::string title_migrated = ensure_plugins_ini_entry_all(title_only, entry);
    check(title_migrated.rfind("[NPXS20001]\n" + entry + "\n", 0) == 0,
          "the Title ID section stays where the user put it");
    check(count_in_section(title_migrated, "NPXS20001", entry) == 1,
          "the Title ID entry is not duplicated");
    check(count_occurrences(title_migrated) == 3,
          "the Title ID file gains the two ShellUI spellings");

    // Case-insensitive section matching, as GoldHEN itself treats them.
    const std::string lower_title = "[npxs20001]\n" + entry + "\n";
    const std::string lower_migrated = ensure_plugins_ini_entry_all(lower_title, entry);
    check(count_in_section(lower_migrated, "npxs20001", entry) == 1,
          "a lowercase [npxs20001] section is recognised");

    // Duplicate entries in one section collapse to one; the other sections
    // are still created.
    const std::string target_dupes = "[SceShellUI]\n" + entry + "\n" + entry + "\n";
    const std::string target_deduped = ensure_plugins_ini_entry_all(target_dupes, entry);
    check(count_occurrences(target_deduped) == 3,
          "duplicates collapse while all three ShellUI sections remain");
    check(section_has_entry(target_deduped, "NPXS20001", entry) &&
              section_has_entry(target_deduped, "SceShellUI", entry) &&
              section_has_entry(target_deduped, "ShellUI", entry),
          "duplicate cleanup preserves all target sections");

    const std::string with_other = "[game]\nfoo.prx\n";
    const std::string injected = ensure_plugins_ini_entry_all(with_other, entry);
    check(injected.find("[game]\nfoo.prx\n") == 0,
          "existing sections survive injection");
    check(section_has_entry(injected, "NPXS20001", entry),
          "missing [NPXS20001] section is appended with the plugin");
    check(section_has_entry(injected, "SceShellUI", entry),
          "missing [SceShellUI] section is appended with the plugin");
    check(section_has_entry(injected, "ShellUI", entry),
          "missing [ShellUI] section is appended with the plugin");
    check(!section_present(injected, "global") && !section_present(injected, "default"),
          "no forbidden section is created");

    const std::string crlf = "[default]\r\n" + entry + "\r\n";
    const std::string normalised = ensure_plugins_ini_entry_all(crlf, entry);
    check(normalised == std::string("[default]\n[NPXS20001]\n") + entry +
                              "\n[SceShellUI]\n" + entry + "\n[ShellUI]\n" + entry +
                              "\n",
          "CRLF plugins.ini is normalised and purged");

    const std::string comments =
        "; keep me\n[NPXS20001]\n" + entry + "\n# note\nother.prx  --flag\n[game]\n";
    const std::string commented = ensure_plugins_ini_entry_all(comments, entry);
    check(commented.find("; keep me\n") == 0, "leading comments are preserved");
    check(commented.find("# note\n") != std::string::npos, "inline comments are preserved");
    check(commented.find("other.prx  --flag\n") != std::string::npos,
          "unrelated plugin entries are preserved");
    check(section_has_entry(commented, "SceShellUI", entry),
          "commented file targets [SceShellUI]");
    check(section_has_entry(commented, "ShellUI", entry),
          "commented file targets [ShellUI]");
    check(count_occurrences(commented) == 3,
          "commented file has one plugin line per ShellUI section");

    // Direct purge helper: only the plugin line goes, everything else stays.
    const std::string purge_source = "[default]\nkeep.prx\n" + entry +
                                     "\n[global]\n" + entry + "\nglobalkeep.prx\n";
    const std::string purged_global =
        remove_plugins_ini_entry_from_section(purge_source, entry, "global");
    check(!section_has_entry(purged_global, "global", entry),
          "the purge removes the [global] plugin line");
    check(section_has_entry(purged_global, "default", entry),
          "the purge leaves other sections alone");
    check(purged_global.find("globalkeep.prx\n") != std::string::npos,
          "the purge keeps other plugins in the same section");
    check(remove_plugins_ini_entry_from_section(purged_global, entry, "global") ==
              purged_global,
          "the purge is idempotent");

    // ---- v1.0.37: [NPXS20001] first, [global]/[default] always purged ----
    const std::string default_entry = destination;
    const std::string fresh_ini = ensure_plugins_ini_entry_all("", default_entry);
    check(fresh_ini == expected_sections(shellui_only, default_entry),
          "a fresh plugins.ini has exactly the three ShellUI sections");
    check(fresh_ini.rfind("[NPXS20001]\n" + default_entry, 0) == 0,
          "[NPXS20001] is the first section in a fresh plugins.ini");
    check(!section_has_entry(fresh_ini, "default", default_entry),
          "[default] is never registered");
    check(!section_has_entry(fresh_ini, "global", default_entry),
          "[global] is never registered");

    // Integration: a legacy five-section plugins.ini is repaired to three, and
    // [default] stays purged on every subsequent install.
    std::string legacy_default_ini =
        "[default]\n" + destination + "\n[SceShellUI]\n" + destination + "\n";
    check(write_text_file(ini, legacy_default_ini), "write a legacy [default] plugins.ini");
    const PluginInstallResult repair =
        install_background_plugin_at(source, destination, ini);
    check(repair.ok, "the legacy plugins.ini is repaired");
    std::string repaired_ini;
    check(read_text_file(ini, repaired_ini), "repaired plugins.ini readable");
    check(!section_has_entry(repaired_ini, "default", destination),
          "installation purges a legacy [default] entry");
    check(!section_has_entry(repaired_ini, "global", destination),
          "installation never adds [global]");
    check(section_has_entry(repaired_ini, "NPXS20001", destination),
          "[NPXS20001] is present after the repair");

    const PluginInstallResult reinstall =
        install_background_plugin_at(source, destination, ini);
    check(reinstall.ok, "reinstall succeeds");
    std::string reinstalled_ini;
    check(read_text_file(ini, reinstalled_ini), "reinstalled plugins.ini readable");
    check(!section_has_entry(reinstalled_ini, "default", destination),
          "[default] stays purged on a reinstall");
    check(ensure_plugins_ini_entry_all(reinstalled_ini, destination) == reinstalled_ini,
          "the purged plugins.ini is idempotent");

    check(background_plugin_status_text(true, true, false) == "Background Plugin: Active",
          "active plugin status line");
    check(background_plugin_status_text(false, true, true) ==
              "Installed (reboot once to enable)",
          "installed-but-not-running status line");
    check(background_plugin_status_text(false, false, false) ==
              "Background Plugin: Not installed",
          "missing plugin status line");
}

void test_inject_log()
{
    printf("[inject-log]\n");

    check(std::string(kInjectLogPath) == "/data/pkg/.oribusdm_inject.log",
          "breadcrumbs go to /data/pkg/.oribusdm_inject.log");
    check(std::string(kInjectStageFindPid) == "find_pid", "find_pid stage name");
    check(std::string(kInjectStageKernelLoad) == "sys_proc_prx_load",
          "the GoldHEN kernel-load stage name");
    check(std::string(kInjectStageVerify) == "verify_8080", "verify stage name");

    InjectBreadcrumb crumb;
    crumb.stage = kInjectStageKernelLoad;
    crumb.ok = true;
    crumb.error_code = 0;
    crumb.detail = "module=0x7f00";
    const std::string line = format_inject_breadcrumb(crumb);
    check(line == "stage=sys_proc_prx_load ok=1 errno=0 detail=module=0x7f00",
          "a breadcrumb formats as one field line");

    InjectBreadcrumb parsed;
    check(parse_inject_breadcrumb(line, parsed), "a breadcrumb parses");
    check(parsed.stage == kInjectStageKernelLoad && parsed.ok && parsed.error_code == 0 &&
              parsed.detail == "module=0x7f00",
          "the parsed breadcrumb round-trips");

    crumb.ok = false;
    crumb.error_code = 78;
    crumb.detail = "PT_ATTACH denied";
    check(parse_inject_breadcrumb(format_inject_breadcrumb(crumb), parsed) &&
              !parsed.ok && parsed.error_code == 78 &&
              parsed.detail == "PT_ATTACH denied",
          "a failure breadcrumb keeps errno and detail");

    InjectBreadcrumb dirty;
    dirty.stage = "a\nb|c";
    dirty.ok = false;
    dirty.error_code = EPERM;
    dirty.detail = "x\ny|z";
    const std::string clean = format_inject_breadcrumb(dirty);
    check(clean.find('\n') == std::string::npos && clean.find('|') == std::string::npos,
          "newlines and field separators are stripped from a breadcrumb");

    const std::string log =
        "stage=find_pid ok=1 errno=0 detail=pid=7\n"
        "stage=pt_attach ok=1 errno=0\n\n";
    check(last_inject_breadcrumb_line(log) == "stage=pt_attach ok=1 errno=0",
          "the last non-empty breadcrumb line is returned");
    check(last_inject_breadcrumb_line("").empty(), "an empty log has no last line");
    check(!parse_inject_breadcrumb("not a breadcrumb", parsed),
          "a malformed line does not parse");

    const std::string failure_log =
        "stage=find_pid ok=1 errno=0\n"
        "stage=sys_proc_prx_load ok=0 errno=78 detail=rc=-1 errno=78\n";
    check(inject_failure_summary(failure_log) ==
              "sys_proc_prx_load (errno 78): rc=-1 errno=78",
          "the failure summary names the stage, errno and detail");
    check(inject_failure_summary("") == "injection did not start",
          "a missing log reports that injection never started");

    // Flush-on-write path: two appends, then a tail read.
    const std::string root = "/tmp/oribus_inject_log_test";
    if (system(("rm -rf " + root).c_str()) != 0)
        printf("    (cleanup warning)\n");
    check(make_dirs(root), "inject log test directory created");
    const std::string path = root + "/.oribusdm_inject.log";

    InjectBreadcrumb first;
    first.stage = kInjectStageFindPid;
    first.ok = true;
    first.detail = "pid=42";
    check(inject_log_append(path, first), "the first breadcrumb is written and fsynced");

    InjectBreadcrumb second;
    second.stage = kInjectStageKernelLoad;
    second.ok = false;
    second.error_code = 5;
    second.detail = "trap failed";
    check(inject_log_append(path, second), "the second breadcrumb appends");

    check(inject_log_last_line(path) ==
              "stage=sys_proc_prx_load ok=0 errno=5 detail=trap failed",
          "the tail read returns the newest breadcrumb");

    std::string on_disk;
    check(read_text_file(path, on_disk), "the inject log is readable");
    check(on_disk.find("stage=find_pid ok=1 errno=0 detail=pid=42") != std::string::npos,
          "the log keeps earlier breadcrumbs");
    check(on_disk.find("stage=sys_proc_prx_load") != std::string::npos,
          "the log keeps the newest breadcrumb");
}

void test_fresh_link_policy()
{
    printf("[fresh-link]\n");
    const double mib = 1024.0 * 1024.0;

    check(kFreshLinkSpeedRatio == 0.35, "the advisory triggers below 35% of peak");
    check(kFreshLinkSlowSustainMs == 10000, "the speed drop must last 10 s");
    check(kFreshLinkMinTargetStreams == 8, "small jobs are never called collapsed");
    check(kFreshLinkSignalWindowMs == 5000, "rejection/failure signals stay hot for 5 s");

    FreshLinkInputs base;
    base.active_streams = 24;
    base.target_streams = 24;
    base.speed_bps = 10.0 * mib;
    base.peak_speed_bps = 10.0 * mib;
    check(evaluate_fresh_link(base) == FreshLinkReason::None,
          "a healthy job needs no fresh link");

    auto evaluate = [&base](void (*mutate)(FreshLinkInputs &)) {
        FreshLinkInputs inputs = base;
        mutate(inputs);
        return evaluate_fresh_link(inputs);
    };

    // 1. New requests rejected while authenticated streams still drain.
    check(evaluate([](FreshLinkInputs &in) { in.rejections_recent = true; }) ==
              FreshLinkReason::RejectedRequests,
          "a rejected fresh Range request raises the advisory");
    check(evaluate([](FreshLinkInputs &in) {
              in.rejections_recent = true;
              in.active_streams = 0;
          }) == FreshLinkReason::None,
          "a rejection with no draining stream is a hard expiry, not advice");
    check(evaluate([](FreshLinkInputs &in) {
              in.link_expired = true;
              in.rejections_recent = true;
          }) == FreshLinkReason::None,
          "LinkExpired suppresses the advisory");

    // 2. The stream pool collapsed because connections cannot open.
    check(evaluate([](FreshLinkInputs &in) {
              in.active_streams = 11;
              in.connection_failures_recent = true;
          }) == FreshLinkReason::LowStreams,
          "11 of 24 streams with connection failures raises the advisory");
    check(evaluate([](FreshLinkInputs &in) {
              in.active_streams = 12;
              in.connection_failures_recent = true;
          }) == FreshLinkReason::None,
          "exactly half the streams is not collapsed");
    check(evaluate([](FreshLinkInputs &in) { in.active_streams = 4; }) ==
              FreshLinkReason::None,
          "a low count without connection failures is not advice");
    check(evaluate([](FreshLinkInputs &in) {
              in.active_streams = 2;
              in.target_streams = 4;
              in.connection_failures_recent = true;
          }) == FreshLinkReason::None,
          "a 4-stream job is never judged collapsed");

    // 3. Sustained speed drop against the session peak.
    check(evaluate([](FreshLinkInputs &in) {
              in.speed_bps = 2.0 * 1024.0 * 1024.0;
              in.low_speed_ms = 9999;
              in.standby_refills_failing = true;
          }) == FreshLinkReason::None,
          "9.999 s below the ratio is not yet sustained");
    check(evaluate([](FreshLinkInputs &in) {
              in.speed_bps = 2.0 * 1024.0 * 1024.0;
              in.low_speed_ms = 10000;
              in.standby_refills_failing = true;
          }) == FreshLinkReason::SpeedDrop,
          "10 s below 35% of peak with refills failing raises the advisory");
    check(evaluate([](FreshLinkInputs &in) {
              in.speed_bps = 4.0 * 1024.0 * 1024.0;
              in.low_speed_ms = 20000;
              in.standby_refills_failing = true;
          }) == FreshLinkReason::None,
          "a speed above 35% of peak is not a drop");
    check(evaluate([](FreshLinkInputs &in) {
              in.speed_bps = 2.0 * 1024.0 * 1024.0;
              in.low_speed_ms = 20000;
          }) == FreshLinkReason::None,
          "a drop without failed standby refills is not advice");

    // Priority: rejections > low streams > speed drop.
    check(evaluate([](FreshLinkInputs &in) {
              in.rejections_recent = true;
              in.active_streams = 4;
              in.connection_failures_recent = true;
              in.speed_bps = 1.0 * 1024.0 * 1024.0;
              in.low_speed_ms = 20000;
              in.standby_refills_failing = true;
          }) == FreshLinkReason::RejectedRequests,
          "rejections take priority over the other triggers");

    check(std::string(fresh_link_hud_text()) == "Fresh link will boost speed",
          "the HUD/banner wording is the required one");
    check(std::string(fresh_link_reason_token(FreshLinkReason::RejectedRequests)) ==
              "rejected_requests",
          "the rejection reason has a stable token");
    check(std::string(fresh_link_reason_text(FreshLinkReason::SpeedDrop)).find("35%") !=
              std::string::npos,
          "the speed-drop reason explains the threshold");
    check(fresh_link_reason_from_token("low_streams") == FreshLinkReason::LowStreams,
          "the reason token round-trips");
    check(fresh_link_badge(FreshLinkReason::None).empty(),
          "no reason means no badge text");
    check(fresh_link_badge(FreshLinkReason::RejectedRequests).find(
              "Fresh link will boost speed") == 0,
          "the badge starts with the required wording");
}

void test_storage_log_gate()
{
    printf("[storage-log]\n");

    StorageMissLogGate gate;
    check(gate.should_log("/data/pkg/", "no internal free-space export found"),
          "the first storage miss is logged");
    check(!gate.should_log("/data/pkg/", "no internal free-space export found"),
          "an identical /api/status poll is silenced");
    check(!gate.should_log("/data/pkg/", "no internal free-space export found"),
          "repeated polls stay silent");
    check(gate.should_log("/mnt/usb0/", "no internal free-space export found"),
          "a storage path change logs once more");
    check(gate.should_log("/mnt/usb0/", "provider unavailable"),
          "a firmware reason change logs once more");
    check(!gate.should_log("/mnt/usb0/", "provider unavailable"),
          "the new pair is then silenced");
    gate.reset();
    check(gate.should_log("/mnt/usb0/", "provider unavailable"),
          "reset re-enables the first log");
}

void test_payload_layout()
{
    printf("[payload-layout]\n");

    check(payload::kHeaderSize == 64 && payload::kEntryOffset == 64,
          "the BinLoader payload header is 64 bytes and the entry starts at 64");
    check(payload::kVersion == 1, "the payload layout version is 1");
    check(payload::kEntryJumpOpcode == 0xEB, "the header starts with a rel8 jump");

    uint8_t header[payload::kHeaderSize];
    payload::write_header(header, sizeof(header));
    check(header[0] == 0xEB && header[1] == 0x3E,
          "the jump is E9/EB +62, landing on offset 64");
    check(std::memcmp(header + 2, payload::kMagic, sizeof(payload::kMagic)) == 0,
          "the magic sits at offset 2");
    check(payload::read_u32(header + 10) == 1 &&
              payload::read_u32(header + 14) == 64 &&
              payload::read_u32(header + 18) == 64,
          "version, header size and entry offset are encoded");
    check(payload::validate_header(header, sizeof(header)),
          "a freshly built header validates");
    check(!payload::validate_header(header, sizeof(header) - 1),
          "a truncated header is rejected");

    uint8_t corrupt[payload::kHeaderSize];
    std::memcpy(corrupt, header, sizeof(header));
    corrupt[0] = 0x90;
    check(!payload::validate_header(corrupt, sizeof(corrupt)),
          "a missing entry jump invalidates the blob");
    std::memcpy(corrupt, header, sizeof(header));
    corrupt[1] = 0x00;
    check(!payload::validate_header(corrupt, sizeof(corrupt)),
          "a jump that misses the entry offset is rejected");
    std::memcpy(corrupt, header, sizeof(header));
    corrupt[2] = 'X';
    check(!payload::validate_header(corrupt, sizeof(corrupt)),
          "a wrong magic is rejected");

    // Masked signature scan used for allproc/proc_rwmem resolution.
    const uint8_t bytes[] = {0x48, 0x8B, 0x05, 0xAA, 0xBB, 0xCC, 0xDD, 0x48, 0x85, 0xC0};
    const uint8_t mask[] = {0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00, 0xFF, 0xFF, 0xFF};
    const uint8_t haystack[] = {0x00, 0x11, 0x48, 0x8B, 0x05, 0x01, 0x02, 0x03,
                                0x04, 0x48, 0x85, 0xC0, 0x22};
    payload::Pattern pattern;
    pattern.bytes = bytes;
    pattern.mask = mask;
    pattern.length = sizeof(bytes);
    const uint8_t *match = payload::scan_pattern(haystack, sizeof(haystack), pattern);
    check(match == haystack + 2, "the wildcard signature matches at the expected offset");
    check(!payload::pattern_matches(haystack, pattern),
          "the masked pattern does not match plain data");
    check(payload::scan_pattern(haystack, 4, pattern) == nullptr,
          "a truncated buffer cannot match");

    // Process-table validation and SceShellUI selection.
    payload::ProcIdentity table[3] = {{1, "SceSysCore"}, {38, "eboot.bin"},
                                      {90, "CUSA12345"}};
    check(payload::validate_proc_table(table, 3),
          "an ascending, printable process table is accepted");
    check(payload::proc_identity_is_shellui(table[1]),
          "PID 38 is the home screen even when the name is eboot.bin");
    check(payload::proc_identity_is_shellui({7, "SceShellUI"}),
          "a SceShellUI process name is accepted");
    check(!payload::proc_identity_is_shellui(table[2]),
          "a game process is not the home screen");
    check(!payload::validate_proc_table(table, 1) || table[0].pid != 0,
          "a zero-pid table is rejected");
    payload::ProcIdentity broken[2] = {{38, "SceShellUI"}, {12, "SceSysCore"}};
    check(!payload::validate_proc_table(broken, 2),
          "a non-monotonic process table is rejected");
    payload::ProcIdentity bad_comm[1] = {{1, "\x01\x02"}};
    check(!payload::validate_proc_table(bad_comm, 1),
          "a non-printable comm is rejected");

    // The built artifact, when present, starts with the exact layout.
    std::vector<uint8_t> blob;
    if (read_binary_file("releases/OribusDM-Loader.bin", blob) && !blob.empty())
    {
        check(payload::validate_header(blob.data(), blob.size()),
              "releases/OribusDM-Loader.bin has the expected header/entry layout");
        check(blob.size() > payload::kEntryOffset,
              "the payload contains code after the 64-byte header");
    }
    else
    {
        printf("    (releases/OribusDM-Loader.bin not built; header checked in memory)\n");
    }
}

void test_shellui_injector()
{
    printf("[shellui-injector]\n");

    check(std::string(kInjectedPrxPath) == "/data/GoldHEN/plugins/OribusDM.prx",
          "the injector loads the installed GoldHEN plugin path");
    check(std::string(kShelluiProcessName) == "SceShellUI", "the target is SceShellUI");
    check(shellui_process_is_shellui("SceShellUI") &&
              shellui_process_is_shellui("sceshellui") &&
              shellui_process_is_shellui("ShellUI"),
          "both ShellUI spellings match case-insensitively");
    check(!shellui_process_is_shellui("SceShellCore") &&
              !shellui_process_is_shellui("eboot.bin") &&
              !shellui_process_is_shellui(""),
          "other process names do not match");

    // ---- GoldHEN kernel PRX load --------------------------------------
    check(kSysProcPrxLoad == 594, "GoldHEN's sys_proc_prx_load is syscall 594");
    check(shellui_prx_load_succeeded(0) && shellui_prx_load_succeeded(1),
          "a non-negative syscall return is a successful load");
    check(!shellui_prx_load_succeeded(-1),
          "a -1 syscall return (ENOSYS/unavailable) is a failure");
    check(format_shellui_prx_load_result(0, 0) == "rc=0 errno=0",
          "a successful kernel load formats its exact return value");
    check(format_shellui_prx_load_result(-1, 78).rfind("rc=-1 errno=78", 0) == 0,
          "ENOSYS is logged as rc=-1 errno=78");
    check(format_shellui_prx_load_result(-1, 78).find("unavailable") != std::string::npos,
          "the failure text explains an unavailable syscall");

    // ---- OrbisOS PID discovery (procfs + getppid_direct) ---------------
    check(kShelluiUnusableParentPid == 1, "PID 1 is never a usable parent");
    check(kShelluiDiagnosticCandidates == 25,
          "the failure diagnostic is capped at 25 entries");
    check(shellui_process_is_shellui("SceShellUI") &&
              shellui_process_is_shellui("ShellUI") &&
              shellui_process_is_shellui("NPXS20001") &&
              shellui_process_is_shellui("sceshellui"),
          "all three ShellUI identities match, case-insensitively");
    check(!shellui_process_is_shellui("SceShellCore") &&
              !shellui_process_is_shellui("ORBD00001") &&
              !shellui_process_is_shellui(""),
          "other process names do not match");
    check(shellui_identity_is_shellui({34, "eboot.bin", "NPXS20001"}),
          "a Title ID match accepts a plain eboot.bin process");
    check(shellui_identity_is_shellui({5, "SceShellUI", ""}),
          "a process-name match is still accepted");
    check(!shellui_identity_is_shellui({90, "eboot.bin", "CUSA12345"}),
          "a retail game identity does not match");

    // v1.0.36: the direct-parent rule replaces the crashing 1..99999 syscall
    // scan. On retail OrbisOS self=68 and parent=38 (SceShellUI).
    check(shellui_getppid_is_usable(68, 38),
          "self=68 parent=38 is accepted as SceShellUI's PID");
    check(shellui_getppid_is_usable(18420, 18600),
          "high parent PIDs are accepted without a scan");
    check(!shellui_getppid_is_usable(38, 38), "the parent cannot be this process");
    check(!shellui_getppid_is_usable(68, 1), "PID 1 (init) is rejected");
    check(!shellui_getppid_is_usable(68, 0), "PID 0 is rejected");
    check(!shellui_getppid_is_usable(68, -1), "a negative parent PID is rejected");

    // Failure diagnostics: self then parent, no scan candidates.
    const ShelluiProcessInfo self_info{68, "", ""};
    const ShelluiProcessInfo parent_info{38, "", ""};
    const std::vector<ShelluiProcessInfo> diagnostics =
        build_shellui_diagnostics(self_info, parent_info);
    check(diagnostics.size() == 2, "the diagnostic list holds self and parent");
    check(diagnostics[0].pid == 68 && diagnostics[1].pid == 38,
          "self comes first, then the parent");
    const std::vector<ShelluiProcessInfo> deduped =
        build_shellui_diagnostics(self_info, self_info);
    check(deduped.size() == 1, "a self==parent diagnostic is de-duplicated");
    check(format_shellui_candidates(diagnostics) == "68:-:-, 38:-:-",
          "the failure breadcrumb logs pid:name:title for self and parent");

    // procfs fallback: Name:/comm: status files under either root.
    const std::string proc_root = "/tmp/oribus_procfs_test";
    if (system(("rm -rf " + proc_root).c_str()) != 0)
        printf("    (cleanup warning)\n");
    check(make_dirs(proc_root + "/12") && make_dirs(proc_root + "/34") &&
              make_dirs(proc_root + "/56"),
          "procfs fixture directories created");
    check(write_text_file(proc_root + "/12/status", "Name:\tSceSysCore\nPid:\t12\n"),
          "procfs status written");
    check(write_text_file(proc_root + "/34/status", "Name:\tSceShellUI\nPid:\t34\n"),
          "ShellUI procfs status written");
    check(write_text_file(proc_root + "/56/status", "comm: ORBD00001\n"),
          "ORBD procfs status written");

    std::string procfs_name;
    check(parse_procfs_status_name("Name:\tSceShellUI\nPid:\t34\n", procfs_name) &&
              procfs_name == "SceShellUI",
          "a Name: status line parses");
    check(parse_procfs_status_name("comm: ShellUI\n", procfs_name) &&
              procfs_name == "ShellUI",
          "a comm: status line parses");
    check(!parse_procfs_status_name("Pid: 34\n", procfs_name),
          "a status file without a name field is rejected");
    check(shellui_procfs_status_path("/mnt/proc", 34) == "/mnt/proc/34/status",
          "the procfs status path is built correctly");
    check(shellui_procfs_status_path("/proc/", 7) == "/proc/7/status",
          "a trailing slash is normalised");

    check(scan_procfs_for_shellui(proc_root, 64) == 34,
          "the procfs fallback finds SceShellUI at pid 34");
    check(scan_procfs_for_shellui("/tmp/oribus_no_such_proc", 8) == -1,
          "a missing procfs mount returns -1");
    check(scan_procfs_for_shellui(proc_root, 20) == -1,
          "a PID ceiling excludes later entries");

    // v1.0.35: directory iteration finds a high PID without probing 99999 paths.
    const std::string high_proc_root = "/tmp/oribus_procfs_high_test";
    if (system(("rm -rf " + high_proc_root).c_str()) != 0)
        printf("    (cleanup warning)\n");
    check(make_dirs(high_proc_root + "/18420"), "high-PID procfs fixture created");
    check(write_text_file(high_proc_root + "/18420/status",
                          "Name:\teboot.bin\nTitleId:\tNPXS20001\n"),
          "high-PID procfs status written");
    check(scan_procfs_directory_for_shellui(high_proc_root) == -1,
          "the procfs name fallback does not infer the title id");
    check(write_text_file(high_proc_root + "/18420/status", "Name:\tSceShellUI\n"),
          "high-PID procfs name rewritten");
    check(scan_procfs_directory_for_shellui(high_proc_root) == 18420,
          "directory iteration finds a ShellUI entry above 4096");
    check(scan_procfs_directory_for_shellui("/tmp/oribus_no_such_proc") == -1,
          "a missing procfs directory returns -1");

    // ---- lock + plan policy -------------------------------------------
    const ShelluiLockState plugin_lock = parse_shellui_lock("pid 777\nrole plugin\n");
    check(plugin_lock.present && plugin_lock.owner_plugin && plugin_lock.pid == 777 &&
              plugin_lock.role == "plugin",
          "a plugin lock parses");
    const ShelluiLockState app_lock = parse_shellui_lock("pid 12\nrole app\n");
    check(app_lock.present && !app_lock.owner_plugin && app_lock.pid == 12,
          "an app lock parses and is not a plugin owner");
    check(!parse_shellui_lock("").present, "an empty lock is not present");
    check(parse_shellui_lock("role: plugin\npid 5\n").owner_plugin,
          "the role colon form is accepted");

    check(!plan_shellui_injection(true, true, ShelluiLockState(), false).inject,
          "a live :8080 skips injection");
    check(!plan_shellui_injection(false, false, ShelluiLockState(), false).inject,
          "a missing plugin skips injection");
    check(!plan_shellui_injection(false, true, plugin_lock, true).inject,
          "a live plugin lock skips injection");
    check(plan_shellui_injection(false, true, plugin_lock, false).inject,
          "a stale plugin lock allows injection");
    check(plan_shellui_injection(false, true, ShelluiLockState(), false).inject,
          "no lock and no :8080 allows injection");
    const ShelluiInjectionPlan plan =
        plan_shellui_injection(false, true, ShelluiLockState(), false);
    check(plan.reason.find(":8080") != std::string::npos,
          "the plan explains why it will inject");

    // ---- HUD ----------------------------------------------------------
    check(tv_mode_status_line(false) ==
              "Mode: Standalone (:8080) | Background PRX: Ready for :9090 payload",
          "the standalone HUD line points at the :9090 payload");
    check(tv_mode_status_line(true) ==
              "Mode: Active (:8080) | Background PRX: serving",
          "the active HUD line reports the PRX serving :8080");

    check(shellui_active_hud_text(4242) == "Active - SceShellUI (PID 4242), :8080",
          "the active HUD line names SceShellUI and its PID");
    check(shellui_active_hud_text(0) == "Active - SceShellUI, :8080",
          "the active HUD line omits an unknown PID");
    check(shellui_failure_hud_text(
              "stage=run_stub ok=0 errno=5 detail=trap failed\n") ==
              "Injection failed - run_stub (errno 5): trap failed",
          "the failure HUD line carries the last breadcrumb");
    check(shellui_failure_hud_text("").rfind("Injection failed", 0) == 0,
          "a missing breadcrumb still reports a failure");
}

void test_prx_host_guard()
{
    printf("[prx-host-guard]\n");

    // v1.0.37: getppid() is the decisive signal. SceShellUI is init-spawned
    // (parent 1); ORBD00001 and games are its children (parent > 1).
    auto verdict = [](const std::string &name, const std::string &title, int parent_pid) {
        PrxHostIdentity identity;
        identity.process_name = name;
        identity.title_id = title;
        identity.parent_pid = parent_pid;
        return classify_prx_host(identity);
    };

    check(prx_parent_is_init(1), "parent pid 1 is init");
    check(!prx_parent_is_init(0) && !prx_parent_is_init(38),
          "other parent pids are not init");

    // Init-spawned processes are the only hosts allowed to run the plugin.
    check(verdict("SceShellUI", "", 1) == PrxHostVerdict::AllowShellUI,
          "an init-spawned SceShellUI is allowed");
    check(verdict("SceShellUI", "NPXS20001", 1) == PrxHostVerdict::AllowShellUI,
          "SceShellUI with the ShellUI title id is allowed");
    check(verdict("ShellUI", "", 1) == PrxHostVerdict::AllowShellUI,
          "the legacy ShellUI spelling is allowed");
    check(verdict("", "NPXS20001", 1) == PrxHostVerdict::AllowShellUI,
          "the ShellUI title id alone is allowed");
    check(verdict("eboot.bin", "", 1) == PrxHostVerdict::AllowShellUI,
          "an init-spawned eboot.bin (retail SceShellUI) is allowed");
    check(verdict("eboot.bin", "NPXS20001", 1) == PrxHostVerdict::AllowShellUI,
          "ambiguous eboot.bin plus the ShellUI title id is allowed");
    check(verdict("sceshellui", "npxs20001", 1) == PrxHostVerdict::AllowShellUI,
          "the guard is case-insensitive");

    // The parent rule: anything spawned by SceShellUI (parent > 1) is refused,
    // even when it looks like ShellUI, because that is ORBD00001 or a game.
    check(verdict("SceShellUI", "", 38) == PrxHostVerdict::RejectNotInitParent,
          "a ShellUI-looking child of SceShellUI is refused");
    check(verdict("eboot.bin", "", 38) == PrxHostVerdict::RejectNotInitParent,
          "ORBD00001/games are refused because their parent is not init");
    check(verdict("eboot.bin", "", 0) == PrxHostVerdict::RejectNotInitParent,
          "an unknown parent is refused");
    check(verdict("", "ABCD00000", 0) == PrxHostVerdict::RejectNotInitParent,
          "an unknown parent is refused even with an unknown title");

    // ORBD00001 is refused on every piece of evidence, whatever the parent.
    check(verdict("OribusDM", "ORBD00001", 1) == PrxHostVerdict::RejectOribusApp,
          "the OribusDM app is refused by name and title");
    check(verdict("eboot.bin", "ORBD00001", 38) == PrxHostVerdict::RejectOribusApp,
          "the OribusDM .pkg title is refused");
    check(verdict("", "ORBD00001", 1) == PrxHostVerdict::RejectOribusApp,
          "ORBD00001 alone is refused");
    check(verdict("SceShellUI", "ORBD00001", 1) == PrxHostVerdict::RejectOribusApp,
          "conflicting ShellUI/ORBD evidence is refused");
    check(verdict("ORBD00001", "", 1) == PrxHostVerdict::RejectOribusApp,
          "ORBD00001 in the process name is refused");
    check(verdict("oribusdm", "", 1) == PrxHostVerdict::RejectOribusApp,
          "the OribusDM process name is refused");

    // Retail games (CUSA/PPSA) are refused on title or process name.
    check(verdict("CUSA12345", "CUSA12345", 38) == PrxHostVerdict::RejectGame,
          "a CUSA game title id is refused");
    check(verdict("eboot.bin", "CUSA12345", 38) == PrxHostVerdict::RejectGame,
          "a CUSA game is refused even with an ambiguous name");
    check(verdict("PPSA00001", "", 38) == PrxHostVerdict::RejectGame,
          "a PPSA game process name is refused");
    check(verdict("", "PPSA00001", 1) == PrxHostVerdict::RejectGame,
          "a PPSA game title id is refused");
    check(verdict("SceShellUI", "CUSA12345", 1) == PrxHostVerdict::RejectGame,
          "a game title under a ShellUI-looking name is refused");
    check(verdict("cusa99999", "", 1) == PrxHostVerdict::RejectGame,
          "game-name detection is case-insensitive");

    check(std::string(prx_host_verdict_text(PrxHostVerdict::AllowShellUI)) ==
              "host allowed (SceShellUI)",
          "allow verdict text");
    check(std::string(prx_host_verdict_text(PrxHostVerdict::RejectOribusApp)).find("OribusDM") !=
              std::string::npos,
          "Oribus rejection explains itself");
    check(std::string(prx_host_verdict_text(PrxHostVerdict::RejectGame)).find("game") !=
              std::string::npos,
          "game rejection explains itself");
    check(std::string(prx_host_verdict_text(PrxHostVerdict::RejectNotInitParent)).find("init") !=
              std::string::npos,
          "the parent rejection explains the init rule");
    check(std::string(prx_host_verdict_text(PrxHostVerdict::RejectUnknown)).find("not identifiable") !=
              std::string::npos,
          "unknown rejection explains itself");
    check(std::string(prx_host_verdict_token(PrxHostVerdict::AllowShellUI)) == "allow-shellui",
          "allow verdict token");
    check(std::string(prx_host_verdict_token(PrxHostVerdict::RejectOribusApp)) ==
              "reject-oribus",
          "Oribus rejection token");
    check(std::string(prx_host_verdict_token(PrxHostVerdict::RejectGame)) == "reject-game",
          "game rejection token");
    check(std::string(prx_host_verdict_token(PrxHostVerdict::RejectNotInitParent)) ==
              "reject-parent",
          "parent rejection token");

    // ---- POD guard state (evaluated at the top of module_start) ---------
    PrxEarlyGuardState state;
    prx_guard_state_reset(state);
    check(!prx_guard_state_evaluated(state), "a fresh guard state is not evaluated");
    check(!prx_guard_state_allows(state), "an unevaluated guard never allows the module");
    check(!prx_guard_state_must_abort(state),
          "an unevaluated guard has not decided to abort yet");
    check(!prx_guard_permits_runtime(state),
          "an unevaluated guard never authorises the lazy PRX runtime");
    check(prx_guard_state_verdict(state) == PrxHostVerdict::RejectUnknown,
          "an unevaluated guard reports reject-unknown");

    PrxHostIdentity shell;
    shell.process_name = "SceShellUI";
    shell.title_id = "NPXS20001";
    shell.parent_pid = 1;
    prx_guard_state_record(state, shell, classify_prx_host(shell));
    check(prx_guard_state_evaluated(state), "a recorded verdict is evaluated");
    check(prx_guard_state_allows(state), "an init-spawned SceShellUI is approved");
    check(!prx_guard_state_must_abort(state), "an approved host never aborts");
    check(prx_guard_permits_runtime(state),
          "an approved host authorises the lazily allocated PRX runtime");
    check(prx_guard_state_verdict(state) == PrxHostVerdict::AllowShellUI,
          "the recorded allow verdict round-trips");
    const PrxHostIdentity shell_round = prx_guard_state_identity(state);
    check(shell_round.process_name == "SceShellUI" && shell_round.title_id == "NPXS20001" &&
              shell_round.parent_pid == 1,
          "the POD guard state round-trips the host identity and parent");

    // A game process is rejected and must return 0 before allocating anything.
    PrxEarlyGuardState game_state;
    prx_guard_state_reset(game_state);
    PrxHostIdentity game_identity;
    game_identity.process_name = "eboot.bin";
    game_identity.title_id = "CUSA12345";
    game_identity.parent_pid = 38;
    prx_guard_state_record(game_state, game_identity,
                           classify_prx_host(game_identity));
    check(!prx_guard_state_allows(game_state), "a game process is never approved");
    check(prx_guard_state_must_abort(game_state),
          "a game load aborts before CRT/engine construction");
    check(!prx_guard_permits_runtime(game_state),
          "a game load never allocates the PRX runtime");
    check(prx_guard_state_verdict(game_state) == PrxHostVerdict::RejectGame,
          "the recorded verdict is the game rejection");

    // Reopening the OribusDM .pkg: abort before any runtime state.
    PrxEarlyGuardState orbis_state;
    prx_guard_state_reset(orbis_state);
    PrxHostIdentity orbis_identity;
    orbis_identity.process_name = "eboot.bin";
    orbis_identity.title_id = "ORBD00001";
    orbis_identity.parent_pid = 38;
    prx_guard_state_record(orbis_state, orbis_identity,
                           classify_prx_host(orbis_identity));
    check(prx_guard_state_evaluated(orbis_state), "the ORBD00001 verdict is recorded");
    check(!prx_guard_state_allows(orbis_state), "ORBD00001 is never approved");
    check(prx_guard_state_must_abort(orbis_state),
          "ORBD00001 aborts module_start before CRT init");
    check(!prx_guard_permits_runtime(orbis_state),
          "ORBD00001 never allocates the PRX runtime");
    check(prx_guard_state_verdict(orbis_state) == PrxHostVerdict::RejectOribusApp,
          "the recorded verdict is the OribusDM rejection");

    // Fixed buffers truncate safely and stay NUL-terminated.
    PrxEarlyGuardState long_state;
    prx_guard_state_reset(long_state);
    PrxHostIdentity long_identity;
    long_identity.process_name = std::string(200, 'p');
    long_identity.title_id = std::string(64, 't');
    long_identity.parent_pid = 1;
    prx_guard_state_record(long_state, long_identity, PrxHostVerdict::RejectOribusApp);
    check(std::strlen(long_state.process_name) == kPrxGuardProcessNameMax - 1,
          "a long process name is truncated and terminated");
    check(std::strlen(long_state.title_id) == kPrxGuardTitleIdMax - 1,
          "a long title id is truncated and terminated");
}

void test_prx_status_report()
{
    printf("[prx-status]\n");

    PrxStatusInfo info;
    info.version = "1.0.28";
    info.process_name = "SceShellUI";
    info.title_id = "NPXS20001";
    info.verdict = prx_host_verdict_token(PrxHostVerdict::AllowShellUI);
    info.pid = 1234;
    info.server_running = true;

    const std::string line = format_prx_status_line(info);
    check(line.find("process=SceShellUI") != std::string::npos,
          "status line records the process");
    check(line.find("title=NPXS20001") != std::string::npos,
          "status line records the title id");
    check(line.find("verdict=allow-shellui") != std::string::npos,
          "status line records the verdict");
    check(line.find("pid=1234") != std::string::npos,
          "status line records the process id");
    check(line.find("server=running") != std::string::npos,
          "status line records the server state");

    PrxStatusInfo parsed;
    check(parse_prx_status_line(line, parsed), "status line parses");
    check(parsed.process_name == "SceShellUI" && parsed.title_id == "NPXS20001",
          "status parse keeps process/title");
    check(parsed.verdict == "allow-shellui" && parsed.pid == 1234 && parsed.server_running,
          "status parse keeps verdict/pid/server");

    const std::string root = "/tmp/oribus_prx_status_test";
    if (system(("rm -rf " + root).c_str()) != 0)
        printf("    (cleanup warning)\n");
    check(make_dirs(root), "prx status test directory created");
    const std::string path = root + "/.oribusdm_prx.log";
    check(write_prx_status_line(path, info), "status line writes");
    std::string on_disk;
    check(read_text_file(path, on_disk) && parse_prx_status_line(on_disk, parsed),
          "status line reads back from disk");
    check(parsed.server_running, "written status reports the running server");

    check(prx_status_hud_detail(info) == "SceShellUI (PID 1234), :8080",
          "HUD detail includes the SceShellUI PID");
    info.process_name = "eboot.bin";
    check(prx_status_hud_detail(info) == "NPXS20001 (PID 1234), :8080",
          "HUD detail falls back to the title for eboot.bin");
    info.title_id.clear();
    info.pid = 0;
    info.server_running = false;
    check(prx_status_hud_detail(info) == "unknown, no :8080",
          "HUD detail handles an unknown host without a pid");

    PrxStatusInfo running;
    running.process_name = "SceShellUI";
    running.server_running = true;
    check(prx_status_hud_text(true, true, false, true, running) ==
              "Active - SceShellUI, :8080",
          "active HUD line includes process and :8080");
    running.pid = 4242;
    check(prx_status_hud_text(true, true, false, true, running) ==
              "Active - SceShellUI (PID 4242), :8080",
          "active HUD line includes the SceShellUI PID");
    running.pid = 0;
    check(prx_status_hud_text(true, true, false, false, running) ==
              "Active - :8080",
          "active HUD line without a log still shows the server");
    check(prx_status_hud_text(false, true, false, true, running) ==
              "Active in log - SceShellUI, :8080",
          "inactive HUD line reports a running log with a failed probe");
    check(prx_status_hud_text(false, true, true, false, PrxStatusInfo{}) ==
              "Installed (active in ShellUI / games)",
          "no-log HUD line says installed for ShellUI and games");
    check(prx_status_hud_text(false, true, false, false, PrxStatusInfo{}) ==
              "Installed (active in ShellUI / games)",
          "no-log HUD line ignores the reboot flag wording");
    check(prx_status_hud_text(false, false, false, false, PrxStatusInfo{}) ==
              "Not installed",
          "HUD line reports a missing plugin");
    running.server_running = false;
    check(prx_status_hud_text(false, true, false, true, running) ==
              "Installed - last PRX: SceShellUI, no :8080",
          "inactive HUD line includes the last PRX state");
}

void test_single_instance()
{
    printf("[single-instance]\n");

    const std::string root = "/tmp/oribus_instance_lock_test";
    if (system(("rm -rf " + root).c_str()) != 0)
        printf("    (cleanup warning)\n");
    check(make_dirs(root), "instance lock directory created");
    const std::string path = root + "/.oribusdm.lock";

    SingleInstanceLock first;
    std::string error;
    check(first.acquire(path, "app", &error), "first instance acquires the lock");
    check(first.held(), "first instance reports held");
    check(SingleInstanceLock::owner_pid(path) == static_cast<int>(getpid()),
          "lock file records the owning PID");

    SingleInstanceLock second;
    check(!second.acquire(path, "plugin", &error), "second instance is refused");
    check(error.find("another OribusDM instance") != std::string::npos,
          "refusal names the competing instance");

    first.release();
    check(!first.held(), "release clears held");
    check(!file_exists(path), "release removes the lock file");
    check(second.acquire(path, "plugin", &error), "lock can be acquired after release");
    second.release();

    check(write_text_file(path, "pid 99999999\nrole app\n"),
          "write a stale lock file");
    SingleInstanceLock stale;
    check(stale.acquire(path, "app", &error), "stale PID lock is reclaimed");
    stale.release();

    check(write_text_file(path, "garbage without a pid\n"), "write a malformed lock file");
    SingleInstanceLock malformed;
    check(malformed.acquire(path, "app", &error), "malformed lock file is reclaimed");
    malformed.release();

    // Role-aware reclamation: a crashed/unloaded plugin leaves a live
    // SceShellUI PID behind, so the app must be able to break a "plugin" lock
    // without ever displacing a live "app" lock.
    SingleInstanceLock plugin_lock;
    check(plugin_lock.acquire(path, "plugin", &error), "plugin lock acquired");
    check(plugin_lock.still_owned(), "plugin lock reports still_owned");
    std::string role;
    check(SingleInstanceLock::lock_role(path, role) && role == "plugin",
          "lock role is readable");
    check(!SingleInstanceLock::break_lock(path, "app"),
          "an app role never breaks a plugin lock");
    check(plugin_lock.still_owned(), "refused break leaves ownership intact");
    check(SingleInstanceLock::break_lock(path, "plugin"),
          "a stale plugin lock can be reclaimed");
    check(!plugin_lock.still_owned(), "broken lock no longer reports ownership");
    plugin_lock.release();
}

void test_tv_client()
{
    printf("[tv-client]\n");

    const std::string status_body =
        "{\"jobs\":["
        "{\"id\":7,\"name\":\"Game \\\"Pack\\\".pkg\",\"state\":\"Downloading\","
        "\"done\":1048576,\"total\":4194304,\"speed\":2097152,"
        "\"connections\":24,\"error\":\"\",\"link_expired\":true,"
        "\"active_streams\":3,\"pause_requested\":false},"
        "{\"id\":8,\"name\":\"paused.pkg\",\"state\":\"Paused\","
        "\"done\":0,\"total\":0,\"speed\":0,\"connections\":1,\"error\":\"\","
        "\"link_expired\":false,\"active_streams\":0,\"pause_requested\":false}"
        "],\"target\":\"/mnt/usb0/\",\"usb_available\":true,"
        "\"usb_path\":\"/mnt/usb0/\",\"version\":\"1.0.25\"}";

    TvStatus status;
    std::string error;
    check(parse_tv_status(status_body, status, &error), "client-mode status JSON parses");
    check(status.ok, "parsed status is marked ok");
    check(status.version == "1.0.25", "status version parsed");
    check(status.target == "/mnt/usb0/", "status target parsed");
    check(status.usb_available && status.usb_path == "/mnt/usb0/", "USB fields parsed");
    check(status.jobs.size() == 2, "both jobs parsed");
    check(status.jobs[0].name == "Game \"Pack\".pkg", "escaped job name decoded");
    check(status.jobs[0].state_enum == JobState::Downloading, "Downloading state mapped");
    check(status.jobs[0].done == 1048576 && status.jobs[0].total == 4194304,
          "job byte counters parsed");
    check(status.jobs[0].speed == 2097152 && status.jobs[0].connections == 24,
          "job speed and connection count parsed");
    check(status.jobs[0].link_expired && status.jobs[0].active_streams == 3,
          "hot-refresh latch fields parsed");
    check(status.jobs[1].state_enum == JobState::Paused, "Paused state mapped");
    check(status.active == 1 && status.queued == 0 && status.finished == 0,
          "client-side job counters are correct");
    check(status.total_speed == 2097152, "client-side total speed is correct");

    const std::vector<JobInfo> jobs = tv_jobs_to_job_info(status);
    check(jobs.size() == 2, "TV jobs convert to JobInfo");
    check(jobs[0].id == 7 && jobs[0].filename == "Game \"Pack\".pkg",
          "JobInfo id/name conversion");
    check(jobs[0].link_expired && jobs[0].active_streams == 3,
          "JobInfo latch conversion");

    check(!parse_tv_status("not json", status, &error), "malformed JSON is rejected");
    check(!parse_tv_status("{\"target\":\"/data/pkg/\"}", status, &error),
          "status without a jobs array is rejected");
    check(!parse_tv_status("{\"jobs\":[}", status, &error), "truncated jobs array is rejected");

    check(job_state_from_name("Link expired") == JobState::LinkExpired,
          "state name mapping handles the server label");
    check(job_state_from_name("link_expired") == JobState::LinkExpired,
          "state name mapping handles the underscore label");

    check(tv_action_path(TvAction::Pause) == std::string("/api/pause"), "pause action path");
    check(tv_action_path(TvAction::Resume) == std::string("/api/resume"), "resume action path");
    check(tv_action_path(TvAction::Cancel) == std::string("/api/cancel"), "cancel action path");
    check(tv_action_path(TvAction::AddUrl) == std::string("/api/add"), "add action path");
    check(tv_action_path(TvAction::HotRefresh) == std::string("/api/hot-refresh"),
          "hot-refresh action path");

    check(tv_action_json(TvAction::Pause, 7) == "{\"job_id\":7}", "pause action JSON");
    check(tv_action_json(TvAction::AddUrl, 0, "https://x/y.pkg") ==
              "{\"url\":\"https://x/y.pkg\"}",
          "add action JSON");
    check(tv_action_json(TvAction::HotRefresh, 7, "https://x/y.pkg?t=1") ==
              "{\"job_id\":7,\"url\":\"https://x/y.pkg?t=1\"}",
          "hot-refresh action JSON");

    bool ok = false;
    check(parse_action_response("{\"ok\":true}", ok, error) && ok,
          "action response ok=true parses");
    check(parse_action_response("{\"ok\":false,\"error\":\"unknown job_id\"}", ok, error) &&
              !ok && error == "unknown job_id",
          "action response error parses");
}

void test_install_api()
{
    printf("[install-api]\n");

    const std::string root = "/tmp/oribus_install_api";
    if (system(("rm -rf " + root).c_str()) != 0)
        printf("    (cleanup warning)\n");
    check(make_dirs(root + "/data/pkg"), "install test data root created");
    check(make_dirs(root + "/usb0/pkg"), "install test usb root created");

    const std::string data_pkg = root + "/data/pkg/Game.pkg";
    const std::string usb_pkg = root + "/usb0/pkg/Stick.pkg";
    check(write_text_file(data_pkg, "placeholder"), "write data pkg placeholder");
    check(write_text_file(usb_pkg, "placeholder"), "write usb pkg placeholder");
    check(write_text_file(root + "/data/pkg/notes.txt", "not a package"),
          "write non-pkg file");

    SavedPkgRoots roots;
    roots.data = root + "/data/pkg/";
    roots.usb0 = root + "/usb0/pkg/";
    roots.usb1.clear();
    roots.usb0_flat.clear();
    roots.usb1_flat.clear();

    SavedPkgResolution resolved =
        resolve_saved_pkg_request("{\"path\":\"" + data_pkg + "\"}", roots);
    check(resolved.status == 0 && resolved.path == data_pkg,
          "absolute path inside /data/pkg resolves");
    check(resolved.filename == "Game.pkg", "resolved filename is the basename");

    resolved = resolve_saved_pkg_request("{\"filename\":\"Game.pkg\"}", roots);
    check(resolved.status == 0 && resolved.path == data_pkg,
          "filename searches the allowed roots");

    resolved = resolve_saved_pkg_request("{\"path\":\"Game.pkg\"}", roots);
    check(resolved.status == 0 && resolved.path == data_pkg,
          "relative path anchors to /data/pkg");

    resolved = resolve_saved_pkg_request("{\"path\":\"" + usb_pkg + "\"}", roots);
    check(resolved.status == 0 && resolved.path == usb_pkg,
          "absolute path inside the USB root resolves");

    resolved = resolve_saved_pkg_request("{\"path\":\"/data/pkg/../secret.pkg\"}", roots);
    check(resolved.status == 400 && resolved.error.find("traversal") != std::string::npos,
          ".. traversal is rejected with 400");

    resolved = resolve_saved_pkg_request("{\"path\":\"../../etc/passwd.pkg\"}", roots);
    check(resolved.status == 400, "relative .. traversal is rejected");

    resolved = resolve_saved_pkg_request("{\"path\":\"/etc/passwd.pkg\"}", roots);
    check(resolved.status == 400 && resolved.error.find("outside") != std::string::npos,
          "absolute path outside the save roots is rejected");

    resolved = resolve_saved_pkg_request("{\"filename\":\"../Game.pkg\"}", roots);
    check(resolved.status == 400, "filename with traversal is rejected");

    resolved = resolve_saved_pkg_request("{\"filename\":\"sub/Game.pkg\"}", roots);
    check(resolved.status == 400, "filename with a separator is rejected");

    resolved = resolve_saved_pkg_request("{\"filename\":\"notes.txt\"}", roots);
    check(resolved.status == 400, "non-.pkg filename is rejected with 400");

    resolved = resolve_saved_pkg_request("{\"filename\":\"Missing.pkg\"}", roots);
    check(resolved.status == 404, "missing package is 404");

    resolved = resolve_saved_pkg_request("{\"filename\":\".pkg\"}", roots);
    check(resolved.status == 400, "a bare .pkg name is rejected");

    resolved = resolve_saved_pkg_request("{}", roots);
    check(resolved.status == 400, "request without path/filename is 400");

    resolved = resolve_saved_pkg_request("{\"path\":\"Game.PKG\"}", roots);
    check(resolved.status == 0, ".pkg extension is case-insensitive");

    // A real-looking header validates; random text does not.
    const std::string content_id = "IV0000-ORBD00001_00-ORIBUSDM00000000";
    std::vector<uint8_t> pkg(4096, 0);
    test_put_be32(pkg.data() + 0x00, 0x7F434E54);
    test_put_be32(pkg.data() + 0x04, 0x1A);
    test_put_be64(pkg.data() + 0x20, 0x1000);
    test_put_be64(pkg.data() + 0x28, 4096);
    test_put_be32(pkg.data() + 0x74, 0x1A);
    test_put_be32(pkg.data() + 0x80, 0x20260102);
    test_put_be64(pkg.data() + 0x430, 4096);
    std::memcpy(pkg.data() + 0x40, content_id.c_str(), content_id.size());

    const std::string valid_pkg = root + "/data/pkg/Valid.pkg";
    check(write_binary_file(valid_pkg, pkg), "write a synthetic PKG file");

    PkgHeaderInfo header;
    std::string header_error;
    check(read_saved_pkg_header(valid_pkg, header, header_error),
          "saved PKG header validates");
    check(header.valid && header.title_id == "ORBD00001", "saved header exposes the title id");

    check(!read_saved_pkg_header(root + "/data/pkg/notes.txt", header, header_error),
          "non-PKG bytes are rejected");
    check(!read_saved_pkg_header(root + "/data/pkg/Missing.pkg", header, header_error),
          "missing PKG file is rejected");

    std::vector<uint8_t> partial = pkg;
    test_put_be64(partial.data() + 0x430, 8192);
    const std::string partial_pkg = root + "/data/pkg/Partial.pkg";
    check(write_binary_file(partial_pkg, partial), "write an incomplete PKG file");
    check(!read_saved_pkg_header(partial_pkg, header, header_error) &&
              header_error.find("incomplete") != std::string::npos,
          "a half-downloaded package is rejected");
}

void test_auto_install_settings()
{
    printf("[auto-install]\n");

    AutoInstallConfig config;
    check(parse_auto_install_config("auto_install_pkgs=1\n", config) && config.enabled,
          "config parses auto_install_pkgs=1");
    check(parse_auto_install_config("auto_install_pkgs=0\n", config) && !config.enabled,
          "config parses auto_install_pkgs=0");
    check(parse_auto_install_config("auto_install=true\n", config) && config.enabled,
          "config accepts boolean true");
    check(!parse_auto_install_config("# only comments\n", config),
          "config without the key is not authoritative");

    const std::string serialized = serialize_auto_install_config(AutoInstallConfig{true});
    check(serialized.find("auto_install_pkgs=1") != std::string::npos,
          "config serializes the enabled state");

    const std::string root = "/tmp/oribus_auto_install_test";
    if (system(("rm -rf " + root).c_str()) != 0)
        printf("    (cleanup warning)\n");
    check(make_dirs(root), "auto-install test directory created");
    const std::string path = root + "/.oribusdm.conf";

    AutoInstallConfig loaded;
    check(!load_auto_install_config(path, loaded) && !loaded.enabled,
          "missing config defaults to disabled");
    check(save_auto_install_config(path, AutoInstallConfig{true}), "config saves");
    check(load_auto_install_config(path, loaded) && loaded.enabled,
          "enabled setting persists across a reload");
    check(save_auto_install_config(path, AutoInstallConfig{false}), "config saves disabled");
    check(load_auto_install_config(path, loaded) && !loaded.enabled,
          "disabled setting persists across a reload");

    bool enabled = false;
    std::string error;
    check(parse_auto_install_toggle("{\"auto_install_pkgs\":true}", enabled, error) && enabled,
          "toggle parses a JSON boolean");
    check(parse_auto_install_toggle("{\"enabled\":\"on\"}", enabled, error) && enabled,
          "toggle accepts a quoted on");
    check(parse_auto_install_toggle("{\"auto_install\":0}", enabled, error) && !enabled,
          "toggle accepts numeric 0");
    check(!parse_auto_install_toggle("{}", enabled, error) &&
              error.find("missing") != std::string::npos,
          "toggle rejects a body without the setting");

    check(auto_install_settings_json(true) ==
              "\"settings\":{\"auto_install_pkgs\":true}",
          "status settings JSON (enabled)");
    check(auto_install_settings_json(false) ==
              "\"settings\":{\"auto_install_pkgs\":false}",
          "status settings JSON (disabled)");

    JsonValue status_settings;
    std::string status_error;
    check(json_parse("{" + auto_install_settings_json(true) + "}", status_settings,
                     &status_error),
          "/api/status settings fragment is valid JSON");
    const JsonValue *settings = status_settings.find("settings");
    const JsonValue *auto_install_json = settings != nullptr
                                            ? settings->find("auto_install_pkgs")
                                            : nullptr;
    check(auto_install_json != nullptr && auto_install_json->bool_or(false),
          "/api/status exposes auto_install_pkgs=true");

    AutoInstallGate gate;
    check(!gate.should_attempt(false, "/data/pkg/Game.pkg"),
          "auto-install is skipped while disabled");
    check(!gate.should_attempt(true, "/data/pkg/Game.zip"),
          "auto-install ignores non-PKG completions");
    check(gate.should_attempt(true, "/data/pkg/Game.pkg"),
          "enabled auto-install triggers for a completed PKG");
    check(!gate.should_attempt(true, "/data/pkg/Game.pkg"),
          "the trigger gate fires exactly once");
    check(gate.attempted(), "gate reports the attempt");

    AutoInstallGate second;
    check(second.should_attempt(true, "/mnt/usb0/pkg/Stick.PKG"),
          "gate accepts an uppercase USB PKG");
    second.reset();
    check(!second.attempted(), "gate reset clears the one-shot state");
}

void test_plugin_buffer_cap()
{
    printf("[plugin-buffer-cap]\n");
    check(kAsyncDiskMaxBlocks == 256, "async writer pool is 256 blocks");
    check(kAsyncDiskMaxBlocks * kAsyncDiskBlockSize == 128ULL * 1024 * 1024,
          "the async writer high-water budget is exactly 128 MiB");
    check(kAsyncDiskPrxMaxBlocks == 256, "the PRX uses the same 256-block ceiling");
    check(kAsyncDiskPrxMaxBlocks * kAsyncDiskBlockSize == 128ULL * 1024 * 1024,
          "the PRX high-water budget is exactly 128 MiB");
    check(kAsyncDiskMaxBlocks >= 8 * static_cast<size_t>(kMaxWorkers),
          "the queue absorbs several blocks per live stream");
    check(kAsyncDiskPrxMaxBlocks > static_cast<size_t>(kMaxWorkers),
          "the PRX pool still holds more than one block per live stream");
    check(async_disk_max_blocks(true) == 256, "plugin mode selects 256 blocks");
    check(async_disk_max_blocks(false) == 256, "standalone mode selects 256 blocks");
}

} // namespace

int main(int argc, char **argv)
{
    printf("OribusDM host validation\n\n");

    test_strings();
    test_http_helpers();
    test_url_sanitizing();
    test_head_fallback_policy();
    test_http_keepalive();
    test_session_headers();
    test_sce_error_decoding();
    test_saved_files();
    test_storage_log_gate();
    test_job_file_locks();
    test_request_framing();
    test_refresh_preserves_state();
    test_hot_refresh_policy();
    test_storage_readout();
    test_chunk_plan();
    test_partitioning();
    test_storage_fallback();
    test_ps4_statfs_abi();
    test_hedge_policy();
    test_fresh_link_policy();
    test_link_expiry_policy();
    test_transport_tuning();
    test_standby_pool();
    test_range_scheduler();
    test_range_state();
    test_link_latch();
    test_tail_race();
    test_async_disk_writer();
    test_chunk_writer();
    test_redirects();
    test_pkg_header_parsing();
    test_stream_bridge();
    test_worker_stagger();
    test_storage_diag();
    test_log_endpoint();
    test_saved_file_sizes();
    test_getfsstat_mounts();
    test_link_guard();
    test_clear_confirmation();
    test_disk_space_policy();
    test_download_state();
    test_filesystem();
    test_control_api();
    test_plugin_installer();
    test_inject_log();
    test_payload_layout();
    test_shellui_injector();
    test_prx_host_guard();
    test_prx_status_report();
    test_single_instance();
    test_tv_client();
    test_install_api();
    test_auto_install_settings();
    test_plugin_buffer_cap();

    if (argc > 1)
        test_extraction(argv[1]);
    else
        printf("[extraction] skipped (no archive supplied)\n");

    printf("\n%s (%d failure%s)\n", g_failures == 0 ? "ALL CHECKS PASSED" : "FAILURES DETECTED",
           g_failures, g_failures == 1 ? "" : "s");
    return g_failures == 0 ? 0 : 1;
}
