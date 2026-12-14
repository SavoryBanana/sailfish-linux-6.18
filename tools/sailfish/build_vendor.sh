#!/usr/bin/env bash
# Build a clean Android 17 vendor.img (300 MiB sparse ext4) for Google Pixel (sailfish).
# Extracts only required firmware/selinux/keylayout files from stock vendor_a_stock.img,
# drops all legacy Android 10 HIDL HALs & proprietary GPU/SDM/camera blobs, and stages
# Mesa 25.2.8 Freedreno + all 18 mainline AIDL HALs + Gralloc 5 + clean configs.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REAL_REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
ln -sfn "$REAL_REPO_ROOT" /tmp/sailfish_kernel
REPO_ROOT="/tmp/sailfish_kernel"
OUT_DIR="$REPO_ROOT/out"
VROOT="$OUT_DIR/vendor_root"
STOCK_VENDOR="${1:-$HOME/Desktop/vendor_a_stock.img}"
VENDOR_SIZE_BYTES=314572800 # 300 MiB exact size of /dev/block/bootdevice/by-name/vendor_a

if [ ! -f "$STOCK_VENDOR" ]; then
    echo "ERROR: Stock vendor backup not found at $STOCK_VENDOR"
    echo "Usage: $0 [/path/to/vendor_a_stock.img]"
    exit 1
fi

mkdir -p "$OUT_DIR"
rm -rf "$VROOT"
mkdir -p "$VROOT"/{bin/hw,etc/init,etc/vintf/manifest,lib/egl,lib/hw,lib64/egl,lib64/hw,odm,overlay,sailfish/firmware/ath10k/QCA6174/hw3.0}

echo "=== 1. Extracting required stock firmware, selinux, keylayouts & base props ==="
debugfs -R "rdump /firmware $VROOT" "$STOCK_VENDOR" >/dev/null
debugfs -R "rdump /etc/selinux $VROOT/etc" "$STOCK_VENDOR" >/dev/null
debugfs -R "rdump /etc/permissions $VROOT/etc" "$STOCK_VENDOR" >/dev/null
debugfs -R "rdump /usr $VROOT" "$STOCK_VENDOR" >/dev/null
debugfs -R "dump /build.prop $VROOT/build.prop" "$STOCK_VENDOR" >/dev/null
debugfs -R "dump /default.prop $VROOT/default.prop" "$STOCK_VENDOR" >/dev/null 2>&1 || true
debugfs -R "dump /ueventd.rc $VROOT/ueventd.rc" "$STOCK_VENDOR" >/dev/null
debugfs -R "dump /etc/fstab.sailfish $VROOT/etc/fstab.sailfish" "$STOCK_VENDOR" >/dev/null
debugfs -R "dump /etc/init/init.rc $VROOT/etc/init/init.rc" "$STOCK_VENDOR" >/dev/null
debugfs -R "dump /etc/init/init.usb.rc $VROOT/etc/init/init.usb.rc" "$STOCK_VENDOR" >/dev/null
debugfs -R "dump /etc/vintf/compatibility_matrix.xml $VROOT/etc/vintf/compatibility_matrix.xml" "$STOCK_VENDOR" >/dev/null 2>&1 || true
debugfs -R "dump /etc/public.libraries.txt $VROOT/etc/public.libraries.txt" "$STOCK_VENDOR" >/dev/null 2>&1 || true
debugfs -R "dump /overlay/framework-res__auto_generated_rro_vendor.apk $VROOT/overlay/framework-res__auto_generated_rro_vendor.apk" "$STOCK_VENDOR" >/dev/null 2>&1 || true
debugfs -R "rdump /etc/default-permissions $VROOT/etc" "$STOCK_VENDOR" >/dev/null 2>&1 || true
debugfs -R "rdump /etc/seccomp_policy $VROOT/etc" "$STOCK_VENDOR" >/dev/null 2>&1 || true
for f in media_codecs.xml media_codecs_google_audio.xml media_codecs_google_telephony.xml \
         media_codecs_google_video.xml media_codecs_performance.xml \
         audio_policy_configuration.xml audio_policy_volumes_drc.xml \
         a2dp_audio_policy_configuration.xml a2dp_in_audio_policy_configuration.xml \
         bluetooth_audio_policy_configuration.xml hearing_aid_audio_policy_configuration.xml \
         r_submix_audio_policy_configuration.xml usb_audio_policy_configuration.xml; do
    debugfs -R "dump /etc/$f $VROOT/etc/$f" "$STOCK_VENDOR" >/dev/null 2>&1 || true
