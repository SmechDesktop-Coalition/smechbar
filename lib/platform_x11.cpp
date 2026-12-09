// SPDX-License-Identifier: GPL-3.0-or-later
// X11 implementation of the platform seam (lib/platform.h).  Behaviour is identical to the code it replaced.
#include "platform.h"

#include "application.h"
#include "utility.h"

#include <climits>
#include <cstdlib>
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

// ---- window events (decoded from X11 events of windows that are not ours) ----
static const PlatformWindowEvents *window_events = nullptr;

static bool x11_window_event_handler(App *app, xcb_generic_event_t *event, xcb_window_t window) {
    if (!window_events)
        return false;
    for (auto c: app->clients)
        if (c->window == window)
            return false;
    switch (XCB_EVENT_RESPONSE_TYPE(event)) {
        case XCB_CONFIGURE_NOTIFY: {
            auto *e = (xcb_configure_notify_event_t *) event;
            if (window_events->geometry_changed)
                window_events->geometry_changed(e->window, e->width, e->height);
            break;
        }
        case XCB_MAP_NOTIFY: {
            auto *e = (xcb_map_notify_event_t *) event;
            if (window_events->mapped_changed)
                window_events->mapped_changed(e->window, true);
            break;
        }
        case XCB_UNMAP_NOTIFY: {
            auto *e = (xcb_unmap_notify_event_t *) event;
            if (window_events->mapped_changed)
                window_events->mapped_changed(e->window, false);
            break;
        }
        case XCB_PROPERTY_NOTIFY: {
            auto *e = (xcb_property_notify_event_t *) event;
            if (e->atom == get_cached_atom(app, "WM_NAME") || e->atom == get_cached_atom(app, "_NET_WM_NAME")) {
                if (window_events->title_changed)
                    window_events->title_changed(e->window);
            } else if (e->atom == get_cached_atom(app, "WM_CLASS") ||
                       e->atom == get_cached_atom(app, "_NET_WM_CLASS")) {
                if (window_events->class_changed)
                    window_events->class_changed(e->window);
            } else if (e->atom == get_cached_atom(app, "_GTK_FRAME_EXTENTS")) {
                if (!window_events->frame_extents_changed)
                    break;
                auto cookie = xcb_get_property(app->connection, 0, e->window,
                                               get_cached_atom(app, "_GTK_FRAME_EXTENTS"), XCB_ATOM_CARDINAL, 0, 4);
                auto reply = xcb_get_property_reply(app->connection, cookie, nullptr);
                if (reply) {
                    if (xcb_get_property_value_length(reply) != 0) {
                        auto extents = static_cast<uint32_t *>(xcb_get_property_value(reply));
                        window_events->frame_extents_changed(e->window, (int) extents[0], (int) extents[1],
                                                             (int) extents[2], (int) extents[3]);
                    }
                    free(reply);
                }
            } else if (e->atom == get_cached_atom(app, "_NET_WM_STATE")) {
                if (!window_events->state_changed)
                    break;
                auto cookie = xcb_get_property(app->connection, 0, e->window, get_cached_atom(app, "_NET_WM_STATE"),
                                               XCB_ATOM_ATOM, 0, BUFSIZ);
                auto reply = xcb_get_property_reply(app->connection, cookie, nullptr);
                if (reply) {
                    if (reply->type == XCB_ATOM_ATOM) {
                        auto *state_atoms = (xcb_atom_t *) xcb_get_property_value(reply);
                        bool attention = false;
                        bool fullscreen = false;
                        for (unsigned int a = 0; a < reply->length; a++) {
                            if (state_atoms[a] == get_cached_atom(app, "_NET_WM_STATE_DEMANDS_ATTENTION"))
                                attention = true;
                            else if (state_atoms[a] == get_cached_atom(app, "_NET_WM_STATE_FULLSCREEN"))
                                fullscreen = true;
                        }
                        window_events->state_changed(e->window, attention, fullscreen);
                    }
                    free(reply);
                }
            }
            break;
        }
    }
    return false;
}

void platform_window_events_register(App *app, const PlatformWindowEvents *events) {
    window_events = events;
    app_create_custom_event_handler(app, INT_MAX, x11_window_event_handler);
}
