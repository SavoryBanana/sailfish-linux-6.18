# Pixel 1 (`sailfish`) — Mainline Linux 6.18 Bring-Up Guide

This document explains how **Linux 6.18 LTS** (`android17-6.18-lts`) boots **Android 17 QPR3** on the **Google Pixel 1 (`sailfish`, MSM8996 Pro / Snapdragon 821)** over untouched stock Android 10 `vendor_a`.

It is intended as a technical reference for maintainers and anyone porting this kernel to other **MSM8996 / MSM8996 Pro (Snapdragon 820 / 821)** devices (such as Pixel XL / `marlin`, OnePlus 3/3T, Xiaomi Mi 5/5s, LG G5/V20).

---

## 1. Boot Chain & Image Layout

Pixel 1 uses Qualcomm's LK (`aboot`) bootloader with a strict **32 MiB (`33,554,432` bytes)** `boot` partition limit.

1. **Embedded initramfs:** The bring-up rootfs (`out/initramfs_root/`) is compiled directly into the kernel `Image` via:
   ```text
   CONFIG_INITRAMFS_SOURCE="/tmp/sailfish_kernel/out/initramfs_root"
   ```
   compressed with XZ (`CONFIG_INITRAMFS_COMPRESSION_XZ=y`). A minimal `cpio.gz` stub is passed to `mkbootimg.py --ramdisk` to satisfy `aboot` without duplicating the ramdisk.
2. **Appended DTB with Qualcomm `0x2C` offset:** `arch/arm64/boot/Image` is padded to a 4 KiB page boundary, the DTB offset is written as a little-endian `u32` at header offset **`0x2C`**, and `msm8996pro-google-sailfish.dtb` is appended (`out/Image-dtb`).
3. **Android boot image (`v0`):** Packed via `tools/sailfish/mkbootimg.py` using non-overlapping stock Sailfish offsets:
   - `--base 0x80000000`
   - `--kernel_offset 0x00080000`
   - `--ramdisk_offset 0x02800000`
   - `--tags_offset 0x02600000`
   - `--pagesize 4096`

### Kernel Command Line
```text
console=ramoops0 androidboot.hardware=sailfish androidboot.debuggable=1
androidboot.selinux=permissive androidboot.veritymode=disabled
root=/dev/ram0 rw rdinit=/init init=/init
clk_ignore_unused firmware_class.path=/tools/firmware
iommu.passthrough=1 audit=0 kpti=off
```
- **`console=ramoops0`:** Captures early boot and crash logs in reserved RAM (`0x83500000`, 1 MiB) readable after reboot at `/sys/fs/pstore/console-ramoops-0`.
- **`clk_ignore_unused`:** Kept intentionally — removing it stalls CPU 1 (`rcu_preempt` stall) during `remoteproc1: powering up adsp` at late init.
- **`pd_ignore_unused` is omitted:** Split-testing confirmed unused power domains/GDSCs can safely power down at late init with zero `genpd` or peripheral errors.
- **`iommu.passthrough=1`:** Required with the current continuous-scanout / stock-vendor DMA bring-up setup.
- **`rdinit=/init init=/init`:** Boots into our static C init (`tools/sailfish/init.c`) before handing off to Android's second-stage `/init`.

---

## 2. Early Userspace & Android 17 Hand-Off (`tools/sailfish/init.c`)

Because stock Pixel 1 ships an Android 10 `vendor_a` partition and Android 17 QPR3 runs as a GSI on `system_a`, `init.c` bridges the gap before executing Android's `init`:

