/* OribusDM - PS4 download manager
 * storage_log_gate.hpp - de-duplicate repetitive storage diagnostics.
 *
 * /api/status asks for the free-space readout several times a second, and the
 * firmware sometimes has no internal free-space export. Logging the same
 * "primary provider miss for /data/pkg/…" line on every poll fills
 * oribusdm.log with identical entries and hides the lines that matter.
 *
 * The gate remembers the last (path, detail) pair and lets the caller log it
 * once: on startup, and again only when the storage path or the firmware's
 * reason changes.
 */
#ifndef ORIBUS_STORAGE_LOG_GATE_HPP
#define ORIBUS_STORAGE_LOG_GATE_HPP

#include <string>

namespace oribus {

class StorageMissLogGate
{
public:
    // True for the first occurrence of a (path, detail) pair, and after either
    // component changes. Repeated identical calls return false.
    bool should_log(const std::string &path, const std::string &detail)
    {
        const std::string key = path + "\n" + detail;
        if (key == last_key_)
            return false;
        last_key_ = key;
        return true;
    }

    void reset() { last_key_.clear(); }

    const std::string &last_key() const { return last_key_; }

private:
    std::string last_key_;
};

} // namespace oribus

#endif // ORIBUS_STORAGE_LOG_GATE_HPP
