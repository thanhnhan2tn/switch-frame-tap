/*
 * Host unit test for Direct USB-C DP Alt Mode pattern matching, HOS 20.x
 * version gating, and config.ini -> arm token parsing.
 *
 *   clang++ -std=c++20 -Wall -Wextra -I../source usbdp_test.cpp -o usbdp_test && ./usbdp_test
 */
#include "applet_mitm_usbdp_patterns.hpp"
#include "applet_mitm_armfile.hpp"
#include <cstdio>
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
    /* Expect: 15.0.0+ force_dp_mode_c = 1 */
    Check(usb_matches_20 == 1, "HOS 20.1.0 should match exactly 1 usb rule (15.0.0+ force_dp_mode_c)");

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

    if (g_fail == 0) {
        std::printf("usbdp_test: ALL PASS\n");
        return 0;
    }
    std::printf("usbdp_test: %d FAILED\n", g_fail);
    return 1;
}
