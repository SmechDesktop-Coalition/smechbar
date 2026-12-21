#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Smech <andreiionutstefan.smech@gmail.com>, <smech@smech.xyz>
#
# UI test for the start menu (winbar-wl, the Wayland port of Winbar's start menu) in the nested SmechDesktop session of
# the harness: the session autostarts the menu, the start button of SmechBar and the D-Bus call behind the Meta key open
# it, a click outside closes it, an app entry starts the app, and without the menu program the button falls back to the
# plain launcher.  Pointer coordinates are those of this rig (host display 1600x900, bar at the bottom, menu at the left).
#
#   wayland/tests/ui-startmenu.sh
#
# Needs: smechbar and smechdesktop-generic installed, winbar-wl in the PATH of the session (/usr/bin or /usr/local/bin),
# fonts-inter and fonts-material-design-icons-iconfont, vkbd (wayland/tests, `make tests`) for the Meta key checks, plus what
# harness.sh needs.
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
export OUT=${OUT:-/tmp/startmenu-ui}
# shellcheck disable=SC1091
. "$HERE/harness.sh"
command -v winbar-wl >/dev/null || { echo "skip: winbar-wl is not installed"; exit 0; }
rm -rf "$OUT"/*.png "$OUT"/*.log "$OUT/launched"
# A fresh entry of its own: it is the newest app, so the menu lists it first under "Recently added" and the click lands on it.
APPDIR=$HOME/.local/share/applications
mkdir -p "$APPDIR"
cat > "$APPDIR/zz-startmenu-test.desktop" <<DESKTOP
[Desktop Entry]
Type=Application
Name=Start Menu Test
Exec=touch $OUT/launched
DESKTOP
trap 'rm -f "$APPDIR/zz-startmenu-test.desktop"' EXIT

# The plain launcher is replaced by a marker program: fuzzel itself aborts in this headless rig (cairo size error), which
# says nothing about the fallback logic under test.  smechdesktop-launcher runs SMECHDESKTOP_LAUNCHER when it is set.
export SMECHDESKTOP_LAUNCHER='sleep 4321'
export RIG_KEYBOARD=1             # a persistent virtual keyboard for the Meta key checks (vkbd, built by `make tests`)
export WINBAR_MENU_HEIGHT=600      # the card is as tall as its apps; a fixed height keeps the pointer coordinates valid
rig_up 700
. "$OUT/env"
pointer_up

name_owned() {
    dbus-send --session --print-reply --dest=org.freedesktop.DBus /org/freedesktop/DBus org.freedesktop.DBus.NameHasOwner \
        string:org.smechdesktop.Winbar 2>/dev/null | grep -q "boolean true"
}
toggle() { dbus-send --session --type=method_call --dest=org.smechdesktop.Winbar /Winbar org.smechdesktop.Winbar.toggleStartMenu; sleep 2.5; }
# a pixel inside the menu panel: differs from the bare desktop when the menu is open
menu_pixel() { pixel "$1" 240 520; }
# a hash of the whole menu card (host display 1600x900, card at the left): two views of the menu differ when it changes
menu_sig() { convert "$1" -crop 470x640+8+230 +repage -format '%#' info:; }

for _ in $(seq 1 90); do name_owned && break; sleep 1; done
check "the session started the menu program (it owns org.smechdesktop.Winbar)" name_owned
rig_shot "$OUT/a-closed.png"

echo "start button:"
say "abs 30 870" 1; say "click" 2.5; rig_shot "$OUT/b-button.png"
check "the start button opens the menu" test "$(menu_pixel $OUT/b-button.png)" != "$(menu_pixel $OUT/a-closed.png)"
check "the start tile is lit while the menu is open" test "$(pixel $OUT/b-button.png 12 848)" != "$(pixel $OUT/a-closed.png 12 848)"
say "abs 30 870" 1; say "click" 2.5; rig_shot "$OUT/c-button-again.png"
check "a second click on the button closes it" test "$(menu_pixel $OUT/c-button-again.png)" = "$(menu_pixel $OUT/a-closed.png)"
check "the start tile is unlit again" test "$(pixel $OUT/c-button-again.png 12 848)" = "$(pixel $OUT/a-closed.png 12 848)"

echo "D-Bus call (what the Meta key sends):"
toggle; rig_shot "$OUT/d-dbus-open.png"
check "toggleStartMenu opens the menu" test "$(menu_pixel $OUT/d-dbus-open.png)" != "$(menu_pixel $OUT/a-closed.png)"
say "abs 900 300" 1; say "click" 2.5; rig_shot "$OUT/e-outside.png"
check "a click outside closes it" test "$(menu_pixel $OUT/e-outside.png)" = "$(menu_pixel $OUT/a-closed.png)"
toggle; toggle; rig_shot "$OUT/f-toggled.png"
check "toggleStartMenu twice leaves it closed" test "$(menu_pixel $OUT/f-toggled.png)" = "$(menu_pixel $OUT/a-closed.png)"

echo "Meta key (a real key press from a virtual keyboard on the host display):"
meta() { key "tap meta" 2.5; }
say "abs 900 300" 1; say "click" 1            # gives the nested session's window the keyboard focus
meta; rig_shot "$OUT/m1-meta-open.png"
check "pressing Meta opens the start menu" test "$(menu_pixel $OUT/m1-meta-open.png)" != "$(menu_pixel $OUT/a-closed.png)"
meta; rig_shot "$OUT/m2-meta-closed.png"
check "pressing Meta again closes it" test "$(menu_pixel $OUT/m2-meta-closed.png)" = "$(menu_pixel $OUT/a-closed.png)"

echo "using the menu:"
toggle
rig_shot "$OUT/g0-plain.png"
say "abs 446 267" 1.5; rig_shot "$OUT/g-power.png"          # hovering the shut-down button (clicking it would shut the machine down)
check "hovering an action button highlights it" test "$(pixel $OUT/g-power.png 446 267)" != "$(pixel $OUT/g0-plain.png 446 267)"
check "the menu program survived" pgrep -x winbar-wl
say "abs 900 300" 1; say "click" 2.5
toggle
rig_shot "$OUT/g2-list.png"
say "abs 70 420" 1; say "click" 4; rig_shot "$OUT/h-app.png"
check "clicking an app entry starts that app" test -e "$OUT/launched"
check "the menu closed after starting the app" test "$(menu_pixel $OUT/h-app.png)" = "$(menu_pixel $OUT/a-closed.png)"

toggle
say "abs 285 267" 1; say "click" 6
check "the settings button starts the settings app" pgrep -f "^(/usr/bin/)?smechdesktop-settings"
pkill -f "^(/usr/bin/)?smechdesktop-settings"; sleep 1

echo "search and all apps:"
toggle; say "abs 900 300" 1; rig_shot "$OUT/s0-home.png"   # pointer away from the buttons the earlier checks used
say "abs 414 328" 1; say "click" 2; rig_shot "$OUT/s1-all.png"
check "the All apps button opens the A-Z view" test "$(menu_sig $OUT/s1-all.png)" != "$(menu_sig $OUT/s0-home.png)"
say "abs 414 328" 1; say "click" 2; rig_shot "$OUT/s2-all-again.png"
check "All apps is a button: a second click keeps the A-Z view" test "$(menu_sig $OUT/s2-all-again.png)" = "$(menu_sig $OUT/s1-all.png)"
say "abs 40 268" 1; say "click" 2; rig_shot "$OUT/s3-back.png"
check "the back arrow returns to the home view" test "$(menu_sig $OUT/s3-back.png)" = "$(menu_sig $OUT/s0-home.png)"
rm -f "$OUT/launched"
say "abs 184 328" 1; say "click" 1.5
for k in s t a r t; do key "tap $k" 0.4; done
rig_shot "$OUT/s4-search.png"
check "typing in the search field filters the apps" test "$(menu_sig $OUT/s4-search.png)" != "$(menu_sig $OUT/s0-home.png)"
key "tap enter" 4
check "Enter starts the first search result" test -e "$OUT/launched"
rig_shot "$OUT/s5-launched.png"
check "the menu closed after starting the found app" test "$(menu_pixel $OUT/s5-launched.png)" = "$(menu_pixel $OUT/a-closed.png)"

echo "without the menu program:"
pkill -x winbar-wl; sleep 2
check "the menu program is gone" test -z "$(pgrep -x winbar-wl)"
say "abs 30 870" 1; say "click" 3; rig_shot "$OUT/i-fallback.png"
check "the start button falls back to the plain launcher" pgrep -f "^sleep 4321$"
pkill -f "^sleep 4321$"; sleep 1

finish
pkill -x winbar-wl; pkill -f '^sleep 4321$'; pkill -f /usr/lib/kwin-smechdesktop; pkill -x sway; pkill -x smechbar; pkill -x mako; pkill -x swayidle
pkill -f xdg-document-portal; pkill -x vptr; true
