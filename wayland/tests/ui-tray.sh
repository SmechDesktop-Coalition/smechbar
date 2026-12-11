#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Smech <andreiionutstefan.smech@gmail.com>, <smech@smech.xyz>
#
# Tray icons and menus: an app's tray icon (StatusNotifierItem) and its own menu, and the right-click menu of task
# buttons (new window, pin, unpin) including the saved config.   usage: tests/ui-tray.sh   (see harness.sh)
. "$(dirname "$0")/harness.sh"
has() { grep -q "$2" "$1"; }
SHARE=$OUT/share; CFG=$OUT/cfg/smechbar; SNILOG=$OUT/sni.log
rm -rf "$SHARE" "$OUT/cfg" "$SNILOG"; mkdir -p "$SHARE/applications" "$CFG"
printf '[Desktop Entry]\nType=Application\nName=Konsole\nIcon=utilities-terminal\nExec=env QT_QPA_PLATFORM=wayland konsole\n' > "$SHARE/applications/org.kde.konsole.desktop"
echo "pinned=applications:org.kde.konsole.desktop" > "$CFG/smechbar.conf"

rig_up 600
pointer_up
start_bar XDG_CONFIG_HOME="$OUT/cfg" XDG_DATA_DIRS="$SHARE:/usr/share" SMECHBAR_FAKE_BT=none SMECHBAR_FAKE_BATTERY=none SMECHBAR_FAKE_NET="eth0:wired"
setsid "$RIGRUN" "$HERE/sni-test-item" utilities-terminal "$SNILOG" >/dev/null 2>&1 &
sleep 5
say "abs 700 400"
rig_shot "$OUT/tray-a.png"
echo "tray:"
check "the bar became the tray watcher" has "$OUT/bar.log" "tray watcher active"
check "the test app's icon registered" has "$SNILOG" "registered"

# tray icon sits left of the network icon: centre x = 1344 (bar right edge 1598, tiles 42 apart)
say "abs 1344 870" 1; say "click" 2
check "left click reached the app (Activate)" has "$SNILOG" "^Activate"
say "rclick" 3
rig_shot "$OUT/tray-b-menu.png"
check "the app's menu was fetched (GetLayout)" has "$SNILOG" "GetLayout"
check "the menu popup opened" has "$OUT/bar.log" "popup open kind=8"
say "abs 1344 776" 1; say "click" 3                  # "Submenu"
rig_shot "$OUT/tray-c-submenu.png"
say "abs 1344 776" 1; say "click" 3                  # "Child A"
check "a submenu entry reached the app (Event 5)" has "$SNILOG" "Event 5 clicked"

echo "task menu:"
say "abs 90 870" 1; say "rclick" 3                   # the pinned, not running, icon
rig_shot "$OUT/tray-e-taskmenu.png"
say "abs 140 776" 1; say "click" 10                  # "New window": starts Konsole through the pin
check "New window started the app" has "$OUT/bar.log" "window uuid"
say "abs 90 870" 1; say "rclick" 3
say "abs 140 767" 1; say "click" 3                   # "Unpin from taskbar"
check "unpinning is saved" has "$CFG/smechbar.conf" "^pinned=none$"
say "abs 90 870" 1; say "rclick" 3                   # the running window, now unpinned
rig_shot "$OUT/tray-i-pinmenu.png"
say "abs 140 767" 1; say "click" 3                   # "Pin to taskbar"
check "pinning is saved" has "$CFG/smechbar.conf" "^pinned=applications:org.kde.konsole.desktop$"
echo quit >&3
finish
