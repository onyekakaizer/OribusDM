/* OribusDM - PS4 download manager
 * thread_util.hpp - pthread-backed thread wrapper.
 *
 * std::thread on OpenOrbis uses whatever default stack the console's pthread
 * implementation hands out, and any exception escaping the thread entry point
 * reaches std::terminate. This wrapper:
 *   - requests a 2 MiB stack (PS4 defaults can be far smaller, and the TLS
 *     handshake inside libSceSsl needs the headroom),
 *   - fences the entry point with a catch-all so a worker can never terminate
 *     the process,
 *   - logs the thread name and exception text to the boot trace.
 */
#ifndef ORIBUS_THREAD_UTIL_HPP
#define ORIBUS_THREAD_UTIL_HPP

#include <cstddef>
#include <new>
#include <pthread.h>
#include <string>
#include <type_traits>
#include <utility>

namespace oribus {

// 2 MiB: libSceSsl's TLS handshake needs substantially more stack than the
// console's pthread default, and libc++ frames are not free either.
constexpr size_t kDefaultThreadStack = 2 * 1024 * 1024;

namespace detail {

struct ThreadTask
{
    std::string name;

    explicit ThreadTask(std::string thread_name) : name(std::move(thread_name)) {}
    virtual ~ThreadTask() = default;

    virtual void run() = 0;
};

void *thread_trampoline(void *argument);

} // namespace detail

class Thread
{
public:
    Thread() = default;
    ~Thread();

    Thread(const Thread &) = delete;
    Thread &operator=(const Thread &) = delete;

    Thread(Thread &&other) noexcept : handle_(other.handle_), joinable_(other.joinable_)
    {
        other.joinable_ = false;
    }

    Thread &operator=(Thread &&other) noexcept
    {
        if (this != &other)
        {
            if (joinable_)
                detach();

            handle_ = other.handle_;
            joinable_ = other.joinable_;
            other.joinable_ = false;
        }
        return *this;
    }

    template <typename Fn>
    bool start(const std::string &name, Fn &&fn, size_t stack_size = kDefaultThreadStack)
    {
        if (joinable_)
            return false;

        using Function = typename std::decay<Fn>::type;

        struct Task final : detail::ThreadTask
        {
            Function function;

            Task(std::string thread_name, Function fn)
                : detail::ThreadTask(std::move(thread_name)), function(std::move(fn))
            {
            }

            void run() override { function(); }
        };

        Task *task = new (std::nothrow) Task(name, std::forward<Fn>(fn));
        if (task == nullptr)
            return false;

        pthread_attr_t attributes;
        bool have_attributes = (pthread_attr_init(&attributes) == 0);

        if (have_attributes)
        {
            pthread_attr_setstacksize(&attributes, stack_size);
            pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_JOINABLE);
        }

        int rc = pthread_create(&handle_, have_attributes ? &attributes : nullptr,
                                &detail::thread_trampoline, task);

        if (have_attributes)
            pthread_attr_destroy(&attributes);

        if (rc != 0 && have_attributes)
        {
            // If the runtime rejects a custom stack size, fall back to defaults
            // rather than leaving the subsystem without a worker.
            rc = pthread_create(&handle_, nullptr, &detail::thread_trampoline, task);
        }

        if (rc != 0)
        {
            delete task;
            return false;
        }

        joinable_ = true;
        return true;
    }

    void join();
    void detach();
    bool joinable() const { return joinable_; }

private:
    pthread_t handle_{};
    bool joinable_ = false;
};

} // namespace oribus

#endif // ORIBUS_THREAD_UTIL_HPP
