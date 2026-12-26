#!/bin/bash
set -e

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REAL_KERNEL_DIR="$(cd "$SCRIPT_DIR/../.." && pwd)"
ln -sfn "$REAL_KERNEL_DIR" /tmp/sailfish_kernel
KERNEL_DIR="/tmp/sailfish_kernel"
cd -L "$KERNEL_DIR"

OUT_DIR="$KERNEL_DIR/out"
mkdir -p "$OUT_DIR"

echo "=== 1. Building Minimal Bring-up initramfs ==="
rm -rf "$OUT_DIR/initramfs_root"
mkdir -p "$OUT_DIR/initramfs_root"
clang -target aarch64-linux-gnu -static -O2 "$SCRIPT_DIR/init.c" -o "$OUT_DIR/initramfs_root/init"
chmod +x "$OUT_DIR/initramfs_root/init"

# Stage early GPU microcode in initramfs for early boot
mkdir -p "$OUT_DIR/initramfs_root/lib/firmware/qcom"
for fw in a530_pm4.fw a530_pfp.fw a530v3_gpmu.fw2; do
    if [ -f "/lib/firmware/qcom/$fw.zst" ]; then
        zstd -d -c "/lib/firmware/qcom/$fw.zst" > "$OUT_DIR/initramfs_root/lib/firmware/qcom/$fw"
        ln -sf "qcom/$fw" "$OUT_DIR/initramfs_root/lib/firmware/$fw"
    fi
done

# Copy any authentic OEM-extracted firmware from tools/sailfish/firmware
if [ -d "$SCRIPT_DIR/firmware" ] && [ "$(ls -A "$SCRIPT_DIR/firmware")" ]; then
    echo "[+] Staging device-specific firmware from $SCRIPT_DIR/firmware"
    cp -r "$SCRIPT_DIR/firmware/"* "$OUT_DIR/initramfs_root/lib/firmware/qcom/"
    for f in "$SCRIPT_DIR/firmware/"*; do
        base="$(basename "$f")"
        ln -sf "qcom/$base" "$OUT_DIR/initramfs_root/lib/firmware/$base"
    done
elif [ -f "/lib/firmware/qcom/apq8096/a530_zap.mbn.zst" ]; then
    zstd -d -c "/lib/firmware/qcom/apq8096/a530_zap.mbn.zst" > "$OUT_DIR/initramfs_root/lib/firmware/qcom/a530_zap.mdt"
    ln -sf "a530_zap.mdt" "$OUT_DIR/initramfs_root/lib/firmware/qcom/a530_zap.mbn"
    ln -sf "qcom/a530_zap.mdt" "$OUT_DIR/initramfs_root/lib/firmware/a530_zap.mdt"
    ln -sf "qcom/a530_zap.mbn" "$OUT_DIR/initramfs_root/lib/firmware/a530_zap.mbn"
fi

# Stage Android 17 graphics compatibility shims and manifests
# Set LEAN_BOOT=1 when pairing with out/vendor.img (moves Mesa + HALs out of initramfs)
LEAN_BOOT="${LEAN_BOOT:-0}"
echo "[+] Staging Android 17 graphics compatibility shims into initramfs (LEAN_BOOT=$LEAN_BOOT)"
mkdir -p "$OUT_DIR/initramfs_root/tools"
if [ "$LEAN_BOOT" != "1" ]; then
cp "$SCRIPT_DIR/egl_shim/libEGL_adreno_shim.so" "$OUT_DIR/initramfs_root/tools/libEGL_adreno_shim.so"
# Mesa Freedreno GLES driver (built + staged by tools/sailfish/mesa/stage_mesa.sh).
# When present, init.c prefers it over the mock EGL shim.
if [ -f "$SCRIPT_DIR/mesa/lib64/libgallium_dri.so" ]; then
    echo "[+] Staging Mesa Freedreno GLES libs"
    mkdir -p "$OUT_DIR/initramfs_root/tools/mesa"
    cp "$SCRIPT_DIR/mesa/lib64/"*.so "$OUT_DIR/initramfs_root/tools/mesa/"
