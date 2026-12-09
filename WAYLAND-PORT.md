# Porting all of Winbar to Wayland (SmechBar)

Status: **in progress**. Phase 0 and the milestone-1 front end are done; the rest is listed honestly below.
Nothing here is claimed as working unless the status column says so.

## What Winbar is (measured on this tree, 2026-12-08)

- 35,582 lines in `src/`, 24,044 in `lib/` (7,988 of those are `stb_image.h`).
- X11 only: `xcb`, Xlib, GLX, XRender, XInput2 raw events, EWMH/ICCCM, XEmbed systray.
- 28 of 52 source files include X11/xcb headers. The densest: `taskbar.cpp` (236 `xcb_` calls), `app_menu.cpp` (45),
  `root.cpp` (27), `systray.cpp` (26), `windows_selector.cpp` (16).
- The engine is `lib/application.cpp` (3,489 lines). `App` holds the xcb connection, GLX context, keysyms and atoms;
  `AppClient` holds an `xcb_window_t` and GLX drawable; the global `Handler` callback type takes an
  `xcb_generic_event_t`. So X11 types leak through the public interface, not just the implementation.
- Drawing is cairo (an xcb surface) with an optional GL path (`should_use_gl`, GLX).

## Target architecture

One Wayland platform layer replaces the X11 engine; the widget tree (`container.*`), animation, drawing and menu logic
stay. Windows become Wayland surfaces:

| Winbar thing | X11 today | Wayland replacement |
|---|---|---|
| the bar | dock window + `_NET_WM_STRUT` | `zwlr_layer_shell_v1`, bottom, exclusive zone |
| menus / popups | override-redirect windows at absolute coordinates | layer-shell overlay surfaces anchored top-left with margins (absolute placement); `xdg_popup` where grabs are needed |
| pixels | cairo xcb surface (+GLX) | cairo image surface on `wl_shm`; EGL later if the GL path is kept |
| pointer / keyboard | xcb events, XI2 raw, xkb-x11 | `wl_pointer`, `wl_keyboard` + `xkbcommon` (keymap from the compositor), key repeat in-client |
| cursor | xcb-cursor | `wl_cursor` / `cursor-shape-v1` |
| clipboard | X selections | `wl_data_device` |
| task list, activate, minimize, close | EWMH (`_NET_CLIENT_LIST`...) | `org_kde_plasma_window_management` (KWin, gated by `X-KDE-Wayland-Interfaces`) |
| window previews | XComposite | no KWin protocol exposes thumbnails to this client; fall back to icons (decision to revisit) |
| virtual desktops | EWMH | `org_kde_plasma_virtual_desktop` |
| system tray | XEmbed | StatusNotifierItem host over D-Bus (`org.kde.StatusNotifierWatcher`) |
| screens, DPI | RandR | `wl_output` + `xdg-output`, KWin output scale |
| backlight | xcb randr property | `/sys/class/backlight` (or logind `SetBrightness`) |
| Wi-Fi | wpa_supplicant control socket | IWD over D-Bus (SmechOS uses IWD) |
| Wi-Fi/Bluetooth/volume/battery/date/search/app menus | D-Bus, Pulse, files | unchanged (no X11); only their window/popup plumbing changes |

## Phases

| # | Phase | Status |
|---|---|---|
| 0 | Baseline: build upstream X11 Winbar unmodified on this machine | see below |
| 1 | Milestone-1 front end: layer-shell dock, KWin task list, clock, brand colors (`wayland/smechbar-wl.c`) | **works** (screenshot-verified in a headless nested KWin; clicks untested) |
| 2 | Platform seam: `lib/platform.h` (window, surface, input events, clipboard, cursor, outputs); remove `xcb_*` from `App`/`AppClient`/`Handler` | in progress: flush/sync/focus, window activate/close, window events, window add/remove + active tracking (neutral PlatformWindowId), window info query, thumbnail capture, drag-and-drop done; own-window events, input, clipboard, outputs, minimize/restore state remain |
| 3 | Wayland engine: `lib/application_wl.cpp` (connection, event loop integration with Winbar's timers/pollers, surfaces, shm painting, input translation) | not started |
| 4 | Port subsystems off X11: taskbar (window list), windows_selector, systray (SNI), root/dock, dpi, xbacklight, notifications, settings/search/app/date/wifi/bluetooth/volume/plugins/chatgpt popups | not started |
| 5 | Remove or port the GLX path | not started |
| 6 | Packaging, session autostart, tests in a nested KWin | milestone-1 packaging drafted |

## Test setup (no GPU needed)

Headless `sway` (pixman) as the fake display, SmechDesktop KWin nested inside it with `KWIN_COMPOSE=Q` (software), `grim`
to capture. Scripts live outside the repo for now (`sd-up.sh`, `sd-x.sh`).

## Known facts that cost time (so nobody re-discovers them)

- KWin finds a client's `.desktop` file through `KApplicationTrader`; entries with `NoDisplay=true` are skipped, so a
  bar that needs `org_kde_plasma_window_management` must ship a visible `.desktop` file.
- KDE's service database is empty without an `applications.menu`; SmechDesktop ships a minimal one.
- A shared `wl_shm` buffer that the compositor never releases stalls redraws; allocate per frame.
- A listener struct with NULL slots crashes on events the compositor does send (e.g. `wl_pointer.frame`).
