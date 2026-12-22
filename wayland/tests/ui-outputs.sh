#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Smech <andreiionutstefan.smech@gmail.com>, <smech@smech.xyz>
#
# One bar per output: two nested outputs, unplugging either screen, plugging it back.
# The bar under test must be installed as /usr/bin/smechbar.  Needs kscreen-doctor (libkscreen-bin).
export OUT=${OUT:-/tmp/smechbar-outputs}
. "$(dirname "$(readlink -f "$0")")/harness.sh"
command -v kscreen-doctor >/dev/null || { echo "skip: kscreen-doctor not installed"; exit 0; }
rm -rf "$OUT"/*.png "$OUT"/kd.log
export RIG_AFTER_SWAY='export SMECHDESKTOP_KWIN_ARGS="--width 640 --height 360 --output-count 2"'
rig_up 200
kd() { . "$OUT/env"; WAYLAND_DISPLAY=wayland-0 kscreen-doctor "$@" >> "$OUT/kd.log" 2>&1; sleep 3; }
W=796                                   # width of one output window in this rig
# KWin keeps the old positions when the host resizes the two windows, so they overlap; place them side by side.
place() { kd output.1.position.0,0 output.2.position.$W,0; }
place
count() { pgrep -cx smechbar; }
secondaries() {
    local n=0 p
    for p in $(pgrep -x smechbar); do tr '\0' '\n' < "/proc/$p/environ" 2>/dev/null | grep -q '^SMECHBAR_OUTPUT=' && n=$((n + 1)); done
    echo $n
}
crop() { convert "$1" -crop "700x40+$2+850" +repage "$3"; }              # the left part of one screen's bar
differs() { ! compare -metric AE "$1" "$2" null: 2>/dev/null; }

rig_shot "$OUT/two.png"
check "two bar processes for two outputs" test "$(count)" = 2
check "one of them is secondary" test "$(secondaries)" = 1

kd output.2.disable
check "output 2 removed: one bar left" test "$(count)" = 1
kd output.2.enable; place
check "output 2 back: two bars" test "$(count)" = 2

kd output.1.disable
check "primary output removed: the bar survives on the other one" test "$(count)" = 1 -a "$(secondaries)" = 0
kd output.1.enable; place
sleep 2; rig_shot "$OUT/back.png"
check "primary output back: two bars again" test "$(count)" = 2

# Reference without any bar, to prove both screens really showed one.
pkill -x smechbar; sleep 2; rig_shot "$OUT/nobar.png"
for x in 4 804; do
    for s in two back; do
        crop "$OUT/$s.png" $x "$OUT/a.png"; crop "$OUT/nobar.png" $x "$OUT/b.png"
        check "a bar is drawn at x=$x ($s)" differs "$OUT/a.png" "$OUT/b.png"
    done
done
pkill -f /usr/bin/kwin_wayland; pkill -x sway
finish
