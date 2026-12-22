// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Smech <andreiionutstefan.smech@gmail.com>, <smech@smech.xyz>
//
// smechbar (Wayland front end).
//
// SmechBar is a fork of jmanc3/winbar (GPL-3.0), whose windowing is X11-only.  This file is the Wayland front end that
// lives in the fork.  It is NOT yet the ported Winbar widget code: it draws the Windows-style taskbar itself (start
// tile, task icons, network, notifications, clock and calendar) while the Winbar menus are ported onto it later.
//
// What it uses (all verified in KWin 6.6.7, see winbar-wayland/PLAN.md):
//   zwlr_layer_shell_v1            bottom dock with an exclusive zone, and overlay surfaces for the popups
//   org_kde_plasma_window_management  window list and activate/minimize/close; KWin only hands this out to clients
//                                  whose .desktop file lists it in X-KDE-Wayland-Interfaces (data/smechbar.desktop)
//   wl_shm + cairo + pango + librsvg  drawing, no GPU needed
//   /sys/class/net, /proc/net, getifaddrs  networking state (no network manager required)
//   makoctl                        notification list and do-not-disturb (mako is SmechDesktop's notification daemon)
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <cairo/cairo.h>
#include <dirent.h>
#include <errno.h>
#include <gio/gio.h>
#include <pthread.h>
#include <sys/eventfd.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <librsvg/rsvg.h>
#include <linux/input-event-codes.h>
#include <math.h>
#include <net/if.h>
#include <netinet/in.h>
#include <pango/pangocairo.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <strings.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>
#include "xdg-output-unstable-v1-client.h"
#include "kde-output-order-v1-client.h"

#include "plasma-window-management-client.h"
#include "wlr-layer-shell-unstable-v1-client.h"
#include "xdg-shell-client.h"

#define BAR_H 56
#define START_W BAR_H            // square start tile: the mascot fills it
#define TASK_W_ICON 52
#define TASK_W_LABEL 190
#define TASK_GAP 2
#define TRAY_W 40
#define CLOCK_W 96
#define SHOW_W 6
#define TASK_ICON 32

struct color { double r, g, b; };
static struct color c_bg, c_surface, c_accent, c_text;

struct win {
    struct org_kde_plasma_window *w;
    char *title, *app_id, *icon_name;
    char appname[96];         // the app's name from its .desktop file (the label of its task button)
    bool name_tried;
    cairo_surface_t *icon;
    bool icon_tried;
    uint32_t state;
    bool ready;
    bool used;                // scratch: already folded into an item while rebuilding the button list
    int gx, gy, gw, gh;       // position on the whole screen layout (gw == 0: not reported yet)
    struct win *next;
};

static struct wl_display *dpy;
static struct wl_registry *reg;
static struct wl_compositor *comp;
static struct wl_shm *shm;
static struct wl_seat *seat;
static struct wl_pointer *ptr;
static struct zwlr_layer_shell_v1 *layer_shell;
static struct org_kde_plasma_window_management *wm;
static struct wl_surface *surf;
static struct zwlr_layer_surface_v1 *lsurf;
static int width, height = BAR_H;
static struct wl_output *my_output;   // the output of this bar
static int bar_scale = 1;             // the scale of that output: buffers and icons are this many times larger
static bool secondary;                // not the primary bar: its own windows and the clock only
static bool on_this_screen(const struct win *w);
static bool configured, dirty = true, quit;
static struct win *wins;
static double px, py;
static int hover = -2;
static cairo_surface_t *mascot;
static char timestr[16], datestr[32], longdate[64];
static bool showing_desktop;
static pid_t launcher_pid;        // the launcher started from the start button, while it is still running
static bool start_pressed;
static volatile bool start_menu_open;   // the start menu program (winbar-wl) says its menu is on screen
static bool labels;               // task buttons with titles (Winbar's "labels" setting) instead of icon-only
static bool debug;
static pid_t spawn(const char *cmd);
static void popup_dirty_mark(void);

// hit ids on the bar: -2 nothing, -1 start tile, 0.. task index, then the tray
enum { H_NONE = -2, H_START = -1, H_NET = 1000, H_BELL = 1001, H_CLOCK = 1002, H_VOL = 1003, H_BAT = 1004, H_BT = 1005, H_SHOW = 1006, H_SNI = 2000 };

// ---------- colors from the brand file (neutral defaults when no branding is installed) ----------
static struct color parse_hex(const char *s, struct color def) {
    unsigned v;
    if (s && *s == '#' && sscanf(s + 1, "%6x", &v) == 1)
        return (struct color){((v >> 16) & 255) / 255.0, ((v >> 8) & 255) / 255.0, (v & 255) / 255.0};
    return def;
}
static struct color brand(const char *key, const char *def, struct color fallback) {
    char cmd[128], out[64] = "";
    snprintf(cmd, sizeof cmd, "smechdesktop-brand %s '%s' 2>/dev/null", key, def);
    FILE *f = popen(cmd, "r");
    if (f) { if (fgets(out, sizeof out, f)) out[strcspn(out, "\n")] = 0; pclose(f); }
    return parse_hex(out[0] ? out : def, fallback);
}

// Copy a string into a fixed array, cutting it to fit (the arrays are sized for real names; anything longer is junk).
#define COPY(dst, src) snprintf((dst), sizeof(dst), "%.*s", (int)sizeof(dst) - 1, (src))

// ~/.config/smechbar/smechbar.conf: key=value lines (labels=true, network_command=..., week_starts_sunday=true)
static char *conf_get(const char *key) {
    static char val[256];
    const char *home = getenv("XDG_CONFIG_HOME"), *h2 = getenv("HOME");
    char path[512];
    if (home && *home) snprintf(path, sizeof path, "%s/smechbar/smechbar.conf", home);
    else snprintf(path, sizeof path, "%s/.config/smechbar/smechbar.conf", h2 ? h2 : "");
    FILE *f = fopen(path, "r");
    if (!f) return NULL;
    char line[320];
    size_t kl = strlen(key);
    while (fgets(line, sizeof line, f)) {
        if (!strncmp(line, key, kl) && line[kl] == '=') {
            snprintf(val, sizeof val, "%s", line + kl + 1);
            val[strcspn(val, "\r\n")] = 0;
            fclose(f);
            return val;
        }
    }
    fclose(f);
    return NULL;
}
static void conf_set(const char *key, const char *val) {
    const char *home = getenv("XDG_CONFIG_HOME"), *h2 = getenv("HOME");
    char dir[512], parent[512], path[600], tmp[620];
    if (home && *home) snprintf(dir, sizeof dir, "%s/smechbar", home);
    else snprintf(dir, sizeof dir, "%s/.config/smechbar", h2 ? h2 : "");
    snprintf(parent, sizeof parent, "%s", dir);
    char *sl = strrchr(parent, '/');
    if (sl) { *sl = 0; mkdir(parent, 0755); }
    mkdir(dir, 0755);
    snprintf(path, sizeof path, "%s/smechbar.conf", dir);
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *in = fopen(path, "r"), *out = fopen(tmp, "w");
    if (!out) { if (in) fclose(in); return; }
    bool done = false;
    char line[1024];
    size_t kl = strlen(key);
    while (in && fgets(line, sizeof line, in)) {
        if (!strncmp(line, key, kl) && line[kl] == '=') { if (!done) fprintf(out, "%s=%s\n", key, val); done = true; }
        else fputs(line, out);
    }
    if (!done) fprintf(out, "%s=%s\n", key, val);
    if (in) fclose(in);
    fclose(out);
    rename(tmp, path);
}
static bool truthy(const char *s) { return s && (!strcmp(s, "1") || !strcmp(s, "true") || !strcmp(s, "yes")); }

// ---------- shm buffer (one fresh buffer per frame, freed when the compositor releases it) ----------
struct frame { struct wl_buffer *b; void *data; size_t size; };
static void buf_release(void *d, struct wl_buffer *b) {
    struct frame *f = d;
    wl_buffer_destroy(b);
    munmap(f->data, f->size);
    free(f);
}
static const struct wl_buffer_listener buf_l = {buf_release};

static struct frame *make_frame(int w, int h) {
    int stride = w * 4;
    size_t size = (size_t)stride * h;
    int fd = memfd_create("smechbar", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, size) < 0) return NULL;
    void *data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (data == MAP_FAILED) { close(fd); return NULL; }
    struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, size);
    struct frame *f = calloc(1, sizeof *f);
    f->b = wl_shm_pool_create_buffer(pool, 0, w, h, stride, WL_SHM_FORMAT_ARGB8888);
    f->data = data;
    f->size = size;
    wl_buffer_add_listener(f->b, &buf_l, f);
    wl_shm_pool_destroy(pool);
    close(fd);
    return f;
}

// ---------- drawing helpers ----------
static void set(cairo_t *cr, struct color c, double a) { cairo_set_source_rgba(cr, c.r, c.g, c.b, a); }

static void rrect(cairo_t *cr, double x, double y, double w, double h, double r) {
    cairo_new_sub_path(cr);
    cairo_arc(cr, x + w - r, y + r, r, -M_PI / 2, 0);
    cairo_arc(cr, x + w - r, y + h - r, r, 0, M_PI / 2);
    cairo_arc(cr, x + r, y + h - r, r, M_PI / 2, M_PI);
    cairo_arc(cr, x + r, y + r, r, M_PI, 3 * M_PI / 2);
    cairo_close_path(cr);
}

enum { LEFT, RIGHT, CENTER };
static void text(cairo_t *cr, const char *s, double x, double y, double w, struct color c, const char *font, int align) {
    PangoLayout *l = pango_cairo_create_layout(cr);
    PangoFontDescription *fd = pango_font_description_from_string(font);
    pango_layout_set_font_description(l, fd);
    pango_layout_set_text(l, s, -1);
    pango_layout_set_width(l, (int)(w * PANGO_SCALE));
    pango_layout_set_ellipsize(l, PANGO_ELLIPSIZE_END);
    pango_layout_set_alignment(l, align == RIGHT ? PANGO_ALIGN_RIGHT : align == CENTER ? PANGO_ALIGN_CENTER : PANGO_ALIGN_LEFT);
    int pw, ph;
    pango_layout_get_pixel_size(l, &pw, &ph);
    set(cr, c, 1);
    cairo_move_to(cr, x, y - ph / 2.0);
    pango_cairo_show_layout(cr, l);
    pango_font_description_free(fd);
    g_object_unref(l);
}

// ---------- icons: freedesktop themes (png and svg) ----------
static cairo_surface_t *load_icon_file(const char *path, int logical) {
    size_t n = strlen(path);
    const int size = logical * bar_scale;
    cairo_surface_t *out = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, size, size);
    cairo_t *cr = cairo_create(out);
    bool ok = false;
    if (n > 4 && !strcmp(path + n - 4, ".svg")) {
        GError *err = NULL;
        RsvgHandle *h = rsvg_handle_new_from_file(path, &err);
        if (h) {
            RsvgRectangle vp = {0, 0, size, size};
            ok = rsvg_handle_render_document(h, cr, &vp, &err);
            g_object_unref(h);
        }
        if (err) g_error_free(err);
    } else if (n > 4 && !strcmp(path + n - 4, ".png")) {
        cairo_surface_t *src = cairo_image_surface_create_from_png(path);
        if (cairo_surface_status(src) == CAIRO_STATUS_SUCCESS) {
            double s = (double)size / cairo_image_surface_get_width(src);
            cairo_scale(cr, s, s);
            cairo_set_source_surface(cr, src, 0, 0);
            cairo_paint(cr);
            ok = true;
        }
        cairo_surface_destroy(src);
    }
    cairo_destroy(cr);
    if (!ok) { cairo_surface_destroy(out); return NULL; }
    cairo_surface_set_device_scale(out, bar_scale, bar_scale);
    return out;
}

static bool exists(const char *p) { return access(p, R_OK) == 0; }

static const char *icon_extra_root;        // IconThemePath of the tray item being resolved

static cairo_surface_t *find_icon(const char *name, int size) {
    if (!name || !*name) return NULL;
    if (name[0] == '/') return exists(name) ? load_icon_file(name, size) : NULL;
    if (icon_extra_root && *icon_extra_root) {
        char q[700];
        const char *ext[] = {"png", "svg"};
        for (int e = 0; e < 2; e++) {
            snprintf(q, sizeof q, "%s/%s.%s", icon_extra_root, name, ext[e]);
            if (exists(q)) return load_icon_file(q, size);
        }
    }
    static const char *themes[] = {"hicolor", "breeze", "Adwaita", NULL};
    static const int sizes[] = {48, 64, 32, 96, 128, 256, 24, 22, 16, 0};
    const char *home = getenv("HOME");
    char roots[2][256];
    snprintf(roots[0], sizeof roots[0], "%s/.local/share/icons", home ? home : "");
    snprintf(roots[1], sizeof roots[1], "/usr/share/icons");
    char p[640];
    for (int r = 0; r < 2; r++)
        for (int t = 0; themes[t]; t++) {
            for (int s = 0; sizes[s]; s++) {
                snprintf(p, sizeof p, "%s/%s/%dx%d/apps/%s.png", roots[r], themes[t], sizes[s], sizes[s], name);
                if (exists(p)) return load_icon_file(p, size);
                snprintf(p, sizeof p, "%s/%s/apps/%d/%s.svg", roots[r], themes[t], sizes[s], name);
                if (exists(p)) return load_icon_file(p, size);
            }
            snprintf(p, sizeof p, "%s/%s/scalable/apps/%s.svg", roots[r], themes[t], name);
            if (exists(p)) return load_icon_file(p, size);
        }
    snprintf(p, sizeof p, "/usr/share/pixmaps/%s.png", name);
    if (exists(p)) return load_icon_file(p, size);
    snprintf(p, sizeof p, "/usr/share/pixmaps/%s.svg", name);
    if (exists(p)) return load_icon_file(p, size);
    return NULL;
}

static void resolve_icon(struct win *w) {
    w->icon_tried = true;
    if (w->icon) { cairo_surface_destroy(w->icon); w->icon = NULL; }
    char lower[128] = "";
    if (w->app_id) {
        snprintf(lower, sizeof lower, "%s", w->app_id);
        for (char *c = lower; *c; c++) if (*c >= 'A' && *c <= 'Z') *c += 32;
    }
    const char *last = strrchr(lower, '.');
    const char *cands[] = {w->icon_name, w->app_id, lower, last ? last + 1 : NULL, NULL};
    for (int i = 0; cands[i]; i++) {
        if (!*cands[i]) continue;
        w->icon = find_icon(cands[i], TASK_ICON);
        if (w->icon) { if (debug) fprintf(stderr, "smechbar: icon '%s' for %s\n", cands[i], w->app_id ? w->app_id : "?"); return; }
    }
    if (debug) fprintf(stderr, "smechbar: no icon for %s (icon_name=%s)\n", w->app_id ? w->app_id : "?", w->icon_name ? w->icon_name : "-");
}


// ---------- pinned launchers ----------
// By default the same four apps KDE Plasma 6.6 pins on its taskbar (plasma-desktop applets/taskmanager/main.xml):
// System Settings, Discover, the default file manager and the default web browser.  Apps that are not installed are
// skipped.  Override with  pinned=...  in ~/.config/smechbar/smechbar.conf  (comma separated: applications:ID.desktop,
// preferred://browser, preferred://filemanager, ...) or the SMECHBAR_PINNED environment variable; "none" turns pins off.
#define MAX_PINS 16
struct pin { char id[128], name[96], icon_name[96], exec[512], wmclass[96]; cairo_surface_t *icon; bool tried; };
static struct pin pins[MAX_PINS];
static int npins;
#define KDE_DEFAULT_PINS "applications:systemsettings.desktop,applications:org.kde.discover.desktop,preferred://filemanager,preferred://browser"

static void strip_field_codes(char *s) {
    char *w = s;
    for (char *r = s; *r; r++) {
        if (*r == '%' && r[1]) { if (r[1] == '%') *w++ = '%'; r++; continue; }   // %f %u %U ... are dropped
        *w++ = *r;
    }
    *w = 0;
    while (w > s && w[-1] == ' ') *--w = 0;
}

static bool load_desktop(const char *id, struct pin *p) {
    const char *home = getenv("HOME"), *xdh = getenv("XDG_DATA_HOME"), *xdd = getenv("XDG_DATA_DIRS");
    char dirs[2048];
    if (xdh && *xdh) snprintf(dirs, sizeof dirs, "%s:%s", xdh, xdd && *xdd ? xdd : "/usr/local/share:/usr/share");
    else snprintf(dirs, sizeof dirs, "%s/.local/share:%s", home ? home : "", xdd && *xdd ? xdd : "/usr/local/share:/usr/share");
    char *dup = strdup(dirs), *save = NULL;
    bool found = false;
    for (char *d = strtok_r(dup, ":", &save); d && !found; d = strtok_r(NULL, ":", &save)) {
        char path[1024];
        snprintf(path, sizeof path, "%s/applications/%s.desktop", d, id);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        memset(p, 0, sizeof *p);
        snprintf(p->id, sizeof p->id, "%s", id);
        char line[1024];
        bool in_entry = false, hidden = false;
        while (fgets(line, sizeof line, f)) {
            line[strcspn(line, "\r\n")] = 0;
            if (line[0] == '[') { in_entry = !strcmp(line, "[Desktop Entry]"); continue; }
            if (!in_entry) continue;
            if (!strncmp(line, "Name=", 5)) COPY(p->name, line + 5);
            else if (!strncmp(line, "Icon=", 5)) COPY(p->icon_name, line + 5);
            else if (!strncmp(line, "Exec=", 5)) COPY(p->exec, line + 5);
            else if (!strncmp(line, "StartupWMClass=", 15)) COPY(p->wmclass, line + 15);
            else if (!strcmp(line, "Hidden=true")) hidden = true;
        }
        fclose(f);
        if (!hidden && p->exec[0]) { strip_field_codes(p->exec); found = true; }
    }
    free(dup);
    return found;
}

// preferred://browser and preferred://filemanager, resolved like KDE does: from the system's default applications
static bool resolve_preferred(const char *kind, char *id, size_t n) {
    id[0] = 0;
    const char *fake = getenv("SMECHBAR_FAKE_PREFERRED");        // test hook: "browser=foo.desktop,filemanager=bar.desktop"
    if (fake) {
        const char *at = strstr(fake, kind);
        if (at && at[strlen(kind)] == '=') { snprintf(id, n, "%s", at + strlen(kind) + 1); id[strcspn(id, ",")] = 0; }
    } else {
        const char *cmd = !strcmp(kind, "browser") ? "xdg-settings get default-web-browser 2>/dev/null"
                          : !strcmp(kind, "filemanager") ? "xdg-mime query default inode/directory 2>/dev/null" : NULL;
        FILE *f = cmd ? popen(cmd, "r") : NULL;
        if (f) { if (fgets(id, n, f)) id[strcspn(id, "\r\n")] = 0; pclose(f); }
        if (!id[0] && !strcmp(kind, "browser") && (f = popen("xdg-mime query default x-scheme-handler/http 2>/dev/null", "r"))) {
            if (fgets(id, n, f)) id[strcspn(id, "\r\n")] = 0;
            pclose(f);
        }
    }
    size_t l = strlen(id);
    if (l > 8 && !strcmp(id + l - 8, ".desktop")) id[l - 8] = 0;
    return id[0] != 0;
}