done
# TrustZone QSEECom client libs for mainline fingerprint & gatekeeper AIDL HALs
for f in lib64/libQSEEComAPI.so lib64/lib_fpc_tac_shared.so \
         lib64/hw/fingerprint.sailfish.so lib64/hw/gatekeeper.msm8996.so; do
    debugfs -R "dump /$f $VROOT/$f" "$STOCK_VENDOR" >/dev/null 2>&1 || true
done
touch "$VROOT/bin/vndservicemanager"
chmod 755 "$VROOT/bin/vndservicemanager"
mkdir -p "$VROOT/firmware" "$VROOT/etc/selinux" "$VROOT/etc/permissions" "$VROOT/usr"

# Filter legacy Mifare permission XMLs & add mainline Sailfish feature declarations
rm -f "$VROOT/etc/permissions/"*mifare* 2>/dev/null || true
cat > "$VROOT/etc/permissions/sailfish_bluetooth_features.xml" << 'EOF'
<?xml version="1.0" encoding="utf-8"?>
<permissions>
    <feature name="android.hardware.bluetooth" />
    <feature name="android.hardware.bluetooth_le" />
</permissions>
EOF
cat > "$VROOT/etc/permissions/sailfish_telephony_features.xml" << 'EOF'
<?xml version="1.0" encoding="utf-8"?>
<permissions>
    <feature name="android.hardware.telephony" />
    <feature name="android.hardware.telephony.radio.access" />
    <feature name="android.hardware.telephony.subscription" />
    <feature name="android.hardware.telephony.calling" />
    <feature name="android.hardware.telephony.data" />
    <feature name="android.hardware.telephony.messaging" />
    <feature name="android.hardware.telephony.gsm" />
</permissions>
EOF
cat > "$VROOT/etc/permissions/sailfish_nfc_features.xml" << 'EOF'
<?xml version="1.0" encoding="utf-8"?>
<permissions>
    <feature name="android.hardware.nfc" />
    <feature name="android.hardware.nfc.hce" />
    <feature name="android.hardware.nfc.hcef" />
</permissions>
EOF
cat > "$VROOT/etc/permissions/sailfish_unavailable_features.xml" << 'EOF'
<?xml version="1.0" encoding="utf-8"?>
<permissions>
    <unavailable-feature name="android.hardware.nfc.uicc" />
    <unavailable-feature name="android.hardware.nfc.ese" />
    <unavailable-feature name="com.nxp.mifare" />
    <unavailable-feature name="android.hardware.telephony.ims" />
</permissions>
EOF

# Stage QCA6174 ath10k firmware & regulatory DB
for fw in firmware-6.bin board.bin; do
    if [ -f "/lib/firmware/ath10k/QCA6174/hw3.0/$fw.zst" ]; then
        zstd -d -f -c "/lib/firmware/ath10k/QCA6174/hw3.0/$fw.zst" \
            > "$VROOT/sailfish/firmware/ath10k/QCA6174/hw3.0/$fw"
    fi
done
for reg in regulatory.db regulatory.db.p7s; do
    if [ -f "/lib/firmware/$reg" ]; then
        cp "/lib/firmware/$reg" "$VROOT/sailfish/firmware/$reg"
    fi
done

# Overlay any OEM-extracted firmware from tools/sailfish/firmware
if [ -d "$SCRIPT_DIR/firmware" ] && [ "$(ls -A "$SCRIPT_DIR/firmware")" ]; then
    cp -f "$SCRIPT_DIR/firmware/"* "$VROOT/firmware/"
fi

echo "=== 2. Building & staging all 18 mainline AIDL HALs, Mesa Freedreno & Gralloc 5 ==="
for hal in gralloc_hal composer_hal audio_hal hostapd_hal power_hal vibrator_hal \
           usb_hal codec2_hal fingerprint_hal lights_hal camera_hal gatekeeper_hal \
           nfc_hal gnss_hal sensors_hal bluetooth_hal health_hal rmtfs radio_hal; do
    if [ -x "$SCRIPT_DIR/$hal/build.sh" ]; then
        "$SCRIPT_DIR/$hal/build.sh"
    fi
done

