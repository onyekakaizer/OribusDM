/* OribusDM - PS4 download manager
 * package_installer.hpp - direct PKG installation through BGFT.
 *
 * BGFT (the background file transfer service) is what ShellCore itself uses to
 * download and install a package. OribusDM registers the browser-fed loopback
 * URL with BGFT and starts the task: ShellCore then pulls the package through
 * our :8080 relay and promotes it into /user/app as a normal home-screen tile.
 * No second .pkg is ever written to /data/pkg.
 *
 * Every console entry point is resolved at runtime (see ps4_modules.hpp), so a
 * firmware without libSceBgft degrades into the /data/pkg save fallback instead
 * of failing to load the eboot. Host builds report "unavailable" and are safe
 * to compile for the unit-test suite.
 */
#ifndef ORIBUS_PACKAGE_INSTALLER_HPP
#define ORIBUS_PACKAGE_INSTALLER_HPP

#include <cstdint>
#include <string>

#include "pkg_header.hpp"
#include "stream_bridge.hpp"

namespace oribus {

class PackageInstaller
{
public:
    PackageInstaller();
    ~PackageInstaller();

    PackageInstaller(const PackageInstaller &) = delete;
    PackageInstaller &operator=(const PackageInstaller &) = delete;

    // Resolve and initialize libSceBgft + libSceAppInstUtil. Idempotent and
    // cheap after the first call. Returns false with `error` filled in.
    bool initialize(std::string &error);

    bool available() const;
    std::string unavailable_reason() const;

    // Register the stream URL and start the BGFT task. Returns false with an
    // error code/message when the firmware refuses (unsupported, no permission,
    // malformed package, ...). The caller then falls back to saving the file.
    bool register_and_start(const PkgHeaderInfo &pkg, const std::string &stream_url,
                            int32_t &task_id, std::string &error);

    // v1.0.26: register a package that already exists on the console (internal
    // HDD or USB). BGFT's StorageEx registrar takes the file path directly, so
    // there is no loopback relay and no second copy of the package.
    bool install_saved_pkg(const PkgHeaderInfo &pkg, const std::string &pkg_path,
                           int32_t &task_id, std::string &error);

    // Query live BGFT progress for a task (thread-safe).
    StreamProgressHint poll(int32_t task_id) const;

    // True when the application shows up in the console's install database.
    bool is_installed(const std::string &title_id) const;

    void shutdown();

private:
    struct Impl;
    Impl *impl_;
};

} // namespace oribus

#endif // ORIBUS_PACKAGE_INSTALLER_HPP
