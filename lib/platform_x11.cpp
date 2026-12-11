// SPDX-FileCopyrightText: 2026 Smech <andreiionutstefan.smech@gmail.com>, <smech@smech.xyz>
// SPDX-FileCopyrightText: jmanc3 and the other contributors of Winbar (parts taken from Winbar's own files)
// SPDX-License-Identifier: GPL-3.0-only
// X11 implementation of the platform seam (lib/platform.h).  Behavior is identical to the code it replaced.
#include "platform.h"

#include "application.h"
#include "utility.h"

#include <climits>
#include <cstdlib>
#include <xcb/xcb.h>
#include <xcb/xcb_aux.h>
#include <xcb/xcb_ewmh.h>
#include <xcb/xcb_icccm.h>
#include <cairo/cairo-xcb.h>
#include <algorithm>
#include <cctype>
#include <cstring>
#include <cstdio>
#include <cstdint>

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

static bool x11_window_event_handler(App *app, xcb_generic_event_t *event, xcb_window_t) {
    if (!window_events)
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

// Root window properties: client list, current desktop, active window.
static bool x11_root_event_handler(App *app, xcb_generic_event_t *event, xcb_window_t) {
    if (!window_events || XCB_EVENT_RESPONSE_TYPE(event) != XCB_PROPERTY_NOTIFY)
        return false;
    auto *e = (xcb_property_notify_event_t *) event;
    if (e->atom == get_cached_atom(app, "_NET_CLIENT_LIST_STACKING"))
        platform_refresh_window_list(app);
    if (e->atom == get_cached_atom(app, "_NET_CURRENT_DESKTOP") && window_events->desktop_changed)
        window_events->desktop_changed();
    platform_refresh_active_window(app);
    return false;
}

void platform_window_events_register(App *app, const PlatformWindowEvents *events) {
    window_events = events;
    app_create_custom_event_handler(app, INT_MAX, x11_window_event_handler);
    app_create_custom_event_handler(app, app->screen->root, x11_root_event_handler);
}

std::vector<PlatformWindowId> platform_window_stack(App *app) {
    std::vector<PlatformWindowId> windows;
    auto cookie = xcb_get_property(app->connection, 0, app->screen->root,
                                   get_cached_atom(app, "_NET_CLIENT_LIST_STACKING"), XCB_ATOM_WINDOW, 0, -1);
    auto reply = xcb_get_property_reply(app->connection, cookie, nullptr);
    if (!reply)
        return windows;
    long count = xcb_get_property_value_length(reply) / sizeof(xcb_window_t);
    auto *ids = (xcb_window_t *) xcb_get_property_value(reply);
    for (long i = 0; i < count; i++)
        if (ids[i] != 0)
            windows.push_back(ids[i]);
    free(reply);
    return windows;
}

void platform_refresh_window_list(App *app) {
    if (!window_events || !window_events->window_list_changed)
        return;
    auto windows = platform_window_stack(app);
    window_events->window_list_changed(windows.data(), (int) windows.size());
}

void platform_refresh_active_window(App *app) {
    if (!window_events || !window_events->active_changed)
        return;
    auto cookie = xcb_get_property(app->connection, 0, app->screen->root,
                                   get_cached_atom(app, "_NET_ACTIVE_WINDOW"), XCB_ATOM_WINDOW, 0, -1);
    auto reply = xcb_get_property_reply(app->connection, cookie, nullptr);
    if (!reply)
        return;
    long count = xcb_get_property_value_length(reply) / sizeof(xcb_window_t);
    xcb_window_t active = count > 0 ? ((xcb_window_t *) xcb_get_property_value(reply))[0] : 0;
    window_events->active_changed(active);
    free(reply);
}

void platform_window_watch(App *app, PlatformWindowId window) {
    const uint32_t values[] = {XCB_EVENT_MASK_STRUCTURE_NOTIFY | XCB_EVENT_MASK_PROPERTY_CHANGE};
    xcb_change_window_attributes(app->connection, (xcb_window_t) window, XCB_CW_EVENT_MASK, values);
    platform_flush(app);
}

// ---- window description ----
static std::string x11_class_name(App *app, xcb_window_t window) {
    xcb_generic_error_t *error = NULL;
    xcb_get_property_cookie_t c = xcb_icccm_get_wm_class_unchecked(app->connection, window);
    xcb_get_property_reply_t *r = xcb_get_property_reply(app->connection, c, &error);
    
    if (error) {
        std::free(error);
    } else if (r) {
        xcb_icccm_get_wm_class_reply_t wm_class;
        if (xcb_icccm_get_wm_class_from_reply(&wm_class, r)) {
            std::string name;
            if (wm_class.class_name) {
                name = std::string(wm_class.class_name);
                if (name.empty())
                    name = std::string(wm_class.instance_name);
            } else if (wm_class.instance_name) {
                name = std::string(wm_class.instance_name);
            }
            xcb_icccm_get_wm_class_reply_wipe(&wm_class);
            std::for_each(name.begin(), name.end(), [](char &c) { c = std::tolower(c); });
            return name;
        } else {
            std::free(r);
        }
    }
    return "";
}

bool platform_window_info(App *app, PlatformWindowId id, PlatformWindowInfo *out) {
    auto window = (xcb_window_t) id;
    *out = PlatformWindowInfo();
    
    // Window type: things a dock should not list
    xcb_get_property_cookie_t cookie = xcb_ewmh_get_wm_window_type_unchecked(&app->ewmh, window);
    xcb_ewmh_get_atoms_reply_t types;
    if (xcb_ewmh_get_wm_window_type_reply(&app->ewmh, cookie, &types, nullptr)) {
        static const char *hidden[] = {"_NET_WM_WINDOW_TYPE_DESKTOP", "_NET_WM_WINDOW_TYPE_DROPDOWN_MENU",
                                       "_NET_WM_WINDOW_TYPE_POPUP_MENU", "_NET_WM_WINDOW_TYPE_TOOLTIP",
                                       "_NET_WM_WINDOW_TYPE_COMBO", "_NET_WM_WINDOW_TYPE_DND",
                                       "_NET_WM_WINDOW_TYPE_DOCK", "_NET_WM_WINDOW_TYPE_NOTIFICATION"};
        for (unsigned short i = 0; i < types.atoms_len; i++)
            for (auto name: hidden)
                if (types.atoms[i] == get_cached_atom(app, name))
                    out->show_in_taskbar = false;
        xcb_ewmh_get_atoms_reply_wipe(&types);
    }
    
    // State
    cookie = xcb_get_property(app->connection, 0, window, get_cached_atom(app, "_NET_WM_STATE"), XCB_ATOM_ATOM, 0,
                              BUFSIZ);
    xcb_generic_error_t *err = nullptr;
    xcb_get_property_reply_t *reply = xcb_get_property_reply(app->connection, cookie, &err);
    if (reply) {
        if (reply->type == XCB_ATOM_ATOM) {
            auto *state_atoms = (xcb_atom_t *) xcb_get_property_value(reply);
            for (unsigned int a = 0; a < reply->length; a++) {
                if (state_atoms[a] == get_cached_atom(app, "_NET_WM_STATE_SKIP_TASKBAR") ||
                    state_atoms[a] == get_cached_atom(app, "_NET_WM_STATE_SKIP_PAGER"))
                    out->show_in_taskbar = false;
                else if (state_atoms[a] == get_cached_atom(app, "_NET_WM_STATE_DEMANDS_ATTENTION"))
                    out->wants_attention = true;
                else if (state_atoms[a] == get_cached_atom(app, "_NET_WM_STATE_FULLSCREEN"))
                    out->fullscreen = true;
            }
        }
        free(reply);
    }
    if (err)
        free(err);
    
    // Desktop
    uint32_t desktop = 0;
    if (xcb_ewmh_get_wm_desktop_reply(&app->ewmh, xcb_ewmh_get_wm_desktop(&app->ewmh, window), &desktop, nullptr))
        out->desktop = (int) desktop;
    
    // Process
    uint32_t pid = -1;
    if (xcb_ewmh_get_wm_pid_reply(&app->ewmh, xcb_ewmh_get_wm_pid(&app->ewmh, window), &pid, nullptr) && pid != (uint32_t) -1)
        out->pid = (long) pid;
    
    out->app_class = x11_class_name(app, window);
    
    // Title
    xcb_ewmh_get_utf8_strings_reply_t utf8;
    if (xcb_ewmh_get_wm_name_reply(&app->ewmh, xcb_ewmh_get_wm_name(&app->ewmh, window), &utf8, nullptr)) {
        out->title = std::string(utf8.strings, utf8.strings_len);
        xcb_ewmh_get_utf8_strings_reply_wipe(&utf8);
    }
    
    // Icon name hints: ICCCM WM_ICON_NAME, else EWMH _NET_WM_ICON_NAME
    xcb_icccm_get_text_property_reply_t text;
    if (xcb_icccm_get_wm_icon_name_reply(app->connection, xcb_icccm_get_wm_icon_name(app->connection, window), &text,
                                         nullptr)) {
        out->icon_name_hint = std::string(text.name, text.name_len);
        xcb_icccm_get_text_property_reply_wipe(&text);
    } else if (xcb_ewmh_get_wm_icon_name_reply(&app->ewmh, xcb_ewmh_get_wm_icon_name(&app->ewmh, window), &utf8,
                                               nullptr)) {
        out->icon_name_hint = std::string(utf8.strings, utf8.strings_len);
        xcb_ewmh_get_utf8_strings_reply_wipe(&utf8);
    }
    
    if (xcb_icccm_get_text_property_reply(
            app->connection,
            xcb_icccm_get_text_property_unchecked(app->connection, window, get_cached_atom(app, "_GTK_APPLICATION_ID")),
            &text, nullptr)) {
        out->app_id_hint = std::string(text.name, text.name_len);
        xcb_icccm_get_text_property_reply_wipe(&text);
    }
    
    // Pixel icon: the first one at least 24px wide, else the widest
    xcb_ewmh_get_wm_icon_reply_t wm_icon;
    memset(&wm_icon, 0, sizeof(wm_icon));
    if (xcb_ewmh_get_wm_icon_reply(&app->ewmh, xcb_ewmh_get_wm_icon(&app->ewmh, window), &wm_icon, nullptr)) {
        if (0 < xcb_ewmh_get_wm_icon_length(&wm_icon)) {
            uint32_t best_w = 0, best_h = 0;
            uint32_t *best = nullptr;
            xcb_ewmh_wm_icon_iterator_t iter = xcb_ewmh_get_wm_icon_iterator(&wm_icon);
            for (; iter.rem; xcb_ewmh_get_wm_icon_next(&iter)) {
                if (iter.width > best_w) {
                    best_w = iter.width;
                    best_h = iter.height;
                    best = iter.data;
                    if (best_w >= 24)
                        break;
                }
            }
            if (best) {
                out->raw_icon.width = (int) best_w;
                out->raw_icon.height = (int) best_h;
                out->raw_icon.argb.assign(best, best + (size_t) best_w * best_h);
            }
        }
        xcb_ewmh_get_wm_icon_reply_wipe(&wm_icon);
    }
    
    // Frame extents, mapped, geometry
    cookie = xcb_get_property(app->connection, 0, window, get_cached_atom(app, "_GTK_FRAME_EXTENTS"),
                              XCB_ATOM_CARDINAL, 0, 4);
    reply = xcb_get_property_reply(app->connection, cookie, nullptr);
    if (reply) {
        if (xcb_get_property_value_length(reply) != 0) {
            auto extents = static_cast<uint32_t *>(xcb_get_property_value(reply));
            out->frame_left = (int) extents[0];
            out->frame_right = (int) extents[1];
            out->frame_top = (int) extents[2];
            out->frame_bottom = (int) extents[3];
        }
        free(reply);
    }
    
    auto attributes = xcb_get_window_attributes_reply(app->connection, xcb_get_window_attributes(app->connection, window),
                                                      nullptr);
    if (!attributes)
        return false;
    out->mapped = attributes->map_state == XCB_MAP_STATE_VIEWABLE;
    free(attributes);
    auto geom = xcb_get_geometry_reply(app->connection, xcb_get_geometry(app->connection, window), nullptr);
    if (geom) {
        out->width = geom->width;
        out->height = geom->height;
        free(geom);
    }
    return true;
}

cairo_surface_t *platform_window_capture_create(App *app, PlatformWindowId id, int width, int height) {
    auto window = (xcb_window_t) id;
    auto attributes = xcb_get_window_attributes_reply(app->connection, xcb_get_window_attributes(app->connection, window),
                                                      nullptr);
    if (!attributes)
        return nullptr;
    // TODO: screen should be found using the window somehow I think
    xcb_screen_t *screen = xcb_setup_roots_iterator(xcb_get_setup(app->connection)).data;
    xcb_visualtype_t *visual = xcb_aux_find_visual_by_id(screen, attributes->visual);
    free(attributes);
    return cairo_xcb_surface_create(app->connection, window, visual, width, height);
}

void platform_window_capture_resize(cairo_surface_t *capture, int width, int height) {
    cairo_xcb_surface_set_size(capture, width, height);
}

// ---- drag and drop (XDND, https://www.acc.umu.se/~vatten/XDND.html) ----
static const PlatformDragEvents *drag_events = nullptr;
static xcb_window_t drag_source = XCB_NONE;
static xcb_window_t drag_target = XCB_NONE;
static uint32_t drag_version = 0;
static std::vector<std::string> drag_formats;

static std::string x11_atom_name(App *app, xcb_atom_t atom) {
    auto reply = xcb_get_atom_name_reply(app->connection, xcb_get_atom_name(app->connection, atom), nullptr);
    if (!reply)
        return "";
    std::string name(xcb_get_atom_name_name(reply), xcb_get_atom_name_name_length(reply));
    free(reply);
    return name;
}

static void x11_drag_enter(App *app, xcb_client_message_event_t *e) {
    drag_source = e->data.data32[0];
    drag_target = e->window;
    drag_version = e->data.data32[1] >> 24;
    if (drag_version > 5)
        return;
    
    std::vector<xcb_atom_t> atoms;
    if (e->data.data32[1] & 1) {
        auto cookie = xcb_get_property(app->connection, 0, drag_source, get_cached_atom(app, "XdndTypeList"),
                                       XCB_ATOM_ATOM, 0, UINT32_MAX);
        if (auto reply = xcb_get_property_reply(app->connection, cookie, nullptr)) {
            auto *list = (xcb_atom_t *) xcb_get_property_value(reply);
            atoms.assign(list, list + xcb_get_property_value_length(reply) / sizeof(xcb_atom_t));
            free(reply);
        }
    } else {
        for (int i = 2; i <= 4; i++)
            if (e->data.data32[i] != XCB_NONE)
                atoms.push_back(e->data.data32[i]);
    }
    
    drag_formats.clear();
    for (auto atom: atoms) {
        auto name = x11_atom_name(app, atom);
        if (!name.empty())
            drag_formats.push_back(name);
    }
    if (drag_events->drag_entered)
        drag_events->drag_entered();
}

static void x11_drag_position(App *app, xcb_client_message_event_t *e) {
    auto client = client_by_window(app, e->window);
    if (!client)
        return;
    uint32_t x = e->data.data32[2] >> 16;
    uint32_t y = e->data.data32[2] & 0xffff;
    
    auto cookie = xcb_translate_coordinates(app->connection, app->screen->root, client->window, x, y);
    if (auto reply = xcb_translate_coordinates_reply(app->connection, cookie, nullptr)) {
        x = reply->dst_x;
        y = reply->dst_y;
        free(reply);
    }
    if (drag_events->drag_moved)
        drag_events->drag_moved(client, (int) x, (int) y);
    
    // Accept it as a copy
    xcb_client_message_event_t status = {};
    status.response_type = XCB_CLIENT_MESSAGE;
    status.format = 32;
    status.window = e->data.data32[0];
    status.type = get_cached_atom(app, "XdndStatus");
    status.data.data32[0] = client->window;
    status.data.data32[1] = 1;
    if (drag_version >= 2)
        status.data.data32[4] = get_cached_atom(app, "XdndActionCopy");
    xcb_send_event(app->connection, false, e->data.data32[0], XCB_EVENT_MASK_NO_EVENT,
                   reinterpret_cast<const char *>(&status));
    platform_flush(app);
}

static void x11_drag_drop(App *app, xcb_client_message_event_t *e) {
    xcb_timestamp_t time = XCB_CURRENT_TIME;
    if (drag_version >= 1)
        time = e->data.data32[2];
    std::string form;
    for (const auto &format: drag_formats) {
        if (format.rfind("text/plain", 0) == 0) {
            form = "text/plain";
            break;
        }
    }
    for (const auto &format: drag_formats) {
        if (format.rfind("text/uri-list", 0) == 0) {
            form = "text/uri-list";
            break;
        }
    }
    if (!form.empty()) {
        xcb_convert_selection(app->connection, e->window, get_cached_atom(app, "XdndSelection"),
                              get_cached_atom(app, form), get_cached_atom(app, "XdndSelection"), time);
        platform_flush(app);
    }
    drag_target = e->window;
    if (drag_events->drag_left)
        drag_events->drag_left(nullptr);
}

static void x11_drag_selection(App *app, xcb_selection_notify_event_t *e) {
    if (e->selection != get_cached_atom(app, "XdndSelection"))
        return;
    if (e->property == XCB_ATOM_NONE) {
        fprintf(stderr, "kind=error:message=couldn't convert selection");
        return;
    }
    
    auto cookie = xcb_get_property(app->connection, 0, e->requestor, e->property, e->target, 0, UINT32_MAX);
    auto reply = xcb_get_property_reply(app->connection, cookie, nullptr);
    std::string text;
    if (reply && xcb_get_property_value_length(reply) > 0)
        text.assign((char *) xcb_get_property_value(reply), xcb_get_property_value_length(reply));
    bool result = reply != nullptr;
    free(reply);
    
    xcb_client_message_event_t finished = {};
    finished.response_type = XCB_CLIENT_MESSAGE;
    finished.format = 32;
    finished.window = drag_source;
    finished.type = get_cached_atom(app, "XdndFinished");
    finished.data.data32[0] = drag_target;
    finished.data.data32[1] = result;
    finished.data.data32[2] = get_cached_atom(app, "XdndActionCopy");
    xcb_send_event(app->connection, false, drag_source, XCB_EVENT_MASK_NO_EVENT,
                   reinterpret_cast<const char *>(&finished));
    platform_flush(app);
    
    if (drag_events->dropped)
        drag_events->dropped(text);
}

static bool x11_drag_event_handler(App *app, xcb_generic_event_t *event, xcb_window_t) {
    if (!drag_events)
        return false;
    switch (XCB_EVENT_RESPONSE_TYPE(event)) {
        case XCB_SELECTION_NOTIFY:
            x11_drag_selection(app, (xcb_selection_notify_event_t *) event);
            break;
        case XCB_CLIENT_MESSAGE: {
            auto *e = (xcb_client_message_event_t *) event;
            if (e->type == get_cached_atom(app, "XdndEnter")) {
                x11_drag_enter(app, e);
            } else if (e->type == get_cached_atom(app, "XdndPosition")) {
                x11_drag_position(app, e);
            } else if (e->type == get_cached_atom(app, "XdndLeave")) {
                if (drag_events->drag_left)
                    drag_events->drag_left(client_by_window(app, e->window));
            } else if (e->type == get_cached_atom(app, "XdndDrop")) {
                x11_drag_drop(app, e);
            }
            break;
        }
    }
    return false;
}

void platform_drag_register(App *app, const PlatformDragEvents *events) {
    drag_events = events;
    app_create_custom_event_handler(app, INT_MAX, x11_drag_event_handler);
}

void platform_drag_accept(App *app, AppClient *client) {
    uint32_t version = 5;
    xcb_change_property(app->connection, XCB_PROP_MODE_REPLACE, client->window, get_cached_atom(app, "XdndAware"),
                        XCB_ATOM_ATOM, 32, 1, &version);
}


// ---- keyboard state, geometry and misc. window calls used by the menus ----

uint32_t platform_modifier_state(App *app, AppClient *client) {
    auto cookie = xcb_xkb_get_state(app->connection, client->keyboard->device_id);
    auto reply = xcb_xkb_get_state_reply(app->connection, cookie, nullptr);
    if (!reply)
        return 0;
    uint32_t mods = reply->mods;
    free(reply);
    return mods;
}

void platform_client_configure(App *app, AppClient *client, uint32_t flags, int x, int y, int w, int h) {
    uint32_t mask = 0;
    uint32_t list[4];
    int n = 0;
    if (flags & PLATFORM_CONFIGURE_X) { mask |= XCB_CONFIG_WINDOW_X; list[n++] = (uint32_t) x; }
    if (flags & PLATFORM_CONFIGURE_Y) { mask |= XCB_CONFIG_WINDOW_Y; list[n++] = (uint32_t) y; }
    if (flags & PLATFORM_CONFIGURE_W) { mask |= XCB_CONFIG_WINDOW_WIDTH; list[n++] = (uint32_t) w; }
    if (flags & PLATFORM_CONFIGURE_H) { mask |= XCB_CONFIG_WINDOW_HEIGHT; list[n++] = (uint32_t) h; }
    if (n == 0)
        return;
    xcb_configure_window(app->connection, client->window, mask, list);
}

bool platform_client_global_position(App *app, AppClient *client, int rel_x, int rel_y, int *global_x, int *global_y) {
    auto cookie = xcb_translate_coordinates(app->connection, client->window,
                                            xcb_setup_roots_iterator(xcb_get_setup(app->connection)).data->root, 0, 0);
    auto reply = xcb_translate_coordinates_reply(app->connection, cookie, NULL);
    if (!reply) {
        fprintf(stderr, "Failed to translate coordinates.\n");
        return false;
    }
    *global_x = reply->dst_x + rel_x;
    *global_y = reply->dst_y + rel_y;
    free(reply);
    return true;
}

bool platform_client_global_bounds(App *app, AppClient *client, int *x, int *y, int *w, int *h) {
    auto trans_cookie = xcb_translate_coordinates(app->connection, client->window, app->screen->root, 0, 0);
    auto trans_reply = xcb_translate_coordinates_reply(app->connection, trans_cookie, nullptr);
    auto geom_cookie = xcb_get_geometry(app->connection, client->window);
    auto geom = xcb_get_geometry_reply(app->connection, geom_cookie, NULL);
    bool ok = trans_reply && geom;
    if (ok) {
        *x = trans_reply->dst_x;
        *y = trans_reply->dst_y;
        *w = geom->width;
        *h = geom->height;
    }
    free(trans_reply);
    free(geom);
    return ok;
}

int platform_root_height(App *app) {
    return app->screen->height_in_pixels;
}

int platform_root_width(App *app) {
    return app->screen->width_in_pixels;
}

void platform_pointer_ungrab(App *app) {
    xcb_ungrab_button(app->connection, XCB_BUTTON_INDEX_ANY, app->grab_window, XCB_MOD_MASK_ANY);
}

void platform_client_set_title(App *app, AppClient *client, const std::string &title, const std::string &icon_name) {
    xcb_ewmh_set_wm_icon_name(&app->ewmh, client->window, icon_name.length(), icon_name.c_str());
    xcb_ewmh_set_wm_name(&app->ewmh, client->window, title.length(), title.c_str());
}

void platform_client_set_transient_for(App *app, AppClient *child, AppClient *parent) {
    xcb_icccm_set_wm_transient_for(app->connection, child->window, parent->window);
}

void platform_client_release_cursor(App *app, AppClient *client) {
    if (client->cursor != (xcb_cursor_t) -1)
        xcb_free_cursor(app->connection, client->cursor);
}
