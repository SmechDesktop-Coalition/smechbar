# SmechBar, Wayland front end

SmechBar is a fork of [jmanc3/winbar](https://github.com/jmanc3/winbar) (GPL-3.0-or-later). Upstream Winbar talks to X11
directly (xcb), so it cannot run on KWin/Wayland as is. This directory is the Wayland front end built inside the fork. It
is a separate, small program, **not yet the ported Winbar widget code**: it draws a Windows-style taskbar itself while the
Winbar menus are ported onto it (see `../WAYLAND-PORT.md`).

## What it does

- **Dock**: `zwlr_layer_shell_v1`, bottom, with an exclusive zone; popups are overlay layer surfaces with a transparent
  catcher underneath, so a click anywhere else closes them. Drawing is cairo + pango + librsvg on `wl_shm` (no GPU needed).
- **Task list**: `org_kde_plasma_window_management` (KWin hands it out only to clients whose .desktop file lists it in
  `X-KDE-Wayland-Interfaces`, see `data/smechbar.desktop`; it must not be `NoDisplay=true`, because KWin finds the file
  through `KApplicationTrader`). Pinned apps first, then the other windows. All windows of a pinned app share one icon;
  clicking it with several windows open lists them. Left-click activates or minimizes, middle-click starts another window of
  a pinned app (or closes an unpinned window), right-click opens a menu: new window, pin, unpin, close.
- **Pinned apps**: KDE Plasma 6.6's defaults (System Settings, Discover, default file manager, default web browser; apps that
  are not installed are skipped). Changes made from the right-click menu are saved to the config file.
- **System tray**: StatusNotifierItem. The bar is the watcher (`org.kde.StatusNotifierWatcher`) when nothing else owns it,
  and a host of Plasma's watcher otherwise. Left-click activates, middle-click is the secondary action, right-click shows the
  app's own menu (`com.canonical.dbusmenu`, including submenus and checkmarks).
- **Indicators** (each hides itself when there is nothing to show): network (Wi-Fi with signal, wired, mobile, VPN badge,
  none; read from `/sys/class/net`, `/proc/net`, no network manager needed; the panel lists every interface with its
  IPv4 address), volume (PipeWire `wpctl`, else PulseAudio `pactl`; a speaker with a slash when muted or when there is no
  sound device; scroll over it to change the volume), battery (a bolt while plugged in; hidden on desktops), Bluetooth
  (`bluetoothctl`, else rfkill; hidden without an adapter).
- **Notifications**: the action-center bubble with an unread count, a panel listing mako's notifications and a
  do-not-disturb switch (right-click the bubble toggles it).
- **Clock**: time and date; click for a calendar (month arrows, scroll to change month, today highlighted).
- **Start button**: runs `smechdesktop-launcher`; lit only while pressed or while the launcher is open.
- **Show-desktop sliver** at the far right.

## Configuration

`~/.config/smechbar/smechbar.conf`, one `key=value` per line:

| key | meaning |
|---|---|
| `pinned` | comma separated: `applications:ID.desktop`, `preferred://browser`, `preferred://filemanager`; `none` for no pins |
| `labels` | `true` shows window titles next to the icons (Winbar's labels setting) |
| `network_command` | what "Network settings" runs (default: iwgtk, kcmshell6, nm-connection-editor, or iwctl in a terminal) |
| `week_starts_sunday` | `true` for a Sunday-first calendar |

Colors come from `smechdesktop-brand` (neutral dark defaults without SmechDesktop).

## Tests

`tests/ui-*.sh` drive the bar in a nested KWin and assert on logs, the saved config and icon pixel positions; see
`tests/README.md`. The environment variables `SMECHBAR_FAKE_NET`, `SMECHBAR_FAKE_BATTERY`, `SMECHBAR_FAKE_VOLUME`,
`SMECHBAR_FAKE_BT`, `SMECHBAR_FAKE_PREFERRED`, `SMECHBAR_PINNED` and `SMECHBAR_DEBUG` exist for these tests.

## Not done / not verified

- Volume (`wpctl`/`pactl`), Bluetooth (`bluetoothctl`) and Wi-Fi network names (`iwctl`) are only exercised through the test
  hooks on the development machine; there is no network list or connect UI yet, only the info panel.
- No window thumbnails (needs a screencast binding), no drag-to-reorder of pins, one monitor only, scale factor 1.
- Winbar's own menus (start, search, settings) are not ported. Protocol XML files in `protocols/` keep their own licenses
  (MIT for xdg-shell and wlr-layer-shell, LGPL for plasma-window-management).