- Mounts `/system`, `/vendor`, `/data`, `/proc`, `/sys`, `/dev`, `debugfs`, and `pstore`.
- Stages firmware (`a530_*`, `qca6174` `bdwlan30.b82` → `board.bin`, Bluetooth `btfw32.tlv` / `btnv32.bin`) from stock `vendor_a`.
- Sets up read-only `/system` overlays (VINTF manifests/fragments for custom AIDL HALs, `ueventd.rc` permissions, `build.prop` props, `init.usb.configfs.rc`, `media_codecs.xml`, SELinux sha256 checksum sync).
- Bind-mounts our custom native C AIDL HAL binaries into `/system/bin/` and Mesa Freedreno/Turnip libraries + 32/64-bit `IMapper5`.
- Configures **2 GiB `lz4` ZRAM** (`page-cluster=0`, `vm.swappiness=100`).
- Sets up composite USB FunctionFS (`adb`, `mtp`, `ptp`) and hands off execution to Android.

---

## 3. Core Kernel & Device Tree Changes

Key hardware bring-up areas in the kernel tree:

| Area | Key Files | What It Solves |
| :--- | :--- | :--- |
| **Board DTS & OPPs** | `arch/arm64/boot/dts/qcom/msm8996pro-google-sailfish.dts` | Full Pixel 1 stock clocks (`1593.6` / `2150.4 MHz` CPU, `624 MHz` GPU; `652.8 MHz` & `2.25/2.34 GHz` deleted), `emmc-skin-thermal` & `cpu0..3-thermal` cooling maps |
| **Energy Aware Scheduling (EAS)** | `arch/arm64/boot/dts/qcom/msm8996pro-google-sailfish.dts` | Supplies read-only `opp-microwatt` curves for all 18 `cluster0_opp` + 25 `cluster1_opp` OPPs (required because `msm8996pro.dtsi` omits `opp-microvolt`, so `dev_pm_opp_of_register_em()` would otherwise fail silently) |
| **Display & Panel** | `drivers/gpu/drm/panel/panel-samsung-ea8064tg.c`, `drivers/gpu/drm/msm/disp/mdp5/*` | 1080×1920@60Hz command-mode AMOLED panel, hardware TE tearcheck, `PP_SYNC_WRCOUNT` & `max_clk` fixes |
| **GPU (Adreno 530)** | `drivers/gpu/drm/msm/adreno/a5xx_gpu.c`, `adreno_gpu.c`, `msm_gpu_devfreq.c` | Sets `a5xx_gpu->has_whereami = false` (prevents `adreno_wait_ring` stalls), wires `vdd_gfx` open-loop OPP regulator scaling up to `624 MHz`, tunes devfreq idle hold |
| **IOMMU / Clocks** | `drivers/iommu/arm/arm-smmu/arm-smmu-qcom.c`, `drivers/clk/qcom/mmcc-msm8996.c` | Continuous-scanout SMMU quirks & MMSS/GPU/Venus/CAMSS clock/GDSC handling |
| **Video & Camera** | `drivers/media/platform/qcom/venus/*`, `camss/*`, `drivers/media/i2c/imx*.c` | Venus v3 HW decode/encode, 36-bit DMA fallback, IMX378/IMX179 & LC898212XD lens |
| **Audio** | `sound/soc/qcom/qdsp6/*`, `sound/soc/codecs/tfa989x*` | TFA9891 speaker amp, `QUATERNARY_MI2S_RX`, Q6ASM/Q6Voice cellular call audio |
| **Modem / IPA / Storage** | `drivers/net/ipa/ipa_v2.c`, `drivers/dma/qcom/bam_dma.c`, `drivers/ufs/core/ufshcd.c` | Ported IPA v2.5 BAM driver, `UFS_IOCTL_QUERY` for RPMB, TrustZone `/dev/qseecom` compat |
| **Input & PMIC** | `drivers/input/rmi4/*`, `drivers/power/supply/qcom_smbb.c`, `drivers/leds/*` | Synaptics S3708AR touch, PMI8994 SMBCHG charging, haptics, LPG RGB, dual torch |
| **PCIe & Wi-Fi `s2idle`** | `drivers/gpu/drm/msm/msm_kms.c`, `drivers/pci/controller/dwc/pcie-qcom.c`, `drivers/net/wireless/ath/ath10k/wow.c` | Restores `drm_mode_config_helper_suspend()`, keeps PCIe ICC/RC up on `s2idle` with full host reinit (`deinit` → `init` → `setup_rc` → `start_link` → `wait_for_link`) when link drops, and returns `1` from `ath10k_wow_op_suspend()` so `cfg80211`/`mac80211` stops and restarts QCA6174 cleanly across `PERST#` |
| **Defconfig** | `arch/arm64/configs/sailfish_defconfig` | `LLVM=1`, ThinLTO, `CONFIG_ENERGY_MODEL=y`, `CONFIG_UCLAMP_TASK=y`, `CONFIG_ARM64_MTE` disabled (Kryo is ARMv8.0; `CONFIG_ARM64_TAGGED_ADDR_ABI=y` kept) |

