#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Smech <andreiionutstefan.smech@gmail.com>, <smech@smech.xyz>
# Run a command inside the test session (see harness.sh): rig-run.sh cmd args...
OUT=${OUT:-/tmp/smechbar-ui}
. "$OUT/env"
export WAYLAND_DISPLAY=wayland-0 XDG_CURRENT_DESKTOP=SmechDesktop XDG_SESSION_DESKTOP=SmechDesktop XDG_SESSION_TYPE=wayland QT_QPA_PLATFORMTHEME=kde
export XDG_CONFIG_DIRS=/usr/share/smechdesktop/xdg:/etc/xdg
exec "$@"