fi
if [ -f "$SCRIPT_DIR/sdm_shim/libsdm_shim.c" ]; then
    echo "[+] Building minimal compat libsdm_shim.so (String8 + software KeyMint)"
    aarch64-linux-gnu-gcc -shared -fPIC -O2 -s -nostdlib -mno-outline-atomics "$SCRIPT_DIR/sdm_shim/libsdm_shim.c" -o "$SCRIPT_DIR/sdm_shim/libsdm_shim.so" -Wl,-z,max-page-size=4096
fi
if [ -f "$SCRIPT_DIR/sdm_shim/libsdm_shim.so" ]; then
    cp "$SCRIPT_DIR/sdm_shim/libsdm_shim.so" "$OUT_DIR/initramfs_root/tools/libsdm_shim.so"
fi
chmod +x "$SCRIPT_DIR/gralloc_hal/build.sh"
"$SCRIPT_DIR/gralloc_hal/build.sh"
cp "$SCRIPT_DIR/gralloc_hal/allocator_hal" "$OUT_DIR/initramfs_root/tools/allocator_hal"
chmod +x "$OUT_DIR/initramfs_root/tools/allocator_hal"
cp "$SCRIPT_DIR/gralloc_hal/mapper.sailfish.so" "$OUT_DIR/initramfs_root/tools/mapper.sailfish.so"
cp "$SCRIPT_DIR/gralloc_hal/mapper.sailfish.so.32" "$OUT_DIR/initramfs_root/tools/mapper.sailfish.so.32"
cp "$SCRIPT_DIR/gralloc_hal/gralloc.default.so" "$OUT_DIR/initramfs_root/tools/gralloc.default.so"
cp "$SCRIPT_DIR/gralloc_hal/gralloc.default.so.32" "$OUT_DIR/initramfs_root/tools/gralloc.default.so.32"
chmod +x "$SCRIPT_DIR/composer_hal/build.sh"
"$SCRIPT_DIR/composer_hal/build.sh"
cp "$SCRIPT_DIR/composer_hal/composer_hal" "$OUT_DIR/initramfs_root/tools/composer_hal"
chmod +x "$OUT_DIR/initramfs_root/tools/composer_hal"
chmod +x "$SCRIPT_DIR/audio_hal/build.sh"
"$SCRIPT_DIR/audio_hal/build.sh"
cp "$SCRIPT_DIR/audio_hal/audio_hal" "$OUT_DIR/initramfs_root/tools/audio_hal"
chmod +x "$OUT_DIR/initramfs_root/tools/audio_hal"
chmod +x "$SCRIPT_DIR/hostapd_hal/build.sh"
"$SCRIPT_DIR/hostapd_hal/build.sh"
cp "$SCRIPT_DIR/hostapd_hal/hostapd_hal" "$OUT_DIR/initramfs_root/tools/hostapd_hal"
chmod +x "$OUT_DIR/initramfs_root/tools/hostapd_hal"
if [ -f "$SCRIPT_DIR/adreno_utils/libadreno_utils.so" ]; then
    cp "$SCRIPT_DIR/adreno_utils/libadreno_utils.so" "$OUT_DIR/initramfs_root/tools/libadreno_utils.so"
fi
if [ ! -f "$SCRIPT_DIR/vdc_stub/vdc_stub" ]; then
    mkdir -p "$SCRIPT_DIR/vdc_stub"
    echo -e ".global _start\n.text\n_start:\n  mov x8, 93\n  mov x0, 0\n  svc 0\n" | aarch64-linux-gnu-gcc -x assembler -nostdlib -static -s -o "$SCRIPT_DIR/vdc_stub/vdc_stub" -
fi
cp "$SCRIPT_DIR/vdc_stub/vdc_stub" "$OUT_DIR/initramfs_root/tools/vdc_stub"
chmod +x "$OUT_DIR/initramfs_root/tools/vdc_stub"

mkdir -p "$SCRIPT_DIR/pause_stub"
# Call __NR_ppoll(NULL, 0, NULL, NULL, 0) (aarch64 syscall 73) so stubbed daemons
# sleep in TASK_INTERRUPTIBLE with 0% CPU instead of busy-looping on epoll_pwait (22).
echo -e ".global _start\n.text\n_start:\n1:\n  mov x0, 0\n  mov x1, 0\n  mov x2, 0\n  mov x3, 0\n  mov x4, 0\n  mov x8, 73\n  svc 0\n  b 1b\n" | aarch64-linux-gnu-gcc -x assembler -nostdlib -static -s -o "$SCRIPT_DIR/pause_stub/pause_stub" -
cp "$SCRIPT_DIR/pause_stub/pause_stub" "$OUT_DIR/initramfs_root/tools/pause_stub"
chmod +x "$OUT_DIR/initramfs_root/tools/pause_stub"

