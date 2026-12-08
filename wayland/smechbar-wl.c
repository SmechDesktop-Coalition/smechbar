// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Smech
//
// smechbar (Wayland front end), milestone 1.
//
// SmechBar is a fork of jmanc3/winbar (GPL-3.0), whose windowing is X11-only.  This file is the new Wayland
// front end that lives in the fork.  It is NOT yet the ported Winbar widget code: it draws the Windows-10 style
// taskbar itself (start button, task buttons, clock) while the Winbar menus are ported onto it in later milestones.
//
// What it uses (all verified in KWin 6.6.7, see winbar-wayland/PLAN.md):
//   zwlr_layer_shell_v1            bottom dock with an exclusive zone (KWin implements it)
//   org_kde_plasma_window_management  window list and activate/minimize/close; KWin only hands this out to clients
//                                  whose .desktop file lists it in X-KDE-Wayland-Interfaces (data/smechbar.desktop)
//   wl_shm + cairo + pango         drawing, no GPU needed
#define _GNU_SOURCE
#include <cairo/cairo.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <pango/pangocairo.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>

#include "plasma-window-management-client.h"
#include "wlr-layer-shell-unstable-v1-client.h"
#include "xdg-shell-client.h"

#define BAR_H 44
#define START_W 52
#define TASK_W 190
#define TASK_GAP 4

struct color { double r, g, b; };
static struct color c_bg, c_surface, c_accent, c_text;

struct win {
    struct org_kde_plasma_window *w;
    char *title, *app_id;
    uint32_t state;
    bool ready;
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
static bool configured, dirty = true, quit;
static struct win *wins;
static double px, py;
static bool hover_valid;
static int hover = -2;           // -2 none, -1 start, >=0 task index
static cairo_surface_t *icon;
static char timestr[16], datestr[32];

// ---------- colours from the brand file (neutral defaults when no branding is installed) ----------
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

// ---------- shm buffer (one fresh buffer per frame, freed when the compositor releases it) ----------
struct frame { struct wl_buffer *b; void *data; size_t size; };
static void buf_release(void *d, struct wl_buffer *b) {
    struct frame *f = d;
    wl_buffer_destroy(b);
    munmap(f->data, f->size);
    free(f);
}
static const struct wl_buffer_listener buf_l = {buf_release};

static struct frame *make_frame(void) {
    int stride = width * 4;
    size_t size = (size_t)stride * height;
    int fd = memfd_create("smechbar", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, size) < 0) return NULL;
    void *data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (data == MAP_FAILED) { close(fd); return NULL; }
    struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, size);
    struct frame *f = calloc(1, sizeof *f);
    f->b = wl_shm_pool_create_buffer(pool, 0, width, height, stride, WL_SHM_FORMAT_ARGB8888);
    f->data = data;
    f->size = size;
    wl_buffer_add_listener(f->b, &buf_l, f);
    wl_shm_pool_destroy(pool);
    close(fd);
    return f;
}

// ---------- drawing ----------
static void set(cairo_t *cr, struct color c, double a) { cairo_set_source_rgba(cr, c.r, c.g, c.b, a); }

static void text(cairo_t *cr, const char *s, double x, double y, double w, struct color c, const char *font, bool right) {
    PangoLayout *l = pango_cairo_create_layout(cr);
    PangoFontDescription *fd = pango_font_description_from_string(font);
    pango_layout_set_font_description(l, fd);
    pango_layout_set_text(l, s, -1);
    pango_layout_set_width(l, (int)(w * PANGO_SCALE));
    pango_layout_set_ellipsize(l, PANGO_ELLIPSIZE_END);
    pango_layout_set_alignment(l, right ? PANGO_ALIGN_RIGHT : PANGO_ALIGN_LEFT);
    int pw, ph;
    pango_layout_get_pixel_size(l, &pw, &ph);
    set(cr, c, 1);
    cairo_move_to(cr, x, y - ph / 2.0);
    pango_cairo_show_layout(cr, l);
    pango_font_description_free(fd);
    g_object_unref(l);
}