---

## 4. Custom AIDL HALs (`tools/sailfish/`)

Native C HALs compiled with Android NDK r27c (`-Os -mcpu=kryo -flto -Wall -Wextra -Werror`) against `libbinder_ndk.so`:

- **`power_hal` (`IPower` V7 + ADPF):** `schedutil` (`rate_limit_us=4000` awake, `10000` sleep/`LOW_POWER`), `uclamp` profiles keeping gold parked on light UI boosts (`PROFILE_LAUNCH`, `PROFILE_INTERACTION`, `PROFILE_EXPENSIVE` with valid Pro OPPs), `PROFILE_SLEEP` screen-off caps (`902.4`/`691.2 MHz`, GPU `214 MHz`), UFS queue tuning (`add_random=0`, `read_ahead_kb=128`), and isolated virtual `sailfish_dt2w` `/dev/uinput` DT2W (status-bar DT2S disabled).
- **`sensors_hal` (`ISensors` V3):** STM32F411 Nanohub over `/dev/spidev0.0` (`757a000.spi`). Backs off to **`1000ms`** when screen is off (`250ms` if Proximity is active) and `50ms`/`300ms` screen-on to prevent 800 Hz SPI IRQ storms.
- **`composer_hal` & `gralloc_hal`:** DRM/MDP5 Composer3 with dynamic mode resolution (`hdisplay`/`vdisplay`), VBLANK VSYNC, and 32/64-bit `IMapper5` (`mapper.sailfish.so`).
- **`codec2_hal`, `audio_hal`, `camera_hal`, `fingerprint_hal`, `gatekeeper_hal`, `gnss_hal`, `radio_hal`, `usb_hal`, `health_hal`:** Bridge Android 17 AIDL interfaces directly to mainline Linux devices and stock QSEE/modem services.

---

## 5. Build, Flash & Debug Workflow

```bash
# Full build (builds init, kernel, DTB, and packs out/boot.img < 32 MiB)
./tools/sailfish/build.sh

# Rebuild a single HAL
./tools/sailfish/power_hal/build.sh
./tools/sailfish/sensors_hal/build.sh

# Non-destructive test boot (reboot returns to previous boot image)
adb -d reboot bootloader
fastboot boot out/boot.img

# Permanent flash
fastboot flash boot out/boot.img
fastboot reboot
```

> **Note:** `kbuild` does not always detect overwritten binaries inside `out/initramfs_root/`. If you replace a HAL binary without running `build.sh`, remove `usr/initramfs_data.cpio usr/initramfs_inc_data usr/initramfs_data.o` before rebuilding `Image`.

### Quick On-Device Checks
```bash
# Kernel & cmdline
adb -d shell 'uname -r; cat /proc/cmdline'

# EAS & CPU capacities (expected: 1, 758/1024, cpu0 & cpu2 in energy_model)
adb -d shell '
cat /proc/sys/kernel/sched_energy_aware
cat /sys/devices/system/cpu/cpu*/cpu_capacity
ls /sys/kernel/debug/energy_model/
'

# Previous crash / early boot log
adb -d shell 'tail -n 60 /sys/fs/pstore/console-ramoops-0'
```

---

## 6. Porting to Other MSM8996 / MSM8996 Pro Devices

