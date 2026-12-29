# USB-C DisplayPort Alt Mode — Morning Status (`phxdp`)

## 1. Honest Reality Check
- Physical screen lighting could **not** be run unattended overnight because:
  1. Reading/writing `PhxBringup` MMIO requires `sudo` (no passwordless ticket in this non-interactive session).
  2. Live `DP_AUX` / `DIG` link bring-up should be watched directly at the monitor so a power-gated register access never surprises you unattended.
- The system is clean, online, and unmodified (no kexts replaced, no reboot risk).

## 2. What Is 100% Hardware-Verified on This XingYao 14 (Strix Point / Radeon 880M)
- **Both USB-C ports are native DP Alt Mode** — no PD/EC/UCSI/USB4 driver required:
  - `usbc0-uniphyc` (`phy_id=2`, `dig_idx=2`, `hpd_idx=3`, `hpd_gpio_bit=16`):
    - Verified via live `DMCUB` `QUERY_DP_ALT(2)`:
      `is_usb=1  is_dp_alt_disable=0  is_dp4=1` (**full 4-lane DP Alt Mode**).
  - `usbc1-uniphyd` (`phy_id=3`, `dig_idx=3`, `hpd_idx=4`, `hpd_gpio_bit=24`):
    - Verified live hot-plug / hot-unplug flipping `DC_GPIO_HPD_Y` bit 24 (`0x01000001` ↔ `0x00000001`).
- **Bidirectional `DMCUB` mailbox (`INBOX1` + `OUTBOX1`) is 100% working**:
  - `INBOX1`: `base=0x80000000`, `size=0x2000`, `vram_off=0x1fc00000`
  - `CW4` bounds: `base=0x04000000`, `top=0x8400ffff`
  - `OUTBOX1` (moved inside `CW4` on a verified all-zero 1 KB block): `base=0x80008400`, `size=0x400`, `vram_off=0x1fc08400`
  - `OUTBOX1_ENABLE` (`type=71, enable=1`) succeeded (`rc=0 hdr=0x04000047`).
  - `DMUB_OUT_CMD__DP_AUX_REPLY` (`01 00 00 1c ...`) is actively returned by firmware.
- **Root cause of the two earlier resets**:
  - `DP_AUX3` (`0x5464..0x546A`) was power-gated; direct CPU reads/writes reset the APU. The crashing `dp_aux_probe` binary has been deleted.
- **Root cause of `DMUB_CMD__DP_AUX_ACCESS` returning `0x06`**:
  - Even after matching Linux `amdgpu` `dc/core/dc.c` (lines 6937–6981) byte-for-byte (`payload_bytes=0`, `timeout=0`), both `dpcd 2` (USB-C) and `dpcd 0` (built-in eDP control) returned `result=0x06` (`AUX_RET_ERROR_PROTOCOL_ERROR`).
  - This points to BIOS/GOP `DMCUB` not supporting legacy `AUX_CHANNEL_LEGACY_DDC` proxying directly.

## 3. What Was Built & Verified Tonight (`strix-src/userspace/phxdp/`)
Compiled cleanly with `clang -O2 -Wall -Wextra -Werror` and passes `./phxdp selftest`:
- `phxdp_common.h` — verified `dcn_3_5_0_offset.h` + `dmub_cmd.h` structs & XingYao 14 port map
- `phxdp_dmub.c` — `DMCUB_INBOX1` transport, `QUERY_DP_ALT`, DP `SET_PIXEL_CLOCK` / `DIGX_ENCODER` / `TX_CONTROL` builders
- `phxdp_aux.c` — `DMUB_CMD__DP_AUX_ACCESS` proxy, DPCD read/write, 128-byte EDID reader & parser
- `phxdp_direct_aux.c` — safety-guarded direct `DP_AUX2` (`0x5448..0x544E`) following `dce_aux.c` `acquire_engine()` (`AUX_EN`/`AUX_RESET`, checks `DOMAIN1_PG_STATUS`, refuses `DP_AUX3`)
- `phxdp_lt.c` — full VESA DisplayPort 1.4 Link Training engine (CR/TPS1, EQ/TPS2/TPS3/TPS4, swing/pre-emphasis)
- `phxdp_main.c` & `build.sh` — CLI + 100% offline mock unit tests (`selftest PASS`)

## 4. Next Steps Tomorrow Morning (No `#` comments for zsh)
1. Control test on eDP (already known safe & powered on):
```bash
sudo ./strix-src/userspace/phxdp/phxdp dpcd 0 --direct-aux
```
2. Try `DP_AUX2` (`UNIPHY_C`, gated by `DOMAIN1_PG_STATUS` check):
```bash
sudo ./strix-src/userspace/phxdp/phxdp dpcd 2 --direct-aux
```
3. Once `DPCD` reads cleanly, proceed to `phxdp train 2 --apply` and then attach the `HUBP1`/`OTG1`/`DIG2` pipe to `StrixAMDFBExt` (matching `phxhdmi_link.c`).
