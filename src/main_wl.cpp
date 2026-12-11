// SPDX-FileCopyrightText: 2026 Smech <andreiionutstefan.smech@gmail.com>, <smech@smech.xyz>
// SPDX-FileCopyrightText: jmanc3 and the other contributors of Winbar (parts taken from Winbar's own files)
// SPDX-License-Identifier: GPL-3.0-only
// winbar-wl: Winbar's start menu on Wayland.  It runs as a background program (started by the SmechDesktop session), owns
// the D-Bus name org.smechdesktop.Winbar and opens or closes the start menu when it receives toggleStartMenu: the
// Meta key (KWin's [ModifierOnlyShortcuts]) and the start button of SmechBar send that call.
// The program that runs the X11 Winbar is src/main.cpp; this is the same start-up with the X11 parts left out.

#include <dbus/dbus.h>
#include <fontconfig/fontconfig.h>
#include <poll.h>
#include <signal.h>
#include <unistd.h>
#include <cmath>
#include <cstring>
#include <filesystem>

#include "app_menu.h"
#include "application.h"
#include "config.h"
#include "dpi.h"
#include "globals.h"
#include "icons.h"
#include "main.h"
#include "search_menu.h"
#include "settings_menu.h"
#include "utility.h"

App *app;
bool restart = false;
bool force_close = false;

static DBusConnection *bus = nullptr;

static void toggle_start_menu() {
    if (auto *menu = client_by_name(app, "app_menu")) {
        client_close_threaded(app, menu);
        return;
    }
    start_app_menu(false);
}

// ---- the Meta key: a global shortcut registered with KWin's KGlobalAccel service over D-Bus ----
// (KWin 6 has no [ModifierOnlyShortcuts] and the daemon does not read system-wide shortcut defaults, so the program that
// owns the menu asks for the shortcut itself, as KDE applications do.)  Meta alone is the "modifier only" sequence
// Qt::META (0x10000000).  It is set explicitly at every start: loading the value KGlobalAccel stored in the user's
// kglobalshortcutsrc gave an empty shortcut after the first run.
static const char *kShortcutComponent = "smechdesktop_startmenu";
static bool shortcut_registered = false;

static bool kglobalaccel_call(const char *method, bool with_keys, int key, unsigned flags) {
    DBusMessage *message = dbus_message_new_method_call("org.kde.kglobalaccel", "/kglobalaccel", "org.kde.KGlobalAccel", method);
    if (!message)
        return false;
    const char *id[4] = {kShortcutComponent, "toggle", "SmechDesktop start menu", "Open or close the start menu"};
    DBusMessageIter it, ids, keys;
    dbus_message_iter_init_append(message, &it);
    dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "s", &ids);
    for (const char *s: id)
        dbus_message_iter_append_basic(&ids, DBUS_TYPE_STRING, &s);
    dbus_message_iter_close_container(&it, &ids);
    if (with_keys) {
        dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "i", &keys);
        dbus_int32_t k = key;
        dbus_message_iter_append_basic(&keys, DBUS_TYPE_INT32, &k);
        dbus_message_iter_close_container(&it, &keys);
        dbus_uint32_t f = flags;
        dbus_message_iter_append_basic(&it, DBUS_TYPE_UINT32, &f);
    }
    DBusError error;
    dbus_error_init(&error);
    DBusMessage *reply = dbus_connection_send_with_reply_and_block(bus, message, 3000, &error);
    dbus_message_unref(message);
    bool ok = reply != nullptr;
    if (!ok)
        fprintf(stderr, "winbar-wl: KGlobalAccel %s failed: %s\n", method, error.message ? error.message : "?");
    if (reply)
        dbus_message_unref(reply);
    dbus_error_free(&error);
    return ok;
}

