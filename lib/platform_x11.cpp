// SPDX-License-Identifier: GPL-3.0-or-later
// X11 implementation of the platform seam (lib/platform.h).  Behaviour is identical to the code it replaced.
#include "platform.h"

#include "application.h"

#include <xcb/xcb.h>
#include <xcb/xcb_aux.h>
#include <xcb/xcb_ewmh.h>

void platform_flush(App *app) {
    xcb_flush(app->connection);
}

void platform_sync(App *app) {
    xcb_aux_sync(app->connection);
}

void platform_focus(App *app, AppClient *client, bool revert_to_parent) {
    xcb_set_input_focus(app->connection, revert_to_parent ? XCB_INPUT_FOCUS_PARENT : XCB_NONE, client->window,
                        XCB_CURRENT_TIME);
}

void platform_window_activate(App *app, PlatformWindowId window) {
    xcb_ewmh_request_change_active_window(&app->ewmh, app->screen_number, (xcb_window_t) window,
                                          XCB_EWMH_CLIENT_SOURCE_TYPE_OTHER, XCB_CURRENT_TIME, XCB_NONE);
}

void platform_window_close(App *app, PlatformWindowId window) {
    xcb_ewmh_request_close_window(&app->ewmh, app->screen_number, (xcb_window_t) window, XCB_CURRENT_TIME,
                                  XCB_EWMH_CLIENT_SOURCE_TYPE_NORMAL);
}