mkdir -p "$SCRIPT_DIR/wrap_preload"
aarch64-linux-gnu-gcc -nostdlib -static -s -O2 -o "$SCRIPT_DIR/wrap_preload/wrap_preload" "$SCRIPT_DIR/wrap_preload/wrap_preload.c"
cp "$SCRIPT_DIR/wrap_preload/wrap_preload" "$OUT_DIR/initramfs_root/tools/wrap_preload"
chmod +x "$OUT_DIR/initramfs_root/tools/wrap_preload"

"$SCRIPT_DIR/power_hal/build.sh"
cp "$SCRIPT_DIR/power_hal/power_hal" "$OUT_DIR/initramfs_root/tools/power_hal"
chmod +x "$OUT_DIR/initramfs_root/tools/power_hal"

chmod +x "$SCRIPT_DIR/health_hal/build.sh"
"$SCRIPT_DIR/health_hal/build.sh"
cp "$SCRIPT_DIR/health_hal/health_hal" "$OUT_DIR/initramfs_root/tools/health_hal"
chmod +x "$OUT_DIR/initramfs_root/tools/health_hal"

chmod +x "$SCRIPT_DIR/vibrator_hal/build.sh"
"$SCRIPT_DIR/vibrator_hal/build.sh"
cp "$SCRIPT_DIR/vibrator_hal/vibrator_hal" "$OUT_DIR/initramfs_root/tools/vibrator_hal"
chmod +x "$OUT_DIR/initramfs_root/tools/vibrator_hal"

chmod +x "$SCRIPT_DIR/usb_hal/build.sh"
"$SCRIPT_DIR/usb_hal/build.sh"
cp "$SCRIPT_DIR/usb_hal/usb_hal" "$OUT_DIR/initramfs_root/tools/usb_hal"
chmod +x "$OUT_DIR/initramfs_root/tools/usb_hal"

chmod +x "$SCRIPT_DIR/codec2_hal/build.sh"
"$SCRIPT_DIR/codec2_hal/build.sh"
cp "$SCRIPT_DIR/codec2_hal/codec2_hal" "$OUT_DIR/initramfs_root/tools/codec2_hal"
chmod +x "$OUT_DIR/initramfs_root/tools/codec2_hal"

chmod +x "$SCRIPT_DIR/fingerprint_hal/build.sh"
"$SCRIPT_DIR/fingerprint_hal/build.sh"
cp "$SCRIPT_DIR/fingerprint_hal/fingerprint_hal" "$OUT_DIR/initramfs_root/tools/fingerprint_hal"
chmod +x "$OUT_DIR/initramfs_root/tools/fingerprint_hal"

chmod +x "$SCRIPT_DIR/lights_hal/build.sh"
"$SCRIPT_DIR/lights_hal/build.sh"
cp "$SCRIPT_DIR/lights_hal/lights_hal" "$OUT_DIR/initramfs_root/tools/lights_hal"
chmod +x "$OUT_DIR/initramfs_root/tools/lights_hal"

chmod +x "$SCRIPT_DIR/camera_hal/build.sh"
"$SCRIPT_DIR/camera_hal/build.sh"
cp "$SCRIPT_DIR/camera_hal/camera_hal" "$OUT_DIR/initramfs_root/tools/camera_hal"
chmod +x "$OUT_DIR/initramfs_root/tools/camera_hal"

chmod +x "$SCRIPT_DIR/gatekeeper_hal/build.sh"
"$SCRIPT_DIR/gatekeeper_hal/build.sh"
cp "$SCRIPT_DIR/gatekeeper_hal/gatekeeper_hal" "$OUT_DIR/initramfs_root/tools/gatekeeper_hal"
chmod +x "$OUT_DIR/initramfs_root/tools/gatekeeper_hal"

