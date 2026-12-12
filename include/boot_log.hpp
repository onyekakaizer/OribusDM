/* OribusDM - PS4 download manager
 * boot_log.hpp - earliest-possible boot tracing.
 *
 * This logger is intentionally independent from everything else: it is opened
 * on the very first line of main(), writes with plain stdio, and flushes after
 * every line. If the console hangs or the app is killed by CE-34878-0, the last
 * line in the file identifies the call that killed it.
 */
#ifndef ORIBUS_BOOT_LOG_HPP
#define ORIBUS_BOOT_LOG_HPP

#include <cstdint>
#include <string>

namespace oribus {

// Opens /data/OribusDM_boot.log (falling back to /data/pkg, then /tmp).
// Safe to call more than once.
void boot_log_open();
void boot_log_close();

// Free-form trace line, prefixed with a monotonic timestamp.
void boot_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

// Numbered step: logs "[n] what rc=0x........ ok/FAILED" and returns rc.
// Failed steps are remembered so the UI can display them.
int32_t boot_log_step(const char *what, int32_t rc);

// Log a step that has no return code (e.g. "video memory mapped").
void boot_log_note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

bool boot_log_had_failure();
std::string boot_log_failures();       // "sceNetInit (0x8002...); ..." or ""
const char *boot_log_path();           // path actually in use ("" if none)
std::string boot_log_tail(int lines);  // last N lines of the file

} // namespace oribus

#endif // ORIBUS_BOOT_LOG_HPP
