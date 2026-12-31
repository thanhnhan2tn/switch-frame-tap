/*
 * Direct USB-C DisplayPort Alt Mode patch tables & ARM64 pattern matcher.
 *
 * Pure C++20 header (no libstratosphere / libnx dependency) so host unit tests
 * in tier4/applet-mitm/test/usbdp_test.cpp verify every byte pattern, opcode
 * predicate and replacement directly on the host machine.
 *
 * Patch patterns for nvservices (0100000000000019) and usb (0100000000000006)
 * are adapted from masagrator/sys-dock (MIT/GPL-compatible open reference).
 */
#pragma once
#include "applet_mitm_usbdp.hpp"
#include "usbdp_status.hpp"
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace ams::mitm::applet::usbdp {

    constexpr uint32_t FwVerAny  = 0u;
    constexpr uint16_t RegexSkip = 0x100u;

    constexpr uint32_t MakeHosVersion(uint32_t major, uint32_t minor, uint32_t micro) {
        return (major << 16) | (minor << 8) | micro;
    }

    template<typename T>
    constexpr void Str2Hex(const char *s, T *data, uint8_t &size) {
        if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
            s += 2;
        }
        constexpr auto Nibble = [](char c) -> uint8_t {
            if (c >= 'A' && c <= 'F') { return static_cast<uint8_t>(c - 'A' + 10); }
            if (c >= 'a' && c <= 'f') { return static_cast<uint8_t>(c - 'a' + 10); }
            return static_cast<uint8_t>(c - '0');
        };
        while (*s != '\0') {
            if constexpr (sizeof(T) == sizeof(uint16_t)) {
                if (*s == '.') {
                    data[size++] = RegexSkip;
                    ++s;
                    continue;
                }
            }
            uint8_t hi = Nibble(*s++);
            uint8_t lo = Nibble(*s++);
            data[size++] = static_cast<T>((hi << 4) | lo);
        }
    }

    struct PatternData {
        constexpr PatternData(const char *s) { Str2Hex(s, data, size); }
        uint16_t data[220]{};
        uint8_t  size{};
    };

    struct PatchData {
        constexpr PatchData(const char *s) { Str2Hex(s, data, size); }
        inline bool Cmp(const void *buf) const {
            return std::memcmp(data, buf, size) == 0;
        }
        uint8_t data[208]{};
        uint8_t size{};
    };

    enum class PatchResult : uint8_t {
        NotFound,
        Skipped,
        Disabled,
        PatchedAlready,
        PatchedBySft,
        FailedWrite,
        Ambiguous,
        Aborted,
    };

    inline const char *PatchResultStr(PatchResult r) {
        switch (r) {
            case PatchResult::NotFound:       return "Unpatched (not found)";
            case PatchResult::Skipped:        return "Skipped (fw version)";
            case PatchResult::Disabled:       return "Disabled";
            case PatchResult::PatchedAlready: return "Patched (already)";
            case PatchResult::PatchedBySft:   return "Patched (switch-frame-tap)";
            case PatchResult::FailedWrite:    return "Failed (write error)";
            case PatchResult::Ambiguous:      return "Unpatched (multiple matches or unexpected offset)";
            case PatchResult::Aborted:        return "Unpatched (USB patch set incomplete)";
        }
        return "Unknown";
    }

    enum class PatchToggle : uint8_t {
        NoLaneDowngrade,
        NoBwDowngrade,
        ForceDpModeC,
        MonitorCompat,
        LegacyDockReady,
        ForceFullRenderPass,
    };

    struct PatchRule {
        const char *name;
        PatchToggle toggle;
        PatternData pattern;
        int32_t     inst_offset;
        int32_t     patch_offset;
        bool (*cond)(uint32_t inst);
        PatchData (*patch)(uint32_t inst);
        bool (*applied)(const uint8_t *data, uint32_t inst);
        uint32_t min_fw;
        uint32_t max_fw;
        uint32_t expected_text_offset = UINT32_MAX;
    };

    constexpr bool MovzCond(uint32_t inst) { return (inst >> 24) == 0x52u; }
    constexpr bool StrbCond(uint32_t inst) { return (inst >> 24) == 0x39u; }
    constexpr bool CbzCond(uint32_t inst)  { return (inst >> 24) == 0x34u; }
    constexpr bool TbnzCond(uint32_t inst) { return (inst >> 24) == 0x37u; }
    constexpr bool BlCond(uint32_t inst)   { return (inst >> 26) == 0x25u; } /* 0x94..0x97 = BL */
    constexpr bool AddImmCond(uint32_t inst){ return (inst >> 24) == 0x11u; }
    constexpr bool MovRegCond(uint32_t inst){ return (inst >> 24) == 0x2Au; }
    constexpr bool BfiCond(uint32_t inst)  { return (inst >> 24) == 0x33u; }
    constexpr bool BicW8W8WmLsr2Cond(uint32_t inst) { return (inst & 0xFFE0FFFFu) == 0x0A600908u; }

    constexpr PatchData Nop1Data{ "0x1F2003D5" };
    constexpr PatchData Nop5Data{ "0x1F2003D51F2003D51F2003D51F2003D51F2003D5" };
    constexpr PatchData Nop6Data{ "0x1F2003D51F2003D51F2003D51F2003D51F2003D51F2003D5" };
    constexpr PatchData MovW9_0x406Data{ "0xC9808052" };
    constexpr PatchData MovW20_0x406Data{ "0xD4808052" };
    constexpr PatchData MovW8_2Data{ "0x48008052" };
    constexpr PatchData B_Plus0x48Data{ "0x12000014" };  /* B +0x48 (cbz w0, 0x52008 -> b 0x52008) */
    constexpr PatchData B_Plus0x1CData{ "0x07000014" };  /* B +0x1C (tbnz w8, #19, 0x528a0 -> b 0x528a0) */
    constexpr PatchData MovW0_1Data{ "0x20008052" };     /* MOV W0, #1 (skip Nintendo dock VDM query) */
    constexpr PatchData MovW0_0Data{ "0xE0031F2A" };     /* MOV W0, WZR (already DFP is success) */
    constexpr PatchData UbfxW1W8_8_1Data{ "0x01210853" };/* UBFX W1, W8, #8, #1 (DeviceType=1 iff DP active) */
    constexpr PatchData OrrW8_0x200Data{ "0x08011732" }; /* ORR W8, W8, #0x200 (set DockReady bit 9) */

    /* HOS 22.0.0 .text+0x68d58 (verified padding). Status keeps the original BFI for bits
     * 10..11. For a generic DP sink with the console in sink/DFP, DockReady follows
     * DP_STATUS[7] (HPD). In PublishStatus, a generic DockReady edge adds the existing
     * cradle-state notice mask 0x42, even when the cable-connected bit did not change.
     * Native Nintendo status and notice handling take the original branches. */
    /* At 0x5196c a failed source attach normally exits even if the controller
     * changed role during 0x53720. Resume once at 0x51890 with x0=x19 only
     * after native cleanup (+1250 clear), STATUS1 & 0xf4fb == 0x4480
     * (attached, sink switch on, VSAFE, no source paths, fault, busy or
     * command error), and role UFP/DFP. Never request power or loop.
     * Original success -> 51970, other failures -> 5194c. */
    constexpr PatchData ResumeBranch{ "0x0E5D0014" };
    /* On a fresh event 3, HOS retains the previous OTG request for any
     * attached DFP. If that request is still active and the published source
     * has already become a valid sink/DFP, take HOS's own cleanup at 5185c.
     * STATUS2.OTG_INSERT must be clear. STATUS1 & 0xf7fb must be 0x4680.
     * No change while sourcing. See test/usbdp_resume.s. */
    constexpr PatchData ReattachBranch{ "0xA0AC0B54" };
    constexpr PatchData HpdCode{
        "0x28051633F800003409091E123F21007181000054A92A6479297D075328011733C0035FD6"
        "1F010072C107F4541F0117726006F454692242793FF915710006F454490880529402092A2DA0FF17"
        "40000036F2A2FF17094A8252696A6938A901003568226479699F9E520901090A0A908852"
        "3F010A6BE100005409250853290500513F05007168000054E00313AAABA2FF17D9A2FF17"
        "693A40B93F0100726054F4543F011C722054F454692664793F011372C153"
        "F454692264796AFF9E5229010A0A0AD088523F010A6BE051F45497A2FF17"
    };
    constexpr PatchData HpdStatusCall{ "0x655C0094" }; /* BL 0x68d58 from 0x51bc4 */
    constexpr PatchData HpdNoticeBranch{ "0xCB5F0014" }; /* B 0x68d7c from 0x50e50 */

    template<const PatchData &Data>
    constexpr PatchData FixedPatch(uint32_t) { return Data; }
    template<const PatchData &Data>
    bool FixedPatchApplied(const uint8_t *data, uint32_t) { return Data.Cmp(data); }

    constexpr PatchData Nop1Patch(uint32_t)        { return Nop1Data; }
    constexpr PatchData Nop5Patch(uint32_t)        { return Nop5Data; }
    constexpr PatchData Nop6Patch(uint32_t)        { return Nop6Data; }
    constexpr PatchData MovW9_0x406Patch(uint32_t) { return MovW9_0x406Data; }
    constexpr PatchData MovW20_0x406Patch(uint32_t){ return MovW20_0x406Data; }
    constexpr PatchData MovW8_2Patch(uint32_t)     { return MovW8_2Data; }
    constexpr PatchData B_Plus0x48Patch(uint32_t)  { return B_Plus0x48Data; }
    constexpr PatchData B_Plus0x1CPatch(uint32_t)  { return B_Plus0x1CData; }
    constexpr PatchData MovW0_1Patch(uint32_t)     { return MovW0_1Data; }
    constexpr PatchData MovW0_0Patch(uint32_t)     { return MovW0_0Data; }
    constexpr PatchData UbfxW1W8_8_1Patch(uint32_t){ return UbfxW1W8_8_1Data; }
    constexpr PatchData OrrW8_0x200Patch(uint32_t) { return OrrW8_0x200Data; }

    constexpr bool Nop1Applied(const uint8_t *d, uint32_t i)         { return Nop1Patch(i).Cmp(d); }
    constexpr bool Nop5Applied(const uint8_t *d, uint32_t i)         { return Nop5Patch(i).Cmp(d); }
    constexpr bool Nop6Applied(const uint8_t *d, uint32_t i)         { return Nop6Patch(i).Cmp(d); }
    constexpr bool MovW9_0x406Applied(const uint8_t *d, uint32_t i)  { return MovW9_0x406Patch(i).Cmp(d); }
    constexpr bool MovW20_0x406Applied(const uint8_t *d, uint32_t i) { return MovW20_0x406Patch(i).Cmp(d); }
    constexpr bool MovW8_2Applied(const uint8_t *d, uint32_t i)      { return MovW8_2Patch(i).Cmp(d); }
    constexpr bool B_Plus0x48Applied(const uint8_t *d, uint32_t i)   { return B_Plus0x48Patch(i).Cmp(d); }
    constexpr bool B_Plus0x1CApplied(const uint8_t *d, uint32_t i)   { return B_Plus0x1CPatch(i).Cmp(d); }
    constexpr bool MovW0_1Applied(const uint8_t *d, uint32_t i)      { return MovW0_1Patch(i).Cmp(d); }
    constexpr bool MovW0_0Applied(const uint8_t *d, uint32_t i)      { return MovW0_0Patch(i).Cmp(d); }
    constexpr bool UbfxW1W8_8_1Applied(const uint8_t *d, uint32_t i) { return UbfxW1W8_8_1Patch(i).Cmp(d); }
    constexpr bool OrrW8_0x200Applied(const uint8_t *d, uint32_t i)  { return OrrW8_0x200Patch(i).Cmp(d); }

    constexpr uint64_t TidNvServices = 0x0100000000000019ull;
    constexpr uint32_t Fw22_0_0 = MakeHosVersion(22, 0, 0);
    constexpr uint64_t TidUsb        = 0x0100000000000006ull;

    /* nvservices (0100000000000019): unlock OLED DP bandwidth & lane count */
    constexpr PatchRule kNvServicesRules[] = {
        { "21.0.0+ no_lane_downgrade", PatchToggle::NoLaneDowngrade,
          "0x...34.059152.00a072...6b...54.ee0c39", 0, 0,
          CbzCond, Nop5Patch, Nop5Applied, MakeHosVersion(21,0,0), FwVerAny },
        { "17.0.0-17.0.1 no_lane_downgrade", PatchToggle::NoLaneDowngrade,
          "0x...34.....059152.00a072...6b...54.ee0c39", 0, 0,
          CbzCond, Nop6Patch, Nop6Applied, MakeHosVersion(17,0,0), MakeHosVersion(17,0,1) },
        { "11.0.0-16.1.0 no_lane_downgrade", PatchToggle::NoLaneDowngrade,
          "0x.059152.00a072...6b...54.008052.ee0c39", 16, 0,
          MovzCond, Nop1Patch, Nop1Applied, MakeHosVersion(11,0,0), MakeHosVersion(16,1,0) },
        { "18.0.0-20.5.0 no_lane_downgrade", PatchToggle::NoLaneDowngrade,
          "0x.059152.00a072...6b...54.008052.ee0c39", 16, 0,
          MovzCond, Nop1Patch, Nop1Applied, MakeHosVersion(18,0,0), MakeHosVersion(20,5,0) },
        { "11.0.0+ no_bw_downgrade", PatchToggle::NoBwDowngrade,
          "0x.....018052.e60c39..0c91..0c91", 8, 0,
          StrbCond, Nop1Patch, Nop1Applied, MakeHosVersion(11,0,0), FwVerAny },
        { "11.0.0-14.1.2 force_full_render_pass", PatchToggle::ForceFullRenderPass,
          "0x280080520809.0A", 4, 0,
          BicW8W8WmLsr2Cond, MovW8_2Patch, MovW8_2Applied, MakeHosVersion(11,0,0), MakeHosVersion(14,1,2) },
        { "15.0.0+ force_full_render_pass", PatchToggle::ForceFullRenderPass,
          "0x0809.0AE003.AA", 0, 0,
          BicW8W8WmLsr2Cond, MovW8_2Patch, MovW8_2Applied, MakeHosVersion(15,0,0), FwVerAny },
    };

    /* usb (0100000000000006):
     * - force_dp_mode_c: force DP Alt Mode Pin Assignment C (0x406, 4 DP lanes)
     * - bypass_dock_vid: skip VID 0x057E / PID 0x2003 failure so standard VESA DP monitors enter DP Alt Mode
     * - bypass_dp_pin_d_req: accept Pin Assignment C-only monitors (bit 18) even when Pin D (bit 19) is 0
     * - bypass_dock_vdm_query: skip post-DP Nintendo Dock VDM queries (DeviceState/PdcHFwVer/McuFwVer) */
    constexpr PatchRule kUsbRules[] = {
        { "15.0.0+ force_dp_mode_c", PatchToggle::ForceDpModeC,
          "0xC0035FD6D4008152", 4, 0,
          MovzCond, MovW20_0x406Patch, MovW20_0x406Applied, MakeHosVersion(15,0,0), FwVerAny },
        { "12.0.0-14.1.2 force_dp_mode_c", PatchToggle::ForceDpModeC,
          "0xC0108452....D4008152", 8, 0,
          MovzCond, MovW20_0x406Patch, MovW20_0x406Applied, MakeHosVersion(12,0,0), MakeHosVersion(14,1,2) },
        { "11.0.0-11.0.1 force_dp_mode_c", PatchToggle::ForceDpModeC,
          "0x1F010E72C8808052C9008152", 8, 0,
          MovzCond, MovW9_0x406Patch, MovW9_0x406Applied, MakeHosVersion(11,0,0), MakeHosVersion(11,0,1) },
        { "15.0.0+ bypass_dock_vid", PatchToggle::MonitorCompat,
          "0xE00313AA....40020034F403002A", 8, 0,
          CbzCond, B_Plus0x48Patch, B_Plus0x48Applied, MakeHosVersion(15,0,0), FwVerAny },
        { "15.0.0+ bypass_dp_pin_d_req", PatchToggle::ForceDpModeC,
          "0xA81B40B9E8009837C0108452", 4, 0,
          TbnzCond, B_Plus0x1CPatch, B_Plus0x1CApplied, MakeHosVersion(15,0,0), FwVerAny },
        { "15.0.0+ bypass_dock_vdm_query", PatchToggle::MonitorCompat,
          "0x2800805268D60339E00313AA....E0000036", 12, 0,
          BlCond, MovW0_1Patch, MovW0_1Applied, MakeHosVersion(15,0,0), FwVerAny },
        { "15.0.0+ bypass_dr_swap_already_dfp", PatchToggle::MonitorCompat,
          "0x68226479080518121F010871C100005400001811", 16, 0,
          AddImmCond, MovW0_0Patch, MovW0_0Applied, MakeHosVersion(15,0,0), FwVerAny },
        { "15.0.0+ spoof_dock_on_dp_active", PatchToggle::MonitorCompat,
          "0xE1031F2A38008052E9BF9F5229FCBF72", 0, 0,
          MovRegCond, UbfxW1W8_8_1Patch, UbfxW1W8_8_1Applied, MakeHosVersion(15,0,0), FwVerAny },
        { "15.0.0+ spoof_dock_ready_bit9", PatchToggle::LegacyDockReady,
          "0x880240B928051633880200B9", 4, 0,
          BfiCond, OrrW8_0x200Patch, OrrW8_0x200Applied, MakeHosVersion(15,0,0), FwVerAny },
        { "22.0.0 hpd_status_code", PatchToggle::MonitorCompat,
          "0x28441BD5C0035FD600000000000000000000000000000000000000000000000000000000"
          "000000000000000000000000000000000000000000000000"
          "00000000000000000000000000000000000000000000000000000000"
          "000000000000000000000000000000000000000000000000000000000000000000000000"
          "000000000000000000000000000000000000000000000000000000000000000000000000"
          "000000000000000000000000000000000000000000000000000000000000"
          "000000000000000000000000000000000000000000000000000000000000", 12, 0,
          [](uint32_t inst) { return inst == 0; }, FixedPatch<HpdCode>, FixedPatchApplied<HpdCode>, Fw22_0_0, Fw22_0_0, 0x68d58 },
        { "22.0.0 dock_ready_from_hpd", PatchToggle::MonitorCompat,
          "0x880240B928051633880200B9", 4, 0,
          BfiCond, FixedPatch<HpdStatusCall>, FixedPatchApplied<HpdStatusCall>, Fw22_0_0, Fw22_0_0, 0x51bc4 },
        { "22.0.0 notify_hpd_change", PatchToggle::MonitorCompat,
          "0xE90F40B92801084A480100379F3E007280050054", 8, 0,
          TbnzCond, FixedPatch<HpdNoticeBranch>, FixedPatchApplied<HpdNoticeBranch>, Fw22_0_0, Fw22_0_0, 0x50e50 },
        { "22.0.0 resume_confirmed_sink", PatchToggle::MonitorCompat,
          "0x6E07009400FF0736E00313AA2F110094", 4, 0,
          [](uint32_t inst) { return inst == 0x3607ff00; },
          FixedPatch<ResumeBranch>, FixedPatchApplied<ResumeBranch>, Fw22_0_0, Fw22_0_0, 0x5196c },
        { "22.0.0 cleanup_stale_source_on_sink_reattach", PatchToggle::MonitorCompat,
          "0x08414939894482526902098B7FEA01791F0500717FDA03397F823A397F8A00F97F1A01B93F0100F93F2100397F7E10A9"
          "C101005468226479080919121F010A7140010054E00313AAE1031F2AE2031F2A52FDFF97E00313AA44080094030000149F3A0071410900546822647948063836E00313AAE8066037", 0x40, 0,
          [](uint32_t inst) { return inst == 0x54000140; },
          FixedPatch<ReattachBranch>, FixedPatchApplied<ReattachBranch>, Fw22_0_0, Fw22_0_0, 0x51858 },
    };

    /* Sampled HOS state. TV mode alone cannot confirm a visible image. */
    constexpr const char *ConnectionStage(bool pd_ok, uint32_t flags, bool omm_ok, uint8_t mode) {
        return sft::dp::Name(sft::dp::Observe(pd_ok, flags, omm_ok, mode));
    }

    constexpr bool RuleEnabled(PatchToggle toggle, uint32_t fw, const Config &cfg) {
        /* Never fall back to the legacy synthetic ready bit after an OS update. */
        if (!cfg.dp_monitor || fw > Fw22_0_0) { return false; }
        switch (toggle) {
            case PatchToggle::NoLaneDowngrade:     return cfg.no_lane_downgrade;
            case PatchToggle::NoBwDowngrade:       return cfg.no_bw_downgrade;
            case PatchToggle::ForceDpModeC:        return cfg.force_dp_mode_c;
            case PatchToggle::MonitorCompat:       return fw == Fw22_0_0 || cfg.force_dp_mode_c;
            case PatchToggle::LegacyDockReady:     return fw != Fw22_0_0 && cfg.force_dp_mode_c;
            case PatchToggle::ForceFullRenderPass: return cfg.force_full_render_pass;
        }
        return false;
    }

    inline bool VersionMatches(uint32_t fw, uint32_t min_fw, uint32_t max_fw) {
        if (min_fw != FwVerAny && fw < min_fw) { return false; }
        if (max_fw != FwVerAny && fw > max_fw) { return false; }
        return true;
    }

    /* Scans `data[0..data_size)` for `rule.pattern`. If matched, writes the
     * offset within `data` where `rule.patch` should be written (and returns
     * PatchResult::PatchedBySft) or PatchResult::PatchedAlready. */
    inline PatchResult MatchRuleInBuffer(const PatchRule &rule, const uint8_t *data, size_t data_size,
                                         size_t *out_patch_offset, PatchData *out_patch_bytes) {
        if (data_size < rule.pattern.size) { return PatchResult::NotFound; }
        for (size_t i = 0; i + rule.pattern.size <= data_size; i += sizeof(uint32_t)) {
            size_t c = 0;
            while (c < rule.pattern.size) {
                if (rule.pattern.data[c] != RegexSkip && rule.pattern.data[c] != data[i + c]) {
                    break;
                }
                ++c;
            }
            if (c != rule.pattern.size) { continue; }
            const int64_t inst_pos = static_cast<int64_t>(i) + rule.inst_offset;
            if (inst_pos < 0 || static_cast<size_t>(inst_pos) + 4 > data_size) { continue; }
            uint32_t inst = 0;
            std::memcpy(&inst, data + inst_pos, sizeof(inst));
            const int64_t patch_pos = inst_pos + rule.patch_offset;
            if (rule.cond(inst)) {
                const PatchData pd = rule.patch(inst);
                if (patch_pos < 0 || static_cast<size_t>(patch_pos) + pd.size > data_size) { continue; }
                if (out_patch_offset != nullptr) { *out_patch_offset = static_cast<size_t>(patch_pos); }
                if (out_patch_bytes  != nullptr) { *out_patch_bytes  = pd; }
                return PatchResult::PatchedBySft;
            }
            const PatchData pd = rule.patch(inst);
            if (patch_pos >= 0 && static_cast<size_t>(patch_pos) + pd.size <= data_size &&
                rule.applied(data + patch_pos, inst)) {
                if (out_patch_offset != nullptr) { *out_patch_offset = static_cast<size_t>(patch_pos); }
                return PatchResult::PatchedAlready;
            }
        }
        return PatchResult::NotFound;
    }

}