This kernel and HAL stack can be used as a starting point for other **Snapdragon 820 / 821 (MSM8996 / MSM8996 Pro)** devices (e.g., Pixel XL `marlin`, OnePlus 3/3T, Xiaomi Mi 5/5s, LG G5/V20).

### What to Change Per Device

| Component | What to Adapt |
| :--- | :--- |
| **Device Tree** | Copy `arch/arm64/boot/dts/qcom/msm8996pro-google-sailfish.dts` (or use `msm8996.dtsi` for non-Pro Snapdragon 820) and adjust board regulators, GPIOs, panel node, touchscreen I2C address/interrupt, buttons, LEDs, and `reserved-memory` (`ramoops` address & size, modem/ADSP/TZ carveouts). |
| **CPU / GPU OPPs** | Keep `opp-supported-hw` matching your SoC's `speedbin_efuse`. Delete OPPs above your device's factory clocks and adjust `opp-microwatt` curves if your peak clocks differ (e.g., `2.34 GHz` CPU / `652.8 MHz` GPU on full-bin MSM8996 Pro). Verify GPU `opp-microvolt` against your board's stock `3.18` kernel before raising `vdd_gfx`. |
| **Display Panel & DSI** | Replace `drivers/gpu/drm/panel/panel-samsung-ea8064tg.c` with a driver matching your panel's init sequence, timings, and DSI topology (single vs dual DSI, command vs video mode). Update `xres`/`yres` in `tools/sailfish/setup_composer_sysfs.sh` (`composer_hal` reads DRM mode dynamically). |
| **Touchscreen** | Swap or configure your touch driver (`rmi4`, `focaltech`, `goodix`, etc.) in DTS & `sailfish_defconfig`. `power_hal` reads touchscreen bounds dynamically via `EVIOCGABS`. |
| **Boot Image Offsets & Cmdline** | Match `--base`, `--kernel_offset`, `--ramdisk_offset`, `--tags_offset`, `--pagesize`, and `boot` partition size limit to your device's bootloader (Qualcomm LK `0x2C` appended-DTB offset may vary on non-HTC/Google bootloaders). Update `androidboot.hardware=` and test `clk_ignore_unused` / `pd_ignore_unused` cleanly with `fastboot boot` first. |
| **Firmware & Init (`tools/sailfish/init.c`)** | Adjust partition paths (`/dev/block/...` or `vendor_a` layout), Wi-Fi board data (`bdwlan*.b*`), BT firmware (`btfw*`/`btnv*`), and modem/ADSP/Venus/GPU zap-shader paths for your device's stock `vendor` partition. |
| **Battery & Charging** | Update `qcom_smbb` / fuel-gauge / thermal curves for your battery capacity and PMIC (`pmi8994` vs `pmi8996`). |
| **Audio, Camera, Sensors & FP** | Adapt codec routing/amp driver (e.g., TFA989x vs other smart amps), camera sensor I2C drivers (`imx*`), Nanohub vs QMI sensors (if your device does not use an STM32F411 Nanohub), and fingerprint driver/TEE app. |

### Closest Example: Pixel XL (`marlin`)
`marlin` shares nearly all MSM8996 Pro hardware with `sailfish`. The main differences are:
1. **Display panel:** `1440×2560` AMOLED (different init sequence, timings, and DSI layout than `panel-samsung-ea8064tg.c`).
2. **Sysfs mock resolution:** Update `xres=1080` / `yres=1920` in `tools/sailfish/setup_composer_sysfs.sh`.
3. **Battery capacity:** `3450 mAh` vs `2770 mAh` on `sailfish`.

---

## 7. Known Open Items

- **`clk_ignore_unused`:** Still required until the specific clock needed during ADSP bring-up (`pwrcl_smux`, `perfcl_smux`, `cbf_pll_postdiv`, `mmagic_mdss_axi_clk`, etc.) is claimed or marked critical.

---

