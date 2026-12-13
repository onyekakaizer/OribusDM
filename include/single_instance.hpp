/* OribusDM - PS4 download manager
 * single_instance.hpp - PID-file arbitration for the background .prx and the
 *                       standalone .pkg application.
 *
 * Both processes use the same /data/pkg directory, the same .state sidecars and
 * the same :8080 listener. Whoever starts second must stand down instead of
 * corrupting a live download. The lock is a plain O_EXCL PID file (fcntl locks
 * are process-scoped on the console and would not arbitrate two objects in the
 * same process, which the host tests need to exercise):
 *
 *   pid 1234
 *   role plugin
 *
 * A lock whose PID no longer exists is treated as stale and reclaimed, so a
 * killed process can never wedge the next boot.
 */
#ifndef ORIBUS_SINGLE_INSTANCE_HPP
#define ORIBUS_SINGLE_INSTANCE_HPP

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

namespace oribus {

constexpr const char *kInstanceLockPath = "/data/pkg/.oribusdm.lock";

inline bool instance_lock_parse_pid(const std::string &content, int &pid)
{
    const size_t pos = content.find("pid");
    if (pos == std::string::npos)
        return false;

    size_t cursor = pos + 3;
    while (cursor < content.size() &&
           (content[cursor] == ' ' || content[cursor] == '\t' || content[cursor] == ':'))
    {
        ++cursor;
    }

    if (cursor >= content.size() || content[cursor] < '0' || content[cursor] > '9')
        return false;

    long value = 0;
    while (cursor < content.size() && content[cursor] >= '0' && content[cursor] <= '9')
    {
        value = value * 10 + (content[cursor] - '0');
        ++cursor;
        if (value > 0x7fffffffL)
            return false;
    }

    if (value <= 0)
        return false;

    pid = static_cast<int>(value);
    return true;
}

inline bool instance_lock_process_alive(int pid)
{
    if (pid <= 0)
        return false;

    if (kill(static_cast<pid_t>(pid), 0) == 0)
        return true;

    // EPERM still means the PID exists, just that it belongs to another user.
    return errno == EPERM;
}

class SingleInstanceLock
{
public:
    SingleInstanceLock() = default;

    ~SingleInstanceLock()
    {
        release();
    }

    SingleInstanceLock(const SingleInstanceLock &) = delete;
    SingleInstanceLock &operator=(const SingleInstanceLock &) = delete;

    bool acquire(const std::string &path, const std::string &role = "app",
                 std::string *error = nullptr)
    {
        release();
        path_ = path;
        role_ = role;

        for (int attempt = 0; attempt < 3; ++attempt)
        {
            const int fd = open(path.c_str(), O_CREAT | O_EXCL | O_RDWR, 0644);
            if (fd >= 0)
            {
                const std::string content = "pid " + std::to_string(static_cast<long>(getpid())) +
                                            "\nrole " + role + "\n";
                const ssize_t written = write(fd, content.data(), content.size());

                if (written != static_cast<ssize_t>(content.size()))
                {
                    close(fd);
                    unlink(path.c_str());
                    if (error != nullptr)
                        *error = "could not write the instance lock";
                    path_.clear();
                    return false;
                }

                fd_ = fd;
                held_ = true;
                return true;
            }

            if (errno != EEXIST)
            {
                if (error != nullptr)
                    *error = std::string("could not create the instance lock (errno ") +
                             std::to_string(errno) + ")";
                path_.clear();
                return false;
            }

            std::string existing;
            if (!read_lock_file(path, existing))
            {
                // The owner is between create() and write(): give it a moment
                // rather than declaring the file stale immediately.
                usleep(20 * 1000);
                if (read_lock_file(path, existing))
                    continue;
            }

            int owner = 0;
            const bool parsing = instance_lock_parse_pid(existing, owner);
            if (parsing && owner == static_cast<int>(getpid()))
            {
                if (error != nullptr)
                    *error = "another OribusDM instance is running (pid " +
                             std::to_string(owner) + ")";
                path_.clear();
                return false;
            }

            if (parsing && instance_lock_process_alive(owner))
            {
                if (error != nullptr)
                    *error = "another OribusDM instance is running (pid " +
                             std::to_string(owner) + ")";
                path_.clear();
                return false;
            }

            // Missing/garbage content or a dead PID: reclaim the stale lock.
            unlink(path.c_str());
        }

        if (error != nullptr)
            *error = "instance lock could not be acquired";
        path_.clear();
        return false;
    }