# Build compat helpers
if [ -f "$SCRIPT_DIR/sdm_shim/libsdm_shim.c" ]; then
    aarch64-linux-gnu-gcc -shared -fPIC -O2 -s -nostdlib -mno-outline-atomics \
        "$SCRIPT_DIR/sdm_shim/libsdm_shim.c" -o "$SCRIPT_DIR/sdm_shim/libsdm_shim.so" \
        -Wl,-z,max-page-size=4096
fi
mkdir -p "$SCRIPT_DIR/wrap_preload"
aarch64-linux-gnu-gcc -nostdlib -static -s -O2 \
    -o "$SCRIPT_DIR/wrap_preload/wrap_preload" "$SCRIPT_DIR/wrap_preload/wrap_preload.c"

# Stage Mesa Freedreno (64-bit + 32-bit) directly into /vendor/lib64/egl & /vendor/lib/egl
cp "$SCRIPT_DIR/mesa/lib64/"*.so "$VROOT/lib64/egl/"
if [ -d "$SCRIPT_DIR/mesa/lib" ]; then
    cp "$SCRIPT_DIR/mesa/lib/"*.so "$VROOT/lib/egl/"
fi
if [ -f "$SCRIPT_DIR/adreno_utils/libadreno_utils.so" ]; then
    cp "$SCRIPT_DIR/adreno_utils/libadreno_utils.so" "$VROOT/sailfish/libadreno_utils.so"
    cp "$SCRIPT_DIR/adreno_utils/libadreno_utils.so" "$VROOT/lib64/libadreno_utils.so"
fi

# Stage Gralloc 5 mappers
cp "$SCRIPT_DIR/gralloc_hal/mapper.sailfish.so" "$VROOT/sailfish/mapper.sailfish.so"
cp "$SCRIPT_DIR/gralloc_hal/mapper.sailfish.so.32" "$VROOT/sailfish/mapper.sailfish.so.32"
cp "$SCRIPT_DIR/gralloc_hal/gralloc.default.so" "$VROOT/sailfish/gralloc.default.so"
cp "$SCRIPT_DIR/gralloc_hal/gralloc.default.so.32" "$VROOT/sailfish/gralloc.default.so.32"
cp "$SCRIPT_DIR/gralloc_hal/mapper.sailfish.so" "$VROOT/lib64/hw/mapper.sailfish.so"
cp "$SCRIPT_DIR/gralloc_hal/mapper.sailfish.so.32" "$VROOT/lib/hw/mapper.sailfish.so"
cp "$SCRIPT_DIR/gralloc_hal/gralloc.default.so" "$VROOT/lib64/hw/gralloc.default.so"
cp "$SCRIPT_DIR/gralloc_hal/gralloc.default.so.32" "$VROOT/lib/hw/gralloc.default.so"

# Stage all HAL binaries & support tools into /vendor/sailfish/
cp "$SCRIPT_DIR/egl_shim/libEGL_adreno_shim.so" "$VROOT/sailfish/"
cp "$SCRIPT_DIR/sdm_shim/libsdm_shim.so" "$VROOT/sailfish/"
cp "$SCRIPT_DIR/sdm_shim/libsdm_shim.so" "$VROOT/lib64/libsdm_shim.so"
cp "$SCRIPT_DIR/wrap_preload/wrap_preload" "$VROOT/sailfish/"
cp "$SCRIPT_DIR/vdc_stub/vdc_stub" "$VROOT/sailfish/"
cp "$SCRIPT_DIR/pause_stub/pause_stub" "$VROOT/sailfish/"

cp "$SCRIPT_DIR/gralloc_hal/allocator_hal" "$VROOT/sailfish/"
cp "$SCRIPT_DIR/composer_hal/composer_hal" "$VROOT/sailfish/"
cp "$SCRIPT_DIR/audio_hal/audio_hal" "$VROOT/sailfish/"
cp "$SCRIPT_DIR/hostapd_hal/hostapd_hal" "$VROOT/sailfish/"
cp "$SCRIPT_DIR/power_hal/power_hal" "$VROOT/sailfish/"
cp "$SCRIPT_DIR/vibrator_hal/vibrator_hal" "$VROOT/sailfish/"
cp "$SCRIPT_DIR/usb_hal/usb_hal" "$VROOT/sailfish/"
cp "$SCRIPT_DIR/codec2_hal/codec2_hal" "$VROOT/sailfish/"
cp "$SCRIPT_DIR/fingerprint_hal/fingerprint_hal" "$VROOT/sailfish/"
cp "$SCRIPT_DIR/lights_hal/lights_hal" "$VROOT/sailfish/"
cp "$SCRIPT_DIR/camera_hal/camera_hal" "$VROOT/sailfish/"
cp "$SCRIPT_DIR/gatekeeper_hal/gatekeeper_hal" "$VROOT/sailfish/"
cp "$SCRIPT_DIR/nfc_hal/nfc_hal" "$VROOT/sailfish/"
cp "$SCRIPT_DIR/gnss_hal/gnss_hal" "$VROOT/sailfish/"
cp "$SCRIPT_DIR/sensors_hal/sensors_hal" "$VROOT/sailfish/"
cp "$SCRIPT_DIR/bluetooth_hal/bluetooth_hal" "$VROOT/sailfish/"
cp "$SCRIPT_DIR/health_hal/health_hal" "$VROOT/sailfish/"
cp "$SCRIPT_DIR/rmtfs/sailfish_rmtfs" "$VROOT/sailfish/"
cp "$SCRIPT_DIR/radio_hal/sailfish_qmi_test" "$VROOT/sailfish/"
cp "$SCRIPT_DIR/radio_hal/sailfish_radio_hal" "$VROOT/sailfish/"