## 8. Bring-Up Timeline (Oct–Dec 2026)

| Date | Milestone | Key Commits |
| :--- | :--- | :--- |
| **Oct 22–23** | Initial `sailfish` DTS, `sailfish_defconfig`, `mkbootimg.py`, Qualcomm `0x2C` appended `Image-dtb` format, 4 GiB RAM & splash FB | `4a69f422e`, `e37033032`, `5c036e0a2` |
| **Oct 29–31** | First Linux 6.18 boot (display, UFS, USB shell), Synaptics touch, PMI8994 charging, native MMCC/DRM KMS AMOLED, Adreno 530 Freedreno with signed zap shader, BinderFS | `99510edb7`, `c2e5eeb39`, `105276714`, `dd4b8bea7`, `2ec61f612` |
| **Nov 5–8** | Android 17 userspace bring-up, Mesa Freedreno GLES, XZ-compressed embedded initramfs (`35M → 29M`), live BootAnimation rendering, auto-boot Android | `faf743ae2`, `2f7feec9e`, `6ba848d55`, `7394ebf2d`, `6e7e31802` |
| **Nov 13–20** | First boot to **Launcher3**, 60fps UI via BIMC interconnect & MDP5 DEVICE mode, Wi-Fi (QCA6174 OEM BDF), Bluetooth (`IBluetoothHci`) | `406ca535c`, `698fad7cb`, `9dc42cdf5`, `b0cdede99` |
| **Nov 27–28** | MPSS modem + IPA v2.5 + `IRadio` (data/voice/SMS), native Gralloc5/`IMapper5` + `IComposer3`, speaker/BT audio, Power HAL V7, VBLANK VSYNC, haptics, RGB LED, torch, MGLRU, ADPF, `624 MHz` GPU OPP | `ebe761ad8`, `c1c3fb896`, `15470d498`, `0f7bba0a0`, `67469769a`, `724642fed` |
| **Dec 2–3** | Dynamic ELF64 patching for universal Android 17 GSI, MDP5 TE tearcheck, IPA TX stall fix, PN551 NFC, merged **Linux 6.18.66**, GNSS + Q6Voice, Nanohub `ISensors` V3, seamless boot logo | `ecf8b92aa`, `ce55854cf`, `7276d500e`, `51f00d7fa`, `807fb7903`, `d1b382dbb` |
| **Dec 9–14** | Venus zero-copy Codec2 V3 (decode + H.264 encode), `/dev/qseecom` + UFS RPMB + HW Gatekeeper + FPC1020 fingerprint, IMX378/IMX179 cameras & LC898212XD lens, Mesa A530 hang fixes, DT2W/DT2S, `IHealth`, thermal FCC throttle | `d1ba17981`, `2bafb085c`, `4e785cce6`, `4e2755cad`, `aa2288e77`, `bc0843ada`, `0c5ed0ccb` |
| **Dec 25–28** | `VA_BITS_39`, ThinLTO, `-mtune=kryo`, `TEO` cpuidle, `BLK_WBT`, `emmc-skin-thermal` + GPU cooling map, Kryo+LTO hot-path HALs, `MODE_LOW_POWER`, USB DCP charging fixes | `a36ff3291`, `645bbaab1`, `183203ec6`, `8a26120d1`, `72f14b840` |
| **Dec 29–30** | Stock clocks (`2.15 GHz` / `624 MHz`), **real EAS via `opp-microwatt`**, `PROFILE_SLEEP`, DT2W always-on (`uinput`), DT2S disabled, `pd_ignore_unused` dropped, **`CONFIG_ARM64_MTE` disabled**, **ACK-to-ACK merge to Linux 6.18.70+** (`v0.2-stable`), Nanohub 800 Hz SPI drain fix, `swappiness=100`, balanced `power_hal` (`rate_limit_us=4000`), **working `s2idle` + clean Wi-Fi recovery** | `a0f0b9687`, `1be9da43d`, `45761aa43`, `1e4efbdd2` |
