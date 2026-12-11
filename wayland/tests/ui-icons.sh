#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Smech <andreiionutstefan.smech@gmail.com>, <smech@smech.xyz>
#
# Tray icon layout: every icon's pixels are centered on its tile (within a pixel; Wi-Fi within two, its arcs hang
# lower), and absent hardware (no battery, no Bluetooth) leaves no gap.  Uses the SMECHBAR_FAKE_* test hooks.
. "$(dirname "$0")/harness.sh"
# tiles are 40 wide and 42 apart, right to left from the clock tile at x=1452 (bar right edge 1598); bar top is y=842
measure() {   # measure FILE TILE_X -> "dx dy" (pixels from the tile's center, bright pixels only)
    local out size page w h off bx by
    out=$(convert "$1" -crop 40x56+$2+842 +repage -colorspace Gray -threshold 30% -trim info: | awk '{print $3, $4}')
    size=${out%% *}; page=${out##* }; w=${size%%x*}; h=${size##*x}; off=${page#*+}; bx=${off%%+*}; by=${off##*+}
    awk -v w=$w -v h=$h -v x=$bx -v y=$by 'BEGIN{printf "%.1f %.1f", (x+w/2.0)-20, (y+h/2.0)-28}'
}
within() { awk -v v="$1" -v lim="$2" 'BEGIN{exit !(v <= lim && v >= -lim)}'; }
centered() {  # centered NAME FILE TILE_X LIMIT
    read -r dx dy <<< "$(measure "$2" "$3")"
    check "$1 centered (dx=$dx dy=$dy)" bash -c "awk -v a=$dx -v b=$dy -v l=$4 'BEGIN{exit !(a<=l && a>=-l && b<=l && b>=-l)}'"
}
rig_up 600
start_bar SMECHBAR_FAKE_BT=none SMECHBAR_FAKE_NET="eth0:wired" SMECHBAR_FAKE_BATTERY="55:charging" SMECHBAR_FAKE_VOLUME="45:muted"
rig_shot "$OUT/icons-1.png"
echo "wired + charging battery + muted speaker:"
centered "battery" "$OUT/icons-1.png" 1410 1
centered "speaker" "$OUT/icons-1.png" 1368 1
centered "network" "$OUT/icons-1.png" 1326 1
start_bar SMECHBAR_FAKE_BT="on:Headphones" SMECHBAR_FAKE_NET="wlan0:wifi:HomeNet:4" SMECHBAR_FAKE_BATTERY="40:discharging" SMECHBAR_FAKE_VOLUME="90"
rig_shot "$OUT/icons-2.png"
echo "Wi-Fi + Bluetooth + battery on battery power + loud:"
centered "battery" "$OUT/icons-2.png" 1410 1
centered "speaker" "$OUT/icons-2.png" 1368 1
centered "Wi-Fi" "$OUT/icons-2.png" 1326 2
centered "Bluetooth" "$OUT/icons-2.png" 1284 1
start_bar SMECHBAR_FAKE_BT=none SMECHBAR_FAKE_NET="eth0:wired" SMECHBAR_FAKE_BATTERY=none SMECHBAR_FAKE_VOLUME="45"
rig_shot "$OUT/icons-3.png"
echo "desktop (no battery, no Bluetooth): the icons close up against the clock:"
centered "speaker" "$OUT/icons-3.png" 1410 1
centered "network" "$OUT/icons-3.png" 1368 1
check "nothing where the battery would be" bash -c "[ \"\$(convert $OUT/icons-3.png -crop 40x56+1326+842 +repage -colorspace Gray -threshold 30% -format %[fx:mean] info:)\" = 0 ]"
finish