# Stage Wi-Fi RRO APK & VINTF XML fragments
python3 "$SCRIPT_DIR/wifi_overlay/build_wifi_overlay.py" "$VROOT/sailfish/SailfishWifiOverlay.apk"
for xml in android.hardware.graphics.xml android.hardware.power.xml \
           android.hardware.sensors.xml android.hardware.bluetooth.xml \
           android.hardware.media.c2.xml android.hardware.biometrics.fingerprint.xml \
           android.hardware.radio.xml android.hardware.health.xml; do
    cp "$SCRIPT_DIR/$xml" "$VROOT/sailfish/$xml"
done

echo "=== 3. Generating clean Android 17 /vendor configs ==="
# Clean /vendor/build.prop
sed -i '/^ro\.adb\.secure=/d; /^ro\.debuggable=/d; /^ro\.treble\.enabled=/d' "$VROOT/build.prop"
cat >> "$VROOT/build.prop" << 'EOF'

# Sailfish Android 17 Mainline Vendor
ro.treble.enabled=true
ro.adb.secure=0
ro.debuggable=1
ro.hardware.egl=adreno
ro.hardware.gralloc=default
EOF

# Clean /vendor/etc/vintf/manifest.xml (zero legacy HIDL services — all mainline AIDL HALs)
cat > "$VROOT/etc/vintf/manifest.xml" << 'EOF'
<manifest version="1.0" type="device" target-level="2">
    <hal format="aidl">
        <name>android.hardware.graphics.allocator</name>
        <version>2</version>
        <fqname>IAllocator/default</fqname>
    </hal>
    <hal format="native">
        <name>mapper</name>
        <version>5.0</version>
        <interface>
            <name>IMapper</name>
            <instance>sailfish</instance>
        </interface>
    </hal>
    <hal format="aidl">
        <name>android.hardware.graphics.composer3</name>
        <version>1</version>
        <fqname>IComposer/default</fqname>
    </hal>
    <hal format="aidl">
        <name>android.hardware.audio.core</name>
        <version>5</version>
        <fqname>IConfig/default</fqname>
        <fqname>IModule/default</fqname>
        <fqname>IModule/a2dp</fqname>
    </hal>
    <hal format="aidl">
        <name>android.hardware.bluetooth.audio</name>
        <version>2</version>
        <fqname>IBluetoothAudioProviderFactory/default</fqname>
    </hal>
    <hal format="aidl">
        <name>android.hardware.audio.effect</name>
        <version>5</version>
        <fqname>IFactory/default</fqname>
    </hal>
    <hal format="aidl">
        <name>android.hardware.wifi.hostapd</name>
        <version>1</version>
        <fqname>IHostapd/default</fqname>
    </hal>
    <hal format="aidl">
        <name>android.hardware.vibrator</name>
        <version>2</version>
        <fqname>IVibrator/default</fqname>
    </hal>
    <hal format="aidl">
        <name>android.hardware.usb</name>
        <version>1</version>
        <fqname>IUsb/default</fqname>
    </hal>
    <hal format="aidl">
        <name>android.hardware.light</name>
        <version>2</version>
        <fqname>ILights/default</fqname>
    </hal>
    <hal format="aidl">
        <name>android.hardware.camera.provider</name>
        <version>3</version>
        <fqname>ICameraProvider/internal/0</fqname>
    </hal>
    <hal format="aidl">
        <name>android.hardware.gatekeeper</name>
        <version>1</version>
        <fqname>IGatekeeper/default</fqname>
    </hal>
    <hal format="aidl">
        <name>android.hardware.nfc</name>
        <version>1</version>
        <fqname>INfc/default</fqname>
    </hal>
    <hal format="aidl">
        <name>android.hardware.gnss</name>
        <version>8</version>
        <fqname>IGnss/default</fqname>
    </hal>
    <hal format="aidl">
        <name>android.hardware.media.c2</name>
        <version>3</version>
        <fqname>IComponentStore/default</fqname>
    </hal>
    <hal format="aidl">
        <name>android.hardware.health</name>
        <version>1</version>
        <fqname>IHealth/default</fqname>
    </hal>
    <hal format="aidl">
        <name>android.hardware.biometrics.fingerprint</name>
        <version>3</version>
        <fqname>IFingerprint/default</fqname>
    </hal>
    <sepolicy>
        <version>29.0</version>
    </sepolicy>
