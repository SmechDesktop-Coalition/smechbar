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
| 3 | Wayland engine: `lib/application_wl.cpp` (connection, event loop integration with Winbar's timers/pollers, surfaces, shm painting, input translation) | **works for the start menu** (target `winbar-wl`, see below); not yet for the taskbar, search or the other popups |
| 4 | Port subsystems off X11: taskbar (window list), windows_selector, systray (SNI), root/dock, dpi, xbacklight, notifications, settings/search/app/date/wifi/bluetooth/volume/plugins/chatgpt popups | not started |
| 5 | Remove or port the GLX path | not started |
| 6 | Packaging, session autostart, tests in a nested KWin | milestone-1 packaging drafted |

## Scope decision (2026-12-11): start menu only, no search, no settings port

The next Winbar part to run on Wayland is the **start menu** (`src/app_menu.cpp`, 3,031 lines). **Search
(`src/search_menu.cpp`) is out of scope** and is not ported. **Winbar's settings menu is not ported either** (decided
the same day): it configures Winbar's own X11 bar, so SmechDesktop gets a new settings app instead (Qt 6 and
Kirigami, designed in `docs/SETTINGS.md` of the smechdesktop repository). `src/settings_menu.cpp` already compiles for
Wayland (the seam step) and stays that way so an upstream build keeps it, but nothing here will run it.
Date, Wi-Fi, Bluetooth, volume, plugins, ChatGPT and the other popups stay as they are (SmechBar's native front end
already shows its own indicators).

Why an engine first: both menus are written against Winbar's own widget engine (`Container`, `AppClient`, `App`:
66 and 79 uses). They contain few direct X11 calls (23 in the start menu, 4 in settings), so the menus themselves are
a small port. What they cannot do is run until there is a Wayland engine under them. Rewriting them natively in
`smechbar-wl.c` would be faster but would not keep Winbar's look and feel and could not go upstream, so it is not
the plan.

### Plan (each step builds, X11 stays the default, the Wayland engine is an opt-in build option)

| # | Step | Done when |
|---|---|---|
| 1 | Wayland engine skeleton `lib/application_wl.cpp`: connection, event loop joined to Winbar's timers and pollers, a layer-shell surface, a cairo image surface on `wl_shm` (allocated per frame), pointer and keyboard input translated to Winbar's events | a test window draws a `Container` tree and reacts to the pointer and keys in the nested KWin |
| 2 | Widen the seam in `lib/platform.h`: popup placement by absolute coordinates, grabs and outside-click close, cursor, screen size and scale, clipboard (the parts the two menus use) | the X11 build still passes; the Wayland build provides each call |
| 3 | Start menu: replace its 23 X11 calls, cut the search hooks (typing no longer opens search; no search-field positioning), make the start button open it | the menu opens from the bar, lists applications, launches one |
| 4 | ~~Settings port~~ dropped: replaced by the new SmechDesktop settings app (see above); only the compile-only seam work on `settings_menu.cpp` stays | none here |
| 5 | UI tests in the nested KWin for step 3 (as `wayland/tests/ui-*.sh`) | the suites pass on a clean rig |

### Open questions for this scope

- How the two menus are opened from SmechBar's native front end (`smechbar-wl.c`) while the Winbar code runs as its
  own process: a launched helper, or the Winbar engine hosting the whole bar. Decided at step 3.
- The GL path (GLX) is not ported; the menus must draw with cairo only (phase 5 of the table above).
- Upstream: the engine and the two menus go to the upstream-neutral branch; search stays upstream's and keeps working on
  X11 there. The Wayland build leaves it out for now, and that exclusion is documented in the PR.

## Engine to-do list (measured 2026-12-11)

`cmake -DWINBAR_WAYLAND=ON` and `make winbar-wl` compile every file of the target (shared widget code, the start menu,
`components.cpp`, `settings_menu.cpp`) and the link then reports **65 undefined symbols** (999 references).  That list
is the engine's work, in three groups:

1. **Engine API of `lib/application.h`, to be written in `lib/application_wl.cpp`:** `app_new`, `app_main`, `app_clean`,
   `client_new`, `client_show`, `client_hide`, `client_close`, `client_close_threaded`, `client_layout`, `client_by_name`,
   `client_create_animation`, `request_refresh`, `valid_client`, `paint_container`, `set_cursor`, `clipboard_set`,
   `app_timeout_create`, `app_timeout_replace`, `app_timeout_stop`, `clear_data_for`, `force_close`, and the GL pieces
   (`update_my_projection`, `gl_surface::gl_surface`) as stubs because the Wayland engine never creates a GL context.
