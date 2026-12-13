/* OribusDM - PS4 download manager
 * boot_log.cpp - implementation of the earliest boot tracer.
 */
#include "boot_log.hpp"

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>

#include <sys/time.h>
#include <unistd.h>

namespace oribus {
namespace {

FILE *g_file = nullptr;
char g_path[256] = {0};
uint64_t g_start_ms = 0;
int g_step = 0;
bool g_had_failure = false;
std::string g_failures;

uint64_t boot_now_ms()
{
    struct timeval tv;
    gettimeofday(&tv, nullptr);
    return static_cast<uint64_t>(tv.tv_sec) * 1000ULL + static_cast<uint64_t>(tv.tv_usec) / 1000ULL;
}

const char *const kCandidates[] = {
#if defined(ORIBUS_PRX)
    // The background plugin and the .pkg app can be open at the same time; a
    // separate trace keeps the app's boot log from truncating the plugin's.
    "/data/OribusDM_plugin.log",
    "/data/pkg/OribusDM_plugin.log",
#endif
    "/data/OribusDM_boot.log",
    "/data/pkg/OribusDM_boot.log",
    "/tmp/OribusDM_boot.log",
    nullptr,
};

bool try_open(const char *path)
{
    FILE *file = fopen(path, "w");
    if (!file)
        return false;

    g_file = file;
    snprintf(g_path, sizeof(g_path), "%s", path);
    g_start_ms = boot_now_ms();
    return true;
}

} // namespace

void boot_log_open()
{
    if (g_file)
        return;

    for (int i = 0; kCandidates[i] != nullptr; ++i)
    {
        if (try_open(kCandidates[i]))
            break;
    }

    boot_log("==== OribusDM boot trace ====");
    boot_log("boot log path: %s", g_path[0] ? g_path : "<none>");
}

void boot_log_close()
{
    if (!g_file)
        return;

    boot_log("==== end of boot trace ====");
    fflush(g_file);
    fclose(g_file);
    g_file = nullptr;
}

void boot_log(const char *fmt, ...)
{
    char message[1024];
    va_list args;
    va_start(args, fmt);
    vsnprintf(message, sizeof(message), fmt, args);
    va_end(args);

    const uint64_t elapsed = g_start_ms == 0 ? 0 : boot_now_ms() - g_start_ms;

    if (g_file)
    {
        fprintf(g_file, "[t+%6llums] %s\n", static_cast<unsigned long long>(elapsed), message);
        fflush(g_file);
    }

    printf("[boot %6llums] %s\n", static_cast<unsigned long long>(elapsed), message);
    fflush(stdout);
}

int32_t boot_log_step(const char *what, int32_t rc)
{
    ++g_step;

    if (rc < 0)
    {
        char failure[256];
        snprintf(failure, sizeof(failure), "%s (0x%08X)", what, static_cast<unsigned>(rc));
        if (!g_failures.empty())
            g_failures += "; ";
        g_failures += failure;
        g_had_failure = true;

        boot_log("[%d] %s rc=0x%08X FAILED", g_step, what, static_cast<unsigned>(rc));
    }
    else
    {
        boot_log("[%d] %s rc=0x%08X ok", g_step, what, static_cast<unsigned>(rc));
    }

    return rc;
}

void boot_log_note(const char *fmt, ...)
{
    char message[1024];
    va_list args;
    va_start(args, fmt);
    vsnprintf(message, sizeof(message), fmt, args);
    va_end(args);

    ++g_step;
    boot_log("[%d] %s", g_step, message);
}

bool boot_log_had_failure()
{
    return g_had_failure;
}

std::string boot_log_failures()
{
    return g_failures;
}

const char *boot_log_path()
{
    return g_path;
}

std::string boot_log_tail(int lines)
{
    if (lines <= 0 || g_path[0] == '\0')
        return std::string();

    FILE *file = fopen(g_path, "r");
    if (!file)
        return std::string();

    std::vector<std::string> collected;
    char buffer[512];

    while (fgets(buffer, sizeof(buffer), file) != nullptr)
    {
        size_t length = strlen(buffer);
        while (length > 0 && (buffer[length - 1] == '\n' || buffer[length - 1] == '\r'))
            buffer[--length] = '\0';
        collected.emplace_back(buffer);
    }
    fclose(file);

    const size_t first = collected.size() > static_cast<size_t>(lines)
                             ? collected.size() - static_cast<size_t>(lines)
                             : 0;

    std::string out;
    for (size_t i = first; i < collected.size(); ++i)
    {
        out += collected[i];
        out += '\n';
    }
    return out;
}

} // namespace oribus
