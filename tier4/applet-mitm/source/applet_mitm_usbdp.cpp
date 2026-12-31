#include "applet_mitm_usbdp.hpp"
#include "applet_mitm_usbdp_patterns.hpp"
#include "applet_mitm_log.hpp"
#include "applet_mitm_sm.hpp"
#include <stratosphere.hpp>
#include <switch.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>

namespace ams::mitm::applet::usbdp {

    constinit bool g_dp_monitor_armed = false;

    using sft::dp::Stage;
    static constinit std::atomic<uint32_t> g_status_bits{0};
    uint32_t MonitorStatusBits() { return g_status_bits.load(std::memory_order_relaxed); }

    namespace {
        constexpr const char *DiagLogPath  = "sdmc:/config/switch-frame-tap/usbdp-diag.log";
        constexpr const char *PreviousLog = "sdmc:/config/switch-frame-tap/usbdp-diag.prev.log";
        bool RotateLog() {
            fs::DirectoryEntryType type{};
            if (R_FAILED(fs::GetEntryType(&type, DiagLogPath))) return true;
            static_cast<void>(fs::DeleteFile(PreviousLog));
            return R_SUCCEEDED(fs::RenameFile(DiagLogPath, PreviousLog));
        }


        constexpr size_t ReadChunkSize = 0x1000;
        constexpr size_t OverlapSize   = 0xDB;
        alignas(0x10) constinit uint8_t g_scan_buf[ReadChunkSize + OverlapSize] = {};

        constexpr const char *CfgDir       = "sdmc:/config/switch-frame-tap";
        constexpr const char *CfgPath      = "sdmc:/config/switch-frame-tap/config.ini";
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

        struct PendingPatch {
            u64 address = 0;
            PatchData replacement{ "0x" };
            PatchData original{ "0x" };
        };

        template<size_t N>
        void WritePatches(Handle dbg, const PatchRule (&rules)[N], PatchResult (&results)[N],
                          const PendingPatch (&pending)[N], bool require_complete, bool scan_ok) {
            if (require_complete) {
                for (size_t r = 0; r < N; ++r) {
                    scan_ok &= results[r] != PatchResult::Ambiguous &&
                               (results[r] != PatchResult::NotFound || pending[r].address != 0);
                }
                if (!scan_ok) {
                    for (size_t r = 0; r < N; ++r) {
                        if (results[r] == PatchResult::NotFound && pending[r].address != 0) {
                            results[r] = PatchResult::Aborted;
                        }
                    }
                    return;
                }
            }

            for (size_t r = 0; r < N; ++r) {
                if (results[r] != PatchResult::NotFound || pending[r].address == 0) { continue; }
                const auto &patch = pending[r];
                if (R_SUCCEEDED(::svcWriteDebugProcessMemory(dbg, patch.replacement.data,
                                                              patch.address, patch.replacement.size))) {
                    results[r] = PatchResult::PatchedBySft;
                    continue;
                }
                results[r] = PatchResult::FailedWrite;
                if (!require_complete) { continue; }

                /* Roll back the USB set in reverse order so dependent branches are removed first. */
                for (size_t undo = r + 1; undo > 0; --undo) {
                    const size_t index = undo - 1;
                    if (results[index] != PatchResult::PatchedBySft && index != r) { continue; }
                    const auto &saved = pending[index];
                    if (R_FAILED(::svcWriteDebugProcessMemory(dbg, saved.original.data,
                                                              saved.address, saved.original.size))) {
                        results[index] = PatchResult::FailedWrite;
                        LogLine("usbdp: rollback failed for %s", rules[index].name);
                    } else if (index != r) {
                        results[index] = PatchResult::Aborted;
                    }
                }
                for (size_t index = r + 1; index < N; ++index) {
                    if (results[index] == PatchResult::NotFound) { results[index] = PatchResult::Aborted; }
                }
                return;
            }
        }

