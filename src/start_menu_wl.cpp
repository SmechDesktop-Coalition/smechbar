// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Smech <andreiionutstefan.smech@gmail.com>, <smech@smech.xyz>
//
// The SmechDesktop start menu: a floating rounded card above the bar with a grid of app icons (recently added apps first,
// then all apps A to Z) and a row of quick actions (settings, lock, sign out, restart, shut down).  It replaces the
// Windows-10-style menu of src/app_menu.cpp in the Wayland build; that one stays available for comparison with
// WINBAR_CLASSIC_MENU=1.  It uses Winbar's engine (containers, painting, input, launching) and its list of apps
// (`launchers`, read from the .desktop files and their icons by app_menu.cpp and icons.cpp), and draws everything itself
// with cairo and pango.  Fonts: the text font of the settings (Inter by default) and Material Icons (ligature names) for
// the action buttons; both are packaged fonts, nothing is bundled.
// Colors come from smechdesktop-brand (the same palette as SmechBar), with neutral defaults.

#include <pango/pangocairo.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "app_menu.h"
#include "application.h"
#include "config.h"
#include "container.h"
#include "globals.h"
#include "main.h"
#include "simple_dbus.h"
#include "utility.h"

void start_app_menu_classic(bool autoclose);

namespace {

struct Color {
    double r, g, b;
};

Color parse_hex(const std::string &s, Color fallback) {
    unsigned v;
    if (s.size() >= 7 && s[0] == '#' && sscanf(s.c_str() + 1, "%6x", &v) == 1)
        return {((v >> 16) & 255) / 255.0, ((v >> 8) & 255) / 255.0, (v & 255) / 255.0};
    return fallback;
}

Color brand(const char *key, const char *def, Color fallback) {
    std::string command = std::string("smechdesktop-brand ") + key + " '" + def + "' 2>/dev/null";
    char out[64] = "";
    if (FILE *f = popen(command.c_str(), "r")) {
        if (fgets(out, sizeof out, f))
            out[strcspn(out, "\n")] = 0;
        pclose(f);
    }
    return parse_hex(out[0] ? out : def, fallback);
}

struct Palette {
    Color background, surface, text, accent;
};

Palette load_palette() {
    Palette p;
    p.background = brand("BackgroundColor", "#1e2126", {0.118, 0.129, 0.149});
    p.surface = brand("SurfaceColor", "#2b2f36", {0.169, 0.184, 0.212});
    p.text = brand("TextColor", "#e6edf3", {0.902, 0.929, 0.953});
    p.accent = brand("AccentColor", "#7aa2c8", {0.478, 0.635, 0.784});
    return p;
}

enum Action { A_NONE = -1, A_SETTINGS, A_LOCK, A_LOGOUT, A_RESTART, A_SHUTDOWN, A_COUNT };

// code points of the Material Icons font: settings, lock, logout, restart_alt, power_settings_new
const char *action_glyph[A_COUNT] = {"\xee\xa2\xb8", "\xee\xa2\x97", "\xee\xa6\xba", "\xef\x81\x93", "\xee\xa2\xac"};
const char *action_label[A_COUNT] = {"Settings", "Lock screen", "Sign out", "Restart", "Shut down"};

struct Item {
    bool header = false;
    std::string title;           // section title when header
    Launcher *launcher = nullptr;
    double x = 0, y = 0, w = 0, h = 0;   // in content coordinates (before scrolling)
};

struct State {
    Palette palette;
    std::vector<Item> items;
    double scroll = 0, content_h = 0;
    int hover = -1;              // index in items
    int selected = -1;           // keyboard selection, index in items
    int hover_action = A_NONE;
    int ticks = 0;               // icon refresh ticks while icons are still loading
    double dpi = 1;
};

State *S = nullptr;

// geometry, all multiplied by the dpi scale
double dpi() { return S ? S->dpi : 1; }
double PAD() { return 18 * dpi(); }
double HEADER() { return 64 * dpi(); }
double PANEL_W() { return 468 * dpi(); }
double CELL_H() { return 96 * dpi(); }
double ICON() { return 44 * dpi(); }
double SECTION_H() { return 34 * dpi(); }
const int COLS = 5;

double cell_w() { return (PANEL_W() - 2 * PAD()) / COLS; }

Bounds action_bounds(int i, double panel_w) {
    double s = 36 * dpi(), gap = 4 * dpi();
    double total = A_COUNT * s + (A_COUNT - 1) * gap;
    double x = panel_w - PAD() + 4 * dpi() - total + i * (s + gap);
    return Bounds(x, (HEADER() - s) / 2 + 2 * dpi(), s, s);
}

Bounds grid_area(double w, double h) {
    return Bounds(0, HEADER(), w, h - HEADER() - 10 * dpi());
}

void build_items() {
    std::vector<Launcher *> apps;
    for (auto *l: launchers)
        if (l && !l->name.empty() && !l->exec.empty())
            apps.push_back(l);
    auto lower = [](std::string s) {
        for (auto &c: s) c = (char) tolower((unsigned char) c);
        return s;
    };
    std::vector<Launcher *> recent, rest;
    for (auto *l: apps)
        (l->app_menu_priority == 1 ? recent : rest).push_back(l);
    std::sort(recent.begin(), recent.end(), [](Launcher *a, Launcher *b) { return a->time_modified > b->time_modified; });
    if (recent.size() > COLS)
        rest.insert(rest.end(), recent.begin() + COLS, recent.end()), recent.resize(COLS);
    std::sort(rest.begin(), rest.end(), [&](Launcher *a, Launcher *b) { return lower(a->name) < lower(b->name); });

    S->items.clear();
    double y = 0, pad = PAD();
    auto section = [&](const char *title, const std::vector<Launcher *> &list) {
        if (list.empty())
            return;
        Item h;
        h.header = true;
        h.title = title;
        h.x = pad;
        h.y = y;
        h.w = PANEL_W() - 2 * pad;
        h.h = SECTION_H();
        S->items.push_back(h);
        y += SECTION_H();
        for (size_t i = 0; i < list.size(); i++) {
            Item it;
            it.launcher = list[i];
            it.x = pad + (i % COLS) * cell_w();
            it.y = y + (i / COLS) * CELL_H();
            it.w = cell_w();
            it.h = CELL_H();
            S->items.push_back(it);
        }
        y += ((list.size() + COLS - 1) / COLS) * CELL_H() + 6 * dpi();
    };
    section("Recently added", recent);
    section("All apps", rest);
    S->content_h = y;
}

void clamp_scroll(double view_h) {
    double max_scroll = std::max(0.0, S->content_h - view_h);
    S->scroll = std::max(0.0, std::min(S->scroll, max_scroll));
}

void rounded(cairo_t *cr, double x, double y, double w, double h, double r) {
    cairo_new_sub_path(cr);
    cairo_arc(cr, x + w - r, y + r, r, -M_PI / 2, 0);
    cairo_arc(cr, x + w - r, y + h - r, r, 0, M_PI / 2);
    cairo_arc(cr, x + r, y + h - r, r, M_PI / 2, M_PI);
    cairo_arc(cr, x + r, y + r, r, M_PI, 3 * M_PI / 2);
    cairo_close_path(cr);
}

void set(cairo_t *cr, Color c, double a) { cairo_set_source_rgba(cr, c.r, c.g, c.b, a); }

// one line of text; returns its width
int text(cairo_t *cr, const std::string &font, double size, PangoWeight weight, Color c, double a, const std::string &s,
         double x, double y, double max_w = -1, PangoAlignment align = PANGO_ALIGN_LEFT, int lines = 1) {
    PangoLayout *layout = get_cached_pango_font(cr, font, (int) size, weight);
    // a long name is cut with an ellipsis, never broken with a hyphen
    PangoAttrList *attributes = pango_attr_list_new();
    pango_attr_list_insert(attributes, pango_attr_insert_hyphens_new(FALSE));
    pango_layout_set_attributes(layout, attributes);
    pango_attr_list_unref(attributes);
    pango_layout_set_alignment(layout, align);
    pango_layout_set_wrap(layout, PANGO_WRAP_WORD_CHAR);
    pango_layout_set_ellipsize(layout, max_w > 0 ? PANGO_ELLIPSIZE_END : PANGO_ELLIPSIZE_NONE);
    pango_layout_set_width(layout, max_w > 0 ? (int) (max_w * PANGO_SCALE) : -1);
    pango_layout_set_height(layout, max_w > 0 ? -lines : -1);
    pango_layout_set_text(layout, s.data(), (int) s.size());
    int w = 0, h = 0;
    pango_layout_get_pixel_size_safe(layout, &w, &h);
    set(cr, c, a);
    cairo_move_to(cr, x, y);
    pango_cairo_show_layout(cr, layout);
    return w;
}

void draw_icon(cairo_t *cr, Launcher *l, double x, double y, double size) {
    cairo_surface_t *icon = l->icon_48__ ? l->icon_48__ : (l->icon_64__ ? l->icon_64__ : l->icon_32__);
    if (icon && cairo_surface_status(icon) == CAIRO_STATUS_SUCCESS) {
        double w = cairo_image_surface_get_width(icon), h = cairo_image_surface_get_height(icon);
        if (w > 0 && h > 0) {
            double scale = std::min(size / w, size / h);
            cairo_save(cr);
            cairo_translate(cr, x + (size - w * scale) / 2, y + (size - h * scale) / 2);
            cairo_scale(cr, scale, scale);
            cairo_set_source_surface(cr, icon, 0, 0);
            cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_BEST);
            cairo_paint(cr);
            cairo_restore(cr);
            return;
        }
    }
    // no icon (yet): a tile with the first letter
    set(cr, S->palette.accent, 0.22);
    rounded(cr, x + 2, y + 2, size - 4, size - 4, size * 0.26);
    cairo_fill(cr);
    std::string letter = l->name.empty() ? "?" : l->name.substr(0, 1);
    for (auto &c: letter) c = (char) toupper((unsigned char) c);
    PangoLayout *layout = get_cached_pango_font(cr, config->font, (int) (size * 0.46), PANGO_WEIGHT_BOLD);
    pango_layout_set_attributes(layout, nullptr);
    pango_layout_set_width(layout, -1);
    pango_layout_set_ellipsize(layout, PANGO_ELLIPSIZE_NONE);
    pango_layout_set_text(layout, letter.data(), (int) letter.size());
    int w = 0, h = 0;
    pango_layout_get_pixel_size_safe(layout, &w, &h);
    set(cr, S->palette.accent, 1);
    cairo_move_to(cr, x + (size - w) / 2.0, y + (size - h) / 2.0);
    pango_cairo_show_layout(cr, layout);
}

