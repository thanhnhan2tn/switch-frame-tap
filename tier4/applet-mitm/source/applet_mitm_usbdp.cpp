#include "applet_mitm_usbdp.hpp"
#include "applet_mitm_usbdp_patterns.hpp"
#include "applet_mitm_log.hpp"
#include <stratosphere.hpp>
#include <switch.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>

namespace ams::mitm::applet::usbdp {

    constinit bool g_dp_monitor_armed = false;

    namespace {

        constexpr size_t ReadChunkSize = 0x1000;
        constexpr size_t OverlapSize   = 0x4F;
        alignas(0x10) constinit uint8_t g_scan_buf[ReadChunkSize + OverlapSize] = {};

        constexpr const char *CfgDir       = "sdmc:/config/switch-frame-tap";
        constexpr const char *CfgPath      = "sdmc:/config/switch-frame-tap/config.ini";
        constexpr const char *DiagLogPath  = "sdmc:/config/switch-frame-tap/usbdp-diag.log";
        constexpr const char *UsbDumpPath  = "sdmc:/config/switch-frame-tap/usb-code.bin";

        bool WriteAllFs(const char *path, const void *data, size_t size) {
            static_cast<void>(fs::CreateDirectory("sdmc:/config"));
            static_cast<void>(fs::CreateDirectory(CfgDir));
            static_cast<void>(fs::DeleteFile(path));
            if (R_FAILED(fs::CreateFile(path, static_cast<s64>(size)))) { return false; }
            fs::FileHandle f;
            if (R_FAILED(fs::OpenFile(std::addressof(f), path, fs::OpenMode_Write))) { return false; }
            const Result rc = fs::WriteFile(f, 0, data, size, fs::WriteOption::Flush);
            fs::CloseFile(f);
            return R_SUCCEEDED(rc);
        }

        bool RuleEnabled(PatchToggle t, const Config &cfg) {
            switch (t) {
                case PatchToggle::NoLaneDowngrade:     return cfg.no_lane_downgrade;
                case PatchToggle::NoBwDowngrade:       return cfg.no_bw_downgrade;
                case PatchToggle::ForceDpModeC:        return cfg.force_dp_mode_c;
                case PatchToggle::ForceFullRenderPass: return cfg.force_full_render_pass;
            }
            return false;
        }

