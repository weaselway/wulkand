#!/bin/bash
# usage: compositor.sh <vulkan|gles2> <name> <client command...>
# Runs headless sway on the wulkan render node with one client. Writes <name>.png (a
# screenshot), <name>.sway.log, and <name>.client.log (with WAYLAND_DEBUG) to $OUT.
RENDERER=$1 NAME=$2; shift 2
OUT=${OUT:-/root/wulkan/out}; mkdir -p "$OUT"
export XDG_RUNTIME_DIR=$(mktemp -d) MESA_LOADER_DRIVER_OVERRIDE=zink
export VK_DRIVER_FILES=/usr/share/vulkan/icd.d/virtio_icd.json
export WLR_BACKENDS=headless WLR_RENDERER=$RENDERER
export WLR_RENDER_DRM_DEVICE=$(readlink -f /dev/dri/by-path/platform-wulkan.*-render)
unset DISPLAY WAYLAND_DISPLAY
cat > "$XDG_RUNTIME_DIR/config" <<C
output HEADLESS-1 resolution 1280x720 bg #204060 solid_color
default_border none
C
sway -d -c "$XDG_RUNTIME_DIR/config" > "$OUT/$NAME.sway.log" 2>&1 &
SWAY=$!
for i in $(seq 50); do S=$(ls "$XDG_RUNTIME_DIR"/wayland-? 2>/dev/null) && break; sleep 0.1; done
[ -n "$S" ] || { echo "sway did not start"; tail -20 "$OUT/$NAME.sway.log"; exit 1; }
export WAYLAND_DISPLAY=$(basename "$S")
WAYLAND_DEBUG=1 "$@" > "$OUT/$NAME.client.log" 2>&1 &
CLIENT=$!
sleep "${WAIT:-4}"
timeout 10 grim "$OUT/$NAME.png" || echo "grim failed"
kill -0 $CLIENT 2>/dev/null && echo "client still running" || echo "client ended"
kill $CLIENT; sleep 0.5; kill $SWAY; wait $SWAY
rm -rf "$XDG_RUNTIME_DIR"
grep -oE 'zwp_linux_buffer_params_v1[^ ]*\.add\(.*' "$OUT/$NAME.client.log" | sed 's/^[^(]*//' | sort | uniq -c | head -4
echo "frames: $(grep -cE 'wl_surface[^ ]*\.commit' "$OUT/$NAME.client.log")"
