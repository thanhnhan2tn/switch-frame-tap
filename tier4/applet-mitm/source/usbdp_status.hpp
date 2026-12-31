#pragma once
#include <cstdint>

// sftap:s v4 reserved3. Bits 0..7 retain their existing meaning.
// A zero stage also covers an older sysmodule reporting only the DP flag.
namespace sft::dp {
    enum class Stage : uint8_t {
        Unknown = 0, Detached, Source, WaitDfp, WaitDp, WaitReady, WaitTv,
        Tv, NoPd, NoMode, Unsupported, PatchFailed, MonitorFailed
    };

    constexpr Stage Observe(bool pd, uint32_t flags, bool omm, uint8_t mode) {
        if (!pd) return Stage::NoPd;
        if (!(flags & 1)) return Stage::Detached;
        if (flags & 0x10) return Stage::Source;
        if ((flags & 12) != 8) return Stage::WaitDfp;
        if (!(flags & 256)) return Stage::WaitDp;
        if (!(flags & 512)) return Stage::WaitReady;
        if (!omm || mode > 1) return Stage::NoMode;
        return mode ? Stage::Tv : Stage::WaitTv;
    }

    constexpr const char *Name(Stage s) {
        switch (s) {
            case Stage::Detached: return "detached";
            case Stage::Source: return "source";
            case Stage::WaitDfp: return "sink_wait_dfp";
            case Stage::WaitDp: return "sink_wait_dp";
            case Stage::WaitReady: return "dp_wait_ready";
            case Stage::WaitTv: return "ready_wait_tv";
            case Stage::Tv: return "tv_mode";
            case Stage::NoPd: return "pd_unavailable";
            case Stage::NoMode: return "mode_unknown";
            default: return "unknown";
        }
    }

    constexpr uint32_t Pack(Stage s) { return static_cast<uint32_t>(s) << 8; }
    constexpr Stage Unpack(uint32_t flags) {
        const auto code = (flags >> 8) & 15;
        return code <= static_cast<unsigned>(Stage::MonitorFailed) ? static_cast<Stage>(code) : Stage::Unknown;
    }

    // Observe transitions closely, then back off even for a stuck source.
    struct Sampling {
        unsigned quiet = 0;
        unsigned NextSeconds(bool changed) {
            if (changed) quiet = 0;
            else if (quiet < 30) ++quiet;
            return quiet < 8 ? 1 : quiet < 30 ? 2 : 5;
        }
    };
    constexpr uint32_t LogLimit = 256 * 1024;
}