        template<size_t N>
        bool ApplyRulesToProcess(uint64_t tid, const char *proc_name, uint32_t fw_ver,
                                 const Config &cfg, const PatchRule (&rules)[N],
                                 PatchResult (&results)[N], bool dump_code,
                                 uint64_t *out_code_base, uint64_t *out_code_size) {
            for (size_t r = 0; r < N; ++r) {
                if (!RuleEnabled(rules[r].toggle, cfg)) {
                    results[r] = PatchResult::Disabled;
                } else if (!VersionMatches(fw_ver, rules[r].min_fw, rules[r].max_fw)) {
                    results[r] = PatchResult::Skipped;
                } else {
                    results[r] = PatchResult::NotFound;
                }
            }

            u64 pids[0x80]{};
            s32 count = 0;
            const ::Result rc_list = ::svcGetProcessList(&count, pids, 0x80);
            if (R_FAILED(rc_list)) {
                LogLine("usbdp: svcGetProcessList failed rc=0x%x", rc_list);
                return false;
            }

            for (s32 i = 0; i < count; ++i) {
                Handle dbg = INVALID_HANDLE;
                DebugEventInfo ev{};
                if (R_FAILED(::svcDebugActiveProcess(&dbg, pids[i]))) { continue; }
                if (R_FAILED(::svcGetDebugEvent(&ev, dbg)) || ev.info.create_process.program_id != tid) {
                    ::svcCloseHandle(dbg);
                    continue;
                }

                /* Pre-compute total CodeStatic RX size so ams::fs::CreateFile allocates exact size. */
                u64 total_rx_size = 0;
                {
                    MemoryInfo mi{};
                    u32 pi = 0;
                    u64 addr = 0;
                    for (;;) {
                        if (R_FAILED(::svcQueryDebugProcessMemory(&mi, &pi, dbg, addr))) { break; }
                        addr = mi.addr + mi.size;
                        if (addr == 0) { break; }
                        if (mi.size != 0 && (mi.perm & Perm_Rx) == Perm_Rx && (mi.type & 0xFF) == MemType_CodeStatic) {
                            total_rx_size += mi.size;
                        }
                    }
                }

                fs::FileHandle dump_fh{};
                bool dump_open = false;
                if (dump_code && total_rx_size > 0) {
                    static_cast<void>(fs::CreateDirectory("sdmc:/config"));
                    static_cast<void>(fs::CreateDirectory(CfgDir));
                    static_cast<void>(fs::DeleteFile(UsbDumpPath));
                    if (R_SUCCEEDED(fs::CreateFile(UsbDumpPath, static_cast<s64>(total_rx_size))) &&
                        R_SUCCEEDED(fs::OpenFile(std::addressof(dump_fh), UsbDumpPath, fs::OpenMode_Write))) {
                        dump_open = true;
                    } else {
                        LogLine("usbdp: failed to create %s (size=0x%llx)", UsbDumpPath,
                                static_cast<unsigned long long>(total_rx_size));
                    }
                }

                MemoryInfo mi{};
                u32 pi = 0;
                u64 addr = 0;
                s64 dump_off = 0;

                for (;;) {
                    if (R_FAILED(::svcQueryDebugProcessMemory(&mi, &pi, dbg, addr))) { break; }
                    addr = mi.addr + mi.size;
                    if (addr == 0) { break; }

                    const bool is_code_rx = (mi.size != 0) &&
                                            ((mi.perm & Perm_Rx) == Perm_Rx) &&
                                            ((mi.type & 0xFF) == MemType_CodeStatic);
                    if (!is_code_rx) { continue; }

                    if (out_code_base != nullptr && *out_code_base == 0) { *out_code_base = mi.addr; }
                    if (out_code_size != nullptr) { *out_code_size += mi.size; }

                    std::memset(g_scan_buf, 0, sizeof(g_scan_buf));
                    for (u64 sz = 0; sz < mi.size; sz += (ReadChunkSize - OverlapSize)) {
                        const u64 actual = std::min<u64>(ReadChunkSize, mi.size - sz);
                        if (R_FAILED(::svcReadDebugProcessMemory(g_scan_buf + OverlapSize, dbg, mi.addr + sz, actual))) {
                            break;
                        }

                        if (dump_open) {
                            const u64 write_off = (sz == 0) ? 0 : OverlapSize;
                            const u64 write_len = (actual > write_off) ? (actual - write_off) : 0;
                            if (write_len > 0) {
                                static_cast<void>(fs::WriteFile(dump_fh, dump_off,
                                                                g_scan_buf + OverlapSize + write_off,
                                                                static_cast<size_t>(write_len),
                                                                fs::WriteOption::None));
                                dump_off += static_cast<s64>(write_len);
                            }
                        }

                        const size_t window_len = static_cast<size_t>(actual) + OverlapSize;
                        const u64 window_base   = (mi.addr + sz) - OverlapSize;

                        for (size_t r = 0; r < N; ++r) {
                            if (results[r] != PatchResult::NotFound) { continue; }
                            size_t rel_off = 0;
                            PatchData pd{ "0x00" };
                            const PatchResult m = MatchRuleInBuffer(rules[r], g_scan_buf, window_len, &rel_off, &pd);
                            if (m == PatchResult::PatchedBySft) {
                                const u64 target = window_base + rel_off;
                                if (R_SUCCEEDED(::svcWriteDebugProcessMemory(dbg, pd.data, target, pd.size))) {
                                    results[r] = PatchResult::PatchedBySft;
                                } else {
                                    results[r] = PatchResult::FailedWrite;
                                }
                            } else if (m == PatchResult::PatchedAlready) {
                                results[r] = PatchResult::PatchedAlready;
                            }
                        }

                        if (actual >= OverlapSize) {
                            std::memcpy(g_scan_buf, g_scan_buf + ReadChunkSize, OverlapSize);
                            std::memset(g_scan_buf + OverlapSize, 0, ReadChunkSize);
                        } else {
                            const u64 keep = std::min<u64>(OverlapSize, actual);
                            std::memcpy(g_scan_buf, g_scan_buf + ReadChunkSize + (actual - keep), static_cast<size_t>(keep));
                            std::memset(g_scan_buf + keep, 0, sizeof(g_scan_buf) - static_cast<size_t>(keep));
                        }
                    }
                }

                if (dump_open) {
                    static_cast<void>(fs::FlushFile(dump_fh));
                    fs::CloseFile(dump_fh);
                    LogLine("usbdp: dumped %s code (%lld bytes) to %s", proc_name,
                            static_cast<long long>(dump_off), UsbDumpPath);
                }

                ::svcCloseHandle(dbg);
                return true;
            }

            LogLine("usbdp: process %s (%016llx) not found (scanned %d pids)", proc_name,
                    static_cast<unsigned long long>(tid), count);
            return false;
        }