static void register_meta_shortcut(App *, AppClient *, Timeout *timeout, void *) {
    const int META_ALONE = 0x10000000;                      // Qt::META: the Meta key pressed and released on its own
    const unsigned SET_PRESENT = 2, NO_AUTOLOADING = 4, IS_DEFAULT = 8; // KGlobalAccel::SetShortcutFlag
    if (kglobalaccel_call("doRegister", false, 0, 0) &&
        kglobalaccel_call("setShortcut", true, META_ALONE, IS_DEFAULT) &&
        kglobalaccel_call("setShortcut", true, META_ALONE, SET_PRESENT | NO_AUTOLOADING)) { // not the stored value: it can be empty
        shortcut_registered = true;
        DBusError error;
        dbus_error_init(&error);
        dbus_bus_add_match(bus, "type='signal',interface='org.kde.kglobalaccel.Component',member='globalShortcutPressed'", &error);
        dbus_error_free(&error);
        return;
    }
    // KWin may not be up yet: try again a few times
    static int attempts = 0;
    if (++attempts < 10)
        timeout->keep_running = true;
}

static DBusHandlerResult bus_filter(DBusConnection *connection, DBusMessage *message, void *) {
    if (dbus_message_get_type(message) == DBUS_MESSAGE_TYPE_SIGNAL &&
        dbus_message_has_interface(message, "org.kde.kglobalaccel.Component") &&
        dbus_message_has_member(message, "globalShortcutPressed")) {
        const char *component = nullptr;
        if (dbus_message_get_args(message, nullptr, DBUS_TYPE_STRING, &component, DBUS_TYPE_INVALID) && component &&
            !strcmp(component, kShortcutComponent))
            toggle_start_menu();
        return DBUS_HANDLER_RESULT_HANDLED;
    }
    if (dbus_message_get_type(message) != DBUS_MESSAGE_TYPE_METHOD_CALL)
        return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
    if (!dbus_message_has_interface(message, "org.smechdesktop.Winbar"))
        return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
    if (dbus_message_has_member(message, "toggleStartMenu")) {
        toggle_start_menu();
    } else if (dbus_message_has_member(message, "showStartMenu")) {
        if (!client_by_name(app, "app_menu"))
            start_app_menu(false);
    } else if (dbus_message_has_member(message, "hideStartMenu")) {
        if (auto *menu = client_by_name(app, "app_menu"))
            client_close_threaded(app, menu);
    } else {
        return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
    }
    if (DBusMessage *reply = dbus_message_new_method_return(message)) {
        dbus_connection_send(connection, reply, nullptr);
        dbus_message_unref(reply);
        dbus_connection_flush(connection);
    }
    return DBUS_HANDLER_RESULT_HANDLED;
}

void menu_visibility_changed(bool visible) {
    if (!bus)
        return;
    if (DBusMessage *signal = dbus_message_new_signal("/Winbar", "org.smechdesktop.Winbar", "StartMenuVisible")) {
        dbus_bool_t value = visible;
        dbus_message_append_args(signal, DBUS_TYPE_BOOLEAN, &value, DBUS_TYPE_INVALID);
        dbus_connection_send(bus, signal, nullptr);
        dbus_message_unref(signal);
        dbus_connection_flush(bus);
    }
}

static void bus_wakeup(App *, int, void *) {
    dbus_connection_read_write(bus, 0);
    while (dbus_connection_dispatch(bus) == DBUS_DISPATCH_DATA_REMAINS) {
    }
}

static bool bus_start() {
    DBusError error;
    dbus_error_init(&error);
    bus = dbus_bus_get(DBUS_BUS_SESSION, &error);
    if (!bus) {
        fprintf(stderr, "winbar-wl: no session bus: %s\n", error.message ? error.message : "?");
        dbus_error_free(&error);
        return false;
    }
    dbus_connection_set_exit_on_disconnect(bus, false);
    int result = dbus_bus_request_name(bus, "org.smechdesktop.Winbar", DBUS_NAME_FLAG_DO_NOT_QUEUE, &error);
    if (dbus_error_is_set(&error)) {
        fprintf(stderr, "winbar-wl: cannot own org.smechdesktop.Winbar: %s\n", error.message);
        dbus_error_free(&error);
        return false;
    }
    if (result != DBUS_REQUEST_NAME_REPLY_PRIMARY_OWNER) {
        fprintf(stderr, "winbar-wl: org.smechdesktop.Winbar already has an owner (is winbar-wl already running?)\n");
        return false;
    }
    dbus_connection_add_filter(bus, bus_filter, nullptr, nullptr);
    int fd = -1;
    if (!dbus_connection_get_unix_fd(bus, &fd)) {
        fprintf(stderr, "winbar-wl: cannot get the D-Bus file descriptor\n");
        return false;
    }
    poll_descriptor(app, fd, POLLIN, bus_wakeup, nullptr, "session bus");
    app_timeout_create(app, client_by_name(app, "taskbar"), 1500, register_meta_shortcut, nullptr, "register the Meta shortcut");
    return true;
}