void paint_menu(AppClient *client, cairo_t *cr, Container *container) {
    if (!S)
        return;
    double W = container->real_bounds.w, H = container->real_bounds.h;
    const Palette &p = S->palette;

    // clear (the surface is translucent), then the card
    cairo_save(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
    cairo_paint(cr);
    cairo_restore(cr);
    double radius = 18 * dpi();
    rounded(cr, 0.5, 0.5, W - 1, H - 1, radius);
    set(cr, p.background, 0.97);
    cairo_fill_preserve(cr);
    set(cr, p.text, 0.10);
    cairo_set_line_width(cr, 1);
    cairo_stroke(cr);

    // header: title (or the name of the hovered action) and the action buttons
    std::string title = S->hover_action != A_NONE ? action_label[S->hover_action] : "Applications";
    text(cr, config->font, 17 * dpi(), PANGO_WEIGHT_BOLD, p.text, 1, title, PAD(), (HEADER() - 24 * dpi()) / 2 + 2 * dpi());
    for (int i = 0; i < A_COUNT; i++) {
        Bounds b = action_bounds(i, W);
        bool hot = S->hover_action == i;
        if (hot) {
            set(cr, i == A_SHUTDOWN ? Color{0.86, 0.33, 0.33} : p.accent, i == A_SHUTDOWN ? 0.9 : 0.85);
            rounded(cr, b.x, b.y, b.w, b.h, b.h / 2);
            cairo_fill(cr);
        }
        PangoLayout *layout = get_cached_pango_font(cr, "Material Icons", (int) (20 * dpi()), PANGO_WEIGHT_NORMAL);
        pango_layout_set_attributes(layout, nullptr);
        pango_layout_set_width(layout, -1);
        pango_layout_set_ellipsize(layout, PANGO_ELLIPSIZE_NONE);
        pango_layout_set_text(layout, action_glyph[i], -1);
        int w = 0, h = 0;
        pango_layout_get_pixel_size_safe(layout, &w, &h);
        set(cr, hot ? p.background : p.text, hot ? 1 : 0.85);
        cairo_move_to(cr, b.x + (b.w - w) / 2.0, b.y + (b.h - h) / 2.0);
        pango_cairo_show_layout(cr, layout);
    }
    set(cr, p.text, 0.08);
    cairo_rectangle(cr, PAD(), HEADER() - 1, W - 2 * PAD(), 1);
    cairo_fill(cr);

    // the grid, clipped under the header
    Bounds area = grid_area(W, H);
    clamp_scroll(area.h);
    cairo_save(cr);
    cairo_rectangle(cr, area.x, area.y, area.w, area.h);
    cairo_clip(cr);
    for (size_t i = 0; i < S->items.size(); i++) {
        const Item &it = S->items[i];
        double x = it.x, y = area.y + it.y - S->scroll;
        if (y + it.h < area.y || y > area.y + area.h)
            continue;
        if (it.header) {
            text(cr, config->font, 11.5 * dpi(), PANGO_WEIGHT_BOLD, p.accent, 0.95, it.title, x, y + 10 * dpi());
            continue;
        }
        bool hot = (int) i == S->hover, sel = (int) i == S->selected;
        if (hot || sel) {
            set(cr, p.text, hot ? 0.09 : 0.06);
            rounded(cr, x + 2, y + 2, it.w - 4, it.h - 4, 12 * dpi());
            cairo_fill(cr);
            if (sel) {
                set(cr, p.accent, 0.9);
                cairo_set_line_width(cr, 1.5 * dpi());
                rounded(cr, x + 2.5, y + 2.5, it.w - 5, it.h - 5, 12 * dpi());
                cairo_stroke(cr);
            }
        }
        draw_icon(cr, it.launcher, x + (it.w - ICON()) / 2, y + 9 * dpi(), ICON());
        text(cr, config->font, 11 * dpi(), PANGO_WEIGHT_NORMAL, p.text, 0.92, it.launcher->name, x + 5 * dpi(),
             y + 9 * dpi() + ICON() + 6 * dpi(), it.w - 10 * dpi(), PANGO_ALIGN_CENTER, 2);
    }
    cairo_restore(cr);

    // scroll bar
    if (S->content_h > area.h) {
        double track = area.h - 8 * dpi(), th = std::max(28 * dpi(), track * area.h / S->content_h);
        double ty = area.y + 4 * dpi() + (track - th) * (S->scroll / (S->content_h - area.h));
        set(cr, p.text, 0.22);
        rounded(cr, W - 8 * dpi(), ty, 3 * dpi(), th, 1.5 * dpi());
        cairo_fill(cr);
    }
}

int item_at(AppClient *client, double mx, double my) {
    Bounds area = grid_area(client->bounds->w, client->bounds->h);
    if (my < area.y || my > area.y + area.h)
        return -1;
    for (size_t i = 0; i < S->items.size(); i++) {
        const Item &it = S->items[i];
        if (it.header)
            continue;
        double y = area.y + it.y - S->scroll;
        if (mx >= it.x && mx < it.x + it.w && my >= y && my < y + it.h)
            return (int) i;
    }
    return -1;
}

int action_at(AppClient *client, double mx, double my) {
    for (int i = 0; i < A_COUNT; i++) {
        Bounds b = action_bounds(i, client->bounds->w);
        if (mx >= b.x && mx < b.x + b.w && my >= b.y && my < b.y + b.h)
            return i;
    }
    return A_NONE;
}

void close_menu(AppClient *client) {
    client_close_threaded(client->app, client);
}

void launch(AppClient *client, Launcher *l) {
    launch_command(l->exec);
    close_menu(client);
}

void run_action(AppClient *client, int action) {
    switch (action) {
        case A_SETTINGS: launch_command("smechdesktop-settings"); break;
        case A_LOCK: launch_command("loginctl lock-session"); break;
        case A_LOGOUT: dbus_computer_logoff(); break;
        case A_RESTART: dbus_computer_restart(); break;
        case A_SHUTDOWN: dbus_computer_shut_down(); break;
    }
    close_menu(client);
}

void motion(AppClient *client, cairo_t *cr, Container *container) {
    if (!S)
        return;
    S->hover_action = action_at(client, client->mouse_current_x, client->mouse_current_y);
    S->hover = S->hover_action != A_NONE ? -1 : item_at(client, client->mouse_current_x, client->mouse_current_y);
    if (S->hover >= 0)
        S->selected = -1; // the mouse takes over from the keyboard selection
}

void leave(AppClient *client, cairo_t *cr, Container *container) {
    if (S) {
        S->hover = -1;
        S->hover_action = A_NONE;
    }
}

void clicked(AppClient *client, cairo_t *cr, Container *container) {
    if (!S || container->state.mouse_button_pressed != 1)
        return;
    int action = action_at(client, client->mouse_current_x, client->mouse_current_y);
    if (action != A_NONE) {
        run_action(client, action);
        return;
    }
    int i = item_at(client, client->mouse_current_x, client->mouse_current_y);
    if (i >= 0)
        launch(client, S->items[i].launcher);
}

void scrolled(AppClient *client, cairo_t *cr, Container *container, int x, int y, bool touchpad) {
    if (!S)
        return;
    S->scroll -= y;
    Bounds area = grid_area(client->bounds->w, client->bounds->h);
    clamp_scroll(area.h);
    motion(client, cr, container);
}

// the keyboard selection moves to the nearest app in the wanted direction
void move_selection(AppClient *client, int dx, int dy) {
    int cur = S->selected;
    if (cur < 0) {
        for (size_t i = 0; i < S->items.size(); i++)
            if (!S->items[i].header) {
                S->selected = (int) i;
                break;
            }
        return;
    }
    const Item &c = S->items[cur];
    int best = -1;
    double best_score = 1e18;
    for (size_t i = 0; i < S->items.size(); i++) {
        const Item &o = S->items[i];
        if (o.header || (int) i == cur)
            continue;
        double ddx = o.x - c.x, ddy = o.y - c.y;
        if (dx != 0) {
            if (std::fabs(ddy) > 1 || ddx * dx <= 0) continue;
            double score = std::fabs(ddx);
            if (score < best_score) best_score = score, best = (int) i;
        } else {
            if (ddy * dy <= 0) continue;
            double score = std::fabs(ddy) * 1000 + std::fabs(ddx);
            if (score < best_score) best_score = score, best = (int) i;
        }
    }
    if (dx != 0 && best < 0) { // end of a row: continue on the next/previous row
        for (int i = cur + dx; i >= 0 && i < (int) S->items.size(); i += dx)
            if (!S->items[i].header) { best = i; break; }
    }
    if (best >= 0)
        S->selected = best;
    // keep it in view
    Bounds area = grid_area(client->bounds->w, client->bounds->h);
    const Item &n = S->items[S->selected];
    if (n.y - SECTION_H() < S->scroll) S->scroll = std::max(0.0, n.y - SECTION_H());
    if (n.y + n.h > S->scroll + area.h) S->scroll = n.y + n.h - area.h;
    clamp_scroll(area.h);
}

void key(AppClient *client, cairo_t *cr, Container *container, bool is_string, xkb_keysym_t keysym, char string[64],
         uint16_t mods, xkb_key_direction direction) {
    if (!S || direction == XKB_KEY_UP)
        return;
    switch (keysym) {
        case XKB_KEY_Escape: close_menu(client); break;
        case XKB_KEY_Left: move_selection(client, -1, 0); break;
        case XKB_KEY_Right: move_selection(client, 1, 0); break;
        case XKB_KEY_Up: move_selection(client, 0, -1); break;
        case XKB_KEY_Down: move_selection(client, 0, 1); break;
        case XKB_KEY_Page_Down: S->scroll += 300 * dpi(); clamp_scroll(grid_area(client->bounds->w, client->bounds->h).h); break;
        case XKB_KEY_Page_Up: S->scroll -= 300 * dpi(); clamp_scroll(grid_area(client->bounds->w, client->bounds->h).h); break;
        case XKB_KEY_Return:
        case XKB_KEY_KP_Enter:
            if (S->selected >= 0)
                launch(client, S->items[S->selected].launcher);
            break;
    }
}

void closed(AppClient *client) {
    delete S;
    S = nullptr;
}

// the icons are loaded by a background thread: repaint a few times so they appear
void refresh_icons(App *app, AppClient *client, Timeout *timeout, void *) {
    if (!S || !valid_client(app, client)) {
        return;
    }
    request_refresh(app, client);
    timeout->keep_running = ++S->ticks < 12;
}

} // namespace