static int task_count(void) {
    int n = 0;
    for (struct win *w = wins; w; w = w->next)
        if (w->ready && !(w->state & ORG_KDE_PLASMA_WINDOW_MANAGEMENT_STATE_SKIPTASKBAR)) n++;
    return n;
}

static void draw(void) {
    if (!configured) return;
    struct frame *fr = make_frame();
    if (!fr) return;
    cairo_surface_t *cs = cairo_image_surface_create_for_data(fr->data, CAIRO_FORMAT_ARGB32, width, height, width * 4);
    cairo_t *cr = cairo_create(cs);
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    set(cr, c_bg, 0.96);
    cairo_paint(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
    // top hairline
    set(cr, c_surface, 1);
    cairo_rectangle(cr, 0, 0, width, 1);
    cairo_fill(cr);

    // start button
    if (hover == -1) { set(cr, c_surface, 1); cairo_rectangle(cr, 0, 1, START_W, height - 1); cairo_fill(cr); }
    if (icon) {
        double iw = cairo_image_surface_get_width(icon), ih = cairo_image_surface_get_height(icon);
        double s = 28.0 / iw;
        cairo_save(cr);
        cairo_translate(cr, (START_W - 28) / 2.0, (height - ih * s) / 2.0);
        cairo_scale(cr, s, s);
        cairo_set_source_surface(cr, icon, 0, 0);
        cairo_paint(cr);
        cairo_restore(cr);
    } else {
        text(cr, "S", 18, height / 2.0, 20, c_accent, "Sans Bold 16", false);
    }

    // tasks
    int i = 0;
    for (struct win *w = wins; w; w = w->next) {
        if (!w->ready || (w->state & ORG_KDE_PLASMA_WINDOW_MANAGEMENT_STATE_SKIPTASKBAR)) continue;
        double x = START_W + 6 + i * (TASK_W + TASK_GAP);
        bool active = w->state & ORG_KDE_PLASMA_WINDOW_MANAGEMENT_STATE_ACTIVE;
        bool mini = w->state & ORG_KDE_PLASMA_WINDOW_MANAGEMENT_STATE_MINIMIZED;
        if (active || hover == i) { set(cr, c_surface, active ? 1.0 : 0.7); cairo_rectangle(cr, x, 4, TASK_W, height - 8); cairo_fill(cr); }
        set(cr, c_accent, mini ? 0.4 : 1.0);
        cairo_rectangle(cr, x, height - 4, TASK_W, active ? 3 : 2);
        if (active || !mini) cairo_fill(cr); else cairo_new_path(cr);
        struct color tc = c_text;
        text(cr, w->title && *w->title ? w->title : (w->app_id ? w->app_id : "window"), x + 12, height / 2.0 - 1,
             TASK_W - 24, tc, mini ? "Sans Italic 10" : "Sans 10", false);
        i++;
    }

    // clock
    text(cr, timestr, width - 90, height / 2.0 - 8, 78, c_text, "Sans 10", true);
    text(cr, datestr, width - 110, height / 2.0 + 9, 98, c_text, "Sans 9", true);

    cairo_destroy(cr);
    cairo_surface_destroy(cs);
    wl_surface_attach(surf, fr->b, 0, 0);
    wl_surface_damage_buffer(surf, 0, 0, width, height);
    wl_surface_commit(surf);
    dirty = false;
}

static void update_clock(void) {
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    strftime(timestr, sizeof timestr, "%H:%M", &tm);
    strftime(datestr, sizeof datestr, "%d.%m.%Y", &tm);
    dirty = true;
}

// ---------- plasma windows ----------
static struct win *win_of(struct org_kde_plasma_window *p) {
    for (struct win *w = wins; w; w = w->next) if (w->w == p) return w;
    return NULL;
}
static void w_title(void *d, struct org_kde_plasma_window *p, const char *t) { (void)d; struct win *w = win_of(p); if (w) { free(w->title); w->title = strdup(t); dirty = true; } }
static void w_appid(void *d, struct org_kde_plasma_window *p, const char *t) { (void)d; struct win *w = win_of(p); if (w) { free(w->app_id); w->app_id = strdup(t); dirty = true; } }
static void w_state(void *d, struct org_kde_plasma_window *p, uint32_t f) { (void)d; struct win *w = win_of(p); if (w) { w->state = f; dirty = true; } }
static void w_vd(void *d, struct org_kde_plasma_window *p, int32_t n) { (void)d; (void)p; (void)n; }
static void w_icon_name(void *d, struct org_kde_plasma_window *p, const char *n) { (void)d; (void)p; (void)n; }
static void w_unmapped(void *d, struct org_kde_plasma_window *p) {
    (void)d;
    for (struct win **pp = &wins; *pp; pp = &(*pp)->next) {
        if ((*pp)->w == p) {
            struct win *w = *pp;
            *pp = w->next;
            org_kde_plasma_window_destroy(w->w);
            free(w->title); free(w->app_id); free(w);
            dirty = true;
            return;
        }
    }
}
static void w_initial(void *d, struct org_kde_plasma_window *p) { (void)d; if (getenv("SMECHBAR_DEBUG")) fprintf(stderr, "smechbar: initial_state\n"); struct win *w = win_of(p); if (w) { w->ready = true; dirty = true; } }
static void w_parent(void *d, struct org_kde_plasma_window *p, struct org_kde_plasma_window *q) { (void)d; (void)p; (void)q; }
static void w_geom(void *d, struct org_kde_plasma_window *p, int32_t x, int32_t y, uint32_t w, uint32_t h) { (void)d; (void)p; (void)x; (void)y; (void)w; (void)h; }
static void w_icon(void *d, struct org_kde_plasma_window *p) { (void)d; (void)p; }
static void w_pid(void *d, struct org_kde_plasma_window *p, uint32_t pid) { (void)d; (void)p; (void)pid; }
static void w_vde(void *d, struct org_kde_plasma_window *p, const char *id) { (void)d; (void)p; (void)id; }
static void w_vdl(void *d, struct org_kde_plasma_window *p, const char *id) { (void)d; (void)p; (void)id; }
static void w_appmenu(void *d, struct org_kde_plasma_window *p, const char *a, const char *b) { (void)d; (void)p; (void)a; (void)b; }
static const struct org_kde_plasma_window_listener win_l = {
    w_title, w_appid, w_state, w_vd, w_icon_name, w_unmapped, w_initial, w_parent, w_geom, w_icon, w_pid, w_vde, w_vdl,
    w_appmenu, NULL, NULL, NULL, NULL};

static void new_window(const char *uuid) {
    if (getenv("SMECHBAR_DEBUG")) fprintf(stderr, "smechbar: window uuid %s\n", uuid);
    struct win *w = calloc(1, sizeof *w);
    w->w = org_kde_plasma_window_management_get_window_by_uuid(wm, uuid);
    org_kde_plasma_window_add_listener(w->w, &win_l, NULL);
    w->next = wins;
    wins = w;
}
static void m_show_desktop(void *d, struct org_kde_plasma_window_management *m, uint32_t s) { (void)d; (void)m; (void)s; }
static void m_window(void *d, struct org_kde_plasma_window_management *m, uint32_t id) { (void)d; if (getenv("SMECHBAR_DEBUG")) fprintf(stderr, "smechbar: window id %u\n", id); (void)m; (void)id; /* v13+ delivers window_with_uuid */ }
static void m_stack(void *d, struct org_kde_plasma_window_management *m, struct wl_array *a) { (void)d; (void)m; (void)a; }
static void m_stack_uuid(void *d, struct org_kde_plasma_window_management *m, const char *u) { (void)d; (void)m; (void)u; }
static void m_window_uuid(void *d, struct org_kde_plasma_window_management *m, uint32_t id, const char *uuid) { (void)d; (void)m; (void)id; new_window(uuid); }
static const struct org_kde_plasma_window_management_listener wm_l = {
    m_show_desktop, m_window, m_stack, m_stack_uuid, m_window_uuid, NULL};

// ---------- layer surface ----------
static void ls_configure(void *d, struct zwlr_layer_surface_v1 *s, uint32_t serial, uint32_t w, uint32_t h) {
    (void)d;
    zwlr_layer_surface_v1_ack_configure(s, serial);
    if (w) width = w;
    if (h) height = h;
    configured = true;
    dirty = true;
}
static void ls_closed(void *d, struct zwlr_layer_surface_v1 *s) { (void)d; (void)s; quit = true; }
static const struct zwlr_layer_surface_v1_listener ls_l = {ls_configure, ls_closed};

// ---------- input ----------
static int hit(double x, double y) {
    if (y < 0 || y > height) return -2;
    if (x < START_W) return -1;
    int idx = (int)((x - START_W - 6) / (TASK_W + TASK_GAP));
    if (x < START_W + 6 || idx < 0 || idx >= task_count()) return -2;
    double within = x - (START_W + 6 + idx * (TASK_W + TASK_GAP));
    return within <= TASK_W ? idx : -2;
}
static struct win *nth_task(int n) {
    int i = 0;
    for (struct win *w = wins; w; w = w->next) {
        if (!w->ready || (w->state & ORG_KDE_PLASMA_WINDOW_MANAGEMENT_STATE_SKIPTASKBAR)) continue;
        if (i++ == n) return w;
    }
    return NULL;
}
static void spawn(const char *cmd) {
    pid_t p = fork();
    if (p == 0) {
        setsid();
        execlp("sh", "sh", "-c", cmd, (char *)NULL);
        _exit(127);
    }
}
static void p_enter(void *d, struct wl_pointer *p, uint32_t s, struct wl_surface *sf, wl_fixed_t x, wl_fixed_t y) { (void)d; (void)p; (void)s; (void)sf; px = wl_fixed_to_double(x); py = wl_fixed_to_double(y); hover_valid = true; int h = hit(px, py); if (h != hover) { hover = h; dirty = true; } }
static void p_leave(void *d, struct wl_pointer *p, uint32_t s, struct wl_surface *sf) { (void)d; (void)p; (void)s; (void)sf; hover_valid = false; hover = -2; dirty = true; }
static void p_motion(void *d, struct wl_pointer *p, uint32_t t, wl_fixed_t x, wl_fixed_t y) { (void)d; (void)p; (void)t; px = wl_fixed_to_double(x); py = wl_fixed_to_double(y); int h = hit(px, py); if (h != hover) { hover = h; dirty = true; } }
static void p_button(void *d, struct wl_pointer *p, uint32_t s, uint32_t t, uint32_t b, uint32_t st) {
    (void)d; (void)p; (void)s; (void)t;
    if (st != WL_POINTER_BUTTON_STATE_PRESSED) return;
    int h = hit(px, py);
    if (h == -1 && b == BTN_LEFT) { spawn("smechdesktop-launcher"); return; }
    struct win *w = h >= 0 ? nth_task(h) : NULL;
    if (!w) return;
    uint32_t ACT = ORG_KDE_PLASMA_WINDOW_MANAGEMENT_STATE_ACTIVE, MIN = ORG_KDE_PLASMA_WINDOW_MANAGEMENT_STATE_MINIMIZED;
    if (b == BTN_MIDDLE) { org_kde_plasma_window_close(w->w); return; }
    if (b != BTN_LEFT) return;
    if (w->state & ACT) org_kde_plasma_window_set_state(w->w, MIN, MIN);          // active -> minimize
    else org_kde_plasma_window_set_state(w->w, MIN | ACT, ACT);                   // un-minimize and activate
}
static void p_axis(void *d, struct wl_pointer *p, uint32_t t, uint32_t a, wl_fixed_t v) { (void)d; (void)p; (void)t; (void)a; (void)v; }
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

static void g_add(void *d, struct wl_registry *r, uint32_t name, const char *iface, uint32_t ver) {
    (void)d;
    if (!strcmp(iface, wl_compositor_interface.name)) comp = wl_registry_bind(r, name, &wl_compositor_interface, 4);
    else if (!strcmp(iface, wl_shm_interface.name)) shm = wl_registry_bind(r, name, &wl_shm_interface, 1);
    else if (!strcmp(iface, wl_seat_interface.name)) { seat = wl_registry_bind(r, name, &wl_seat_interface, 5); wl_seat_add_listener(seat, &seat_l, NULL); }
    else if (!strcmp(iface, zwlr_layer_shell_v1_interface.name)) layer_shell = wl_registry_bind(r, name, &zwlr_layer_shell_v1_interface, 1);
    else if (!strcmp(iface, org_kde_plasma_window_management_interface.name)) {
        wm = wl_registry_bind(r, name, &org_kde_plasma_window_management_interface, ver < 13 ? ver : 13);
        org_kde_plasma_window_management_add_listener(wm, &wm_l, NULL);
    }
}
static void g_remove(void *d, struct wl_registry *r, uint32_t n) { (void)d; (void)r; (void)n; }
static const struct wl_registry_listener reg_l = {g_add, g_remove};

static void on_term(int s) { (void)s; quit = true; }

int main(void) {
    signal(SIGTERM, on_term);
    signal(SIGINT, on_term);
    signal(SIGCHLD, SIG_IGN);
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
    // The start icon comes from the brand (StartIcon key) and the icon theme; absent in the generic desktop.
    const char *paths[] = {"/usr/share/icons/hicolor/48x48/apps/smechdesktop-mascot.png", NULL};
    for (int i = 0; paths[i]; i++) {
        cairo_surface_t *s = cairo_image_surface_create_from_png(paths[i]);
        if (cairo_surface_status(s) == CAIRO_STATUS_SUCCESS) { icon = s; break; }
        cairo_surface_destroy(s);
    }

    surf = wl_compositor_create_surface(comp);
    lsurf = zwlr_layer_shell_v1_get_layer_surface(layer_shell, surf, NULL, ZWLR_LAYER_SHELL_V1_LAYER_TOP, "smechbar");
    zwlr_layer_surface_v1_add_listener(lsurf, &ls_l, NULL);
    zwlr_layer_surface_v1_set_size(lsurf, 0, BAR_H);
    zwlr_layer_surface_v1_set_anchor(lsurf, ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
    zwlr_layer_surface_v1_set_exclusive_zone(lsurf, BAR_H);
    zwlr_layer_surface_v1_set_keyboard_interactivity(lsurf, 0);
    wl_surface_commit(surf);

    int tfd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC);
    struct itimerspec its = {{30, 0}, {1, 0}};
    timerfd_settime(tfd, 0, &its, NULL);
    update_clock();

    while (!quit) {
        while (wl_display_prepare_read(dpy) != 0) wl_display_dispatch_pending(dpy);
        wl_display_flush(dpy);
        struct pollfd pf[2] = {{wl_display_get_fd(dpy), POLLIN, 0}, {tfd, POLLIN, 0}};
        int r = poll(pf, 2, dirty ? 50 : -1);
        if (r < 0 && errno != EINTR) { wl_display_cancel_read(dpy); break; }
        if (r > 0 && (pf[0].revents & POLLIN)) wl_display_read_events(dpy); else wl_display_cancel_read(dpy);
        wl_display_dispatch_pending(dpy);
        if (r > 0 && (pf[1].revents & POLLIN)) { uint64_t n; if (read(tfd, &n, sizeof n) > 0) update_clock(); }
        if (dirty) draw();
    }
    return 0;
}