static void load_in_fonts() {
    const char *home = getenv("HOME");
    std::string font_directory(home ? home : "");
    font_directory += "/.config/winbar/fonts";
    FcInit();
    FcConfig *now = FcConfigGetCurrent();
    FcConfigAppFontAddDir(now, (const FcChar8 *) font_directory.c_str());
    FcConfigBuildFonts(now);
}

int main(int argc, char *argv[]) {
    signal(SIGPIPE, SIG_IGN);
    app = app_new();
    if (app == nullptr) {
        fprintf(stderr, "winbar-wl: could not start (no Wayland compositor with layer-shell?)\n");
        return 1;
    }
    global = new globals;

    dpi_setup(app);
    config->dpi = 1;
    for (auto *s: screens)
        if (s->is_primary) {
            config->dpi = std::max(1.0, std::round(s->height_in_pixels / 1080.0 * 2) / 2);
        }
    read_settings_file();
    if (!winbar_settings->auto_dpi)
        config->dpi = ((float) winbar_settings->scale_amount) / 100.0f;
    // the bar below the menu is SmechBar's: its height decides where the menu sits
    int bar_height = 56;
    if (const char *h = getenv("SMECHBAR_BAR_HEIGHT"))
        bar_height = std::max(0, atoi(h));
    config->taskbar_height = bar_height;
    // the text font of the menu: the user's choice, else Inter (a packaged open font; upstream's default is a Microsoft font)
    config->font = winbar_settings->user_font.empty() ? "Inter" : winbar_settings->user_font;
    load_in_fonts();
    set_icons_path_and_possibly_update(app);

    // start_app_menu hangs the menu under a client called "taskbar"; here it is an invisible stand-in (never shown)
    Settings stand_in;
    stand_in.w = 1;
    stand_in.h = 1;
    AppClient *bar = client_new(app, stand_in, "taskbar");
    bar->bounds->x = 0;
    bar->bounds->y = app->bounds.h - bar_height;
    bar->bounds->w = app->bounds.w;
    bar->bounds->h = bar_height;
    // the menu reads the width of the start button ("super") to line up its left column with it
    Container *super = bar->root->child(bar_height, bar_height);
    super->name = "super";
    super->real_bounds = Bounds(0, 0, bar_height, bar_height);
    Container *field_search = bar->root->child(0, 0);
    field_search->name = "field_search";
    field_search->exists = false;

    bar->screen_information = screens.empty() ? nullptr : screens[0];
    // the pictures the menu uses for an app that has no icon (the X11 taskbar makes them when it starts)
    global->unknown_icon_16 = accelerated_surface(app, bar, 16 * config->dpi, 16 * config->dpi);
    global->unknown_icon_24 = accelerated_surface(app, bar, 24 * config->dpi, 24 * config->dpi);
    global->unknown_icon_32 = accelerated_surface(app, bar, 32 * config->dpi, 32 * config->dpi);
    global->unknown_icon_64 = accelerated_surface(app, bar, 64 * config->dpi, 64 * config->dpi);
    paint_surface_with_image(global->unknown_icon_16, as_resource_path("unknown-16.svg"), 16 * config->dpi, nullptr);
    paint_surface_with_image(global->unknown_icon_24, as_resource_path("unknown-24.svg"), 24 * config->dpi, nullptr);
    paint_surface_with_image(global->unknown_icon_32, as_resource_path("unknown-32.svg"), 32 * config->dpi, nullptr);
    paint_surface_with_image(global->unknown_icon_64, as_resource_path("unknown-64.svg"), 64 * config->dpi, nullptr);
    
    load_all_desktop_files();
    load_historic_apps();
    load_live_tiles();

    if (!bus_start())
        return 1;

    app_main(app);

    unload_icons();
    app_clean(app);
    if (bus)
        dbus_connection_unref(bus);
    if (restart) { // the menu's "Reload" entry
        execv("/proc/self/exe", argv);
        perror("winbar-wl: cannot restart");
    }
    return 0;
}