static void pins_load(void) {
    const char *cfg = getenv("SMECHBAR_PINNED");
    if (!cfg || !*cfg) cfg = conf_get("pinned");
    if (!cfg || !*cfg) cfg = KDE_DEFAULT_PINS;
    if (!strcmp(cfg, "none")) return;
    char list[1024], *save = NULL;
    snprintf(list, sizeof list, "%s", cfg);
    for (char *tok = strtok_r(list, ",", &save); tok && npins < MAX_PINS; tok = strtok_r(NULL, ",", &save)) {
        while (*tok == ' ') tok++;
        char id[128] = "";
        if (!strncmp(tok, "applications:", 13)) snprintf(id, sizeof id, "%s", tok + 13);
        else if (!strncmp(tok, "preferred://", 12)) { if (!resolve_preferred(tok + 12, id, sizeof id)) continue; }
        else snprintf(id, sizeof id, "%s", tok);
        size_t l = strlen(id);
        if (l > 8 && !strcmp(id + l - 8, ".desktop")) id[l - 8] = 0;
        bool dup = false;
        for (int i = 0; i < npins; i++) if (!strcmp(pins[i].id, id)) dup = true;
        if (dup) continue;
        if (load_desktop(id, &pins[npins])) {
            if (debug) fprintf(stderr, "smechbar: pinned %s (%s)\n", pins[npins].id, pins[npins].name);
            npins++;
        } else if (debug) fprintf(stderr, "smechbar: pinned app %s is not installed, skipped\n", id);
    }
}

static void pins_save(void) {
    char buf[2048] = "";
    size_t n = 0;
    for (int i = 0; i < npins && n < sizeof buf - 200; i++)
        n += snprintf(buf + n, sizeof buf - n, "%sapplications:%s.desktop", i ? "," : "", pins[i].id);
    conf_set("pinned", npins ? buf : "none");
}

// ---------- networking: any kind of connection, from the kernel (no network manager needed) ----------
enum { NK_WIRED, NK_WIFI, NK_VPN, NK_CELL, NK_OTHER };
struct nif {
    char name[IF_NAMESIZE];
    int kind;
    bool up, is_default;
    int bars;                 // wifi signal 0..4
    char ssid[64];
    char addr[48];            // first IPv4 address
};
static struct nif nifs[16];
static int nnifs;
static int net_primary = -1;  // index into nifs: the connection traffic uses (default route), else any connected one
static bool net_vpn_up;
static long ssid_checked;

static void sysfs_read(const char *ifn, const char *file, char *out, size_t n) {
    char p[160];
    snprintf(p, sizeof p, "/sys/class/net/%s/%s", ifn, file);
    out[0] = 0;
    FILE *f = fopen(p, "r");
    if (f) { if (fgets(out, n, f)) out[strcspn(out, "\n")] = 0; fclose(f); }
}

static int classify(const char *ifn) {
    char p[160];
    snprintf(p, sizeof p, "/sys/class/net/%s/wireless", ifn);
    if (exists(p)) return NK_WIFI;
    snprintf(p, sizeof p, "/sys/class/net/%s/phy80211", ifn);
    if (exists(p)) return NK_WIFI;
    if (!strncmp(ifn, "tun", 3) || !strncmp(ifn, "wg", 2) || !strncmp(ifn, "tailscale", 9) || !strncmp(ifn, "ppp", 3) ||
        !strncmp(ifn, "ipsec", 5) || !strncmp(ifn, "proton", 6))
        return NK_VPN;
    if (!strncmp(ifn, "ww", 2) || !strncmp(ifn, "rmnet", 5) || !strncmp(ifn, "usb", 3)) return NK_CELL;
    char type[16];
    sysfs_read(ifn, "type", type, sizeof type);
    if (!strcmp(type, "65534")) return NK_VPN;          // tunnels with no link layer (tun, wireguard)
    if (!strcmp(type, "1")) {
        // virtual ethernet-like devices (bridges, veth, docker, virbr) are not "the connection"
        char link[256];
        snprintf(p, sizeof p, "/sys/class/net/%s", ifn);
        ssize_t n = readlink(p, link, sizeof link - 1);
        if (n > 0) { link[n] = 0; if (strstr(link, "/virtual/")) return NK_OTHER; }
        return NK_WIRED;
    }
    return NK_OTHER;
}

static void wifi_details(struct nif *n) {
    // signal quality from /proc/net/wireless (link quality out of 70)
    FILE *f = fopen("/proc/net/wireless", "r");
    if (f) {
        char line[256];
        while (fgets(line, sizeof line, f)) {
            char *c = strchr(line, ':');
            if (!c) continue;
            char *s = line;
            while (*s == ' ') s++;
            if (strncmp(s, n->name, strlen(n->name)) != 0 || s[strlen(n->name)] != ':') continue;
            double q = 0;
            int status = 0;
            if (sscanf(c + 1, "%d %lf", &status, &q) >= 2)
                n->bars = q > 55 ? 4 : q > 40 ? 3 : q > 25 ? 2 : q > 0 ? 1 : 0;
        }
        fclose(f);
    }
    // network name from IWD, when iwctl is installed (best effort; the bar works without it)
    long now = time(NULL);
    if (n->up && now - ssid_checked > 15) {
        ssid_checked = now;
        char cmd[160];
        snprintf(cmd, sizeof cmd, "iwctl station %s show 2>/dev/null", n->name);
        FILE *p = popen(cmd, "r");
        if (p) {
            char line[256];
            while (fgets(line, sizeof line, p)) {
                char *cn = strstr(line, "Connected network");
                if (!cn) continue;
                cn += 17;
                // strip terminal color escapes and padding
                char clean[256]; size_t k = 0;
                for (char *c = cn; *c && k < sizeof clean - 1; c++) {
                    if (*c == 0x1b) { while (*c && *c != 'm') c++; continue; }
                    clean[k++] = *c;
                }
                clean[k] = 0;
                char *st = clean;
                while (*st == ' ') st++;
                st[strcspn(st, "\r\n")] = 0;
                size_t e = strlen(st);
                while (e && st[e - 1] == ' ') st[--e] = 0;
                snprintf(n->ssid, sizeof n->ssid, "%s", st);
            }
            pclose(p);
        }
    }
}

static void net_fake(const char *spec) {
    // test hook: SMECHBAR_FAKE_NET="wlan0:wifi:HomeNet:3,eth0:wired,wg0:vpn,wwan0:cell:down"
    char buf[512];
    snprintf(buf, sizeof buf, "%s", spec);
    nnifs = 0;
    if (!strcmp(spec, "none")) return;               // no interfaces at all
    for (char *tok = strtok(buf, ","); tok && nnifs < 16; tok = strtok(NULL, ",")) {
        struct nif *n = &nifs[nnifs];
        memset(n, 0, sizeof *n);
        char name[32] = "", kind[16] = "", a[64] = "", b[16] = "";
        sscanf(tok, "%31[^:]:%15[^:]:%63[^:]:%15s", name, kind, a, b);
        snprintf(n->name, sizeof n->name, "%s", name);
        n->kind = !strcmp(kind, "wifi") ? NK_WIFI : !strcmp(kind, "vpn") ? NK_VPN : !strcmp(kind, "cell") ? NK_CELL : NK_WIRED;
        n->up = !(!strcmp(a, "down") || !strcmp(b, "down"));
        if (n->kind == NK_WIFI) { snprintf(n->ssid, sizeof n->ssid, "%s", strcmp(a, "down") ? a : ""); n->bars = b[0] >= '0' && b[0] <= '4' ? b[0] - '0' : 3; }
        snprintf(n->addr, sizeof n->addr, n->up ? "10.0.%d.%d" : "", nnifs + 1, 20 + nnifs);
        nnifs++;
    }
    // the first connected non-VPN link carries the default route
    for (int i = 0; i < nnifs; i++) if (nifs[i].up && nifs[i].kind != NK_VPN) { nifs[i].is_default = true; break; }
}

static void net_poll(void) {
    const char *fake = getenv("SMECHBAR_FAKE_NET");
    if (fake && *fake) {
        net_fake(fake);
    } else {
        nnifs = 0;
        DIR *d = opendir("/sys/class/net");
        struct dirent *e;
        while (d && (e = readdir(d)) && nnifs < 16) {
            if (e->d_name[0] == '.' || !strcmp(e->d_name, "lo")) continue;
            struct nif *n = &nifs[nnifs];
            memset(n, 0, sizeof *n);
            COPY(n->name, e->d_name);
            n->kind = classify(n->name);
            if (n->kind == NK_OTHER) continue;
            char st[32];
            sysfs_read(n->name, "operstate", st, sizeof st);
            char carrier[8];
            sysfs_read(n->name, "carrier", carrier, sizeof carrier);
            // tunnels report "unknown" while carrying traffic
            n->up = !strcmp(st, "up") || (!strcmp(st, "unknown") && n->kind == NK_VPN) || (carrier[0] == '1' && n->kind == NK_WIRED && strcmp(st, "down") != 0);
            if (n->kind == NK_WIFI) wifi_details(n);
            nnifs++;
        }
        if (d) closedir(d);
        // addresses
        struct ifaddrs *ifa, *p;
        if (getifaddrs(&ifa) == 0) {
            for (p = ifa; p; p = p->ifa_next) {
                if (!p->ifa_addr || p->ifa_addr->sa_family != AF_INET) continue;
                for (int i = 0; i < nnifs; i++)
                    if (!strcmp(nifs[i].name, p->ifa_name) && !nifs[i].addr[0])
                        inet_ntop(AF_INET, &((struct sockaddr_in *)p->ifa_addr)->sin_addr, nifs[i].addr, sizeof nifs[i].addr);
            }
            freeifaddrs(ifa);
        }
        // default route
        FILE *f = fopen("/proc/net/route", "r");
        if (f) {
            char line[256], ifn[32];
            unsigned dest;
            if (fgets(line, sizeof line, f))
                while (fgets(line, sizeof line, f))
                    if (sscanf(line, "%31s %x", ifn, &dest) == 2 && dest == 0)
                        for (int i = 0; i < nnifs; i++) if (!strcmp(nifs[i].name, ifn)) nifs[i].is_default = true;
            fclose(f);
        }
    }
    int old_primary = net_primary;
    bool old_vpn = net_vpn_up;
    net_primary = -1;
    net_vpn_up = false;
    for (int i = 0; i < nnifs; i++) {
        if (nifs[i].kind == NK_VPN) { if (nifs[i].up) net_vpn_up = true; continue; }
        if (!nifs[i].up) continue;
        if (nifs[i].is_default && (net_primary < 0 || !nifs[net_primary].is_default)) net_primary = i;
        else if (net_primary < 0) net_primary = i;
    }
    if (net_primary != old_primary || net_vpn_up != old_vpn) dirty = true;
    if (net_primary >= 0 && nifs[net_primary].kind == NK_WIFI) dirty = true;   // signal may have moved
    if (debug)
        fprintf(stderr, "smechbar: net primary=%s kind=%d vpn=%d (%d interfaces)\n",
                net_primary >= 0 ? nifs[net_primary].name : "none", net_primary >= 0 ? nifs[net_primary].kind : -1, net_vpn_up, nnifs);
}

// ---------- notifications (mako) ----------
struct notif { int id; bool active; char app[48]; char summary[128]; };
static struct notif notifs[40];
static int nnotif;
static int seen_id, cleared_id;
static bool notif_first = true, dnd;

static int notif_parse(const char *cmd, bool active, struct notif *out, int n, int cap) {
    FILE *f = popen(cmd, "r");
    if (!f) return n;
    char line[512];
    struct notif *cur = NULL;
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\n")] = 0;
        int id;
        if (sscanf(line, "Notification %d:", &id) == 1) {
            char *c = strchr(line, ':');
            if (n < cap && c) {
                cur = &out[n++];
                memset(cur, 0, sizeof *cur);
                cur->id = id;
                cur->active = active;
                c++;
                while (*c == ' ') c++;
                COPY(cur->summary, c);
            } else cur = NULL;
        } else if (cur && !strncmp(line, "  App name: ", 12)) {
            COPY(cur->app, line + 12);
        }
    }
    pclose(f);
    return n;
}

static void popup_dirty_mark(void);

static void notif_poll(void) {
    struct notif tmp[40];
    int n = notif_parse("makoctl list 2>/dev/null", true, tmp, 0, 40);
    n = notif_parse("makoctl history 2>/dev/null", false, tmp, n, 40);
    // newest first
    for (int i = 1; i < n; i++) { struct notif k = tmp[i]; int j = i - 1; while (j >= 0 && tmp[j].id < k.id) { tmp[j + 1] = tmp[j]; j--; } tmp[j + 1] = k; }
    bool d = false;
    FILE *f = popen("makoctl mode 2>/dev/null", "r");
    if (f) { char l[64]; while (fgets(l, sizeof l, f)) if (strstr(l, "dnd")) d = true; pclose(f); }
    int maxid = 0;
    for (int i = 0; i < n; i++) if (tmp[i].id > maxid) maxid = tmp[i].id;
    if (notif_first) { seen_id = cleared_id = maxid; notif_first = false; }      // what was there before we started is not "new"
    bool changed = n != nnotif || d != dnd || memcmp(tmp, notifs, sizeof(struct notif) * n) != 0;
    memcpy(notifs, tmp, sizeof(struct notif) * n);
    nnotif = n;
    dnd = d;
    if (changed) { dirty = true; popup_dirty_mark(); if (debug) fprintf(stderr, "smechbar: notifications: %d (dnd=%d)\n", n, d); }
}
static int unread(void) {
    int c = 0;
    for (int i = 0; i < nnotif; i++) if (notifs[i].id > seen_id && notifs[i].id > cleared_id) c++;
    return c;
}
static int max_notif_id(void) { return nnotif ? notifs[0].id : seen_id; }

// ---------- clock / calendar state ----------
static int cal_year, cal_mon;                 // month shown in the calendar popup
static bool week_starts_sunday;

static void update_clock(void) {
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    strftime(timestr, sizeof timestr, "%H:%M", &tm);
    strftime(datestr, sizeof datestr, "%d.%m.%Y", &tm);
    strftime(longdate, sizeof longdate, "%A, %-d %B %Y", &tm);
    dirty = true;
    popup_dirty_mark();
}

// ---------- tray glyphs ----------
static void glyph_net(cairo_t *cr, double cx, double cy, struct color col) {
    int kind = net_primary >= 0 ? nifs[net_primary].kind : -1;
    // The Wi-Fi arcs hang below their anchor point; the other glyphs are shifted so all of them share its visual center.
    if (kind == NK_WIRED || kind == NK_OTHER) cy += 1;
    else if (kind < 0) cy += 0.5;
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    if (kind == NK_WIFI) {
        int bars = nifs[net_primary].bars;
        double ox = cx, oy = cy + 8;
        set(cr, col, 1);
        cairo_arc(cr, ox, oy, 2.2, 0, 2 * M_PI);
        cairo_fill(cr);
        int arcs_on = bars <= 0 ? 0 : bars <= 1 ? 1 : bars <= 3 ? 2 : 3;
        for (int i = 0; i < 3; i++) {
            double r = 6.5 + i * 5.5;
            bool on = i < arcs_on;
            set(cr, col, on ? 1.0 : 0.3);
            cairo_set_line_width(cr, 2.2);
            cairo_new_path(cr);
            cairo_arc(cr, ox, oy, r, -3 * M_PI / 4, -M_PI / 4);
            cairo_stroke(cr);
        }
    } else if (kind == NK_WIRED || kind == NK_OTHER) {
        // network plug-in-a-monitor glyph: screen, stand, base
        set(cr, col, 1);
        cairo_set_line_width(cr, 2);
        rrect(cr, cx - 9, cy - 9, 18, 12, 2);
        cairo_stroke(cr);
        cairo_move_to(cr, cx, cy + 3); cairo_line_to(cr, cx, cy + 8); cairo_stroke(cr);
        cairo_move_to(cr, cx - 6, cy + 8.5); cairo_line_to(cr, cx + 6, cy + 8.5); cairo_stroke(cr);
    } else if (kind == NK_CELL) {
        // signal bars of increasing height
        set(cr, col, 1);
        for (int i = 0; i < 4; i++) { cairo_rectangle(cr, cx - 9 + i * 5, cy + 8 - (4 + i * 3.5), 3.5, 4 + i * 3.5); cairo_fill(cr); }
    } else {
        // no connection: globe outline with a slash
        set(cr, col, 0.6);
        cairo_set_line_width(cr, 1.8);
        cairo_arc(cr, cx, cy, 9, 0, 2 * M_PI);
        cairo_stroke(cr);
        cairo_move_to(cr, cx - 9, cy); cairo_line_to(cr, cx + 9, cy); cairo_stroke(cr);
        cairo_new_path(cr);
        cairo_arc(cr, cx, cy, 4, 0, 2 * M_PI);
        cairo_stroke(cr);
        set(cr, (struct color){0.93, 0.35, 0.33}, 1);
        cairo_set_line_width(cr, 2.4);
        cairo_move_to(cr, cx - 9, cy + 9); cairo_line_to(cr, cx + 9, cy - 9);
        cairo_stroke(cr);
    }
    if (net_vpn_up) {
        // small shield-ish badge at the lower right
        set(cr, c_accent, 1);
        rrect(cr, cx + 3, cy + 1, 9, 9, 2.5);
        cairo_fill(cr);
        set(cr, c_bg, 1);
        cairo_arc(cr, cx + 7.5, cy + 4.5, 1.6, 0, 2 * M_PI);
        cairo_fill(cr);
        cairo_rectangle(cr, cx + 6.8, cy + 5, 1.4, 3);
        cairo_fill(cr);
    }
}

// The Windows-style action center glyph (what Winbar uses for notifications): a speech bubble with a tail.
// Nothing unread: outline with two text lines.  Unread: a filled bubble carrying the count.  Do-not-disturb: slashed.
static void glyph_action(cairo_t *cr, double cx, double cy, struct color col, int unread_count, bool is_dnd) {
    double bx = cx - 11, by = cy - 8, bw = 22, bh = 16;
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    // bubble + tail as one path
    cairo_new_path(cr);
    rrect(cr, bx, by, bw, bh, 2.5);
    cairo_move_to(cr, bx + 4.5, by + bh - 0.5);
    cairo_line_to(cr, bx + 4.5, by + bh + 5);
    cairo_line_to(cr, bx + 11, by + bh - 0.5);
    cairo_close_path(cr);
    set(cr, col, 1);
    if (unread_count > 0) {
        cairo_fill(cr);
        char b[8];
        snprintf(b, sizeof b, "%d", unread_count > 9 ? 9 : unread_count);
        text(cr, unread_count > 9 ? "9+" : b, bx, by + bh / 2.0 + 0.5, bw, c_bg, "Sans Bold 10", CENTER);
    } else {
        cairo_set_line_width(cr, 1.7);
        cairo_stroke(cr);
        cairo_set_line_width(cr, 1.5);
        cairo_move_to(cr, bx + 5.5, by + 5.5);  cairo_line_to(cr, bx + bw - 5.5, by + 5.5);  cairo_stroke(cr);
        cairo_move_to(cr, bx + 5.5, by + 10.5); cairo_line_to(cr, bx + bw - 10, by + 10.5); cairo_stroke(cr);
    }
    if (is_dnd) {
        set(cr, c_bg, 1);
        cairo_set_line_width(cr, 5);
        cairo_move_to(cr, cx - 11, cy + 11); cairo_line_to(cr, cx + 11, cy - 11);
        cairo_stroke(cr);
        set(cr, col, 1);
        cairo_set_line_width(cr, 2);
        cairo_move_to(cr, cx - 11, cy + 11); cairo_line_to(cr, cx + 11, cy - 11);
        cairo_stroke(cr);
    }
}


// ---------- small helpers ----------
static bool have_cmd(const char *name) {
    const char *path = getenv("PATH");
    char *dup = strdup(path ? path : "/usr/bin:/bin");
    bool found = false;
    for (char *d = strtok(dup, ":"); d && !found; d = strtok(NULL, ":")) {
        char p[512];
        snprintf(p, sizeof p, "%s/%s", d, name);
        found = access(p, X_OK) == 0;
    }
    free(dup);
    return found;
}
static void read_line(const char *path, char *out, size_t n) {
    out[0] = 0;
    FILE *f = fopen(path, "r");
    if (f) { if (fgets(out, n, f)) out[strcspn(out, "\n")] = 0; fclose(f); }
}

// ---------- volume (PipeWire wpctl, else PulseAudio pactl) ----------
enum { VT_NONE, VT_WPCTL, VT_PACTL };
static int vol_tool = VT_NONE, vol_pct = -1;
static bool vol_muted, vol_fake;
static bool have_volume(void) { return true; }                       // always shown; crossed out when muted or no device
static bool vol_nodev(void) { return !vol_fake && (vol_tool == VT_NONE || vol_pct < 0); }

