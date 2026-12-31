"""Summarize a single usbdp-diag.log without changing the SD card."""
import argparse
import re
from pathlib import Path


def stage(fields):
    if fields.get("pd_ok") != "1" or "flags" not in fields:
        return "pd_unavailable"
    flags = int(fields["flags"], 0)
    if not flags & 1:
        return "detached"
    if flags & 16:
        return "source"
    if flags & 12 != 8:
        return "sink_wait_dfp"
    if not flags & 256:
        return "sink_wait_dp"
    if not flags & 512:
        if int(fields.get("omm_rc", "-1"), 0) == 0 and fields.get("omm_mode") == "1":
            return "tv_mode_ready_low"
        return "dp_wait_ready"
    if int(fields.get("omm_rc", "-1"), 0) != 0:
        return "mode_unknown"
    return {"0": "ready_wait_tv", "1": "tv_mode"}.get(fields.get("omm_mode"), "mode_unknown")


def report(lines):
    start = last = None
    changes = []
    errors = 0
    samples = 0
    last_power = None
    attached = tv_count = source_only = 0
    tv_seen = False
    source_session = False
    for line in lines:
        if "spoof_dock_ready_bit9 = Patched" in line:
            yield "Legacy synthetic ready bit. HPD is unverified."
        if line.startswith(("patch_policy", "usb.", "nvservices.")) and any(
                token in line for token in ("Unpatched", "Failed", "unsupported firmware")):
            yield line.strip()
        match = re.search(r"live\[\+(\d+)s\]", line)
        if not match:
            continue
        sec = int(match[1])
        fields = dict(re.findall(r"(\w+)=([^\s)]+)", line))
        try:
            state = stage(fields)
        except ValueError:
            state = "pd_unavailable"
        if state == "pd_unavailable":
            errors += 1
            continue
        # PSM and USB are sampled separately. A mismatch is an observation,
        # never evidence that an electrical handoff has completed.
        if "ptm_rc" in fields:
            power = (fields["ptm_rc"], fields.get("ptm_role"), fields.get("otg_request"))
            if power != last_power:
                if power[0] in ("0", "0x0"):
                    yield f"+{sec}s PTM role={power[1]} OTG request={power[2]}"
                else:
                    yield f"+{sec}s PTM unavailable rc={power[0]}"
                last_power = power
        samples += 1
        last = sec
        if state == "detached":
            if start is not None:
                yield f"+{start}s to +{sec}s   " + " -> ".join(changes) + " -> detached"
                source_only += int(source_session)
                changes = []
                start = None
            continue
        if start is None:
            start = sec
            attached += 1
            source_session = True
            tv_seen = False
        source_session &= state == "source"
        if not tv_seen and state in ("tv_mode", "tv_mode_ready_low"):
            tv_count += 1
            tv_seen = True
        if not changes or changes[-1].split("@")[0] != state:
            changes.append(f"{state}@+{sec}s")
    if start is not None:
        yield f"+{start}s to +{last}s   " + " -> ".join(changes) + " (last sample, end unknown)"
    yield f"Observed sessions {attached}, TV mode seen {tv_count}, closed source-only sessions {source_only}."
    yield f"Valid samples {samples}, unreadable {errors}. TV mode does not verify picture or audio."


def selftest():
    def sample(sec, flags, mode=0):
        return f"live[+{sec}s] pd_ok=1 flags={flags:#x} omm_rc=0x0 omm_mode={mode}"
    rows = list(report([sample(2, 0), sample(4, 59), "live[+6s] pd_ok=0",
                        sample(8, 59), sample(10, 0x2010b), sample(12, 0x2030b, 1),
                        sample(14, 0), sample(16, 59)]))
    assert len(rows) == 4 and rows[0].count("source@") == 1
    assert "dp_wait_ready@+10s -> tv_mode@+12s -> detached" in rows[0]
    assert "end unknown" in rows[1] and "unreadable 1" in rows[3]
    assert stage({"pd_ok": "1", "flags": "0x2030b"}) == "mode_unknown"
    assert stage({"pd_ok": "1", "flags": "0x31b"}) == "source"
    assert "closed source-only sessions 0" in rows[2]
    extra = list(report([sample(4, 59) + " ptm_rc=0x0 ptm_role=2 otg_request=1",
                         sample(6, 0), sample(8, 0x2030b, 1), sample(10, 0x2010b, 1),
                         sample(12, 0x2030b, 1), sample(14, 0)]))
    assert "OTG request=1" in extra[0] and "tv_mode_ready_low" in extra[2]
    assert "TV mode seen 1, closed source-only sessions 1" in extra[3]
    print("USB DP report tests passed")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path, nargs="?",
                        default=Path("/Volumes/SWITCH SD/config/switch-frame-tap/usbdp-diag.log"))
    parser.add_argument("--selftest", action="store_true")
    args = parser.parse_args()
    if args.selftest:
        selftest()
    else:
        try:
            with args.log.open(encoding="utf-8", errors="replace") as stream:
                for row in report(stream):
                    print(row)
        except OSError as error:
            parser.error(str(error))