2. **The 13 seam calls in `lib/platform.h`, Wayland versions:** `platform_flush`, `platform_sync`, `platform_focus`,
   `platform_modifier_state`, `platform_client_configure`, `platform_client_global_position`,
   `platform_client_global_bounds`, `platform_client_set_title`, `platform_client_set_transient_for`,
   `platform_client_release_cursor`, `platform_pointer_ungrab`, `platform_root_width`, `platform_root_height`.
3. **Host hooks that come from the taskbar, search and `main`:** the globals `app`, `config`, `screens`,
   `active_tab`, `icon_width`; `main`; no-ops for what has no meaning without a Winbar taskbar
   (`show_taskbar_for_start_menu`, `restore_taskbar_after_start_menu`, `active_window_changed`, `on_desktop_change`,
   `label_change`, `update_time`); no-ops for search (`start_search_menu`, `set_textarea_active`, `set_textarea_inactive`,
   `send_key_actual`); the D-Bus power and file actions (`dbus_computer_logoff`, `dbus_computer_restart`,
   `dbus_computer_shut_down`, `dbus_open_in_folder`, `bluetooth_running`, `script_exists`, `command_with_client`,
   `allow_audio_thread_creation`, `restart`, `slept`, `rounded_rect`, `TextAreaSettings::TextAreaSettings`) taken from
   the existing sources where they are not X11, written as small helpers where they are.

## Test setup (no GPU needed)

Headless `sway` (pixman) as the fake display, SmechDesktop KWin nested inside it with `KWIN_COMPOSE=Q` (software), `grim`
to capture. Scripts live outside the repo for now (`sd-up.sh`, `sd-x.sh`).

## Known facts that cost time (so nobody re-discovers them)

- KWin finds a client's `.desktop` file through `KApplicationTrader`; entries with `NoDisplay=true` are skipped, so a
  bar that needs `org_kde_plasma_window_management` must ship a visible `.desktop` file.
- KDE's service database is empty without an `applications.menu`; SmechDesktop ships a minimal one.
- A shared `wl_shm` buffer that the compositor never releases stalls redraws; allocate per frame.
- A listener struct with NULL slots crashes on events the compositor does send (e.g. `wl_pointer.frame`).

## The start menu on Wayland (`winbar-wl`) — built 2026-12-11

The start menu runs on Wayland as a separate background program. Its design is new (`src/start_menu_wl.cpp`): a floating rounded
card above the bar with a grid of app icons (recently added apps first, then all apps A to Z), a header with quick actions
(settings, lock, sign out, restart, shut down) and the desktop's brand colors; arrow keys, Enter, Escape and the wheel work. It uses
Winbar's engine and its list of apps. Winbar's original Windows-10-style menu (`src/app_menu.cpp`) is still compiled and can be
opened for comparison with `WINBAR_CLASSIC_MENU=1`; it needs Segoe fonts that are not packaged, so it is a developer aid only.
Fonts: Inter (`fonts-inter`) and Material Icons (`fonts-material-design-icons-iconfont`), both packaged by Debian, nothing bundled;
no files of upstream Winbar's `winbar.zip` (its Segoe fonts are altered Microsoft fonts) are needed. Build and run:

    cmake -DWINBAR_WAYLAND=ON <source> && make winbar-wl     # needs glm, glew, pipewire, wayland, xkbcommon dev packages
    winbar-wl                                                # the session starts it (config/xdg/autostart in smechdesktop)

How it fits together:

- `winbar-wl` owns the D-Bus name `org.smechdesktop.Winbar` (object `/Winbar`). `toggleStartMenu`, `showStartMenu` and
  `hideStartMenu` open and close the menu. The Meta key (alone) and the start button of SmechBar open it; when
  nobody answers, SmechBar runs the plain launcher (`smechdesktop-launcher`) instead. The program emits `StartMenuVisible(b)` so
  SmechBar can light its start tile while the menu is open.