static void vol_probe(void) {
    const char *f = getenv("SMECHBAR_FAKE_VOLUME");           // test hook: "45" or "45:muted"
    if (f && *f) { vol_fake = true; vol_pct = atoi(f); vol_muted = strstr(f, "muted") != NULL; return; }
    if (have_cmd("wpctl")) vol_tool = VT_WPCTL;
    else if (have_cmd("pactl")) vol_tool = VT_PACTL;
}
static void vol_poll(void) {
    if (vol_fake || vol_tool == VT_NONE) return;
    int pct = -1;
    bool muted = false;
    char line[256] = "";
    FILE *f;
    if (vol_tool == VT_WPCTL) {
        if ((f = popen("wpctl get-volume @DEFAULT_AUDIO_SINK@ 2>/dev/null", "r"))) {
            if (fgets(line, sizeof line, f)) { double v; if (sscanf(line, "Volume: %lf", &v) == 1) pct = (int)(v * 100 + 0.5); muted = strstr(line, "MUTED") != NULL; }
            pclose(f);
        }
    } else {
        if ((f = popen("pactl get-sink-volume @DEFAULT_SINK@ 2>/dev/null", "r"))) {
            if (fgets(line, sizeof line, f)) { char *pc = strchr(line, '%'); if (pc) { char *s = pc; while (s > line && s[-1] >= '0' && s[-1] <= '9') s--; pct = atoi(s); } }
            pclose(f);
        }
        if ((f = popen("pactl get-sink-mute @DEFAULT_SINK@ 2>/dev/null", "r"))) {
            if (fgets(line, sizeof line, f)) muted = strstr(line, "yes") != NULL;
            pclose(f);
        }
    }
    if (pct >= 0 && (pct != vol_pct || muted != vol_muted)) { vol_pct = pct; vol_muted = muted; dirty = true; popup_dirty_mark(); }
}
static void vol_set_ui(int pct) { vol_pct = pct < 0 ? 0 : pct > 100 ? 100 : pct; if (vol_pct > 0 && vol_muted) vol_muted = false; dirty = true; popup_dirty_mark(); }
static void vol_commit(void) {
    if (vol_fake || vol_tool == VT_NONE) return;
    char cmd[160];
    if (vol_tool == VT_WPCTL) snprintf(cmd, sizeof cmd, "wpctl set-volume @DEFAULT_AUDIO_SINK@ %d%%; wpctl set-mute @DEFAULT_AUDIO_SINK@ %d", vol_pct, vol_muted ? 1 : 0);
    else snprintf(cmd, sizeof cmd, "pactl set-sink-volume @DEFAULT_SINK@ %d%%; pactl set-sink-mute @DEFAULT_SINK@ %d", vol_pct, vol_muted ? 1 : 0);
    spawn(cmd);
}
static void vol_toggle_mute(void) { vol_muted = !vol_muted; dirty = true; popup_dirty_mark(); vol_commit(); }

// ---------- battery (/sys/class/power_supply) ----------
struct battery_state { bool present, charging, full, plugged; int pct; char status[24]; double hours; };
static struct battery_state bat;
static void popup_close(void);
static bool popup_kind_is(int k);
static void bat_poll(void) {
    struct battery_state n = {0};
    bool ac = false;                                           // a mains/USB power source is online
    const char *fake = getenv("SMECHBAR_FAKE_BATTERY");        // test hook: "78:charging", "12:discharging", "100:full", "none"
    if (fake && *fake) {
        if (strcmp(fake, "none")) {
            n.present = true;
            n.pct = atoi(fake);
            const char *c = strchr(fake, ':');
            snprintf(n.status, sizeof n.status, "%s", c ? c + 1 : "Discharging");
            n.status[0] = n.status[0] >= 'a' && n.status[0] <= 'z' ? n.status[0] - 32 : n.status[0];
            if (!strcmp(n.status, "Notcharging")) snprintf(n.status, sizeof n.status, "Not charging");
            n.hours = !strcmp(n.status, "Full") ? 0 : 2.4;
        }
    } else {
        DIR *d = opendir("/sys/class/power_supply");
        struct dirent *e;
        while (d && (e = readdir(d))) {
            if (e->d_name[0] == '.') continue;
            char base[300], p[340], v[64];
            snprintf(base, sizeof base, "/sys/class/power_supply/%s", e->d_name);
            snprintf(p, sizeof p, "%s/type", base); read_line(p, v, sizeof v);
            if (!strcmp(v, "Mains") || !strncmp(v, "USB", 3)) {           // wall adapter or USB-C power
                snprintf(p, sizeof p, "%s/online", base); read_line(p, v, sizeof v);
                if (v[0] == '1') ac = true;
                continue;
            }
            if (strcmp(v, "Battery")) continue;
            snprintf(p, sizeof p, "%s/scope", base); read_line(p, v, sizeof v);
            if (!strcmp(v, "Device")) continue;                 // a mouse or headset battery, not the system's
            if (n.present) continue;                            // first system battery only
            n.present = true;
            snprintf(p, sizeof p, "%s/capacity", base); read_line(p, v, sizeof v); n.pct = atoi(v);
            snprintf(p, sizeof p, "%s/status", base); read_line(p, n.status, sizeof n.status);
            double now = 0, full = 0, rate = 0;
            const char *nows[] = {"energy_now", "charge_now"}, *fulls[] = {"energy_full", "charge_full"}, *rates[] = {"power_now", "current_now"};
            for (int k = 0; k < 2; k++) {
                snprintf(p, sizeof p, "%s/%s", base, nows[k]);   read_line(p, v, sizeof v); if (v[0]) now = atof(v);
                snprintf(p, sizeof p, "%s/%s", base, fulls[k]);  read_line(p, v, sizeof v); if (v[0]) full = atof(v);
                snprintf(p, sizeof p, "%s/%s", base, rates[k]);  read_line(p, v, sizeof v); if (v[0]) rate = atof(v);
                if (now > 0) break;
            }
            if (rate > 0) n.hours = !strcmp(n.status, "Charging") ? (full - now) / rate : now / rate;
        }
        if (d) closedir(d);
    }
    n.charging = !strcmp(n.status, "Charging");
    n.full = !strcmp(n.status, "Full");
    n.plugged = n.present && (ac || n.charging || n.full || !strcmp(n.status, "Not charging"));
    if (memcmp(&n, &bat, sizeof n) != 0) {
        bat = n;
        dirty = true;
        popup_dirty_mark();
        if (!bat.present && popup_kind_is(5)) popup_close();      // the battery went away (unplugged dock, desktop): drop its panel
    }
}

// ---------- bluetooth (bluetoothctl when installed, else rfkill) ----------
static struct { bool present, on; int ndev; char dev[6][48]; } bt;
static int bt_tick;
static void bt_poll(void) {
    typeof(bt) n = {0};
    const char *fake = getenv("SMECHBAR_FAKE_BT");              // test hook: "on:Headphones,Mouse", "on", "off", "none"
    if (fake && *fake) {
        if (strcmp(fake, "none")) {
            n.present = true;
            n.on = !strncmp(fake, "on", 2);
            const char *c = strchr(fake, ':');
            if (c && n.on) {
                char buf[256];
                snprintf(buf, sizeof buf, "%s", c + 1);
                for (char *tok = strtok(buf, ","); tok && n.ndev < 6; tok = strtok(NULL, ","))
                    snprintf(n.dev[n.ndev++], sizeof n.dev[0], "%s", tok);
            }
        }
    } else {
        DIR *d = opendir("/sys/class/bluetooth");
        struct dirent *e;
        while (d && (e = readdir(d))) if (!strncmp(e->d_name, "hci", 3)) n.present = true;
        if (d) closedir(d);
        if (n.present) {
            if (have_cmd("bluetoothctl")) {
                FILE *f = popen("bluetoothctl show 2>/dev/null", "r");
                char line[256];
                while (f && fgets(line, sizeof line, f)) if (strstr(line, "Powered: yes")) n.on = true;
                if (f) pclose(f);
                if (n.on && (f = popen("bluetoothctl devices Connected 2>/dev/null", "r"))) {
                    while (fgets(line, sizeof line, f) && n.ndev < 6) {
                        // "Device AA:BB:CC:DD:EE:FF Name"
                        char *nm = strchr(line + 7, ' ');
                        if (!strncmp(line, "Device ", 7) && nm) { snprintf(n.dev[n.ndev], sizeof n.dev[0], "%s", nm + 1); n.dev[n.ndev][strcspn(n.dev[n.ndev], "\r\n")] = 0; n.ndev++; }
                    }
                    pclose(f);
                }
            } else {
                // no bluetoothctl: radio state from rfkill
                DIR *r = opendir("/sys/class/rfkill");
                while (r && (e = readdir(r))) {
                    char p[320], v[32];
                    snprintf(p, sizeof p, "/sys/class/rfkill/%s/type", e->d_name); read_line(p, v, sizeof v);
                    if (strcmp(v, "bluetooth")) continue;
                    snprintf(p, sizeof p, "/sys/class/rfkill/%s/state", e->d_name); read_line(p, v, sizeof v);
                    n.on = !strcmp(v, "1");
                }
                if (r) closedir(r);
            }
        }
    }
    if (memcmp(&n, &bt, sizeof n) != 0) { bt = n; dirty = true; popup_dirty_mark(); }
}
static void bt_toggle(void) {
    bt.on = !bt.on;
    if (!bt.on) bt.ndev = 0;
    dirty = true; popup_dirty_mark();
    if (getenv("SMECHBAR_FAKE_BT")) return;
    if (have_cmd("bluetoothctl")) spawn(bt.on ? "bluetoothctl power on" : "bluetoothctl power off");
    else spawn(bt.on ? "rfkill unblock bluetooth" : "rfkill block bluetooth");
}

// ---------- more tray glyphs (each is drawn so its pixel bounds are centered on cx,cy) ----------
static void glyph_volume(cairo_t *cr, double cx, double cy, struct color col, int pct, bool crossed) {
    cx -= 1.0;                                   // the full glyph (speaker + three waves) spans cx-10 .. cx+12
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    set(cr, col, 1);
    cairo_new_path(cr);
    cairo_move_to(cr, cx - 10, cy - 3.5);
    cairo_line_to(cr, cx - 6, cy - 3.5);
    cairo_line_to(cr, cx - 1, cy - 8);
    cairo_line_to(cr, cx - 1, cy + 8);
    cairo_line_to(cr, cx - 6, cy + 3.5);
    cairo_line_to(cr, cx - 10, cy + 3.5);
    cairo_close_path(cr);
    cairo_fill(cr);
    cairo_set_line_width(cr, 1.8);
    if (crossed || pct == 0) {
        // muted, no sound device, or volume 0: the speaker with a "/" through it, like KDE draws it
        for (int i = 0; i < 3; i++) {
            set(cr, col, 0.3);
            cairo_new_path(cr);
            cairo_arc(cr, cx - 1, cy, 4.5 + i * 3.4, -0.85, 0.85);
            cairo_stroke(cr);
        }
        set(cr, c_bg, 1);
        cairo_set_line_width(cr, 4.6);
        cairo_move_to(cr, cx - 9.5, cy + 9.5); cairo_line_to(cr, cx + 11.5, cy - 9.5);
        cairo_stroke(cr);
        set(cr, col, 1);
        cairo_set_line_width(cr, 1.9);
        cairo_move_to(cr, cx - 9.5, cy + 9.5); cairo_line_to(cr, cx + 11.5, cy - 9.5);
        cairo_stroke(cr);
    } else {
        int waves = pct < 34 ? 1 : pct < 67 ? 2 : 3;
        for (int i = 0; i < 3; i++) {
            set(cr, col, i < waves ? 1.0 : 0.3);
            cairo_new_path(cr);
            cairo_arc(cr, cx - 1, cy, 4.5 + i * 3.4, -0.85, 0.85);
            cairo_stroke(cr);
        }
    }
}

static void glyph_battery(cairo_t *cr, double cx, double cy, struct color col, int pct, bool plugged) {
    double x = cx - 11, y = cy - 5.5, w = 19, h = 11;
    set(cr, col, 1);
    cairo_set_line_width(cr, 1.6);
    rrect(cr, x + 0.8, y + 0.8, w - 1.6, h - 1.6, 2);
    cairo_stroke(cr);
    cairo_rectangle(cr, x + w + 0.5, cy - 2.5, 2, 5);            // terminal
    cairo_fill(cr);
    double fill = (w - 5) * (pct < 0 ? 0 : pct > 100 ? 100 : pct) / 100.0;
    struct color fc = plugged ? (struct color){0.35, 0.78, 0.5} : pct <= 15 ? (struct color){0.93, 0.35, 0.33} : col;
    set(cr, fc, 1);
    if (fill > 0.5) { rrect(cr, x + 2.5, y + 2.5, fill, h - 5, 1); cairo_fill(cr); }
    if (plugged) {                                                   // lightning bolt: the power cable is connected
        cairo_new_path(cr);
        cairo_move_to(cr, cx - 0.5, cy - 4.5); cairo_line_to(cr, cx - 3.5, cy + 0.5); cairo_line_to(cr, cx - 1, cy + 0.5);
        cairo_line_to(cr, cx - 2, cy + 4.5); cairo_line_to(cr, cx + 1.5, cy - 1); cairo_line_to(cr, cx - 1, cy - 1);
        cairo_close_path(cr);
        cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
        set(cr, c_bg, 1);
        cairo_set_line_width(cr, 2.4);
        cairo_stroke_preserve(cr);
        set(cr, c_text, 1);
        cairo_fill(cr);
    }
}

static void glyph_bluetooth(cairo_t *cr, double cx, double cy, struct color col, double alpha) {
    set(cr, col, alpha);
    cairo_set_line_width(cr, 1.8);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_new_path(cr);
    cairo_move_to(cr, cx - 5, cy - 4.5);
    cairo_line_to(cr, cx + 5, cy + 4.5);
    cairo_line_to(cr, cx, cy + 9);
    cairo_line_to(cr, cx, cy - 9);
    cairo_line_to(cr, cx + 5, cy - 4.5);
    cairo_line_to(cr, cx - 5, cy + 4.5);
    cairo_stroke(cr);
}


// ---------- system tray: StatusNotifierItem (the protocol Qt and GTK apps use for tray icons) ----------
// SmechBar is both the watcher (org.kde.StatusNotifierWatcher, when no Plasma owns it) and the host that draws the
// icons.  All D-Bus work runs on its own thread; it publishes state under sni_mx and wakes the main loop through an
// eventfd, so drawing never blocks on an app that is slow to answer.
#define MAX_SNI 12
struct sni {
    char bus[128], path[160];
    char *icon_name, *theme_path, *title, *status, *att_icon, *menu_path;
    unsigned char *pix; int pw, ph;
    cairo_surface_t *icon;
    bool icon_stale, dead, attention;
    guint watch_id;
};
static struct sni *snis[MAX_SNI];
static int nsni;
static pthread_mutex_t sni_mx = PTHREAD_MUTEX_INITIALIZER;
static int sni_wake_fd = -1;
static GMainContext *sni_ctx;
static GDBusConnection *sni_conn;
static bool sni_watcher_ours;

static void sni_wake(void) { uint64_t one = 1; ssize_t r = write(sni_wake_fd, &one, sizeof one); (void)r; }

#define SNI_IFACE "org.kde.StatusNotifierItem"
static const char watcher_xml[] =
    "<node><interface name='org.kde.StatusNotifierWatcher'>"
    "<method name='RegisterStatusNotifierItem'><arg type='s' name='service' direction='in'/></method>"
    "<method name='RegisterStatusNotifierHost'><arg type='s' name='service' direction='in'/></method>"
    "<property name='RegisteredStatusNotifierItems' type='as' access='read'/>"
    "<property name='IsStatusNotifierHostRegistered' type='b' access='read'/>"
    "<property name='ProtocolVersion' type='i' access='read'/>"
    "<signal name='StatusNotifierItemRegistered'><arg type='s'/></signal>"
    "<signal name='StatusNotifierItemUnregistered'><arg type='s'/></signal>"
    "<signal name='StatusNotifierHostRegistered'/>"
    "</interface></node>";

static void sni_fetch(struct sni *it);
static void sni_add(const char *sender, const char *arg);

static void sni_set_str(char **dst, GVariant *props, const char *key) {
    const char *s = NULL;
    free(*dst);
    *dst = NULL;
    if (g_variant_lookup(props, key, "&s", &s) && s) *dst = strdup(s);
}
static void sni_getall_done(GObject *src, GAsyncResult *res, gpointer ud) {
    struct sni *it = ud;
    GError *err = NULL;
    GVariant *ret = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
    if (!ret) { if (debug) fprintf(stderr, "smechbar: tray item %s: %s\n", it->bus, err ? err->message : "no reply"); if (err) g_error_free(err); return; }
    GVariant *props = NULL;
    g_variant_get(ret, "(@a{sv})", &props);
    pthread_mutex_lock(&sni_mx);
    sni_set_str(&it->icon_name, props, "IconName");
    sni_set_str(&it->theme_path, props, "IconThemePath");
    sni_set_str(&it->title, props, "Title");
    sni_set_str(&it->status, props, "Status");
    sni_set_str(&it->att_icon, props, "AttentionIconName");
    const char *menu = NULL;
    free(it->menu_path);
    it->menu_path = g_variant_lookup(props, "Menu", "&o", &menu) && menu ? strdup(menu) : NULL;
    it->attention = it->status && !strcmp(it->status, "NeedsAttention");
    // IconPixmap: a(iiay), ARGB32 in network byte order.  Keep the smallest one that is at least 22px, else the largest.
    free(it->pix);
    it->pix = NULL;
    it->pw = it->ph = 0;
    GVariant *px = g_variant_lookup_value(props, "IconPixmap", G_VARIANT_TYPE("a(iiay)"));
    if (px) {
        GVariantIter iter;
        g_variant_iter_init(&iter, px);
        gint w, h;
        GVariant *bytes;
        while (g_variant_iter_next(&iter, "(ii@ay)", &w, &h, &bytes)) {
            gsize n = 0;
            const guchar *d = g_variant_get_fixed_array(bytes, &n, 1);
            bool better = w > 0 && h > 0 && n >= (gsize)w * h * 4 &&
                          (!it->pix || (it->pw >= 22 ? (w >= 22 && w < it->pw) : w > it->pw));
            if (better) { free(it->pix); it->pix = malloc((size_t)w * h * 4); memcpy(it->pix, d, (size_t)w * h * 4); it->pw = w; it->ph = h; }
            g_variant_unref(bytes);
        }
        g_variant_unref(px);
    }
    it->icon_stale = true;
    pthread_mutex_unlock(&sni_mx);
    g_variant_unref(props);
    g_variant_unref(ret);
    sni_wake();
}
static void sni_fetch(struct sni *it) {
    g_dbus_connection_call(sni_conn, it->bus, it->path, "org.freedesktop.DBus.Properties", "GetAll", g_variant_new("(s)", SNI_IFACE),
                           G_VARIANT_TYPE("(a{sv})"), G_DBUS_CALL_FLAGS_NONE, 3000, NULL, sni_getall_done, it);
}
static void sni_signal(GDBusConnection *c, const gchar *sender, const gchar *obj, const gchar *iface, const gchar *sig, GVariant *params, gpointer ud) {
    (void)c; (void)sender; (void)obj; (void)iface; (void)sig; (void)params;
    struct sni *it = ud;
    if (!it->dead) sni_fetch(it);
}
static void sni_remove(struct sni *it) {
    pthread_mutex_lock(&sni_mx);
    for (int i = 0; i < nsni; i++) if (snis[i] == it) { memmove(&snis[i], &snis[i + 1], (nsni - i - 1) * sizeof snis[0]); nsni--; break; }
    it->dead = true;                      // the struct is kept (a few hundred bytes) so a late callback never touches freed memory
    pthread_mutex_unlock(&sni_mx);
    if (sni_watcher_ours) {
        char id[300];
        snprintf(id, sizeof id, "%s%s", it->bus, it->path);
        g_dbus_connection_emit_signal(sni_conn, NULL, "/StatusNotifierWatcher", "org.kde.StatusNotifierWatcher", "StatusNotifierItemUnregistered", g_variant_new("(s)", id), NULL);
    }
    sni_wake();
}
static void sni_vanished(GDBusConnection *c, const gchar *name, gpointer ud) { (void)c; (void)name; sni_remove(ud); }

