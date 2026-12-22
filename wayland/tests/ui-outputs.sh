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

# The primary bar (system area) follows the main monitor of the display settings.
# The bar is slightly translucent, so an empty stretch can show a couple of shades; icons show dozens.
icons() { [ "$(convert "$1" -crop "140x40+$2+850" +repage -format '%k' info:)" -gt 8 ]; }
noicons() { ! icons "$1" "$2"; }
kd output.2.priority.1; rig_shot "$OUT/main2.png"
check "screen 2 made main: its panel gets the system area" icons "$OUT/main2.png" 1320
check "and the panel on screen 1 loses it" noicons "$OUT/main2.png" 520
check "still two bars" test "$(count)" = 2
kd output.1.priority.1; rig_shot "$OUT/main1.png"
check "screen 1 made main again: the system area returns" icons "$OUT/main1.png" 520

# Each panel lists only the windows of its own screen.
APP=$(for a in ${OUTPUTS_APP:-smechdesktop-settings konsole foot kwrite}; do command -v "$a" && break; done)
if [ -n "$APP" ]; then
    task() { convert "$1" -crop "300x44+$(($2 + 80))+848" +repage "$3"; }    # where the first task button sits on a screen
    rig_shot "$OUT/w0.png"
    pointer_up
    say "abs 300 300" 2                                                     # new windows open on the pointer's screen
    setsid "$RIGRUN" "$APP" > "$OUT/app.log" 2>&1 &
    sleep 6; say "abs 700 600" 1; rig_shot "$OUT/w1.png"
    task "$OUT/w0.png" 4 "$OUT/e1.png";  task "$OUT/w0.png" 804 "$OUT/e2.png"
    task "$OUT/w1.png" 4 "$OUT/a1.png";  task "$OUT/w1.png" 804 "$OUT/a2.png"
    check "a window on screen 1 gets a button on panel 1" differs "$OUT/e1.png" "$OUT/a1.png"
    check "and none on panel 2" bash -c "compare -metric AE '$OUT/e2.png' '$OUT/a2.png' null: 2>/dev/null"
    . "$OUT/env"
    gdbus call --session --dest org.kde.kglobalaccel --object-path /component/kwin \
        --method org.kde.kglobalaccel.Component.invokeShortcut "Window to Next Screen" > "$OUT/move.log" 2>&1
    sleep 3; rig_shot "$OUT/w2.png"
    task "$OUT/w2.png" 4 "$OUT/b1.png";  task "$OUT/w2.png" 804 "$OUT/b2.png"
    check "moved to screen 2: the button appears on panel 2" differs "$OUT/e2.png" "$OUT/b2.png"
    check "and leaves panel 1" bash -c "compare -metric AE '$OUT/e1.png' '$OUT/b1.png' null: 2>/dev/null"
    check "only the primary panel has the system icons" bash -c \
        "! convert '$OUT/w2.png' -crop 180x44+520+848 +repage '$OUT/s1.png' || ! convert '$OUT/w2.png' -crop 180x44+1320+848 +repage '$OUT/s2.png' || ! compare -metric AE '$OUT/s1.png' '$OUT/s2.png' null: 2>/dev/null"
    pkill -f "$APP"; pkill -x vptr; sleep 1
else
    echo "  skip  no test application found"
fi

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
