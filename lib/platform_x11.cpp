// SPDX-License-Identifier: GPL-3.0-or-later
// X11 implementation of the platform seam (lib/platform.h).  Behaviour is identical to the code it replaced.
#include "platform.h"

#include "application.h"

#include <xcb/xcb.h>
#include <xcb/xcb_aux.h>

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
