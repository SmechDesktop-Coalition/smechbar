# SmechBar, Wayland front end

SmechBar is a fork of [jmanc3/winbar](https://github.com/jmanc3/winbar) (GPL-3.0-or-later). Upstream Winbar talks to X11
directly (xcb, ~3,500 lines in lib/application.cpp alone), so it cannot run on KWin/Wayland as is.

This directory is the Wayland front end being built inside the fork. **Milestone 1 (this commit)** is a new, small
program, not yet the ported Winbar widget code:

- dock: `zwlr_layer_shell_v1`, bottom, with an exclusive zone;
- window list: `org_kde_plasma_window_management` (KWin hands it out only to clients whose .desktop file lists it in
  `X-KDE-Wayland-Interfaces`, see `data/smechbar.desktop`; the file must NOT be `NoDisplay=true`, because KWin finds
  the file through `KApplicationTrader`, and KDE's service database needs an `applications.menu`, which SmechDesktop ships);
- drawing: cairo + pango on wl_shm; colors come from `smechdesktop-brand`;
- start button runs `smechdesktop-launcher`; click a task to activate or minimize, middle-click closes it; clock.

Verified by click tests in a nested KWin (wayland/tests/click-test4.sh drives a persistent virtual pointer): hover highlight,
click to activate a window, middle-click to close it, start button opens the launcher.

Not done: Winbar's menus (start, search, settings, wifi, volume...), the system tray (needs StatusNotifierItem),
IWD instead of wpa_supplicant, pinned apps, virtual desktop switcher, multi-monitor. Protocol XML files in
`protocols/` keep their own licenses (MIT for xdg-shell and wlr-layer-shell, LGPL for plasma-window-management).