        template<size_t N>
        bool ApplyRulesToProcess(uint64_t tid, const char *proc_name, uint32_t fw_ver,
                                 const Config &cfg, const PatchRule (&rules)[N],
                                 PatchResult (&results)[N], bool dump_code,
                                 uint64_t *out_code_base, uint64_t *out_code_size) {
            for (size_t r = 0; r < N; ++r) {
                if (!RuleEnabled(rules[r].toggle, fw_ver, cfg)) {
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
                if (dump_code) {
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
                u64 code_base = 0;
                s64 dump_off = 0;
                /* Boot-only, serialized. Keep rollback buffers off the 16 KiB stack. */
                static PendingPatch pending[N]{};
                for (auto &entry : pending) { entry = {}; }
                const bool require_complete = tid == TidUsb && fw_ver == Fw22_0_0;
                bool scan_ok = true;

                for (;;) {
                    if (R_FAILED(::svcQueryDebugProcessMemory(&mi, &pi, dbg, addr))) { scan_ok = false; break; }
                    addr = mi.addr + mi.size;
                    if (addr == 0) { break; }

                    const bool is_code_rx = (mi.size != 0) &&
                                            ((mi.perm & Perm_Rx) == Perm_Rx) &&
                                            ((mi.type & 0xFF) == MemType_CodeStatic);
                    if (!is_code_rx) { continue; }

                    if (code_base == 0) { code_base = mi.addr; }
                    if (out_code_base != nullptr && *out_code_base == 0) { *out_code_base = mi.addr; }
                    if (out_code_size != nullptr) { *out_code_size += mi.size; }

                    for (u64 offset = 0; offset < mi.size; offset += ReadChunkSize) {
                        const size_t actual = std::min<u64>(ReadChunkSize, mi.size - offset);
                        const size_t window = std::min<u64>(sizeof(g_scan_buf), mi.size - offset);
                        if (R_FAILED(::svcReadDebugProcessMemory(g_scan_buf, dbg, mi.addr + offset, window))) {
                            scan_ok = false;
                            break;
                        }

                        if (dump_open) {
                            static_cast<void>(fs::WriteFile(dump_fh, dump_off, g_scan_buf, actual,
                                                            fs::WriteOption::None));
                            dump_off += static_cast<s64>(actual);
                        }

                        for (size_t r = 0; r < N; ++r) {
                            if (results[r] != PatchResult::NotFound && results[r] != PatchResult::PatchedAlready) {
                                continue;
                            }
                            auto &target = pending[r];
                            if (!require_complete && target.address != 0) { continue; }
                            for (size_t start = 0; start < actual;) {
                                size_t relative_patch = 0;
                                PatchData bytes{ "0x" };
                                const auto match = MatchRuleInBuffer(rules[r], g_scan_buf + start,
                                                                     window - start, &relative_patch, &bytes);
                                if (match == PatchResult::NotFound) { break; }
                                const size_t patch_offset = start + relative_patch;
                                const auto signature_offset = static_cast<s64>(patch_offset) -
                                                              rules[r].inst_offset - rules[r].patch_offset;
                                if (signature_offset >= static_cast<s64>(actual)) { break; }
                                if (target.address != 0) {
                                    results[r] = PatchResult::Ambiguous;
                                    break;
                                }
                                const u64 address = mi.addr + offset + patch_offset;
                                const auto expected = rules[r].expected_text_offset;
                                if (expected != UINT32_MAX && address - code_base != expected) {
                                    results[r] = PatchResult::Ambiguous;
                                    break;
                                }
                                target.address = address;
                                target.replacement = bytes;
                                target.original.size = bytes.size;
                                std::memcpy(target.original.data, g_scan_buf + patch_offset, bytes.size);
                                results[r] = match == PatchResult::PatchedAlready ? match : PatchResult::NotFound;
                                if (!require_complete) { break; }
                                start = static_cast<size_t>(signature_offset) + sizeof(uint32_t);
                            }
                        }
                    }
                }

                WritePatches(dbg, rules, results, pending, require_complete, scan_ok);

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
            if (fsz < 0 || static_cast<u64>(fsz) + size > sft::dp::LogLimit) {
                fs::CloseFile(f);
                return RotateLog() && WriteAllFs(path, data, size);
            }
            const Result rc = fs::WriteFile(f, fsz, data, size, fs::WriteOption::Flush);
            fs::CloseFile(f);
            return R_SUCCEEDED(rc);
        }

        struct UsbPdStatus {
            u32 flags;
            u32 reserved04;
            u32 current_pdo;
            u32 current_rdo;
            u16 vid;
            u16 pid;
            bool operator==(const UsbPdStatus &) const = default;
        };
        static_assert(sizeof(UsbPdStatus) == 0x14);

        ::Result QueryUsbPdStatus(Service &mgr, UsbPdStatus *out, const char **stage) {
            Service sess{};
            *stage = "OpenSession";
            ::Result rc = serviceDispatch(&mgr, 0, .out_num_objects = 1, .out_objects = &sess);
            if (R_FAILED(rc)) { return rc; }
            *stage = "GetStatus";
            rc = serviceDispatchOut(&sess, 2, *out);
            ::serviceClose(&sess);
            return rc;
        }

        alignas(os::ThreadStackAlignment) constinit u8 g_pd_mon_stack[0x4000] = {};
        constinit os::ThreadType g_pd_mon_thread{};
        constinit bool g_pd_mon_started = false;

        static Stage g_patch_status = Stage::Unknown;
        void PdMonitorThread(void *) {
            PsmChargerType last_charger = PsmChargerType_Unconnected;
            UsbPdStatus last_status{};
            ::Result last_psm_rc = 0;
            ::Result last_power_rc = 0;
            u32 last_role = 0;
            bool last_otg = false;
            ::Result last_pd_rc = 0;
            ::Result last_omm_rc = 0;
            u8 last_mode = 0xff;
            const char *last_stage = "";
            const auto started = armGetSystemTick();
            u64 last_write = 0;
            unsigned delay = 1;
            sft::dp::Sampling sampling{};
            for (;;) {
                os::SleepThread(TimeSpan::FromSeconds(delay));
                PsmChargerType chg = PsmChargerType_Unconnected;
                Service mgr{};
                Service omm{};
                ::Result psm_rc = KERNELRESULT(InvalidHandle);
                ::Result pd_rc = KERNELRESULT(InvalidHandle);
                ::Result omm_rc = KERNELRESULT(InvalidHandle);
                const char *stage = "smInitialize";
                {
                    /* The startup routine releases its sm handle before our first sample. */
                    SmUse sm;
                    if (sm.ok()) {
                        psm_rc = ::psmInitialize();
                        stage = "GetService";
                        pd_rc = ::smGetService(&mgr, "usb:pd");
                        omm_rc = ::smGetService(&omm, "omm");
                    }
                }
                PsmBatteryChargeInfoFields power{};
                ::Result power_rc = psm_rc;
                if (R_SUCCEEDED(psm_rc)) {
                    psm_rc = ::psmGetChargerType(&chg);
                    // Observe PTM independently of the USB snapshot. A stale
                    // or unavailable reading must never drive port policy.
                    power_rc = ::psmGetBatteryChargeInfoFields(&power);
                    if (R_FAILED(power_rc)) power = {};
                    ::psmExit();
                }
                UsbPdStatus st{};
                if (R_SUCCEEDED(pd_rc)) {
                    pd_rc = QueryUsbPdStatus(mgr, &st, &stage);
                    ::serviceClose(&mgr);
                }
                u8 mode = 0xff;
                if (R_SUCCEEDED(omm_rc)) {
                    omm_rc = serviceDispatchOut(&omm, 0, mode); /* GetOperationMode */
                    ::serviceClose(&omm);
                }
                const bool pd_ok = R_SUCCEEDED(pd_rc);
                const auto observed = sft::dp::Observe(pd_ok, st.flags, R_SUCCEEDED(omm_rc), mode);
                g_status_bits.store(sft::dp::Pack(g_patch_status == Stage::Unknown ? observed : g_patch_status), std::memory_order_relaxed);
                const u64 sec = armTicksToNs(armGetSystemTick() - started) / 1000000000ULL;
                const bool changed = chg != last_charger || psm_rc != last_psm_rc ||
                    power_rc != last_power_rc || power.usb_power_role != last_role ||
                    power.otg_request != last_otg || pd_rc != last_pd_rc || omm_rc != last_omm_rc || mode != last_mode ||
                    std::strcmp(stage, last_stage) != 0 || st != last_status;
                delay = sampling.NextSeconds(changed);
                if (changed || sec - last_write >= 900) {
                    last_write = sec;
                    last_charger = chg;
                    last_status = st;
                    last_psm_rc = psm_rc;
                    last_power_rc = power_rc;
                    last_role = power.usb_power_role;
                    last_otg = power.otg_request;
                    last_pd_rc = pd_rc;
                    last_omm_rc = omm_rc;
                    last_mode = mode;
                    last_stage = stage;
                    char line[448];
                    const int len = std::snprintf(
                        line, sizeof(line),
                        "live[+%llus]: charger=%d psm_rc=0x%x pd_ok=%d pd_stage=%s pd_rc=0x%x flags=0x%08x "
                        "(connected=%u dp=%u dr=%u src=%u bit9=%u devtype=%u) pdo=0x%08x rdo=0x%08x vid=0x%04x pid=0x%04x omm_mode=%u omm_rc=0x%x ptm_rc=0x%x ptm_role=%u otg_request=%u stage=%s\n",
                        static_cast<unsigned long long>(sec), static_cast<int>(chg), psm_rc, pd_ok ? 1 : 0, stage, pd_rc,
                        st.flags,
                        st.flags & 1u,
                        (st.flags >> 8) & 1u,
                        (st.flags >> 2) & 3u,
                        (st.flags >> 4) & 1u,
                        (st.flags >> 9) & 1u,
                        (st.flags >> 17) & 0xFu,
                        st.current_pdo, st.current_rdo, st.vid, st.pid, static_cast<unsigned>(mode), omm_rc,
                        power_rc, power.usb_power_role, static_cast<unsigned>(power.otg_request),
                        sft::dp::Name(observed));
                    if (len > 0 && static_cast<size_t>(len) < sizeof(line)) {
                        static_cast<void>(AppendFs(DiagLogPath, line, static_cast<size_t>(len)));
                    }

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

        const bool allow_patches = cfg.dp_monitor && fw_ver <= Fw22_0_0;
        const bool nv_ok  = allow_patches && ApplyRulesToProcess(TidNvServices, "nvservices", fw_ver, cfg,
                                                kNvServicesRules, nv_res, false, nullptr, nullptr);
        const bool usb_ok = (allow_patches || cfg.diag_dump) && ApplyRulesToProcess(TidUsb, "usb", fw_ver, cfg,
                                                kUsbRules, usb_res, cfg.diag_dump,
                                                &usb_code_base, &usb_code_size);

        if (!allow_patches) {
            std::fill_n(nv_res, std::size(nv_res), PatchResult::Disabled);
            std::fill_n(usb_res, std::size(usb_res), PatchResult::Disabled);
        }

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
        if (cfg.dp_monitor && !allow_patches) {
            append("patch_policy = unsupported firmware, diagnostics only\n");
            LogLine("usbdp: newer firmware, skipping all display patches");
        }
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

        const bool wrote_diag = RotateLog() && WriteAllFs(DiagLogPath, report.data(), report.size());
        LogLine("usbdp: wrote %s (%zu B) ok=%d", DiagLogPath, report.size(), wrote_diag ? 1 : 0);

        if (cfg.diag_dump) {
            ClearDiagDumpInConfig();
        }

        if (cfg.dp_monitor && !g_pd_mon_started) {
            const auto complete = [](const auto &results) {
                for (auto result : results) {
                    if (result != PatchResult::Skipped && result != PatchResult::Disabled &&
                        result != PatchResult::PatchedAlready && result != PatchResult::PatchedBySft) return false;
                }
                return true;
            };
            if (!allow_patches || !usb_ok || !nv_ok || !complete(usb_res) || !complete(nv_res)) {
                g_patch_status = allow_patches ? Stage::PatchFailed : Stage::Unsupported;
                g_status_bits.store(sft::dp::Pack(g_patch_status));
            }
            if (R_SUCCEEDED(os::CreateThread(std::addressof(g_pd_mon_thread), PdMonitorThread, nullptr,
                                             g_pd_mon_stack, sizeof(g_pd_mon_stack),
                                             os::DefaultThreadPriority))) {
                g_pd_mon_started = true;
                os::StartThread(std::addressof(g_pd_mon_thread));
            } else {
                g_status_bits.store(sft::dp::Pack(Stage::MonitorFailed));
                LogLine("usbdp: status monitor thread unavailable");
            }
        }
    }

}