        const char *ChargerTypeStr(PsmChargerType t) {
            switch (t) {
                case PsmChargerType_Unconnected: return "Unconnected";
                case PsmChargerType_EnoughPower: return "EnoughPower (USB-PD / Dock-grade)";
                case PsmChargerType_LowPower:    return "LowPower (5V / non-PD)";
                case PsmChargerType_NotSupported:return "NotSupported";
                default:                         return "Unknown";
            }
        }

        bool AppendFs(const char *path, const void *data, size_t size) {
            fs::FileHandle f;
            if (R_FAILED(fs::OpenFile(std::addressof(f), path, fs::OpenMode_Write | fs::OpenMode_AllowAppend))) {
                return false;
            }
            s64 fsz = 0;
            if (R_FAILED(fs::GetFileSize(std::addressof(fsz), f))) {
                fs::CloseFile(f);
                return false;
            }
            const Result rc = fs::WriteFile(f, fsz, data, size, fs::WriteOption::Flush);
            fs::CloseFile(f);
            return R_SUCCEEDED(rc);
        }

        struct UsbPdStatus {
            u32 flags;
            u32 reserved04;
            u32 voltage_mv;
            u32 current_ma;
            u16 vid;
            u16 pid;
        };
        static_assert(sizeof(UsbPdStatus) == 0x14);

        bool QueryUsbPdStatus(UsbPdStatus *out, ::Result *out_rc) {
            Service mgr{};
            ::Result rc = ::smGetService(&mgr, "usb:pd");
            if (R_FAILED(rc)) {
                if (out_rc) { *out_rc = rc; }
                return false;
            }
            Service sess{};
            rc = serviceDispatch(&mgr, 0, .out_num_objects = 1, .out_objects = &sess);
            ::serviceClose(&mgr);
            if (R_FAILED(rc)) {
                if (out_rc) { *out_rc = rc; }
                return false;
            }
            std::memset(out, 0, sizeof(*out));
            rc = serviceDispatchOut(&sess, 2, *out);
            ::serviceClose(&sess);
            if (out_rc) { *out_rc = rc; }
            return R_SUCCEEDED(rc);
        }

        alignas(os::ThreadStackAlignment) constinit u8 g_pd_mon_stack[0x4000] = {};
        constinit os::ThreadType g_pd_mon_thread{};
        constinit bool g_pd_mon_started = false;