    void release()
    {
        if (!held_)
        {
            path_.clear();
            return;
        }

        std::string content;
        if (read_lock_file(path_, content))
        {
            int owner = 0;
            if (instance_lock_parse_pid(content, owner) &&
                owner == static_cast<int>(getpid()))
            {
                unlink(path_.c_str());
            }
        }

        if (fd_ >= 0)
        {
            close(fd_);
            fd_ = -1;
        }

        held_ = false;
        path_.clear();
    }

    bool held() const { return held_; }
    const std::string &path() const { return path_; }

    // True while the lock file still contains our PID and role. A PRX living in
    // SceShellUI cannot rely on PID death alone: ShellCore stays alive after an
    // unload, so it re-checks ownership after binding its listener.
    bool still_owned() const
    {
        if (!held_)
            return false;

        std::string content;
        if (!read_lock_file(path_, content))
            return false;

        int owner = 0;
        if (!instance_lock_parse_pid(content, owner) ||
            owner != static_cast<int>(getpid()))
        {
            return false;
        }

        std::string role;
        return instance_lock_parse_role(content, role) && role == role_;
    }

    // Read the recorded role ("app" / "plugin") from a lock file.
    static bool lock_role(const std::string &path, std::string &role)
    {
        std::string content;
        if (!read_lock_file(path, content))
            return false;
        return instance_lock_parse_role(content, role);
    }

    // Remove a lock left behind by a plugin that is no longer answering. Only a
    // matching expected role is broken, so a live standalone app is never
    // displaced by the plugin-detection path.
    static bool break_lock(const std::string &path, const std::string &expected_role)
    {
        std::string role;
        if (!lock_role(path, role) || role != expected_role)
            return false;
        return unlink(path.c_str()) == 0;
    }

    // The live owner of a lock file, or 0 when the file is absent/stale.
    static int owner_pid(const std::string &path)
    {
        std::string content;
        if (!read_lock_file(path, content))
            return 0;

        int pid = 0;
        if (!instance_lock_parse_pid(content, pid))
            return 0;

        return instance_lock_process_alive(pid) ? pid : 0;
    }

private:
    static bool instance_lock_parse_role(const std::string &content, std::string &role)
    {
        const size_t pos = content.find("role");
        if (pos == std::string::npos)
            return false;

        size_t cursor = pos + 4;
        while (cursor < content.size() &&
               (content[cursor] == ' ' || content[cursor] == '\t' || content[cursor] == ':'))
        {
            ++cursor;
        }

        const size_t end = content.find('\n', cursor);
        role = content.substr(cursor, end == std::string::npos ? std::string::npos
                                                               : end - cursor);
        role = role.substr(0, role.find('\r'));
        return !role.empty();
    }

    static bool read_lock_file(const std::string &path, std::string &content)
    {
        FILE *file = fopen(path.c_str(), "rb");
        if (file == nullptr)
            return false;

        content.clear();
        char buffer[256];
        size_t read_bytes = 0;
        while ((read_bytes = fread(buffer, 1, sizeof(buffer), file)) > 0)
            content.append(buffer, read_bytes);
        fclose(file);
        return true;
    }

    std::string path_;
    std::string role_;
    int fd_ = -1;
    bool held_ = false;
};

} // namespace oribus

#endif // ORIBUS_SINGLE_INSTANCE_HPP
