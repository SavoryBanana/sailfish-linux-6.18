# Google Pixel (`sailfish`) — Linux 6.18 & Android 17

Mainline/ACK **Linux 6.18.70+** (`android17-6.18-lts`) board support, device tree, drivers, and native Android 17 AIDL HALs for the **Google Pixel 1 (`sailfish`, Snapdragon 821 / MSM8996 Pro)** running an **Android 17 QPR3 Beta 5 AOSP GSI** over untouched stock Android 10 `vendor_a`.

See [docs/BRINGUP.md](docs/BRINGUP.md) for a full technical walkthrough of how Linux 6.18 boots on `sailfish` (boot chain, cmdline, initramfs, kernel/DTS patches, custom AIDL HALs, debugging, and `marlin` porting notes).

## Hardware & System Status

| Component | Implementation | Status |
| :--- | :--- | :--- |
| **CPU & Scheduler** | Kryo 4-core (1.59 / 2.15 GHz), EEVDF + PELT + EAS, `schedutil`, `uclamp`, MGLRU | **Working** |
| **Power & Deep Sleep** | Mainline AIDL `IPower` V7 + ADPF `IPowerHintSession`, `CONFIG_PM_WAKELOCKS` & `PM_AUTOSLEEP` | **Working** |
| **GPU (3D)** | Adreno 530 (133–624 MHz with `vdd_gfx` OPP scaling), signed zap shader, Mesa 25.2.8 Freedreno (UBWC enabled), native Gralloc5/IMapper5 (128-byte YUV stride & 64 KiB `UCHE` guard) | **Working** |
| **Hardware Video Decode** | Qualcomm Venus v3 (`qcom-venus`, TrustZone PAS + SMMU), native AIDL V3 Codec2 HAL (`codec2_hal`) with zero-copy `V4L2_MEMORY_DMABUF` (1080p60 VP9 & 1080p50 H.264 verified) + 32-bit `ion_compat` for `mediaserver32` | **Working** |
| **Display & Composer** | MDP5 v1.7 + Samsung EA8064TG 1080×1920@60Hz AMOLED, hardware TE tearcheck, native AIDL Composer3 with 6-plane Hybrid/NV12 HW overlays & DRM VBLANK VSYNC | **Working** |
| **Touchscreen** | Synaptics S3708AR (`rmi4_i2c`), multi-touch & pressure | **Working** |
| **Cellular Data & Voice** | MDM/MSS modem (`qcom_q6v5_mss`), IPAv2 `rmnet_data0` mobile data, `sailfish_q6voice` (ADSP MVM/CVS/CVP) in-call voice audio, native AIDL `IRadio` | **Working** |
| **GPS / GNSS** | Modem QMI LOC over QRTR, native AIDL `IGnss` V8 | **Working** |
| **Sensors** | STM32F411 Nanohub over SPI (`blsp1_spi6`), native AIDL `ISensors` V3 (BMI160 Accel/Gyro, BMM150 Mag, BMP280 Baro, TMD4903 ALS/Prox + AOSP fused sensors) | **Working** |
| **Wi-Fi & Bluetooth** | QCA6174A (`ath10k_pci` + `hci_qca`), native AIDL `IBluetoothHci` & `IHostapd` | **Working** |
| **NFC** | NXP PN551 (`nxp-nci`), native AIDL `INfc` | **Working** |
| **Audio & Microphone** | WCD9335 + TFA989x speaker/earpiece/headphone output, built-in `DMIC2`/`DMIC5` mic, native AIDL `IAudio` | **Working** |
| **Haptics** | PMI8994 SPMI LRA (`qcom-spmi-haptics`), native AIDL `IVibrator` V2 | **Working** |
| **RGB LED & Flashlight** | PMI8994 LPG RGB (`leds-qcom-lpg`, AIDL `ILights` V2) & dual-channel rear torch (`leds-qcom-pmi8994-flash`, Quick Settings tile via `ICameraProvider`) | **Working** |
| **Battery & Charging** | PMI8994 SMBCHG + Fuel Gauge (`qcom_smbb`), 1.5A USB charging & monotonic SoC/voltage | **Working** |
| **Fingerprint (Pixel Imprint)** | FPC1020 (`fpc1020_tee` GPIO/IRQ + `/dev/uinput`), TrustZone `fpctzappfingerprint` over `/dev/qseecom` (`qseecom_compat` + `qseecomd` GPFS/RPMB), native AIDL V3 `IFingerprint` HAL | **Working** |
| **Storage, Security & Boot** | UFS 2.0 (`624000.ufshc` + `SG`/RPMB `UFS_IOCTL_QUERY`), TrustZone `/dev/qseecom` + `qseecomd` listeners, hardware-backed TrustZone `IGatekeeper`, read-only `/` for ART AOT, zero-repartition GMS `overlayfs`, direct Android boot, `adb reboot` / `bootloader` & 1 MB `ramoops` (`0x83500000`) | **Working** |

### Known Limitations / Remaining
- **Camera Capture (Rear IMX378 / Front IMX179):** `camera_hal` currently drives the Quick Settings flashlight; full V4L2 `qcom-camss` photo/video capture is not wired yet.

## Build & Flash

### Prerequisites (Ubuntu / Debian)
```bash
sudo apt install -y build-essential bison flex libssl-dev libelf-dev bc clang lld llvm gcc-aarch64-linux-gnu fastboot
```

### Build `out/boot.img`
```bash
./tools/sailfish/build.sh
```
Builds the static `/init` + initramfs, `sailfish_defconfig` kernel (`LLVM=1`, `CONFIG_WERROR=y`), DTB (`msm8996pro-google-sailfish.dtb`), and v0 `out/boot.img` (must stay `< 32 MiB`).

To rebuild individual native HALs in `tools/sailfish/<hal>/`:
```bash
./tools/sailfish/composer_hal/build.sh
./tools/sailfish/codec2_hal/build.sh
./tools/sailfish/power_hal/build.sh
./tools/sailfish/audio_hal/build.sh
./tools/sailfish/sensors_hal/build.sh
```

### Flash
```bash
# Flash Android 17 GSI once (if not already installed)
fastboot flash system out/system.img

# Flash kernel boot image
fastboot flash boot out/boot.img
fastboot reboot
```
