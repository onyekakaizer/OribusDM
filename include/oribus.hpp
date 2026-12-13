/* OribusDM - PS4 download manager
 * oribus.hpp - shared utilities: string helpers, filesystem helpers, logging,
 *              storage queries and PS4 system notifications.
 */
#ifndef ORIBUS_ORIBUS_HPP
#define ORIBUS_ORIBUS_HPP

#include <cstdint>
#include <string>
#include <vector>

namespace oribus {

// ---------------------------------------------------------------------------
// Application metadata
// ---------------------------------------------------------------------------
constexpr const char *kAppName    = "OribusDM";
constexpr const char *kAppVersion = "1.0.33";
constexpr const char *kTitleId    = "ORBD00001";

// v1.0.25: the companion GoldHEN PRX is built from the same engine/web sources
// with -DORIBUS_PRX. It must not pull in the SDL2/VideoOut/Pad UI and it caps
// its disk-writer queues so a running game keeps memory headroom.
#if defined(ORIBUS_PRX)
constexpr bool kBackgroundPluginBuild = true;
#else
constexpr bool kBackgroundPluginBuild = false;
#endif

// Default destinations.
constexpr const char *kDataDir = "/data/pkg/";
constexpr const char *kUsbDir  = "/mnt/usb0/";
constexpr const char *kUsbDir2 = "/mnt/usb1/";   // second USB port, when present
constexpr const char *kLogPath = "/data/pkg/oribusdm.log";

// IDM engine tuning.
//
// kMaxConnections is the ceiling the range planner is allowed to use. v1.0.23
// raises the primary pool from 16 to 24 for sustained throughput on links that
// can fill more than 16 TCP flows. The HTTP pool is grown in http_client.cpp so
// the larger pool still cannot starve response headers or receive blocks.
constexpr int    kMaxConnections   = 24;
// 24 primary workers plus four hedged reserve slots (28 libSceHttp
// connections). Four reserves let several throttled CDN streams be replaced at
// the same time instead of queueing behind a two-slot hedge pool.
constexpr int    kReserveSlots     = 4;
constexpr int    kMaxWorkers       = kMaxConnections + kReserveSlots;
static_assert(kMaxWorkers == 28, "24 primary + 4 reserve hedge slots");
constexpr uint64_t kMinRangedSize  = 1 * 1024 * 1024;   // below 1 MiB: single stream

// TCP receive-window target. v1.0.32 lowers it to 512 KiB per connection: with
// 28 workers + 8 warm standbys the libSceHttp pool must stay inside its budget,
// and 512 KiB is still several bandwidth-delay products on a PSN-class link.
// libSceHttp owns the socket descriptor, so the exposed equivalent is
// sceHttpSetRecvBlockSize(); the raw-socket helper in ps4_modules.cpp applies
// the same value as SO_RCVBUF where a descriptor is available.
constexpr uint32_t kReceiveWindowBytes = 512u * 1024u;

// v1.0.32 raw speed telemetry: the reported speed is the bytes received in the
// last exactly-one-second window divided by 1.0 s. No EMA, no smoothing, and no
// dependence on the range scheduler's commit cadence (which is what used to
// produce 0 B/s ticks while a worker was bisecting or reconnecting).
constexpr uint32_t kSpeedWindowMs = 1000;

// Tight stall timeout applied to the libSceHttp template while a download is
// streaming. A CDN packet stall then surfaces in under a second and the standby
// rotation can replace the flow instead of waiting out the 60 s default.
constexpr uint32_t kStallRecvTimeoutUsec = 800u * 1000u;

// Both buffers are heap-allocated per worker (never on the thread stack):
//   read  - what one sceHttpReadData() call may return in one go
//   write - how much one worker coalesces before enqueueing an async block
// A 256 KiB receive buffer minimises userland/kernel syscall overhead at
// >20 MB/s, and exactly two reads fill the 512 KiB block. One dedicated writer
// thread sorts and merges those blocks into forward sequential extents: a PS4
// HDD seek costs milliseconds, so writing every 8-64 KiB socket fragment
// straight through is what made the sustained-floor dip.
constexpr uint32_t kReadBufferSize  = 256 * 1024;
constexpr uint32_t kWriteBufferSize = 512 * 1024;
static_assert(kReadBufferSize == 262144, "sceHttpReadData chunk is 256 KiB");
static_assert(kWriteBufferSize == 2 * kReadBufferSize,
              "two 256 KiB reads fill the 512 KiB write arena");

// ---------------------------------------------------------------------------
// String helpers
// ---------------------------------------------------------------------------
std::string to_lower(std::string value);
std::string trim(const std::string &value);
bool starts_with(const std::string &value, const std::string &prefix);
bool starts_with_ci(const std::string &value, const std::string &prefix);
bool ends_with_ci(const std::string &value, const std::string &suffix);
bool contains_ci(const std::string &value, const std::string &needle);
std::vector<std::string> split(const std::string &value, char separator);

// Escape a string for embedding inside a JSON document (quotes included).
std::string json_escape(const std::string &value);

// True when the URL is a syntactically usable http:// or https:// link.
bool is_http_url(const std::string &url);

// Extract a filename from a URL, percent-decoding and sanitising it.
std::string filename_from_url(const std::string &url, const std::string &fallback = "download.bin");

// Percent-decode (%XX) a string; '+' is left untouched.
std::string url_decode(const std::string &value);

// Make a string safe to use as a single path component.
std::string sanitize_filename(const std::string &name);

// Strip the query string / fragment from a URL.
std::string strip_url_query(const std::string &url);

// Last path component of a filesystem path.
std::string path_basename(const std::string &path);
std::string path_dirname(const std::string &path);
std::string path_join(const std::string &dir, const std::string &name);

// ---------------------------------------------------------------------------
// Formatting helpers
// ---------------------------------------------------------------------------
std::string format_bytes(uint64_t bytes);          // "1.4 GB"
std::string format_speed(double bytes_per_sec);    // "12.4 MB/s"
std::string format_eta(double seconds);            // "00:04:12" / "--:--"
std::string format_percent(double fraction);       // " 42.7%"

// ---------------------------------------------------------------------------
// Filesystem helpers
// ---------------------------------------------------------------------------
bool file_exists(const std::string &path);
bool dir_exists(const std::string &path);
bool make_dirs(const std::string &path);           // recursive mkdir -p
uint64_t file_size(const std::string &path);       // 0 when missing

// Free/total space of the filesystem that actually hosts `path`. Resolution
// walks up to the parent mount when the leaf is missing or reports zeros, so a
// not-yet-created /data/pkg still reports the real internal-storage numbers.
struct StorageInfo
{
    uint64_t free_bytes = 0;
    uint64_t total_bytes = 0;
    bool ok = false;
    std::string mount;   // path that answered (path, or one of its parents)
};

StorageInfo storage_info(const std::string &path);

// Latest one-line fstatfs/getfsstat probe result for /data/pkg. Shown by the
// web UI's /api/status so a refused mount is diagnosable without the log.
std::string storage_diag();

// First mounted USB stick ("/mnt/usb0/" or "/mnt/usb1/"), or "" when none is
// connected. Only the mountpoint directories are checked, so this is cheap
// enough for the per-frame console render.
std::string usb_mount_point();

uint64_t free_space(const std::string &path);      // 0 when unavailable
std::string human_free_space(const std::string &path);
std::string human_storage(const std::string &path); // "312.4 GB free of 1.8 TB"
bool remove_file(const std::string &path);
bool rename_file(const std::string &from, const std::string &to);

// Read a whole (small) text file. Returns false when it cannot be opened.
bool read_text_file(const std::string &path, std::string &out);
bool write_text_file(const std::string &path, const std::string &data);

// ---------------------------------------------------------------------------
// Logging - appended to /data/pkg/oribusdm.log when the volume is writable,
// always mirrored to stdout so it shows up in the remote-play debug console.
// ---------------------------------------------------------------------------
void log_init();
void log_shutdown();
void log_msg(const char *level, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
std::string log_tail(size_t max_lines);

#define ORIBUS_LOG_INFO(...)  ::oribus::log_msg("INFO", __VA_ARGS__)
#define ORIBUS_LOG_WARN(...)  ::oribus::log_msg("WARN", __VA_ARGS__)
#define ORIBUS_LOG_ERROR(...) ::oribus::log_msg("ERROR", __VA_ARGS__)

// ---------------------------------------------------------------------------
// PS4 system integration
// ---------------------------------------------------------------------------
// Retrieve the console LAN address ("" when offline).
std::string local_ip_address();

// Show a system toast notification. Safe to call from any thread.
void notify(const std::string &message);

// v1.0.25: the background plugin resolves
// sceSysUtilSendSystemNotificationWithText dynamically from libSceSysUtil.sprx
// and installs it here. When no handler is installed notify() keeps using the
// libkernel notification request (the standalone .pkg path).
using NotifyHandler = void (*)(const char *message);
void set_notify_handler(NotifyHandler handler);
NotifyHandler notify_handler();

// Monotonic milliseconds since process start.
uint64_t now_ms();

} // namespace oribus

#endif // ORIBUS_ORIBUS_HPP
