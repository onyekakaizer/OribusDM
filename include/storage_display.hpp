/* OribusDM - PS4 download manager
 * storage_display.hpp - clean storage readout shared by the web UI and HUD.
 *
 * Retail firmware can refuse every internal free-space probe (sandboxed
 * fstatfs returns EPERM and getfsstat hides /user and /data). Showing
 * "Internal unavailable" or "0 B free" in that case is noise, not information:
 * the dashboard should simply name the destination and move on. When the USB
 * port is empty it must say "USB not connected" and never invent a number.
 *
 * Header-only and formatting-only so the host tests can pin the exact strings.
 */
#ifndef ORIBUS_STORAGE_DISPLAY_HPP
#define ORIBUS_STORAGE_DISPLAY_HPP

#include <string>

#include "oribus.hpp"

namespace oribus {

inline bool storage_metrics_usable(const StorageInfo &info)
{
    return info.ok && info.total_bytes > 0 && info.free_bytes <= info.total_bytes;
}

struct StorageReadout
{
    bool internal_ok = false;
    bool usb_ok = false;
    std::string internal_detail;   // "312.4 GB free of 1.8 TB" or "(/data/pkg)"
    std::string usb_detail;        // "12.2 GB free" or "not connected"
};

inline StorageReadout storage_readout(const StorageInfo &internal,
                                      const StorageInfo &usb,
                                      bool usb_available,
                                      const std::string &usb_mount = std::string())
{
    StorageReadout out;
    out.internal_ok = storage_metrics_usable(internal);

    if (out.internal_ok)
    {
        out.internal_detail = format_bytes(internal.free_bytes) + " free of " +
                              format_bytes(internal.total_bytes);
    }
    else
    {
        // Deliberately no "unavailable" and no "0 B free": just the destination.
        out.internal_detail = "(" +
                              (internal.mount.empty() ? std::string("/data/pkg")
                                                      : internal.mount) +
                              ")";
    }

    out.usb_ok = usb_available && storage_metrics_usable(usb);
    if (!usb_available)
    {
        out.usb_detail = "not connected";
    }
    else if (out.usb_ok)
    {
        out.usb_detail = format_bytes(usb.free_bytes) + " free";
    }
    else
    {
        // Mounted but its counters are hidden: name it without a fake number.
        out.usb_detail = "(" +
                         (usb.mount.empty()
                              ? (usb_mount.empty() ? std::string("/mnt/usb0") : usb_mount)
                              : usb.mount) +
                         ")";
    }

    return out;
}

// One-line console HUD string: "Internal (/data/pkg) - USB not connected".
inline std::string storage_summary_plain(const StorageInfo &internal,
                                         const StorageInfo &usb,
                                         bool usb_available,
                                         const std::string &usb_mount = std::string())
{
    const StorageReadout readout = storage_readout(internal, usb, usb_available, usb_mount);
    return "Internal " + readout.internal_detail + " - USB " + readout.usb_detail;
}

} // namespace oribus

#endif // ORIBUS_STORAGE_DISPLAY_HPP
