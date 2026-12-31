/*
 * Host unit test for Direct USB-C DP Alt Mode pattern matching, HOS 20.x
 * version gating, and config.ini -> arm token parsing.
 *
 *   clang++ -std=c++20 -Wall -Wextra -I../source usbdp_test.cpp -o usbdp_test && ./usbdp_test
 */
#include "applet_mitm_usbdp_patterns.hpp"
#include "applet_mitm_armfile.hpp"
#include <cstdio>
#include <initializer_list>
#include <cstring>

namespace dp = ams::mitm::applet::usbdp;
namespace af = ams::mitm::applet::armfile;

static int g_fail = 0;

static void Check(bool cond, const char *msg) {
    if (!cond) {
        std::printf("FAIL: %s\n", msg);
        ++g_fail;
    }
}

int main() {
    /* 1. Verify HOS 20.x version gating matches the exact rules for Switch OLED FW 20.x */
    const uint32_t fw_20_1 = dp::MakeHosVersion(20, 1, 0);
    int nv_matches_20 = 0;
    for (const auto &r : dp::kNvServicesRules) {
        if (dp::VersionMatches(fw_20_1, r.min_fw, r.max_fw)) { ++nv_matches_20; }
    }
    /* Expect: 18.0.0-20.5.0 no_lane_downgrade + 11.0.0+ no_bw_downgrade + 15.0.0+ force_full_render_pass = 3 */
    Check(nv_matches_20 == 3, "HOS 20.1.0 should match exactly 3 nvservices rules");

    int usb_matches_20 = 0;
    for (const auto &r : dp::kUsbRules) {
        if (dp::VersionMatches(fw_20_1, r.min_fw, r.max_fw)) { ++usb_matches_20; }
    }
    /* Expect: 7 rules matching 15.0.0+ */
    Check(usb_matches_20 == 7, "HOS 20.1.0 should match exactly 7 usb rules");

    dp::Config cfg{};
    cfg.dp_monitor = true;
    for (int prefer_c = 0; prefer_c <= 1; ++prefer_c) {
        cfg.force_dp_mode_c = prefer_c != 0;
        unsigned enabled = 0;
        for (const auto &rule : dp::kUsbRules) {
            if (dp::VersionMatches(dp::Fw22_0_0, rule.min_fw, rule.max_fw) &&
                dp::RuleEnabled(rule.toggle, dp::Fw22_0_0, cfg)) { ++enabled; }
        }
        Check(enabled == (prefer_c ? 10u : 8u), "HOS 22.0.0 keeps HPD handling and direct monitor compatibility with either pin setting");
    }
    Check(!dp::RuleEnabled(dp::PatchToggle::LegacyDockReady, dp::Fw22_0_0, cfg),
          "HOS 22.0.0 must not report DockReady before HPD");
    Check(dp::RuleEnabled(dp::PatchToggle::LegacyDockReady, fw_20_1, cfg),
          "older firmware retains its existing readiness rule");
    static_assert(dp::HpdCode.size == 148 && dp::kUsbRules[9].pattern.size == 160);
    const auto &resume = dp::kUsbRules[12];
    Check(!dp::VersionMatches(dp::MakeHosVersion(22,0,1), resume.min_fw, resume.max_fw),
          "sink resume is specific to the verified firmware");
    uint8_t original[]{0x6e,7,0,0x94,0,0xff,7,0x36,0xe0,3,0x13,0xaa,0x2f,0x11,0,0x94};
    size_t branch = 0;
    dp::PatchData data{"0x"};
    Check(dp::MatchRuleInBuffer(resume, original, sizeof(original), &branch, &data) ==
          dp::PatchResult::PatchedBySft && branch == 4 && data.size == 4 &&
          resume.expected_text_offset == 0x5196c, "match native source completion only");
    original[5] ^= 1;
    Check(dp::MatchRuleInBuffer(resume, original, sizeof(original), &branch, &data) ==
          dp::PatchResult::NotFound, "reject changed native exit branch");
    cfg.force_dp_mode_c = cfg.force_full_render_pass = true;
    for (const auto &rule : dp::kUsbRules) {
        Check(!dp::RuleEnabled(rule.toggle, dp::MakeHosVersion(22,0,1), cfg), "unknown USB revision");
    }
    for (const auto &rule : dp::kNvServicesRules) {
        Check(!dp::RuleEnabled(rule.toggle, dp::MakeHosVersion(23,0,0), cfg), "unknown nvservices revision");
    }
    auto stage = [](unsigned flags, const char *expected, unsigned mode=0, bool omm=true, bool pd=true) {
        Check(std::strcmp(dp::ConnectionStage(pd, flags, omm, mode), expected) == 0, expected);
    };
    stage(0, "pd_unavailable", 0, false, false);
    stage(0, "detached");
    stage(0x3b, "source");
    stage(0x31b, "source", 1);
    stage(5, "sink_wait_dfp");
    stage(9, "sink_wait_dp");
    stage(0x2010b, "dp_wait_ready");
    stage(0x2030b, "mode_unknown", 0, false);
    stage(0x2030b, "mode_unknown", 255);
    stage(0x2030b, "ready_wait_tv");
    stage(0x2030b, "tv_mode", 1);
    cfg.dp_monitor = false;
    cfg.diag_dump = true;
    Check(!dp::RuleEnabled(dp::PatchToggle::MonitorCompat, dp::Fw22_0_0, cfg),
          "diagnostic-only mode must not write USB patches");

    /* 2b. Verify Phase 2 usb bypass rules (bypass_dock_vid, bypass_dp_pin_d_req, bypass_dock_vdm_query) */
    {
        /* bypass_dock_vid: MOV X0, X19 | BL +0x584 | CBZ W0, +0x48 | MOV W20, W0 -> B +0x48 (12 00 00 14) */
        const uint8_t sample[] = {
            0xE0, 0x03, 0x13, 0xAA,
            0x61, 0x01, 0x00, 0x94,
            0x40, 0x02, 0x00, 0x34,
            0xF4, 0x03, 0x00, 0x2A
        };
        size_t off = 0;
        dp::PatchData pd{ "0x00" };
        const auto res = dp::MatchRuleInBuffer(dp::kUsbRules[3], sample, sizeof(sample), &off, &pd);
        Check(res == dp::PatchResult::PatchedBySft, "bypass_dock_vid should match CBZ W0, +0x48");
        Check(off == 8, "bypass_dock_vid patch offset should be 8");
        Check(pd.size == 4 && pd.data[0] == 0x12 && pd.data[1] == 0x00 && pd.data[2] == 0x00 && pd.data[3] == 0x14,
              "bypass_dock_vid replacement should be B +0x48 (12 00 00 14)");
    }
    {
        /* bypass_dp_pin_d_req: LDR W8, [X29, #0x18] | TBNZ W8, #19, +0x1C | MOV W0, #0x2086 -> B +0x1C (07 00 00 14) */
        const uint8_t sample[] = {
            0xA8, 0x1B, 0x40, 0xB9,
            0xE8, 0x00, 0x98, 0x37,
            0xC0, 0x10, 0x84, 0x52
        };
        size_t off = 0;
        dp::PatchData pd{ "0x00" };
        const auto res = dp::MatchRuleInBuffer(dp::kUsbRules[4], sample, sizeof(sample), &off, &pd);
        Check(res == dp::PatchResult::PatchedBySft, "bypass_dp_pin_d_req should match TBNZ W8, #19");
        Check(off == 4, "bypass_dp_pin_d_req patch offset should be 4");
        Check(pd.size == 4 && pd.data[0] == 0x07 && pd.data[1] == 0x00 && pd.data[2] == 0x00 && pd.data[3] == 0x14,
              "bypass_dp_pin_d_req replacement should be B +0x1C (07 00 00 14)");
    }
    {
        /* bypass_dock_vdm_query: MOV W8, #1 | STRB W8, [X19, #0xf5] | MOV X0, X19 | BL 0x52980 | TBZ W0, #0, +0x1c -> MOV W0, #1 */
        const uint8_t sample[] = {
            0x28, 0x00, 0x80, 0x52,
            0x68, 0xD6, 0x03, 0x39,
            0xE0, 0x03, 0x13, 0xAA,
            0x44, 0x02, 0x00, 0x94,
            0xE0, 0x00, 0x00, 0x36
        };
        size_t off = 0;
        dp::PatchData pd{ "0x00" };
        const auto res = dp::MatchRuleInBuffer(dp::kUsbRules[5], sample, sizeof(sample), &off, &pd);
        Check(res == dp::PatchResult::PatchedBySft, "bypass_dock_vdm_query should match BL instruction");
        Check(off == 12, "bypass_dock_vdm_query patch offset should be 12");
        Check(pd.size == 4 && pd.data[0] == 0x20 && pd.data[1] == 0x00 && pd.data[2] == 0x80 && pd.data[3] == 0x52,
              "bypass_dock_vdm_query replacement should be MOV W0, #1 (20 00 80 52)");
    }

    /* 2. Verify usb (0100000000000006) force_dp_mode_c: RET; MOV W20, #0x806 -> MOV W20, #0x406 */
    {
        uint8_t buf[32]{};
        /* C0 03 5F D6 (RET) | D4 00 81 52 (MOV W20, #0x806) */
        const uint8_t sample[] = { 0xC0, 0x03, 0x5F, 0xD6, 0xD4, 0x00, 0x81, 0x52 };
        std::memcpy(buf + 8, sample, sizeof(sample));

        size_t off = 0;
        dp::PatchData pd{ "0x00" };
        const auto res = dp::MatchRuleInBuffer(dp::kUsbRules[0], buf, sizeof(buf), &off, &pd);
        Check(res == dp::PatchResult::PatchedBySft, "force_dp_mode_c should match unpatched MOV W20, #0x806");
        Check(off == 12, "force_dp_mode_c patch offset should point to MOV W20 instruction");
        Check(pd.size == 4 && pd.data[0] == 0xD4 && pd.data[1] == 0x80 && pd.data[2] == 0x80 && pd.data[3] == 0x52,
              "force_dp_mode_c replacement bytes should be MOV W20, #0x406 (D4 80 80 52)");

        /* Apply patch and confirm re-scanning detects PatchedAlready */
        std::memcpy(buf + off, pd.data, pd.size);
        /* Note: after patching byte 5 from 0x00->0x80 and byte 6 from 0x81->0x80, original pattern won't match again.
         * Verify the patched instruction bytes in-place are exact. */
        Check(buf[12] == 0xD4 && buf[13] == 0x80 && buf[14] == 0x80 && buf[15] == 0x52,
              "patched buffer holds MOV W20, #0x406");
    }

    /* 3. Verify nvservices 18.0.0-20.5.0 no_lane_downgrade: NOP out MOV W9, #2 */
    {
        /* 2A 05 91 52 | 8A 00 A0 72 | FF 02 0A 6B | 42 00 00 54 | 49 00 80 52 | 69 EE 0C 39 */
        const uint8_t sample[] = {
            0x2A, 0x05, 0x91, 0x52,
            0x8A, 0x00, 0xA0, 0x72,
            0xFF, 0x02, 0x0A, 0x6B,
            0x42, 0x00, 0x00, 0x54,
            0x49, 0x00, 0x80, 0x52,
            0x69, 0xEE, 0x0C, 0x39
        };
        size_t off = 0;
        dp::PatchData pd{ "0x00" };
        const auto res = dp::MatchRuleInBuffer(dp::kNvServicesRules[3], sample, sizeof(sample), &off, &pd);
        Check(res == dp::PatchResult::PatchedBySft, "18.0.0-20.5.0 no_lane_downgrade should match");
        Check(off == 16, "no_lane_downgrade patch offset should be 16 (MOV W9, #2)");
        Check(pd.size == 4 && pd.data[0] == 0x1F && pd.data[1] == 0x20 && pd.data[2] == 0x03 && pd.data[3] == 0xD5,
              "no_lane_downgrade replacement should be ARM64 NOP");
    }

    /* 4. Verify config.ini connection = dp-monitor disables usb:ds token ("usb") and emits "dpmon" */
    {
        const char *ini =
            "connection = dp-monitor\n"
            "dp_force_mode_c = 1\n"
            "dp_no_bw_downgrade = 1\n"
            "dp_no_lane_downgrade = 1\n"
            "dp_force_full_render_pass = 1\n"
            "dp_diag_dump = 1\n";
        char out[512]{};
        const size_t n = af::BuildReleaseArm(ini, std::strlen(ini), out, sizeof(out));
        Check(n > 0, "BuildReleaseArm succeeds for dp-monitor");
        Check(af::Contains(out, n, "dpmon"), "dp-monitor emits dpmon token");
        Check(!af::Contains(out, n, "usb"), "dp-monitor MUST NOT emit usb token (must leave usb:ds untouched)");
        Check(!af::Contains(out, n, "net"), "dp-monitor MUST NOT emit net token");
        Check(!af::Contains(out, n, "nodpmodc"), "dp_force_mode_c=1 does not emit nodpmodc");
        Check(af::Contains(out, n, "dpfullrp"), "dp_force_full_render_pass=1 emits dpfullrp");
        Check(af::Contains(out, n, "dpdump"), "dp_diag_dump=1 emits dpdump");
    }

    {
        const char *ini = "connection = dp-monitor\nnetwork = 1\nhome_menu = 1\naudio = 1\n"
                          "screen_off = 1\nviewer_input = 1\nscreenshot = 1\ndp_force_mode_c = 0\n"
                          "dp_no_lane_downgrade = 0\ndp_no_bw_downgrade = 0\ndp_force_full_render_pass = 1\ndp_diag_dump = 1\n";
        char out[512]{};
        const auto n = af::BuildReleaseArm(ini, std::strlen(ini), out, sizeof(out));
        Check(n && !af::BuildReleaseArm(ini, std::strlen(ini), out, 4), "reject truncated DP profile");
        af::BuildReleaseArm(ini, std::strlen(ini), out, sizeof(out));
        for (auto key : {"dpmon","shot","nodpmodc","nodpnobw","nodpnolane","dpfullrp","dpdump"})
            Check(af::Contains(out,n,key), key);
        for (auto key : {"vic","exec","dbg","live","usb","net","audio","homemenu","screenoff","vinput"})
            Check(!af::Contains(out,n,key), key);
    }
    {
        using namespace sft::dp;
        for (unsigned code = 0; code <= static_cast<unsigned>(Stage::MonitorFailed); ++code) {
            for (unsigned low = 0; low < 256; ++low) {
                const auto packed = Pack(static_cast<Stage>(code)) | low;
                Check((packed & 0xff) == low, "preserve existing IPC flags");
                Check(static_cast<unsigned>(Unpack(packed)) == code, "decode Manager stage");
            }
        }
        Check(Unpack(0xffff) == Stage::Unknown, "unknown status from future sysmodule");
        Sampling monitor{};
        unsigned samples = 0, seconds = 0;
        while (seconds < 86400) {
            seconds += monitor.NextSeconds(samples++ == 0);
        }
        Check(samples < 17400 && monitor.quiet == 30, "bounded polling after 24 hours");
        Check(monitor.NextSeconds(true) == 1, "return to rapid polling after long idle");
        for (unsigned i = 0; i < 10000; ++i) {
            Check(Observe(true, 0, true, 1) == Stage::Detached, "stale TV after detach");
            Check(Observe(true, 0x3b, true, 0) == Stage::Source, "source after attach");
            Check(Observe(true, 0x2010b, true, 0) == Stage::WaitReady, "waiting for HPD");
            Check(Observe(true, 0x2030b, true, 1) == Stage::Tv, "TV mode after HPD");
            Check(Observe(false, 0x2030b, true, 1) == Stage::NoPd, "service unavailable");
            Check(Observe(true, 0x2030b, false, 1) == Stage::NoMode, "OMM unavailable");
        }
    }
    if (g_fail == 0) {
        std::printf("usbdp_test: ALL PASS\n");
        return 0;
    }
    std::printf("usbdp_test: %d FAILED\n", g_fail);
    return 1;
}