chmod +x "$SCRIPT_DIR/nfc_hal/build.sh"
"$SCRIPT_DIR/nfc_hal/build.sh"
cp "$SCRIPT_DIR/nfc_hal/nfc_hal" "$OUT_DIR/initramfs_root/tools/nfc_hal"
chmod +x "$OUT_DIR/initramfs_root/tools/nfc_hal"

chmod +x "$SCRIPT_DIR/gnss_hal/build.sh"
"$SCRIPT_DIR/gnss_hal/build.sh"
cp "$SCRIPT_DIR/gnss_hal/gnss_hal" "$OUT_DIR/initramfs_root/tools/gnss_hal"
chmod +x "$OUT_DIR/initramfs_root/tools/gnss_hal"

chmod +x "$SCRIPT_DIR/sensors_hal/build.sh"
"$SCRIPT_DIR/sensors_hal/build.sh"
cp "$SCRIPT_DIR/sensors_hal/sensors_hal" "$OUT_DIR/initramfs_root/tools/sensors_hal"
chmod +x "$OUT_DIR/initramfs_root/tools/sensors_hal"

chmod +x "$SCRIPT_DIR/bluetooth_hal/build.sh"
"$SCRIPT_DIR/bluetooth_hal/build.sh"
cp "$SCRIPT_DIR/bluetooth_hal/bluetooth_hal" "$OUT_DIR/initramfs_root/tools/bluetooth_hal"
chmod +x "$OUT_DIR/initramfs_root/tools/bluetooth_hal"

chmod +x "$SCRIPT_DIR/rmtfs/build.sh"
"$SCRIPT_DIR/rmtfs/build.sh"
cp "$SCRIPT_DIR/rmtfs/sailfish_rmtfs" "$OUT_DIR/initramfs_root/tools/sailfish_rmtfs"
chmod +x "$OUT_DIR/initramfs_root/tools/sailfish_rmtfs"

chmod +x "$SCRIPT_DIR/radio_hal/build.sh"
"$SCRIPT_DIR/radio_hal/build.sh"
cp "$SCRIPT_DIR/radio_hal/sailfish_qmi_test" "$OUT_DIR/initramfs_root/tools/sailfish_qmi_test"
chmod +x "$OUT_DIR/initramfs_root/tools/sailfish_qmi_test"
cp "$SCRIPT_DIR/radio_hal/sailfish_radio_hal" "$OUT_DIR/initramfs_root/tools/sailfish_radio_hal"
chmod +x "$OUT_DIR/initramfs_root/tools/sailfish_radio_hal"
cp "$SCRIPT_DIR/android.hardware.radio.xml" "$OUT_DIR/initramfs_root/tools/android.hardware.radio.xml"

# Stage QCA6174 ath10k firmware & regulatory database under /tools/firmware (survives vendor mount)
# and symlink from /lib/firmware (early pre-mount fallback) without duplicating ~1.4 MB in initramfs.
mkdir -p "$OUT_DIR/initramfs_root/tools/firmware/ath10k/QCA6174/hw3.0" \
         "$OUT_DIR/initramfs_root/lib/firmware"
for fw in firmware-6.bin board.bin; do
    zstd -d -f -c "/lib/firmware/ath10k/QCA6174/hw3.0/$fw.zst" \
        > "$OUT_DIR/initramfs_root/tools/firmware/ath10k/QCA6174/hw3.0/$fw"
done
ln -sfn "/tools/firmware/ath10k" "$OUT_DIR/initramfs_root/lib/firmware/ath10k"
for reg in regulatory.db regulatory.db.p7s; do
    if [ -f "/lib/firmware/$reg" ]; then
        cp "/lib/firmware/$reg" "$OUT_DIR/initramfs_root/tools/firmware/$reg"
        ln -sf "/tools/firmware/$reg" "$OUT_DIR/initramfs_root/lib/firmware/$reg"
    fi
done

# Generate static RRO APK enabling Android 17 mainline wpa_supplicant in com.android.wifi.resources
python3 "$SCRIPT_DIR/wifi_overlay/build_wifi_overlay.py" "$OUT_DIR/initramfs_root/tools/SailfishWifiOverlay.apk"