static void sni_add(const char *sender, const char *arg) {
    char bus[128], path[160];
    if (arg[0] == '/') { snprintf(bus, sizeof bus, "%s", sender); snprintf(path, sizeof path, "%s", arg); }
    else {
        const char *sl = strchr(arg, '/');
        if (sl) { snprintf(bus, sizeof bus, "%.*s", (int)(sl - arg), arg); snprintf(path, sizeof path, "%s", sl); }
        else { snprintf(bus, sizeof bus, "%s", arg); snprintf(path, sizeof path, "/StatusNotifierItem"); }
    }
    pthread_mutex_lock(&sni_mx);
    for (int i = 0; i < nsni; i++) if (!strcmp(snis[i]->bus, bus) && !strcmp(snis[i]->path, path)) { pthread_mutex_unlock(&sni_mx); return; }
    if (nsni >= MAX_SNI) { pthread_mutex_unlock(&sni_mx); return; }
    struct sni *it = calloc(1, sizeof *it);
    snprintf(it->bus, sizeof it->bus, "%s", bus);
    snprintf(it->path, sizeof it->path, "%s", path);
    snis[nsni++] = it;
    pthread_mutex_unlock(&sni_mx);
    if (debug) fprintf(stderr, "smechbar: tray item %s %s\n", bus, path);
    it->watch_id = g_bus_watch_name_on_connection(sni_conn, bus, G_BUS_NAME_WATCHER_FLAGS_NONE, NULL, sni_vanished, it, NULL);
    g_dbus_connection_signal_subscribe(sni_conn, bus, SNI_IFACE, NULL, path, NULL, G_DBUS_SIGNAL_FLAGS_NONE, sni_signal, it, NULL);
    sni_fetch(it);
    if (sni_watcher_ours) {
        char id[300];
        snprintf(id, sizeof id, "%s%s", bus, path);
        g_dbus_connection_emit_signal(sni_conn, NULL, "/StatusNotifierWatcher", "org.kde.StatusNotifierWatcher", "StatusNotifierItemRegistered", g_variant_new("(s)", id), NULL);
    }
}

static void watcher_method(GDBusConnection *c, const gchar *sender, const gchar *obj, const gchar *iface, const gchar *method, GVariant *params,
                           GDBusMethodInvocation *inv, gpointer ud) {
    (void)c; (void)obj; (void)iface; (void)ud;
    if (!strcmp(method, "RegisterStatusNotifierItem")) {
        const char *s = NULL;
        g_variant_get(params, "(&s)", &s);
        if (s) sni_add(sender, s);
    }
    g_dbus_method_invocation_return_value(inv, NULL);
}
static GVariant *watcher_get(GDBusConnection *c, const gchar *sender, const gchar *obj, const gchar *iface, const gchar *prop, GError **err, gpointer ud) {
    (void)c; (void)sender; (void)obj; (void)iface; (void)err; (void)ud;
    if (!strcmp(prop, "IsStatusNotifierHostRegistered")) return g_variant_new_boolean(TRUE);
    if (!strcmp(prop, "ProtocolVersion")) return g_variant_new_int32(0);
    if (!strcmp(prop, "RegisteredStatusNotifierItems")) {
        GVariantBuilder b;
        g_variant_builder_init(&b, G_VARIANT_TYPE("as"));
        pthread_mutex_lock(&sni_mx);
        for (int i = 0; i < nsni; i++) { char id[300]; snprintf(id, sizeof id, "%s%s", snis[i]->bus, snis[i]->path); g_variant_builder_add(&b, "s", id); }
        pthread_mutex_unlock(&sni_mx);
        return g_variant_new("as", &b);
    }
    return NULL;
}
static const GDBusInterfaceVTable watcher_vtable = {watcher_method, watcher_get, NULL, {0}};

static void host_signal(GDBusConnection *c, const gchar *sender, const gchar *obj, const gchar *iface, const gchar *sig, GVariant *params, gpointer ud) {
    (void)c; (void)obj; (void)iface; (void)ud;
    const char *s = NULL;
    if (!params || !g_variant_is_of_type(params, G_VARIANT_TYPE("(s)"))) return;
    g_variant_get(params, "(&s)", &s);
    if (!s) return;
    if (!strcmp(sig, "StatusNotifierItemRegistered")) sni_add(sender, s);
    else if (!strcmp(sig, "StatusNotifierItemUnregistered")) {
        pthread_mutex_lock(&sni_mx);
        struct sni *found = NULL;
        for (int i = 0; i < nsni; i++) { char id[300]; snprintf(id, sizeof id, "%s%s", snis[i]->bus, snis[i]->path); if (!strcmp(id, s)) found = snis[i]; }
        pthread_mutex_unlock(&sni_mx);
        if (found) sni_remove(found);
    }
}
static void host_list_done(GObject *src, GAsyncResult *res, gpointer ud) {
    (void)ud;
    GError *err = NULL;
    GVariant *ret = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
    if (!ret) { if (err) g_error_free(err); return; }
    GVariant *inner = NULL, *props = NULL;
    g_variant_get(ret, "(@v)", &inner);
    GVariant *arr = g_variant_get_variant(inner);
    if (arr && g_variant_is_of_type(arr, G_VARIANT_TYPE("as"))) {
        GVariantIter it;
        const char *s;
        g_variant_iter_init(&it, arr);
        while (g_variant_iter_next(&it, "&s", &s)) sni_add("", s);
    }
    if (arr) g_variant_unref(arr);
    g_variant_unref(inner);
    (void)props;
    g_variant_unref(ret);
}
static void watcher_acquired(GDBusConnection *c, const gchar *name, gpointer ud) {
    (void)name; (void)ud;
    GDBusNodeInfo *info = g_dbus_node_info_new_for_xml(watcher_xml, NULL);
    GError *err = NULL;
    g_dbus_connection_register_object(c, "/StatusNotifierWatcher", info->interfaces[0], &watcher_vtable, NULL, NULL, &err);
    if (err) { if (debug) fprintf(stderr, "smechbar: cannot export the tray watcher: %s\n", err->message); g_error_free(err); return; }
    sni_watcher_ours = true;
    if (debug) fprintf(stderr, "smechbar: tray watcher active\n");
}
static void watcher_lost(GDBusConnection *c, const gchar *name, gpointer ud) {
    (void)name; (void)ud;
    if (sni_watcher_ours) return;
    // another watcher (Plasma) owns the name: just be a host of its items
    if (debug) fprintf(stderr, "smechbar: tray watcher already running, acting as a host\n");
    g_dbus_connection_signal_subscribe(c, "org.kde.StatusNotifierWatcher", "org.kde.StatusNotifierWatcher", NULL, "/StatusNotifierWatcher", NULL,
                                       G_DBUS_SIGNAL_FLAGS_NONE, host_signal, NULL, NULL);
    g_dbus_connection_call(c, "org.kde.StatusNotifierWatcher", "/StatusNotifierWatcher", "org.freedesktop.DBus.Properties", "Get",
                           g_variant_new("(ss)", "org.kde.StatusNotifierWatcher", "RegisteredStatusNotifierItems"), G_VARIANT_TYPE("(v)"),
                           G_DBUS_CALL_FLAGS_NONE, 3000, NULL, host_list_done, NULL);
    char host[96];
    snprintf(host, sizeof host, "org.kde.StatusNotifierHost-%d", (int)getpid());
    g_dbus_connection_call(c, "org.kde.StatusNotifierWatcher", "/StatusNotifierWatcher", "org.kde.StatusNotifierWatcher", "RegisterStatusNotifierHost",
                           g_variant_new("(s)", host), NULL, G_DBUS_CALL_FLAGS_NONE, 3000, NULL, NULL, NULL);
}

static void menu_signal(GDBusConnection *c, const gchar *sender, const gchar *obj, const gchar *iface, const gchar *sig, GVariant *params, gpointer ud) {
    (void)c; (void)sender; (void)obj; (void)iface; (void)sig; (void)ud;
    gboolean visible = FALSE;
    g_variant_get(params, "(b)", &visible);
    start_menu_open = visible;
    sni_wake();
}

static void *sni_thread(void *arg) {
    (void)arg;
    sni_ctx = g_main_context_new();
    g_main_context_push_thread_default(sni_ctx);
    GError *err = NULL;
    sni_conn = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &err);
    if (!sni_conn) { if (debug) fprintf(stderr, "smechbar: no session bus, no tray (%s)\n", err ? err->message : "?"); if (err) g_error_free(err); return NULL; }
    g_dbus_connection_signal_subscribe(sni_conn, NULL, "org.smechdesktop.Winbar", "StartMenuVisible", "/Winbar", NULL, G_DBUS_SIGNAL_FLAGS_NONE,
                                       menu_signal, NULL, NULL);
    g_bus_own_name_on_connection(sni_conn, "org.kde.StatusNotifierWatcher", G_BUS_NAME_OWNER_FLAGS_NONE, watcher_acquired, watcher_lost, NULL, NULL);
    char host[96];
    snprintf(host, sizeof host, "org.kde.StatusNotifierHost-%d", (int)getpid());
    g_bus_own_name_on_connection(sni_conn, host, G_BUS_NAME_OWNER_FLAGS_NONE, NULL, NULL, NULL, NULL);
    GMainLoop *loop = g_main_loop_new(sni_ctx, FALSE);
    g_main_loop_run(loop);
    return NULL;
}
static void sni_start(void) {
    sni_wake_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    pthread_t th;
    if (pthread_create(&th, NULL, sni_thread, NULL) == 0) pthread_detach(th);
}

// the tray icon of one item, rebuilt when the app changes it (called with sni_mx held)
static void sni_rebuild_icon(struct sni *it) {
    if (it->icon) { cairo_surface_destroy(it->icon); it->icon = NULL; }
    const char *name = it->attention && it->att_icon && *it->att_icon ? it->att_icon : it->icon_name;
    icon_extra_root = it->theme_path;
    if (name && *name) it->icon = find_icon(name, 22);
    icon_extra_root = NULL;
    if (!it->icon && it->pix) {
        cairo_surface_t *src = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, it->pw, it->ph);
        unsigned char *dst = cairo_image_surface_get_data(src);
        int stride = cairo_image_surface_get_stride(src);
        cairo_surface_flush(src);
        for (int y = 0; y < it->ph; y++)
            for (int x = 0; x < it->pw; x++) {
                const unsigned char *s = it->pix + ((size_t)y * it->pw + x) * 4;      // A R G B
                unsigned a = s[0];
                uint32_t v = (a << 24) | (((s[1] * a) / 255) << 16) | (((s[2] * a) / 255) << 8) | ((s[3] * a) / 255);
                memcpy(dst + (size_t)y * stride + x * 4, &v, 4);
            }
        cairo_surface_mark_dirty(src);
        it->icon = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 22 * bar_scale, 22 * bar_scale);
        cairo_surface_set_device_scale(it->icon, bar_scale, bar_scale);
        cairo_t *c = cairo_create(it->icon);
        cairo_scale(c, 22.0 / it->pw, 22.0 / it->ph);
        cairo_set_source_surface(c, src, 0, 0);
        cairo_pattern_set_filter(cairo_get_source(c), CAIRO_FILTER_BEST);
        cairo_paint(c);
        cairo_destroy(c);
        cairo_surface_destroy(src);
    }
    it->icon_stale = false;
}
static void sni_draw_icon(cairo_t *cr, struct sni *it, double cx, double cy) {
    pthread_mutex_lock(&sni_mx);
    if (it->icon_stale || (!it->icon && (it->icon_name || it->pix))) sni_rebuild_icon(it);
    cairo_surface_t *ic = it->icon;
    if (ic) { cairo_set_source_surface(cr, ic, cx - 11, cy - 11); cairo_paint(cr); }
    char l[2] = {it->title && it->title[0] ? it->title[0] : '?', 0};
    pthread_mutex_unlock(&sni_mx);
    if (!ic) {
        set(cr, c_accent, 0.35);
        rrect(cr, cx - 11, cy - 11, 22, 22, 5);
        cairo_fill(cr);
        text(cr, l, cx - 11, cy, 22, c_text, "Sans Bold 11", CENTER);
    }
}

// ---- dbusmenu: the menu an app attaches to its tray icon (com.canonical.dbusmenu) ----
struct dmnode { int id; char label[96]; bool enabled, visible, sep, check, checked; int n; struct dmnode *kids; };
struct dmreq { char bus[128], menu[160]; };
static struct dmnode *dm_pending, *dm_root, *dm_cur;
static struct dmnode *dm_stack[8];
static int dm_depth;
static char dm_bus[128], dm_menu[160];

static void dm_free_kids(struct dmnode *n) { for (int i = 0; i < n->n; i++) dm_free_kids(&n->kids[i]); free(n->kids); n->kids = NULL; n->n = 0; }
static void dm_free(struct dmnode *n) { if (!n) return; dm_free_kids(n); free(n); }
static void dm_parse(GVariant *node, struct dmnode *out) {
    gint id = 0;
    GVariant *props = NULL, *kids = NULL;
    g_variant_get(node, "(i@a{sv}@av)", &id, &props, &kids);
    memset(out, 0, sizeof *out);
    out->id = id;
    out->enabled = out->visible = true;
    const char *s = NULL;
    gboolean b = FALSE;
    gint32 ts = 0;
    if (g_variant_lookup(props, "label", "&s", &s) && s) {          // drop the "_" mnemonic marker
        size_t k = 0;
        for (const char *c = s; *c && k < sizeof out->label - 1; c++) { if (*c == '_' && c[1] != '_') continue; out->label[k++] = *c; }
        out->label[k] = 0;
    }
    if (g_variant_lookup(props, "enabled", "b", &b)) out->enabled = b;
    if (g_variant_lookup(props, "visible", "b", &b)) out->visible = b;
    if (g_variant_lookup(props, "type", "&s", &s) && s && !strcmp(s, "separator")) out->sep = true;
    if (g_variant_lookup(props, "toggle-type", "&s", &s) && s && *s) out->check = true;
    if (g_variant_lookup(props, "toggle-state", "i", &ts)) out->checked = ts == 1;
    gsize n = g_variant_n_children(kids);
    out->kids = n ? calloc(n, sizeof *out->kids) : NULL;
    out->n = (int)n;
    for (gsize i = 0; i < n; i++) {
        GVariant *v = g_variant_get_child_value(kids, i);
        GVariant *inner = g_variant_get_variant(v);
        dm_parse(inner, &out->kids[i]);
        g_variant_unref(inner);
        g_variant_unref(v);
    }
    g_variant_unref(props);
    g_variant_unref(kids);
}
static void dm_layout_done(GObject *src, GAsyncResult *res, gpointer ud) {
    struct dmreq *rq = ud;
    GError *err = NULL;
    GVariant *ret = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
    if (!ret) { if (debug) fprintf(stderr, "smechbar: dbusmenu GetLayout failed: %s\n", err ? err->message : "?"); if (err) g_error_free(err); free(rq); return; }
    guint rev = 0;
    GVariant *layout = NULL;
    g_variant_get(ret, "(u@(ia{sv}av))", &rev, &layout);
    struct dmnode *root = calloc(1, sizeof *root);
    dm_parse(layout, root);
    pthread_mutex_lock(&sni_mx);
    dm_free(dm_pending);
    dm_pending = root;
    snprintf(dm_bus, sizeof dm_bus, "%s", rq->bus);
    snprintf(dm_menu, sizeof dm_menu, "%s", rq->menu);
    pthread_mutex_unlock(&sni_mx);
    g_variant_unref(layout);
    g_variant_unref(ret);
    free(rq);
    sni_wake();
}
static void dm_about_done(GObject *src, GAsyncResult *res, gpointer ud) {
    struct dmreq *rq = ud;
    GError *err = NULL;
    GVariant *r = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);   // many apps do not implement AboutToShow
    if (r) g_variant_unref(r);
    if (err) g_error_free(err);
    GVariantBuilder props;
    g_variant_builder_init(&props, G_VARIANT_TYPE("as"));
    g_dbus_connection_call(sni_conn, rq->bus, rq->menu, "com.canonical.dbusmenu", "GetLayout", g_variant_new("(iias)", 0, -1, &props),
                           G_VARIANT_TYPE("(u(ia{sv}av))"), G_DBUS_CALL_FLAGS_NONE, 3000, NULL, dm_layout_done, rq);
}
static gboolean dm_fetch_idle(gpointer ud) {
    struct dmreq *rq = ud;
    g_dbus_connection_call(sni_conn, rq->bus, rq->menu, "com.canonical.dbusmenu", "AboutToShow", g_variant_new("(i)", 0), NULL,
                           G_DBUS_CALL_FLAGS_NONE, 1500, NULL, dm_about_done, rq);
    return G_SOURCE_REMOVE;
}

// ---------- layout ----------
struct rect { double x, w; };
static struct rect r_clock, r_bell, r_net, r_vol, r_bat, r_bt, r_show;   // r_bell is the action center (notifications)
static struct rect r_sni[MAX_SNI];
static struct sni *vis[MAX_SNI];
static int nvis;
static void layout(void) {
    r_show = (struct rect){width - SHOW_W, SHOW_W};                          // show-desktop sliver, far right
    r_bell = (struct rect){r_show.x - TRAY_W - 2, TRAY_W};
    r_clock = (struct rect){r_bell.x - CLOCK_W - 2, CLOCK_W};
    double x = r_clock.x;                                                     // then, right to left: battery, volume, network, bluetooth
    r_bat = (struct rect){0, 0}; r_vol = r_bat; r_bt = r_bat;
    if (bat.present) { x -= TRAY_W + 2; r_bat = (struct rect){x, TRAY_W}; }
    if (have_volume()) { x -= TRAY_W + 2; r_vol = (struct rect){x, TRAY_W}; }
    x -= TRAY_W + 2; r_net = (struct rect){x, TRAY_W};
    if (bt.present) { x -= TRAY_W + 2; r_bt = (struct rect){x, TRAY_W}; }
    nvis = 0;                                                                  // app tray icons: left of the system icons
    if (secondary) {                       // the system area is the primary bar's; here only the clock stays
        r_bell = r_bat = r_vol = r_net = r_bt = (struct rect){0, 0};
        r_clock = (struct rect){r_show.x - CLOCK_W - 2, CLOCK_W};
        return;
    }
    pthread_mutex_lock(&sni_mx);
    for (int i = 0; i < nsni && nvis < MAX_SNI; i++)
        if (!snis[i]->dead && !(snis[i]->status && !strcmp(snis[i]->status, "Passive"))) vis[nvis++] = snis[i];
    pthread_mutex_unlock(&sni_mx);
    x -= 6;
    for (int k = 0; k < nvis; k++) { x -= 34; r_sni[k] = (struct rect){x, 32}; }
}
// Task buttons: a pinned app that is not running is an icon; an open app is a rectangle with its icon and name.  The
// rectangles shrink (down to TASK_W_MIN) when there are too many to fit between the start tile and the tray.
#define TASK_W_MIN 112
static double t_x[96], t_w[96];
static void task_layout(void);
static double task_x(int i) { task_layout(); return i >= 0 && i < 96 ? t_x[i] : 0; }
static double task_wi(int i) { task_layout(); return i >= 0 && i < 96 ? t_w[i] : TASK_W_ICON; }

static bool is_task(struct win *w) { return w->ready && !(w->state & ORG_KDE_PLASMA_WINDOW_MANAGEMENT_STATE_SKIPTASKBAR) && on_this_screen(w); }

