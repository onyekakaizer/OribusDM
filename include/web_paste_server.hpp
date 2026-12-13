/* OribusDM - PS4 download manager
 * web_paste_server.hpp - companion "paste a link" web server.
 *
 * Runs a small, dependency-free POSIX socket HTTP server on the console. Open
 * http://<ps4-ip>:8080 from a PC or phone on the same network, paste one or
 * more direct URLs and they are queued on the console instantly.
 */
#ifndef ORIBUS_WEB_PASTE_SERVER_HPP
#define ORIBUS_WEB_PASTE_SERVER_HPP

#include <cstdint>
#include <memory>
#include <string>

namespace oribus {

class IdmEngine;

class WebPasteServer
{
public:
    WebPasteServer();
    ~WebPasteServer();

    WebPasteServer(const WebPasteServer &) = delete;
    WebPasteServer &operator=(const WebPasteServer &) = delete;

    // Bind and start serving. Returns false when the port is unavailable.
    bool start(uint16_t port, IdmEngine &engine);
    void stop();
    bool running() const;

    uint16_t port() const;
    std::string last_error() const;
    uint64_t accepted_count() const;

    // "http://<console-ip>:8080" (empty when the console has no address yet).
    std::string display_url() const;

private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

} // namespace oribus

#endif // ORIBUS_WEB_PASTE_SERVER_HPP
