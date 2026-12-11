// SPDX-FileCopyrightText: 2026 Smech <andreiionutstefan.smech@gmail.com>, <smech@smech.xyz>
// SPDX-FileCopyrightText: jmanc3 and the other contributors of Winbar (parts taken from Winbar's own files)
// SPDX-License-Identifier: GPL-3.0-only
// Pieces of Winbar that the start menu (src/app_menu.cpp) calls but that belong to parts of Winbar the Wayland build does
// not contain yet: the X11 taskbar, the search menu and the D-Bus services of the X11 build.  Each function here is the
// smallest honest version: either it does what the menu needs on Wayland, or it does nothing because the part it talks
// to does not exist in this process (SmechBar, a separate program, is the bar).  WAYLAND-PORT.md lists them.

#include "application.h"
#include "components.h"
#include "config.h"
#include "container.h"
#include "main.h"
#include "settings_menu.h"
#include "simple_dbus.h"
#include "taskbar.h"
#include "search_menu.h"
#include "windows_selector.h"
#include "audio.h"
#include "utility.h"

#include <cstdlib>
#include <string>
#include <unistd.h>

// ---- variables other files declare ----
std::string active_tab = "Apps";
std::vector<SleptWindows *> slept;
bool bluetooth_running = false;
bool allow_audio_thread_creation = true;

// ---- the taskbar: the bar is SmechBar, a different process, so nothing to show or hide here ----
void show_taskbar_for_start_menu() {}
void restore_taskbar_after_start_menu() {}
void active_window_changed(PlatformWindowId new_active_window) {}
void on_desktop_change() {}
void label_change(AppClient *taskbar) {}
void update_time(App *app, AppClient *client, Timeout *timeout, void *data) {}
int icon_width() { return (int) (48 * config->dpi); }
void set_textarea_active() {}
void set_textarea_inactive() {}

TextAreaSettings::TextAreaSettings(float scale) : ScrollPaneSettings(scale) {}

gl_surface::gl_surface() {}

// ---- search: not part of this port ----
void start_search_menu() {}

// the list of recently launched apps that the search menu keeps; the start menu does not use it
void load_historic_apps() {}

bool script_exists(const std::string &name) {
    // the X11 build keeps a list of scripts found for the search menu; look the program up in PATH instead
    const char *path = getenv("PATH");
    if (!path)
        return false;
    std::string p(path);
    size_t start = 0;
    while (start <= p.size()) {
        size_t end = p.find(':', start);
        if (end == std::string::npos)
            end = p.size();
        std::string candidate = p.substr(start, end - start) + "/" + name;
        if (access(candidate.c_str(), X_OK) == 0)
            return true;
        start = end + 1;
    }
    return false;
}

// ---- drawing helper that lives in volume_menu.cpp in the X11 build ----
void
rounded_rect(AppClient *client, double corner_radius, double x, double y, double width, double height, ArgbColor color,
             float stroke_w) {
    draw_round_rect(client, color, Bounds(x, y, width, height), corner_radius, stroke_w);
}

// ---- session actions (simple_dbus.cpp in the X11 build): logind does the work ----
static void run(const char *command) {
    if (system(command) != 0)
        fprintf(stderr, "winbar-wl: command failed: %s\n", command);
}

void dbus_computer_logoff() { run("loginctl terminate-session \"${XDG_SESSION_ID:-self}\" &"); }

void dbus_computer_restart() { run("systemctl reboot &"); }

void dbus_computer_shut_down() { run("systemctl poweroff &"); }

void dbus_open_in_folder(std::string path) {
    auto slash = path.rfind('/');
    std::string directory = slash == std::string::npos ? "." : path.substr(0, slash);
    std::string command = "xdg-open '";
    for (char c: directory) {
        if (c == '\'')
            command += "'\\''";
        else
            command += c;
    }
    command += "' &";
    run(command.c_str());
}