        void PdMonitorThread(void *) {
            int last_charger = -1;
            u32 last_flags = 0xFFFFFFFFu;
            ::Result last_pd_rc = 0xFFFFFFFFu;
            for (int sec = 0; sec < 180; sec += 2) {
                os::SleepThread(TimeSpan::FromSeconds(2));
                PsmChargerType chg = PsmChargerType_Unconnected;
                if (R_SUCCEEDED(::psmInitialize())) {
                    static_cast<void>(::psmGetChargerType(&chg));
                    ::psmExit();
                }
                UsbPdStatus st{};
                ::Result pd_rc = 0;
                const bool pd_ok = QueryUsbPdStatus(&st, &pd_rc);
                const bool changed = (static_cast<int>(chg) != last_charger) ||
                                     (pd_ok && st.flags != last_flags) ||
                                     (!pd_ok && pd_rc != last_pd_rc);
                if (changed) {
                    last_charger = static_cast<int>(chg);
                    if (pd_ok) { last_flags = st.flags; } else { last_pd_rc = pd_rc; }
                    char line[256];
                    const int len = std::snprintf(
                        line, sizeof(line),
                        "live[+%ds]: charger=%d pd_ok=%d pd_rc=0x%x flags=0x%08x (dp=%u dr=%u src=%u bit9=%u devtype=%u) %umV %umA vid=0x%04x pid=0x%04x\n",
                        sec + 2, static_cast<int>(chg), pd_ok ? 1 : 0, pd_rc,
                        st.flags,
                        (st.flags >> 8) & 1u,
                        (st.flags >> 2) & 3u,
                        (st.flags >> 4) & 1u,
                        (st.flags >> 9) & 1u,
                        (st.flags >> 17) & 0xFu,
                        st.voltage_mv, st.current_ma, st.vid, st.pid);
                    if (len > 0) {
                        static_cast<void>(AppendFs(DiagLogPath, line, static_cast<size_t>(len)));
                    }
                    LogLine("usbdp: %s", line);
                }
            }
        }

        void ClearDiagDumpInConfig() {
            fs::FileHandle rf{};
            if (R_FAILED(fs::OpenFile(std::addressof(rf), CfgPath, fs::OpenMode_Read))) { return; }
            s64 fsz = 0;
            if (R_FAILED(fs::GetFileSize(std::addressof(fsz), rf)) || fsz <= 0 || fsz > 16384) {
                fs::CloseFile(rf);
                return;
            }
            std::string s(static_cast<size_t>(fsz), '\0');
            size_t got = 0;
            const Result rrc = fs::ReadFile(std::addressof(got), rf, 0, s.data(), s.size());
            fs::CloseFile(rf);
            if (R_FAILED(rrc)) { return; }
            s.resize(got);

            const size_t pos = s.find("dp_diag_dump");
            if (pos == std::string::npos) { return; }
            size_t end = s.find('\n', pos);
            if (end == std::string::npos) { end = s.size(); }
            s.replace(pos, end - pos, "dp_diag_dump = 0");
            static_cast<void>(WriteAllFs(CfgPath, s.data(), s.size()));
        }

    } // namespace

