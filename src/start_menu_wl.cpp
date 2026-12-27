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

#include <chrono>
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
// Material Icons: search (U+E8B6), close (U+E5CD)
const char *GLYPH_BACK = "\xee\x97\x84"; // arrow_back (U+E5C4)
const char *GLYPH_SEARCH = "\xee\xa2\xb6", *GLYPH_CLOSE = "\xee\x97\x8d";

struct Item {
    bool header = false;
    std::string title;           // section title when header
    Launcher *launcher = nullptr;
    double x = 0, y = 0, w = 0, h = 0;   // in content coordinates (before scrolling)
};

enum Mode { M_HOME, M_ALL, M_SEARCH };
enum Pill { P_NONE = -1, P_SEARCH, P_ALL };

struct State {
    Mode mode = M_HOME;
    std::string query;           // the search text (search mode)
    int hover_pill = P_NONE;
    bool hover_back = false;
    int hover_letter = -1;       // index in letters (all-apps mode)
    std::vector<std::pair<char, double>> letters;   // the A-Z index: letter and the content y of its section
    Palette palette;
    std::vector<Item> items;
    double scroll = 0, content_h = 0;
    int hover = -1;              // index in items
    int selected = -1;           // keyboard selection, index in items
    int hover_action = A_NONE;
    int armed = A_NONE;          // session action waiting for its second click
    std::chrono::steady_clock::time_point armed_at;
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
double TOOLBAR() { return 56 * dpi(); }
const int COLS = 5;

double cell_w() { return (PANEL_W() - 2 * PAD()) / COLS; }

// the back arrow at the left of the header (all-apps and search views)
Bounds back_bounds() {
    double s = 36 * dpi();
    return Bounds(PAD() - 6 * dpi(), (HEADER() - s) / 2 + 2 * dpi(), s, s);
}

Bounds action_bounds(int i, double panel_w) {
    double s = 36 * dpi(), gap = 4 * dpi();
    double total = A_COUNT * s + (A_COUNT - 1) * gap;
    double x = panel_w - PAD() + 4 * dpi() - total + i * (s + gap);
    return Bounds(x, (HEADER() - s) / 2 + 2 * dpi(), s, s);
}

Bounds grid_area(double w, double h) {
    return Bounds(0, HEADER() + TOOLBAR(), w, h - HEADER() - TOOLBAR() - 10 * dpi());
}

// the two pills under the header: the search field (wide) and the all-apps toggle
Bounds pill_bounds(int i, double panel_w) {
    double h = 34 * dpi(), y = HEADER() + 12 * dpi(); // clear of the divider line above
    double all_w = 88 * dpi(), gap = 8 * dpi();
    if (i == P_ALL)
        return Bounds(panel_w - PAD() - all_w, y, all_w, h);
    return Bounds(PAD(), y, panel_w - 2 * PAD() - all_w - gap, h);
}

// the A-Z index on the right edge in all-apps mode
Bounds letter_bounds(size_t i, double panel_w, double area_y, double area_h, size_t n) {
    double step = std::min(18 * dpi(), (area_h - 8 * dpi()) / std::max<size_t>(n, 1));
    return Bounds(panel_w - PAD() + 1 * dpi(), area_y + 4 * dpi() + i * step, PAD() - 3 * dpi(), step);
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
    S->letters.clear();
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
    if (S->mode == M_SEARCH) {
        // rank: name starts with the text, a word of the name starts with it, the name contains it, the command contains it
        std::string q = lower(S->query);
        std::vector<std::pair<int, Launcher *>> hits;
        for (auto *l: apps) {
            std::string n = lower(l->name), e = lower(l->exec);
            int score = -1;
            if (q.empty()) score = 0;
            else if (n.compare(0, q.size(), q) == 0) score = 0;
            else if (n.find(" " + q) != std::string::npos) score = 1;
            else if (n.find(q) != std::string::npos) score = 2;
            else if (e.find(q) != std::string::npos) score = 3;
            if (score >= 0)
                hits.push_back({score, l});
        }
        std::sort(hits.begin(), hits.end(), [&](auto &a, auto &b) {
            return a.first != b.first ? a.first < b.first : lower(a.second->name) < lower(b.second->name);
        });
        std::vector<Launcher *> found;
        for (auto &h: hits) found.push_back(h.second);
        section(S->query.empty() ? "Type to search" : (found.empty() ? "No apps found" : "Apps"), found);
    } else if (S->mode == M_ALL) {
        // one section per first letter; names that do not start with a letter go under "#"
        std::vector<Launcher *> sorted = apps;
        std::sort(sorted.begin(), sorted.end(), [&](Launcher *a, Launcher *b) { return lower(a->name) < lower(b->name); });
        auto first = [](Launcher *l) {
            char c = l->name.empty() ? '#' : (char) toupper((unsigned char) l->name[0]);
            return (c >= 'A' && c <= 'Z') ? c : '#';
        };
        std::vector<char> order;
        for (char c = 'A'; c <= 'Z'; c++) order.push_back(c);
        order.push_back('#');
        for (char c: order) {
            std::vector<Launcher *> group;
            for (auto *l: sorted)
                if (first(l) == c)
                    group.push_back(l);
            if (group.empty())
                continue;
            S->letters.push_back({c, y});
            section(std::string(1, c).c_str(), group);
        }
    } else {
        section("Recently added", recent);
        section("All apps", rest);
    }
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

// a Material Icons glyph centered in a box; returns nothing
void glyph(cairo_t *cr, const char *g, double size, double x, double y, double w, double h, Color c, double a) {
    PangoLayout *layout = get_cached_pango_font(cr, "Material Icons", (int) size, PANGO_WEIGHT_NORMAL);
    pango_layout_set_attributes(layout, nullptr);
    pango_layout_set_width(layout, -1);
    pango_layout_set_ellipsize(layout, PANGO_ELLIPSIZE_NONE);
    pango_layout_set_text(layout, g, -1);
    int gw = 0, gh = 0;
    pango_layout_get_pixel_size_safe(layout, &gw, &gh);
    set(cr, c, a);
    cairo_move_to(cr, x + (w - gw) / 2.0, y + (h - gh) / 2.0);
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
    std::string title = S->armed != A_NONE ? std::string(action_label[S->armed]) + "? Click again"
                        : S->hover_action != A_NONE ? action_label[S->hover_action]
                        : S->mode == M_ALL ? "All apps" : S->mode == M_SEARCH ? "Search" : "Applications";
    double title_x = PAD();
    if (S->mode != M_HOME) {
        Bounds bb = back_bounds();
        if (S->hover_back) {
            set(cr, p.text, 0.12);
            rounded(cr, bb.x, bb.y, bb.w, bb.h, bb.h / 2);
            cairo_fill(cr);
        }
        glyph(cr, GLYPH_BACK, 22 * dpi(), bb.x, bb.y, bb.w, bb.h, p.text, 0.9);
        title_x = bb.x + bb.w + 4 * dpi();
    }
    text(cr, config->font, 17 * dpi(), PANGO_WEIGHT_BOLD, p.text, 1, title, title_x, (HEADER() - 24 * dpi()) / 2 + 2 * dpi());
    for (int i = 0; i < A_COUNT; i++) {
        Bounds b = action_bounds(i, W);
        bool hot = S->hover_action == i || S->armed == i; // armed stays lit until confirmed or cancelled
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

    // toolbar: the search field and the all-apps toggle
    {
        Bounds sb = pill_bounds(P_SEARCH, W);
        bool searching = S->mode == M_SEARCH;
        set(cr, p.text, searching ? 0.12 : (S->hover_pill == P_SEARCH ? 0.12 : 0.07));
        rounded(cr, sb.x, sb.y, sb.w, sb.h, sb.h / 2);
        cairo_fill(cr);
        if (searching) {
            set(cr, p.accent, 0.9);
            cairo_set_line_width(cr, 1.5 * dpi());
            rounded(cr, sb.x + 0.75, sb.y + 0.75, sb.w - 1.5, sb.h - 1.5, sb.h / 2);
            cairo_stroke(cr);
        }
        glyph(cr, GLYPH_SEARCH, 19 * dpi(), sb.x + 6 * dpi(), sb.y, 28 * dpi(), sb.h, p.text, 0.75);
        double tx = sb.x + 36 * dpi(), ty = sb.y + (sb.h - 17 * dpi()) / 2 - 1 * dpi();
        double tw = sb.w - 36 * dpi() - 34 * dpi();
        if (S->query.empty()) {
            text(cr, config->font, 12.5 * dpi(), PANGO_WEIGHT_NORMAL, p.text, 0.5, "Search apps", tx, ty, tw);
        } else {
            int w = text(cr, config->font, 12.5 * dpi(), PANGO_WEIGHT_NORMAL, p.text, 1, S->query, tx, ty, tw);
            if (searching) { // the caret
                set(cr, p.accent, 1);
                cairo_rectangle(cr, tx + std::min<double>(w, tw) + 1 * dpi(), sb.y + 8 * dpi(), 1.5 * dpi(), sb.h - 16 * dpi());
                cairo_fill(cr);
            }
        }
        if (searching) // clear / leave search
            glyph(cr, GLYPH_CLOSE, 18 * dpi(), sb.x + sb.w - 32 * dpi(), sb.y, 28 * dpi(), sb.h, p.text, 0.7);

        Bounds ab = pill_bounds(P_ALL, W);
        bool on = false; // a button, not a toggle
        set(cr, p.text, S->hover_pill == P_ALL ? 0.14 : 0.07);
        rounded(cr, ab.x, ab.y, ab.w, ab.h, ab.h / 2);
        cairo_fill(cr);
        // text only, centered in the button
        PangoLayout *lay = get_cached_pango_font(cr, config->font, (int) (12 * dpi()), PANGO_WEIGHT_BOLD);
        pango_layout_set_attributes(lay, nullptr);
        pango_layout_set_width(lay, -1);
        pango_layout_set_ellipsize(lay, PANGO_ELLIPSIZE_NONE);
        pango_layout_set_text(lay, "All apps", -1);
        int lw = 0, lh = 0;
        pango_layout_get_pixel_size_safe(lay, &lw, &lh);
        text(cr, config->font, 12 * dpi(), PANGO_WEIGHT_BOLD, p.text, on ? 1 : 0.9, "All apps", ab.x + (ab.w - lw) / 2.0,
             ab.y + (ab.h - lh) / 2.0);
    }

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

    // the A-Z index (all-apps mode): click a letter to jump to its section
    if (S->mode == M_ALL) {
        for (size_t i = 0; i < S->letters.size(); i++) {
            Bounds b = letter_bounds(i, W, area.y, area.h, S->letters.size());
            bool hot = S->hover_letter == (int) i;
            if (hot) {
                set(cr, p.accent, 0.9);
                rounded(cr, b.x, b.y, b.w, b.h, b.w / 2);
                cairo_fill(cr);
            }
            std::string l(1, S->letters[i].first);
            text(cr, config->font, 8.5 * dpi(), PANGO_WEIGHT_BOLD, hot ? p.background : p.accent, hot ? 1 : 0.9, l,
                 b.x + (b.w - 6 * dpi()) / 2, b.y + (b.h - 11 * dpi()) / 2);
        }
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

int pill_at(AppClient *client, double mx, double my) {
    for (int i = 0; i < 2; i++) {
        Bounds b = pill_bounds(i, client->bounds->w);
        if (mx >= b.x && mx < b.x + b.w && my >= b.y && my < b.y + b.h)
            return i;
    }
    return P_NONE;
}

int letter_at(AppClient *client, double mx, double my) {
    if (S->mode != M_ALL)
        return -1;
    Bounds area = grid_area(client->bounds->w, client->bounds->h);
    for (size_t i = 0; i < S->letters.size(); i++) {
        Bounds b = letter_bounds(i, client->bounds->w, area.y, area.h, S->letters.size());
        if (mx >= b.x - 2 * dpi() && my >= b.y && my < b.y + b.h)
            return (int) i;
    }
    return -1;
}

void close_menu(AppClient *client) {
    client_close_threaded(client->app, client);
}

void launch(AppClient *client, Launcher *l) {
    launch_command(l->exec);
    close_menu(client);
}

// signing out, restarting and shutting down lose unsaved work: the first click only arms the button, and the second
// one has to come after a pause, so a double click does not do it either
bool confirmed(AppClient *client, int action) {
    if (action != A_LOGOUT && action != A_RESTART && action != A_SHUTDOWN)
        return true;
    auto now = std::chrono::steady_clock::now();
    if (S->armed == action && now - S->armed_at > std::chrono::milliseconds(500))
        return true;
    if (S->armed != action) {
        S->armed = action;
        S->armed_at = now;
    }
    request_refresh(client->app, client);
    return false;
}

void run_action(AppClient *client, int action) {
    if (!confirmed(client, action))
        return;
    switch (action) {
        case A_SETTINGS: launch_command("smechdesktop-settings"); break;
        case A_LOCK: launch_command("loginctl lock-session"); break;
        case A_LOGOUT: dbus_computer_logoff(); break;
        case A_RESTART: dbus_computer_restart(); break;
        case A_SHUTDOWN: dbus_computer_shut_down(); break;
    }
    close_menu(client);
}

// switch between the home view, all apps A-Z and search; every switch starts at the top
void set_mode(AppClient *client, Mode mode) {
    S->mode = mode;
    if (mode != M_SEARCH)
        S->query.clear();
    S->scroll = 0;
    S->selected = -1;
    S->hover = -1;
    build_items();
    if (mode == M_SEARCH)
        for (size_t i = 0; i < S->items.size(); i++)
            if (!S->items[i].header) { S->selected = (int) i; break; }
    request_refresh(client->app, client);
}

void motion(AppClient *client, cairo_t *cr, Container *container) {
    if (!S)
        return;
    S->hover_action = action_at(client, client->mouse_current_x, client->mouse_current_y);
    S->hover_pill = pill_at(client, client->mouse_current_x, client->mouse_current_y);
    {
        Bounds bb = back_bounds();
        double mx = client->mouse_current_x, my = client->mouse_current_y;
        S->hover_back = S->mode != M_HOME && mx >= bb.x && mx < bb.x + bb.w && my >= bb.y && my < bb.y + bb.h;
    }
    S->hover_letter = letter_at(client, client->mouse_current_x, client->mouse_current_y);
    S->hover = (S->hover_action != A_NONE || S->hover_pill != P_NONE || S->hover_back || S->hover_letter >= 0)
               ? -1 : item_at(client, client->mouse_current_x, client->mouse_current_y);
    if (S->hover >= 0)
        S->selected = -1; // the mouse takes over from the keyboard selection
}

void leave(AppClient *client, cairo_t *cr, Container *container) {
    if (S) {
        S->hover = -1;
        S->hover_action = A_NONE;
        S->hover_pill = P_NONE;
        S->hover_back = false;
        S->hover_letter = -1;
    }
}

void clicked(AppClient *client, cairo_t *cr, Container *container) {
    if (!S || container->state.mouse_button_pressed != 1)
        return;
    int action = action_at(client, client->mouse_current_x, client->mouse_current_y);
    if (action != S->armed)
        S->armed = A_NONE; // a click anywhere else cancels
    if (action != A_NONE) {
        run_action(client, action);
        return;
    }
    int pill = pill_at(client, client->mouse_current_x, client->mouse_current_y);
    if (S->hover_back) {
        set_mode(client, M_HOME);
        return;
    }
    if (pill == P_ALL) {
        set_mode(client, M_ALL); // a button: it always opens the A-Z view (back arrow or Escape goes back)
        return;
    }
    if (pill == P_SEARCH) {
        Bounds sb = pill_bounds(P_SEARCH, client->bounds->w);
        bool on_clear = S->mode == M_SEARCH && client->mouse_current_x >= sb.x + sb.w - 36 * dpi();
        if (S->mode != M_SEARCH)
            set_mode(client, M_SEARCH);
        else if (on_clear)
            set_mode(client, M_HOME);
        return;
    }
    int letter = letter_at(client, client->mouse_current_x, client->mouse_current_y);
    if (letter >= 0) {
        Bounds area = grid_area(client->bounds->w, client->bounds->h);
        S->scroll = S->letters[letter].second;
        clamp_scroll(area.h);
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

// the search text changed: rebuild the results and select the first one
void set_mode_search_refresh(AppClient *client) {
    S->scroll = 0;
    S->selected = -1;
    S->hover = -1;
    build_items();
    for (size_t i = 0; i < S->items.size(); i++)
        if (!S->items[i].header) { S->selected = (int) i; break; }
    request_refresh(client->app, client);
}

void key(AppClient *client, cairo_t *cr, Container *container, bool is_string, xkb_keysym_t keysym, char string[64],
         uint16_t mods, xkb_key_direction direction) {
    if (!S || direction == XKB_KEY_UP)
        return;
    // typing starts (or continues) a search; Backspace edits it
    bool printable = is_string && string[0] != 0 && (unsigned char) string[0] >= 0x20 && string[0] != 0x7f;
    if (printable && !(mods & (XCB_MOD_MASK_CONTROL | 8 /* Alt */))) {
        if (S->mode != M_SEARCH) {
            S->mode = M_SEARCH;
            S->query.clear();
        }
        S->query += string;
        set_mode_search_refresh(client);
        return;
    }
    if (keysym == XKB_KEY_BackSpace && S->mode == M_SEARCH) {
        if (!S->query.empty()) {
            size_t n = S->query.size() - 1;
            while (n > 0 && ((unsigned char) S->query[n] & 0xC0) == 0x80) n--; // drop one UTF-8 character
            S->query.erase(n);
        }
        set_mode_search_refresh(client);
        return;
    }
    switch (keysym) {
        case XKB_KEY_Escape:
            if (S->armed != A_NONE) {
                S->armed = A_NONE;
                request_refresh(client->app, client);
                return;
            }
            if (S->mode != M_HOME) set_mode(client, M_HOME); else close_menu(client);
            break;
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
    double wanted = HEADER() + TOOLBAR() + S->content_h + 16 * S->dpi;
    settings.h = std::max(440 * S->dpi, std::min({wanted, 600 * S->dpi, app->bounds.h - config->taskbar_height - 24 * S->dpi}));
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
