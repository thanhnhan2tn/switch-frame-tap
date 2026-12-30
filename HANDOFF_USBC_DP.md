# Handoff: Direct USB-C DisplayPort Alt Mode Output (No Dock / No PC)

This document is a complete engineering handoff for continuing the **Direct USB-C Monitor (DisplayPort Alt Mode)** feature integrated into `switch-frame-tap` (forked at `thanhnhan2tn/switch-frame-tap`).

---

## 1. Goal & Target Hardware

- **Goal:** Output video directly from a modchipped **Nintendo Switch OLED** over a **single USB-C cable** to a standard VESA USB-C DisplayPort monitor (no Nintendo Dock, no adapter, no PC/host in between).
- **Verified Target Hardware:**
  - **Console:** Nintendo Switch OLED (Mariko), **Atmosphère 1.11.1**, **Horizon OS (HOS) FW 22.0.0**
  - **Monitor:** Dell UltraSharp USB-C (90W USB-PD, no OS, works directly with MacBook/iPad/PC via USB-C DP Alt Mode)
  - **Verified USB-PD Profiles (via Hekate `Battery Info`):** `5V/3A`, `9V/3A`, **`15V/3A` (45W — automatically selected by Switch BM92T36)**, `20V/4.5A` (90W).
  - **Note on Switch Lite:** Cannot work (hardware lacks DisplayPort lanes / DP mux / BM92T36 DP Alt Mode routing on the PCB).
- **Hard Safety Constraints (DO NOT VIOLATE):**
  - **Never** modify BM92T36 voltage, current, or OCP/OVP protection registers (`0x26`/`0x28`/PD PDO selection). Let BM92T36 negotiate `15V/3A` natively.
  - **Never** activate `usb:ds` capture/streaming when `connection = dp-monitor` (`dpmon` arm token must exclude `usb` and `net` tokens).
  - Always verify every ARM64 patch pattern matches **uniquely (1 hit)** against the real `usb` binary dump before compiling.

---

## 2. Architecture & Modified Files

All changes live inside this repo (no separate sysmodule or standalone app):

| File | Role |
|---|---|
| `tier4/applet-mitm/source/applet_mitm_usbdp_patterns.hpp` | Pure C++20 header (no libnx/libstratosphere) containing `kNvServicesRules` (`0100000000000019`), `kUsbRules` (`0100000000000006`), ARM64 pattern matcher, and opcode predicates/replacements. |
| `tier4/applet-mitm/source/applet_mitm_usbdp.hpp` / `.cpp` | Boot-time runtime patcher (`usbdp::RunAtBoot`) using `svcDebugActiveProcess` + `svcRead/WriteDebugProcessMemory`, `ams::fs` diagnostic writer (`sdmc:/config/switch-frame-tap/usbdp-diag.log`), one-shot `usb-code.bin` `.text` dumper, and a live `usb:pd` + `psm` monitor thread (`PdMonitorThread`, polls for 180s after boot and appends `live[+Xs]` lines on state change). |
| `tier4/applet-mitm/applet-mitm.json` | Added `svcWriteDebugProcessMemory` (`0x6b`), `psm`, `set:sys`, and `usb:pd` service access. |
| `tier4/applet-mitm/source/applet_mitm_armfile.hpp` | Parses `connection = dp-monitor`, `dp_force_mode_c`, `dp_no_bw_downgrade`, `dp_no_lane_downgrade`, `dp_force_full_render_pass`, `dp_diag_dump` into arm tokens (`dpmon`, `nodpmodc`, `dpfullrp`, `dpdump`). |
| `tier4/applet-mitm/source/applet_mitm_control.hpp` / `.cpp` | Exposes `kReserved3DpMonitor = 128u` over IPC for Manager/Overlay. |
| `tier4/applet-mitm/source/applet_mitm_main.cpp` | Calls `usbdp::RunAtBoot(cfg)` and skips `usb:ds` initialization when `dp-monitor` is armed. |
| `manager/source/main.cpp` & `overlay/source/main.cpp` | Adds `USB-C Monitor (Direct DP)` under `Stream -> Connection` + toggles for Pin C 4-lane, OLED bandwidth/lane unlock, and USB diag dump. |
| `tier4/applet-mitm/test/usbdp_test.cpp` | Host C++20 unit test for pattern matching, HOS version gating, and armfile token parsing. |
| `.github/workflows/build-switch.yml` | GitHub Actions workflow building `applet-mitm.nsp`, `sft-donor.nsp`, `switch-frame-tap.nro`, and `switch-frame-tap.ovl`. |