- `lib/application_wl.cpp` is the Wayland engine. The code that does not touch the display server (timers, animations, container
  painting, hit testing, dispatch of mouse and keys to containers) is copied from `application.cpp` unchanged; the rest is new:
  every Winbar window is a wlr-layer-shell surface on the overlay layer placed at absolute coordinates, pixels go from a cairo
  image surface into a fresh `wl_shm` buffer per frame, input comes from `wl_pointer` and `wl_keyboard` (key repeat in the
  client), the cursor from `wl_cursor`, the clipboard from `wl_data_device`, and the translucent backgrounds ask KWin for blur
  (`org_kde_kwin_blur`).
- Layer-shell has no popup grab, so a transparent full-screen surface sits under the open popups: a click on it closes them (what
  the X11 root grab did), and a popup that loses keyboard focus closes (what `FOCUS_OUT` did).
- `src/main_wl.cpp` is `main.cpp` without the X11 parts. `src/wl_support.cpp` holds the functions the menu calls that belong to
  parts of Winbar this build does not contain; each one does the smallest honest thing:

  | Function | What it does here |
  |---|---|
  | `show_taskbar_for_start_menu`, `restore_taskbar_after_start_menu`, `active_window_changed`, `on_desktop_change`, `label_change`, `update_time`, `set_textarea_active`, `set_textarea_inactive` | nothing: the bar is SmechBar, another program |
  | `start_search_menu`, `load_historic_apps` | nothing: search is not part of this port, so typing in the menu does nothing |
  | `script_exists` | looks the program up in `PATH` (the X11 build checks its script list) |
  | `dbus_computer_logoff`, `_restart`, `_shut_down`, `dbus_open_in_folder` | `loginctl`, `systemctl`, `xdg-open` |
  | `icon_width`, `rounded_rect`, `TextAreaSettings`, `gl_surface`, a few globals | the same values/code as the X11 files they come from |

- `start_app_menu` places the menu at the left, 8 pixels above the bar (`SMECHBAR_BAR_HEIGHT`, default 56); the stand-in
  "taskbar" client of `main_wl.cpp` only carries the start button geometry the menu reads. The menu's "Off" entry (quit Winbar on
  X11) only closes the menu. "Reload" restarts the program.
- The GL path is not used (no GL context exists); `container.cpp` skips the shader setup in the Wayland build. The icon cache is built
  once at start without the second window the X11 build shows.

Tests: `wayland/tests/ui-startmenu.sh` (17 checks: autostart by the session, start button, lit tile, D-Bus call, the Meta key as a real key press, outside click, action
button hover, starting an app, the settings button, fallback launcher) and `ui-pins.sh` run in the nested-session rig.

Not done, and why:

- **Packaging.** The `smechbar` Debian source package contains only `wayland/`; `winbar-wl` needs `lib/` and `src/` in it, a copyright
  file for the bundled third-party code (stb, hsluv, picomath, fts_fuzzy_match, INIReader) and the new build dependencies, all checked
  with `lrc`, `licensecheck`, `cme` and `lintian`.
- Blur could not be tested: the rig composites in software and KWin's blur effect needs OpenGL.
- Search, the other Winbar popups, hover-to-open, HiDPI (the buffer scale is 1) and the slide-in animation are not ported.

### The Meta key

Pressing Meta on its own opens and closes the menu. KWin 6 does not read `[ModifierOnlyShortcuts]` from `kwinrc`, and the shortcut
daemon inside KWin does not read the `[services]` entries of a system-wide `kglobalshortcutsrc` (found by testing: the Meta+Space
launcher key listed there never fired either). So `winbar-wl` registers the shortcut itself over D-Bus when it starts, the way KDE
applications do: `org.kde.KGlobalAccel.doRegister` and `setShortcut` with the modifier-only sequence Qt::META, then it listens for the
`globalShortcutPressed` signal of its component (`smechdesktop_startmenu`). The key is set explicitly at every start: loading the value KGlobalAccel keeps in the user's `kglobalshortcutsrc` gave an empty
shortcut after the first run (found when testing the installed package). When `winbar-wl` is not running, Meta does nothing; the start button still falls back to the plain launcher.

The UI test sends real key presses through `wayland/tests/vkbd`, a persistent virtual keyboard with a US keymap and real Linux key
codes (`RIG_KEYBOARD=1`, then `key "tap meta"`). `wtype` does not work for this: it builds its own keymap with made-up key codes,
which the nested KWin reads with its own keymap.
