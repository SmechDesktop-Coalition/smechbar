// SPDX-License-Identifier: GPL-3.0-or-later
// The platform seam: everything Winbar needs from the windowing system goes through this header, so the X11
// engine and the Wayland engine are interchangeable.  Phase 2 of WAYLAND-PORT.md.  Rules for this file:
//   * no xcb/Xlib/wayland types in these declarations (opaque App/AppClient only);
//   * each function documents what it means on both backends.
#pragma once

#include <cairo.h>
#include <string>
#include <vector>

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

// ---- other applications' windows (the task list) ----
// A platform-neutral window identity.  X11: the xcb_window_t.  Wayland: a handle issued by the window-management
// binding (org_kde_plasma_window uuid mapped to a number).
typedef unsigned long long PlatformWindowId;

// Bring a window to the front, un-minimizing it and giving it focus.
// X11: EWMH _NET_ACTIVE_WINDOW.  Wayland (KWin): org_kde_plasma_window.set_state(active|!minimized).
// NOTE: for Winbar's *own* windows this is still used on X11; on Wayland those sites must use platform_focus.
void platform_window_activate(App *app, PlatformWindowId window);

// Ask a window to close itself.  X11: EWMH _NET_CLOSE_WINDOW.  Wayland: org_kde_plasma_window.close.
void platform_window_close(App *app, PlatformWindowId window);

// Events about other applications' windows, delivered to the task list.  Register once; the backend calls these
// from its event loop.  X11: decoded from Map/Unmap/Configure/PropertyNotify (_NET_WM_NAME, WM_CLASS,
// _GTK_FRAME_EXTENTS, _NET_WM_STATE).  Wayland (KWin): decoded from org_kde_plasma_window events
// (title_changed, app_id_changed, state_changed, geometry).  A NULL member is allowed and means "ignore".
struct PlatformWindowEvents {
    void (*title_changed)(PlatformWindowId window);
    void (*class_changed)(PlatformWindowId window);
    void (*frame_extents_changed)(PlatformWindowId window, int left, int right, int top, int bottom);
    void (*state_changed)(PlatformWindowId window, bool wants_attention, bool fullscreen);
    void (*geometry_changed)(PlatformWindowId window, int width, int height);
    void (*mapped_changed)(PlatformWindowId window, bool mapped);
    // The set/stacking order of task-list windows changed (bottom to top).  Windows seen for the first time must be
    // added, windows no longer listed removed.  X11: _NET_CLIENT_LIST_STACKING.  Wayland: org_kde_plasma_window
    // creation/destruction from window_with_uuid, stacking from the stacking_order_uuid_changed event.
    void (*window_list_changed)(const PlatformWindowId *windows, int count);
    // The focused window changed (0 = none).  X11: _NET_ACTIVE_WINDOW.  Wayland: the plasma window with the
    // "active" state bit.
    void (*active_changed)(PlatformWindowId window);
    // The current virtual desktop changed.  X11: _NET_CURRENT_DESKTOP.  Wayland: plasma-virtual-desktop.
    void (*desktop_changed)();
};

void platform_window_events_register(App *app, const PlatformWindowEvents *events);

// Re-read the window list / active window now and deliver it through the registered events.
void platform_refresh_window_list(App *app);
void platform_refresh_active_window(App *app);

// The current list of task-list windows, bottom to top (the same data window_list_changed delivers).
std::vector<PlatformWindowId> platform_window_stack(App *app);

// Everything the task list needs to know about one window, in platform-neutral terms.
struct PlatformRawIcon {
    int width = 0;
    int height = 0;
    std::vector<unsigned int> argb;   // width*height premultiplied-or-not ARGB32 pixels, as the window supplied them
};

struct PlatformWindowInfo {
    bool show_in_taskbar = true;      // false: desktop/menu/tooltip/dock/notification type, or skip-taskbar/pager
    bool wants_attention = false;
    bool fullscreen = false;
    bool mapped = true;               // window is shown on screen
    int width = -1;                   // content size, -1 if unknown
    int height = -1;
    int frame_left = 0, frame_right = 0, frame_top = 0, frame_bottom = 0;   // client-side shadow margins
    int desktop = -1;                 // virtual desktop it lives on, -1 if not on a specific one / unknown
    long pid = -1;                    // owning process, -1 if unknown
    std::string app_class;            // lowercased application class.  X11: WM_CLASS.  Wayland: app_id.
    std::string title;                // window title.                   X11: _NET_WM_NAME.  Wayland: title.
    std::string icon_name_hint;       // icon name the app asked for.    X11: WM_ICON_NAME/_NET_WM_ICON_NAME.
    std::string app_id_hint;          // desktop-file/application id.    X11: _GTK_APPLICATION_ID.  Wayland: app_id.
    PlatformRawIcon raw_icon;         // pixel icon supplied by the window itself (empty if none)
};

// Fill info for one window.  Returns false if the window no longer exists.
bool platform_window_info(App *app, PlatformWindowId window, PlatformWindowInfo *info);

// Start receiving title/class/state/geometry events for a window that is not ours.
void platform_window_watch(App *app, PlatformWindowId window);

// ---- thumbnails ----
// A cairo surface that always shows the live contents of a window, or NULL if the backend cannot capture it.
// X11: an xcb surface drawn from the window itself.  Wayland: NULL until a screencast binding exists (KWin's
// zkde_screencast + PipeWire); every thumbnail path already treats NULL as "no thumbnail".
cairo_surface_t *platform_window_capture_create(App *app, PlatformWindowId window, int width, int height);

// Tell the capture surface the window changed size.
void platform_window_capture_resize(cairo_surface_t *capture, int width, int height);

// ---- drag and drop of files/text onto our surfaces ----
// X11: XDND (XdndEnter/Position/Leave/Drop + selection transfer).  Wayland: wl_data_device enter/motion/leave/drop
// with a text/uri-list or text/plain offer read through a pipe.  The backend answers the protocol itself (it accepts
// every drag as a copy); the application only decides what a drop means.
struct PlatformDragEvents {
    // A drag carrying text or files entered one of our surfaces.
    void (*drag_entered)();
    // The drag moved over one of our surfaces; x,y are in that surface's own coordinates.
    void (*drag_moved)(AppClient *target, int x, int y);
    // The drag left a surface (target != NULL), or ended with a drop (target == NULL).
    void (*drag_left)(AppClient *target);
    // The dropped data arrived: the raw text/uri-list or text/plain payload (may be empty if the transfer failed).
    void (*dropped)(const std::string &text);
};

void platform_drag_register(App *app, const PlatformDragEvents *events);

// Declare that this surface of ours accepts drops.  X11: sets XdndAware.  Wayland: nothing (always accepted).
void platform_drag_accept(App *app, AppClient *client);
