#!/bin/bash
# usage: kms.sh <vulkan|gles2> <name> <client command...>
# Runs sway on the virtual display with one client and a presenter (present.c). Then reads
# the frame on Windows (scanout.exe) to <name>.ppm in $OUT, next to grim's <name>.png.
# Start it from the Windows desktop: an SSH session does not see the name of the texture.
RENDERER=$1 NAME=$2; shift 2; exec < /dev/null
D=$(realpath "$(dirname "$0")")
OUT=${OUT:-out}; mkdir -p "$OUT"
export XDG_RUNTIME_DIR=$(mktemp -d) MESA_LOADER_DRIVER_OVERRIDE=zink venus_implicit_fencing=true
export VK_DRIVER_FILES=/usr/share/vulkan/icd.d/virtio_icd.json
export WLR_BACKENDS=drm WLR_LIBINPUT_NO_DEVICES=1 WLR_RENDERER=$RENDERER LIBSEAT_BACKEND=${SEAT:-seatd}
export WLR_DRM_DEVICES=$(readlink -f /dev/dri/by-path/platform-wulkan.*-card)
unset DISPLAY WAYLAND_DISPLAY
printf 'output * bg #204060 solid_color\ndefault_border none\n%s\n' "$SWAY_CONFIG" > "$XDG_RUNTIME_DIR/config"
"$D/present" "$(readlink -f /dev/dri/by-path/platform-wulkan.*-render)" ${MODE:-1920 1080 60000} \
	> "$OUT/$NAME.present.log" 2>&1 &
PRESENT=$!
sway -d -c "$XDG_RUNTIME_DIR/config" > "$OUT/$NAME.sway.log" 2>&1 &
SWAY=$!
for i in $(seq 50); do S=$(ls "$XDG_RUNTIME_DIR"/wayland-? 2>/dev/null) && break; sleep 0.1; done
[ -n "$S" ] || { echo "sway did not start"; tail -20 "$OUT/$NAME.sway.log"; kill $PRESENT; exit 1; }
export WAYLAND_DISPLAY=$(basename "$S")
"$@" > "$OUT/$NAME.client.log" 2>&1 &
CLIENT=$!
sleep "${WAIT:-5}"
tail -3 "$OUT/$NAME.present.log"
RES=$(tail -1 "$OUT/$NAME.present.log" | sed 's/.*res \([0-9]*\),.*/\1/')
"$D/scanout.exe" "$RES" "$(wslpath -w "$OUT/$NAME.ppm")"
timeout 10 grim "$OUT/$NAME.png" || echo "grim failed"
kill $CLIENT; sleep 0.5; kill $SWAY; wait $SWAY; kill $PRESENT
rm -rf "$XDG_RUNTIME_DIR"
