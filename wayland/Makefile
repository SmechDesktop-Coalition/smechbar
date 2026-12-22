# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Smech <andreiionutstefan.smech@gmail.com>, <smech@smech.xyz>
# Wayland front end of SmechBar.  Needs: libwayland-dev wayland-protocols libcairo2-dev libpango1.0-dev librsvg2-dev
# libglib2.0-dev.  The generated protocol code is produced by `make gen`.  `make tests` builds the helpers the UI tests use.
CC ?= gcc
CFLAGS ?= -O2 -Wall -Wextra
PKGS = cairo pangocairo wayland-client librsvg-2.0 gio-2.0
PROTOS = wlr-layer-shell-unstable-v1 plasma-window-management xdg-shell xdg-output-unstable-v1 kde-output-order-v1
all: smechbar-wl
gen:
	mkdir -p gen
	for p in $(PROTOS); do wayland-scanner client-header protocols/$$p.xml gen/$$p-client.h; \
	  wayland-scanner private-code protocols/$$p.xml gen/$$p-protocol.c; done
smechbar-wl: smechbar-wl.c gen
	$(CC) $(CFLAGS) -pthread -Igen -o $@ smechbar-wl.c gen/*.c $$(pkg-config --cflags --libs $(PKGS)) -lm
tests: tests/vptr tests/sni-test-item tests/vkbd
tests/sni-test-item: tests/sni-test-item.c
	$(CC) $(CFLAGS) -o $@ $< $$(pkg-config --cflags --libs gio-2.0)
# The virtual-pointer helper needs the wlr-virtual-pointer-unstable-v1 protocol file, which is not shipped here: point
# WLR_VPTR_XML at it (package wlr-protocols, or protocol/ in a wlroots checkout).
tests/vptr: tests/vptr.c
	@test -n "$(WLR_VPTR_XML)" || { echo "set WLR_VPTR_XML to wlr-virtual-pointer-unstable-v1.xml"; exit 1; }
	mkdir -p gen
	wayland-scanner client-header $(WLR_VPTR_XML) gen/wlr-virtual-pointer-unstable-v1-client.h
	wayland-scanner private-code $(WLR_VPTR_XML) gen/wlr-virtual-pointer-unstable-v1-protocol.c
	$(CC) $(CFLAGS) -Igen -o $@ tests/vptr.c gen/wlr-virtual-pointer-unstable-v1-protocol.c $$(pkg-config --cflags --libs wayland-client)
# A persistent virtual keyboard (US keymap, real key codes) for the Meta key checks; its protocol description is in tests/.
tests/vkbd: tests/vkbd.c tests/vkbd-protocol.xml
	mkdir -p gen
	wayland-scanner client-header tests/vkbd-protocol.xml gen/vkbd-protocol-client.h
	wayland-scanner private-code tests/vkbd-protocol.xml gen/vkbd-protocol.c
	$(CC) $(CFLAGS) -Igen -o $@ tests/vkbd.c gen/vkbd-protocol.c $$(pkg-config --cflags --libs wayland-client xkbcommon)
install: smechbar-wl
	install -D -m755 smechbar-wl $(DESTDIR)/usr/bin/smechbar
	install -D -m644 data/smechbar.desktop $(DESTDIR)/usr/share/applications/smechbar.desktop
	install -D -m644 man/smechbar.1 $(DESTDIR)/usr/share/man/man1/smechbar.1
clean:
	rm -rf gen smechbar-wl tests/vptr tests/sni-test-item tests/vkbd
.PHONY: all gen tests install clean
