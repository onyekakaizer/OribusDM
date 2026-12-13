/* OribusDM - PS4 download manager
 * ps4_modules.cpp - optional system-library loading via libkernel.
 */
#include "ps4_modules.hpp"

#include "boot_log.hpp"
#include "oribus.hpp"

#include <cstdio>
#include <cstring>
#include <string>

#if !defined(ORIBUS_HOST_BUILD)
#include <orbis/Sysmodule.h>
#include <orbis/libkernel.h>
#endif

namespace oribus {

#if defined(ORIBUS_HOST_BUILD)

bool find_loaded_module(const std::string &, int32_t &handle, std::string *name,
                        std::string *error)
{
    handle = -1;
    if (name != nullptr)
        name->clear();
    if (error != nullptr)
        *error = "host build has no console modules";
    return false;
}

void *module_symbol(int32_t, const char *)
{
    return nullptr;
}

int32_t load_system_module(const char *const *, size_t, const std::string &,
                           uint32_t, std::string &resolved_name, std::string &error)
{
    resolved_name.clear();
    error = "host build has no console modules";
    return -1;
}

#else

namespace {

bool contains_ci_ascii(const std::string &haystack, const std::string &needle)
{
    if (needle.empty())
        return true;

    const std::string hay = to_lower(haystack);
    const std::string lower_needle = to_lower(needle);
    return hay.find(lower_needle) != std::string::npos;
}

} // namespace

bool find_loaded_module(const std::string &name_filter, int32_t &handle, std::string *name,
                        std::string *error)
{
    handle = -1;
    if (name != nullptr)
        name->clear();

    OrbisKernelModule modules[256];
    std::memset(modules, 0, sizeof(modules));

    size_t available = 0;
    const int32_t list_rc = sceKernelGetModuleList(modules, 256, &available);
    if (list_rc < 0)
    {
        if (error != nullptr)
            *error = "sceKernelGetModuleList failed";
        return false;
    }

    size_t count = available;
    if (count == 0 && list_rc > 0)
        count = static_cast<size_t>(list_rc);
    if (count > 256)
        count = 256;

    for (size_t i = 0; i < count; ++i)
    {
        OrbisKernelModuleInfo info;
        std::memset(&info, 0, sizeof(info));
        info.size = sizeof(info);

        if (sceKernelGetModuleInfo(modules[i], &info) != 0)
            continue;

        const std::string module_name(info.name);
        if (!contains_ci_ascii(module_name, name_filter))
            continue;

        handle = static_cast<int32_t>(modules[i]);
        if (name != nullptr)
            *name = module_name;
        return true;
    }

    if (error != nullptr)
        *error = "module not loaded";
    return false;
}

void *module_symbol(int32_t handle, const char *symbol)
{
    if (handle <= 0 || symbol == nullptr)
        return nullptr;

    void *address = nullptr;
    if (sceKernelDlsym(handle, symbol, &address) != 0)
        return nullptr;
    return address;
}

int32_t load_system_module(const char *const *paths, size_t path_count,
                           const std::string &name_filter, uint32_t internal_id,
                           std::string &resolved_name, std::string &error)
{
    resolved_name.clear();
    error.clear();

    for (size_t i = 0; i < path_count; ++i)
    {
        if (paths[i] == nullptr)
            continue;

        const uint32_t rc = sceKernelLoadStartModule(paths[i], 0, nullptr, 0, nullptr, nullptr);
        boot_log_note("sceKernelLoadStartModule(%s) rc=0x%08X", paths[i],
                      static_cast<unsigned>(rc));

        if (static_cast<int32_t>(rc) > 0)
        {
            resolved_name = paths[i];
            return static_cast<int32_t>(rc);
        }
    }

    if (internal_id != 0)
    {
        const uint32_t rc = sceSysmoduleLoadModuleInternal(
            static_cast<enum OrbisSysModuleInternal>(internal_id));
        boot_log_note("sceSysmoduleLoadModuleInternal(0x%08X) rc=0x%08X",
                      static_cast<unsigned>(internal_id), static_cast<unsigned>(rc));

        std::string module_name;
        std::string lookup_error;
        int32_t handle = -1;
        if (find_loaded_module(name_filter, handle, &module_name, &lookup_error))
        {
            resolved_name = module_name;
            return handle;
        }
        error = lookup_error;
    }

    if (error.empty())
        error = "module could not be loaded";
    return -1;
}

#endif // ORIBUS_HOST_BUILD

} // namespace oribus