</manifest>
EOF

# Clean /vendor/etc/media_codecs.xml (mainline c2.qcom Venus hardware decoders & encoder)
cat > "$VROOT/etc/media_codecs.xml" << 'EOF'
<?xml version="1.0" encoding="utf-8"?>
<MediaCodecs>
    <Decoders>
        <MediaCodec name="c2.qcom.avc.decoder" type="video/avc" rank="16">
            <Alias name="OMX.qcom.video.decoder.avc" />
            <Limit name="size" min="64x64" max="4096x2160" />
            <Limit name="alignment" value="2x2" />
            <Limit name="block-size" value="16x16" />
            <Limit name="frame-rate" range="1-60" />
            <Limit name="blocks-per-second" range="1-979200" />
            <Limit name="performance-point-1920x1080" value="60" />
            <Limit name="performance-point-1280x720" value="60" />
            <Limit name="bitrate" range="1-100000000" />
            <Limit name="concurrent-instances" max="4" />
            <Feature name="adaptive-playback" />
        </MediaCodec>
        <MediaCodec name="c2.qcom.hevc.decoder" type="video/hevc" rank="16">
            <Alias name="OMX.qcom.video.decoder.hevc" />
            <Limit name="size" min="64x64" max="4096x2160" />
            <Limit name="alignment" value="2x2" />
            <Limit name="block-size" value="16x16" />
            <Limit name="frame-rate" range="1-60" />
            <Limit name="blocks-per-second" range="1-979200" />
            <Limit name="performance-point-1920x1080" value="60" />
            <Limit name="performance-point-1280x720" value="60" />
            <Limit name="bitrate" range="1-100000000" />
            <Limit name="concurrent-instances" max="4" />
            <Feature name="adaptive-playback" />
        </MediaCodec>
        <MediaCodec name="c2.qcom.vp9.decoder" type="video/x-vnd.on2.vp9" rank="16">
            <Alias name="OMX.qcom.video.decoder.vp9" />
            <Limit name="size" min="64x64" max="1920x1920" />
            <Limit name="alignment" value="2x2" />
            <Limit name="block-size" value="16x16" />
            <Limit name="frame-rate" range="1-60" />
            <Limit name="blocks-per-second" range="1-489600" />
            <Limit name="performance-point-1920x1080" value="60" />
            <Limit name="performance-point-1280x720" value="60" />
            <Limit name="bitrate" range="1-60000000" />
            <Limit name="concurrent-instances" max="4" />
            <Feature name="adaptive-playback" />
        </MediaCodec>
        <MediaCodec name="c2.qcom.vp8.decoder" type="video/x-vnd.on2.vp8" rank="16">
            <Alias name="OMX.qcom.video.decoder.vp8" />
            <Limit name="size" min="64x64" max="1920x1080" />
            <Limit name="alignment" value="2x2" />
            <Limit name="block-size" value="16x16" />
            <Limit name="frame-rate" range="1-60" />
            <Limit name="blocks-per-second" range="1-489600" />
            <Limit name="performance-point-1920x1080" value="60" />
            <Limit name="performance-point-1280x720" value="60" />
            <Limit name="bitrate" range="1-40000000" />
            <Limit name="concurrent-instances" max="4" />
            <Feature name="adaptive-playback" />
        </MediaCodec>
    </Decoders>
    <Encoders>
        <MediaCodec name="c2.qcom.avc.encoder" type="video/avc" rank="16">
            <Alias name="OMX.qcom.video.encoder.avc" />
            <Limit name="size" min="96x96" max="1920x1920" />
            <Limit name="alignment" value="2x2" />
            <Limit name="block-size" value="16x16" />
            <Limit name="frame-rate" range="1-60" />
            <Limit name="bitrate" range="1-20000000" />
            <Limit name="concurrent-instances" max="4" />
            <Feature name="can-swap-width-height" value="true" />
        </MediaCodec>
    </Encoders>