---

## 3. Reverse-Engineered FW 22.0.0 `usb` (`0100000000000006`) Map

A real 430,080-byte (`0x69000`) `.text` dump from Switch OLED FW 22.0.0 was captured on-device (`sdmc:/config/switch-frame-tap/usb-code.bin`, local copy at `/Users/mac/.gemini/antigravity/scratch/switch-usbc-dp/usb-code-fw22.bin`).

Reference driver proving the Switch's **ROHM BM92T36** natively supports standard VESA DP Alt Mode `0xFF01` without a Nintendo Dock (`0x057E`): LineageOS/CTCaer `bm92txx_kernel.c` (local copy at `/Users/mac/.gemini/antigravity/scratch/switch-usbc-dp/bm92txx_kernel.c`).

### Key Functions in FW 22.0.0 `usb` `.text`

1. **Cable Insert Handler (`0x51880`):**
   - Checks `STATUS1` (`[x19, #0x1210]`): `bit 7` (`STATUS1_INSERT`) must be 1, `bit 12` (`STATUS1_SRC_MODE`) must be 0 (Sink mode).
   - Calls `0x51ef0` (Main PD/DP negotiation sequence).
   - If `0x51ef0` returns `1`: sets `[x19, #0xf4] = 1` (PD connected) and calls `0x50db0` (notify state change).

2. **Main PD/DP Negotiation (`0x51ef0`):**
   - `0x51f3c: bl 0x52100` — Waits for USB-PD PDO/RDO power contract.
   - `0x51f48: bl 0x523d0` — `SendDataRoleSwap` (`DR_SWAP_CMD 0x1818`).
     - **Gate 1 (`0x523ec`–`0x523fc`):** Checks `(STATUS1 & 0x300) == 0x200` (already DFP). If **already DFP**, returns error `0x45486` and aborts!
     - **Patch (`bypass_dr_swap_already_dfp`):** At `0x523fc`, replace `add w0, w0, #0x600` (`00 00 18 11`) → `mov w0, wzr` (`e0 03 1f 2a`).
   - `0x51fbc: bl 0x52540` — `DiscoverIdentity` + checks `VID == 0x057E` (`0x5262c`) & `PID == 0x2003/0x2014` (`0x52638`/`0x52644`) + Nintendo `EnterMode 0x057E`. Dell returns VID `0x413C`, so `0x52540` returns `0x4b286`.
     - **Gate 2 (`0x51fc0`):** `cbz w0, 0x52008` aborts before `EnterDisplayPortAltMode`.
     - **Patch (`bypass_dock_vid`):** At `0x51fc0`, replace `40 02 00 34` (`cbz w0, 0x52008`) → `12 00 00 14` (`b 0x52008`).
   - `0x5200c: bl 0x52760` — `EnterDisplayPortAltMode`:
     - `0x52774`–`0x5278c`: Only rejects Nintendo Charger (`VID 0x057E && PID 0x2014`); Dell passes.
     - `0x5279c`–`0x527c0`: Checks `CURRENT_PDO * CURRENT_RDO` power >= threshold (`15V * 3A = 45W` passes).
     - `0x5280c`: Sends `DP_ENTER_MODE_CMD (0x3131)`, reads `INCOMING_VDM_REG (0x50)` into `[x29, #0x18]`.
     - **Gate 3 (`0x52884`):** `tbnz w8, #0x13, 0x528a0` requires Pin Assignment D (bit 19), failing with `0x2086` on Pin C-only monitors.
     - **Patch (`bypass_dp_pin_d_req`):** At `0x52884`, replace `e8 00 98 37` → `07 00 00 14` (`b 0x528a0`).
     - **Patch (`force_dp_mode_c` at `0x528a0`):** Replace `d4 00 81 52` (`mov w20, #0x806`, Pin D) → `d4 80 80 52` (`mov w20, #0x406`, 4-lane Pin C).
     - `0x528d4`: Writes `w20` (`0x406`) to `OUTGOING_VDM_REG (0x60)`.
     - `0x528ec`: Sends `DP_CFG_AND_START_HPD_CMD (0x3636)`!
     - `0x52940`: Calls `0x53210` (reads BM92T36 DP status regs `0x18`, `0x1c`, `0x1d`).
   - `0x52064`–`0x52068`: Sets `[x19, #0xf5] = 1` (DP Alt Mode active flag).
   - **Gate 4 (`0x52070: bl 0x52980`):** Sends 3 Nintendo-only Cradle VDMs (`0x16`, `0x0b`, `0x18`). Fails on Dell and tears down connection at `0x52074`.
     - **Patch (`bypass_dock_vdm_query`):** At `0x52070`, replace `bl 0x52980` → `20 00 80 52` (`mov w0, #1`).

