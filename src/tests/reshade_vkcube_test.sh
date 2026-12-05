#!/usr/bin/env bash
# P1-P3 / P0 end-to-end test. Runs the freshly built layer inside one isolated
# X11 display. It never uses Wayland input or screenshots.
#
# usage: src/tests/reshade_vkcube_test.sh [LIBVKINTOX_SO] [DISPLAY]
# requires: vkcube with xcb support, xdotool, ImageMagick, cc

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
LIBRARY="${1:-build/src/libvkintox.so}"
TEST_DISPLAY="${2:-${DISPLAY:-}}"
LAYER_NAME="VK_LAYER_VKINTOX_reshade_test"
INSTALLED_LAYER="VK_LAYER_VKINTOX_post_processing"
WIDTH=640
HEIGHT=480

if [[ -t 1 ]]; then
    B='\033[1m'; BLUE='\033[34m'; GREEN='\033[32m'; RED='\033[31m'; NC='\033[0m'
else
    B=''; BLUE=''; GREEN=''; RED=''; NC=''
fi
say() { printf "${BLUE}  →${NC} %s\n" "$*"; }
ok() { printf "${GREEN}  ✓${NC} %s\n" "$*"; }
die() {
    printf "${RED}  ✗${NC} %s\n" "$*" >&2
    if [[ -n "${WORK_DIR:-}" && -d "$WORK_DIR" ]]; then
        printf "  artifacts kept: %s\n" "$WORK_DIR" >&2
    fi
    exit 1
}

command -v vkcube >/dev/null 2>&1 || die "vkcube not found"
command -v xdotool >/dev/null 2>&1 || die "xdotool not found"
command -v import >/dev/null 2>&1 || die "ImageMagick import not found"
command -v convert >/dev/null 2>&1 || die "ImageMagick convert not found"
[[ -n "$TEST_DISPLAY" ]] || die "pass an isolated X11 DISPLAY"
[[ -f "$LIBRARY" ]] || die "layer library not found: $LIBRARY"
[[ -f "$SCRIPT_DIR/reshade_uniforms.fx" ]] || die "missing reshade_uniforms.fx"
[[ -f "$SCRIPT_DIR/reshade_features.fx" ]] || die "missing reshade_features.fx"
LIBRARY="$(cd "$(dirname "$LIBRARY")" && pwd)/$(basename "$LIBRARY")"

export DISPLAY="$TEST_DISPLAY"
unset WAYLAND_DISPLAY WAYLAND_SOCKET

WORK_DIR=$(mktemp -d)
VKCUBE_PID=""
cleanup() {
    local status=$?
    trap - EXIT
    if [[ -n "$VKCUBE_PID" ]]; then
        kill "$VKCUBE_PID" 2>/dev/null || true
        wait "$VKCUBE_PID" 2>/dev/null || true
    fi
    if (( status == 0 )) && [[ -d "$WORK_DIR" ]]; then
        rm -rf -- "$WORK_DIR"
    fi
    exit "$status"
}
trap cleanup EXIT

LAYER_DIR="$WORK_DIR/layer"
CONFIG_DIR="$WORK_DIR/config"
SHADER_DIR="$CONFIG_DIR/VKIntox/reshade/Shaders"
mkdir -p "$LAYER_DIR" "$SHADER_DIR" "$CONFIG_DIR/VKIntox/configs"
cat >"$LAYER_DIR/$LAYER_NAME.json" <<JSON
{
  "file_format_version": "1.0.0",
  "layer": {
    "name": "$LAYER_NAME",
    "type": "GLOBAL",
    "library_path": "$LIBRARY",
    "api_version": "1.3.223",
    "implementation_version": "1",
    "description": "vkintox reshade feature test",
    "functions": {
      "vkGetInstanceProcAddr": "VKIntox_GetInstanceProcAddr",
      "vkGetDeviceProcAddr": "VKIntox_GetDeviceProcAddr"
    },
    "enable_environment": { "ENABLE_VKINTOX": "1" },
    "disable_environment": { "DISABLE_VKINTOX": "1" }
  }
}
JSON

cp "$SCRIPT_DIR/reshade_uniforms.fx" "$SHADER_DIR/reshade_uniforms.fx"
cp "$SCRIPT_DIR/reshade_features.fx" "$SHADER_DIR/reshade_features.fx"

