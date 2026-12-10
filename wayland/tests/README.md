# SmechBar UI tests

These tests run the real bar in a nested KWin and check what it does: log lines, saved config, and pixel positions of
the icons.  Screenshots of every step are kept in `$OUT` (default `/tmp/smechbar-ui`).

Needs: `sway`, `grim`, ImageMagick (`convert`), `dbus-launch`, `smechdesktop-session` with `kwin_wayland`, and the
bar installed as `/usr/bin/smechbar` (KWin only hands the window-management protocol to that path).

    WLR_VPTR_XML=/usr/share/wlr-protocols/unstable/wlr-virtual-pointer-unstable-v1.xml make tests   # in wayland/
    wayland/tests/ui-tray.sh      # tray icons + their menus, right-click menu of task buttons, pinning is saved
    wayland/tests/ui-pins.sh      # pinned apps, window grouping, start button highlight
    wayland/tests/ui-icons.sh     # every tray icon is centered, absent hardware leaves no gap

`WLR_VPTR_XML` is the wlr-virtual-pointer-unstable-v1 protocol file (package `wlr-protocols`, or `protocol/` in a wlroots
checkout); it is not shipped in this repository.  `sni-test-item` is a fake tray application that registers an icon
and a menu and logs every call it receives.  No GPU is needed: the headless sway renders with pixman and KWin with QPainter.