3. **`IPdSession::GetStatus` (`0x51a90`, called by `am` over `usb:pd` Cmd 2 to decide Handheld vs TV Mode!):**
   - `0x51ab4`: Copies `[x0, #0xf5]` (DP active) into `bit 8` (`0x100`) of status word `w8`.
   - `0x51b38`: Checks `VID == 0x057E`. On Dell (`!= 0x057E`), jumps to `0x51b88` which sets `w1 = 0` (`DeviceType = 0`, NOT a Dock!).
   - Also `0x535d0` (`IsCradleConnected`) checks `DeviceType in {1, 2, 4}` AND `bit 9 (0x200)`!
   - **Patch (`spoof_dock_on_dp_active` at `0x51b88`):** Replace `e1 03 1f 2a` (`mov w1, wzr`) → `01 21 08 53` (`ubfx w1, w8, #8, #1`). Sets `DeviceType = 1` (Dock) **if and only if** `bit 8` (DP active) is 1 (leaves normal chargers at `DeviceType = 0`).
   - **Patch (`spoof_dock_ready_bit9` at `0x51bc4`):** Inside the `w1 in {1,2,4}` block, replace `28 05 16 33` (`bfi w8, w9, #10, #2`) → `08 01 17 32` (`orr w8, w8, #0x200`) so `bit 9` (DockReady) is set.

All **7 `kUsbRules` for `15.0.0+`** match **uniquely (1 hit each)** on `usb-code-fw22.bin`.

---

## 4. Current Status

- **Phase 1 & 2 (tested on real Switch OLED FW 22.0.0):**
  - `usbdp-diag.log` confirmed `nvservices` (2 rules) and `usb` (4 rules) all reported `Patched (switch-frame-tap)`.
  - Monitor did not receive signal yet (because Phase 2 did not yet have `bypass_dr_swap_already_dfp`, `spoof_dock_on_dp_active`, `spoof_dock_ready_bit9`, or live `usb:pd` logging).
- **Phase 3 (built & copied to Switch SD card, awaiting live test result):**
  - Added the 3 new patches above + `PdMonitorThread` (logs `live[+Xs]: charger=... pd_ok=... pd_rc=... flags=... (dp=... dr=... src=... bit9=... devtype=...) ...mV ...mA vid=... pid=...` to `sdmc:/config/switch-frame-tap/usbdp-diag.log`).
  - Built `applet-mitm.nsp` (`469,250 bytes`) and copied to `/Volumes/SWITCH SD/atmosphere/contents/0100000000000C20/exefs.nsp`.

---

## 5. Next Debugging Steps (Decision Tree After Reading `usbdp-diag.log`)

When the user tests the Phase 3 build and shares `sdmc:/config/switch-frame-tap/usbdp-diag.log`, inspect the `live[+Xs]` lines:

1. **If `pd_ok=0` (`pd_rc != 0`):**
   - `usb:pd` session limit may be 2 (`ptm` + `am` already hold both).
   - Fallback: read the `usb` process's internal PD state struct directly via `svcDebugActiveProcess` + `svcReadDebugProcessMemory` (we already have `svcDebugActiveProcess` on `usb`!), or check `usb` `.bss` for the singleton pointer.

2. **If `pd_ok=1` and `dp=0` (`[x19, #0xf5] == 0`):**
   - `EnterDisplayPortAltMode` (`0x52760`) did **not** finish. Check where `0x51ef0` exited:
     - **Check `dr` (`(flags >> 2) & 3`):**
       - `dr=1` (UFP): `DR_SWAP_CMD (0x1818)` in `0x523d0` was rejected or timed out (check `0x524c4` `(status & 0x4370) == 0x4200` and why Dell rejected DR_SWAP — note Dell UltraSharp may expect Switch to already be DFP or may need `DR_SWAP` skipped/retried).
       - `dr=2` (DFP): `0x523d0` passed! Then the failure is inside `0x52760`:
         - Check `voltage_mv` / `current_ma`: if `< 39W` (`15V/2.6A`), `0x527bc` (`cmp w9, w8, lsr #1`) returned `0x1e86` (`low power`).
         - Otherwise `DP_ENTER_MODE_CMD (0x3131)` at `0x5280c` or `DP_CFG_AND_START_HPD_CMD (0x3636)` at `0x528ec` returned non-zero in `status & 0x70` (`0x5283c` or `0x5291c`).
         - **Critical check for `0x5280c` / `0x528a0`:** On some monitors, `0x406` (Pin C) is rejected if the monitor is in Dell `High Data Speed` (Pin D only, `0x806`) mode, OR `INCOMING_VDM_REG (0x50)` returns bit 18 = 0 / bit 19 = 1. Read `[x29, #0x18]` (or `0x50` register) or try toggling `DP Pin Assignment C (4-lane)` (note: currently the 6 bypass rules are gated on `PatchToggle::ForceDpModeC`; consider gating bypasses on `dp_monitor` directly so Pin D `0x806` can be tested independently!).

