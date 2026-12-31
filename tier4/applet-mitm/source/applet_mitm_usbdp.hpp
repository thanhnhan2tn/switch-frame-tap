/*
 * Direct USB-C DisplayPort Alt Mode integration for Switch Frame Tap.
 *
 * When connection = dp-monitor (or any dp_* override is enabled in config.ini),
 * applet-mitm leaves usb:ds untouched (so USB-C can negotiate DFP/Host + DP
 * Alt Mode with a passive USB-C DP monitor such as a Dell UltraSharp), applies
 * live ARM64 patches to nvservices (0100000000000019) and usb
 * (0100000000000006), and optionally performs a one-shot diagnostic + code
 * dump of usb (0100000000000006) to SD for exact firmware analysis.
 */
#pragma once
#include <cstdint>

namespace ams::mitm::applet::usbdp {

    struct Config {
        bool dp_monitor            = false;
        bool force_dp_mode_c       = true;
        bool no_bw_downgrade       = true;
        bool no_lane_downgrade     = true;
        bool force_full_render_pass = false;
        bool diag_dump             = false;
    };

    /* True when this boot is running in Direct USB-C DP Monitor mode. */
    extern bool g_dp_monitor_armed;
    uint32_t MonitorStatusBits();

    /* Called once at boot from Main() after LoadArm(). Safe to call even when
     * dp_monitor is false (does nothing unless dp_monitor or diag_dump is set). */
    void RunAtBoot(const Config &cfg);

}
