# Google Pixel (`sailfish`) — Mainline Linux 6.18 & Android 17

[![Kernel](https://img.shields.io/badge/Linux-6.18.70%2B%20ACK-blue?logo=linux)](https://github.com/SavoryBanana/sailfish-linux-6.18)
[![Android](https://img.shields.io/badge/Android-17%20QPR3-3DDC84?logo=android)](https://github.com/SavoryBanana/sailfish-linux-6.18)
[![Mesa](https://img.shields.io/badge/Mesa-25.2.8%20Freedreno%20(64%2B32--bit)-orange)](https://github.com/SavoryBanana/sailfish-linux-6.18)
[![HALs](https://img.shields.io/badge/HALs-18%20Mainline%20AIDL-brightgreen)](https://github.com/SavoryBanana/sailfish-linux-6.18)

Mainline/ACK **Linux 6.18.70+** (`android17-6.18-lts`) board support, device tree, drivers, **18 open-source Android 17 AIDL HALs**, and a clean **Android 17 `vendor.img` builder** for the **Google Pixel 1 (`sailfish`, Snapdragon 821 / MSM8996 Pro)** — running Android 17 QPR3 with **zero legacy Android 10 HIDL vendor services** and **zero proprietary Qualcomm GPU blobs**.

See [docs/BRINGUP.md](docs/BRINGUP.md) for a full technical walkthrough of how Linux 6.18 boots on `sailfish` (boot chain, cmdline, initramfs, kernel/DTS patches, custom AIDL HALs, debugging, MSM8996/8996Pro porting notes, and bring-up timeline).

---

## Highlights

- **Clean Android 17 `vendor.img`** — drops stock Android 10 vendor usage from `248 MiB (86%)` down to **`60 MiB (23%)`**, with **zero legacy HIDL services** and only hardware firmware + 4 tiny TrustZone QSEECom client libs (`150 KB`).
- **Lean `boot.img` (`26 MiB`)** — `LEAN_BOOT=1` stages HALs directly on `/vendor` while keeping fallback support for stock `vendor_a`.
- **Full 64-bit & 32-bit Mesa 25.2.8 Freedreno** — open-source Adreno 530 GLES 3.1 (UBWC enabled, sub-4-byte MSAA fix, clean `s2idle` suspend/resume & zap-shader recovery).
- **Complete Camera Stack** — Rear 12.3 MP IMX378 + Front IMX179 over mainline V4L2 `qcom-camss`, `lc898212xd` VCM autofocus + tap-to-focus, 4× digital zoom, and hardware Venus 1080p H.264 video recording.
- **LineageOS 24 Ready** — companion device & minimal vendor trees available for native custom ROM builds.

---

## Hardware & System Status

| Subsystem | Implementation | Status |
| :--- | :--- | :---: |
| **CPU & Scheduler** | Kryo 4-core (1.59 / 2.15 GHz), EEVDF + PELT + EAS, `schedutil`, `uclamp`, MGLRU | ✅ |
| **Power & Gestures** | Mainline AIDL `IPower` V7 + ADPF `IPowerHintSession`, **DT2W** (`uinput`), `PM_AUTOSLEEP`, working **`s2idle`** (6/6 clean wakes, PCIe host reinit + clean `ath10k` non-WoW suspend/resume) | ✅ |
| **GPU (3D)** | Adreno 530 (133–624 MHz, `vdd_gfx` OPP), **Mesa 25.2.8 Freedreno (64+32-bit)**, Gralloc5 / IMapper5, `s2idle` & recovery zap-shader reload | ✅ |
| **Display & Composer** | MDP5 v1.7 + Samsung EA8064TG 1080×1920@60Hz AMOLED, HW TE tearcheck, AIDL `IComposer3` (6-plane HW overlays, live blurs) | ✅ |
| **Camera & Autofocus** | Rear IMX378 (12.3 MP) + Front IMX179 (`qcom-camss`), `lc898212xd` VCM CDAF + tap-to-focus, 4× zoom, 1080p H.264 video, rear torch (`ICameraProvider` V3) | ✅ |
| **Video Codec (HW)** | Qualcomm Venus v3 (`qcom-venus`), AIDL V3 Codec2 HAL (`c2.qcom` AVC/HEVC/VP9/VP8 decode + AVC encode, zero-copy DMA-BUF) | ✅ |
| **Touchscreen** | Synaptics S3708AR (`rmi4_i2c`), multi-touch, pressure & wake/sleep gestures | ✅ |
| **Audio & Mic** | WCD9335 + TFA989x speaker/earpiece/headphone, `DMIC2`/`DMIC5`, AIDL `IAudio` V5 + BT audio | ✅ |
| **Wi-Fi & Bluetooth** | QCA6174A (`ath10k_pci` + `hci_qca`), AIDL `IBluetoothHci` & `IHostapd` | ✅ |
| **Cellular & Voice** | MDM/MSS modem (`qcom_q6v5_mss`), IPAv2 `rmnet_data0`, `sailfish_q6voice` (MVM/CVS/CVP), `sailfish_rmtfs`, AIDL `IRadio` | ✅ |
| **GPS / GNSS** | Modem QMI LOC over QRTR, AIDL `IGnss` V8 | ✅ |
| **NFC** | NXP PN551 (`nxp-nci`), AIDL `INfc` | ✅ |
| **Sensors** | STM32F411 Nanohub over SPI (`blsp1_spi6`), AIDL `ISensors` (BMI160, BMM150, BMP280, TMD4903) | ✅ |
| **Battery & Charging** | PMI8994 SMBCHG + Fuel Gauge (`qcom_smbb`), 1.5A USB charging, mainline AIDL `IHealth/default` | ✅ |
| **Fingerprint & Security** | FPC1020 + TrustZone `fpctzappfingerprint` & `gatekeeper.msm8996.so` over `/dev/qseecom`, AIDL `IFingerprint` V3 & `IGatekeeper` | ✅ |
| **Haptics & LEDs** | PMI8994 SPMI LRA (`qcom-spmi-haptics`, AIDL `IVibrator` V2) & LPG RGB LED (AIDL `ILights` V2) | ✅ |
| **Storage & USB** | UFS 2.0 (`624000.ufshc`), persistent `/data`, zero-repartition GMS `overlayfs`, ConfigFS USB/ADB (`IUsb`), 1 MiB `ramoops` | ✅ |

---
## Build & Flash

### Prerequisites (Ubuntu / Debian)
```bash
sudo apt install -y build-essential bison flex libssl-dev libelf-dev bc \
    clang lld llvm gcc-aarch64-linux-gnu e2fsprogs fakeroot \
    android-sdk-libsparse-utils fastboot zstd python3
```

### 1. Build Clean Android 17 `out/vendor.img` (Recommended)
Back up your stock `vendor_a` once (`adb root && adb pull /dev/block/bootdevice/by-name/vendor_a ~/Desktop/vendor_a_stock.img`), then build the clean 60 MiB sparse Android 17 vendor image:
```bash
./tools/sailfish/build_vendor.sh ~/Desktop/vendor_a_stock.img
```

### 2. Build `out/boot.img`
```bash
# Lean boot image (~26 MiB, pairs with out/vendor.img)
LEAN_BOOT=1 ./tools/sailfish/build.sh

# Or standalone boot image (~30 MiB, works on untouched stock vendor_a)
./tools/sailfish/build.sh
```

### 3. Flash
```bash
adb -d reboot bootloader
fastboot flash boot out/boot.img
fastboot flash vendor out/vendor.img   # first time or after vendor updates
fastboot reboot
```

---

## LineageOS / Custom ROM Repositories

To build a native LineageOS 24 / AOSP ROM for `sailfish` using this mainline Linux 6.18 kernel:

- **Kernel:** [`SavoryBanana/sailfish-linux-6.18`](https://github.com/SavoryBanana/sailfish-linux-6.18) (`kernel/google/sailfish`)
- **Device Tree:** [`SavoryBanana/android_device_google_sailfish`](https://github.com/SavoryBanana/android_device_google_sailfish) (`device/google/sailfish`)
- **Minimal Vendor Tree:** [`SavoryBanana/proprietary_vendor_google_sailfish`](https://github.com/SavoryBanana/proprietary_vendor_google_sailfish) (`vendor/google/sailfish`)

---

## Repository Layout

```text
arch/arm64/boot/dts/qcom/msm8996pro-google-sailfish.dts  # Mainline Sailfish DTS
arch/arm64/configs/sailfish_defconfig                    # Kernel config
drivers/media/i2c/lc898212xd.c                           # Rear VCM autofocus driver
tools/sailfish/
├── build.sh               # Kernel + initramfs + boot.img builder (LEAN_BOOT=1)
├── build_vendor.sh        # Clean Android 17 vendor.img builder
├── init.c                 # Early bringup init & Android container setup
├── mesa/{lib64,lib}/      # Mesa 25.2.8 Freedreno (64-bit + 32-bit)
└── *_hal/                 # 18 mainline AIDL HALs, rmtfs & radio_hal
```