3. **If `pd_ok=1` and `dp=1`, `devtype=1`, `bit9=1`, Switch screen STILL stays on (does NOT enter TV Mode):**
   - `usb` succeeded! Now inspect **`am` (`010000000000001e`)** and **`vi` / `nvservices` (`0100000000000019`)**:
     - Does `am` also query `usb:pd:c` (`IPdCradleSession`) before switching to TV mode?
     - Does `nvservices` / Tegra SOR1 receive the **DP HPD** interrupt from BM92T36 after `0x3636`? Check `0x53210` (reads BM92T36 `0x18`/`0x1c`/`0x1d`) and `bm92txx_kernel.c` lines 720–850 for any extra BM92T36 register writes (`CONFIG1`/`CONFIG2`/`DP_STATUS`) required for HPD routing on Mariko/OLED.

4. **If Switch screen turns OFF (enters TV Mode) but Dell shows "No USB-C Signal":**
   - `am` switched to TV mode and `usb` entered DP Alt Mode, so the issue is DisplayPort link training / EDID / lane/bandwidth negotiation in `nvservices` (`0100000000000019`) or Pin C (`0x406`) vs Pin D (`0x806`) mismatch.
   - Try toggling Dell OSD `Display -> USB-C Prioritization` (`High Resolution` vs `High Data Speed`), and separate `ForceDpModeC` from the 6 bypass rules so both `0x406` and `0x806` can be tested.

---

## 6. Local Build & Test Commands (macOS Apple Silicon + Colima)

### Host Unit Tests (fast, no Docker needed)
```bash
cd tier4/applet-mitm/test
clang++ -std=c++20 -Wall -Wextra -I../source usbdp_test.cpp -o /tmp/usbdp_test && /tmp/usbdp_test
clang++ -std=c++20 -Wall -Wextra -I../source armfile_test.cpp -o /tmp/armfile_test && /tmp/armfile_test
```

### Incremental Local Switch Build (`applet-mitm.nsp`)
Pre-populated reference trees exist at `ref/libnx` and `ref/Atmosphere` (gitignored).
1. Sync edited files into `ref/Atmosphere/stratosphere/applet-mitm/`:
   ```bash
   cp tier4/applet-mitm/applet-mitm.json ref/Atmosphere/stratosphere/applet-mitm/
   cp tier4/applet-mitm/source/applet_mitm_usbdp* ref/Atmosphere/stratosphere/applet-mitm/source/
   ```
2. Start Colima:
   ```bash
   PATH="/opt/homebrew/bin:/usr/bin:/bin:/usr/sbin:/sbin" colima start --cpu 4 --memory 4 --vm-type vz --vz-rosetta
   ```
3. Build (MUST mount `ref/libnx` at `/libnx`, `ref/Atmosphere` at `/ams`, and use `-j1` on `applet-mitm` to avoid GCC 15.2 parallel LTO ICE `in return_token, at opts-common.cc:2188`):
   ```bash
   docker run --rm --platform linux/amd64 \
     -v "$(pwd)/ref/libnx:/libnx" \
     -v "$(pwd)/ref/Atmosphere:/ams" \
     devkitpro/devkita64:latest bash -lc \
     'make -C /libnx -j4 install && make -C /ams/stratosphere/applet-mitm -j1 ATMOSPHERE_CHECKED_LIBSTRATOSPHERE=1'
   ```
4. Output binary:
   `ref/Atmosphere/stratosphere/applet-mitm/out/nintendo_nx_arm64_armv8a/release/applet-mitm.nsp`
   Copy to SD card at: `/Volumes/SWITCH SD/atmosphere/contents/0100000000000C20/exefs.nsp`.
5. **Always stop Colima after building** (user preference):
   ```bash
   PATH="/opt/homebrew/bin:/usr/bin:/bin:/usr/sbin:/sbin" colima stop
   ```