void start_app_menu(bool autoclose) {
    if (getenv("WINBAR_CLASSIC_MENU")) {
        start_app_menu_classic(autoclose);
        return;
    }
    if (S)
        return;
    auto *bar = client_by_name(app, "taskbar");
    if (!bar)
        return;
    S = new State;
    S->dpi = config->dpi;
    S->palette = load_palette();
    build_items();

    Settings settings;
    settings.force_position = true;
    settings.w = PANEL_W();
    // as tall as its content (header, apps, a little air), at least 300 and at most 600 pixels, and always on the screen
    double wanted = HEADER() + S->content_h + 16 * S->dpi;
    settings.h = std::max(300 * S->dpi, std::min({wanted, 600 * S->dpi, app->bounds.h - config->taskbar_height - 24 * S->dpi}));
    if (const char *fixed = getenv("WINBAR_MENU_HEIGHT")) // a fixed card height, for the UI tests
        settings.h = std::max(200, atoi(fixed));
    settings.x = 8;
    settings.y = app->bounds.h - config->taskbar_height - 8 - settings.h;
    settings.skip_taskbar = true;
    settings.decorations = false;
    settings.blur = false; // the card is nearly opaque; a blur region would show square corners

    PopupSettings popup_settings;
    popup_settings.name = "app_menu";
    popup_settings.takes_input_focus = true;
    AppClient *client = bar->create_popup(popup_settings, settings);
    if (!client) {
        delete S;
        S = nullptr;
        return;
    }
    client->limit_fps = false;
    client->when_closed = closed;
    Container *root = client->root;
    root->when_paint = paint_menu;
    root->when_mouse_motion = motion;
    root->when_mouse_enters_container = motion;
    root->when_mouse_leaves_container = leave;
    root->when_clicked = clicked;
    root->when_fine_scrolled = scrolled;
    root->when_key_event = key;
    app_timeout_create(app, client, 600, refresh_icons, nullptr, "start menu: icons arrive");
    client_show(app, client);
}
