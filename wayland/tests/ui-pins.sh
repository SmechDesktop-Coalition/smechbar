#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Smech <andreiionutstefan.smech@gmail.com>, <smech@smech.xyz>
#
# Pinned apps, window grouping and the start button: pins start apps, all windows of a pinned app share one icon (a
# list opens on click), and the start button is lit only while pressed or while its launcher is open.
. "$(dirname "$0")/harness.sh"
has() { grep -q "$2" "$1"; }
eq() { [ "$1" = "$2" ]; }
ne() { [ "$1" != "$2" ]; }
SHARE=$OUT/share; CFG=$OUT/cfg/smechbar
rm -rf "$SHARE" "$OUT/cfg"; mkdir -p "$SHARE/applications" "$CFG"
printf '[Desktop Entry]\nType=Application\nName=Konsole\nIcon=utilities-terminal\nExec=env QT_QPA_PLATFORM=wayland konsole\n' > "$SHARE/applications/org.kde.konsole.desktop"
echo "pinned=applications:org.kde.konsole.desktop,applications:not-installed.desktop" > "$CFG/smechbar.conf"

rig_up 600
pointer_up
start_bar XDG_CONFIG_HOME="$OUT/cfg" XDG_DATA_DIRS="$SHARE:/usr/share" SMECHDESKTOP_LAUNCHER_ARGS="--dpi-aware=no" SMECHBAR_FAKE_BT=none SMECHBAR_FAKE_BATTERY=none SMECHBAR_FAKE_NET="eth0:wired"
say "abs 700 400"
echo "pins:"
check "an installed pinned app is loaded" has "$OUT/bar.log" "pinned org.kde.konsole"
check "a missing pinned app is skipped" has "$OUT/bar.log" "not-installed is not installed"

echo "start button (tile corner pixel, bar origin: x 2, y 842):"
rig_shot "$OUT/pins-rest.png"; REST=$(pixel "$OUT/pins-rest.png" 12 848)
say "abs 30 870" 2; rig_shot "$OUT/pins-hover.png"; HOVER=$(pixel "$OUT/pins-hover.png" 12 848)
say "click" 4;      rig_shot "$OUT/pins-lit.png";   LIT=$(pixel "$OUT/pins-lit.png" 12 848)
pkill fuzzel; say "abs 700 400" 1; say "click" 2.5     # closes the start menu (a click outside it) or does nothing without one
rig_shot "$OUT/pins-after.png"; AFTER=$(pixel "$OUT/pins-after.png" 12 848)
check "unlit at rest (same as the bar background)" eq "$REST" "$(pixel "$OUT/pins-rest.png" 700 880)"
check "not highlighted on hover" eq "$HOVER" "$REST"
check "lit while its launcher is open" ne "$LIT" "$REST"
check "unlit again after the launcher closes" eq "$AFTER" "$REST"

echo "grouping:"
say "abs 88 870" 1; say "click" 10                 # start the pinned app through its icon
setsid "$RIGRUN" env QT_QPA_PLATFORM=wayland konsole -e sh -c "echo SECOND; exec sh" >/dev/null 2>&1 &
sleep 10
rig_shot "$OUT/pins-two-windows.png"
say "abs 88 870" 1; say "click" 3                  # two windows under one icon: a list opens, no second button
rig_shot "$OUT/pins-list.png"
check "two windows of a pinned app open the window list" has "$OUT/bar.log" "popup open kind=7"
check "the second window did not add a button (nothing at the second slot)" eq "$(pixel "$OUT/pins-two-windows.png" 148 870)" "$(pixel "$OUT/pins-rest.png" 148 870)"
echo quit >&3
finish