</MediaCodecs>
EOF

# Strip /userdata (/data fileencryption=ice) from /vendor/etc/fstab.sailfish
sed -i -E '/\/userdata|[[:space:]]\/data[[:space:]]/d' "$VROOT/etc/fstab.sailfish"

# Silence legacy /vendor/etc/init/init.usb.rc (preserves composite CDC-ACM + FunctionFS ADB)
echo "# Silenced by sailfish-a17-vendor to preserve CDC-ACM + FunctionFS ADB" > "$VROOT/etc/init/init.usb.rc"

# Bake 0666 ION/DMA-BUF/DRM/QSEECOM permissions directly into /vendor/ueventd.rc
sed -i -E '/^\/dev\/(ion|qseecom|uinput|dma_heap\/system|dri\/\*)/d' "$VROOT/ueventd.rc"
cat >> "$VROOT/ueventd.rc" << 'EOF'

# Sailfish mainline DMA-BUF/ION/DRM/QSEECOM permissions
/dev/ion                                  0666   root       root
/dev/qseecom                              0666   system     drmrpc
/dev/uinput                               0666   system     input
/dev/sg*                                  0660   system     system
/dev/dma_heap/system                      0666   system     system
/dev/dma_heap/system-uncached             0666   system     system
/dev/dri/*                                0666   root       graphics
EOF

# Marker for init.c so it knows this is the clean Android 17 vendor image
echo "sailfish-android17-mainline-v1" > "$VROOT/etc/.sailfish_a17_vendor"

# Strip legacy Android 10 wait_for_prop barriers & removed vendor daemon starts from /vendor/etc/init/init.rc
# Without this, init blocks forever on sys.listeners.registered / sys.time.set / sys.qcom.devup
# and never reaches 'on boot' / 'class_start main' (installd, adbd).
sed -i -E \
    -e '/^[[:space:]]*wait_for_prop[[:space:]]+(sys\.listeners\.registered|hwservicemanager\.ready|sys\.time\.set|sys\.qcom\.devup)/d' \
    -e '/^[[:space:]]*(start|restart)[[:space:]]+vendor\./d' \
    -e '/^[[:space:]]*start[[:space:]]+netd$/d' \
    "$VROOT/etc/init/init.rc"

# Ensure clean Android permissions (no group/world write; Android init rejects g+w .rc files!)
chmod -R go-w "$VROOT"
chmod 644 "$VROOT/build.prop" "$VROOT/ueventd.rc" "$VROOT/etc/init/"*.rc "$VROOT/etc/fstab.sailfish" 2>/dev/null || true
chmod 755 "$VROOT/sailfish/"*_hal "$VROOT/sailfish/sailfish_"* \
          "$VROOT/sailfish/wrap_preload" "$VROOT/sailfish/vdc_stub" "$VROOT/sailfish/pause_stub" 2>/dev/null || true

echo "=== 4. Packaging 300 MiB ext4 + sparse out/vendor.img (root:root via fakeroot) ==="
USED_MB=$(du -sm "$VROOT" | awk '{print $1}')
echo "[+] Vendor root size: ${USED_MB} MiB (partition capacity: 300 MiB)"

rm -f "$OUT_DIR/vendor_raw.img" "$OUT_DIR/vendor.img"
truncate -s "$VENDOR_SIZE_BYTES" "$OUT_DIR/vendor_raw.img"
fakeroot -- bash -c 'chown -R 0:0 "$1" && /usr/sbin/mke2fs -t ext4 -b 4096 -O ^metadata_csum,^64bit,^orphan_file -L vendor -d "$1" -F "$2"' _ "$VROOT" "$OUT_DIR/vendor_raw.img" >/dev/null
/usr/bin/img2simg "$OUT_DIR/vendor_raw.img" "$OUT_DIR/vendor.img"
rm -f "$OUT_DIR/vendor_raw.img"

echo "=== Vendor Build Complete: out/vendor.img ($(du -h "$OUT_DIR/vendor.img" | cut -f1) sparse, ${USED_MB} MiB content) ==="