start_vkcube() {
    local effect="$1" shader="$2" log="$3"
    cat >"$CONFIG_DIR/VKIntox/configs/vkcube.conf" <<CONF
enableOnLaunch = true
overlayKey = End
reloadKey = F10
showFps = false
depthCapture = off
$effect = $SHADER_DIR/$shader
effects = $effect
CONF
    env -u WAYLAND_DISPLAY -u WAYLAND_SOCKET \
        VKINTOX_LOG_LEVEL=debug \
        VK_LOADER_LAYERS_ENABLE="$LAYER_NAME" \
        VK_LOADER_LAYERS_DISABLE="$INSTALLED_LAYER" \
        VK_LAYER_PATH="$LAYER_DIR" \
        ENABLE_VKINTOX=1 \
        XDG_CONFIG_HOME="$CONFIG_DIR" \
        vkcube --wsi xcb --width "$WIDTH" --height "$HEIGHT" >"$log" 2>&1 &
    VKCUBE_PID=$!

    for _ in $(seq 1 60); do
        if grep -q '\[effect-built\]' "$CONFIG_DIR/VKIntox/vkintox.log" 2>/dev/null; then
            break
        fi
        sleep 0.5
    done
    grep -q '\[effect-built\]' "$CONFIG_DIR/VKIntox/vkintox.log" 2>/dev/null ||
        { cat "$log" >&2; die "layer never built the shader"; }

    WIN=""
    for _ in $(seq 1 40); do
        while read -r candidate; do
            [[ -n "$candidate" ]] || continue
            if [[ "$(xdotool getwindowname "$candidate" 2>/dev/null)" == *Vkcube* ]]; then
                WIN="$candidate"
                break
            fi
        done < <(xdotool search --name '.*' 2>/dev/null || true)
        [[ -n "$WIN" ]] && break
        sleep 0.25
    done
    [[ -n "$WIN" ]] || { cat "$log" >&2; die "vkcube window not found"; }
}

stop_vkcube() {
    kill "$VKCUBE_PID" 2>/dev/null || true
    wait "$VKCUBE_PID" 2>/dev/null || true
    VKCUBE_PID=""
}

shot() {
    import -window "$WIN" "$1" 2>/dev/null || die "screenshot failed"
    sleep 0.3
}

rgb() {
    convert "$1" -colorspace sRGB -format "%[fx:int(255*mean.r)] %[fx:int(255*mean.g)] %[fx:int(255*mean.b)]" info: 2>/dev/null
}

expect_channel() {
    local file="$1" channel="$2" threshold="$3" label="$4" rgb r g b value
    rgb=$(rgb "$file")
    read -r r g b <<<"$rgb"
    case "$channel" in
        r) value=$r ;;
        g) value=$g ;;
        b) value=$b ;;
    esac
    printf "    %-36s rgb=%s %s=%s\n" "$label" "$rgb" "$channel" "$value"
    (( value >= threshold )) || die "$label failed"
}

expect_low() {
    local file="$1" channel="$2" threshold="$3" label="$4" rgb r g b value
    rgb=$(rgb "$file")
    read -r r g b <<<"$rgb"
    case "$channel" in
        r) value=$r ;;
        g) value=$g ;;
        b) value=$b ;;
    esac
    printf "    %-36s rgb=%s %s=%s\n" "$label" "$rgb" "$channel" "$value"
    (( value <= threshold )) || die "$label failed"
}

say "layer      $LIBRARY"
say "display    $DISPLAY (X11 only)"

# ---------------------------------------------------------------------------
say "P0 mouse and wheel sources"
start_vkcube UniformTest reshade_uniforms.fx "$WORK_DIR/uniforms.log"

GEOM=$(xdotool getwindowgeometry --shell "$WIN")
eval "$GEOM"
say "vkcube     ${WIDTH}x${HEIGHT} at ${X},${Y}"

xdotool mousemove $((X + 60)) $((Y + 60))
sleep 0.5
shot "$WORK_DIR/mouse-left.png"
expect_low "$WORK_DIR/mouse-left.png" r 40 "mousepoint left"

xdotool mousemove $((X + WIDTH - 80)) $((Y + 60))
sleep 0.5
shot "$WORK_DIR/mouse-right.png"
expect_channel "$WORK_DIR/mouse-right.png" r 160 "mousepoint right"

xdotool mousedown 1
sleep 0.5
shot "$WORK_DIR/button-down.png"
expect_channel "$WORK_DIR/button-down.png" g 200 "mousebutton down"
xdotool mouseup 1
sleep 0.5
shot "$WORK_DIR/button-up.png"
expect_low "$WORK_DIR/button-up.png" g 40 "mousebutton up"

xdotool click 4
sleep 0.5
shot "$WORK_DIR/wheel-up.png"
expect_channel "$WORK_DIR/wheel-up.png" b 200 "mousewheel forward"

stop_vkcube
ok "P0 mouse sources"

# ---------------------------------------------------------------------------
say "P1/P2/P3 macro and multi-technique sources"
rm -f "$CONFIG_DIR/VKIntox/vkintox.log"
start_vkcube FeatureTest reshade_features.fx "$WORK_DIR/features.log"
grep -q 'shader runs 2 techniques' "$CONFIG_DIR/VKIntox/vkintox.log" ||
    { cat "$WORK_DIR/features.log" >&2; die "both techniques were not registered"; }
grep -q 'passes=2' "$CONFIG_DIR/VKIntox/vkintox.log" ||
    { cat "$WORK_DIR/features.log" >&2; die "both technique passes were not built"; }
ok "both techniques issued passes"

sleep 1
shot "$WORK_DIR/features.png"
expect_channel "$WORK_DIR/features.png" r 200 "gather/f16/derivative"
expect_channel "$WORK_DIR/features.png" g 200 "ReShade ABI macros"
expect_channel "$WORK_DIR/features.png" b 200 "sanity bit"

stop_vkcube
ok "P1/P2/P3 feature shader"

printf "\n${BLUE}${B}%s${NC}\n" "P0-P3 X11 PIPELINE: ALL PASS"