// One button per item: a pinned app together with all of its windows, or a single window that is not pinned.
#define ITEM_WINS 16
struct item { struct pin *pin; struct win *w[ITEM_WINS]; int nw; };
static struct item items[96];
static int nitems;
static bool win_matches_pin(struct win *w, struct pin *p) {
    if (!w->app_id || !*w->app_id) return false;
    return !strcasecmp(w->app_id, p->id) || (p->wmclass[0] && !strcasecmp(w->app_id, p->wmclass));
}
static void rebuild_items(void) {
    nitems = 0;
    for (struct win *w = wins; w; w = w->next) w->used = false;
    for (int i = 0; i < npins && nitems < 96; i++) {
        struct item *it = &items[nitems++];
        memset(it, 0, sizeof *it);
        it->pin = &pins[i];
        for (struct win *w = wins; w; w = w->next)
            if (!w->used && is_task(w) && win_matches_pin(w, &pins[i]) && it->nw < ITEM_WINS) { it->w[it->nw++] = w; w->used = true; }
    }
    for (struct win *w = wins; w && nitems < 96; w = w->next) {
        if (w->used || !is_task(w)) continue;
        struct item *it = &items[nitems++];
        memset(it, 0, sizeof *it);
        it->w[it->nw++] = w;
        w->used = true;
    }
}
static bool item_active(struct item *it) { for (int k = 0; k < it->nw; k++) if (it->w[k]->state & ORG_KDE_PLASMA_WINDOW_MANAGEMENT_STATE_ACTIVE) return true; return false; }
static bool item_all_minimized(struct item *it) {
    if (!it->nw) return false;
    for (int k = 0; k < it->nw; k++) if (!(it->w[k]->state & ORG_KDE_PLASMA_WINDOW_MANAGEMENT_STATE_MINIMIZED)) return false;
    return true;
}
static struct item *nth_item(int n) { rebuild_items(); return n >= 0 && n < nitems ? &items[n] : NULL; }

static void task_layout(void) {
    layout();
    rebuild_items();
    double left = width - SHOW_W;                      // the leftmost thing of the tray bounds the task area
    struct rect rs[] = {r_clock, r_bell, r_bat, r_vol, r_net, r_bt};
    for (unsigned k = 0; k < sizeof rs / sizeof rs[0]; k++) if (rs[k].w > 0 && rs[k].x < left) left = rs[k].x;
    for (int k = 0; k < nvis; k++) if (r_sni[k].x < left) left = r_sni[k].x;
    double avail = left - 12 - (START_W + 6);
    int wide = 0;
    double fixed = 0;
    for (int i = 0; i < nitems; i++) {
        if (items[i].nw > 0 || labels) wide++; else fixed += TASK_W_ICON;
    }
    fixed += (nitems > 0 ? nitems - 1 : 0) * TASK_GAP;
    double ww = TASK_W_LABEL;
    if (wide && fixed + wide * ww > avail) ww = (avail - fixed) / wide;
    if (ww < TASK_W_MIN) ww = TASK_W_MIN;
    double x = START_W + 6;
    for (int i = 0; i < nitems && i < 96; i++) {
        t_w[i] = (items[i].nw > 0 || labels) ? ww : TASK_W_ICON;
        t_x[i] = x;
        x += t_w[i] + TASK_GAP;
    }
}

// the name shown on an open app's button: the app's name from its .desktop file, else its app id, else the window title
static const char *item_name(struct item *it) {
    if (it->pin && it->pin->name[0]) return it->pin->name;
    struct win *w = it->nw ? it->w[0] : NULL;
    if (!w) return "";
    if (!w->name_tried) {
        w->name_tried = true;
        if (w->app_id && *w->app_id) {
            struct pin tmp;
            char lower[128];
            snprintf(lower, sizeof lower, "%s", w->app_id);
            for (char *c = lower; *c; c++) if (*c >= 'A' && *c <= 'Z') *c += 32;
            const char *last = strrchr(lower, '.');
            if ((load_desktop(w->app_id, &tmp) || load_desktop(lower, &tmp) || (last && load_desktop(last + 1, &tmp))) && tmp.name[0])
                COPY(w->appname, tmp.name);
        }
    }
    if (w->appname[0]) return w->appname;
    if (w->app_id && *w->app_id) return w->app_id;
    return w->title && *w->title ? w->title : "window";
}

static void draw_pin_glyph(cairo_t *cr, struct pin *pn, double x, double y) {
    if (!pn->tried) { pn->tried = true; pn->icon = find_icon(pn->icon_name, TASK_ICON); }
    if (pn->icon) { cairo_set_source_surface(cr, pn->icon, x, y); cairo_paint(cr); return; }
    char l[2] = {pn->name[0] >= 'a' && pn->name[0] <= 'z' ? pn->name[0] - 32 : pn->name[0], 0};
    set(cr, c_accent, 0.35);
    rrect(cr, x, y, TASK_ICON, TASK_ICON, 7);
    cairo_fill(cr);
    text(cr, l, x, y + TASK_ICON / 2.0, TASK_ICON, c_text, "Sans Bold 14", CENTER);
}

static void draw_task_glyph(cairo_t *cr, struct win *w, double x, double y) {
    if (!w->icon_tried) resolve_icon(w);
    if (w->icon) {
        cairo_set_source_surface(cr, w->icon, x, y);
        cairo_paint(cr);
        return;
    }
    // no icon in any theme: a tinted tile with the first letter, so the button is still recognizable
    const char *s = w->app_id && *w->app_id ? w->app_id : (w->title ? w->title : "?");
    char l[2] = {s[0] >= 'a' && s[0] <= 'z' ? s[0] - 32 : s[0], 0};
    set(cr, c_accent, 0.35);
    rrect(cr, x, y, TASK_ICON, TASK_ICON, 7);
    cairo_fill(cr);
    text(cr, l, x, y + TASK_ICON / 2.0, TASK_ICON, c_text, "Sans Bold 14", CENTER);
}