    void RunAtBoot(const Config &cfg) {
        g_dp_monitor_armed = cfg.dp_monitor;
        if (!cfg.dp_monitor && !cfg.diag_dump) {
            return;
        }

        const u32 hv = ::hosversionGet();
        const uint32_t fw_ver = MakeHosVersion(HOSVER_MAJOR(hv), HOSVER_MINOR(hv), HOSVER_MICRO(hv));

        LogLine("usbdp: Direct USB-C DP module active (HOS %u.%u.%u, mode_c=%d no_bw=%d no_lane=%d full_rp=%d dump=%d)",
                HOSVER_MAJOR(hv), HOSVER_MINOR(hv), HOSVER_MICRO(hv),
                cfg.force_dp_mode_c ? 1 : 0, cfg.no_bw_downgrade ? 1 : 0,
                cfg.no_lane_downgrade ? 1 : 0, cfg.force_full_render_pass ? 1 : 0,
                cfg.diag_dump ? 1 : 0);

        PatchResult nv_res[std::size(kNvServicesRules)]{};
        PatchResult usb_res[std::size(kUsbRules)]{};

        uint64_t usb_code_base = 0;
        uint64_t usb_code_size = 0;

        const bool nv_ok  = ApplyRulesToProcess(TidNvServices, "nvservices", fw_ver, cfg,
                                                kNvServicesRules, nv_res, false, nullptr, nullptr);
        const bool usb_ok = ApplyRulesToProcess(TidUsb, "usb", fw_ver, cfg,
                                                kUsbRules, usb_res, cfg.diag_dump,
                                                &usb_code_base, &usb_code_size);

        PsmChargerType charger = PsmChargerType_Unconnected;
        u32 battery_pct = 0;
        bool psm_ok = false;
        if (R_SUCCEEDED(::psmInitialize())) {
            psm_ok = R_SUCCEEDED(::psmGetChargerType(&charger));
            static_cast<void>(::psmGetBatteryChargePercentage(&battery_pct));
            ::psmExit();
        }

        LogLine("usbdp: psm_ok=%d charger=%d (%s) batt=%u%% nv_ok=%d usb_ok=%d usb_base=0x%llx usb_size=0x%llx",
                psm_ok ? 1 : 0, static_cast<int>(charger), ChargerTypeStr(charger), battery_pct,
                nv_ok ? 1 : 0, usb_ok ? 1 : 0,
                static_cast<unsigned long long>(usb_code_base),
                static_cast<unsigned long long>(usb_code_size));

        std::string report;
        char line[256];
        auto append = [&](const char *s) { report.append(s); };
        append("[switch-frame-tap Direct USB-C DP Diagnostics]\n");
        std::snprintf(line, sizeof(line), "hos_version = %u.%u.%u\n", HOSVER_MAJOR(hv), HOSVER_MINOR(hv), HOSVER_MICRO(hv)); append(line);
        std::snprintf(line, sizeof(line), "dp_monitor = %d\n", cfg.dp_monitor ? 1 : 0); append(line);
        std::snprintf(line, sizeof(line), "psm_ok = %d\n", psm_ok ? 1 : 0); append(line);
        std::snprintf(line, sizeof(line), "charger_type = %d (%s)\n", static_cast<int>(charger), ChargerTypeStr(charger)); append(line);
        std::snprintf(line, sizeof(line), "battery_pct = %u%%\n", battery_pct); append(line);
        std::snprintf(line, sizeof(line), "nvservices_found = %d\n", nv_ok ? 1 : 0); append(line);
        for (size_t i = 0; i < std::size(kNvServicesRules); ++i) {
            std::snprintf(line, sizeof(line), "nvservices.%s = %s\n", kNvServicesRules[i].name, PatchResultStr(nv_res[i]));
            append(line);
            if (nv_res[i] != PatchResult::Skipped && nv_res[i] != PatchResult::Disabled) {
                LogLine("usbdp: nvservices.%s = %s", kNvServicesRules[i].name, PatchResultStr(nv_res[i]));
            }
        }
        std::snprintf(line, sizeof(line), "usb_found = %d\n", usb_ok ? 1 : 0); append(line);
        std::snprintf(line, sizeof(line), "usb_code_base = 0x%016llx\n", static_cast<unsigned long long>(usb_code_base)); append(line);
        std::snprintf(line, sizeof(line), "usb_code_size = 0x%llx\n", static_cast<unsigned long long>(usb_code_size)); append(line);
        for (size_t i = 0; i < std::size(kUsbRules); ++i) {
            std::snprintf(line, sizeof(line), "usb.%s = %s\n", kUsbRules[i].name, PatchResultStr(usb_res[i]));
            append(line);
            if (usb_res[i] != PatchResult::Skipped && usb_res[i] != PatchResult::Disabled) {
                LogLine("usbdp: usb.%s = %s", kUsbRules[i].name, PatchResultStr(usb_res[i]));
            }
        }

        const bool wrote_diag = WriteAllFs(DiagLogPath, report.data(), report.size());
        LogLine("usbdp: wrote %s (%zu B) ok=%d", DiagLogPath, report.size(), wrote_diag ? 1 : 0);

        if (cfg.diag_dump) {
            ClearDiagDumpInConfig();
        }

        if (cfg.dp_monitor && !g_pd_mon_started) {
            if (R_SUCCEEDED(os::CreateThread(std::addressof(g_pd_mon_thread), PdMonitorThread, nullptr,
                                             g_pd_mon_stack, sizeof(g_pd_mon_stack),
                                             os::DefaultThreadPriority))) {
                g_pd_mon_started = true;
                os::StartThread(std::addressof(g_pd_mon_thread));
            }
        }
    }

}
