/* OribusDM - PS4 download manager
 * thread_util.cpp - thread entry trampoline with an exception firewall.
 */
#include "thread_util.hpp"

#include "boot_log.hpp"

#include <cstdio>
#include <exception>
#include <typeinfo>

namespace oribus {
namespace detail {

void *thread_trampoline(void *argument)
{
    ThreadTask *task = static_cast<ThreadTask *>(argument);
    if (task == nullptr)
        return nullptr;

    try
    {
        task->run();
    }
    catch (const std::exception &error)
    {
        boot_log("[!] thread '%s' threw %s: %s", task->name.c_str(), typeid(error).name(), error.what());
    }
    catch (...)
    {
        boot_log("[!] thread '%s' threw an unknown exception", task->name.c_str());
    }

    delete task;
    return nullptr;
}

} // namespace detail

Thread::~Thread()
{
    // Never leave a joinable handle behind: destroying one is a terminate
    // trigger in both std::thread and careless pthread code.
    if (joinable_)
        detach();
}

void Thread::join()
{
    if (!joinable_)
        return;

    pthread_join(handle_, nullptr);
    joinable_ = false;
}

void Thread::detach()
{
    if (!joinable_)
        return;

    pthread_detach(handle_);
    joinable_ = false;
}

} // namespace oribus