static int popup_kind;                         // 0 none, 1 calendar, 2 notifications, 3 network
static void draw(void) {
    if (!configured) return;
    const int S = bar_scale;
    struct frame *fr = make_frame(width * S, height * S);
    if (!fr) return;
    layout();
    cairo_surface_t *cs = cairo_image_surface_create_for_data(fr->data, CAIRO_FORMAT_ARGB32, width * S, height * S, width * S * 4);
    cairo_surface_set_device_scale(cs, S, S);
    cairo_t *cr = cairo_create(cs);
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    set(cr, c_bg, 0.96);
    cairo_paint(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
    set(cr, c_surface, 1);                     // top hairline
    cairo_rectangle(cr, 0, 0, width, 1);
    cairo_fill(cr);

    // start tile: the mascot, as big as the bar allows; lit only while it is pressed, its launcher is open or the start menu is on screen
    {
        if (start_pressed || launcher_pid > 0 || start_menu_open) {
            set(cr, c_accent, 0.35);
            rrect(cr, 2, 3, START_W - 4, height - 5, 9);
            cairo_fill(cr);
        }
        if (mascot) {
            double iw = cairo_image_surface_get_width(mascot);
            double size = height - 4;                      // 52px of a 56px bar: fills the tile, never sticks out
            double s = size / iw;
            cairo_save(cr);
            cairo_translate(cr, (START_W - size) / 2.0, 2 + (height - 2 - size) / 2.0);
            cairo_scale(cr, s, s);
            cairo_set_source_surface(cr, mascot, 0, 0);
            cairo_paint(cr);
            cairo_restore(cr);
        } else {
            text(cr, "S", 0, height / 2.0, START_W, c_accent, "Sans Bold 20", CENTER);
        }
    }

    // tasks: pinned apps first (each with all of its windows), then the windows that are not pinned
    rebuild_items();
    for (int i = 0; i < nitems; i++) {
        struct item *it = &items[i];
        struct win *w = it->nw ? it->w[0] : NULL;                    // newest window of the group
        double x = task_x(i), tw = task_wi(i);
        bool running = it->nw > 0, wide = tw > TASK_W_ICON + 1;
        bool active = item_active(it), mini = item_all_minimized(it);
        // the original look (rounded plate, pill-shaped running line); an open app is a wide rectangle with its icon and name
        double plate = active ? 1.0 : hover == i ? 0.7 : running ? 0.45 : 0.0;
        if (plate > 0) { set(cr, c_surface, plate); rrect(cr, x, 4, tw, height - 8, 6); cairo_fill(cr); }
        cairo_save(cr);
        if (mini) cairo_push_group(cr);
        double ix = wide ? x + 10 : x + (tw - TASK_ICON) / 2.0;
        if (it->pin) draw_pin_glyph(cr, it->pin, ix, (height - TASK_ICON) / 2.0 - 2);
        else draw_task_glyph(cr, w, ix, (height - TASK_ICON) / 2.0 - 2);
        if (mini) { cairo_pop_group_to_source(cr); cairo_paint_with_alpha(cr, 0.45); }
        cairo_restore(cr);
        if (running) {              // the running line grows with the button: it spans the whole rectangle (a little inset)
            double lw = wide ? tw - 20 : (active ? 18 : 8);
            set(cr, c_accent, mini ? 0.45 : active ? 1.0 : 0.7);
            rrect(cr, x + (tw - lw) / 2.0, height - 7, lw, 3, 1.5);   // one long line, also for several windows
            cairo_fill(cr);
        }
        if (wide)
            text(cr, item_name(it), x + 10 + TASK_ICON + 8, height / 2.0 - 2, tw - TASK_ICON - 30, c_text, mini ? "Sans Italic 10" : "Sans 10", LEFT);
    }

    // tray, right to left: show-desktop sliver, notifications, clock, battery, volume, network, bluetooth
    {
        struct rect rs[] = {r_bt, r_net, r_vol, r_bat};
        int ids[] = {H_BT, H_NET, H_VOL, H_BAT};
        int pks[] = {6, 3, 4, 5};
        for (int k = 0; k < 4; k++)
            if (rs[k].w > 0 && (hover == ids[k] || popup_kind == pks[k])) { set(cr, c_surface, 0.8); rrect(cr, rs[k].x, 6, rs[k].w, height - 12, 6); cairo_fill(cr); }
    }
    if (r_bt.w > 0) glyph_bluetooth(cr, r_bt.x + r_bt.w / 2.0, height / 2.0, bt.ndev ? c_accent : c_text, bt.on ? 1.0 : 0.45);
    if (r_net.w > 0) glyph_net(cr, r_net.x + r_net.w / 2.0, height / 2.0 - 1, c_text);
    if (r_vol.w > 0) glyph_volume(cr, r_vol.x + r_vol.w / 2.0, height / 2.0, c_text, vol_pct, vol_muted || vol_nodev());
    if (r_bat.w > 0) glyph_battery(cr, r_bat.x + r_bat.w / 2.0, height / 2.0, c_text, bat.pct, bat.plugged);
    for (int k = 0; k < nvis; k++) {
        if (hover == H_SNI + k) { set(cr, c_surface, 0.8); rrect(cr, r_sni[k].x, 6, r_sni[k].w, height - 12, 6); cairo_fill(cr); }
        sni_draw_icon(cr, vis[k], r_sni[k].x + r_sni[k].w / 2.0, height / 2.0);
    }
    if (hover == H_CLOCK || popup_kind == 1) { set(cr, c_surface, 0.8); rrect(cr, r_clock.x, 4, r_clock.w, height - 8, 6); cairo_fill(cr); }
    text(cr, timestr, r_clock.x, height / 2.0 - 8, r_clock.w, c_text, "Sans 10", CENTER);
    text(cr, datestr, r_clock.x, height / 2.0 + 9, r_clock.w, c_text, "Sans 9", CENTER);
    if (r_bell.w > 0 && (hover == H_BELL || popup_kind == 2)) { set(cr, c_surface, 0.8); rrect(cr, r_bell.x, 6, r_bell.w, height - 12, 6); cairo_fill(cr); }
    if (r_bell.w > 0) glyph_action(cr, r_bell.x + r_bell.w / 2.0, height / 2.0 - 2, c_text, unread(), dnd);   // measured: bubble + tail centered on the bar
    // show-desktop sliver
    if (hover == H_SHOW) { set(cr, c_accent, 0.35); cairo_rectangle(cr, r_show.x, 1, r_show.w, height - 1); cairo_fill(cr); }
    set(cr, c_surface, 1);
    cairo_rectangle(cr, r_show.x, 1, 1, height - 1);
    cairo_fill(cr);

    cairo_destroy(cr);
    cairo_surface_destroy(cs);
    wl_surface_set_buffer_scale(surf, S);
    wl_surface_attach(surf, fr->b, 0, 0);
    wl_surface_damage_buffer(surf, 0, 0, width * S, height * S);
    wl_surface_commit(surf);
    dirty = false;
}

// ---------- plasma windows ----------
static struct win *win_of(struct org_kde_plasma_window *p) {
    for (struct win *w = wins; w; w = w->next) if (w->w == p) return w;
    return NULL;
}
static void w_title(void *d, struct org_kde_plasma_window *p, const char *t) { (void)d; struct win *w = win_of(p); if (w) { free(w->title); w->title = strdup(t); dirty = true; } }
static void w_appid(void *d, struct org_kde_plasma_window *p, const char *t) { (void)d; struct win *w = win_of(p); if (w) { free(w->app_id); w->app_id = strdup(t); w->icon_tried = false; w->name_tried = false; w->appname[0] = 0; dirty = true; } }
static void w_state(void *d, struct org_kde_plasma_window *p, uint32_t f) { (void)d; struct win *w = win_of(p); if (w) { w->state = f; dirty = true; } }
static void w_vd(void *d, struct org_kde_plasma_window *p, int32_t n) { (void)d; (void)p; (void)n; }
static void w_icon_name(void *d, struct org_kde_plasma_window *p, const char *n) { (void)d; struct win *w = win_of(p); if (w) { free(w->icon_name); w->icon_name = strdup(n); w->icon_tried = false; dirty = true; } }
static void w_unmapped(void *d, struct org_kde_plasma_window *p) {
    (void)d;
    for (struct win **pp = &wins; *pp; pp = &(*pp)->next) {
        if ((*pp)->w == p) {
            struct win *w = *pp;
            *pp = w->next;
            org_kde_plasma_window_destroy(w->w);
            free(w->title); free(w->app_id); free(w->icon_name);
            if (w->icon) cairo_surface_destroy(w->icon);
            free(w);
            dirty = true;
            return;
        }
    }
}
static void w_initial(void *d, struct org_kde_plasma_window *p) { (void)d; if (debug) fprintf(stderr, "smechbar: initial_state\n"); struct win *w = win_of(p); if (w) { w->ready = true; dirty = true; } }
static void w_parent(void *d, struct org_kde_plasma_window *p, struct org_kde_plasma_window *q) { (void)d; (void)p; (void)q; }
static void w_geom(void *d, struct org_kde_plasma_window *p, int32_t x, int32_t y, uint32_t w, uint32_t h) {
    (void)d;
    for (struct win *v = wins; v; v = v->next)
        if (v->w == p) { v->gx = x; v->gy = y; v->gw = (int)w; v->gh = (int)h; dirty = true; break; }
}
static void w_icon(void *d, struct org_kde_plasma_window *p) { (void)d; (void)p; }
static void w_pid(void *d, struct org_kde_plasma_window *p, uint32_t pid) { (void)d; (void)p; (void)pid; }
static void w_vde(void *d, struct org_kde_plasma_window *p, const char *id) { (void)d; (void)p; (void)id; }
static void w_vdl(void *d, struct org_kde_plasma_window *p, const char *id) { (void)d; (void)p; (void)id; }
static void w_appmenu(void *d, struct org_kde_plasma_window *p, const char *a, const char *b) { (void)d; (void)p; (void)a; (void)b; }
static const struct org_kde_plasma_window_listener win_l = {
    w_title, w_appid, w_state, w_vd, w_icon_name, w_unmapped, w_initial, w_parent, w_geom, w_icon, w_pid, w_vde, w_vdl,
    w_appmenu, NULL, NULL, NULL, NULL};

static void new_window(const char *uuid) {
    if (debug) fprintf(stderr, "smechbar: window uuid %s\n", uuid);
    struct win *w = calloc(1, sizeof *w);
    w->w = org_kde_plasma_window_management_get_window_by_uuid(wm, uuid);
    org_kde_plasma_window_add_listener(w->w, &win_l, NULL);
    w->next = wins;
    wins = w;
}
static void m_show_desktop(void *d, struct org_kde_plasma_window_management *m, uint32_t s) { (void)d; (void)m; showing_desktop = s; dirty = true; }
static void m_window(void *d, struct org_kde_plasma_window_management *m, uint32_t id) { (void)d; (void)m; (void)id; /* v13+ delivers window_with_uuid */ }
static void m_stack(void *d, struct org_kde_plasma_window_management *m, struct wl_array *a) { (void)d; (void)m; (void)a; }
static void m_stack_uuid(void *d, struct org_kde_plasma_window_management *m, const char *u) { (void)d; (void)m; (void)u; }
static void m_window_uuid(void *d, struct org_kde_plasma_window_management *m, uint32_t id, const char *uuid) { (void)d; (void)m; (void)id; new_window(uuid); }
static const struct org_kde_plasma_window_management_listener wm_l = {
    m_show_desktop, m_window, m_stack, m_stack_uuid, m_window_uuid, NULL};

// ---------- the bar's layer surface ----------
static void ls_configure(void *d, struct zwlr_layer_surface_v1 *s, uint32_t serial, uint32_t w, uint32_t h) {
    (void)d;
    zwlr_layer_surface_v1_ack_configure(s, serial);
    if (w) width = w;
    if (h) height = h;
    configured = true;
    dirty = true;
}
static bool bar_is_secondary(void);
static void ls_closed(void *d, struct zwlr_layer_surface_v1 *s) { (void)d; (void)s; configured = false; if (bar_is_secondary()) quit = true; }
static const struct zwlr_layer_surface_v1_listener ls_l = {ls_configure, ls_closed};

// ---------- popups: calendar, notifications, network ----------
// A popup is an overlay layer surface above the bar, plus a transparent full-screen "catcher" under it so a click
// anywhere else dismisses it (layer-shell has no popup grab).
struct popup { struct wl_surface *s; struct zwlr_layer_surface_v1 *ls; int w, h; bool configured, dirty; };
static struct popup pop, catcher;
static bool pdrag;                               // dragging the volume slider
static int phover;                               // hovered element inside the popup
static struct wl_surface *pfocus;                // surface the pointer is over

#define CAL_W 330
#define CAL_H 392
#define NOT_W 360
#define NOT_H 430
#define NET_W 360
#define VOL_W 320
#define VOL_H 132
#define BAT_W 300
#define BAT_H 128
#define BT_W 320
#define WL_W 300
static struct win *wl_wins[ITEM_WINS];
static int wl_n;
static struct pin *wl_pin;
static double wl_anchor;
static int wl_h(void) { return 12 + (wl_n ? wl_n : 1) * 44; }
static bool win_alive(struct win *w) { for (struct win *o = wins; o; o = o->next) if (o == w) return true; return false; }
static void wl_prune(void) { int k = 0; for (int i = 0; i < wl_n; i++) if (win_alive(wl_wins[i]) && is_task(wl_wins[i])) wl_wins[k++] = wl_wins[i]; wl_n = k; }

// context menus: the right-click menu of a task button, and the menu an app attaches to its tray icon
#define MENU_W 270
enum { MS_TASK, MS_SNI };
enum { A_NEW = 1, A_PIN, A_UNPIN, A_CLOSE };
struct mitem { char label[96]; int id; bool enabled, sep, sub, check; };
static struct mitem menu_items[48];
static int menu_n, menu_src;
static struct pin *menu_pin;                  // the pin of the task button that was right-clicked (NULL if not pinned)
static struct pin menu_newpin;                // the desktop file found for "Pin to taskbar"
static int menu_h(void) { int h = 12; for (int i = 0; i < menu_n; i++) h += menu_items[i].sep ? 9 : 34; return h; }
static void menu_add(const char *label, int id, bool enabled, bool sep, bool sub, bool check) {
    if (menu_n >= 48) return;
    struct mitem *m = &menu_items[menu_n++];
    memset(m, 0, sizeof *m);
    snprintf(m->label, sizeof m->label, "%s", label);
    m->id = id; m->enabled = enabled; m->sep = sep; m->sub = sub; m->check = check;
}
static int bt_h(void) { return 104 + (bt.ndev ? bt.ndev : 1) * 34; }

static const char *kind_name(int k) { return k == NK_WIFI ? "Wi-Fi" : k == NK_WIRED ? "Ethernet" : k == NK_VPN ? "VPN" : k == NK_CELL ? "Mobile" : "Other"; }
static int net_rows(void) { return nnifs ? (nnifs > 6 ? 6 : nnifs) : 1; }
static int net_h(void) { return 64 + net_rows() * 58 + 56; }

static void popup_dirty_mark(void) { if (popup_kind) pop.dirty = true; }
static bool popup_kind_is(int k) { return popup_kind == k; }

static void pls_configure(void *d, struct zwlr_layer_surface_v1 *s, uint32_t serial, uint32_t w, uint32_t h) {
    struct popup *p = d;
    zwlr_layer_surface_v1_ack_configure(s, serial);
    if (w) p->w = w;
    if (h) p->h = h;
    p->configured = true;
    p->dirty = true;
}
static void pls_closed(void *d, struct zwlr_layer_surface_v1 *s) { (void)d; (void)s; }
static const struct zwlr_layer_surface_v1_listener pls_l = {pls_configure, pls_closed};

static void popup_open(int kind) {
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    if (kind == 1) { cal_year = tm.tm_year + 1900; cal_mon = tm.tm_mon; }
    if (kind == 2) { seen_id = max_notif_id(); dirty = true; }
    if (kind == 3) net_poll();
    if (kind == 4) vol_poll();
    if (kind == 5) bat_poll();
    popup_kind = kind;
    phover = 0;

    catcher.s = wl_compositor_create_surface(comp);
    catcher.ls = zwlr_layer_shell_v1_get_layer_surface(layer_shell, catcher.s, my_output, ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "smechbar-dismiss");
    zwlr_layer_surface_v1_add_listener(catcher.ls, &pls_l, &catcher);
    zwlr_layer_surface_v1_set_size(catcher.ls, 0, 0);
    zwlr_layer_surface_v1_set_anchor(catcher.ls, ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
                                                     ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
    zwlr_layer_surface_v1_set_exclusive_zone(catcher.ls, -1);
    zwlr_layer_surface_v1_set_keyboard_interactivity(catcher.ls, 0);
    wl_surface_commit(catcher.s);

    int w = kind == 1 ? CAL_W : kind == 2 ? NOT_W : kind == 3 ? NET_W : kind == 4 ? VOL_W : kind == 5 ? BAT_W : BT_W;
    int h = kind == 1 ? CAL_H : kind == 2 ? NOT_H : kind == 3 ? net_h() : kind == 4 ? VOL_H : kind == 5 ? BAT_H : bt_h();
    if (kind == 7) { w = WL_W; h = wl_h(); }
    if (kind == 8) { w = MENU_W; h = menu_h(); }
    pop.w = w; pop.h = h; pop.configured = false;
    pop.s = wl_compositor_create_surface(comp);
    pop.ls = zwlr_layer_shell_v1_get_layer_surface(layer_shell, pop.s, my_output, ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "smechbar-popup");
    zwlr_layer_surface_v1_add_listener(pop.ls, &pls_l, &pop);
    zwlr_layer_surface_v1_set_size(pop.ls, w, h);
    if (kind == 7 || kind == 8) {                                 // window list / context menu: sits above the icon it belongs to
        int pw_ = kind == 8 ? MENU_W : WL_W;
        double left = wl_anchor - pw_ / 2.0;
        if (left > width - pw_ - 8) left = width - pw_ - 8;
        if (left < 8) left = 8;
        zwlr_layer_surface_v1_set_anchor(pop.ls, ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT);
        zwlr_layer_surface_v1_set_margin(pop.ls, 0, 0, 8, (int)left);
    } else {
        zwlr_layer_surface_v1_set_anchor(pop.ls, ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
        zwlr_layer_surface_v1_set_margin(pop.ls, 0, 8, 8, 0);   // above the bar (zone 0 surfaces avoid its exclusive zone)
    }
    zwlr_layer_surface_v1_set_exclusive_zone(pop.ls, 0);
    zwlr_layer_surface_v1_set_keyboard_interactivity(pop.ls, 0);
    wl_surface_commit(pop.s);
    if (debug) fprintf(stderr, "smechbar: popup open kind=%d\n", kind);
    dirty = true;
}

static void popup_close(void) {
    if (!popup_kind) return;
    if (pop.ls) zwlr_layer_surface_v1_destroy(pop.ls);
    if (pop.s) wl_surface_destroy(pop.s);
    if (catcher.ls) zwlr_layer_surface_v1_destroy(catcher.ls);
    if (catcher.s) wl_surface_destroy(catcher.s);
    memset(&pop, 0, sizeof pop);
    memset(&catcher, 0, sizeof catcher);
    popup_kind = 0;
    pfocus = NULL;
    if (debug) fprintf(stderr, "smechbar: popup closed\n");
    dirty = true;
}

static bool in_rect(double x, double y, double rx, double ry, double rw, double rh) { return x >= rx && x < rx + rw && y >= ry && y < ry + rh; }

// element ids: calendar 1 prev, 2 next, 3 title (back to today); notifications 1 clear all, 2 DND switch;
// network 1 open settings
static int popup_hit(double x, double y) {
    if (popup_kind == 1) {
        if (in_rect(x, y, CAL_W - 100, 96, 36, 28)) return 1;
        if (in_rect(x, y, CAL_W - 60, 96, 36, 28)) return 2;
        if (in_rect(x, y, 16, 96, 200, 28)) return 3;
    } else if (popup_kind == 2) {
        if (in_rect(x, y, NOT_W - 112, 14, 96, 28)) return 1;
        if (in_rect(x, y, 16, 62, NOT_W - 32, 34)) return 2;
    } else if (popup_kind == 3) {
        if (in_rect(x, y, 16, net_h() - 48, NET_W - 32, 34)) return 1;
    } else if (popup_kind == 4) {
        if (vol_nodev()) return 0;
        if (in_rect(x, y, VOL_W - 112, 14, 96, 28)) return 1;
        if (in_rect(x, y, 12, 78, VOL_W - 24, 36)) return 10;
    } else if (popup_kind == 6) {
        if (in_rect(x, y, 16, 50, BT_W - 32, 38)) return 1;
    } else if (popup_kind == 7) {
        for (int i = 0; i < wl_n; i++) {
            double ry = 6 + i * 44;
            if (in_rect(x, y, WL_W - 38, ry + 6, 28, 28)) return 200 + i;      // close button
            if (in_rect(x, y, 6, ry, WL_W - 12, 40)) return 100 + i;            // the row
        }
    } else if (popup_kind == 8) {
        double ry = 6;
        for (int i = 0; i < menu_n; i++) {
            double rh = menu_items[i].sep ? 9 : 34;
            if (!menu_items[i].sep && menu_items[i].enabled && in_rect(x, y, 6, ry, MENU_W - 12, 32)) return 300 + i;
            ry += rh;
        }
    }
    return 0;
}

static void draw_calendar(cairo_t *cr) {
    text(cr, timestr, 20, 36, 160, c_text, "Sans Bold 24", LEFT);
    text(cr, longdate, 20, 68, CAL_W - 40, c_text, "Sans 11", LEFT);
    set(cr, c_surface, 1);
    cairo_rectangle(cr, 16, 86, CAL_W - 32, 1);
    cairo_fill(cr);

    static const char *months[] = {"January", "February", "March", "April", "May", "June", "July", "August", "September", "October", "November", "December"};
    char title[48];
    snprintf(title, sizeof title, "%s %d", months[cal_mon], cal_year);
    if (phover == 3) { set(cr, c_surface, 0.8); rrect(cr, 12, 96, 200, 28, 6); cairo_fill(cr); }
    text(cr, title, 20, 110, 190, c_text, "Sans Bold 11", LEFT);
    for (int a = 1; a <= 2; a++) {
        double ax = CAL_W - (a == 1 ? 100 : 60);
        if (phover == a) { set(cr, c_surface, 0.9); rrect(cr, ax, 96, 36, 28, 6); cairo_fill(cr); }
        set(cr, c_text, 1);
        cairo_set_line_width(cr, 2);
        cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
        double cx = ax + 18, cy = 110;
        cairo_move_to(cr, cx + (a == 1 ? 4 : -4), cy - 4);
        cairo_line_to(cr, cx + (a == 1 ? -2 : 2), cy + 0.5 - 0.5);
        cairo_line_to(cr, cx + (a == 1 ? 4 : -4), cy + 5);
        cairo_stroke(cr);
    }

    static const char *wd_mon[] = {"Mo", "Tu", "We", "Th", "Fr", "Sa", "Su"};
    static const char *wd_sun[] = {"Su", "Mo", "Tu", "We", "Th", "Fr", "Sa"};
    const char **wd = week_starts_sunday ? wd_sun : wd_mon;
    double cw = (CAL_W - 40) / 7.0;
    for (int i = 0; i < 7; i++) text(cr, wd[i], 20 + i * cw, 146, cw, c_accent, "Sans Bold 9", CENTER);

    struct tm first = {0};
    first.tm_year = cal_year - 1900; first.tm_mon = cal_mon; first.tm_mday = 1; first.tm_hour = 12; first.tm_isdst = -1;
    mktime(&first);
    int offset = week_starts_sunday ? first.tm_wday : (first.tm_wday + 6) % 7;
    struct tm start = first;
    start.tm_mday = 1 - offset;
    mktime(&start);
    time_t now = time(NULL);
    struct tm today;
    localtime_r(&now, &today);
    for (int cell = 0; cell < 42; cell++) {
        struct tm day = start;
        day.tm_mday += cell;
        day.tm_hour = 12;
        day.tm_isdst = -1;
        mktime(&day);
        int col = cell % 7, row = cell / 7;
        double cx = 20 + col * cw + cw / 2.0, cy = 176 + row * 34;
        bool in_month = day.tm_mon == cal_mon;
        bool is_today = day.tm_year == today.tm_year && day.tm_mon == today.tm_mon && day.tm_mday == today.tm_mday;
        if (is_today) { set(cr, c_accent, 1); cairo_arc(cr, cx, cy, 15, 0, 2 * M_PI); cairo_fill(cr); }
        char dn[4];
        snprintf(dn, sizeof dn, "%d", day.tm_mday);
        struct color tc = is_today ? c_bg : c_text;
        cairo_save(cr);
        if (!in_month && !is_today) { cairo_push_group(cr); }
        text(cr, dn, cx - 15, cy, 30, tc, is_today ? "Sans Bold 10" : "Sans 10", CENTER);
        if (!in_month && !is_today) { cairo_pop_group_to_source(cr); cairo_paint_with_alpha(cr, 0.4); }
        cairo_restore(cr);
    }
}

static void draw_notifications(cairo_t *cr) {
    text(cr, "Notifications", 20, 28, 200, c_text, "Sans Bold 13", LEFT);
    if (phover == 1) { set(cr, c_surface, 1); rrect(cr, NOT_W - 112, 14, 96, 28, 6); cairo_fill(cr); }
    else { set(cr, c_surface, 0.6); rrect(cr, NOT_W - 112, 14, 96, 28, 6); cairo_fill(cr); }
    text(cr, "Clear all", NOT_W - 112, 28, 96, c_text, "Sans 10", CENTER);

    set(cr, c_surface, phover == 2 ? 0.9 : 0.5);
    rrect(cr, 16, 62, NOT_W - 32, 34, 6);
    cairo_fill(cr);
    text(cr, "Do not disturb", 28, 79, 200, c_text, "Sans 10", LEFT);
    // switch
    double sx = NOT_W - 76, sy = 69;
    set(cr, dnd ? c_accent : c_bg, 1);
    rrect(cr, sx, sy, 44, 20, 10);
    cairo_fill(cr);
    set(cr, dnd ? c_bg : c_text, 1);
    cairo_arc(cr, dnd ? sx + 34 : sx + 10, sy + 10, 7, 0, 2 * M_PI);
    cairo_fill(cr);

    int shown = 0;
    for (int i = 0; i < nnotif && shown < 6; i++) {
        if (notifs[i].id <= cleared_id) continue;
        double y = 108 + shown * 52;
        set(cr, c_surface, 0.55);
        rrect(cr, 16, y, NOT_W - 32, 46, 6);
        cairo_fill(cr);
        if (notifs[i].active) { set(cr, c_accent, 1); cairo_arc(cr, 30, y + 14, 4, 0, 2 * M_PI); cairo_fill(cr); }
        struct color dim = {c_text.r * 0.7 + c_bg.r * 0.3, c_text.g * 0.7 + c_bg.g * 0.3, c_text.b * 0.7 + c_bg.b * 0.3};
        text(cr, notifs[i].app[0] ? notifs[i].app : "Notification", 42, y + 14, NOT_W - 70, dim, "Sans 9", LEFT);
        text(cr, notifs[i].summary, 28, y + 33, NOT_W - 60, c_text, "Sans Bold 10", LEFT);
        shown++;
    }
    if (!shown) text(cr, "No new notifications", 0, 220, NOT_W, c_text, "Sans 11", CENTER);
}

static void draw_network(cairo_t *cr) {
    text(cr, "Network", 20, 30, 200, c_text, "Sans Bold 13", LEFT);
    const char *summary = net_primary >= 0 ? "Connected" : "No connection";
    text(cr, summary, NET_W - 160, 30, 140, c_accent, "Sans 10", RIGHT);
    set(cr, c_surface, 1);
    cairo_rectangle(cr, 16, 50, NET_W - 32, 1);
    cairo_fill(cr);
    if (!nnifs) text(cr, "No network interfaces", 0, 90, NET_W, c_text, "Sans 11", CENTER);
    for (int i = 0; i < nnifs && i < 6; i++) {
        struct nif *n = &nifs[i];
        double y = 64 + i * 58;
        set(cr, c_surface, 0.5);
        rrect(cr, 16, y, NET_W - 32, 52, 6);
        cairo_fill(cr);
        // status dot
        set(cr, n->up ? (struct color){0.35, 0.78, 0.5} : (struct color){0.55, 0.55, 0.55}, 1);
        cairo_arc(cr, 32, y + 17, 4.5, 0, 2 * M_PI);
        cairo_fill(cr);
        char head[512];
        if (n->kind == NK_WIFI && n->ssid[0]) snprintf(head, sizeof head, "%s  -  %s", kind_name(n->kind), n->ssid);
        else snprintf(head, sizeof head, "%s  -  %.100s", kind_name(n->kind), n->name);
        text(cr, head, 46, y + 17, NET_W - 100, c_text, "Sans Bold 10", LEFT);
        char sub[512];
        if (!n->up) snprintf(sub, sizeof sub, "Not connected (%.100s)", n->name);
        else if (n->kind == NK_WIFI) snprintf(sub, sizeof sub, "%s  -  signal %d/4%s%s", n->addr[0] ? n->addr : "no address", n->bars, n->is_default ? "  -  default route" : "", "");
        else snprintf(sub, sizeof sub, "%s  (%.100s)%s", n->addr[0] ? n->addr : "no address", n->name, n->is_default ? "  -  default route" : "");
        struct color dim = {c_text.r * 0.7 + c_bg.r * 0.3, c_text.g * 0.7 + c_bg.g * 0.3, c_text.b * 0.7 + c_bg.b * 0.3};
        text(cr, sub, 46, y + 37, NET_W - 70, dim, "Sans 9", LEFT);
    }
    double by = net_h() - 48;
    set(cr, c_surface, phover == 1 ? 1.0 : 0.6);
    rrect(cr, 16, by, NET_W - 32, 34, 6);
    cairo_fill(cr);
    text(cr, "Network settings", 16, by + 17, NET_W - 32, c_text, "Sans 10", CENTER);
}

static struct color dimmed(void) { return (struct color){c_text.r * 0.7 + c_bg.r * 0.3, c_text.g * 0.7 + c_bg.g * 0.3, c_text.b * 0.7 + c_bg.b * 0.3}; }

static void draw_volume(cairo_t *cr) {
    text(cr, "Volume", 20, 28, 160, c_text, "Sans Bold 13", LEFT);
    if (vol_nodev()) { text(cr, "No audio output device", 0, 84, VOL_W, dimmed(), "Sans 11", CENTER); return; }
    set(cr, c_surface, phover == 1 ? 1.0 : 0.6);
    rrect(cr, VOL_W - 112, 14, 96, 28, 6);
    cairo_fill(cr);
    text(cr, vol_muted ? "Unmute" : "Mute", VOL_W - 112, 28, 96, c_text, "Sans 10", CENTER);
    char pct[16];
    snprintf(pct, sizeof pct, "%d%%", vol_pct < 0 ? 0 : vol_pct);
    text(cr, vol_muted ? "Muted" : pct, 20, 62, 120, vol_muted ? dimmed() : c_text, "Sans Bold 11", LEFT);
    double tx = 24, tw = VOL_W - 48, ty = 96;
    set(cr, c_surface, 1);
    rrect(cr, tx, ty - 3, tw, 6, 3);
    cairo_fill(cr);
    double frac = (vol_pct < 0 ? 0 : vol_pct) / 100.0;
    set(cr, c_accent, vol_muted ? 0.4 : 1.0);
    rrect(cr, tx, ty - 3, tw * frac, 6, 3);
    cairo_fill(cr);
    set(cr, c_text, 1);
    cairo_arc(cr, tx + tw * frac, ty, 8, 0, 2 * M_PI);
    cairo_fill(cr);
}

static void draw_battery(cairo_t *cr) {
    text(cr, "Battery", 20, 28, 160, c_text, "Sans Bold 13", LEFT);
    char big[16];
    snprintf(big, sizeof big, "%d%%", bat.pct);
    text(cr, big, 20, 66, 140, c_text, "Sans Bold 26", LEFT);
    const char *state = bat.full && bat.plugged ? "Fully charged, plugged in" : bat.charging ? "Charging, plugged in" :
                        bat.plugged ? "Plugged in, not charging" : "On battery";
    text(cr, state, 20, 98, BAT_W - 150, dimmed(), "Sans 10", LEFT);
    char eta[64] = "";
    if (bat.hours > 0.01 && !bat.full) {
        int mins = (int)(bat.hours * 60 + 0.5);
        snprintf(eta, sizeof eta, "%d h %02d min %s", mins / 60, mins % 60, bat.charging ? "until full" : "remaining");
    }
    if (eta[0]) text(cr, eta, BAT_W - 150, 98, 130, c_text, "Sans 10", RIGHT);
}

static void draw_bluetooth(cairo_t *cr) {
    text(cr, "Bluetooth", 20, 28, 200, c_text, "Sans Bold 13", LEFT);
    set(cr, c_surface, phover == 1 ? 0.9 : 0.5);
    rrect(cr, 16, 50, BT_W - 32, 38, 6);
    cairo_fill(cr);
    text(cr, bt.on ? "On" : "Off", 28, 69, 120, c_text, "Sans 10", LEFT);
    double sx = BT_W - 76, sy = 59;
    set(cr, bt.on ? c_accent : c_bg, 1);
    rrect(cr, sx, sy, 44, 20, 10);
    cairo_fill(cr);
    set(cr, bt.on ? c_bg : c_text, 1);
    cairo_arc(cr, bt.on ? sx + 34 : sx + 10, sy + 10, 7, 0, 2 * M_PI);
    cairo_fill(cr);
    if (!bt.on) { text(cr, "Turn on to connect devices", 0, 118, BT_W, dimmed(), "Sans 10", CENTER); return; }
    if (!bt.ndev) { text(cr, "No connected devices", 0, 118, BT_W, dimmed(), "Sans 10", CENTER); return; }
    for (int i = 0; i < bt.ndev; i++) {
        double y = 100 + i * 34;
        set(cr, c_accent, 1);
        cairo_arc(cr, 30, y + 14, 4, 0, 2 * M_PI);
        cairo_fill(cr);
        text(cr, bt.dev[i], 44, y + 14, BT_W - 70, c_text, "Sans 10", LEFT);
    }
}

static void draw_winlist(cairo_t *cr) {
    for (int i = 0; i < wl_n; i++) {
        struct win *w = wl_wins[i];
        double y = 6 + i * 44;
        bool act = w->state & ORG_KDE_PLASMA_WINDOW_MANAGEMENT_STATE_ACTIVE, mini = w->state & ORG_KDE_PLASMA_WINDOW_MANAGEMENT_STATE_MINIMIZED;
        if (act || phover == 100 + i || phover == 200 + i) { set(cr, c_surface, act ? 1.0 : 0.7); rrect(cr, 6, y, WL_W - 12, 40, 6); cairo_fill(cr); }
        cairo_save(cr);
        if (mini) cairo_push_group(cr);
        if (wl_pin) draw_pin_glyph(cr, wl_pin, 14, y + 4); else draw_task_glyph(cr, w, 14, y + 4);
        if (mini) { cairo_pop_group_to_source(cr); cairo_paint_with_alpha(cr, 0.45); }
        cairo_restore(cr);
        text(cr, w->title && *w->title ? w->title : (w->app_id ? w->app_id : "window"), 56, y + 20, WL_W - 56 - 46, c_text,
             mini ? "Sans Italic 10" : "Sans 10", LEFT);
        if (phover == 200 + i) { set(cr, c_bg, 0.9); rrect(cr, WL_W - 38, y + 6, 28, 28, 6); cairo_fill(cr); }
        set(cr, c_text, phover == 200 + i ? 1.0 : 0.7);
        cairo_set_line_width(cr, 1.6);
        cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
        double cx = WL_W - 24, cy = y + 20;
        cairo_move_to(cr, cx - 4.5, cy - 4.5); cairo_line_to(cr, cx + 4.5, cy + 4.5); cairo_stroke(cr);
        cairo_move_to(cr, cx + 4.5, cy - 4.5); cairo_line_to(cr, cx - 4.5, cy + 4.5); cairo_stroke(cr);
    }
}

static void draw_menu(cairo_t *cr) {
    double y = 6;
    for (int i = 0; i < menu_n; i++) {
        struct mitem *m = &menu_items[i];
        if (m->sep) { set(cr, c_surface, 1); cairo_rectangle(cr, 14, y + 4, MENU_W - 28, 1); cairo_fill(cr); y += 9; continue; }
        if (phover == 300 + i && m->enabled) { set(cr, c_surface, 0.9); rrect(cr, 6, y, MENU_W - 12, 32, 6); cairo_fill(cr); }
        if (m->check) {
            set(cr, c_text, m->enabled ? 1.0 : 0.4);
            cairo_set_line_width(cr, 1.8);
            cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
            cairo_move_to(cr, 14, y + 17); cairo_line_to(cr, 18, y + 21); cairo_line_to(cr, 25, y + 12); cairo_stroke(cr);
        }
        text(cr, m->label, 34, y + 16, MENU_W - 34 - (m->sub ? 30 : 16), m->enabled ? c_text : dimmed(), "Sans 10", LEFT);
        if (m->sub) {
            set(cr, c_text, 0.8);
            cairo_set_line_width(cr, 1.8);
            cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
            cairo_move_to(cr, MENU_W - 26, y + 11); cairo_line_to(cr, MENU_W - 20, y + 16); cairo_line_to(cr, MENU_W - 26, y + 21); cairo_stroke(cr);
        }
        y += 34;
    }
}

// ---- tray icon interaction ----
static void sni_call(struct sni *it, const char *method, GVariant *params) {
    if (!sni_conn) { g_variant_unref(g_variant_ref_sink(params)); return; }
    g_dbus_connection_call(sni_conn, it->bus, it->path, SNI_IFACE, method, params, NULL, G_DBUS_CALL_FLAGS_NONE, 2000, NULL, NULL, NULL);
}
static void sni_click(int k, uint32_t b) {
    if (k < 0 || k >= nvis) return;
    struct sni *it = vis[k];
    double cx = r_sni[k].x + r_sni[k].w / 2.0;
    if (b == BTN_LEFT) { sni_call(it, "Activate", g_variant_new("(ii)", (int)cx, 0)); return; }
    if (b == BTN_MIDDLE) { sni_call(it, "SecondaryActivate", g_variant_new("(ii)", (int)cx, 0)); return; }
    if (b != BTN_RIGHT) return;
    struct dmreq *rq = NULL;
    pthread_mutex_lock(&sni_mx);
    if (it->menu_path && *it->menu_path && strcmp(it->menu_path, "/NO_DBUSMENU")) {
        rq = calloc(1, sizeof *rq);
        snprintf(rq->bus, sizeof rq->bus, "%s", it->bus);
        snprintf(rq->menu, sizeof rq->menu, "%s", it->menu_path);
    }
    pthread_mutex_unlock(&sni_mx);
    wl_anchor = cx;
    if (rq && sni_ctx) g_main_context_invoke(sni_ctx, dm_fetch_idle, rq);          // the menu arrives through sni_main_wake()
    else sni_call(it, "ContextMenu", g_variant_new("(ii)", (int)cx, 0));
}
static void sni_menu_build(void) {
    menu_n = 0;
    menu_src = MS_SNI;
    if (dm_depth > 0) menu_add("<  Back", -1, true, false, false, false);
    for (int j = 0; j < dm_cur->n; j++) {
        struct dmnode *kid = &dm_cur->kids[j];
        if (!kid->visible) continue;
        menu_add(kid->label, j, kid->enabled, kid->sep, kid->n > 0, kid->check && kid->checked);
    }
}
static void sni_main_wake(void) {          // the tray thread has delivered a menu (or changed an icon)
    pthread_mutex_lock(&sni_mx);
    struct dmnode *pending = dm_pending;
    dm_pending = NULL;
    pthread_mutex_unlock(&sni_mx);
    if (!pending) return;
    dm_free(dm_root);
    dm_root = dm_cur = pending;
    dm_depth = 0;
    if (popup_kind) popup_close();
    sni_menu_build();
    if (menu_n) popup_open(8);
}
static void sni_menu_activate(int i) {
    struct mitem *m = &menu_items[i];
    if (m->id == -1 && dm_depth > 0) { dm_cur = dm_stack[--dm_depth]; popup_close(); sni_menu_build(); popup_open(8); return; }
    if (m->id < 0 || m->id >= dm_cur->n) return;
    struct dmnode *node = &dm_cur->kids[m->id];
    if (m->sub) {
        if (dm_depth < 8) { dm_stack[dm_depth++] = dm_cur; dm_cur = node; popup_close(); sni_menu_build(); popup_open(8); }
        return;
    }
    char bus[128], menu[160];
    pthread_mutex_lock(&sni_mx);
    snprintf(bus, sizeof bus, "%s", dm_bus);
    snprintf(menu, sizeof menu, "%s", dm_menu);
    pthread_mutex_unlock(&sni_mx);
    if (sni_conn)
        g_dbus_connection_call(sni_conn, bus, menu, "com.canonical.dbusmenu", "Event",
                               g_variant_new("(isvu)", node->id, "clicked", g_variant_new_int32(0), (guint32)time(NULL)), NULL,
                               G_DBUS_CALL_FLAGS_NONE, 2000, NULL, NULL, NULL);
    popup_close();
}

// ---- right-click menu of a task button ----
static void task_menu_open(int idx, struct item *it) {
    menu_n = 0;
    menu_src = MS_TASK;
    menu_pin = it->pin;
    wl_n = it->nw;
    for (int k = 0; k < it->nw; k++) wl_wins[k] = it->w[k];
    if (it->pin) {
        if (it->pin->exec[0]) menu_add("New window", A_NEW, true, false, false, false);
        menu_add("Unpin from taskbar", A_UNPIN, true, false, false, false);
    } else {
        bool can = false;
        struct win *w = it->nw ? it->w[0] : NULL;
        if (w && w->app_id && *w->app_id) {
            char lower[128];
            snprintf(lower, sizeof lower, "%s", w->app_id);
            for (char *c = lower; *c; c++) if (*c >= 'A' && *c <= 'Z') *c += 32;
            can = load_desktop(w->app_id, &menu_newpin) || load_desktop(lower, &menu_newpin);
        }
        menu_add("Pin to taskbar", A_PIN, can, false, false, false);
    }
    if (it->nw) {
        menu_add("", 0, false, true, false, false);
        menu_add(it->nw > 1 ? "Close all windows" : "Close window", A_CLOSE, true, false, false, false);
    }
    wl_anchor = task_x(idx) + task_wi(idx) / 2.0;
    popup_open(8);
}
static void task_menu_action(int action) {
    if (action == A_NEW && menu_pin) spawn(menu_pin->exec);
    else if (action == A_PIN && npins < MAX_PINS) {
        pins[npins] = menu_newpin;
        pins[npins].icon = NULL;
        pins[npins].tried = false;
        npins++;
        pins_save();
    } else if (action == A_UNPIN && menu_pin) {
        int i = (int)(menu_pin - pins);
        if (i >= 0 && i < npins) {
            if (pins[i].icon) cairo_surface_destroy(pins[i].icon);
            memmove(&pins[i], &pins[i + 1], (npins - i - 1) * sizeof pins[0]);
            npins--;
            pins_save();
        }
    } else if (action == A_CLOSE) {
        for (int k = 0; k < wl_n; k++) if (win_alive(wl_wins[k])) org_kde_plasma_window_close(wl_wins[k]->w);
    }
    dirty = true;
}

static void draw_popup(void) {
    if (!popup_kind || !pop.configured) return;
    if (popup_kind == 7) { wl_prune(); if (!wl_n) { popup_close(); return; } }
    const int S = bar_scale;
    struct frame *fr = make_frame(pop.w * S, pop.h * S);
    if (!fr) return;
    cairo_surface_t *cs = cairo_image_surface_create_for_data(fr->data, CAIRO_FORMAT_ARGB32, pop.w * S, pop.h * S, pop.w * S * 4);
    cairo_surface_set_device_scale(cs, S, S);
    cairo_t *cr = cairo_create(cs);
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    set(cr, c_bg, 0.0);
    cairo_paint(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
    set(cr, c_bg, 0.98);
    rrect(cr, 0, 0, pop.w, pop.h, 10);
    cairo_fill(cr);
    set(cr, c_surface, 1);
    cairo_set_line_width(cr, 1);
    rrect(cr, 0.5, 0.5, pop.w - 1, pop.h - 1, 10);
    cairo_stroke(cr);
    if (popup_kind == 1) draw_calendar(cr);
    else if (popup_kind == 2) draw_notifications(cr);
    else if (popup_kind == 3) draw_network(cr);
    else if (popup_kind == 4) draw_volume(cr);
    else if (popup_kind == 5) draw_battery(cr);
    else if (popup_kind == 6) draw_bluetooth(cr);
    else if (popup_kind == 7) draw_winlist(cr);
    else draw_menu(cr);
    cairo_destroy(cr);
    cairo_surface_destroy(cs);
    wl_surface_set_buffer_scale(pop.s, S);
    wl_surface_attach(pop.s, fr->b, 0, 0);
    wl_surface_damage_buffer(pop.s, 0, 0, pop.w * S, pop.h * S);
    wl_surface_commit(pop.s);
    pop.dirty = false;
}

static void draw_catcher(void) {
    if (!popup_kind || !catcher.configured || !catcher.dirty) return;
    struct frame *fr = make_frame(catcher.w, catcher.h);   // zero-filled memfd: fully transparent, but it takes input
    if (!fr) return;
    wl_surface_attach(catcher.s, fr->b, 0, 0);
    wl_surface_damage_buffer(catcher.s, 0, 0, catcher.w, catcher.h);
    wl_surface_commit(catcher.s);
    catcher.dirty = false;
}

// ---------- input ----------
static bool in_tile(struct rect r, double x) { return r.w > 0 && x >= r.x && x < r.x + r.w; }
static int hit(double x, double y) {
    layout();
    if (y < 0 || y > height) return H_NONE;
    if (x < START_W) return H_START;
    if (in_tile(r_show, x)) return H_SHOW;
    if (in_tile(r_bell, x)) return H_BELL;
    if (in_tile(r_clock, x)) return H_CLOCK;
    if (in_tile(r_bat, x)) return H_BAT;
    if (in_tile(r_vol, x)) return H_VOL;
    if (in_tile(r_net, x)) return H_NET;
    if (in_tile(r_bt, x)) return H_BT;
    for (int k = 0; k < nvis; k++) if (in_tile(r_sni[k], x)) return H_SNI + k;
    task_layout();
    for (int i = 0; i < nitems && i < 96; i++)
        if (x >= t_x[i] && x < t_x[i] + t_w[i]) return i;
    return H_NONE;
}
static pid_t spawn(const char *cmd) {
    pid_t p = fork();
    if (p == 0) {
        setsid();
        execlp("sh", "sh", "-c", cmd, (char *)NULL);
        _exit(127);
    }
    return p;
}
static void cal_step(int d) {
    cal_mon += d;
    while (cal_mon < 0) { cal_mon += 12; cal_year--; }
    while (cal_mon > 11) { cal_mon -= 12; cal_year++; }
    pop.dirty = true;
}
static void popup_click(int id, uint32_t b) {
    if (popup_kind == 8) {
        int i = id - 300;
        if (b != BTN_LEFT || i < 0 || i >= menu_n) return;
        if (menu_src == MS_TASK) { int action = menu_items[i].id; popup_close(); task_menu_action(action); }
        else sni_menu_activate(i);
        return;
    }
    if (popup_kind == 7) {
        int i = id >= 200 ? id - 200 : id - 100;
        if (id < 100 || i < 0 || i >= wl_n || !win_alive(wl_wins[i])) return;
        if (id >= 200 || b == BTN_MIDDLE) { org_kde_plasma_window_close(wl_wins[i]->w); return; }      // x button or middle click
        if (b == BTN_LEFT) {
            org_kde_plasma_window_set_state(wl_wins[i]->w, ORG_KDE_PLASMA_WINDOW_MANAGEMENT_STATE_MINIMIZED | ORG_KDE_PLASMA_WINDOW_MANAGEMENT_STATE_ACTIVE,
                                            ORG_KDE_PLASMA_WINDOW_MANAGEMENT_STATE_ACTIVE);
            popup_close();
        }
        return;
    }
    if (b != BTN_LEFT) return;
    if (popup_kind == 1) {
        if (id == 1) cal_step(-1);
        else if (id == 2) cal_step(1);
        else if (id == 3) { time_t t = time(NULL); struct tm tm; localtime_r(&t, &tm); cal_year = tm.tm_year + 1900; cal_mon = tm.tm_mon; pop.dirty = true; }
    } else if (popup_kind == 2) {
        if (id == 1) { spawn("makoctl dismiss --all"); cleared_id = max_notif_id(); seen_id = cleared_id; dirty = true; pop.dirty = true; }
        else if (id == 2) { spawn("makoctl mode -t dnd"); dnd = !dnd; dirty = true; pop.dirty = true; }
    } else if (popup_kind == 4) {
        if (id == 1) vol_toggle_mute();
        else if (id == 10) { pdrag = true; vol_set_ui((int)((px - 24) / (VOL_W - 48) * 100 + 0.5)); vol_commit(); }
    } else if (popup_kind == 6) {
        if (id == 1) bt_toggle();
    } else if (popup_kind == 3) {
        if (id == 1) {
            char *c = conf_get("network_command");
            spawn(c && *c ? c : "iwgtk 2>/dev/null || kcmshell6 kcm_networkmanagement 2>/dev/null || nm-connection-editor 2>/dev/null || x-terminal-emulator -e iwctl");
            popup_close();
        }
    }
}

static void p_enter(void *d, struct wl_pointer *p, uint32_t s, struct wl_surface *sf, wl_fixed_t x, wl_fixed_t y) {
    (void)d; (void)p; (void)s;
    pfocus = sf;
    px = wl_fixed_to_double(x); py = wl_fixed_to_double(y);
    if (debug) fprintf(stderr, "smechbar: pointer enter %.0f,%.0f (%s)\n", px, py, sf == surf ? "bar" : sf == pop.s ? "popup" : "catcher");
    if (sf == surf) { int h = hit(px, py); if (h != hover) { hover = h; dirty = true; } }
    else if (sf == pop.s) { int h = popup_hit(px, py); if (h != phover) { phover = h; pop.dirty = true; } }
}
static void p_leave(void *d, struct wl_pointer *p, uint32_t s, struct wl_surface *sf) {
    (void)d; (void)p; (void)s;
    if (sf == surf) { hover = H_NONE; dirty = true; }
    if (sf == pop.s) { phover = 0; pop.dirty = true; }
    if (pfocus == sf) pfocus = NULL;
}
static void p_motion(void *d, struct wl_pointer *p, uint32_t t, wl_fixed_t x, wl_fixed_t y) {
    (void)d; (void)p; (void)t;
    px = wl_fixed_to_double(x); py = wl_fixed_to_double(y);
    if (pfocus == surf) { int h = hit(px, py); if (h != hover) { hover = h; dirty = true; } }
    else if (pfocus && pfocus == pop.s) {
        int h = popup_hit(px, py);
        if (h != phover) { phover = h; pop.dirty = true; }
        if (pdrag && popup_kind == 4) vol_set_ui((int)((px - 24) / (VOL_W - 48) * 100 + 0.5));
    }
}
static void p_button(void *d, struct wl_pointer *p, uint32_t s, uint32_t t, uint32_t b, uint32_t st) {
    (void)d; (void)p; (void)s; (void)t;
    if (debug) fprintf(stderr, "smechbar: button %u state %u at %.0f,%.0f on %s\n", b, st, px, py, pfocus == surf ? "bar" : pfocus == pop.s ? "popup" : "catcher");
    if (st != WL_POINTER_BUTTON_STATE_PRESSED) {
        if (pdrag) { pdrag = false; vol_commit(); }
        if (start_pressed) { start_pressed = false; dirty = true; }
        return;
    }
    if (popup_kind && pfocus == catcher.s) { popup_close(); return; }
    if (popup_kind && pfocus == pop.s) { popup_click(popup_hit(px, py), b); return; }
    if (pfocus != surf) return;
    int h = hit(px, py);
    if (h == H_START && b == BTN_LEFT) {
        start_pressed = true;
        // The start menu (winbar-wl) answers this D-Bus call; when it is not running, the call fails and the plain launcher opens.
        launcher_pid = spawn("dbus-send --session --type=method_call --print-reply --dest=org.smechdesktop.Winbar /Winbar org.smechdesktop.Winbar.toggleStartMenu >/dev/null 2>&1 || smechdesktop-launcher 2>/dev/null || /usr/libexec/smechdesktop/smechdesktop-launcher");
        dirty = true;
        return;
    }
    if (h == H_CLOCK && b == BTN_LEFT) { popup_open(1); return; }
    if (h == H_BELL) { if (b == BTN_LEFT) popup_open(2); else if (b == BTN_RIGHT) { spawn("makoctl mode -t dnd"); dnd = !dnd; dirty = true; } return; }
    if (h == H_NET && b == BTN_LEFT) { popup_open(3); return; }
    if (h == H_VOL) { if (b == BTN_LEFT) popup_open(4); else if (b == BTN_MIDDLE) vol_toggle_mute(); return; }
    if (h == H_BAT && b == BTN_LEFT) { popup_open(5); return; }
    if (h == H_BT && b == BTN_LEFT) { popup_open(6); return; }
    if (h >= H_SNI && h < H_SNI + nvis) { sni_click(h - H_SNI, b); return; }
    if (h == H_SHOW && b == BTN_LEFT) { if (wm) org_kde_plasma_window_management_show_desktop(wm, showing_desktop ? 0 : 1); return; }
    struct item *it = h >= 0 ? nth_item(h) : NULL;
    if (!it) return;
    if (b == BTN_RIGHT) { task_menu_open(h, it); return; }
    uint32_t ACT = ORG_KDE_PLASMA_WINDOW_MANAGEMENT_STATE_ACTIVE, MIN = ORG_KDE_PLASMA_WINDOW_MANAGEMENT_STATE_MINIMIZED;
    if (it->nw == 0) {                              // pinned app that is not running: start it
        if (it->pin && (b == BTN_LEFT || b == BTN_MIDDLE)) spawn(it->pin->exec);
        return;
    }
    if (b == BTN_MIDDLE) {                          // pinned: another window of the app; otherwise close the window
        if (it->pin) spawn(it->pin->exec);
        else if (it->nw == 1) org_kde_plasma_window_close(it->w[0]->w);
        return;
    }
    if (b != BTN_LEFT) return;
    if (it->nw > 1) {                               // several windows under one icon: pick one from a list above it
        wl_n = it->nw;
        for (int k = 0; k < it->nw; k++) wl_wins[k] = it->w[k];
        wl_pin = it->pin;
        wl_anchor = task_x(h) + task_wi(h) / 2.0;
        popup_open(7);
        return;
    }
    struct win *w = it->w[0];
    if (w->state & ACT) org_kde_plasma_window_set_state(w->w, MIN, MIN);          // active -> minimize
    else org_kde_plasma_window_set_state(w->w, MIN | ACT, ACT);                   // un-minimize and activate
}
static void p_axis(void *d, struct wl_pointer *p, uint32_t t, uint32_t a, wl_fixed_t v) {
    (void)d; (void)p; (void)t;
    if (a != WL_POINTER_AXIS_VERTICAL_SCROLL) return;
    if (popup_kind == 1 && pfocus == pop.s) cal_step(wl_fixed_to_double(v) > 0 ? 1 : -1);
    else if (!popup_kind && pfocus == surf && hit(px, py) == H_VOL && vol_pct >= 0) { vol_set_ui(vol_pct + (wl_fixed_to_double(v) > 0 ? -5 : 5)); vol_commit(); }
}
static void p_frame(void *d, struct wl_pointer *p) { (void)d; (void)p; }
static void p_axis_source(void *d, struct wl_pointer *p, uint32_t s) { (void)d; (void)p; (void)s; }
static void p_axis_stop(void *d, struct wl_pointer *p, uint32_t t, uint32_t a) { (void)d; (void)p; (void)t; (void)a; }
static void p_axis_discrete(void *d, struct wl_pointer *p, uint32_t a, int32_t v) { (void)d; (void)p; (void)a; (void)v; }
static void p_axis_v120(void *d, struct wl_pointer *p, uint32_t a, int32_t v) { (void)d; (void)p; (void)a; (void)v; }
static void p_axis_dir(void *d, struct wl_pointer *p, uint32_t a, uint32_t v) { (void)d; (void)p; (void)a; (void)v; }
static const struct wl_pointer_listener ptr_l = {p_enter, p_leave, p_motion, p_button, p_axis, p_frame, p_axis_source,
                                                 p_axis_stop, p_axis_discrete, p_axis_v120, p_axis_dir};

static void seat_caps(void *d, struct wl_seat *s, uint32_t caps) {
    (void)d;
    if ((caps & WL_SEAT_CAPABILITY_POINTER) && !ptr) { ptr = wl_seat_get_pointer(s); wl_pointer_add_listener(ptr, &ptr_l, NULL); }
}
static void seat_name(void *d, struct wl_seat *s, const char *n) { (void)d; (void)s; (void)n; }
static const struct wl_seat_listener seat_l = {seat_caps, seat_name};

// ---------- one bar per output ----------
// The first bar process is the primary: it sits on one output, hosts the tray, and starts one more smechbar for every
// other output (SMECHBAR_OUTPUT=<registry name of that wl_output>, the same number for every client).  A secondary
// bar has no tray and ends when its output goes away or the primary ends.
#define MAX_OUTPUTS 8
static struct out { uint32_t name; struct wl_output *o; pid_t child; struct zxdg_output_v1 *xo; int x, y, w, h, scale; char connector[32]; } outs[MAX_OUTPUTS];
static struct zxdg_output_manager_v1 *xdg_outputs;
static int nouts;
static uint32_t my_name;                 // registry name of the output this bar is on
static bool started;
extern char **environ;

static struct out *out_of(struct zxdg_output_v1 *xo) {
    for (int i = 0; i < nouts; i++)
        if (outs[i].xo == xo) return &outs[i];
    return NULL;
}
static void xo_position(void *d, struct zxdg_output_v1 *xo, int32_t x, int32_t y) {
    (void)d;
    struct out *o = out_of(xo);
    if (o) { o->x = x; o->y = y; dirty = true; }
}
static void xo_size(void *d, struct zxdg_output_v1 *xo, int32_t w, int32_t h) {
    (void)d;
    struct out *o = out_of(xo);
    if (o) { o->w = w; o->h = h; dirty = true; }
}
static void xo_done(void *d, struct zxdg_output_v1 *xo) { (void)d; (void)xo; }
static void xo_name(void *d, struct zxdg_output_v1 *xo, const char *n) { (void)d; (void)xo; (void)n; }
static const struct zxdg_output_v1_listener xo_l = {xo_position, xo_size, xo_done, xo_name, xo_name};

static void apply_scale(void);
static void o_geometry(void *d, struct wl_output *o, int32_t x, int32_t y, int32_t pw, int32_t ph, int32_t sub,
                       const char *make, const char *model, int32_t transform) {
    (void)d; (void)o; (void)x; (void)y; (void)pw; (void)ph; (void)sub; (void)make; (void)model; (void)transform;
}
static void o_mode(void *d, struct wl_output *o, uint32_t flags, int32_t w, int32_t h, int32_t refresh) {
    (void)d; (void)o; (void)flags; (void)w; (void)h; (void)refresh;
}
static void o_done(void *d, struct wl_output *o) { (void)d; (void)o; apply_scale(); }
static void o_scale(void *d, struct wl_output *wo, int32_t factor) {
    (void)d;
    for (int i = 0; i < nouts; i++)
        if (outs[i].o == wo) outs[i].scale = factor;
}
static void o_name(void *d, struct wl_output *wo, const char *name) {
    (void)d;
    for (int i = 0; i < nouts; i++)
        if (outs[i].o == wo) snprintf(outs[i].connector, sizeof outs[i].connector, "%s", name);
}
static void o_description(void *d, struct wl_output *wo, const char *text) { (void)d; (void)wo; (void)text; }
static const struct wl_output_listener wo_l = {.geometry = o_geometry, .mode = o_mode, .done = o_done, .scale = o_scale,
                                               .name = o_name, .description = o_description};

static void watch_output(struct out *o) {
    if (!xdg_outputs || o->xo) return;
    o->xo = zxdg_output_manager_v1_get_xdg_output(xdg_outputs, o->o);
    zxdg_output_v1_add_listener(o->xo, &xo_l, NULL);
}

// A window belongs to the one output it overlaps most, or else the nearest one, so every bar agrees on the owner.
static bool on_this_screen(const struct win *w) {
    if (nouts < 2) return true;
    if (w->gw <= 0) return !secondary;
    const struct out *best = NULL;
    long best_area = -1, best_dist = 0;
    for (int i = 0; i < nouts; i++) {
        const struct out *o = &outs[i];
        if (o->w <= 0) return true;                                  // layout not known yet: hide nothing
        long ox = (long)(w->gx + w->gw < o->x + o->w ? w->gx + w->gw : o->x + o->w) - (w->gx > o->x ? w->gx : o->x);
        long oy = (long)(w->gy + w->gh < o->y + o->h ? w->gy + w->gh : o->y + o->h) - (w->gy > o->y ? w->gy : o->y);
        long area = ox > 0 && oy > 0 ? ox * oy : 0;
        long dx = (w->gx + w->gw / 2) - (o->x + o->w / 2), dy = (w->gy + w->gh / 2) - (o->y + o->h / 2);
        long dist = dx * dx + dy * dy;
        if (area > best_area || (area == best_area && dist < best_dist)) { best = o; best_area = area; best_dist = dist; }
    }
    return best && best->name == my_name;
}

static void spawn_bar(struct out *o) {
    char self[4096], var[48];
    ssize_t n = readlink("/proc/self/exe", self, sizeof self - 1);   // the path, so that the process is named smechbar
    if (n <= 0 || o->child > 0 || o->name == my_name) return;
    self[n] = 0;
    snprintf(var, sizeof var, "SMECHBAR_OUTPUT=%u", o->name);
    size_t ne = 0;
    while (environ[ne]) ne++;
    char **env = calloc(ne + 2, sizeof *env);                        // built before fork(): there may be other threads
    if (!env) return;
    memcpy(env, environ, ne * sizeof *env);
    env[ne] = var;
    char *argv[] = {"smechbar", NULL};
    pid_t parent = getpid();
    o->child = fork();
    if (o->child == 0) {
        prctl(PR_SET_PDEATHSIG, SIGTERM);
        if (getppid() != parent) _exit(0);
        execve(self, argv, env);
        _exit(127);
    }
    free(env);
}

static void stop_bar(struct out *o) {
    if (o->child > 0) kill(o->child, SIGTERM);
    o->child = 0;
}

static void bar_surface_create(void);

static bool bar_is_secondary(void) { return secondary; }

static void output_added(struct wl_registry *r, uint32_t name, uint32_t ver) {
    if (nouts >= MAX_OUTPUTS) return;
    struct out *o = &outs[nouts++];
    *o = (struct out){.name = name, .o = wl_registry_bind(r, name, &wl_output_interface, ver < 4 ? ver : 4), .scale = 1};
    wl_output_add_listener(o->o, &wo_l, NULL);
    watch_output(o);
    if (started && !secondary) {
        if (!my_output) { my_name = name; my_output = o->o; bar_surface_create(); }
        else spawn_bar(o);
    }
}

static void output_removed(uint32_t name) {
    int i = 0;
    while (i < nouts && outs[i].name != name) i++;
    if (i == nouts) return;
    stop_bar(&outs[i]);
    if (outs[i].xo) zxdg_output_v1_destroy(outs[i].xo);
    wl_output_destroy(outs[i].o);
    memmove(&outs[i], &outs[i + 1], (nouts - i - 1) * sizeof outs[0]);
    nouts--;
    if (name != my_name) return;
    my_name = 0;
    my_output = NULL;
    if (secondary) { quit = true; return; }
    if (nouts) {                                     // the primary bar moves to another output and takes its place
        stop_bar(&outs[0]);
        my_name = outs[0].name;
        my_output = outs[0].o;
        bar_surface_create();
    }
}

// Take the scale of the bar's own output; bitmap icons are then loaded again at the new size.
static void apply_scale(void) {
    int scale = 1;
    for (int i = 0; i < nouts; i++)
        if (outs[i].o == my_output) scale = outs[i].scale > 0 ? outs[i].scale : 1;
    if (scale == bar_scale) return;
    bar_scale = scale;
    for (struct win *w = wins; w; w = w->next) w->icon_tried = false;
    for (int i = 0; i < npins; i++) pins[i].tried = false;
    pthread_mutex_lock(&sni_mx);
    for (int i = 0; i < nsni; i++) snis[i]->icon_stale = true;
    pthread_mutex_unlock(&sni_mx);
    dirty = true;
}

// KWin lists the outputs in priority order; the first is the "main monitor" of the display settings.  The primary bar
// (the one with the tray) lives there.
static struct kde_output_order_v1 *output_order;
static char main_output[32];
static bool order_complete = true;

static void follow_main_output(void) {
    if (secondary || !started || !main_output[0]) return;
    for (int i = 0; i < nouts; i++) {
        if (strcmp(outs[i].connector, main_output) || outs[i].name == my_name) continue;
        uint32_t old = my_name;
        stop_bar(&outs[i]);                       // the secondary bar that was there
        my_name = outs[i].name;
        my_output = outs[i].o;
        bar_surface_create();
        for (int k = 0; k < nouts; k++)
            if (outs[k].name == old) spawn_bar(&outs[k]);
        return;
    }
}
static void oo_output(void *d, struct kde_output_order_v1 *o, const char *name) {
    (void)d; (void)o;
    if (order_complete) snprintf(main_output, sizeof main_output, "%s", name);   // the first name of a new list
    order_complete = false;
}
static void oo_done(void *d, struct kde_output_order_v1 *o) {
    (void)d; (void)o;
    order_complete = true;
    follow_main_output();
}
static const struct kde_output_order_v1_listener oo_l = {oo_output, oo_done};

static void g_add(void *d, struct wl_registry *r, uint32_t name, const char *iface, uint32_t ver) {
    (void)d;
    if (!strcmp(iface, wl_compositor_interface.name)) comp = wl_registry_bind(r, name, &wl_compositor_interface, 4);
    else if (!strcmp(iface, wl_output_interface.name)) output_added(r, name, ver);
    else if (!strcmp(iface, zxdg_output_manager_v1_interface.name)) {
        xdg_outputs = wl_registry_bind(r, name, &zxdg_output_manager_v1_interface, ver < 3 ? ver : 3);
        for (int i = 0; i < nouts; i++) watch_output(&outs[i]);
    }
    else if (!strcmp(iface, kde_output_order_v1_interface.name)) {
        output_order = wl_registry_bind(r, name, &kde_output_order_v1_interface, 1);
        kde_output_order_v1_add_listener(output_order, &oo_l, NULL);
    }
    else if (!strcmp(iface, wl_shm_interface.name)) shm = wl_registry_bind(r, name, &wl_shm_interface, 1);
    else if (!strcmp(iface, wl_seat_interface.name)) { seat = wl_registry_bind(r, name, &wl_seat_interface, 5); wl_seat_add_listener(seat, &seat_l, NULL); }
    else if (!strcmp(iface, zwlr_layer_shell_v1_interface.name)) layer_shell = wl_registry_bind(r, name, &zwlr_layer_shell_v1_interface, 1);
    else if (!strcmp(iface, org_kde_plasma_window_management_interface.name)) {
        wm = wl_registry_bind(r, name, &org_kde_plasma_window_management_interface, ver < 13 ? ver : 13);
        org_kde_plasma_window_management_add_listener(wm, &wm_l, NULL);
    }
}
static void g_remove(void *d, struct wl_registry *r, uint32_t n) { (void)d; (void)r; output_removed(n); }
static const struct wl_registry_listener reg_l = {g_add, g_remove};

static void on_term(int s) { (void)s; quit = true; }

static void bar_surface_create(void) {
    apply_scale();
    if (lsurf) zwlr_layer_surface_v1_destroy(lsurf);
    if (surf) wl_surface_destroy(surf);
    configured = false;
    dirty = true;
    surf = wl_compositor_create_surface(comp);
    lsurf = zwlr_layer_shell_v1_get_layer_surface(layer_shell, surf, my_output, ZWLR_LAYER_SHELL_V1_LAYER_TOP, "smechbar");
    zwlr_layer_surface_v1_add_listener(lsurf, &ls_l, NULL);
    zwlr_layer_surface_v1_set_size(lsurf, 0, BAR_H);
    zwlr_layer_surface_v1_set_anchor(lsurf, ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
    zwlr_layer_surface_v1_set_exclusive_zone(lsurf, BAR_H);
    zwlr_layer_surface_v1_set_keyboard_interactivity(lsurf, 0);
    wl_surface_commit(surf);
}

int main(void) {
    signal(SIGTERM, on_term);
    signal(SIGINT, on_term);
    signal(SIGCHLD, SIG_IGN);
    debug = getenv("SMECHBAR_DEBUG") != NULL;
    labels = truthy(getenv("SMECHBAR_LABELS")) || truthy(conf_get("labels"));
    week_starts_sunday = truthy(conf_get("week_starts_sunday"));
    dpy = wl_display_connect(NULL);
    if (!dpy) { fprintf(stderr, "smechbar: cannot connect to a Wayland display\n"); return 1; }
    reg = wl_display_get_registry(dpy);
    wl_registry_add_listener(reg, &reg_l, NULL);
    wl_display_roundtrip(dpy);
    wl_display_roundtrip(dpy);
    if (!comp || !shm || !layer_shell) { fprintf(stderr, "smechbar: compositor lacks wl_compositor/wl_shm/zwlr_layer_shell_v1\n"); return 1; }
    if (!wm) fprintf(stderr, "smechbar: org_kde_plasma_window_management not offered (check data/smechbar.desktop is installed); no task list\n");

    c_bg = brand("BackgroundColor", "#1e2126", (struct color){0.12, 0.13, 0.15});
    c_surface = brand("SurfaceColor", "#2b2f36", (struct color){0.17, 0.18, 0.21});
    c_accent = brand("AccentColor", "#7aa2c8", (struct color){0.48, 0.64, 0.78});
    c_text = brand("TextColor", "#e6edf3", (struct color){0.9, 0.93, 0.95});
    // The start icon comes from the icon theme; absent in the generic desktop (a letter is drawn instead).
    const char *paths[] = {"/usr/share/icons/hicolor/96x96/apps/smechdesktop-mascot.png", NULL};
    for (int i = 0; paths[i]; i++) {
        cairo_surface_t *s = cairo_image_surface_create_from_png(paths[i]);
        if (cairo_surface_status(s) == CAIRO_STATUS_SUCCESS) { mascot = s; break; }
        cairo_surface_destroy(s);
    }

    const char *want = getenv("SMECHBAR_OUTPUT");
    if (want) {
        secondary = true;
        my_name = (uint32_t)strtoul(want, NULL, 10);
    }
    for (int i = 0; i < nouts; i++)
        if (secondary ? outs[i].name == my_name : i == 0) { my_name = outs[i].name; my_output = outs[i].o; }
    if (!secondary && main_output[0]) {
        wl_display_roundtrip(dpy);                  // make sure the output names have arrived
        for (int i = 0; i < nouts; i++)
            if (!strcmp(outs[i].connector, main_output)) { my_name = outs[i].name; my_output = outs[i].o; }
    }
    if (secondary && !my_output) return 0;           // the output went away before we started
    bar_surface_create();
    started = true;
    if (!secondary)
        for (int i = 0; i < nouts; i++) spawn_bar(&outs[i]);

    int tclock = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC);
    struct itimerspec its = {{30, 0}, {1, 0}};
    timerfd_settime(tclock, 0, &its, NULL);
    int tpoll = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC);
    struct itimerspec pits = {{3, 0}, {1, 0}};
    timerfd_settime(tpoll, 0, &pits, NULL);
    update_clock();
    vol_probe();
    pins_load();
    if (secondary) sni_wake_fd = -1;   // poll() ignores it
    else sni_start();
    net_poll();
    notif_poll();
    vol_poll();
    bat_poll();
    bt_poll();

    while (!quit) {
        while (wl_display_prepare_read(dpy) != 0) wl_display_dispatch_pending(dpy);
        wl_display_flush(dpy);
        struct pollfd pf[4] = {{wl_display_get_fd(dpy), POLLIN, 0}, {tclock, POLLIN, 0}, {tpoll, POLLIN, 0}, {sni_wake_fd, POLLIN, 0}};
        bool busy = dirty || (popup_kind && (pop.dirty || catcher.dirty));
        int r = poll(pf, 4, busy ? 50 : (launcher_pid > 0 ? 250 : -1));
        if (launcher_pid > 0 && kill(launcher_pid, 0) != 0) { launcher_pid = 0; dirty = true; }       // launcher closed: un-light the button
        if (r < 0 && errno != EINTR) { wl_display_cancel_read(dpy); break; }
        if (r > 0 && (pf[0].revents & POLLIN)) wl_display_read_events(dpy); else wl_display_cancel_read(dpy);
        wl_display_dispatch_pending(dpy);
        if (r > 0 && (pf[1].revents & POLLIN)) { uint64_t n; if (read(tclock, &n, sizeof n) > 0) update_clock(); }
        if (r > 0 && (pf[2].revents & POLLIN)) { uint64_t n; if (read(tpoll, &n, sizeof n) > 0) { net_poll(); notif_poll(); vol_poll(); bat_poll(); if (bt_tick++ % 2 == 0) bt_poll(); } }
        if (r > 0 && (pf[3].revents & POLLIN)) { uint64_t n; if (read(sni_wake_fd, &n, sizeof n) > 0) { dirty = true; sni_main_wake(); } }
        if (dirty) draw();
        if (popup_kind) { draw_catcher(); if (pop.dirty) draw_popup(); }
    }
    return 0;
}
