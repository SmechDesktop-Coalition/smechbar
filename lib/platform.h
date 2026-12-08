// SPDX-License-Identifier: GPL-3.0-or-later
// The platform seam: everything Winbar needs from the windowing system goes through this header, so the X11
// engine and the Wayland engine are interchangeable.  Phase 2 of WAYLAND-PORT.md.  Rules for this file:
//   * no xcb/Xlib/wayland types in these declarations (opaque App/AppClient only);
//   * each function documents what it means on both backends.
#pragma once

struct App;
struct AppClient;

// Push every queued request to the display server.            X11: xcb_flush.   Wayland: wl_display_flush.
void platform_flush(App *app);

// Block until the server has processed everything sent so far. X11: xcb_aux_sync.  Wayland: wl_display_roundtrip.
void platform_sync(App *app);

// Give keyboard focus to one of our own surfaces.              X11: xcb_set_input_focus.
// Wayland: keyboard focus is decided by the compositor; the surface asks for it through layer-shell keyboard
// interactivity (on demand) or xdg_activation.  revert_to_parent only matters on X11.
void platform_focus(App *app, AppClient *client, bool revert_to_parent);