cp "$SCRIPT_DIR/android.hardware.graphics.xml" "$OUT_DIR/initramfs_root/tools/android.hardware.graphics.xml"
cp "$SCRIPT_DIR/android.hardware.power.xml" "$OUT_DIR/initramfs_root/tools/android.hardware.power.xml"
cp "$SCRIPT_DIR/android.hardware.sensors.xml" "$OUT_DIR/initramfs_root/tools/android.hardware.sensors.xml"
cp "$SCRIPT_DIR/android.hardware.bluetooth.xml" "$OUT_DIR/initramfs_root/tools/android.hardware.bluetooth.xml"
cp "$SCRIPT_DIR/android.hardware.media.c2.xml" "$OUT_DIR/initramfs_root/tools/android.hardware.media.c2.xml"
cp "$SCRIPT_DIR/android.hardware.biometrics.fingerprint.xml" "$OUT_DIR/initramfs_root/tools/android.hardware.biometrics.fingerprint.xml"
cp "$SCRIPT_DIR/android.hardware.health.xml" "$OUT_DIR/initramfs_root/tools/android.hardware.health.xml"
fi # end LEAN_BOOT != 1

# Note: initramfs_root is embedded directly into the kernel Image via
# CONFIG_INITRAMFS_SOURCE (compressed with XZ). Provide a minimal valid
# cpio.gz stub for mkbootimg --ramdisk so Qualcomm aboot is satisfied
# without duplicating the 5 MB ramdisk a second time in boot.img.
(cd "$OUT_DIR/initramfs_root" && printf ".\n" | cpio -o -H newc --quiet | gzip -9 > "$OUT_DIR/initramfs.cpio.gz")

echo "=== 2. Configuring Kernel (sailfish_defconfig) ==="
make sailfish_defconfig ARCH=arm64 LLVM=1

echo "=== 3. Building Kernel Image & DTB ==="
make -j$(nproc) ARCH=arm64 LLVM=1 KCFLAGS="-mtune=kryo" Image qcom/msm8996pro-google-sailfish.dtb

echo "=== 4. Packaging Appended DTB (Image-dtb with Qualcomm 0x2C Offset) ==="
cp "$KERNEL_DIR/arch/arm64/boot/dts/qcom/msm8996pro-google-sailfish.dtb" "$OUT_DIR/msm8996pro-google-sailfish.dtb"

python3 -c "
import struct

with open('$KERNEL_DIR/arch/arm64/boot/Image', 'rb') as f:
    kdata = bytearray(f.read())

with open('$OUT_DIR/msm8996pro-google-sailfish.dtb', 'rb') as f:
    dtbdata = f.read()

# Pad kernel to page boundary
pad = 4096 - (len(kdata) % 4096)
if pad != 4096:
    kdata += b'\x00' * pad

dtb_offset = len(kdata)

# Write dtb_offset at 0x2C (Qualcomm LK DTB_OFFSET macro)
struct.pack_into('<I', kdata, 0x2C, dtb_offset)

image_dtb = kdata + dtbdata

with open('$OUT_DIR/Image-dtb', 'wb') as f:
    f.write(image_dtb)

print(f'[+] Created Image-dtb ({len(image_dtb)} bytes, DTB at offset {dtb_offset:#x})')
"

echo "=== 5. Packaging boot.img (Stock Sailfish Non-Overlapping Offsets) ==="
python3 "$SCRIPT_DIR/mkbootimg.py" \
  --kernel "$OUT_DIR/Image-dtb" \
  --ramdisk "$OUT_DIR/initramfs.cpio.gz" \
  --base 0x80000000 \
  --kernel_offset 0x00080000 \
  --ramdisk_offset 0x02800000 \
  --tags_offset 0x02600000 \
  --pagesize 4096 \
  --cmdline "console=ramoops0 androidboot.hardware=sailfish androidboot.debuggable=1 androidboot.selinux=permissive androidboot.veritymode=disabled root=/dev/ram0 rw rdinit=/init init=/init clk_ignore_unused pd_ignore_unused firmware_class.path=/tools/firmware iommu.passthrough=1 audit=0 kpti=off" \
  -o "$OUT_DIR/boot.img"

echo "=== Build Complete: out/boot.img ($(ls -lh "$OUT_DIR/boot.img" | awk '{print $5}')) ==="
