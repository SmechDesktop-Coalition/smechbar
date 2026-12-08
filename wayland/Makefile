# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Smech
# Wayland front end of SmechBar (milestone 1).  Needs: libwayland-dev wayland-protocols plasma-wayland-protocols
# libcairo2-dev libpango1.0-dev.  The generated protocol code is produced by `make gen`.
CC ?= gcc
CFLAGS ?= -O2 -Wall -Wextra
PKGS = cairo pangocairo wayland-client
PROTOS = wlr-layer-shell-unstable-v1 plasma-window-management xdg-shell
all: smechbar-wl
gen:
	mkdir -p gen
	for p in $(PROTOS); do wayland-scanner client-header protocols/$$p.xml gen/$$p-client.h; \
	  wayland-scanner private-code protocols/$$p.xml gen/$$p-protocol.c; done
smechbar-wl: smechbar-wl.c gen
	$(CC) $(CFLAGS) -Igen -o $@ smechbar-wl.c gen/*.c $$(pkg-config --cflags --libs $(PKGS))
install: smechbar-wl
	install -D -m755 smechbar-wl $(DESTDIR)/usr/bin/smechbar
	install -D -m644 data/smechbar.desktop $(DESTDIR)/usr/share/applications/smechbar.desktop
clean:
	rm -rf gen smechbar-wl
.PHONY: all gen install clean
