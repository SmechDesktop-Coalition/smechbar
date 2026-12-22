# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Smech <andreiionutstefan.smech@gmail.com>, <smech@smech.xyz>
#
# UI test rig for SmechBar: a headless sway (the fake display) hosting a nested SmechDesktop KWin session.
# Needs: sway, grim, ImageMagick, dbus-launch, smechdesktop-session with kwin_wayland, and the helpers built with
#   WLR_VPTR_XML=/path/to/wlr-virtual-pointer-unstable-v1.xml make tests
# KWin only hands the window-management protocol to /usr/bin/smechbar (see data/smechbar.desktop), so the bar under
# test must be installed there.  Screenshots and logs go to $OUT.
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
OUT=${OUT:-/tmp/smechbar-ui}
mkdir -p "$OUT"
BAR=/usr/bin/smechbar
RIGRUN="$HERE/rig-run.sh"
FAILS=0

rig_up() {
    pkill -f /usr/bin/kwin_wayland; pkill -f /usr/lib/kwin-smechdesktop; pkill -x sway; sleep 1
    # The previous run's portals keep a FUSE mount (doc/) inside the runtime dir and stop rm -rf from clearing it.
    pkill -f xdg-document-portal; pkill -f xdg-desktop-portal; pkill -x sni-test-item; pkill -x smechbar; sleep 1
    local rt=$OUT/runtime
    if [ -d "$rt/doc" ]; then fusermount -uz "$rt/doc" 2>/dev/null; fusermount3 -uz "$rt/doc" 2>/dev/null; fi
    rm -rf "$rt"; mkdir -p "$rt"; chmod 700 "$rt"
    # KWin saves screen layouts in the config directory: keep the tester's own ~/.config out of it.
    if [ -z "${XDG_CONFIG_HOME:-}" ] || [ "$XDG_CONFIG_HOME" = "$OUT/rigconfig" ]; then
        export XDG_CONFIG_HOME=$OUT/rigconfig
        rm -rf "$XDG_CONFIG_HOME"; mkdir -p "$XDG_CONFIG_HOME"
    else
        rm -f "$XDG_CONFIG_HOME/kwinoutputconfig.json"
    fi
    export XDG_RUNTIME_DIR=$rt WLR_BACKENDS=headless WLR_RENDERER=pixman WLR_LIBINPUT_NO_DEVICES=1 KWIN_COMPOSE=Q
    unset WAYLAND_DISPLAY DISPLAY
    echo "output HEADLESS-1 resolution 1600x900" > "$OUT/sway.conf"
    setsid sway -c "$OUT/sway.conf" > "$OUT/sway.log" 2>&1 &
    sleep 4
    local host
    host=$(ls "$rt" | grep -E '^wayland-[0-9]+$' | head -1)
    export WAYLAND_DISPLAY=$host SMECHDESKTOP_KWIN_ARGS="--width 1280 --height 720"
    # a command to run once the host display exists and before the session starts (e.g. a persistent virtual keyboard,
    # so the nested session sees a keyboard from its first moment)
    if [ -n "${RIG_AFTER_SWAY:-}" ]; then eval "$RIG_AFTER_SWAY"; sleep 1; fi
    if [ -n "${RIG_KEYBOARD:-}" ]; then kbd_start; fi
    eval "$(dbus-launch --sh-syntax)"
    cat > "$OUT/env" <<ENV
export XDG_RUNTIME_DIR=$rt
export HOSTDISPLAY=$host
export DBUS_SESSION_BUS_ADDRESS='$DBUS_SESSION_BUS_ADDRESS'
ENV
    setsid timeout "${1:-900}" smechdesktop-session --nested > "$OUT/session.log" 2>&1 &
    sleep 15
}
rig_shot() { . "$OUT/env"; WAYLAND_DISPLAY=$HOSTDISPLAY grim "$1"; }
# A persistent virtual keyboard (US keymap, real key codes) on the host display, started before the nested session so that the
# session sees a keyboard from its first moment: set RIG_KEYBOARD=1 before rig_up, then key "tap esc" / key "combo meta space".
kbd_start() {
    rm -f "$OUT/vk.fifo"; mkfifo "$OUT/vk.fifo"
    WAYLAND_DISPLAY=$host setsid "$HERE/vkbd" "$OUT/vk.fifo" > "$OUT/vkbd.log" 2>&1 &
    exec 4<>"$OUT/vk.fifo"
    sleep 1
}
key() { echo "$1" >&4; sleep "${2:-1.5}"; }         # one keyboard command (see vkbd.c), then wait
pointer_up() {
    . "$OUT/env"
    rm -f "$OUT/vp.fifo"; mkfifo "$OUT/vp.fifo"
    WAYLAND_DISPLAY=$HOSTDISPLAY setsid "$HERE/vptr" "$OUT/vp.fifo" 1600 900 > "$OUT/vptr.log" 2>&1 &
    exec 3<>"$OUT/vp.fifo"
    sleep 2
}
say() { echo "$1" >&3; sleep "${2:-1.5}"; }       # one pointer command, then wait
start_bar() {                                      # start_bar [VAR=value ...]: restart the bar with a test environment
    pkill -x smechbar; sleep 1
    env SMECHBAR_DEBUG=1 "$@" setsid "$RIGRUN" "$BAR" > "$OUT/bar.log" 2>&1 &
    sleep 4
}
check() {                                           # check "what" command...: records a pass or a failure
    local what=$1; shift
    if "$@" >/dev/null 2>&1; then echo "  ok    $what"; else echo "  FAIL  $what"; FAILS=$((FAILS + 1)); fi
}
pixel() { convert "$1" -format "%[pixel:p{$2,$3}]" info:; }       # pixel FILE X Y
finish() { echo; if [ "$FAILS" -eq 0 ]; then echo "all checks passed"; else echo "$FAILS check(s) failed"; exit 1; fi; }
